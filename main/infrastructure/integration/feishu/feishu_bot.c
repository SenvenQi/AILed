#include "feishu_bot.h"
#include "feishu_message_event.h"
#include "feishu_ws_frame.h"
#include "feishu_event_parts.h"
#include "message_bus.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_http_client.h"
#include "esp_websocket_client.h"
#include "esp_crt_bundle.h"
#include "esp_timer.h"
#include "esp_event.h"
#include "mbedtls/base64.h"
#include "mbedtls/sha256.h"
#include "nvs.h"
#include "cJSON.h"

static const char *TAG = "feishu";

#define FEISHU_API_BASE         "https://open.feishu.cn/open-apis"
#define FEISHU_AUTH_URL         FEISHU_API_BASE "/auth/v3/tenant_access_token/internal"
#define FEISHU_SEND_MSG_URL     FEISHU_API_BASE "/im/v1/messages"
#define FEISHU_REPLY_MSG_URL    FEISHU_API_BASE "/im/v1/messages/%s/reply"
#define FEISHU_WS_CONFIG_URL    "https://open.feishu.cn/callback/ws/endpoint"

static char s_app_id[64] = {0};
static char s_app_secret[128] = {0};
static char s_tenant_token[512] = {0};
static int64_t s_token_expire_time = 0;

static esp_websocket_client_handle_t s_ws_client = NULL;
static TaskHandle_t s_ws_task = NULL;
static char s_ws_url[512] = {0};
static atomic_int s_ws_ping_interval_ms = 120000;
static int s_ws_reconnect_interval_ms = 30000;
static int s_ws_reconnect_nonce_ms = 30000;
static int s_ws_service_id = 0;
/* Task notification bits for a single WebSocket session. */
#define WS_CONNECTED_BIT (1U << 0)
#define WS_ENDED_BIT     (1U << 1)

typedef struct {
    char *buf;
    size_t len;
    size_t cap;
} http_resp_t;

static esp_err_t http_event_handler(esp_http_client_event_t *evt)
{
    http_resp_t *resp = (http_resp_t *)evt->user_data;
    if (evt->event_id == HTTP_EVENT_ON_DATA) {
        if (resp->len + evt->data_len >= resp->cap) {
            size_t new_cap = resp->cap * 2;
            if (new_cap < resp->len + evt->data_len + 1) {
                new_cap = resp->len + evt->data_len + 1;
            }
            char *tmp = realloc(resp->buf, new_cap);
            if (!tmp) return ESP_ERR_NO_MEM;
            resp->buf = tmp;
            resp->cap = new_cap;
        }
        memcpy(resp->buf + resp->len, evt->data, evt->data_len);
        resp->len += evt->data_len;
        resp->buf[resp->len] = '\0';
    }
    return ESP_OK;
}

typedef struct {
    char key[32];
    char value[128];
} ws_header_t;

typedef struct {
    uint64_t seq_id;
    uint64_t log_id;
    int32_t service;
    int32_t method;
    ws_header_t headers[1];
    size_t header_count;
} ws_frame_t;

static bool pb_write_varint(uint8_t *buf, size_t cap, size_t *pos, uint64_t value)
{
    do {
        if (*pos >= cap) return false;
        uint8_t byte = (uint8_t)(value & 0x7F);
        value >>= 7;
        if (value) byte |= 0x80;
        buf[(*pos)++] = byte;
    } while (value);
    return true;
}

static bool pb_write_tag(uint8_t *buf, size_t cap, size_t *pos, uint32_t field, uint8_t wt)
{
    return pb_write_varint(buf, cap, pos, ((uint64_t)field << 3) | wt);
}

static bool pb_write_bytes(uint8_t *buf, size_t cap, size_t *pos, uint32_t field, const uint8_t *data, size_t len)
{
    if (!pb_write_tag(buf, cap, pos, field, 2)) return false;
    if (!pb_write_varint(buf, cap, pos, len)) return false;
    if (len > cap - *pos) return false;
    memcpy(buf + *pos, data, len);
    *pos += len;
    return true;
}

static bool pb_write_string(uint8_t *buf, size_t cap, size_t *pos, uint32_t field, const char *s)
{
    return pb_write_bytes(buf, cap, pos, field, (const uint8_t *)s, strlen(s));
}

