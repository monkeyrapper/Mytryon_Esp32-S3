#include "history_store.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

typedef enum { MESSAGE_SAMPLE, MESSAGE_EVENT, MESSAGE_PAUSE, MESSAGE_PROBE } message_kind_t;
typedef struct {
    message_kind_t kind;
    union { history_record_t sample; history_event_t event; } data;
} message_t;

static history_ring_t s_ring;
static history_event_t *s_events;
static size_t s_event_head, s_event_count;
static uint64_t s_event_total, s_recorded;
static uint32_t s_wifi_disconnects, s_allocation_failures, s_stack_min;
static uint32_t s_internal_threshold = 64 * 1024;
static bool s_internal_low, s_psram_low;
static char s_boot_id[9];
static QueueHandle_t s_queue;
static SemaphoreHandle_t s_lock, s_probe_lock, s_paused, s_resume;
static StaticQueue_t s_queue_control;
static uint8_t s_queue_storage[HISTORY_QUEUE_CAPACITY * sizeof(message_t)];
static portMUX_TYPE s_counter_lock = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_dropped_samples, s_dropped_events, s_dropped_probes;
static size_t s_queue_peak;

static void lock(void) { xSemaphoreTake(s_lock, portMAX_DELAY); }
static void unlock(void) { xSemaphoreGive(s_lock); }

static bool enqueue(const message_t *message)
{
    if (!s_queue) return false;
    bool accepted = xQueueSend(s_queue, message, 0) == pdTRUE;
    size_t depth = uxQueueMessagesWaiting(s_queue);
    portENTER_CRITICAL(&s_counter_lock);
    if (depth > s_queue_peak) s_queue_peak = depth;
    if (!accepted) {
        if (message->kind == MESSAGE_SAMPLE) s_dropped_samples++;
        else if (message->kind == MESSAGE_PROBE) s_dropped_probes++;
        else s_dropped_events++;
    }
    portEXIT_CRITICAL(&s_counter_lock);
    return accepted;
}

bool history_submit(const history_record_t *record)
{
    message_t message = {.kind = MESSAGE_SAMPLE, .data.sample = *record};
    return enqueue(&message);
}

void history_note(history_event_code_t code, int32_t value)
{
    message_t message = {.kind = MESSAGE_EVENT, .data.event = {
        .uptime_ms = esp_timer_get_time() / 1000, .code = code, .value = value,
    }};
    enqueue(&message);
}

/* The collector is the only writer. Caller holds s_lock; no I/O under it. */
static void append_event(uint32_t code, int32_t value, uint64_t uptime_ms)
{
    s_events[s_event_head] = (history_event_t) {
        .sequence = ++s_event_total, .uptime_ms = uptime_ms, .code = code, .value = value,
    };
    s_event_head = (s_event_head + 1) % HISTORY_EVENT_CAPACITY;
    if (s_event_count < HISTORY_EVENT_CAPACITY) s_event_count++;
    if (code == HISTORY_WIFI_DISCONNECTED) s_wifi_disconnects++;
    if (code == HISTORY_ALLOCATION_FAILED) s_allocation_failures++;
}

static void check_memory(const history_record_t *record)
{
    bool low = s_internal_low ? record->internal_free <= s_internal_threshold + 16 * 1024 :
                              record->internal_free < s_internal_threshold;
    if (low != s_internal_low) {
        s_internal_low = low;
        append_event(low ? HISTORY_INTERNAL_LOW : HISTORY_INTERNAL_RECOVERED,
                     record->internal_free, record->uptime_ms);
    }
    low = s_psram_low ? record->psram_free <= 768 * 1024 : record->psram_free < 512 * 1024;
    if (low != s_psram_low) {
        s_psram_low = low;
        append_event(low ? HISTORY_PSRAM_LOW : HISTORY_PSRAM_RECOVERED,
                     record->psram_free, record->uptime_ms);
    }
}

