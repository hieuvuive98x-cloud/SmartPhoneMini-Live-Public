#pragma once
#include <stdint.h>
typedef enum { CHIP_ESP32S3 = 9 } esp_chip_model_t;
typedef struct {
    esp_chip_model_t model;
    uint32_t features;
    uint16_t revision;
    uint8_t cores;
} esp_chip_info_t;
#define CHIP_FEATURE_WIFI_BGN (1<<1)
#define CHIP_FEATURE_BLE      (1<<4)
static inline void esp_chip_info(esp_chip_info_t *out) {
    out->model = CHIP_ESP32S3; out->features = CHIP_FEATURE_WIFI_BGN | CHIP_FEATURE_BLE;
    out->revision = 2; out->cores = 2;
}
