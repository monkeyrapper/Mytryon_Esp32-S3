#pragma once
#include "esp_err.h"
#include "history_ring.h"

#define HISTORY_CAPACITY 3600U
#define HISTORY_EVENT_CAPACITY 64U
#define HISTORY_QUEUE_CAPACITY 32U
#define HISTORY_PAGE_MAX 64U

typedef enum {
    HISTORY_BOOT = 1, HISTORY_WIFI_CONNECTED, HISTORY_WIFI_DISCONNECTED,
    HISTORY_INTERNAL_LOW, HISTORY_INTERNAL_RECOVERED,
    HISTORY_PSRAM_LOW, HISTORY_PSRAM_RECOVERED, HISTORY_QUEUE_DROP,
    HISTORY_ALLOCATION_FAILED, HISTORY_OTA_CONFIRMED, HISTORY_ALARM_CHANGED,
    HISTORY_QUEUE_PROBE,
} history_event_code_t;

typedef struct {
    uint64_t sequence, uptime_ms;
    uint32_t code;
    int32_t value;
} history_event_t;

typedef struct {
    char boot_id[9];
    size_t count, capacity, record_bytes, event_count, queue_depth, queue_peak;
    uint64_t oldest_sequence, newest_sequence, overwritten, recorded, event_total;
    uint32_t dropped_samples, dropped_events, dropped_probes;
    uint32_t wifi_disconnects, allocation_failures, logger_stack_min, internal_threshold;
    bool internal_low, psram_low;
} history_stats_t;

esp_err_t history_store_init(void);
bool history_submit(const history_record_t *record);
void history_note(history_event_code_t code, int32_t value);
void history_get_stats(history_stats_t *stats);
size_t history_read(uint64_t after, uint64_t through, history_record_t *out,
                    size_t limit, history_stats_t *stats, bool *cursor_lost);
size_t history_read_events(history_event_t *out, size_t limit, history_stats_t *stats);
const char *history_event_name(uint32_t code);
esp_err_t history_set_internal_threshold(uint32_t kib);
esp_err_t history_queue_check(void);
