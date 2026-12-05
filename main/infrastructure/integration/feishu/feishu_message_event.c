#include "feishu_message_event.h"

#include <string.h>
#include "cJSON.h"

#define RECENT_MESSAGE_COUNT 64

static cJSON *recent_ids[RECENT_MESSAGE_COUNT];
static size_t next_id;

static const char *string_field(const cJSON *object, const char *key)
{
    return cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(object, key));
}

static bool field_equals(const cJSON *object, const char *key, const char *expected)
{
    const char *value = string_field(object, key);
    return value && strcmp(value, expected) == 0;
}

static bool already_queued(const char *id)
{
    for (size_t i = 0; i < RECENT_MESSAGE_COUNT && recent_ids[i]; i++) {
        if (strcmp(recent_ids[i]->valuestring, id) == 0) {
            return true;
        }
    }
    return false;
}

static int queue_text(cJSON *message, bool (*enqueue)(const char *))
{
    cJSON *id_field = cJSON_GetObjectItemCaseSensitive(message, "message_id");
    const char *id = cJSON_GetStringValue(id_field);
    const char *chat = string_field(message, "chat_id");
    const char *content = string_field(message, "content");
    if (!id || !*id || !chat || !*chat || !content || !field_equals(message, "message_type", "text")
            || already_queued(id)) {
        return 200;
    }

    cJSON *inner = cJSON_Parse(content);
    if (!inner) {
        return 500;
    }
    const char *text = string_field(inner, "text");
    if (text && strncmp(text, "@_user_1 ", 9) == 0) {
        text += 9;
    }
    if (text) {
        text += strspn(text, " \t\r\n");
    }
    if (!text || !*text) {
        cJSON_Delete(inner);
        return 200;
    }

    cJSON *request = cJSON_CreateObject();
    char *payload = NULL;
    if (request && cJSON_AddStringToObject(request, "text", text)
            && cJSON_AddStringToObject(request, "chat_id", chat)
            && cJSON_AddStringToObject(request, "message_id", id)
            && cJSON_AddStringToObject(request, "channel", "feishu")) {
        payload = cJSON_PrintUnformatted(request);
    }
    bool accepted = payload && enqueue(payload);
    cJSON_free(payload);
    cJSON_Delete(request);
    cJSON_Delete(inner);

    if (!accepted) {
        return 500;
    }
    // Keep the parsed ID itself, so recording a successful enqueue cannot
    // fail between that side effect and the transport acknowledgement.
    cJSON_Delete(recent_ids[next_id]);
    recent_ids[next_id] = cJSON_DetachItemViaPointer(message, id_field);
    next_id = (next_id + 1) % RECENT_MESSAGE_COUNT;
    return 200;
}

int feishu_message_event_handle(const char *json, size_t len, bool (*enqueue)(const char *))
{
    cJSON *root = cJSON_ParseWithLength(json, len);
    if (!root) {
        return 500;
    }
    const cJSON *header = cJSON_GetObjectItemCaseSensitive(root, "header");
    const cJSON *event = cJSON_GetObjectItemCaseSensitive(root, "event");
    const cJSON *sender = cJSON_GetObjectItemCaseSensitive(event, "sender");
    int code = 200;
    if (field_equals(root, "schema", "2.0") && field_equals(header, "event_type", "im.message.receive_v1")
            && field_equals(sender, "sender_type", "user")) {
        code = queue_text(cJSON_GetObjectItemCaseSensitive(event, "message"), enqueue);
    }
    cJSON_Delete(root);
    return code;
}
