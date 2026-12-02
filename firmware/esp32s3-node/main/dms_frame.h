#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// DMS protocol v1 framing (docs/05_PROTOCOL_SPEC.md): 18-byte big-endian header,
// payload, CRC-32 over header+payload. Pure C without ESP-IDF dependencies so the
// codec can be unit-tested on the PC against the spec's fixed test vectors.

#define DMS_MAGIC0      0xAA
#define DMS_MAGIC1      0x55
#define DMS_VERSION     0x01
#define DMS_HEADER_LEN  18
#define DMS_CRC_LEN     4
#define DMS_MAX_PAYLOAD 4096
#define DMS_MAX_FRAME   (DMS_HEADER_LEN + DMS_MAX_PAYLOAD + DMS_CRC_LEN)

enum {
    DMS_TYPE_HEARTBEAT = 0x01,
    DMS_TYPE_TELEMETRY = 0x02,
    DMS_TYPE_COMMAND = 0x10,
    DMS_TYPE_COMMAND_ACK = 0x11,
};

enum {
    DMS_METRIC_TEMPERATURE = 1, // float32, degC
    DMS_METRIC_PRESSURE = 2,    // float32, kPa
    DMS_METRIC_VOLTAGE = 3,     // float32, V
    DMS_METRIC_RPM = 4,         // uint32, r/min
};

enum { DMS_VALUE_FLOAT32 = 0x01, DMS_VALUE_UINT32 = 0x02 };

enum {
    DMS_CMD_START = 1,
    DMS_CMD_STOP = 2,
    DMS_CMD_RESET = 3,
    DMS_CMD_SET_PARAMETER = 4,
};

enum {
    DMS_ACK_SUCCESS = 0,
    DMS_ACK_UNSUPPORTED = 1,
    DMS_ACK_BAD_PARAMS = 2,
    DMS_ACK_BUSY = 3,
    DMS_ACK_FAILED = 4,
};

typedef struct {
    uint8_t type;
    uint32_t seq;
    uint64_t timestamp_ms;
    const uint8_t *payload; // points into the decoder buffer: valid until the next decoder call
    uint16_t payload_len;
} dms_frame_t;

// Writes one complete frame into out. Returns its length, or 0 if it does not fit.
size_t dms_frame_encode(uint8_t type, uint32_t seq, uint64_t timestamp_ms,
                        const uint8_t *payload, uint16_t payload_len,
                        uint8_t *out, size_t out_cap);

// Appends one float32 TELEMETRY TLV at buf[len]. Returns the new length, 0 if full.
size_t dms_tlv_put_float(uint8_t *buf, size_t len, size_t cap, uint16_t metric_id, float value);

// COMMAND payload: command_id + parameter_count + exactly that many TLVs (protocol §4.2)
typedef struct {
    uint16_t command_id;
    uint16_t param_count;
    const uint8_t *params; // first parameter TLV
    uint16_t params_len;
} dms_command_t;

// false = structurally incomplete or trailing bytes: drop the frame without an ACK
bool dms_command_parse(const uint8_t *payload, uint16_t len, dms_command_t *out);

// Reads the uint32 parameter with the given id; false if absent or of another type/length.
bool dms_command_param_u32(const dms_command_t *cmd, uint16_t param_id, uint32_t *value);

// Bounded stream decoder for serial/TCP byte streams (protocol §6): resynchronises on
// bad magic/version/length/CRC by restarting the search one byte after the candidate.
typedef struct {
    uint8_t buf[DMS_MAX_FRAME];
    size_t len;
    size_t consumed;     // length of the frame returned last time, released lazily
    uint32_t bad_frames; // header or CRC failures, for diagnostics
} dms_decoder_t;

void dms_decoder_init(dms_decoder_t *d);
// Copies as many bytes as fit; returns the number consumed.
size_t dms_decoder_feed(dms_decoder_t *d, const uint8_t *data, size_t len);
// Returns the next valid frame, skipping garbage and corrupt frames.
bool dms_decoder_next(dms_decoder_t *d, dms_frame_t *out);
// Assembly timeout: give up on the current partial frame and resync one byte later.
void dms_decoder_drop_partial(dms_decoder_t *d);
