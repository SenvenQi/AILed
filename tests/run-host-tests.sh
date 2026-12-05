#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")/.."
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cc=${CC:-cc}
flags=(-std=gnu11 -Wall -Wextra -Werror -Imain -Imain/infrastructure/integration/feishu)
feishu=main/infrastructure/integration/feishu

if [[ -n ${IDF_PATH:-} && -f "$IDF_PATH/components/json/cJSON/cJSON.c" ]]; then
    cjson=(-I"$IDF_PATH/components/json/cJSON" "$IDF_PATH/components/json/cJSON/cJSON.c" -lm)
else
    cjson_flags=$(pkg-config --cflags --libs libcjson)
    read -ra cjson <<< "$cjson_flags"
fi

"$cc" "${flags[@]}" tests/feishu_message_event_test.c "$feishu/feishu_message_event.c" "${cjson[@]}" -o "$work/event"
"$work/event"
"$cc" "${flags[@]}" -Wl,--wrap=strdup tests/conversation_payload_mapper_test.c \
    main/application/services/conversation_payload_mapper.c "${cjson[@]}" -o "$work/mapper"
"$work/mapper"
"$cc" "${flags[@]}" tests/feishu_ws_frame_test.c "$feishu/feishu_ws_frame.c" -o "$work/frame"
"$work/frame"
"$cc" "${flags[@]}" tests/feishu_event_parts_test.c "$feishu/feishu_event_parts.c" -o "$work/parts"
"$work/parts"