static bool ws_encode_header(uint8_t *dst, size_t cap, size_t *out_len, const char *key, const char *value)
{
    size_t pos = 0;
    if (!pb_write_string(dst, cap, &pos, 1, key)) return false;
    if (!pb_write_string(dst, cap, &pos, 2, value)) return false;
    *out_len = pos;
    return true;
}

static int ws_send_frame(const ws_frame_t *f, const uint8_t *payload, size_t payload_len, TickType_t timeout)
{
    const size_t out_cap = 2048;
    uint8_t *out = heap_caps_malloc(out_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!out) return -1;
    size_t pos = 0;
    if (!pb_write_tag(out, out_cap, &pos, 1, 0) || !pb_write_varint(out, out_cap, &pos, f->seq_id)) { free(out); return -1; }
    if (!pb_write_tag(out, out_cap, &pos, 2, 0) || !pb_write_varint(out, out_cap, &pos, f->log_id)) { free(out); return -1; }
    if (!pb_write_tag(out, out_cap, &pos, 3, 0) || !pb_write_varint(out, out_cap, &pos, (uint32_t)f->service)) { free(out); return -1; }
    if (!pb_write_tag(out, out_cap, &pos, 4, 0) || !pb_write_varint(out, out_cap, &pos, (uint32_t)f->method)) { free(out); return -1; }

    for (size_t i = 0; i < f->header_count; i++) {
        uint8_t hb[256];
        size_t hlen = 0;
        if (!ws_encode_header(hb, sizeof(hb), &hlen, f->headers[i].key, f->headers[i].value)) { free(out); return -1; }
        if (!pb_write_bytes(out, out_cap, &pos, 5, hb, hlen)) { free(out); return -1; }
    }
    if (payload && payload_len > 0) {
        if (!pb_write_bytes(out, out_cap, &pos, 8, payload, payload_len)) { free(out); return -1; }
    }
    int ret = esp_websocket_client_send_bin(s_ws_client, (const char *)out, pos, timeout);
    free(out);
    return ret == (int)pos ? ret : -1;
}

static esp_err_t feishu_get_tenant_token(void)
{
    if (s_app_id[0] == '\0' || s_app_secret[0] == '\0') {
        ESP_LOGW(TAG, "No Feishu credentials configured");
        return ESP_ERR_INVALID_STATE;
    }

    int64_t now = esp_timer_get_time() / 1000000LL;
    if (s_tenant_token[0] != '\0' && s_token_expire_time > now + 300) {
        return ESP_OK;
    }

    cJSON *body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "app_id", s_app_id);
    cJSON_AddStringToObject(body, "app_secret", s_app_secret);
    char *json_str = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (!json_str) return ESP_ERR_NO_MEM;

    http_resp_t resp = { .buf = calloc(1, 2048), .len = 0, .cap = 2048 };
    if (!resp.buf) { free(json_str); return ESP_ERR_NO_MEM; }

    esp_http_client_config_t config = {
        .url = FEISHU_AUTH_URL,
        .event_handler = http_event_handler,
        .user_data = &resp,
        .timeout_ms = 10000,
        .buffer_size = 2048,
        .buffer_size_tx = 2048,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) { free(json_str); free(resp.buf); return ESP_FAIL; }

    esp_http_client_set_method(client, HTTP_METHOD_POST);
    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_post_field(client, json_str, strlen(json_str));

    esp_err_t err = esp_http_client_perform(client);
    esp_http_client_cleanup(client);
    free(json_str);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Token request HTTP failed: %s", esp_err_to_name(err));
        free(resp.buf);
        return err;
    }

    cJSON *root = cJSON_Parse(resp.buf);
    free(resp.buf);
    if (!root) { ESP_LOGE(TAG, "Failed to parse token response"); return ESP_FAIL; }

    cJSON *code = cJSON_GetObjectItem(root, "code");
    if (!code || code->valueint != 0) {
        ESP_LOGE(TAG, "Token request failed: code=%d", code ? code->valueint : -1);
        cJSON_Delete(root);
        return ESP_FAIL;
    }

    cJSON *token = cJSON_GetObjectItem(root, "tenant_access_token");
    cJSON *expire = cJSON_GetObjectItem(root, "expire");

    if (token && cJSON_IsString(token)) {
        strncpy(s_tenant_token, token->valuestring, sizeof(s_tenant_token) - 1);
        s_token_expire_time = now + (expire ? expire->valueint : 7200) - 300;
        ESP_LOGI(TAG, "Got tenant access token (expires in %ds)", expire ? expire->valueint : 7200);
    }

    cJSON_Delete(root);
    return ESP_OK;
}

