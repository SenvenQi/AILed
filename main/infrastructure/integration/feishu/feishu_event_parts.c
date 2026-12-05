#include "feishu_event_parts.h"

#include <stdlib.h>
#include <string.h>

#define MAX_GROUPS 4
#define MAX_PARTS 64
#define MAX_ID_BYTES 128
/* Shared by all incomplete events. Finishing an event needs at most one more buffer of this size. */
#define MAX_BUFFERED_BYTES (256U * 1024U)
#define PARTS_TTL_MS 30000

typedef struct {
    uint8_t *data;
    size_t len;
} part_t;

typedef struct {
    uint8_t id[MAX_ID_BYTES];
    size_t id_len;
    size_t sum;
    size_t received;
    size_t bytes;
    int64_t started_ms;
    part_t parts[MAX_PARTS];
} event_parts_t;

static event_parts_t groups[MAX_GROUPS];

static void clear_group(event_parts_t *group)
{
    for (size_t i = 0; i < group->sum; ++i) {
        free(group->parts[i].data);
    }
    memset(group, 0, sizeof(*group));
}

void feishu_event_parts_clear(void)
{
    for (size_t i = 0; i < MAX_GROUPS; ++i) {
        clear_group(&groups[i]);
    }
}

feishu_parts_result_t feishu_event_parts_add(const uint8_t *id, size_t id_len,
                                            size_t sum, size_t seq, const uint8_t *data,
                                            size_t len, int64_t now_ms,
                                            uint8_t **joined, size_t *joined_len)
{
    *joined = NULL;
    *joined_len = 0;
    if (!id || !id_len || id_len > MAX_ID_BYTES || sum < 2 || sum > MAX_PARTS ||
        seq >= sum || !data || !len || len > MAX_BUFFERED_BYTES) {
        return FEISHU_PARTS_INVALID;
    }

    event_parts_t *group = NULL;
    event_parts_t *empty = NULL;
    size_t buffered = 0;
    for (size_t i = 0; i < MAX_GROUPS; ++i) {
        event_parts_t *candidate = &groups[i];
        if (candidate->id_len && now_ms - candidate->started_ms >= PARTS_TTL_MS) {
            clear_group(candidate);
        }
        buffered += candidate->bytes;
        if (!candidate->id_len) {
            if (!empty) empty = candidate;
        } else if (candidate->id_len == id_len && !memcmp(candidate->id, id, id_len)) {
            group = candidate;
        }
    }

    if (!group) {
        if (!empty) return FEISHU_PARTS_BUSY;
        group = empty;
    } else {
        part_t part = group->parts[seq];
        if (group->sum != sum ||
            (part.data && (part.len != len || memcmp(part.data, data, len)))) {
            clear_group(group);
            return FEISHU_PARTS_INVALID;
        }
        if (part.data) return FEISHU_PARTS_PENDING;
    }

    if (len > MAX_BUFFERED_BYTES - group->bytes) {
        clear_group(group);
        return FEISHU_PARTS_INVALID;
    }

    if (group->received + 1 == sum) {
        size_t total = group->bytes + len;
        uint8_t *buf = malloc(total);
        if (!buf) return FEISHU_PARTS_BUSY;
        size_t pos = 0;
        for (size_t i = 0; i < sum; ++i) {
            const uint8_t *src = i == seq ? data : group->parts[i].data;
            size_t n = i == seq ? len : group->parts[i].len;
            memcpy(buf + pos, src, n);
            pos += n;
        }
        clear_group(group);
        *joined = buf;
        *joined_len = total;
        return FEISHU_PARTS_COMPLETE;
    }

    if (len > MAX_BUFFERED_BYTES - buffered) return FEISHU_PARTS_BUSY;
    uint8_t *copy = malloc(len);
    if (!copy) return FEISHU_PARTS_BUSY;
    memcpy(copy, data, len);
    if (!group->id_len) {
        memcpy(group->id, id, id_len);
        group->id_len = id_len;
        group->sum = sum;
        group->started_ms = now_ms;
    }
    group->parts[seq] = (part_t){ .data = copy, .len = len };
    group->received++;
    group->bytes += len;
    return FEISHU_PARTS_PENDING;
}
