#pragma once

#include <stddef.h>
#include <stdint.h>

// CRC-32/ISO-HDLC as required by protocol §3 (same as zlib): reflected polynomial
// 0xEDB88320, init and final XOR 0xFFFFFFFF. "123456789" -> 0xCBF43926.
// Note: the ESP32 ROM/STM32 hardware CRC defaults are different variants.
uint32_t dms_crc32(const uint8_t *data, size_t len);
