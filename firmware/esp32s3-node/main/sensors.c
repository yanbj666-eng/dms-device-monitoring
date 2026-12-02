#include "sensors.h"

#include <math.h>
#include <stdint.h>

#include "driver/i2c.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"

#define I2C_PORT     I2C_NUM_0
#define PIN_SDA      4
#define PIN_SCL      5
#define I2C_FREQ_HZ  100000
#define I2C_TIMEOUT  pdMS_TO_TICKS(50)
#define KNOB_CHANNEL ADC_CHANNEL_5 // GPIO6; ADC1 stays usable while Wi-Fi runs (ADC2 does not)
// The knob stands in for a 15 V supply behind a resistor divider: 3.3 V at the pin == 15 V
#define SUPPLY_FULL_SCALE_V 15.0f
#define ADC_FULL_SCALE_MV   3300.0f
#define BMP280_RETRY_CYCLES 10

static const char *TAG = "sensors";

typedef struct {
    uint16_t t1;
    int16_t t2, t3;
    uint16_t p1;
    int16_t p2, p3, p4, p5, p6, p7, p8, p9;
} bmp280_calib_t;

static uint8_t s_addr; // 0 = BMP280 not initialised
static bmp280_calib_t s_cal;
static int s_retry_countdown;
static adc_oneshot_unit_handle_t s_adc;
static adc_cali_handle_t s_cali;

static esp_err_t reg_read(uint8_t reg, uint8_t *buf, size_t len)
{
    return i2c_master_write_read_device(I2C_PORT, s_addr, &reg, 1, buf, len, I2C_TIMEOUT);
}

static esp_err_t reg_write(uint8_t reg, uint8_t value)
{
    const uint8_t buf[2] = {reg, value};
    return i2c_master_write_to_device(I2C_PORT, s_addr, buf, sizeof buf, I2C_TIMEOUT);
}

static bool bmp280_try_init(void)
{
    // SDO selects 0x76 or 0x77 depending on the module: probe both via the chip-ID register
    for (uint8_t addr = 0x76; addr <= 0x77; addr++) {
        uint8_t id = 0;
        s_addr = addr;
        if (reg_read(0xD0, &id, 1) != ESP_OK || (id != 0x58 && id != 0x60))
            continue;
        uint8_t c[24]; // calibration words, little endian (datasheet table 17)
        if (reg_read(0x88, c, sizeof c) != ESP_OK)
            break;
#define WORD(i) ((uint16_t)(c[i] | (c[(i) + 1] << 8)))
        s_cal.t1 = WORD(0);
        s_cal.t2 = (int16_t)WORD(2);
        s_cal.t3 = (int16_t)WORD(4);
        s_cal.p1 = WORD(6);
        s_cal.p2 = (int16_t)WORD(8);
        s_cal.p3 = (int16_t)WORD(10);
        s_cal.p4 = (int16_t)WORD(12);
        s_cal.p5 = (int16_t)WORD(14);
        s_cal.p6 = (int16_t)WORD(16);
        s_cal.p7 = (int16_t)WORD(18);
        s_cal.p8 = (int16_t)WORD(20);
        s_cal.p9 = (int16_t)WORD(22);
#undef WORD
        // config is ignored in normal mode, so set it first: standby 62.5 ms, IIR x4;
        // then temperature x2, pressure x16, normal mode
        if (reg_write(0xF5, (1 << 5) | (2 << 2)) != ESP_OK
            || reg_write(0xF4, (2 << 5) | (5 << 2) | 3) != ESP_OK)
            break;
        ESP_LOGI(TAG, "BMP280-compatible sensor at 0x%02X, chip ID 0x%02X", addr, id);
        return true;
    }
    s_addr = 0;
    return false;
}

