#include "memory_lab.h"

#include "esp_heap_caps.h"
#include "esp_psram.h"
#include "esp_timer.h"
#include "history_store.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static uint8_t *s_buffer;
static size_t s_bytes;
static SemaphoreHandle_t s_lock;

esp_err_t memory_lab_init(void)
{
    if (s_lock != NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    s_lock = xSemaphoreCreateMutex();
    return s_lock != NULL ? ESP_OK : ESP_ERR_NO_MEM;
}

static esp_err_t check_request(uint32_t kib)
{
    if (kib == 0 || kib > MEMORY_LAB_MAX_KIB) {
        return ESP_ERR_INVALID_ARG;
    }
    return esp_psram_is_initialized() ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t memory_lab_allocate(uint32_t kib)
{
    esp_err_t err = check_request(kib);
    if (err != ESP_OK) {
        return err;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_buffer != NULL) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    size_t bytes = (size_t) kib * 1024U;
    uint8_t *buffer = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buffer == NULL) {
        xSemaphoreGive(s_lock);
        history_note(HISTORY_ALLOCATION_FAILED, bytes);
        return ESP_ERR_NO_MEM;
    }
    s_buffer = buffer;
    s_bytes = bytes;
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

size_t memory_lab_release(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t released = s_bytes;
    heap_caps_free(s_buffer);
    s_buffer = NULL;
    s_bytes = 0;
    xSemaphoreGive(s_lock);
    return released;
}

size_t memory_lab_held_bytes(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t bytes = s_bytes;
    xSemaphoreGive(s_lock);
    return bytes;
}

static uint8_t pattern(size_t offset, uint8_t phase)
{
    return (uint8_t) ((offset * 31U) ^ (offset >> 8U) ^ (offset >> 16U) ^ phase);
}

static void yield_periodically(size_t offset)
{
    if ((offset & 0x7FFFU) == 0x7FFFU) {
        vTaskDelay(1);
    }
}

esp_err_t memory_lab_test(uint32_t kib, memory_test_result_t *result)
{
    *result = (memory_test_result_t) {0};
    esp_err_t err = check_request(kib);
    if (err != ESP_OK) {
        return err;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    result->bytes = (size_t) kib * 1024U;
    /* A temporary allocation is independent of the buffer held by 'alloc'.
     * Volatile forces actual writes and reads during each verification pass.
     */
    volatile uint8_t *buffer = heap_caps_malloc(result->bytes,
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buffer == NULL) {
        xSemaphoreGive(s_lock);
        history_note(HISTORY_ALLOCATION_FAILED, result->bytes);
        return ESP_ERR_NO_MEM;
    }
    int64_t started = esp_timer_get_time();
    static const uint8_t phases[] = {0xA5, 0x5A};
    for (size_t pass = 0; pass < sizeof(phases); pass++) {
        for (size_t i = 0; i < result->bytes; i++) {
            buffer[i] = pattern(i, phases[pass]);
            yield_periodically(i);
        }
        for (size_t i = 0; i < result->bytes; i++) {
            uint8_t actual = buffer[i];
            uint8_t expected = pattern(i, phases[pass]);
            if (actual != expected) {
                result->failed_offset = i;
                result->actual = actual;
                result->expected = expected;
                err = ESP_FAIL;
                goto finished;
            }
            yield_periodically(i);
        }
    }
finished:
    result->elapsed_ms = (esp_timer_get_time() - started) / 1000;
    heap_caps_free((void *) buffer);
    xSemaphoreGive(s_lock);
    return err;
}
