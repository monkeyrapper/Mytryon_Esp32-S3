#include "history_ring.h"

void history_ring_init(history_ring_t *ring, history_record_t *storage, size_t capacity)
{
    *ring = (history_ring_t) {.records = storage, .capacity = capacity};
}

const history_record_t *history_ring_at(const history_ring_t *ring, size_t index)
{
    if (index >= ring->count || !ring->capacity) return NULL;
    size_t oldest = (ring->head + ring->capacity - ring->count) % ring->capacity;
    return &ring->records[(oldest + index) % ring->capacity];
}

void history_ring_append(history_ring_t *ring, const history_record_t *record)
{
    if (!ring->capacity) return;
    ring->records[ring->head] = *record;
    ring->head = (ring->head + 1) % ring->capacity;
    if (ring->count < ring->capacity) ring->count++;
    else ring->overwritten++;
}

size_t history_ring_read(const history_ring_t *ring, uint64_t after, uint64_t through,
                         history_record_t *out, size_t limit, bool *cursor_lost)
{
    const history_record_t *oldest = history_ring_at(ring, 0);
    *cursor_lost = oldest && after && after < oldest->sequence - 1;
    size_t low = 0, high = ring->count;
    /* Sequence numbers are monotonic but may have gaps after queue overflow. */
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        if (history_ring_at(ring, middle)->sequence <= after) low = middle + 1;
        else high = middle;
    }
    size_t copied = 0;
    for (size_t i = low; i < ring->count && copied < limit; i++) {
        const history_record_t *record = history_ring_at(ring, i);
        if (through && record->sequence > through) break;
        out[copied++] = *record;
    }
    return copied;
}