// Floating-point compensation, BMP280 datasheet section 8.1
static bool bmp280_read(float *temp_c, float *press_kpa)
{
    uint8_t d[6];
    if (reg_read(0xF7, d, sizeof d) != ESP_OK)
        return false;
    const int32_t adc_p = (int32_t)((d[0] << 12) | (d[1] << 4) | (d[2] >> 4));
    const int32_t adc_t = (int32_t)((d[3] << 12) | (d[4] << 4) | (d[5] >> 4));

    double var1 = ((double)adc_t / 16384.0 - (double)s_cal.t1 / 1024.0) * (double)s_cal.t2;
    double var2 = (double)adc_t / 131072.0 - (double)s_cal.t1 / 8192.0;
    var2 = var2 * var2 * (double)s_cal.t3;
    const double t_fine = var1 + var2;
    const double temp = t_fine / 5120.0;

    var1 = t_fine / 2.0 - 64000.0;
    var2 = var1 * var1 * (double)s_cal.p6 / 32768.0;
    var2 = var2 + var1 * (double)s_cal.p5 * 2.0;
    var2 = var2 / 4.0 + (double)s_cal.p4 * 65536.0;
    var1 = ((double)s_cal.p3 * var1 * var1 / 524288.0 + (double)s_cal.p2 * var1) / 524288.0;
    var1 = (1.0 + var1 / 32768.0) * (double)s_cal.p1;
    if (var1 == 0.0)
        return false;
    double p = 1048576.0 - (double)adc_p;
    p = (p - var2 / 4096.0) * 6250.0 / var1;
    var1 = (double)s_cal.p9 * p * p / 2147483648.0;
    var2 = p * (double)s_cal.p8 / 32768.0;
    p = p + (var1 + var2 + (double)s_cal.p7) / 16.0; // Pa

    *temp_c = (float)temp;
    *press_kpa = (float)(p / 1000.0);
    // a disconnected bus reads 0x00/0xFF registers: reject anything physically absurd
    return isfinite(*temp_c) && isfinite(*press_kpa) && *temp_c > -40.0f && *temp_c < 85.0f
           && *press_kpa > 30.0f && *press_kpa < 110.0f;
}

void sensors_init(void)
{
    const i2c_config_t conf = {
        .mode = I2C_MODE_MASTER,
        .sda_io_num = PIN_SDA,
        .scl_io_num = PIN_SCL,
        .sda_pullup_en = GPIO_PULLUP_ENABLE, // module has 10k pull-ups; internal ones are a backstop
        .scl_pullup_en = GPIO_PULLUP_ENABLE,
        .master.clk_speed = I2C_FREQ_HZ,
    };
    ESP_ERROR_CHECK(i2c_param_config(I2C_PORT, &conf));
    ESP_ERROR_CHECK(i2c_driver_install(I2C_PORT, conf.mode, 0, 0, 0));
    if (!bmp280_try_init())
        ESP_LOGW(TAG, "BMP280 not found on SDA=GPIO%d SCL=GPIO%d, will retry", PIN_SDA, PIN_SCL);

    const adc_oneshot_unit_init_cfg_t unit = {.unit_id = ADC_UNIT_1};
    ESP_ERROR_CHECK(adc_oneshot_new_unit(&unit, &s_adc));
    const adc_oneshot_chan_cfg_t chan = {.atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT};
    ESP_ERROR_CHECK(adc_oneshot_config_channel(s_adc, KNOB_CHANNEL, &chan));
    const adc_cali_curve_fitting_config_t cali = {
        .unit_id = ADC_UNIT_1,
        .chan = KNOB_CHANNEL,
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    if (adc_cali_create_scheme_curve_fitting(&cali, &s_cali) != ESP_OK) {
        s_cali = NULL;
        ESP_LOGW(TAG, "no ADC calibration eFuse data, using a linear estimate");
    }
}

void sensors_read(sensor_readings_t *out)
{
    out->has_climate = false;
    if (s_addr == 0 && --s_retry_countdown <= 0) { // re-plugged wires are picked up again
        s_retry_countdown = BMP280_RETRY_CYCLES;
        bmp280_try_init();
    }
    if (s_addr != 0) {
        out->has_climate = bmp280_read(&out->temperature_c, &out->pressure_kpa);
        if (!out->has_climate) {
            ESP_LOGW(TAG, "BMP280 read failed, re-probing");
            s_addr = 0;
        }
    }

    int raw = 0;
    int mv = 0;
    out->has_voltage = adc_oneshot_read(s_adc, KNOB_CHANNEL, &raw) == ESP_OK;
    if (out->has_voltage) {
        if (s_cali == NULL || adc_cali_raw_to_voltage(s_cali, raw, &mv) != ESP_OK)
            mv = raw * 3300 / 4095;
        out->voltage_v = (float)mv * SUPPLY_FULL_SCALE_V / ADC_FULL_SCALE_MV;
    }
}
