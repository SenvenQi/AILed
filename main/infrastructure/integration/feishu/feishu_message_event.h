#pragma once

#include <stdbool.h>
#include <stddef.h>

// Called serially by the Feishu WebSocket event task. A 200 acknowledges an
// accepted or ignored event. A 500 lets Feishu retry a transient failure.
int feishu_message_event_handle(const char *json, size_t len, bool (*enqueue)(const char *payload));