static char *feishu_api_call(const char *url, const char *method, const char *post_data)
{
    if (feishu_get_tenant_token() != ESP_OK) return NULL;

    http_resp_t resp = { .buf = calloc(1, 4096), .len = 0, .cap = 4096 };
    if (!resp.buf) return NULL;

    esp_http_client_config_t config = {
        .url = url,
        .event_handler = http_event_handler,
        .user_data = &resp,
        .timeout_ms = 15000,
        .buffer_size = 2048,
        .buffer_size_tx = 2048,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) { free(resp.buf); return NULL; }

    char *auth_header = heap_caps_malloc(600, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!auth_header) { esp_http_client_cleanup(client); free(resp.buf); return NULL; }
    snprintf(auth_header, 600, "Bearer %s", s_tenant_token);
    esp_http_client_set_header(client, "Authorization", auth_header);
    esp_http_client_set_header(client, "Content-Type", "application/json; charset=utf-8");

    if (strcmp(method, "POST") == 0) {
        esp_http_client_set_method(client, HTTP_METHOD_POST);
        if (post_data) {
            esp_http_client_set_post_field(client, post_data, strlen(post_data));
        }
    }

    esp_err_t err = esp_http_client_perform(client);
    esp_http_client_cleanup(client);
    free(auth_header);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "API call failed: %s", esp_err_to_name(err));
        free(resp.buf);
        return NULL;
    }

    return resp.buf;
}

static bool parse_query_param(const char *url, const char *key, char *out, size_t out_size)
{
    const char *q = strchr(url, '?');
    if (!q) return false;
    q++;
    size_t key_len = strlen(key);
    while (*q) {
        const char *eq = strchr(q, '=');
        if (!eq) break;
        const char *amp = strchr(eq + 1, '&');
        size_t name_len = (size_t)(eq - q);
        if (name_len == key_len && strncmp(q, key, key_len) == 0) {
            size_t val_len = amp ? (size_t)(amp - (eq + 1)) : strlen(eq + 1);
            size_t n = (val_len < out_size - 1) ? val_len : out_size - 1;
            memcpy(out, eq + 1, n);
            out[n] = '\0';
            return true;
        }
        if (!amp) break;
        q = amp + 1;
    }
    return false;
}

static esp_err_t feishu_pull_ws_config(void)
{
    cJSON *body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "AppID", s_app_id);
    cJSON_AddStringToObject(body, "AppSecret", s_app_secret);
    char *json_str = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (!json_str) return ESP_ERR_NO_MEM;

    http_resp_t resp = { .buf = calloc(1, 4096), .len = 0, .cap = 4096 };
    if (!resp.buf) {
        free(json_str);
        return ESP_ERR_NO_MEM;
    }

    esp_http_client_config_t config = {
        .url = FEISHU_WS_CONFIG_URL,
        .event_handler = http_event_handler,
        .user_data = &resp,
        .timeout_ms = 15000,
        .buffer_size = 2048,
        .buffer_size_tx = 1024,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        free(json_str);
        free(resp.buf);
        return ESP_FAIL;
    }

    esp_http_client_set_method(client, HTTP_METHOD_POST);
    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_header(client, "locale", "zh");
    esp_http_client_set_post_field(client, json_str, strlen(json_str));
    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    free(json_str);

    if (err != ESP_OK || status != 200) {
        ESP_LOGE(TAG, "WS config request failed: err=%s http=%d", esp_err_to_name(err), status);
        free(resp.buf);
        return ESP_FAIL;
    }

    cJSON *root = cJSON_Parse(resp.buf);
    free(resp.buf);
    if (!root) return ESP_FAIL;

    cJSON *code = cJSON_GetObjectItem(root, "code");
    cJSON *data = cJSON_GetObjectItem(root, "data");
    cJSON *url_j = data ? cJSON_GetObjectItem(data, "URL") : NULL;
    cJSON *ccfg = data ? cJSON_GetObjectItem(data, "ClientConfig") : NULL;
    if (!code || code->valueint != 0 || !url_j || !cJSON_IsString(url_j)) {
        ESP_LOGE(TAG, "Invalid WS config response");
        cJSON_Delete(root);
        return ESP_FAIL;
    }

    strncpy(s_ws_url, url_j->valuestring, sizeof(s_ws_url) - 1);
    char sid[24] = {0};
    if (parse_query_param(s_ws_url, "service_id", sid, sizeof(sid))) {
        s_ws_service_id = atoi(sid);
    }
    if (ccfg) {
        cJSON *pi = cJSON_GetObjectItem(ccfg, "PingInterval");
        cJSON *ri = cJSON_GetObjectItem(ccfg, "ReconnectInterval");
        cJSON *rn = cJSON_GetObjectItem(ccfg, "ReconnectNonce");
        if (pi && cJSON_IsNumber(pi)) s_ws_ping_interval_ms = pi->valueint * 1000;
        if (ri && cJSON_IsNumber(ri)) s_ws_reconnect_interval_ms = ri->valueint * 1000;
        if (rn && cJSON_IsNumber(rn)) s_ws_reconnect_nonce_ms = rn->valueint * 1000;
    }
    cJSON_Delete(root);
    ESP_LOGI(TAG, "WS config ready: service_id=%d ping=%dms", s_ws_service_id, s_ws_ping_interval_ms);
    return ESP_OK;
}

