#include "web.h"
#include "config_store.h"
#include "monitor.h"
#include "network.h"
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/data/json.h>
#include <zephyr/kernel.h>
#include <zephyr/net/http/server.h>
#include <zephyr/net/http/service.h>
#include <zephyr/version.h>

static uint16_t port = 80;
HTTP_SERVICE_DEFINE(monitor_service, "0.0.0.0", &port, 3, 4, NULL, NULL, NULL);
static const uint8_t index_gz[] = {
#include "index.html.gz.inc"
};
static struct http_resource_detail_static index_detail = {
    .common = {.type = HTTP_RESOURCE_TYPE_STATIC, .bitmask_of_supported_http_methods = BIT(HTTP_GET),
               .content_type = "text/html; charset=utf-8", .content_encoding = "gzip"},
    .static_data = index_gz, .static_data_len = sizeof(index_gz)
};
HTTP_RESOURCE_DEFINE(index_resource, monitor_service, "/", &index_detail);
static const struct http_header no_cache[] = {{.name = "Cache-Control", .value = "no-store"}};
static char status_body[2048];
static char *history_body, *csv_body;
static struct sample_record *history_snapshot;
static atomic_t ready;

static void response(struct http_response_ctx *out, int code, const char *body, size_t length)
{
    out->status = code;
    out->body = (const uint8_t *)body;
    out->body_len = length;
    out->final_chunk = true;
    out->headers = no_cache;
    out->header_count = ARRAY_SIZE(no_cache);
}
static bool terminal(enum http_transaction_status status)
{
    return status == HTTP_SERVER_TRANSACTION_COMPLETE || status == HTTP_SERVER_TRANSACTION_ABORTED;
}
static void count_thread(const struct k_thread *thread, void *data)
{
    ARG_UNUSED(thread);
    (*(unsigned int *)data)++;
}
static int status_handler(struct http_client_ctx *client, enum http_transaction_status status,
    const struct http_request_ctx *request, struct http_response_ctx *out, void *user_data)
{
    ARG_UNUSED(client); ARG_UNUSED(request); ARG_UNUSED(user_data);
    if (status != HTTP_SERVER_REQUEST_DATA_FINAL) return 0;
    if (!atomic_get(&ready)) { response(out, 503, "{}", 2); return 0; }
    struct monitor_snapshot s;
    struct network_snapshot n;
    monitor_snapshot_get(&s);
    network_snapshot_get(&n);
    unsigned int threads = 0;
    k_thread_foreach(count_thread, &threads);
    int length = snprintf(status_body, sizeof(status_body),
        "{\"os\":\"Zephyr " KERNEL_VERSION_STRING "\",\"version\":\"0.2.2\","
        "\"uptime_ms\":%" PRIu64 ",\"samples\":%" PRIu64 ",\"running\":%s,\"period_ms\":%u,"
        "\"stack_unused_bytes\":%u,\"held_bytes\":%u,\"threads\":%u,\"cpu\":0,\"queued\":%u,"
        "\"internal\":{\"scope\":\"kernel_system_heap\",\"total\":%zu,\"free\":%zu,\"used\":%zu,\"max_used\":%zu},"
        "\"psram\":{\"scope\":\"application_heap\",\"physical\":8388608,\"total\":%zu,\"free\":%zu,\"used\":%zu,\"max_used\":%zu},"
        "\"history_count\":%u,\"history_capacity\":%u,\"saved_period_ms\":%u,"
        "\"ssid\":\"%s\",\"ap_ip\":\"%s\",\"sta_ip\":\"%s\",\"clients\":%u}",
        s.uptime_ms, s.samples, s.running ? "true" : "false", s.period_ms,
        s.stack_unused_bytes, s.held_bytes, threads, s.queued,
        s.internal.total, s.internal.free, s.internal.used, s.internal.max_used,
        s.psram.total, s.psram.free, s.psram.used, s.psram.max_used,
        s.history_count, MONITOR_HISTORY_CAPACITY, config_period_get(),
        n.ssid, n.ap_ip, n.sta_ip, n.clients);
    if (length < 0 || length >= sizeof(status_body)) return -ENOMEM;
    response(out, 200, status_body, length);
    return 0;
}
static int history_handler(struct http_client_ctx *client, enum http_transaction_status status,
    const struct http_request_ctx *request, struct http_response_ctx *out, void *user_data)
{
    ARG_UNUSED(client); ARG_UNUSED(request);
    if (status != HTTP_SERVER_REQUEST_DATA_FINAL) return 0;
    if (!atomic_get(&ready)) { response(out, 503, "{}", 2); return 0; }
    bool csv = (uintptr_t)user_data;
    char *body = csv ? csv_body : history_body;
    size_t count = monitor_history_copy(history_snapshot, MONITOR_HISTORY_CAPACITY);
    size_t used = snprintf(body, 16384, csv ? "sequence,uptime_ms,system_heap_free,psram_app_heap_free\r\n" : "{\"records\":[");
    for (size_t i = 0; i < count; ++i) {
        struct sample_record *r = &history_snapshot[i];
        int length;
        if (csv) length = snprintf(body + used, 16384 - used,
            "%" PRIu64 ",%" PRIu64 ",%u,%u\r\n", r->sequence, r->uptime_ms, r->internal_free, r->psram_free);
        else length = snprintf(body + used, 16384 - used,
            "%s[%" PRIu64 ",%" PRIu64 ",%u,%u]", i ? "," : "", r->sequence, r->uptime_ms, r->internal_free, r->psram_free);
        if (length < 0 || length >= 16384 - used) return -ENOMEM;
        used += length;
    }
    if (!csv) { memcpy(body + used, "]}", 2); used += 2; }
    response(out, 200, body, used);
    return 0;
}

