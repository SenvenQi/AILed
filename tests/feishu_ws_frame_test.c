#include "feishu_ws_frame.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void test_ack_preserves_envelope(void)
{
    uint8_t wire[4096];
    /* A multi-byte sequence ID, log ID, service and method. */
    const uint8_t preamble[] = {0x08, 0xac, 0x02, 0x10, 0xaf, 0x03, 0x18, 1, 0x20, 1};
    memcpy(wire, preamble, sizeof(preamble));
    size_t pos = sizeof(preamble);

    /* 17 routing headers with 128 raw value bytes each. */
    const uint8_t header[] = {0x2a, 0x90, 1, 0x0a, 11, 'i','n','s','t','a','n','c','e','_','i','d', 0x12, 0x80, 1};
    for (unsigned i = 0; i < 17; ++i) {
        memcpy(wire + pos, header, sizeof(header));
        pos += sizeof(header);
        memset(wire + pos, 'a' + i, 128);
        pos += 128;
    }
    const uint8_t type_header[] = {0x2a, 13, 0x12, 5, 'e','v','e','n','t', 0x0a, 4, 't','y','p','e'};
    memcpy(wire + pos, type_header, sizeof(type_header));
    pos += sizeof(type_header);
    size_t prefix = pos;
    /* Repeated singular payload. Protobuf dispatches only the final value. */
    const uint8_t payloads[] = {0x42, 2, 'x', 'x', 0x42, 1, 'y'};
    memcpy(wire + pos, payloads, sizeof(payloads));
    pos += sizeof(payloads);
    /* Unknown varint, fixed32, bytes and fixed64 fields after the payload. */
    const uint8_t tail[] = {0x48, 1, 0x55, 1, 2, 3, 4, 0x5a, 2, 5, 6, 0x61, 0, 1, 2, 3, 4, 5, 6, 7};
    memcpy(wire + pos, tail, sizeof(tail));
    pos += sizeof(tail);
    feishu_ws_frame_t frame;
    assert(feishu_ws_parse_frame(wire, pos, &frame));
    assert(frame.method == 1 && frame.type == FEISHU_WS_EVENT);
    assert(frame.payload_len == 1 && *frame.payload == 'y');
    for (int ok = 0; ok <= 1; ++ok) {
        size_t len = 0;
        uint8_t *ack = feishu_ws_build_ack(&frame, ok, &len);
        assert(ack && len == prefix + 14 + sizeof(tail));
        assert(memcmp(ack, wire, prefix) == 0);
        assert(ack[prefix] == 0x42 && ack[prefix + 1] == 12);
        assert(memcmp(ack + prefix + 2, ok ? "{\"code\":200}" : "{\"code\":500}", 12) == 0);
        assert(memcmp(ack + prefix + 14, tail, sizeof(tail)) == 0);
        free(ack);
    }
}

static void test_fragment_headers(void)
{
    feishu_ws_frame_t frame;
    const uint8_t headers[] = {
        0x2a, 9, 0x0a, 3, 's','u','m', 0x12, 2, '1','2',
        0x2a, 8, 0x0a, 3, 's','e','q', 0x12, 1, '3',
        0x2a, 17, 0x0a, 10, 'm','e','s','s','a','g','e','_','i','d', 0x12, 3, 'i','d','1',
    };
    assert(feishu_ws_parse_frame(headers, sizeof(headers), &frame));
    assert(frame.sum == 12 && frame.seq == 3);
    assert(frame.message_id_len == 3 && memcmp(frame.message_id, "id1", 3) == 0);
    assert(!feishu_ws_parse_frame(headers, 11, &frame)); /* missing seq for multipart */
    uint8_t bad[sizeof(headers)];
    memcpy(bad, headers, sizeof(bad));
    bad[20] = '-';
    assert(!feishu_ws_parse_frame(bad, sizeof(bad), &frame));
    bad[9] = '0';
    bad[10] = '3';
    bad[20] = '3';
    assert(!feishu_ws_parse_frame(bad, sizeof(bad), &frame)); /* seq == sum */
}

static void test_pong_and_malformed(void)
{
    feishu_ws_frame_t frame;
    const uint8_t pong[] = {0x20, 0, 0x2a, 12, 0x0a, 4, 't','y','p','e', 0x12, 4, 'p','o','n','g'};
    assert(feishu_ws_parse_frame(pong, sizeof(pong), &frame));
    assert(frame.method == 0 && frame.type == FEISHU_WS_PONG);
    const uint8_t huge[] = {0x42, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 1};
    const uint8_t overflow[] = {0x42, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 2};
    const uint8_t short_header[] = {0x2a, 2, 0x0a, 8};
    const uint8_t short_fixed[] = {0x49, 1};
    assert(!feishu_ws_parse_frame(huge, sizeof(huge), &frame));
    assert(!feishu_ws_parse_frame(overflow, sizeof(overflow), &frame));
    assert(!feishu_ws_parse_frame(short_header, sizeof(short_header), &frame));
    assert(!feishu_ws_parse_frame(short_fixed, sizeof(short_fixed), &frame));
}

int main(void)
{
    test_ack_preserves_envelope();
    test_fragment_headers();
    test_pong_and_malformed();
    puts("Feishu WebSocket frame tests passed");
    return 0;
}