static bool enqueue_user_message(const char *payload)
{
    return msg_bus_publish(MSG_TYPE_USER_INPUT, payload, 0) == ESP_OK;
}

static void feishu_handle_ws_frame(const uint8_t *buf, size_t len)
{
    feishu_ws_frame_t frame;
    if (!feishu_ws_parse_frame(buf, len, &frame)) {
        ESP_LOGW(TAG, "WS frame parse failed");
        return;
    }

    if (frame.method == 0) {
        if (frame.type == FEISHU_WS_PONG && frame.payload && frame.payload_len > 0) {
            cJSON *cfg = cJSON_ParseWithLength((const char *)frame.payload, frame.payload_len);
            if (cfg) {
                cJSON *pi = cJSON_GetObjectItem(cfg, "PingInterval");
                if (pi && cJSON_IsNumber(pi)) s_ws_ping_interval_ms = pi->valueint * 1000;
                cJSON_Delete(cfg);
            }
        }
        return;
    }
    if (frame.method != 1 || frame.type != FEISHU_WS_EVENT) return;
    if (!frame.payload || frame.payload_len == 0) return;

    const uint8_t *payload = frame.payload;
    size_t payload_len = frame.payload_len;
    uint8_t *joined = NULL;
    feishu_parts_result_t parts = FEISHU_PARTS_COMPLETE;
    if (frame.sum > 1) {
        parts = feishu_event_parts_add(frame.message_id, frame.message_id_len, frame.sum, frame.seq,
                                       payload, payload_len, esp_timer_get_time() / 1000,
                                       &joined, &payload_len);
        if (parts == FEISHU_PARTS_PENDING) return;
        payload = joined;
    }

    int code = 200;
    if (parts == FEISHU_PARTS_COMPLETE) {
        code = feishu_message_event_handle((const char *)payload, payload_len, enqueue_user_message);
    } else if (parts == FEISHU_PARTS_BUSY) {
        code = 500;
    } else {
        ESP_LOGW(TAG, "Ignoring invalid Feishu event fragments");
    }
    free(joined);

    size_t ack_len;
    uint8_t *ack = feishu_ws_build_ack(&frame, code == 200, &ack_len);
    if (!ack || esp_websocket_client_send_bin(s_ws_client, (const char *)ack, (int)ack_len,
                                              pdMS_TO_TICKS(1000)) != (int)ack_len) {
        ESP_LOGW(TAG, "Could not acknowledge Feishu event");
    }
    free(ack);
}