struct control_context {
    char body[256]; size_t length; bool overflow;
};
static struct control_context control;
static char control_response[256];
struct action_request { char *action; int value; };
static const struct json_obj_descr action_fields[] = {
    JSON_OBJ_DESCR_PRIM(struct action_request, action, JSON_TOK_STRING),
    JSON_OBJ_DESCR_PRIM(struct action_request, value, JSON_TOK_NUMBER)
};

static int control_handler(struct http_client_ctx *client, enum http_transaction_status status,
    const struct http_request_ctx *request, struct http_response_ctx *out, void *user_data)
{
    ARG_UNUSED(client); ARG_UNUSED(user_data);
    if (terminal(status)) { memset(&control, 0, sizeof(control)); return 0; }
    if (!atomic_get(&ready)) { response(out, 503, "{\"ok\":false}", 12); return 0; }
    if (request->data_len >= sizeof(control.body) - control.length) control.overflow = true;
    if (!control.overflow && request->data_len) {
        memcpy(control.body + control.length, request->data, request->data_len);
        control.length += request->data_len;
    }
    if (status != HTTP_SERVER_REQUEST_DATA_FINAL) return 0;
    if (control.overflow) {
        const char *body = "{\"ok\":false,\"message\":\"Request too large\"}";
        response(out, 413, body, strlen(body)); return 0;
    }
    control.body[control.length] = '\0';
    struct action_request action = {0};
    int64_t parsed = json_obj_parse(control.body, control.length, action_fields, ARRAY_SIZE(action_fields), &action);
    int rc = -EINVAL;
    size_t bytes = 0;
    uint32_t elapsed = 0;
    const char *message = "Invalid request";
    if (parsed >= 0 && (parsed & BIT(0)) && action.action) {
        bool has_value = parsed & BIT(1);
        if (!strcmp(action.action, "start") || !strcmp(action.action, "stop")) {
            rc = monitor_command(action.action, 0); message = "Command queued";
        } else if (!strcmp(action.action, "period") && has_value && action.value >= 100 && action.value <= 10000) {
            rc = monitor_command(action.action, action.value); message = "Command queued";
        } else if (!strcmp(action.action, "save")) {
            struct monitor_snapshot snapshot;
            monitor_snapshot_get(&snapshot);
            rc = config_period_save(snapshot.period_ms); message = "Period saved";
        } else if (!strcmp(action.action, "free")) {
            rc = monitor_memory_action("free", 0, &bytes, &elapsed); message = "Memory released";
        } else if ((!strcmp(action.action, "alloc") || !strcmp(action.action, "test")) &&
                   has_value && action.value >= 1 && action.value <= 4096) {
            rc = monitor_memory_action(action.action, action.value, &bytes, &elapsed);
            message = !strcmp(action.action, "alloc") ? "Memory allocated" : "Memory test passed";
        }
    }
    if (rc) message = rc == -ENOMEM ? "Not enough application PSRAM" :
                      rc == -EALREADY ? "Release the existing buffer first" :
                      rc == -ENOMSG || rc == -EAGAIN ? "Command queue full" : "Invalid request or operation failed";
    int code = !rc ? 200 : rc == -EINVAL ? 400 : rc == -ENOMEM || rc == -EAGAIN || rc == -ENOMSG ? 503 : 409;
    int length = snprintf(control_response, sizeof(control_response),
        "{\"ok\":%s,\"message\":\"%s\",\"bytes\":%zu,\"elapsed_ms\":%u}", rc ? "false" : "true", message, bytes, elapsed);
    response(out, code, control_response, length);
    return 0;
}

