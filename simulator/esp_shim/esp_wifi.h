#pragma once
#include <stdint.h>
#include "esp_err.h"
typedef struct { uint8_t bssid[6]; uint8_t ssid[33]; int8_t rssi; } wifi_ap_record_t;
