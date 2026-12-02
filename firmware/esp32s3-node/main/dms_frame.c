#include "dms_frame.h"

#include <string.h>

#include "dms_crc32.h"

static void put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static void put_be64(uint8_t *p, uint64_t v)
{
    put_be32(p, (uint32_t)(v >> 32));
    put_be32(p + 4, (uint32_t)v);
}

static uint16_t get_be16(const uint8_t *p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}

static uint32_t get_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static uint64_t get_be64(const uint8_t *p)
{
    return ((uint64_t)get_be32(p) << 32) | get_be32(p + 4);
}

size_t dms_frame_encode(uint8_t type, uint32_t seq, uint64_t timestamp_ms,
                        const uint8_t *payload, uint16_t payload_len,
                        uint8_t *out, size_t out_cap)
{
    const size_t frame_len = DMS_HEADER_LEN + (size_t)payload_len + DMS_CRC_LEN;
    if (payload_len > DMS_MAX_PAYLOAD || out_cap < frame_len)
        return 0;
    out[0] = DMS_MAGIC0;
    out[1] = DMS_MAGIC1;
    out[2] = DMS_VERSION;
    out[3] = type;
    put_be32(out + 4, seq);
    put_be16(out + 8, payload_len);
    put_be64(out + 10, timestamp_ms);
    if (payload_len > 0)
        memcpy(out + DMS_HEADER_LEN, payload, payload_len);
    put_be32(out + DMS_HEADER_LEN + payload_len, dms_crc32(out, DMS_HEADER_LEN + (size_t)payload_len));
    return frame_len;
}

size_t dms_tlv_put_float(uint8_t *buf, size_t len, size_t cap, uint16_t metric_id, float value)
{
    if (len + 8 > cap)
        return 0;
    uint32_t bits;
    memcpy(&bits, &value, sizeof bits); // IEEE-754 bit pattern, sent big-endian (§1)
    put_be16(buf + len, metric_id);
    buf[len + 2] = DMS_VALUE_FLOAT32;
    buf[len + 3] = 4;
    put_be32(buf + len + 4, bits);
    return len + 8;
}

bool dms_command_parse(const uint8_t *payload, uint16_t len, dms_command_t *out)
{
    if (len < 4)
        return false;
    out->command_id = get_be16(payload);
    out->param_count = get_be16(payload + 2);
    out->params = payload + 4;
    out->params_len = (uint16_t)(len - 4);
    // Walk every TLV header before trusting it: lengths come from the wire (§4.2)
    size_t pos = 0;
    for (uint16_t i = 0; i < out->param_count; i++) {
        if (out->params_len - pos < 4)
            return false;
        const size_t value_len = out->params[pos + 3];
        if (out->params_len - pos - 4 < value_len)
            return false;
        pos += 4 + value_len;
    }
    return pos == out->params_len; // payload must be consumed exactly
}

bool dms_command_param_u32(const dms_command_t *cmd, uint16_t param_id, uint32_t *value)
{
    size_t pos = 0;
    for (uint16_t i = 0; i < cmd->param_count; i++) {
        const uint8_t *tlv = cmd->params + pos;
        const uint8_t value_len = tlv[3];
        if (get_be16(tlv) == param_id) {
            if (tlv[2] != DMS_VALUE_UINT32 || value_len != 4)
                return false;
            *value = get_be32(tlv + 4);
            return true;
        }
        pos += 4 + value_len;
    }
    return false;
}

static void drop_front(dms_decoder_t *d, size_t n)
{
    if (n >= d->len) {
        d->len = 0;
        return;
    }
    memmove(d->buf, d->buf + n, d->len - n);
    d->len -= n;
}

void dms_decoder_init(dms_decoder_t *d)
{
    d->len = 0;
    d->consumed = 0;
    d->bad_frames = 0;
}

size_t dms_decoder_feed(dms_decoder_t *d, const uint8_t *data, size_t len)
{
    drop_front(d, d->consumed);
    d->consumed = 0;
    const size_t space = sizeof d->buf - d->len;
    const size_t n = len < space ? len : space;
    memcpy(d->buf + d->len, data, n);
    d->len += n;
    return n;
}

bool dms_decoder_next(dms_decoder_t *d, dms_frame_t *out)
{
    drop_front(d, d->consumed);
    d->consumed = 0;
    for (;;) {
        size_t start = 0;
        while (start + 1 < d->len && !(d->buf[start] == DMS_MAGIC0 && d->buf[start + 1] == DMS_MAGIC1))
            start++;
        if (start + 1 >= d->len) {
            // no magic pair: keep a trailing 0xAA, it may be the first half of the next one
            const bool keep_last = d->len > 0 && d->buf[d->len - 1] == DMS_MAGIC0;
            drop_front(d, keep_last ? d->len - 1 : d->len);
            return false;
        }
        drop_front(d, start);
        if (d->len < DMS_HEADER_LEN)
            return false;

        const uint16_t payload_len = get_be16(d->buf + 8);
        if (d->buf[2] != DMS_VERSION || payload_len > DMS_MAX_PAYLOAD) {
            d->bad_frames++;
            drop_front(d, 1); // resync one byte after the candidate magic
            continue;
        }
        const size_t frame_len = DMS_HEADER_LEN + (size_t)payload_len + DMS_CRC_LEN;
        if (d->len < frame_len)
            return false; // wait for the rest (caller applies the assembly timeout)
        const uint32_t crc = get_be32(d->buf + DMS_HEADER_LEN + payload_len);
        if (crc != dms_crc32(d->buf, DMS_HEADER_LEN + (size_t)payload_len)) {
            d->bad_frames++;
            drop_front(d, 1);
            continue;
        }
        out->type = d->buf[3];
        out->seq = get_be32(d->buf + 4);
        out->timestamp_ms = get_be64(d->buf + 10);
        out->payload = d->buf + DMS_HEADER_LEN;
        out->payload_len = payload_len;
        d->consumed = frame_len;
        return true;
    }
}

void dms_decoder_drop_partial(dms_decoder_t *d)
{
    drop_front(d, d->consumed);
    d->consumed = 0;
    if (d->len > 0)
        drop_front(d, 1);
}