static struct { char body[768]; size_t length; bool overflow; } wifi_control;
static char wifi_body[1024];
struct wifi_json {
    char *state, *ssid, *saved_ssid, *ip;
    bool connected, busy, saved, current_saved;
    uint32_t attempts, retry_in_ms;
    int last_error, save_error;
};
static const struct json_obj_descr wifi_fields[] = {
    JSON_OBJ_DESCR_PRIM(struct wifi_json, state, JSON_TOK_STRING),
    JSON_OBJ_DESCR_PRIM(struct wifi_json, ssid, JSON_TOK_STRING),
    JSON_OBJ_DESCR_PRIM(struct wifi_json, saved_ssid, JSON_TOK_STRING),
    JSON_OBJ_DESCR_PRIM(struct wifi_json, ip, JSON_TOK_STRING),
    JSON_OBJ_DESCR_PRIM(struct wifi_json, connected, JSON_TOK_TRUE),
    JSON_OBJ_DESCR_PRIM(struct wifi_json, busy, JSON_TOK_TRUE),
    JSON_OBJ_DESCR_PRIM(struct wifi_json, saved, JSON_TOK_TRUE),
    JSON_OBJ_DESCR_PRIM(struct wifi_json, current_saved, JSON_TOK_TRUE),
    JSON_OBJ_DESCR_PRIM(struct wifi_json, attempts, JSON_TOK_NUMBER),
    JSON_OBJ_DESCR_PRIM(struct wifi_json, retry_in_ms, JSON_TOK_NUMBER),
    JSON_OBJ_DESCR_PRIM(struct wifi_json, last_error, JSON_TOK_NUMBER),
    JSON_OBJ_DESCR_PRIM(struct wifi_json, save_error, JSON_TOK_NUMBER),
};
static int wifi_handler(struct http_client_ctx *client, enum http_transaction_status status,
    const struct http_request_ctx *request, struct http_response_ctx *out, void *user_data)
{
    ARG_UNUSED(user_data);
    if (terminal(status)) { memset(&wifi_control, 0, sizeof(wifi_control)); return 0; }
    if (!atomic_get(&ready)) { response(out, 503, "{}", 2); return 0; }
    if (client->method == HTTP_GET) {
        if (status != HTTP_SERVER_REQUEST_DATA_FINAL) return 0;
        struct wifi_snapshot snapshot;
        network_wifi_get(&snapshot);
        struct wifi_json value = {
            .state = snapshot.state, .ssid = snapshot.ssid, .saved_ssid = snapshot.saved_ssid, .ip = snapshot.ip,
            .connected = snapshot.connected, .busy = snapshot.busy, .saved = snapshot.saved, .current_saved = snapshot.current_saved,
            .attempts = snapshot.attempts, .retry_in_ms = snapshot.retry_in_ms,
            .last_error = snapshot.last_error, .save_error = snapshot.save_error
        };
        int rc = json_obj_encode_buf(wifi_fields, ARRAY_SIZE(wifi_fields), &value, wifi_body, sizeof(wifi_body));
        if (rc) return rc;
        response(out, 200, wifi_body, strlen(wifi_body));
        return 0;
    }
    if (request->data_len >= sizeof(wifi_control.body) - wifi_control.length) wifi_control.overflow = true;
    if (!wifi_control.overflow && request->data_len) {
        memcpy(wifi_control.body + wifi_control.length, request->data, request->data_len);
        wifi_control.length += request->data_len;
    }
    if (status != HTTP_SERVER_REQUEST_DATA_FINAL) return 0;
    if (wifi_control.overflow) {
        const char *text = "{\"ok\":false,\"message\":\"Request too large\"}";
        response(out, 413, text, strlen(text)); return 0;
    }
    struct provision_request value;
    int rc = provision_parse(wifi_control.body, wifi_control.length, &value);
    if (!rc) rc = network_provision(&value);
    memset(&value, 0, sizeof(value));
    memset(wifi_control.body, 0, sizeof(wifi_control.body));
    const char *message = !rc ? "Wi-Fi request queued" : rc == -EBUSY ? "Wi-Fi connection in progress" :
        rc == -EINVAL ? "Invalid Wi-Fi settings" : "Network queue full";
    int length = snprintf(wifi_body, sizeof(wifi_body), "{\"ok\":%s,\"message\":\"%s\"}", rc ? "false" : "true", message);
    response(out, !rc ? 202 : rc == -EINVAL ? 400 : rc == -EBUSY ? 409 : 503, wifi_body, length);
    return 0;
}

#define RESOURCE(name, path, callback, mime, methods, data) \
    static struct http_resource_detail_dynamic name##_detail = { \
        .common = {.type = HTTP_RESOURCE_TYPE_DYNAMIC, .bitmask_of_supported_http_methods = methods, .content_type = mime}, \
        .cb = callback, .user_data = data}; \
    HTTP_RESOURCE_DEFINE(name, monitor_service, path, &name##_detail)
RESOURCE(status_resource, "/api/status", status_handler, "application/json", BIT(HTTP_GET), NULL);
RESOURCE(history_resource, "/api/history", history_handler, "application/json", BIT(HTTP_GET), NULL);
RESOURCE(csv_resource, "/api/history.csv", history_handler, "text/csv; charset=utf-8", BIT(HTTP_GET), (void *)1);
RESOURCE(control_resource, "/api/control", control_handler, "application/json", BIT(HTTP_POST), NULL);
RESOURCE(wifi_resource, "/api/wifi", wifi_handler, "application/json", BIT(HTTP_GET) | BIT(HTTP_POST), NULL);

int web_start(void)
{
    char *buffers = monitor_psram_alloc(2 * 16384 + sizeof(*history_snapshot) * MONITOR_HISTORY_CAPACITY);
    if (!buffers) return -ENOMEM;
    history_body = buffers;
    csv_body = buffers + 16384;
    history_snapshot = (struct sample_record *)(buffers + 2 * 16384);
    atomic_set(&ready, 1);
    return http_server_start();
}

