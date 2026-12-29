#pragma once
#include <stdint.h>
typedef struct {
    char version[32];
    char project_name[32];
    char time[16];
    char date[16];
    char idf_ver[32];
} esp_app_desc_t;
static inline const esp_app_desc_t *esp_app_get_description(void) {
    static const esp_app_desc_t d = { "1.0-live-sim", "SmartPhoneMini-Live", __TIME__, __DATE__, "v5.4.1" };
    return &d;
}
