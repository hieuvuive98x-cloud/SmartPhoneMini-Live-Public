#pragma once
#include <stdint.h>
#include <stdlib.h>
#include "esp_err.h"
static inline void esp_restart(void) { exit(0); }
static inline uint32_t esp_get_free_heap_size(void) { return 4 * 1024 * 1024; }
static inline uint32_t esp_get_minimum_free_heap_size(void) { return 3 * 1024 * 1024; }
static inline uint32_t esp_random(void) { return (uint32_t)rand() ^ ((uint32_t)rand() << 15); }
