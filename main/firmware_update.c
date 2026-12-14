#include "firmware_update.h"
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_psram.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "management.h"
#include "web_monitor.h"
#include "history_store.h"

static const char *TAG = "firmware";
static bool s_restarting;
static esp_timer_handle_t s_restart_timer;

void firmware_get_status(firmware_status_t *status)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    esp_ota_img_states_t state;
    const char *name = "untracked";
    if (esp_ota_get_state_partition(running, &state) == ESP_OK) {
        switch (state) {
            case ESP_OTA_IMG_NEW: name = "new"; break;
            case ESP_OTA_IMG_PENDING_VERIFY: name = "pending_verify"; break;
            case ESP_OTA_IMG_VALID: name = "valid"; break;
            case ESP_OTA_IMG_INVALID: name = "invalid"; break;
            case ESP_OTA_IMG_ABORTED: name = "aborted"; break;
            default: break;
        }
    }
    *status = (firmware_status_t) {
        .version = esp_app_get_description()->version,
        .partition = running ? running->label : "unknown",
        .state = name, .capacity = next ? next->size : 0,
    };
}

static void restart_callback(void *arg)
{
    (void) arg;
    esp_restart();
}

static esp_err_t reject(httpd_req_t *req, const char *status, const char *message)
{
    httpd_resp_set_hdr(req, "Connection", "close");
    http_json(req, status, message);
    /* Closing also discards any unread request body after an early rejection. */
    return ESP_FAIL;
}

esp_err_t firmware_upload_handler(httpd_req_t *req)
{
    if (!management_authorized(req)) return ESP_FAIL;
    firmware_status_t state;
    firmware_get_status(&state);
    if (s_restarting || strcmp(state.state, "pending_verify") == 0) {
        return reject(req, "409 Conflict", "{\"ok\":false,\"message\":\"Restart or verification pending\"}");
    }
    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    const size_t prefix_size = sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t);
    char content_type[48];
    if (httpd_req_get_hdr_value_str(req, "Content-Type", content_type, sizeof(content_type)) != ESP_OK ||
        strcmp(content_type, "application/octet-stream") != 0 ||
        !target || req->content_len < prefix_size || req->content_len > target->size) {
        return reject(req, "400 Bad Request", "{\"ok\":false,\"message\":\"Upload an application .bin, at most 4 MiB\"}");
    }
    uint8_t *buffer = heap_caps_malloc(4096, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!buffer) return reject(req, "503 Service Unavailable", "{\"ok\":false,\"message\":\"Insufficient internal memory\"}");
    size_t received = 0;
    esp_ota_handle_t handle = 0;
    esp_err_t err = ESP_OK;
    const char *failure = "Firmware transfer or validation failed";
    while (received < prefix_size) {
        int count = httpd_req_recv(req, (char *) buffer + received, prefix_size - received);
        if (count <= 0) { err = ESP_FAIL; goto finished; }
        received += count;
    }
    esp_image_header_t header;
    esp_app_desc_t app;
    memcpy(&header, buffer, sizeof(header));
    memcpy(&app, buffer + sizeof(header) + sizeof(esp_image_segment_header_t), sizeof(app));
    if (header.magic != ESP_IMAGE_HEADER_MAGIC || header.chip_id != ESP_CHIP_ID_ESP32S3 ||
        app.magic_word != ESP_APP_DESC_MAGIC_WORD ||
        !memchr(app.project_name, 0, sizeof(app.project_name)) ||
        !memchr(app.version, 0, sizeof(app.version)) ||
        strcmp(app.project_name, esp_app_get_description()->project_name) != 0) {
        failure = "Wrong image, target chip or project";
        err = ESP_ERR_INVALID_ARG;
        goto finished;
    }
    /* Create the timer before changing the boot selection so allocation failure
     * can never leave a successfully selected image without a planned restart. */
    if (!s_restart_timer) {
        esp_timer_create_args_t timer = {.callback = restart_callback, .name = "ota_restart"};
        err = esp_timer_create(&timer, &s_restart_timer);
        if (err != ESP_OK) goto finished;
    }
    err = esp_ota_begin(target, req->content_len, &handle);
    if (err != ESP_OK) goto finished;
    err = esp_ota_write(handle, buffer, received);
    if (err != ESP_OK) goto finished;
    while (received < req->content_len) {
        size_t wanted = req->content_len - received;
        if (wanted > 4096) wanted = 4096;
        int count = httpd_req_recv(req, (char *) buffer, wanted);
        if (count <= 0) { err = ESP_FAIL; goto finished; }
        err = esp_ota_write(handle, buffer, count);
        if (err != ESP_OK) goto finished;
        received += count;
    }
    err = esp_ota_end(handle);
    handle = 0; /* esp_ota_end releases its handle on success and failure. */
    if (err != ESP_OK) goto finished;
    err = esp_ota_set_boot_partition(target);
    if (err != ESP_OK) goto finished;
    s_restarting = true;
    ESP_LOGI(TAG, "OTA validated bytes=%zu target=%s; restarting", received, target->label);
finished:
    if (handle) esp_ota_abort(handle);
    free(buffer);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "OTA rejected: %s", esp_err_to_name(err));
        char response[160];
        snprintf(response, sizeof(response), "{\"ok\":false,\"message\":\"%s\"}", failure);
        return reject(req, err == ESP_ERR_INVALID_ARG ? "400 Bad Request" : "422 Unprocessable Content", response);
    }
    http_json(req, "200 OK", "{\"ok\":true,\"message\":\"Firmware verified; restarting\"}");
    ESP_ERROR_CHECK(esp_timer_start_once(s_restart_timer, 1500000));
    return ESP_OK;
}

static void confirmation_task(void *arg)
{
    (void) arg;
    vTaskDelay(pdMS_TO_TICKS(2000));
    bool healthy = esp_psram_is_initialized() && esp_psram_get_size() == 8 * 1024 * 1024 &&
                   web_monitor_self_check() == ESP_OK;
    if (healthy && esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
        ESP_LOGI(TAG, "OTA_CONFIRMED: startup, HTTP and PSRAM checks passed");
        history_note(HISTORY_OTA_CONFIRMED, 0);
    } else {
        ESP_LOGE(TAG, "OTA startup check failed; rolling back");
        esp_err_t err = esp_ota_mark_app_invalid_rollback_and_reboot();
        ESP_LOGE(TAG, "Rollback unavailable: %s", esp_err_to_name(err));
    }
    vTaskDelete(NULL);
}

esp_err_t firmware_start_confirmation(void)
{
    firmware_status_t status;
    firmware_get_status(&status);
    if (strcmp(status.state, "pending_verify") != 0) return ESP_OK;
    return xTaskCreate(confirmation_task, "ota_confirm", 6144, NULL, 3, NULL) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}
