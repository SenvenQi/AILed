/* From the repository root, with libcjson-dev installed:
 * cc -std=c11 -Wall -Wextra -Werror -Imain/infrastructure/integration/feishu \
 *    tests/feishu_message_event_test.c main/infrastructure/integration/feishu/feishu_message_event.c \
 *    $(pkg-config --cflags --libs libcjson) -o /tmp/feishu-event-test && /tmp/feishu-event-test
 */
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "feishu_message_event.h"

static const char *expected_message_id;
static unsigned enqueue_attempts;
static unsigned accepted;
static bool queue_full;

static void assert_string_field(const cJSON *object, const char *key, const char *expected)
{
    const char *value = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(object, key));
    assert(value && strcmp(value, expected) == 0);
}

static bool enqueue(const char *payload)
{
    ++enqueue_attempts;
    cJSON *message = cJSON_Parse(payload);
    assert(message);
    assert(expected_message_id);
    assert_string_field(message, "message_id", expected_message_id);
    assert_string_field(message, "chat_id", "oc_room");
    assert_string_field(message, "channel", "feishu");
    assert_string_field(message, "text", "hello");
    cJSON_Delete(message);
    if (queue_full) return false;
    ++accepted;
    return true;
}

static cJSON *new_event(const char *sender_type, const char *message_id)
{
    cJSON *root = cJSON_Parse(
        "{\"schema\":\"2.0\",\"header\":{\"event_type\":\"im.message.receive_v1\",\"event_id\":\"evt-1\"},"
        "\"event\":{\"sender\":{\"sender_id\":{\"open_id\":\"ou_sender\"}},"
        "\"message\":{\"chat_id\":\"oc_room\",\"chat_type\":\"group\",\"message_type\":\"text\","
        "\"content\":\"{\\\"text\\\":\\\"hello\\\"}\"}}}");
    assert(root);
    cJSON *event = cJSON_GetObjectItem(root, "event");
    cJSON *sender = cJSON_GetObjectItem(event, "sender");
    cJSON *message = cJSON_GetObjectItem(event, "message");
    if (sender_type) assert(cJSON_AddStringToObject(sender, "sender_type", sender_type));
    if (message_id) assert(cJSON_AddStringToObject(message, "message_id", message_id));
    return root;
}

static int deliver(const cJSON *root)
{
    char *json = cJSON_PrintUnformatted(root);
    assert(json);
    int ack = feishu_message_event_handle(json, strlen(json), enqueue);
    cJSON_free(json);
    return ack;
}

static void test_redelivery_and_identical_text(void)
{
    cJSON *root = new_event("user", "om_original");
    expected_message_id = "om_original";
    assert(deliver(root) == 200);
    cJSON *header = cJSON_GetObjectItem(root, "header");
    assert(cJSON_SetValuestring(cJSON_GetObjectItem(header, "event_id"), "evt-redelivery"));
    queue_full = true;  // A previously accepted event can still be acknowledged under backpressure.
    for (unsigned i = 0; i < 1000; ++i) assert(deliver(root) == 200);
    queue_full = false;
    cJSON_Delete(root);
    assert(enqueue_attempts == 1 && accepted == 1);

    root = new_event("user", "om_another");
    expected_message_id = "om_another";
    assert(deliver(root) == 200);
    cJSON_Delete(root);
    assert(enqueue_attempts == 2 && accepted == 2);
}

static void test_bot_echo_chain(void)
{
    unsigned before = enqueue_attempts;
    cJSON *root = new_event("user", "om_starts_chat");
    expected_message_id = "om_starts_chat";
    assert(deliver(root) == 200);
    cJSON_Delete(root);

    expected_message_id = NULL;
    for (unsigned i = 0; i < 128; ++i) {
        char reply_id[32];
        snprintf(reply_id, sizeof(reply_id), "om_fresh_bot_reply_%u", i);
        root = new_event("bot", reply_id);
        assert(deliver(root) == 200);
        cJSON_Delete(root);
    }
    assert(enqueue_attempts == before + 1);
}

static void assert_ignored(cJSON *root)
{
    unsigned before = enqueue_attempts;
    expected_message_id = NULL;
    assert(deliver(root) == 200);
    assert(enqueue_attempts == before);
    cJSON_Delete(root);
}

static void test_unsupported_events(void)
{
    const char *sender_types[] = {"bot", "app", "unknown", "", NULL};
    for (size_t i = 0; i < sizeof(sender_types) / sizeof(sender_types[0]); ++i) {
        assert_ignored(new_event(sender_types[i], "om_not_user"));
    }
    assert_ignored(new_event("user", NULL));
    assert_ignored(new_event("user", ""));

    cJSON *root = new_event("user", "om_without_header");
    cJSON_DeleteItemFromObject(root, "header");
    assert_ignored(root);

    root = new_event("user", "om_without_schema");
    cJSON_DeleteItemFromObject(root, "schema");
    assert_ignored(root);

    root = new_event("user", "om_old_schema");
    assert(cJSON_SetValuestring(cJSON_GetObjectItem(root, "schema"), "1.0"));
    assert_ignored(root);

    root = new_event("user", "om_unrelated");
    cJSON *header = cJSON_GetObjectItem(root, "header");
    assert(cJSON_SetValuestring(cJSON_GetObjectItem(header, "event_type"), "im.message.recalled_v1"));
    assert_ignored(root);

    root = new_event("user", "om_image");
    cJSON *message = cJSON_GetObjectItem(cJSON_GetObjectItem(root, "event"), "message");
    assert(cJSON_SetValuestring(cJSON_GetObjectItem(message, "message_type"), "image"));
    assert_ignored(root);
}

static void test_queue_recovers(void)
{
    unsigned attempts_before = enqueue_attempts;
    unsigned accepted_before = accepted;
    cJSON *root = new_event("user", "om_queue_full");
    expected_message_id = "om_queue_full";
    queue_full = true;
    assert(deliver(root) == 500);
    assert(accepted == accepted_before);
    queue_full = false;
    assert(deliver(root) == 200);
    assert(deliver(root) == 200);
    cJSON_Delete(root);
    assert(enqueue_attempts == attempts_before + 2 && accepted == accepted_before + 1);
}

int main(void)
{
    test_redelivery_and_identical_text();
    test_bot_echo_chain();
    test_unsupported_events();
    test_queue_recovers();
    puts("Feishu message event tests passed");
    return 0;
}
