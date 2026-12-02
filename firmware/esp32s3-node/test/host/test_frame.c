// Host-side unit test for the firmware codec, checked against the fixed vectors in
// docs/05_PROTOCOL_SPEC.md §5 (independent of the Qt implementation).
// Build: see firmware/esp32s3-node/README.md ("PC 上的单元测试").
#include <stdio.h>
#include <string.h>

#include "dms_crc32.h"
#include "dms_frame.h"

static int failures;
#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);        \
            failures++;                                                   \
        }                                                                 \
    } while (0)

static const uint8_t kHeartbeat[] = {
    0xaa, 0x55, 0x01, 0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xee, 0x17, 0xd1, 0xcf};
static const uint8_t kTelemetry[] = {
    0xaa, 0x55, 0x01, 0x02, 0x00, 0x00, 0x00, 0x02, 0x00, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x03, 0xe8, 0x00, 0x01, 0x01, 0x04, 0x41, 0xc8, 0x00, 0x00, 0x3f, 0xe2, 0x27, 0x15};

static void test_crc(void)
{
    CHECK(dms_crc32((const uint8_t *)"123456789", 9) == 0xCBF43926u);
    CHECK(dms_crc32(NULL, 0) == 0);
}

static void test_encode_vectors(void)
{
    uint8_t out[64];
    size_t n = dms_frame_encode(DMS_TYPE_HEARTBEAT, 1, 0, NULL, 0, out, sizeof out);
    CHECK(n == sizeof kHeartbeat && memcmp(out, kHeartbeat, n) == 0);

    uint8_t payload[8];
    const size_t plen = dms_tlv_put_float(payload, 0, sizeof payload, DMS_METRIC_TEMPERATURE, 25.0f);
    CHECK(plen == 8);
    n = dms_frame_encode(DMS_TYPE_TELEMETRY, 2, 1000, payload, (uint16_t)plen, out, sizeof out);
    CHECK(n == sizeof kTelemetry && memcmp(out, kTelemetry, n) == 0);

    CHECK(dms_frame_encode(DMS_TYPE_HEARTBEAT, 1, 0, NULL, 0, out, 21) == 0); // too small
    CHECK(dms_tlv_put_float(payload, 4, sizeof payload, 1, 1.0f) == 0);       // TLV does not fit
}

static void test_decoder_stream(void)
{
    // garbage (with a lone 0xAA), heartbeat, corrupted telemetry, valid telemetry
    uint8_t stream[128];
    size_t len = 0;
    const uint8_t garbage[] = {0x00, 0xaa, 0x13, 0x55, 0xaa};
    memcpy(stream + len, garbage, sizeof garbage);
    len += sizeof garbage;
    memcpy(stream + len, kHeartbeat, sizeof kHeartbeat);
    len += sizeof kHeartbeat;
    memcpy(stream + len, kTelemetry, sizeof kTelemetry);
    stream[len + 24] ^= 0x01; // flip a payload bit: CRC must fail
    len += sizeof kTelemetry;
    memcpy(stream + len, kTelemetry, sizeof kTelemetry);
    len += sizeof kTelemetry;

    static dms_decoder_t d;
    dms_decoder_init(&d);
    int heartbeats = 0, telemetry = 0;
    for (size_t off = 0; off < len; off += 3) { // feed in small chunks: half/sticky packets
        const size_t chunk = len - off < 3 ? len - off : 3;
        CHECK(dms_decoder_feed(&d, stream + off, chunk) == chunk);
        dms_frame_t f;
        while (dms_decoder_next(&d, &f)) {
            if (f.type == DMS_TYPE_HEARTBEAT && f.seq == 1 && f.payload_len == 0)
                heartbeats++;
            if (f.type == DMS_TYPE_TELEMETRY && f.seq == 2 && f.timestamp_ms == 1000
                && f.payload_len == 8 && memcmp(f.payload, kTelemetry + 18, 8) == 0)
                telemetry++;
        }
    }
    CHECK(heartbeats == 1);
    CHECK(telemetry == 1);
    CHECK(d.bad_frames >= 1);
}

static void test_decoder_partial_timeout(void)
{
    static dms_decoder_t d;
    dms_decoder_init(&d);
    dms_frame_t f;
    dms_decoder_feed(&d, kTelemetry, 20); // header plus part of the payload
    CHECK(!dms_decoder_next(&d, &f));
    dms_decoder_drop_partial(&d); // assembly timeout
    dms_decoder_feed(&d, kHeartbeat, sizeof kHeartbeat);
    CHECK(dms_decoder_next(&d, &f) && f.type == DMS_TYPE_HEARTBEAT);
}

static void test_command_parse(void)
{
    dms_command_t cmd;
    uint32_t value = 0;
    // SetParameter(sample_period_ms = 500)
    const uint8_t set_period[] = {0x00, 0x04, 0x00, 0x01, 0x00, 0x01, 0x02, 0x04, 0x00, 0x00, 0x01, 0xf4};
    CHECK(dms_command_parse(set_period, sizeof set_period, &cmd));
    CHECK(cmd.command_id == DMS_CMD_SET_PARAMETER && cmd.param_count == 1);
    CHECK(dms_command_param_u32(&cmd, 1, &value) && value == 500);
    CHECK(!dms_command_param_u32(&cmd, 2, &value));

    const uint8_t stop[] = {0x00, 0x02, 0x00, 0x00};
    CHECK(dms_command_parse(stop, sizeof stop, &cmd) && cmd.command_id == DMS_CMD_STOP);

    CHECK(!dms_command_parse(set_period, sizeof set_period - 2, &cmd)); // truncated TLV
    const uint8_t trailing[] = {0x00, 0x02, 0x00, 0x00, 0xff};
    CHECK(!dms_command_parse(trailing, sizeof trailing, &cmd)); // unconsumed bytes
    const uint8_t short_header[] = {0x00, 0x02, 0x00};
    CHECK(!dms_command_parse(short_header, sizeof short_header, &cmd));
    const uint8_t float_param[] = {0x00, 0x04, 0x00, 0x01, 0x00, 0x01, 0x01, 0x04, 0x43, 0xfa, 0x00, 0x00};
    CHECK(dms_command_parse(float_param, sizeof float_param, &cmd));
    CHECK(!dms_command_param_u32(&cmd, 1, &value)); // wrong value type is not a uint32
}

int main(void)
{
    test_crc();
    test_encode_vectors();
    test_decoder_stream();
    test_decoder_partial_timeout();
    test_command_parse();
    printf(failures ? "%d check(s) failed\n" : "all codec checks passed\n", failures);
    return failures ? 1 : 0;
}
