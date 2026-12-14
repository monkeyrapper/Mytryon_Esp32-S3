#include "monitor.h"
#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/multi_heap/shared_multi_heap.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/sys_heap.h>

/* Zephyr 4.5's own `kernel heap` shell command uses this same kernel object.
 * This is the k_malloc pool, not all physical internal RAM. Keep the binding here. */
extern struct k_heap _system_heap;
static struct k_heap psram_heap;
static struct sample_record *history;
static size_t history_head, history_count;
static struct monitor_snapshot state;
static void *held;
static atomic_t held_size;
static K_MUTEX_DEFINE(state_lock);
static K_MUTEX_DEFINE(memory_lock);
enum command_op { CMD_START, CMD_STOP, CMD_PERIOD };
struct sample_command { enum command_op op; uint32_t value; };
K_MSGQ_DEFINE(commands, sizeof(struct sample_command), 8, 4);
static K_THREAD_STACK_DEFINE(sample_stack, 4096);
static struct k_thread sample_thread;

static void heap_metrics(struct k_heap *heap, struct memory_metrics *out)
{
    struct sys_memory_stats stats = {0};
    k_spinlock_key_t key = k_spin_lock(&heap->lock);
    sys_heap_runtime_stats_get(&heap->heap, &stats);
    k_spin_unlock(&heap->lock, key);
    *out = (struct memory_metrics) {
        .total = stats.free_bytes + stats.allocated_bytes, .free = stats.free_bytes,
        .used = stats.allocated_bytes, .max_used = stats.max_allocated_bytes
    };
}

void monitor_snapshot_get(struct monitor_snapshot *out)
{
    k_mutex_lock(&state_lock, K_FOREVER);
    *out = state;
    out->history_count = history_count;
    k_mutex_unlock(&state_lock);
    out->uptime_ms = k_uptime_get();
    out->held_bytes = atomic_get(&held_size);
    out->queued = k_msgq_num_used_get(&commands);
    heap_metrics(&_system_heap, &out->internal);
    heap_metrics(&psram_heap, &out->psram);
}

static void sample_entry(void *a, void *b, void *c)
{
    ARG_UNUSED(a); ARG_UNUSED(b); ARG_UNUSED(c);
    while (1) {
        struct monitor_snapshot current;
        monitor_snapshot_get(&current);
        struct sample_command command;
        int rc = k_msgq_get(&commands, &command,
                           current.running ? K_MSEC(current.period_ms) : K_FOREVER);
        if (!rc) {
            k_mutex_lock(&state_lock, K_FOREVER);
            if (command.op == CMD_PERIOD) state.period_ms = command.value;
            else state.running = command.op == CMD_START;
            k_mutex_unlock(&state_lock);
            continue;
        }
        monitor_snapshot_get(&current);
        size_t unused = 0;
        k_thread_stack_space_get(k_current_get(), &unused);
        k_mutex_lock(&state_lock, K_FOREVER);
        state.samples++;
        state.stack_unused_bytes = unused;
        history[history_head] = (struct sample_record) {
            .sequence = state.samples, .uptime_ms = k_uptime_get(),
            .internal_free = current.internal.free, .psram_free = current.psram.free
        };
        history_head = (history_head + 1) % MONITOR_HISTORY_CAPACITY;
        if (history_count < MONITOR_HISTORY_CAPACITY) history_count++;
        k_mutex_unlock(&state_lock);
    }
}

int monitor_init(uint32_t period_ms)
{
    void *region = shared_multi_heap_alloc(SMH_REG_ATTR_EXTERNAL, MONITOR_PSRAM_POOL_BYTES);
    if (!region) return -ENOMEM;
    k_heap_init(&psram_heap, region, MONITOR_PSRAM_POOL_BYTES);
    history = k_heap_alloc(&psram_heap, sizeof(*history) * MONITOR_HISTORY_CAPACITY, K_NO_WAIT);
    if (!history) return -ENOMEM;
    state.running = true;
    state.period_ms = period_ms;
    return 0;
}
void monitor_start(void)
{
    k_thread_create(&sample_thread, sample_stack, K_THREAD_STACK_SIZEOF(sample_stack),
                    sample_entry, NULL, NULL, NULL, 5, 0, K_NO_WAIT);
    k_thread_name_set(&sample_thread, "resource_sampler");
}
void *monitor_psram_alloc(size_t bytes) { return k_heap_alloc(&psram_heap, bytes, K_NO_WAIT); }

int monitor_command(const char *action, uint32_t value)
{
    struct sample_command command;
    command.value = value;
    if (!strcmp(action, "start")) command.op = CMD_START;
    else if (!strcmp(action, "stop")) command.op = CMD_STOP;
    else if (!strcmp(action, "period") && value >= 100 && value <= 10000) command.op = CMD_PERIOD;
    else return -EINVAL;
    return k_msgq_put(&commands, &command, K_NO_WAIT);
}
size_t monitor_history_copy(struct sample_record *out, size_t capacity)
{
    k_mutex_lock(&state_lock, K_FOREVER);
    size_t count = MIN(capacity, history_count);
    size_t start = (history_head + MONITOR_HISTORY_CAPACITY - count) % MONITOR_HISTORY_CAPACITY;
    for (size_t i = 0; i < count; ++i) out[i] = history[(start + i) % MONITOR_HISTORY_CAPACITY];
    k_mutex_unlock(&state_lock);
    return count;
}

int monitor_memory_action(const char *action, uint32_t kib, size_t *bytes, uint32_t *elapsed_ms)
{
    int64_t start = k_uptime_get();
    *bytes = 0; *elapsed_ms = 0;
    if (!strcmp(action, "free")) {
        k_mutex_lock(&memory_lock, K_FOREVER);
        *bytes = atomic_get(&held_size);
        if (held) k_heap_free(&psram_heap, held);
        held = NULL;
        atomic_set(&held_size, 0);
        k_mutex_unlock(&memory_lock);
        return 0;
    }
    if (kib < 1 || kib > 4096) return -EINVAL;
    size_t size = (size_t)kib * 1024;
    if (!strcmp(action, "alloc")) {
        k_mutex_lock(&memory_lock, K_FOREVER);
        if (held) { k_mutex_unlock(&memory_lock); return -EALREADY; }
        held = k_heap_alloc(&psram_heap, size, K_NO_WAIT);
        if (held) { atomic_set(&held_size, size); *bytes = size; }
        int rc = held ? 0 : -ENOMEM;
        k_mutex_unlock(&memory_lock);
        return rc;
    }
    if (strcmp(action, "test")) return -EINVAL;
    uint32_t *buffer = k_heap_alloc(&psram_heap, size, K_NO_WAIT);
    if (!buffer) return -ENOMEM;
    int rc = 0;
    for (unsigned int pass = 0; pass < 2 && !rc; ++pass) {
        uint32_t pattern = pass ? 0x5aa55aa5U : 0xa55aa55aU;
        for (size_t i = 0; i < size / sizeof(*buffer); ++i) {
            buffer[i] = pattern ^ (uint32_t)i;
            if (!(i & 4095)) k_msleep(1);
        }
        for (size_t i = 0; i < size / sizeof(*buffer); ++i) {
            if (buffer[i] != (pattern ^ (uint32_t)i)) { rc = -EIO; break; }
            if (!(i & 4095)) k_msleep(1);
        }
    }
    k_heap_free(&psram_heap, buffer);
    *bytes = size;
    *elapsed_ms = k_uptime_get() - start;
    return rc;
}

