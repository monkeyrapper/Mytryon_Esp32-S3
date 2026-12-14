#include "settings.h"

#include <stdbool.h>
#include "nvs.h"
#include "nvs_flash.h"
#include "resource_monitor.h"

static bool s_ready;

esp_err_t settings_load(uint32_t *period_ms)
{
    *period_ms = MONITOR_DEFAULT_PERIOD_MS;
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) {
        /* Leave existing NVS data intact if initialization fails. */
        return err;
    }
    s_ready = true;

    nvs_handle_t handle;
    err = nvs_open("s3monitor", NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    if (err != ESP_OK) {
        return err;
    }
    uint32_t stored;
    err = nvs_get_u32(handle, "period_ms", &stored);
    nvs_close(handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    if (err != ESP_OK) {
        return err;
    }
    if (stored < MONITOR_MIN_PERIOD_MS || stored > MONITOR_MAX_PERIOD_MS) {
        return ESP_ERR_INVALID_ARG;
    }
    *period_ms = stored;
    return ESP_OK;
}

esp_err_t settings_save(uint32_t period_ms)
{
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    if (period_ms < MONITOR_MIN_PERIOD_MS || period_ms > MONITOR_MAX_PERIOD_MS) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t handle;
    esp_err_t err = nvs_open("s3monitor", NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_u32(handle, "period_ms", period_ms);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}
