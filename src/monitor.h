#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#define MONITOR_HISTORY_CAPACITY 120
#define MONITOR_PSRAM_POOL_BYTES (6U * 1024U * 1024U)
struct memory_metrics { size_t total, free, used, max_used; };
struct sample_record { uint64_t sequence, uptime_ms; uint32_t internal_free, psram_free; };
struct monitor_snapshot {
    uint64_t uptime_ms, samples;
    uint32_t period_ms, stack_unused_bytes, held_bytes, history_count, queued;
    bool running;
    struct memory_metrics internal, psram;
};
int monitor_init(uint32_t period_ms);
void monitor_start(void);
void monitor_snapshot_get(struct monitor_snapshot *out);
int monitor_command(const char *action, uint32_t value);
size_t monitor_history_copy(struct sample_record *out, size_t capacity);
void *monitor_psram_alloc(size_t bytes);
int monitor_memory_action(const char *action, uint32_t kib, size_t *bytes, uint32_t *elapsed_ms);

