# DMS protocol v1 sensor node for ESP32-S3 (ESP-IDF v5.1.x).
# Device side of docs/05_PROTOCOL_SPEC.md; talks to dms_monitor over UART0 (USB-serial bridge).
cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(dms_sensor_node)
