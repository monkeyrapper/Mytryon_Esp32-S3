#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define MONITOR_DEFAULT_PERIOD_MS 1000U
#define MONITOR_MIN_PERIOD_MS 100U
#define MONITOR_MAX_PERIOD_MS 10000U

typedef struct {
    size_t total;
    size_t free;
    size_t largest;
    size_t minimum;
} memory_stats_t;

typedef struct {
    bool running;
    uint32_t period_ms;
} monitor_config_t;

typedef struct {
    monitor_config_t config;
    uint64_t sample_count;
    int64_t sampled_at_ms;
    int core;
    uint32_t stack_min_bytes;
    memory_stats_t internal;
    memory_stats_t psram;
} monitor_status_t;

esp_err_t resource_monitor_init(uint32_t period_ms);
esp_err_t resource_monitor_configure(monitor_config_t config);
void resource_monitor_get_status(monitor_status_t *status);
void resource_monitor_read_memory(memory_stats_t *internal, memory_stats_t *psram);