static void feishu_ws_event_handler(void *arg, esp_event_base_t base, int32_t event_id, void *event_data)
{
    TaskHandle_t owner = (TaskHandle_t)arg;
    (void)base;
    esp_websocket_event_data_t *e = (esp_websocket_event_data_t *)event_data;
    static uint8_t *rx_buf = NULL;
    static size_t rx_cap = 0;
    if (event_id == WEBSOCKET_EVENT_CONNECTED) {
        feishu_event_parts_clear();
        xTaskNotify(owner, WS_CONNECTED_BIT, eSetBits);
        ESP_LOGI(TAG, "Feishu WS connected");
    } else if (event_id == WEBSOCKET_EVENT_DISCONNECTED || event_id == WEBSOCKET_EVENT_CLOSED) {
        feishu_event_parts_clear();
        free(rx_buf);
        rx_buf = NULL;
        rx_cap = 0;
        xTaskNotify(owner, WS_ENDED_BIT, eSetBits);
        ESP_LOGW(TAG, "Feishu WS disconnected");
    } else if (event_id == WEBSOCKET_EVENT_DATA) {
        if (e->op_code != WS_TRANSPORT_OPCODES_BINARY) return;
        size_t need = e->payload_offset + e->data_len;
        if (e->payload_offset == 0) {
            if (rx_buf) free(rx_buf);
            rx_cap = (e->payload_len > need) ? e->payload_len : need;
            rx_buf = malloc(rx_cap);
            if (!rx_buf) return;
        } else if (!rx_buf || need > rx_cap) {
            return;
        }
        memcpy(rx_buf + e->payload_offset, e->data_ptr, e->data_len);
        if (need >= e->payload_len) {
            feishu_handle_ws_frame(rx_buf, e->payload_len);
            free(rx_buf);
            rx_buf = NULL;
            rx_cap = 0;
        }
    }
}

static void feishu_wait_ws_session(void)
{
    uint32_t events = 0;
    /* start() only launches the client task. Give DNS, TLS and the upgrade time to finish. */
    if (!xTaskNotifyWait(0, UINT32_MAX, &events, pdMS_TO_TICKS(30000))) {
        ESP_LOGW(TAG, "Feishu WS handshake timed out");
        return;
    }
    int64_t last_ping_ms = esp_timer_get_time() / 1000;
    while (!(events & WS_ENDED_BIT)) {
        if (xTaskNotifyWait(0, UINT32_MAX, &events, pdMS_TO_TICKS(200)) == pdTRUE) {
            continue;
        }
        int64_t now_ms = esp_timer_get_time() / 1000;
        int interval_ms = atomic_load(&s_ws_ping_interval_ms);
        if (now_ms - last_ping_ms < (interval_ms > 0 ? interval_ms : 120000)) {
            continue;
        }
        ws_frame_t ping = {
            .service = s_ws_service_id,
            .headers = {{.key = "type", .value = "ping"}},
            .header_count = 1,
        };
        ws_send_frame(&ping, NULL, 0, pdMS_TO_TICKS(1000));
        last_ping_ms = now_ms;
    }
}

static void feishu_ws_task(void *arg)
{
    (void)arg;
    TaskHandle_t owner = xTaskGetCurrentTaskHandle();
    while (1) {
        if (feishu_pull_ws_config() != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }

        esp_websocket_client_config_t ws_cfg = {
            .uri = s_ws_url,
            .buffer_size = 2048,
            .task_stack = FEISHU_WS_INNER_STACK,
            .reconnect_timeout_ms = s_ws_reconnect_interval_ms,
            .network_timeout_ms = 10000,
            .disable_auto_reconnect = true,
            .crt_bundle_attach = esp_crt_bundle_attach,
        };

        s_ws_client = esp_websocket_client_init(&ws_cfg);
        if (!s_ws_client) {
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }
        uint32_t stale_events;
        xTaskNotifyWait(0, UINT32_MAX, &stale_events, 0);
        esp_err_t err = esp_websocket_register_events(s_ws_client, WEBSOCKET_EVENT_ANY, feishu_ws_event_handler, owner);
        if (err == ESP_OK) {
            err = esp_websocket_client_start(s_ws_client);
        }
        if (err == ESP_OK) {
            feishu_wait_ws_session();
        } else {
            ESP_LOGW(TAG, "Feishu WS start failed: %s", esp_err_to_name(err));
        }
        esp_websocket_client_destroy(s_ws_client);
        s_ws_client = NULL;
        int backoff_ms = s_ws_reconnect_interval_ms > 0 ? s_ws_reconnect_interval_ms : 3000;
        vTaskDelay(pdMS_TO_TICKS(backoff_ms));
    }
}

