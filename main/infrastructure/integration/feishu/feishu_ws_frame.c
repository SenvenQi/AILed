#include "feishu_ws_frame.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint32_t number;
    uint8_t wire_type;
    uint64_t integer;
    const uint8_t *bytes;
    size_t size;
} field_t;

static bool read_varint(const uint8_t *buf, size_t len, size_t *pos, uint64_t *out)
{
    uint64_t value = 0;
    for (unsigned shift = 0; shift <= 63 && *pos < len; shift += 7) {
        uint8_t byte = buf[(*pos)++];
        if (shift == 63 && byte > 1) return false;
        value |= (uint64_t)(byte & 0x7f) << shift;
        if (!(byte & 0x80)) {
            *out = value;
            return true;
        }
    }
    return false;
}

static bool read_field(const uint8_t *buf, size_t len, size_t *pos, field_t *field)
{
    uint64_t tag, size;
    if (!read_varint(buf, len, pos, &tag) || tag < 8 || tag > UINT32_MAX) return false;
    field->number = (uint32_t)(tag >> 3);
    field->wire_type = tag & 7;
    switch (field->wire_type) {
        case 0:
            return read_varint(buf, len, pos, &field->integer);
        case 1:
            size = 8;
            break;
        case 2:
            if (!read_varint(buf, len, pos, &size)) return false;
            break;
        case 5:
            size = 4;
            break;
        default:
            return false;
    }
    if (size > len - *pos) return false;
    field->bytes = buf + *pos;
    field->size = (size_t)size;
    *pos += field->size;
    return true;
}

typedef struct {
    const uint8_t *data;
    size_t len;
} bytes_t;

static bool same_text(bytes_t bytes, const char *text)
{
    return bytes.len == strlen(text) && memcmp(bytes.data, text, bytes.len) == 0;
}

static bool read_decimal(bytes_t bytes, uint32_t *out)
{
    if (!bytes.len) return false;
    uint32_t value = 0;
    for (size_t i = 0; i < bytes.len; ++i) {
        unsigned digit = (unsigned)bytes.data[i] - '0';
        if (digit > 9 || value > (UINT32_MAX - digit) / 10) return false;
        value = value * 10 + digit;
    }
    *out = value;
    return true;
}

static bool parse_header(const uint8_t *buf, size_t len, feishu_ws_frame_t *frame)
{
    size_t pos = 0;
    bytes_t key = {0}, value = {0};
    while (pos < len) {
        field_t field;
        if (!read_field(buf, len, &pos, &field)) return false;
        if (field.wire_type != 2) continue;
        if (field.number == 1) key = (bytes_t){field.bytes, field.size};
        if (field.number == 2) value = (bytes_t){field.bytes, field.size};
    }
    if (same_text(key, "type")) {
        if (same_text(value, "event")) frame->type = FEISHU_WS_EVENT;
        else if (same_text(value, "pong")) frame->type = FEISHU_WS_PONG;
        else frame->type = FEISHU_WS_OTHER;
    } else if (same_text(key, "sum")) {
        return read_decimal(value, &frame->sum);
    } else if (same_text(key, "seq")) {
        return read_decimal(value, &frame->seq) && frame->seq < UINT32_MAX;
    } else if (same_text(key, "message_id")) {
        frame->message_id = value.data;
        frame->message_id_len = value.len;
    }
    return true;
}

bool feishu_ws_parse_frame(const uint8_t *wire, size_t len, feishu_ws_frame_t *frame)
{
    *frame = (feishu_ws_frame_t){ .wire = wire, .wire_len = len, .sum = 1, .seq = UINT32_MAX };
    size_t pos = 0;
    while (pos < len) {
        size_t start = pos;
        field_t field;
        if (!read_field(wire, len, &pos, &field)) return false;
        if (field.number == 8 && field.wire_type == 2) {
            frame->payload = field.bytes;
            frame->payload_len = field.size;
            continue;
        }
        frame->envelope_len += pos - start;
        if (field.number == 4 && field.wire_type == 0) {
            frame->method = field.integer;
        } else if (field.number == 5 && field.wire_type == 2) {
            if (!parse_header(field.bytes, field.size, frame)) return false;
        }
    }
    if (frame->sum == 1 && frame->seq == UINT32_MAX) frame->seq = 0;
    return frame->seq < frame->sum;
}

uint8_t *feishu_ws_build_ack(const feishu_ws_frame_t *frame, bool accepted, size_t *len)
{
    /* Field 8, length-delimited. Both ACK bodies have the same encoded size. */
    static const uint8_t ok[] = "\x42\x0c" "{\"code\":200}";
    static const uint8_t error[] = "\x42\x0c" "{\"code\":500}";
    const size_t ack_field_len = sizeof(ok) - 1;
    *len = 0;
    if (!frame->payload || frame->envelope_len > INT_MAX - ack_field_len) return NULL;
    uint8_t *ack = malloc(frame->envelope_len + ack_field_len);
    if (!ack) return NULL;

    size_t pos = 0, written = 0;
    while (pos < frame->wire_len) {
        size_t start = pos;
        field_t field;
        if (!read_field(frame->wire, frame->wire_len, &pos, &field)) {
            free(ack);
            return NULL;
        }
        if (field.number == 8 && field.wire_type == 2) {
            if (field.bytes == frame->payload) {
                memcpy(ack + written, accepted ? ok : error, ack_field_len);
                written += ack_field_len;
            }
        } else {
            memcpy(ack + written, frame->wire + start, pos - start);
            written += pos - start;
        }
    }
    *len = written;
    return ack;
}
