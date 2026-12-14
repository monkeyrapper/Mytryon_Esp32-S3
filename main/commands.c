#include "commands.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_chip_info.h"
#include "esp_console.h"
#include "esp_flash.h"
#include "esp_psram.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "memory_lab.h"
#include "resource_monitor.h"
#include "settings.h"
#include "web_monitor.h"
#include "firmware_update.h"
#include "management.h"
#include "http_checks.h"
#include "history_store.h"
#include "network_manager.h"

static int usage(const char *text)
{
    printf("Usage: %s\n", text);
    return 1;
}

static bool parse_number(const char *text, uint32_t min, uint32_t max, uint32_t *value)
{
    if (text == NULL || *text == '\0') {
        return false;
    }
    for (const char *p = text; *p != '\0'; p++) {
        if (*p < '0' || *p > '9') {
            return false;
        }
    }
    errno = 0;
    unsigned long number = strtoul(text, NULL, 10);
    if (errno != 0 || number < min || number > max) {
        return false;
    }
    *value = (uint32_t) number;
    return true;
}

static int report_error(esp_err_t err)
{
    if (err == ESP_OK) {
        return 0;
    }
    printf("ERROR: %s\n", esp_err_to_name(err));
    return 1;
}

static void print_memory(const char *name, const memory_stats_t *stats)
{
    printf("%s: total=%zu free=%zu largest=%zu minimum=%zu bytes\n",
           name, stats->total, stats->free, stats->largest, stats->minimum);
}

static int command_info(int argc, char **argv)
{
    (void) argv;
    if (argc != 1) {
        return usage("info");
    }
    esp_chip_info_t chip;
    esp_chip_info(&chip);
    uint32_t flash_bytes;
    esp_err_t err = esp_flash_get_size(NULL, &flash_bytes);
    if (err != ESP_OK) {
        return report_error(err);
    }
    printf("chip=%s cores=%u revision=v%u.%u idf=%s\n", CONFIG_IDF_TARGET,
           (unsigned) chip.cores, (unsigned) (chip.revision / 100),
           (unsigned) (chip.revision % 100), esp_get_idf_version());
    printf("flash_bytes=%" PRIu32 " psram_bytes=%zu psram_initialized=%s\n",
           flash_bytes, esp_psram_get_size(), esp_psram_is_initialized() ? "yes" : "no");
    printf("uptime_ms=%" PRId64 " tasks=%u\n", esp_timer_get_time() / 1000,
           (unsigned) uxTaskGetNumberOfTasks());
    firmware_status_t firmware;
    firmware_get_status(&firmware);
    printf("firmware=%s partition=%s ota_state=%s ota_capacity=%zu\n",
           firmware.version, firmware.partition, firmware.state, firmware.capacity);
    return 0;
}

static int command_key(int argc, char **argv)
{
    (void) argv;
    if (argc != 1) return usage("key");
    printf("DEVICE_KEY=%s\n", management_key());
    return 0;
}

static int command_memory(int argc, char **argv)
{
    (void) argv;
    if (argc != 1) {
        return usage("mem");
    }
    memory_stats_t internal, psram;
    resource_monitor_read_memory(&internal, &psram);
    print_memory("internal", &internal);
    print_memory("psram", &psram);
    printf("held_psram_bytes=%zu\n", memory_lab_held_bytes());
    return 0;
}

static int command_allocate(int argc, char **argv)
{
    uint32_t kib;
    if (argc != 2 || !parse_number(argv[1], 1, MEMORY_LAB_MAX_KIB, &kib)) {
        return usage("alloc <KiB: 1..4096>");
    }
    if (memory_lab_held_bytes() != 0) {
        puts("ERROR: buffer already allocated; use 'free' first");
        return 1;
    }
    esp_err_t err = memory_lab_allocate(kib);
    if (err != ESP_OK) {
        return report_error(err);
    }
    printf("allocated_bytes=%zu (PSRAM); use 'mem' to inspect\n", memory_lab_held_bytes());
    return 0;
}

static int command_release(int argc, char **argv)
{
    (void) argv;
    if (argc != 1) {
        return usage("free");
    }
    printf("released_bytes=%zu\n", memory_lab_release());
    return 0;
}

static int command_test(int argc, char **argv)
{
    uint32_t kib = 256;
    if (argc > 2 || (argc == 2 && !parse_number(argv[1], 1, MEMORY_LAB_MAX_KIB, &kib))) {
        return usage("test [KiB: 1..4096; default 256]");
    }
    memory_test_result_t result;
    esp_err_t err = memory_lab_test(kib, &result);
    if (err == ESP_FAIL) {
        printf("TEST FAIL offset=%zu expected=0x%02x actual=0x%02x\n",
               result.failed_offset, (unsigned) result.expected, (unsigned) result.actual);
    }
    if (err != ESP_OK) {
        return report_error(err);
    }
    printf("TEST PASS bytes=%zu patterns=2 elapsed_ms=%" PRId64 " temporary_buffer=released\n",
           result.bytes, result.elapsed_ms);
    return 0;
}