esp_err_t feishu_bot_init(void)
{
    nvs_handle_t nvs;
    bool loaded = false;

    if (nvs_open(FEISHU_NVS_NAMESPACE, NVS_READONLY, &nvs) == ESP_OK) {
        char tmp_id[64] = {0};
        char tmp_secret[128] = {0};
        size_t len_id = sizeof(tmp_id);
        size_t len_secret = sizeof(tmp_secret);

        if (nvs_get_str(nvs, FEISHU_NVS_KEY_APP_ID, tmp_id, &len_id) == ESP_OK &&
            nvs_get_str(nvs, FEISHU_NVS_KEY_APP_SEC, tmp_secret, &len_secret) == ESP_OK &&
            tmp_id[0] && tmp_secret[0]) {
            strncpy(s_app_id, tmp_id, sizeof(s_app_id) - 1);
            strncpy(s_app_secret, tmp_secret, sizeof(s_app_secret) - 1);
            loaded = true;
        }
        nvs_close(nvs);
    }

    if (!loaded) {
        strncpy(s_app_id, FEISHU_DEFAULT_APP_ID, sizeof(s_app_id) - 1);
        strncpy(s_app_secret, FEISHU_DEFAULT_APP_SEC, sizeof(s_app_secret) - 1);
        feishu_set_credentials(s_app_id, s_app_secret);
        ESP_LOGI(TAG, "Feishu default credentials saved to NVS");
    }

    ESP_LOGI(TAG, "Feishu credentials ready (app_id=%.8s...)", s_app_id);
    return ESP_OK;
}

esp_err_t feishu_bot_start(void)
{
    if (s_app_id[0] == '\0' || s_app_secret[0] == '\0') {
        ESP_LOGW(TAG, "Feishu not configured, skipping WebSocket start");
        return ESP_OK;
    }
    if (s_ws_task) {
        ESP_LOGW(TAG, "Feishu WebSocket task already running");
        return ESP_OK;
    }
    BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(
        feishu_ws_task,
        "feishu_ws",
        FEISHU_WS_STACK,
        NULL,
        FEISHU_WS_PRIO,
        &s_ws_task,
        FEISHU_WS_CORE,
        MALLOC_CAP_SPIRAM);
    if (ok != pdPASS) {
        s_ws_task = NULL;
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "Feishu WebSocket mode enabled");
    return ESP_OK;
}

esp_err_t feishu_send_message(const char *chat_id, const char *text)
{
    if (s_app_id[0] == '\0' || s_app_secret[0] == '\0') {
        ESP_LOGW(TAG, "Cannot send: no credentials configured");
        return ESP_ERR_INVALID_STATE;
    }

    const char *id_type = "chat_id";
    if (strncmp(chat_id, "ou_", 3) == 0) {
        id_type = "open_id";
    }

    char url[256];
    snprintf(url, sizeof(url), "%s?receive_id_type=%s", FEISHU_SEND_MSG_URL, id_type);

    size_t text_len = strlen(text);
    size_t offset = 0;
    int all_ok = 1;

    while (offset < text_len) {
        size_t chunk = text_len - offset;
        if (chunk > FEISHU_MAX_MSG_LEN) {
            chunk = FEISHU_MAX_MSG_LEN;
        }

        char *segment = malloc(chunk + 1);
        if (!segment) return ESP_ERR_NO_MEM;
        memcpy(segment, text + offset, chunk);
        segment[chunk] = '\0';

        cJSON *content = cJSON_CreateObject();
        cJSON_AddStringToObject(content, "text", segment);
        char *content_str = cJSON_PrintUnformatted(content);
        cJSON_Delete(content);
        free(segment);

        if (!content_str) { offset += chunk; all_ok = 0; continue; }

        cJSON *body = cJSON_CreateObject();
        cJSON_AddStringToObject(body, "receive_id", chat_id);
        cJSON_AddStringToObject(body, "msg_type", "text");
        cJSON_AddStringToObject(body, "content", content_str);
        free(content_str);

        char *json_str = cJSON_PrintUnformatted(body);
        cJSON_Delete(body);

        if (json_str) {
            char *resp = feishu_api_call(url, "POST", json_str);
            free(json_str);

            if (resp) {
                cJSON *root = cJSON_Parse(resp);
                if (root) {
                    cJSON *code_j = cJSON_GetObjectItem(root, "code");
                    if (code_j && code_j->valueint != 0) {
                        cJSON *msg = cJSON_GetObjectItem(root, "msg");
                        ESP_LOGW(TAG, "Send failed: code=%d, msg=%s", code_j->valueint, msg ? msg->valuestring : "unknown");
                        all_ok = 0;
                    } else {
                        ESP_LOGI(TAG, "Sent to %s (%d bytes)", chat_id, (int)chunk);
                    }
                    cJSON_Delete(root);
                }
                free(resp);
            } else {
                ESP_LOGE(TAG, "Failed to send message chunk");
                all_ok = 0;
            }
        }

        offset += chunk;
    }

    return all_ok ? ESP_OK : ESP_FAIL;
}

