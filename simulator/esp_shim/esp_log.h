#pragma once
#include <stdio.h>
#include "esp_timer.h"

#define ESP_LOGE(tag, fmt, ...) fprintf(stderr, "E (%lld) %s: " fmt "\n", (long long)(esp_timer_get_time()/1000), tag, ##__VA_ARGS__)
#define ESP_LOGW(tag, fmt, ...) fprintf(stderr, "W (%lld) %s: " fmt "\n", (long long)(esp_timer_get_time()/1000), tag, ##__VA_ARGS__)
#define ESP_LOGI(tag, fmt, ...) fprintf(stderr, "I (%lld) %s: " fmt "\n", (long long)(esp_timer_get_time()/1000), tag, ##__VA_ARGS__)
#define ESP_LOGD(tag, fmt, ...) ((void)0)
#define ESP_LOGV(tag, fmt, ...) ((void)0)
