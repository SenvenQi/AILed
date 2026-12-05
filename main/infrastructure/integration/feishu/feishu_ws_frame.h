#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    FEISHU_WS_OTHER,
    FEISHU_WS_EVENT,
    FEISHU_WS_PONG,
} feishu_ws_type_t;

/* A view over the received protobuf frame. The wire buffer must outlive the view. */
typedef struct {
    uint64_t method;
    feishu_ws_type_t type;
    uint32_t sum;
    uint32_t seq;
    const uint8_t *message_id;
    size_t message_id_len;
    const uint8_t *payload;
    size_t payload_len;
    const uint8_t *wire;
    size_t wire_len;
    size_t envelope_len;
} feishu_ws_frame_t;

bool feishu_ws_parse_frame(const uint8_t *wire, size_t len, feishu_ws_frame_t *frame);

/* Returns a malloc-owned ACK containing the original envelope and the new payload. */
uint8_t *feishu_ws_build_ack(const feishu_ws_frame_t *frame, bool accepted, size_t *len);