static void recorder_task(void *arg)
{
    (void) arg;
    uint32_t reported_drops = 0, reported_probes = 0;
    message_t message;
    for (;;) {
        xQueueReceive(s_queue, &message, portMAX_DELAY);
        if (message.kind == MESSAGE_PAUSE) {
            xSemaphoreGive(s_paused);
            xSemaphoreTake(s_resume, portMAX_DELAY);
        }
        portENTER_CRITICAL(&s_counter_lock);
        uint32_t drops = s_dropped_samples + s_dropped_events;
        uint32_t probes = s_dropped_probes;
        portEXIT_CRITICAL(&s_counter_lock);
        lock();
        if (message.kind == MESSAGE_SAMPLE) {
            history_ring_append(&s_ring, &message.data.sample);
            s_recorded++;
            check_memory(&message.data.sample);
        } else if (message.kind == MESSAGE_EVENT) {
            append_event(message.data.event.code, message.data.event.value, message.data.event.uptime_ms);
        }
        if (drops != reported_drops) {
            append_event(HISTORY_QUEUE_DROP, (int32_t) (drops - reported_drops), esp_timer_get_time() / 1000);
            reported_drops = drops;
        }
        if (probes != reported_probes) {
            append_event(HISTORY_QUEUE_PROBE, (int32_t) (probes - reported_probes), esp_timer_get_time() / 1000);
            reported_probes = probes;
        }
        s_stack_min = uxTaskGetStackHighWaterMark(NULL);
        unlock();
    }
}

