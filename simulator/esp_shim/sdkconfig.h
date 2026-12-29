#pragma once
#define CONFIG_IDF_TARGET_ESP32S3 1
#define CONFIG_SPIRAM 1
#define CONFIG_LV_COLOR_DEPTH_16 1
#define CONFIG_LV_USE_SNAPSHOT 1
#define CONFIG_LV_USE_LODEPNG 1
#define CONFIG_LV_USE_QRCODE 1
// Host simulator uses ride_ble_feed_json() over WebSocket instead of NimBLE hardware stack
#undef CONFIG_BT_NIMBLE_ENABLED
