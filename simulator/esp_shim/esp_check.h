#pragma once
#include "esp_err.h"
#include "esp_log.h"
#define ESP_RETURN_ON_ERROR(x, tag, fmt, ...) do { esp_err_t __e=(x); if(__e!=ESP_OK){ESP_LOGE(tag, fmt, ##__VA_ARGS__); return __e;} } while(0)
#define ESP_RETURN_ON_FALSE(a, err, tag, fmt, ...) do { if(!(a)){ESP_LOGE(tag, fmt, ##__VA_ARGS__); return err;} } while(0)
