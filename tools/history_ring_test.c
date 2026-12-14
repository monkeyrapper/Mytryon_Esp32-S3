#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "history_ring.h"

static unsigned random_state = 0x913acd;
static unsigned next_random(void)
{
    random_state = random_state * 1664525u + 1013904223u;
    return random_state;
}

static void check_capacity(size_t capacity)
{
    history_record_t *storage = calloc(capacity + 2, sizeof(*storage));
    history_record_t *reference = calloc(capacity, sizeof(*reference));
    history_record_t page[66];
    assert(storage && reference);
    memset(storage, 0x7d, sizeof(*storage));
    memset(storage + capacity + 1, 0x7d, sizeof(*storage));
    history_record_t guard = storage[0];
    history_ring_t ring;
    history_ring_init(&ring, storage + 1, capacity);
    size_t count = 0;
    uint64_t sequence = 0;
    bool lost;
    assert(history_ring_read(&ring, 0, 0, page, 64, &lost) == 0 && !lost);
    unsigned iterations = capacity == 3600 ? 20000 : 10000;
    for (unsigned n = 0; n < iterations; n++) {
        sequence += 1 + next_random() % 3; /* Include real-world sequence gaps. */
        history_record_t record = {.sequence = sequence, .uptime_ms = sequence * 100,
            .internal_free = next_random(), .psram_free = next_random(),
            .internal_largest = next_random(), .stack_min_bytes = next_random()};
        if (count == capacity) {
            memmove(reference, reference + 1, (capacity - 1) * sizeof(*reference));
            count--;
        }
        reference[count++] = record;
        history_ring_append(&ring, &record);
        assert(ring.count == count && ring.overwritten == (n + 1 > capacity ? n + 1 - capacity : 0));
        assert(memcmp(history_ring_at(&ring, 0), reference, sizeof(record)) == 0);
        assert(memcmp(history_ring_at(&ring, count - 1), reference + count - 1, sizeof(record)) == 0);
        assert(history_ring_at(&ring, count) == NULL);
        uint64_t after = next_random() % (sequence + 10);
        uint64_t through = next_random() % 2 ? next_random() % (sequence + 10) : 0;
        size_t limit = 1 + next_random() % 64;
        memset(page, 0x7d, sizeof(page));
        size_t actual = history_ring_read(&ring, after, through, page + 1, limit, &lost);
        assert(lost == (after && after < reference[0].sequence - 1));
        size_t expected = 0;
        for (size_t i = 0; i < count && expected < limit; i++) {
            if (reference[i].sequence > after && (!through || reference[i].sequence <= through)) {
                assert(expected < actual);
                assert(memcmp(page + 1 + expected, reference + i, sizeof(record)) == 0);
                expected++;
            }
        }
        assert(actual == expected);
        assert(memcmp(page, &guard, sizeof(guard)) == 0);
        assert(memcmp(page + 1 + actual, &guard, sizeof(guard)) == 0);
        assert(memcmp(storage, &guard, sizeof(guard)) == 0);
        assert(memcmp(storage + capacity + 1, &guard, sizeof(guard)) == 0);
    }
    printf("PASS ring capacity=%zu, randomized writes=%u, wrap, gaps, snapshots, cursors and bounds\n", capacity, iterations);
    free(storage); free(reference);
}

int main(void)
{
    check_capacity(1); check_capacity(2); check_capacity(17); check_capacity(3600);
    return 0;
}
