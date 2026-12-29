#pragma once
#include <stddef.h>
#include "esp_err.h"
static inline esp_err_t esp_spiffs_info(const char *part, size_t *total, size_t *used) {
    (void)part; if (total) *total = 9u * 1024u * 1024u; if (used) *used = 512u * 1024u; return ESP_OK;
}
