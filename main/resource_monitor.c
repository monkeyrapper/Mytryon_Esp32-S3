#include "resource_monitor.h"

#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "history_store.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static QueueHandle_t s_control_queue;
static SemaphoreHandle_t s_lock;
static monitor_status_t s_status;

static memory_stats_t read_heap(uint32_t caps)
{
    multi_heap_info_t info;
    heap_caps_get_info(&info, caps);
    return (memory_stats_t) {
        .total = heap_caps_get_total_size(caps),
        .free = info.total_free_bytes,
        .largest = info.largest_free_block,
        .minimum = info.minimum_free_bytes,
    };
}

void resource_monitor_read_memory(memory_stats_t *internal, memory_stats_t *psram)
{
    *internal = read_heap(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    *psram = read_heap(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

void resource_monitor_get_status(monitor_status_t *status)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *status = s_status;
    xSemaphoreGive(s_lock);
}

static void sample_task(void *arg)
{
    (void) arg;
    monitor_status_t initial;
    resource_monitor_get_status(&initial);
    monitor_config_t config = initial.config;

    for (;;) {
        /* Paused: block indefinitely. Running: the queue timeout is the period.
         * A full configuration replaces the previous pending configuration.
         * No busy loop, cross-core shared flag, or forced task deletion is needed.
         */
        TickType_t wait = config.running ? pdMS_TO_TICKS(config.period_ms) : portMAX_DELAY;
        if (xQueueReceive(s_control_queue, &config, wait) == pdTRUE) {
            continue;
        }

        memory_stats_t internal, psram;
        resource_monitor_read_memory(&internal, &psram);
        int64_t now_ms = esp_timer_get_time() / 1000;
        int core = xPortGetCoreID();
        uint32_t stack_min = (uint32_t) uxTaskGetStackHighWaterMark(NULL);

        xSemaphoreTake(s_lock, portMAX_DELAY);
        uint64_t sequence = ++s_status.sample_count;
        s_status.sampled_at_ms = now_ms;
        s_status.core = core;
        s_status.stack_min_bytes = stack_min;
        s_status.internal = internal;
        s_status.psram = psram;
        xSemaphoreGive(s_lock);
        const history_record_t record = {
            .sequence = sequence, .uptime_ms = now_ms,
            .internal_free = internal.free, .psram_free = psram.free,
            .internal_largest = internal.largest, .stack_min_bytes = stack_min,
        };
        history_submit(&record);
    }
}

esp_err_t resource_monitor_init(uint32_t period_ms)
{
    if (s_lock != NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (period_ms < MONITOR_MIN_PERIOD_MS || period_ms > MONITOR_MAX_PERIOD_MS) {
        return ESP_ERR_INVALID_ARG;
    }

    s_lock = xSemaphoreCreateMutex();
    s_control_queue = xQueueCreate(1, sizeof(monitor_config_t));
    if (s_lock == NULL || s_control_queue == NULL) {
        goto no_memory;
    }
    s_status = (monitor_status_t) {
        .config = {.running = false, .period_ms = period_ms},
        .core = -1,
    };
    if (xTaskCreate(sample_task, "resource_sample", 4096, NULL, 3, NULL) != pdPASS) {
        goto no_memory;
    }
    return ESP_OK;

no_memory:
    if (s_control_queue != NULL) {
        vQueueDelete(s_control_queue);
        s_control_queue = NULL;
    }
    if (s_lock != NULL) {
        vSemaphoreDelete(s_lock);
        s_lock = NULL;
    }
    return ESP_ERR_NO_MEM;
}

esp_err_t resource_monitor_configure(monitor_config_t config)
{
    if (config.period_ms < MONITOR_MIN_PERIOD_MS || config.period_ms > MONITOR_MAX_PERIOD_MS) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.config = config;
    /* A one-item queue acts as a mailbox. Keep the newest complete state. */
    BaseType_t result = xQueueOverwrite(s_control_queue, &config);
    xSemaphoreGive(s_lock);
    return result == pdPASS ? ESP_OK : ESP_FAIL;
}
