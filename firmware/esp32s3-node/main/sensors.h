#pragma once

#include <stdbool.h>

// Sensor wiring (see README): BMP280 on I2C0 SDA=GPIO4 / SCL=GPIO5, 10k knob on GPIO6.
typedef struct {
    bool has_climate; // BMP280 answered this cycle
    float temperature_c;
    float pressure_kpa;
    bool has_voltage;
    float voltage_v; // knob 0-3.3 V mapped onto a 0-15 V "supply" reading
} sensor_readings_t;

void sensors_init(void);
// Reads all sensors; a missing or failing BMP280 is retried on later calls.
void sensors_read(sensor_readings_t *out);
