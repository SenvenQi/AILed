#include <assert.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "application/services/conversation_payload_mapper.h"

// Link with -Wl,--wrap=strdup to inject failures into the mapper's field copies.
char *__real_strdup(const char *value);
static const char *fail_copy;

char *__wrap_strdup(const char *value)
{
    return fail_copy && strcmp(value, fail_copy) == 0 ? NULL : __real_strdup(value);
}

static size_t allocations;
static size_t fail_at;

static void *test_malloc(size_t size)
{
    return ++allocations == fail_at ? NULL : malloc(size);
}

int main(void)
{
    const char *input = "{\"text\":\"question\",\"chat_id\":\"chat\",\"message_id\":\"source\"}";
    const char *values[] = {"question", "chat", "source"};
    conversation_user_input_t parsed;
    for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); i++) {
        fail_copy = values[i];
        assert(!conversation_parse_user_input(input, &parsed));
        assert(!parsed.text && !parsed.chat_id && !parsed.message_id);
    }
    fail_copy = NULL;
    assert(conversation_parse_user_input(input, &parsed));
    assert(strcmp(parsed.message_id, "source") == 0);
    conversation_free_user_input(&parsed);

    cJSON_Hooks hooks = {.malloc_fn = test_malloc, .free_fn = free};
    cJSON_InitHooks(&hooks);
    char *payload = conversation_build_ai_response_payload("answer", "chat", "source");
    assert(payload);
    size_t allocation_count = allocations;
    free(payload);
    for (fail_at = 1; fail_at <= allocation_count; fail_at++) {
        allocations = 0;
        assert(conversation_build_ai_response_payload("answer", "chat", "source") == NULL);
    }
    cJSON_InitHooks(NULL);

    assert(conversation_parse_user_input("{\"text\":\"question\",\"chat_id\":\"chat\"}", &parsed));
    assert(!parsed.message_id && strcmp(parsed.chat_id, "chat") == 0);
    payload = conversation_build_ai_response_payload("answer", parsed.chat_id, parsed.message_id);
    const char *text, *chat_id, *message_id;
    void *root;
    assert(conversation_extract_ai_response_route(payload, &text, &chat_id, &message_id, &root));
    assert(strcmp(text, "answer") == 0 && strcmp(chat_id, "chat") == 0 && !*message_id);
    conversation_release_json_root(root);
    free(payload);
    conversation_free_user_input(&parsed);
    return 0;
}
