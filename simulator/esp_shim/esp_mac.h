#pragma once
#include <stdint.h>
#include "esp_err.h"
typedef enum { ESP_MAC_WIFI_STA = 0, ESP_MAC_BT = 2 } esp_mac_type_t;
static inline esp_err_t esp_read_mac(uint8_t *mac, esp_mac_type_t t) {
    (void)t; mac[0]=0x24; mac[1]=0x58; mac[2]=0x7C; mac[3]=0xE3; mac[4]=0x28; mac[5]=0x01; return ESP_OK;
}