static int command_sample(int argc, char **argv)
{
    monitor_status_t status;
    resource_monitor_get_status(&status);
    if (argc == 2 && strcmp(argv[1], "status") == 0) {
        printf("sampling=%s period_ms=%" PRIu32 " samples=%" PRIu64 "\n",
               status.config.running ? "running" : "stopped", status.config.period_ms,
               status.sample_count);
        if (status.sample_count != 0) {
            printf("last_sample_ms=%" PRId64 " last_cpu=%d stack_min_bytes=%" PRIu32 "\n",
                   status.sampled_at_ms, status.core, status.stack_min_bytes);
            print_memory("sample_internal", &status.internal);
            print_memory("sample_psram", &status.psram);
        }
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "start") == 0) {
        status.config.running = true;
    } else if (argc == 2 && strcmp(argv[1], "stop") == 0) {
        status.config.running = false;
    } else if (argc == 3 && strcmp(argv[1], "period") == 0 &&
               parse_number(argv[2], MONITOR_MIN_PERIOD_MS, MONITOR_MAX_PERIOD_MS,
                            &status.config.period_ms)) {
        /* Keep the current running/paused state when changing the period. */
    } else {
        return usage("sample start|stop|status|period <ms: 100..10000>");
    }
    esp_err_t err = resource_monitor_configure(status.config);
    if (err != ESP_OK) {
        return report_error(err);
    }
    printf("sampling=%s period_ms=%" PRIu32 " (configuration queued)\n",
           status.config.running ? "running" : "stopped", status.config.period_ms);
    return 0;
}

static int command_save(int argc, char **argv)
{
    (void) argv;
    if (argc != 1) {
        return usage("save");
    }
    monitor_status_t status;
    resource_monitor_get_status(&status);
    esp_err_t err = settings_save(status.config.period_ms);
    if (err != ESP_OK) {
        return report_error(err);
    }
    printf("saved_period_ms=%" PRIu32 " (NVS namespace: s3monitor)\n", status.config.period_ms);
    return 0;
}

static int command_reboot(int argc, char **argv)
{
    (void) argv;
    if (argc != 1) {
        return usage("reboot");
    }
    puts("Rebooting...");
    fflush(stdout);
    vTaskDelay(pdMS_TO_TICKS(100));
    esp_restart();
    return 0;
}

static int command_webcheck(int argc, char **argv)
{
    (void) argv;
    if (argc != 1) {
        return usage("webcheck");
    }
    return report_error(web_monitor_self_check());
}

static int command_network(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "reconnect") == 0) {
        esp_err_t err = network_reconnect();
        if (err == ESP_OK) puts("Router reconnect requested");
        return report_error(err);
    }
    if (argc != 1) {
        return usage("net [reconnect]");
    }
    return report_error(web_monitor_print_network());
}

static int command_netcheck(int argc, char **argv)
{
    (void) argv;
    if (argc != 1) return usage("netcheck");
    return report_error(http_checks_run());
}

static int command_otacheck(int argc, char **argv)
{
    (void) argv;
    if (argc != 1) return usage("otacheck");
    return report_error(http_checks_self_upgrade());
}

static int command_history(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "check") == 0) return report_error(history_queue_check());
    if (argc != 2 || strcmp(argv[1], "status") != 0) return usage("history status|check");
    history_stats_t h;
    history_get_stats(&h);
    printf("history_count=%zu capacity=%zu bytes=%zu oldest=%" PRIu64 " newest=%" PRIu64 " overwritten=%" PRIu64 "\n",
           h.count, h.capacity, h.record_bytes, h.oldest_sequence, h.newest_sequence, h.overwritten);
    printf("queue_depth=%zu queue_peak=%zu dropped_samples=%" PRIu32 " dropped_events=%" PRIu32
           " probe_dropped=%" PRIu32 " logger_stack_min=%" PRIu32 " events=%" PRIu64 "\n",
           h.queue_depth, h.queue_peak, h.dropped_samples, h.dropped_events, h.dropped_probes, h.logger_stack_min, h.event_total);
    return 0;
}

esp_err_t project_commands_register(void)
{
    static const esp_console_cmd_t commands[] = {
        {.command = "history", .help = "Show recorder status or run a queue overflow diagnostic without synthetic samples", .hint = " status|check", .func = command_history},
        {.command = "key", .help = "Show private web management key on the physical USB console", .func = command_key},
        {.command = "netcheck", .help = "Check HTTP auth, OTA failure handling and unconfigured router persistence", .func = command_netcheck},
        {.command = "otacheck", .help = "Upload the running app through HTTP to the other slot and REBOOT", .func = command_otacheck},
        {.command = "info", .help = "Show chip, firmware, memory capacity and uptime", .func = command_info},
        {.command = "mem", .help = "Show live heap sizes in bytes and held PSRAM buffer", .func = command_memory},
        {.command = "alloc", .help = "Hold a PSRAM buffer until 'free'", .hint = " <KiB: 1..4096>", .func = command_allocate},
        {.command = "free", .help = "Release the buffer held by 'alloc'", .func = command_release},
        {.command = "test", .help = "Write and verify two PSRAM patterns, then release", .hint = " [KiB]", .func = command_test},
        {.command = "sample", .help = "Control the FreeRTOS sampler", .hint = " start|stop|status|period <ms>", .func = command_sample},
        {.command = "save", .help = "Save current sample period to NVS", .func = command_save},
        {.command = "reboot", .help = "Restart and reload saved period", .func = command_reboot},
        {.command = "webcheck", .help = "Check page, status and PSRAM test HTTP routes over local TCP", .func = command_webcheck},
        {.command = "net", .help = "Show hotspot IP, DHCP leases and TCP/HTTP activity", .func = command_network},
    };
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); i++) {
        esp_err_t err = esp_console_cmd_register(&commands[i]);
        if (err != ESP_OK) {
            return err;
        }
    }
    return ESP_OK;
}
