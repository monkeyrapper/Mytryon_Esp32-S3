#include "history_http.h"
#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "history_store.h"
#include "management.h"

#define JSON_CAPACITY 16384U
/* All handlers run on the one HTTP server task. Scratch storage is allocated
 * once and never shared with the sampler or the recorder. */
static char *s_json;
static history_record_t s_page[HISTORY_PAGE_MAX];
static history_event_t s_events[HISTORY_EVENT_CAPACITY];
static history_record_t *s_export;

esp_err_t history_http_init(void)
{
    s_json = heap_caps_malloc(JSON_CAPACITY, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_export = heap_caps_malloc(HISTORY_CAPACITY * sizeof(*s_export), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_json || !s_export) {
        free(s_json); free(s_export); s_json = NULL; s_export = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static bool append(size_t *used, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    int count = vsnprintf(s_json + *used, JSON_CAPACITY - *used, format, args);
    va_end(args);
    if (count < 0 || (size_t) count >= JSON_CAPACITY - *used) return false;
    *used += count;
    return true;
}

static bool number(const char *query, const char *key, uint64_t fallback, uint64_t *out)
{
    char value[24];
    esp_err_t err = httpd_query_key_value(query, key, value, sizeof(value));
    if (err == ESP_ERR_NOT_FOUND) { *out = fallback; return true; }
    if (err != ESP_OK || !value[0] || strspn(value, "0123456789") != strlen(value)) return false;
    errno = 0;
    *out = strtoull(value, NULL, 10);
    return errno == 0;
}

esp_err_t history_page_handler(httpd_req_t *req)
{
    char query[192] = {0};
    size_t query_len = httpd_req_get_url_query_len(req);
    uint64_t after, through, limit;
    if (query_len >= sizeof(query) || (query_len && httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) ||
        !number(query, "after", 0, &after) || !number(query, "through", 0, &through) ||
        !number(query, "limit", HISTORY_PAGE_MAX, &limit) || !limit || limit > HISTORY_PAGE_MAX) {
        return http_json(req, "400 Bad Request", "{\"ok\":false,\"message\":\"Invalid history cursor or limit (1..64)\"}");
    }
    history_stats_t stats;
    bool lost;
    size_t count = history_read(after, through, s_page, limit, &stats, &lost);
    if (!through) through = stats.newest_sequence;
    uint64_t next = count ? s_page[count - 1].sequence : after;
    size_t used = 0;
    bool ok = append(&used,
        "{\"ok\":true,\"boot_id\":\"%s\",\"capacity\":%zu,\"total\":%zu,"
        "\"oldest_seq\":%" PRIu64 ",\"newest_seq\":%" PRIu64 ",\"snapshot_end\":%" PRIu64 ","
        "\"next_after\":%" PRIu64 ",\"cursor_lost\":%s,\"records\":[",
        stats.boot_id, stats.capacity, stats.count, stats.oldest_sequence, stats.newest_sequence,
        through, next, lost ? "true" : "false");
    for (size_t i = 0; i < count && ok; i++) {
        const history_record_t *r = &s_page[i];
        ok = append(&used, "%s{\"seq\":%" PRIu64 ",\"uptime_ms\":%" PRIu64 ",\"internal_free\":%" PRIu32
                    ",\"psram_free\":%" PRIu32 ",\"internal_largest\":%" PRIu32 ",\"stack_min_bytes\":%" PRIu32 "}",
                    i ? "," : "", r->sequence, r->uptime_ms, r->internal_free,
                    r->psram_free, r->internal_largest, r->stack_min_bytes);
    }
    if (!ok || !append(&used, "]}")) return http_json(req, "500 Internal Server Error", "{\"ok\":false,\"message\":\"History response too large\"}");
    return http_json(req, "200 OK", s_json);
}

esp_err_t history_events_handler(httpd_req_t *req)
{
    history_stats_t stats;
    size_t count = history_read_events(s_events, HISTORY_EVENT_CAPACITY, &stats);
    size_t used = 0;
    bool ok = append(&used, "{\"ok\":true,\"boot_id\":\"%s\",\"total\":%" PRIu64 ",\"capacity\":%u,\"events\":[",
                     stats.boot_id, stats.event_total, HISTORY_EVENT_CAPACITY);
    for (size_t i = 0; i < count && ok; i++) {
        const history_event_t *e = &s_events[i];
        ok = append(&used, "%s{\"seq\":%" PRIu64 ",\"uptime_ms\":%" PRIu64 ",\"code\":%" PRIu32
                    ",\"name\":\"%s\",\"value\":%" PRId32 "}", i ? "," : "", e->sequence,
                    e->uptime_ms, e->code, history_event_name(e->code), e->value);
    }
    if (!ok || !append(&used, "]}")) return http_json(req, "500 Internal Server Error", "{\"ok\":false,\"message\":\"Events response too large\"}");
    return http_json(req, "200 OK", s_json);
}

esp_err_t history_csv_handler(httpd_req_t *req)
{
    history_stats_t stats;
    bool lost;
    size_t copied = history_read(0, 0, s_export, HISTORY_PAGE_MAX, &stats, &lost);
    uint64_t end = stats.newest_sequence;
    /* Capture in bounded pages before sending headers. Export stays consistent
     * while a slow client downloads and the live ring continues overwriting. */
    while (copied && s_export[copied - 1].sequence < end && copied < HISTORY_CAPACITY) {
        history_stats_t page_stats;
        size_t remaining = HISTORY_CAPACITY - copied;
        size_t count = history_read(s_export[copied - 1].sequence, end, s_export + copied,
                                    remaining < HISTORY_PAGE_MAX ? remaining : HISTORY_PAGE_MAX, &page_stats, &lost);
        if (lost || !count || strcmp(page_stats.boot_id, stats.boot_id) != 0) {
            return http_json(req, "409 Conflict", "{\"ok\":false,\"message\":\"History changed during snapshot; retry export\"}");
        }
        copied += count;
    }
    char filename[96];
    snprintf(filename, sizeof(filename), "attachment; filename=\"s3-history-%s.csv\"", stats.boot_id);
    httpd_resp_set_type(req, "text/csv; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Disposition", filename);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const char *header = "sequence,uptime_ms,internal_free_bytes,psram_free_bytes,internal_largest_bytes,sample_stack_min_bytes\r\n";
    esp_err_t err = httpd_resp_send_chunk(req, header, strlen(header));
    size_t used = 0;
    for (size_t i = 0; i < copied && err == ESP_OK; i++) {
        const history_record_t *r = &s_export[i];
        if (used + 192 >= JSON_CAPACITY) {
            err = httpd_resp_send_chunk(req, s_json, used);
            used = 0;
            if (err != ESP_OK) break;
        }
        append(&used, "%" PRIu64 ",%" PRIu64 ",%" PRIu32 ",%" PRIu32 ",%" PRIu32 ",%" PRIu32 "\r\n",
               r->sequence, r->uptime_ms, r->internal_free, r->psram_free,
               r->internal_largest, r->stack_min_bytes);
    }
    if (err == ESP_OK && used) err = httpd_resp_send_chunk(req, s_json, used);
    if (err == ESP_OK) err = httpd_resp_send_chunk(req, NULL, 0);
    return err;
}