esp_err_t feishu_reply_message(const char *message_id, const char *text)
{
    if (!message_id || !message_id[0] || !text) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_app_id[0] == '\0' || s_app_secret[0] == '\0') {
        return ESP_ERR_INVALID_STATE;
    }

    // One logical reply per source message. The API accepts up to 50 characters
    // and suppresses duplicate requests with the same uuid for one hour.
    unsigned char digest[32];
    unsigned char uuid[45]; // Base64 of the full SHA-256 digest plus NUL
    size_t uuid_len;
    if (mbedtls_sha256((const unsigned char *)message_id, strlen(message_id), digest, 0) != 0 ||
        mbedtls_base64_encode(uuid, sizeof(uuid), &uuid_len, digest, sizeof(digest)) != 0) {
        return ESP_FAIL;
    }

    cJSON *content = cJSON_CreateObject();
    char *content_str = NULL;
    if (content && cJSON_AddStringToObject(content, "text", text)) {
        content_str = cJSON_PrintUnformatted(content);
    }
    cJSON_Delete(content);
    if (!content_str) return ESP_ERR_NO_MEM;

    cJSON *body = cJSON_CreateObject();
    char *json_str = NULL;
    if (body && cJSON_AddStringToObject(body, "msg_type", "text") &&
        cJSON_AddStringToObject(body, "content", content_str) &&
        cJSON_AddStringToObject(body, "uuid", (const char *)uuid)) {
        json_str = cJSON_PrintUnformatted(body);
    }
    free(content_str);
    cJSON_Delete(body);
    if (!json_str) return ESP_ERR_NO_MEM;

    char *url = NULL;
    if (asprintf(&url, FEISHU_REPLY_MSG_URL, message_id) < 0) {
        free(json_str);
        return ESP_ERR_NO_MEM;
    }
    char *resp = feishu_api_call(url, "POST", json_str);
    free(url);
    free(json_str);

    esp_err_t ret = ESP_FAIL;
    if (resp) {
        cJSON *root = cJSON_Parse(resp);
        if (root) {
            cJSON *code_j = cJSON_GetObjectItem(root, "code");
            if (cJSON_IsNumber(code_j) && code_j->valuedouble == 0) {
                ret = ESP_OK;
            } else {
                cJSON *msg = cJSON_GetObjectItem(root, "msg");
                ESP_LOGW(TAG, "Reply failed: code=%d, msg=%s",
                         cJSON_IsNumber(code_j) ? code_j->valueint : -1,
                         cJSON_IsString(msg) ? msg->valuestring : "unknown");
            }
            cJSON_Delete(root);
        }
        free(resp);
    }

    return ret;
}

esp_err_t feishu_set_credentials(const char *app_id, const char *app_secret)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(FEISHU_NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;

    nvs_set_str(nvs, FEISHU_NVS_KEY_APP_ID, app_id);
    nvs_set_str(nvs, FEISHU_NVS_KEY_APP_SEC, app_secret);
    nvs_commit(nvs);
    nvs_close(nvs);

    strncpy(s_app_id, app_id, sizeof(s_app_id) - 1);
    strncpy(s_app_secret, app_secret, sizeof(s_app_secret) - 1);

    s_tenant_token[0] = '\0';
    s_token_expire_time = 0;

    ESP_LOGI(TAG, "Feishu credentials saved");
    return ESP_OK;
}
