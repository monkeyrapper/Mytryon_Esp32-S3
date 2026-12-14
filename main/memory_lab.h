#pragma once

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define MEMORY_LAB_MAX_KIB 4096U

typedef struct {
    size_t bytes;
    int64_t elapsed_ms;
    size_t failed_offset;
    uint8_t expected;
    uint8_t actual;
} memory_test_result_t;

/* The HTTP and serial console tasks share the lab through an internal mutex. */
esp_err_t memory_lab_init(void);
esp_err_t memory_lab_allocate(uint32_t kib);
size_t memory_lab_release(void);
size_t memory_lab_held_bytes(void);
esp_err_t memory_lab_test(uint32_t kib, memory_test_result_t *result);
