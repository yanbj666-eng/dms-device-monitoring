// DMS sensor node: device side of protocol v1 (docs/05) over UART0, 115200 8N1.
//   - HEARTBEAT every 1000 ms, also while telemetry is stopped (§4)
//   - TELEMETRY every sample period (default 1000 ms): temperature, pressure, voltage
//   - COMMAND Start / Stop / Reset / SetParameter(sample_period_ms 100-1000) -> COMMAND_ACK
// Timestamps are 0 ("sender time unknown", §1): the node has no synchronised clock,
// so DMS records its own receive time.
#include <stdatomic.h>
#include <string.h>

#include "driver/uart.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "dms_frame.h"
#include "sensors.h"

#define LINK_UART            UART_NUM_0 // the board's USB-serial bridge (GPIO43/44)
#define LINK_BAUD            115200
#define HEARTBEAT_MS         1000
#define DEFAULT_PERIOD_MS    1000
#define ASSEMBLY_TIMEOUT_MS  2000 // §6: give up on a partial frame after 2 s
#define SESSION_GAP_MS       5000 // host silent this long -> its next command starts a new session
#define CMD_CACHE_BYTES      64

static const char *TAG = "dms_node";

static SemaphoreHandle_t s_tx_lock; // one frame at a time, in sequence-number order
static uint32_t s_seq;              // device->host sequence, guarded by s_tx_lock
static atomic_bool s_streaming = true;
static atomic_uint s_period_ms = DEFAULT_PERIOD_MS;

// Last executed command, so a repeated request (same Seq and bytes) is answered without
// being executed twice, and the same Seq with different bytes is refused (§4.3)
static struct {
    bool valid;
    uint32_t seq;
    uint16_t len;
    uint8_t payload[CMD_CACHE_BYTES];
    uint16_t status;
} s_last_cmd;

static void send_frame(uint8_t type, const uint32_t *echo_seq, const uint8_t *payload, uint16_t len)
{
    uint8_t frame[DMS_HEADER_LEN + 32 + DMS_CRC_LEN];
    xSemaphoreTake(s_tx_lock, portMAX_DELAY);
    // ACKs echo the command's Seq and do not consume the device's own sequence (§4.3)
    const uint32_t seq = echo_seq ? *echo_seq : ++s_seq;
    const size_t n = dms_frame_encode(type, seq, 0, payload, len, frame, sizeof frame);
    if (n > 0)
        uart_write_bytes(LINK_UART, frame, n);
    xSemaphoreGive(s_tx_lock);
}

static void send_ack(uint32_t command_seq, uint16_t command_id, uint16_t status)
{
    const uint8_t payload[4] = {(uint8_t)(command_id >> 8), (uint8_t)command_id,
                                (uint8_t)(status >> 8), (uint8_t)status};
    send_frame(DMS_TYPE_COMMAND_ACK, &command_seq, payload, sizeof payload);
}

static uint16_t execute(const dms_command_t *cmd)
{
    switch (cmd->command_id) {
    case DMS_CMD_START:
    case DMS_CMD_STOP:
    case DMS_CMD_RESET:
        if (cmd->param_count != 0)
            return DMS_ACK_BAD_PARAMS;
        if (cmd->command_id == DMS_CMD_RESET)
            atomic_store(&s_period_ms, DEFAULT_PERIOD_MS); // Reset also (re)starts telemetry
        atomic_store(&s_streaming, cmd->command_id != DMS_CMD_STOP);
        return DMS_ACK_SUCCESS;
    case DMS_CMD_SET_PARAMETER: {
        uint32_t period = 0;
        if (cmd->param_count != 1 || !dms_command_param_u32(cmd, 1, &period)
            || period < 100 || period > 1000)
            return DMS_ACK_BAD_PARAMS;
        atomic_store(&s_period_ms, period);
        return DMS_ACK_SUCCESS;
    }
    default:
        return DMS_ACK_UNSUPPORTED;
    }
}