esp_err_t history_store_init(void)
{
    if (s_queue) return ESP_ERR_INVALID_STATE;
    history_record_t *records = heap_caps_calloc(HISTORY_CAPACITY, sizeof(*records), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_events = heap_caps_calloc(HISTORY_EVENT_CAPACITY, sizeof(*s_events), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_lock = xSemaphoreCreateMutex();
    s_probe_lock = xSemaphoreCreateMutex();
    s_paused = xSemaphoreCreateBinary();
    s_resume = xSemaphoreCreateBinary();
    if (!records || !s_events || !s_lock || !s_probe_lock || !s_paused || !s_resume) goto failed;
    history_ring_init(&s_ring, records, HISTORY_CAPACITY);
    snprintf(s_boot_id, sizeof(s_boot_id), "%08" PRIx32, esp_random());
    s_queue = xQueueCreateStatic(HISTORY_QUEUE_CAPACITY, sizeof(message_t), s_queue_storage, &s_queue_control);
    if (xTaskCreate(recorder_task, "history_record", 4096, NULL, 3, NULL) != pdPASS) goto failed;
    history_note(HISTORY_BOOT, HISTORY_CAPACITY);
    return ESP_OK;
failed:
    if (s_queue) { vQueueDelete(s_queue); s_queue = NULL; }
    if (s_lock) { vSemaphoreDelete(s_lock); s_lock = NULL; }
    if (s_probe_lock) { vSemaphoreDelete(s_probe_lock); s_probe_lock = NULL; }
    if (s_paused) { vSemaphoreDelete(s_paused); s_paused = NULL; }
    if (s_resume) { vSemaphoreDelete(s_resume); s_resume = NULL; }
    free(records); free(s_events); s_events = NULL;
    return ESP_ERR_NO_MEM;
}

static void stats_locked(history_stats_t *stats)
{
    const history_record_t *oldest = history_ring_at(&s_ring, 0);
    const history_record_t *newest = s_ring.count ? history_ring_at(&s_ring, s_ring.count - 1) : NULL;
    *stats = (history_stats_t) {
        .count = s_ring.count, .capacity = HISTORY_CAPACITY,
        .record_bytes = HISTORY_CAPACITY * sizeof(history_record_t),
        .event_count = s_event_count, .event_total = s_event_total,
        .oldest_sequence = oldest ? oldest->sequence : 0, .newest_sequence = newest ? newest->sequence : 0,
        .overwritten = s_ring.overwritten, .recorded = s_recorded,
        .wifi_disconnects = s_wifi_disconnects, .allocation_failures = s_allocation_failures,
        .logger_stack_min = s_stack_min, .internal_threshold = s_internal_threshold,
        .internal_low = s_internal_low, .psram_low = s_psram_low,
    };
    memcpy(stats->boot_id, s_boot_id, sizeof(s_boot_id));
}

static void counters(history_stats_t *stats)
{
    portENTER_CRITICAL(&s_counter_lock);
    stats->dropped_samples = s_dropped_samples;
    stats->dropped_events = s_dropped_events;
    stats->dropped_probes = s_dropped_probes;
    stats->queue_peak = s_queue_peak;
    portEXIT_CRITICAL(&s_counter_lock);
    stats->queue_depth = uxQueueMessagesWaiting(s_queue);
}

void history_get_stats(history_stats_t *stats)
{
    lock(); stats_locked(stats); unlock();
    counters(stats);
}

size_t history_read(uint64_t after, uint64_t through, history_record_t *out,
                    size_t limit, history_stats_t *stats, bool *cursor_lost)
{
    if (limit > HISTORY_PAGE_MAX) limit = HISTORY_PAGE_MAX;
    lock();
    stats_locked(stats);
    size_t count = history_ring_read(&s_ring, after, through, out, limit, cursor_lost);
    unlock();
    counters(stats);
    return count;
}

size_t history_read_events(history_event_t *out, size_t limit, history_stats_t *stats)
{
    lock(); stats_locked(stats);
    size_t count = s_event_count < limit ? s_event_count : limit;
    size_t start = (s_event_head + HISTORY_EVENT_CAPACITY - count) % HISTORY_EVENT_CAPACITY;
    for (size_t i = 0; i < count; i++) out[i] = s_events[(start + i) % HISTORY_EVENT_CAPACITY];
    unlock(); counters(stats);
    return count;
}

const char *history_event_name(uint32_t code)
{
    static const char *const names[] = {"unknown", "boot", "wifi_connected", "wifi_disconnected",
        "internal_low", "internal_recovered", "psram_low", "psram_recovered", "queue_drop",
        "allocation_failed", "ota_confirmed", "alarm_changed", "queue_probe"};
    return code < sizeof(names) / sizeof(names[0]) ? names[code] : names[0];
}

esp_err_t history_set_internal_threshold(uint32_t kib)
{
    if (kib < 8 || kib > 512) return ESP_ERR_INVALID_ARG;
    lock(); s_internal_threshold = kib * 1024; unlock();
    history_note(HISTORY_ALARM_CHANGED, kib * 1024);
    return ESP_OK;
}

esp_err_t history_queue_check(void)
{
    if (xSemaphoreTake(s_probe_lock, 0) != pdTRUE) return ESP_ERR_INVALID_STATE;
    message_t pause = {.kind = MESSAGE_PAUSE};
    esp_err_t result = ESP_FAIL;
    bool paused = false;
    if (xQueueSend(s_queue, &pause, pdMS_TO_TICKS(1000)) != pdTRUE) goto finished;
    /* The acknowledged pause owns no data mutex. Always release it on failure. */
    if (xSemaphoreTake(s_paused, pdMS_TO_TICKS(2000)) != pdTRUE) {
        xSemaphoreGive(s_resume);
        goto finished;
    }
    paused = true;
    uint32_t before;
    portENTER_CRITICAL(&s_counter_lock); before = s_dropped_probes; portEXIT_CRITICAL(&s_counter_lock);
    message_t probe = {.kind = MESSAGE_PROBE};
    for (unsigned i = 0; i < HISTORY_QUEUE_CAPACITY + 3; i++) enqueue(&probe);
    uint32_t after;
    portENTER_CRITICAL(&s_counter_lock); after = s_dropped_probes; portEXIT_CRITICAL(&s_counter_lock);
    if (after - before >= 3) {
        printf("HISTORY QUEUE PASS capacity=%u probe_dropped=%" PRIu32 " synthetic_records=0\n",
               HISTORY_QUEUE_CAPACITY, after - before);
        result = ESP_OK;
    }
finished:
    if (paused) xSemaphoreGive(s_resume);
    xSemaphoreGive(s_probe_lock);
    return result;
}
