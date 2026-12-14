#include <stdio.h>

#include "esp_console.h"
#include "esp_log.h"
#include "commands.h"
#include "memory_lab.h"
#include "resource_monitor.h"
#include "settings.h"
#include "web_monitor.h"
#include "management.h"
#include "firmware_update.h"
#include "history_store.h"

void app_main(void)
{
    uint32_t period_ms = MONITOR_DEFAULT_PERIOD_MS;
    esp_err_t err = settings_load(&period_ms);
    if (err != ESP_OK) {
        ESP_LOGW("monitor", "Settings unavailable (%s); using %lu ms",
                 esp_err_to_name(err), (unsigned long) period_ms);
    }

    ESP_ERROR_CHECK(management_init());
    ESP_ERROR_CHECK(memory_lab_init());
    ESP_ERROR_CHECK(history_store_init());
    ESP_ERROR_CHECK(resource_monitor_init(period_ms));
    ESP_ERROR_CHECK(resource_monitor_configure((monitor_config_t) {
        .running = true, .period_ms = period_ms,
    }));
    ESP_ERROR_CHECK(web_monitor_start());
    ESP_ERROR_CHECK(esp_console_register_help_command());
    ESP_ERROR_CHECK(project_commands_register());

    esp_console_repl_config_t config = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    config.prompt = "s3>";
    config.max_cmdline_length = 128;
    config.max_history_len = 16;
    config.task_stack_size = 6144; /* ESP-IDF task stack sizes are in bytes. */
    esp_console_repl_t *repl = NULL;
    ESP_ERROR_CHECK(esp_console_new_repl_stdio(&config, &repl));

    puts("\nESP32-S3 Wi-Fi Web Monitor v3 (history + events + OTA)");
    printf("READY period_ms=%lu\n", (unsigned long) period_ms);
    puts("Try: help | info | net | key | mem | test 256 | sample start");
    puts("Sampling starts automatically. Use 'save' to persist the period.");
    ESP_ERROR_CHECK(esp_console_start_repl(repl));
    ESP_ERROR_CHECK(firmware_start_confirmation());
}
