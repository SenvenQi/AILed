#pragma once

#include <stddef.h>
#include <stdint.h>

typedef enum {
    FEISHU_PARTS_PENDING,
    FEISHU_PARTS_COMPLETE,
    FEISHU_PARTS_INVALID,
    FEISHU_PARTS_BUSY,
} feishu_parts_result_t;

/* Called only by the WebSocket event callback. COMPLETE transfers the joined buffer to the caller. */
feishu_parts_result_t feishu_event_parts_add(const uint8_t *id, size_t id_len,
                                            size_t sum, size_t seq, const uint8_t *data,
                                            size_t len, int64_t now_ms,
                                            uint8_t **joined, size_t *joined_len);
void feishu_event_parts_clear(void);
