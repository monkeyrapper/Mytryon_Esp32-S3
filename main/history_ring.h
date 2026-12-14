#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint64_t sequence;
    uint64_t uptime_ms;
    uint32_t internal_free, psram_free, internal_largest, stack_min_bytes;
} history_record_t;

_Static_assert(sizeof(history_record_t) == 32, "A history record must occupy 32 bytes");

/* Storage is supplied by the owner. This core has no allocator, RTOS or I/O. */
typedef struct {
    history_record_t *records;
    size_t capacity, head, count;
    uint64_t overwritten;
} history_ring_t;

void history_ring_init(history_ring_t *ring, history_record_t *storage, size_t capacity);
void history_ring_append(history_ring_t *ring, const history_record_t *record);
const history_record_t *history_ring_at(const history_ring_t *ring, size_t index);
size_t history_ring_read(const history_ring_t *ring, uint64_t after, uint64_t through,
                         history_record_t *out, size_t limit, bool *cursor_lost);
