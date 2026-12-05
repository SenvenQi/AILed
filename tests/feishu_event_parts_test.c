#include "feishu_event_parts.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static feishu_parts_result_t add(const char *id, size_t sum, size_t seq, const char *part,
                                 int64_t now, const char *expected)
{
    uint8_t *out;
    size_t out_len;
    feishu_parts_result_t result = feishu_event_parts_add(
        (const uint8_t *)id, strlen(id), sum, seq, (const uint8_t *)part,
        strlen(part), now, &out, &out_len);
    if (expected) {
        assert(result == FEISHU_PARTS_COMPLETE);
        assert(out && out_len == strlen(expected) && !memcmp(out, expected, out_len));
    } else {
        assert(result != FEISHU_PARTS_COMPLETE && !out && !out_len);
    }
    free(out);
    return result;
}

int main(void)
{
    /* Interleaved events can arrive in either order (including the last piece first). */
    assert(add("A", 3, 2, "c", 0, NULL) == FEISHU_PARTS_PENDING);
    assert(add("B", 2, 0, "1", 1, NULL) == FEISHU_PARTS_PENDING);
    assert(add("A", 3, 2, "c", 2, NULL) == FEISHU_PARTS_PENDING);
    assert(add("A", 3, 0, "a", 3, NULL) == FEISHU_PARTS_PENDING);
    add("B", 2, 1, "2", 4, "12");
    add("A", 3, 1, "b", 5, "abc");

    /* A full retransmission can complete for the message-ID deduper to ACK it again. */
    assert(add("B", 2, 1, "2", 6, NULL) == FEISHU_PARTS_PENDING);
    add("B", 2, 0, "1", 7, "12");

    /* Conflicting data or an inconsistent fragment count must never be joined. */
    assert(add("A", 2, 0, "a", 8, NULL) == FEISHU_PARTS_PENDING);
    assert(add("A", 2, 0, "b", 9, NULL) == FEISHU_PARTS_INVALID);
    assert(add("A", 2, 1, "c", 10, NULL) == FEISHU_PARTS_PENDING);
    assert(add("A", 3, 0, "d", 11, NULL) == FEISHU_PARTS_INVALID);
    assert(add("", 2, 0, "x", 12, NULL) == FEISHU_PARTS_INVALID);
    assert(add("A", 2, 2, "x", 12, NULL) == FEISHU_PARTS_INVALID);
    assert(add("A", 65, 0, "x", 12, NULL) == FEISHU_PARTS_INVALID);

    /* A duplicate cannot keep an abandoned assembly alive indefinitely. */
    assert(add("A", 2, 0, "old", 100, NULL) == FEISHU_PARTS_PENDING);
    assert(add("B", 2, 0, "old", 100, NULL) == FEISHU_PARTS_PENDING);
    assert(add("C", 2, 0, "old", 100, NULL) == FEISHU_PARTS_PENDING);
    assert(add("D", 2, 0, "old", 100, NULL) == FEISHU_PARTS_PENDING);
    assert(add("E", 2, 0, "new", 101, NULL) == FEISHU_PARTS_BUSY);
    assert(add("A", 2, 0, "old", 30099, NULL) == FEISHU_PARTS_PENDING);
    assert(add("A", 2, 1, "!", 30100, NULL) == FEISHU_PARTS_PENDING);
    add("A", 2, 0, "NEW", 30101, "NEW!");
    assert(add("E", 2, 0, "new", 30102, NULL) == FEISHU_PARTS_PENDING);

    /* Disconnect removes incomplete events whose transport IDs might be reused. */
    feishu_event_parts_clear();
    assert(add("E", 2, 1, "two", 30103, NULL) == FEISHU_PARTS_PENDING);
    add("E", 2, 0, "one", 30104, "onetwo");

    uint8_t *out;
    size_t out_len;
    const size_t cap = 256U * 1024U;
    uint8_t *bytes = calloc(1, cap);
    assert(bytes);
    assert(feishu_event_parts_add((const uint8_t *)"A", 1, 2, 0, bytes, cap, 31000,
                                  &out, &out_len) == FEISHU_PARTS_PENDING);
    assert(add("B", 3, 0, "x", 31000, NULL) == FEISHU_PARTS_BUSY);
    assert(add("A", 2, 1, "x", 31001, NULL) == FEISHU_PARTS_INVALID);
    assert(add("B", 3, 0, "x", 31002, NULL) == FEISHU_PARTS_PENDING);
    free(bytes);
    feishu_event_parts_clear();
    puts("Feishu multipart event regression checks passed");
}
