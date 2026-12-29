// SMARTPHONEMINI - BLE HUD Telemetry & Route Receiver (Nordic UART Service over NimBLE)
// Nhan GPS, toc do, ten duong, thanh pho, lo trinh (polyline) tu app dien thoai qua BLE
// va tu dong ghi vet hanh trinh da di de ve len ban do + cap nhat vi tri cho Thoi tiet.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Ma mui ten chi duong tu app dien thoai
enum {
    RIDE_TURN_NONE = 0,
    RIDE_TURN_STRAIGHT = 1,
    RIDE_TURN_RIGHT = 2,
    RIDE_TURN_LEFT = 3,
    RIDE_TURN_UTURN = 4,
    RIDE_TURN_ARRIVE = 5,
};

#define RIDE_ROUTE_MAX 5000
#define RIDE_TRAIL_MAX 256

typedef struct {
    float lat;
    float lon;
} ride_pt_t;

typedef struct {
    bool connected;          // dien thoai dang ket noi BLE
    bool has_gps;            // da nhan toa do GPS that tu dien thoai
    bool has_loc;            // da co vi tri (GPS that hoac dinh vi IP Wi-Fi)
    double lat;
    double lon;
    int speed_kmh;           // toc do hien tai (km/h)
    int speed_limit;         // gioi han toc do (0 = an)
    int heading_deg;         // huong di chuyen 0..359
    int turn_code;           // RIDE_TURN_*
    int phone_bat;           // % pin dien thoai (-1 neu khong co)
    char road[48];           // ten duong hien tai (vd "QL1A")
    char city[48];           // thanh pho / tinh hien tai (dong bo sang app Thoi tiet)
    char nav_text[64];       // chi dan tiep theo (vd "Rẽ phải")
    char nav_dist[24];       // khoang cach toi diem re (vd "250m")
    int64_t last_rx_us;      // thoi diem nhan goi cuoi (esp_timer_get_time)
} ride_nav_t;

// Khoi tao NimBLE (neu chua) va bat quang ba BLE "SmartPhoneMini-HUD".
esp_err_t ride_ble_start(void);
// Tat quang ba BLE (ngat ket noi neu dang noi) khi thoat app Ban do de tiet kiem pin & RF.
void ride_ble_stop(void);
// Doc ban chup du lieu GPS/HUD an toan luong (goi duoc tu LVGL / task bat ky).
void ride_ble_get(ride_nav_t *out);
// Trang thai ket noi nhanh.
bool ride_ble_connected(void);

// Doc tuyen duong dan duong (tu app dien thoai OSRM) & vet hanh trinh da di chuyen.
int ride_ble_get_route(ride_pt_t *out, int max_pts);
int ride_ble_get_trail(ride_pt_t *out, int max_pts);
// Tang moi khi tuyen duong hoac vet hanh trinh thay doi (de Ban do tu ve lai).
uint32_t ride_ble_path_gen(void);
void ride_ble_clear_trail(void);
void ride_ble_clear_route(void);

// Chia se vi tri dinh vi theo IP (tu app Thoi tiet) lam vi tri du phong khi chua co GPS dien thoai.
void ride_ble_set_fallback_loc(double lat, double lon, const char *city);

// Ma lenh dieu khien Ban do tu xa tu app dien thoai (BLE / Simulator)
enum {
    RIDE_CMD_NONE = 0,
    RIDE_CMD_ZOOM_IN = 1,
    RIDE_CMD_ZOOM_OUT = 2,
    RIDE_CMD_TOGGLE_THEME = 3,
    RIDE_CMD_TOGGLE_LOCK = 4,
};

// Lay va xoa lenh dieu khien dang cho (goi trong hud_timer_cb cua app_map.c).
int ride_ble_take_cmd(void);

// Nap truc tiep mot goi JSON (dung chung cho BLE GATT va trinh mo phong).
void ride_ble_feed_json(const char *json);

#ifdef __cplusplus
}
#endif