static void handle_command(const dms_frame_t *frame)
{
    dms_command_t cmd;
    if (!dms_command_parse(frame->payload, frame->payload_len, &cmd)) {
        ESP_LOGW(TAG, "malformed COMMAND seq=%lu dropped", (unsigned long)frame->seq);
        return; // §4.2: structurally incomplete requests get no ACK
    }
    if (s_last_cmd.valid && frame->seq == s_last_cmd.seq) {
        const bool same = frame->payload_len == s_last_cmd.len
                          && memcmp(frame->payload, s_last_cmd.payload, frame->payload_len) == 0;
        send_ack(frame->seq, cmd.command_id, same ? s_last_cmd.status : DMS_ACK_BAD_PARAMS);
        ESP_LOGW(TAG, "repeated seq=%lu %s", (unsigned long)frame->seq,
                 same ? "answered from cache" : "with different content refused");
        return;
    }
    const uint16_t status = execute(&cmd);
    s_last_cmd.valid = frame->payload_len <= CMD_CACHE_BYTES;
    s_last_cmd.seq = frame->seq;
    s_last_cmd.len = frame->payload_len;
    s_last_cmd.status = status;
    if (s_last_cmd.valid)
        memcpy(s_last_cmd.payload, frame->payload, frame->payload_len);
    send_ack(frame->seq, cmd.command_id, status);
    ESP_LOGI(TAG, "command %u seq=%lu -> status %u (streaming=%d period=%u ms)", cmd.command_id,
             (unsigned long)frame->seq, status, atomic_load(&s_streaming), atomic_load(&s_period_ms));
}

static void rx_task(void *arg)
{
    static dms_decoder_t decoder; // ~4 KiB: keep it off the task stack
    dms_decoder_init(&decoder);
    uint8_t chunk[128];
    int64_t idle_since_ms = esp_timer_get_time() / 1000; // decoder empty or frame completed
    int64_t host_seen_ms = 0;

    for (;;) {
        const int n = uart_read_bytes(LINK_UART, chunk, sizeof chunk, pdMS_TO_TICKS(100));
        const int64_t now = esp_timer_get_time() / 1000;
        size_t off = 0;
        do {
            if (n > 0) {
                const size_t fed = dms_decoder_feed(&decoder, chunk + off, (size_t)n - off);
                if (fed == 0)
                    dms_decoder_drop_partial(&decoder); // buffer full without a frame: never spin
                off += fed;
            }
            dms_frame_t frame;
            while (dms_decoder_next(&decoder, &frame)) {
                idle_since_ms = now;
                if (now - host_seen_ms > SESSION_GAP_MS)
                    s_last_cmd.valid = false; // a reconnected host restarts its Seq numbering
                host_seen_ms = now;
                if (frame.type == DMS_TYPE_COMMAND)
                    handle_command(&frame);
                // HEARTBEAT only refreshes host_seen_ms; other types are ignored (§4)
            }
            if (decoder.len == 0)
                idle_since_ms = now;
            else if (now - idle_since_ms > ASSEMBLY_TIMEOUT_MS) {
                dms_decoder_drop_partial(&decoder);
                idle_since_ms = now;
            }
        } while (n > 0 && off < (size_t)n);
    }
}

static void heartbeat_task(void *arg)
{
    TickType_t last = xTaskGetTickCount();
    for (;;) {
        vTaskDelayUntil(&last, pdMS_TO_TICKS(HEARTBEAT_MS));
        send_frame(DMS_TYPE_HEARTBEAT, NULL, NULL, 0);
    }
}

static void telemetry_task(void *arg)
{
    TickType_t last = xTaskGetTickCount();
    for (;;) {
        vTaskDelayUntil(&last, pdMS_TO_TICKS(atomic_load(&s_period_ms)));
        if (!atomic_load(&s_streaming))
            continue;
        sensor_readings_t r;
        sensors_read(&r);
        uint8_t payload[3 * 8];
        size_t len = 0;
        if (r.has_climate) {
            len = dms_tlv_put_float(payload, len, sizeof payload, DMS_METRIC_TEMPERATURE, r.temperature_c);
            len = dms_tlv_put_float(payload, len, sizeof payload, DMS_METRIC_PRESSURE, r.pressure_kpa);
        }
        if (r.has_voltage)
            len = dms_tlv_put_float(payload, len, sizeof payload, DMS_METRIC_VOLTAGE, r.voltage_v);
        if (len > 0) // an empty TELEMETRY frame is illegal (§4)
            send_frame(DMS_TYPE_TELEMETRY, NULL, payload, (uint16_t)len);
    }
}

void app_main(void)
{
    const uart_config_t uart_cfg = {
        .baud_rate = LINK_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_ERROR_CHECK(uart_driver_install(LINK_UART, 1024, 1024, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_param_config(LINK_UART, &uart_cfg));
    s_tx_lock = xSemaphoreCreateMutex();
    sensors_init();
    ESP_LOGI(TAG, "protocol v1 on UART0 %d 8N1, telemetry every %d ms", LINK_BAUD, DEFAULT_PERIOD_MS);

    xTaskCreate(rx_task, "dms_rx", 4096, NULL, 6, NULL);
    xTaskCreate(heartbeat_task, "dms_hb", 3072, NULL, 5, NULL);
    xTaskCreate(telemetry_task, "dms_tm", 4096, NULL, 5, NULL);
}
