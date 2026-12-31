// SMARTPHONEMINI - BLE HUD Telemetry & Route Receiver (NimBLE GATT Server, PSRAM-backed host)
// Service UUID (NUS): 6e400001-b5a3-f393-e0a9-e50e24dcca9e
// RX Char (Write):    6e400002-b5a3-f393-e0a9-e50e24dcca9e
// TX Char (Notify):   6e400003-b5a3-f393-e0a9-e50e24dcca9e
#include "sys/ride_ble.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sdkconfig.h"
#include "cJSON.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "ride_ble";

// Mutex thay vi spinlock taskENTER_CRITICAL: tranh tat ngat CPU khi memcpy 40 KB PSRAM
// hoac tinh toan double (cos/sqrt), giup loai bo giat am thanh / vo hinh SPI / rot BLE.
static DRAM_ATTR SemaphoreHandle_t s_nav_mtx;

static void nav_lock(void)
{
    SemaphoreHandle_t m = __atomic_load_n(&s_nav_mtx, __ATOMIC_ACQUIRE);
    if (!m) {
        SemaphoreHandle_t cand = xSemaphoreCreateMutex();
        SemaphoreHandle_t expected = NULL;
        if (cand && __atomic_compare_exchange_n(&s_nav_mtx, &expected, cand, false,
                                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            m = cand;
        } else {
            if (cand) {
                vSemaphoreDelete(cand);
            }
            m = expected;
        }
    }
    if (m) {
        xSemaphoreTake(m, portMAX_DELAY);
    }
}

static void nav_unlock(void)
{
    SemaphoreHandle_t m = __atomic_load_n(&s_nav_mtx, __ATOMIC_ACQUIRE);
    if (m) {
        xSemaphoreGive(m);
    }
}
static ride_nav_t s_nav = {
    .lat = 21.028511,
    .lon = 105.854200,
    .phone_bat = -1,
};
EXT_RAM_BSS_ATTR static ride_pt_t s_route[RIDE_ROUTE_MAX];
static int s_route_n = 0;
EXT_RAM_BSS_ATTR static ride_pt_t s_trail[RIDE_TRAIL_MAX];
static int s_trail_n = 0;
static uint32_t s_path_gen = 0;
static int s_pending_cmd = RIDE_CMD_NONE;

// Khoang cach xap xi (met) giua 2 diem GPS (nhanh, du chinh xac cho loc nhieu 12m)
static float approx_dist_m(double lat1, double lon1, double lat2, double lon2)
{
    double dlat = (lat2 - lat1) * 111320.0;
    double dlon = (lon2 - lon1) * 111320.0 * cos(lat1 * 0.0174532925);
    return (float)sqrt(dlat * dlat + dlon * dlon);
}

static void trail_push_locked(double lat, double lon)
{
    if (s_trail_n > 0) {
        ride_pt_t last = s_trail[s_trail_n - 1];
        float d = approx_dist_m(last.lat, last.lon, lat, lon);
        if (d < 12.0f) {
            return; // tranh ghi trung diem khi dung yen
        }
        if (d > 500.0f) {
            s_trail_n = 0; // nhay vi tri qua xa (> 500 m) -> bat dau hanh trinh moi, khong ke duong thang cat dong
        }
    }
    if (s_trail_n >= RIDE_TRAIL_MAX) {
        memmove(&s_trail[0], &s_trail[1], (RIDE_TRAIL_MAX - 1) * sizeof(ride_pt_t));
        s_trail_n = RIDE_TRAIL_MAX - 1;
    }
    s_trail[s_trail_n].lat = (float)lat;
    s_trail[s_trail_n].lon = (float)lon;
    s_trail_n++;
    s_path_gen++;
}

static void copy_str_field(char *dst, size_t cap, const cJSON *obj, const char *key)
{
    const cJSON *v = cJSON_GetObjectItem(obj, key);
    if (cJSON_IsString(v) && v->valuestring) {
        snprintf(dst, cap, "%s", v->valuestring);
    }
}

static void append_route_array(const cJSON *arr, bool reset_first)
{
    if (!cJSON_IsArray(arr)) {
        return;
    }
    int n = cJSON_GetArraySize(arr);
    ride_pt_t pts[64];
    int k = 0;
    for (int i = 0; i < n && k < 64; i++) {
        const cJSON *p = cJSON_GetArrayItem(arr, i);
        if (cJSON_IsArray(p) && cJSON_GetArraySize(p) >= 2) {
            const cJSON *la = cJSON_GetArrayItem(p, 0);
            const cJSON *lo = cJSON_GetArrayItem(p, 1);
            if (cJSON_IsNumber(la) && cJSON_IsNumber(lo)) {
                pts[k].lat = (float)la->valuedouble;
                pts[k].lon = (float)lo->valuedouble;
                k++;
            }
        }
    }
    nav_lock();
    if (reset_first) {
        s_route_n = 0;
    }
    for (int i = 0; i < k && s_route_n < RIDE_ROUTE_MAX; i++) {
        s_route[s_route_n++] = pts[i];
    }
    s_path_gen++;
    nav_unlock();
}

void ride_ble_feed_json(const char *json)
{
    if (!json || !json[0]) {
        return;
    }
    cJSON *root = cJSON_Parse(json);
    if (!root) {
        return;
    }

    // Goi xoa/nap tuyen duong (polyline tu OSRM tren dien thoai)
    const cJSON *rt_clr = cJSON_GetObjectItem(root, "rt_clr");
    if (cJSON_IsNumber(rt_clr) && rt_clr->valueint != 0) {
        ride_ble_clear_route();
    }
    const cJSON *tr_clr = cJSON_GetObjectItem(root, "tr_clr");
    if (cJSON_IsNumber(tr_clr) && tr_clr->valueint != 0) {
        ride_ble_clear_trail();
    }
    const cJSON *cmd = cJSON_GetObjectItem(root, "cmd");
    if (cJSON_IsString(cmd) && cmd->valuestring) {
        int code = RIDE_CMD_NONE;
        if (strcmp(cmd->valuestring, "zoom_in") == 0) code = RIDE_CMD_ZOOM_IN;
        else if (strcmp(cmd->valuestring, "zoom_out") == 0) code = RIDE_CMD_ZOOM_OUT;
        else if (strcmp(cmd->valuestring, "theme") == 0) code = RIDE_CMD_TOGGLE_THEME;
        else if (strcmp(cmd->valuestring, "lock_gps") == 0) code = RIDE_CMD_TOGGLE_LOCK;
        if (code != RIDE_CMD_NONE) {
            nav_lock();
            s_pending_cmd = code;
            nav_unlock();
        }
    }
    const cJSON *rt_rst = cJSON_GetObjectItem(root, "rt_rst");
    const cJSON *rt = cJSON_GetObjectItem(root, "rt");
    if (cJSON_IsArray(rt)) {
        append_route_array(rt, rt_rst == NULL || rt_rst->valueint != 0);
    }
    const cJSON *rt_add = cJSON_GetObjectItem(root, "rt_add");
    if (cJSON_IsArray(rt_add)) {
        append_route_array(rt_add, false);
    }

    // Goi thong tin GPS / toc do / chi duong
    ride_nav_t tmp;
    nav_lock();
    tmp = s_nav;
    nav_unlock();

    bool got_gps = false;
    double new_lat = tmp.lat, new_lon = tmp.lon;
    const cJSON *lat = cJSON_GetObjectItem(root, "lat");
    const cJSON *lon = cJSON_GetObjectItem(root, "lon");
    if (cJSON_IsNumber(lat) && cJSON_IsNumber(lon)) {
        double la = lat->valuedouble;
        double lo = lon->valuedouble;
        if (la >= -85.0 && la <= 85.0 && lo >= -180.0 && lo <= 180.0 && (la != 0.0 || lo != 0.0)) {
            tmp.lat = la;
            tmp.lon = lo;
            tmp.has_gps = true;
            tmp.has_loc = true;
            new_lat = la;
            new_lon = lo;
            got_gps = true;
        }
    }
    const cJSON *spd = cJSON_GetObjectItem(root, "spd");
    if (cJSON_IsNumber(spd)) {
        int v = (int)(spd->valuedouble + 0.5);
        tmp.speed_kmh = v < 0 ? 0 : (v > 299 ? 299 : v);
    }
    const cJSON *lim = cJSON_GetObjectItem(root, "lim");
    if (cJSON_IsNumber(lim)) {
        int v = (int)(lim->valuedouble + 0.5);
        tmp.speed_limit = v < 0 ? 0 : (v > 200 ? 200 : v);
    }
    const cJSON *hdg = cJSON_GetObjectItem(root, "hdg");
    if (cJSON_IsNumber(hdg)) {
        int v = ((int)hdg->valuedouble) % 360;
        if (v < 0) v += 360;
        tmp.heading_deg = v;
    }
    const cJSON *tc = cJSON_GetObjectItem(root, "t");
    if (cJSON_IsNumber(tc)) {
        int v = (int)tc->valuedouble;
        tmp.turn_code = (v >= 0 && v <= RIDE_TURN_ARRIVE) ? v : 0;
    }
    const cJSON *bat = cJSON_GetObjectItem(root, "bat");
    if (cJSON_IsNumber(bat)) {
        int v = (int)bat->valuedouble;
        tmp.phone_bat = (v >= 0 && v <= 100) ? v : -1;
    }
    copy_str_field(tmp.road, sizeof(tmp.road), root, "rd");
    copy_str_field(tmp.city, sizeof(tmp.city), root, "city");
    copy_str_field(tmp.nav_text, sizeof(tmp.nav_text), root, "nav");
    copy_str_field(tmp.nav_dist, sizeof(tmp.nav_dist), root, "dist");
    tmp.connected = true;
    tmp.last_rx_us = esp_timer_get_time();

    nav_lock();
    s_nav = tmp;
    if (got_gps) {
        trail_push_locked(new_lat, new_lon);
    }
    nav_unlock();

    cJSON_Delete(root);
}

#ifdef CONFIG_BT_NIMBLE_ENABLED

#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/ble_uuid.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

#define BLE_DEV_NAME "SmartPhoneMini-HUD"
#define RX_LINE_MAX  1536

// 6e400001-b5a3-f393-e0a9-e50e24dcca9e (little-endian cho NimBLE)
static const ble_uuid128_t k_svc_uuid =
    BLE_UUID128_INIT(0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,
                     0x93, 0xf3, 0xa3, 0xb5, 0x01, 0x00, 0x40, 0x6e);
static const ble_uuid128_t k_rx_uuid =
    BLE_UUID128_INIT(0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,
                     0x93, 0xf3, 0xa3, 0xb5, 0x02, 0x00, 0x40, 0x6e);
static const ble_uuid128_t k_tx_uuid =
    BLE_UUID128_INIT(0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,
                     0x93, 0xf3, 0xa3, 0xb5, 0x03, 0x00, 0x40, 0x6e);

static bool s_inited;
static volatile bool s_synced;
static volatile bool s_want_adv;
static uint8_t s_own_addr_type;
static uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_tx_val_handle;
static char s_rx_buf[RX_LINE_MAX];
static size_t s_rx_len;

static void start_advertising(void);

static void feed_rx_bytes(const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        char ch = (char)data[i];
        if (ch == '\r') {
            continue;
        }
        if (ch == '\n') {
            if (s_rx_len > 0) {
                s_rx_buf[s_rx_len] = '\0';
                ride_ble_feed_json(s_rx_buf);
                s_rx_len = 0;
            }
            continue;
        }
        if (s_rx_len < RX_LINE_MAX - 1) {
            s_rx_buf[s_rx_len++] = ch;
        } else {
            s_rx_len = 0;   // tran dong -> bo va doi goi moi
        }
    }
    // Ho tro goi JSON tron khong kem '\n'
    if (s_rx_len >= 2 && s_rx_buf[0] == '{' && s_rx_buf[s_rx_len - 1] == '}') {
        s_rx_buf[s_rx_len] = '\0';
        ride_ble_feed_json(s_rx_buf);
        s_rx_len = 0;
    }
}

static int gatt_access_cb(uint16_t conn_handle, uint16_t attr_handle, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
        uint16_t total = OS_MBUF_PKTLEN(ctxt->om);
        if (total == 0 || total > 260) {
            return 0;
        }
        uint8_t tmp[260];
        uint16_t copied = 0;
        if (ble_hs_mbuf_to_flat(ctxt->om, tmp, sizeof(tmp), &copied) == 0 && copied > 0) {
            feed_rx_bytes(tmp, copied);
        }
        return 0;
    }
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        const char *ok = "{\"hud\":\"SmartPhoneMini\"}";
        os_mbuf_append(ctxt->om, ok, (uint16_t)strlen(ok));
        return 0;
    }
    return 0;
}

static const struct ble_gatt_svc_def k_gatt_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &k_svc_uuid.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = &k_rx_uuid.u,
                .access_cb = gatt_access_cb,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP,
            },
            {
                .uuid = &k_tx_uuid.u,
                .access_cb = gatt_access_cb,
                .val_handle = &s_tx_val_handle,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
            },
            {0},
        },
    },
    {0},
};

static int gap_event_cb(struct ble_gap_event *ev, void *arg)
{
    (void)arg;
    switch (ev->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (ev->connect.status == 0) {
            s_conn_handle = ev->connect.conn_handle;
            s_rx_len = 0;
            nav_lock();
            s_nav.connected = true;
            nav_unlock();
            ESP_LOGI(TAG, "BLE phone connected (handle=%u)", s_conn_handle);
        } else if (s_want_adv) {
            start_advertising();
        }
        return 0;

    case BLE_GAP_EVENT_DISCONNECT:
        s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        s_rx_len = 0;
        nav_lock();
        s_nav.connected = false;
        nav_unlock();
        ESP_LOGI(TAG, "BLE phone disconnected (reason=%d)", ev->disconnect.reason);
        if (s_want_adv) {
            start_advertising();
        }
        return 0;

    case BLE_GAP_EVENT_ADV_COMPLETE:
        if (s_want_adv && s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
            start_advertising();
        }
        return 0;

    case BLE_GAP_EVENT_MTU:
        ESP_LOGI(TAG, "BLE MTU updated: %u", ev->mtu.value);
        return 0;

    default:
        return 0;
    }
}

static void start_advertising(void)
{
    if (!s_synced || !s_want_adv) {
        return;
    }
    if (ble_gap_adv_active()) {
        return;
    }

    struct ble_hs_adv_fields adv = {0};
    adv.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    adv.name = (const uint8_t *)BLE_DEV_NAME;
    adv.name_len = (uint8_t)strlen(BLE_DEV_NAME);
    adv.name_is_complete = 1;
    int rc = ble_gap_adv_set_fields(&adv);
    if (rc != 0) {
        ESP_LOGW(TAG, "adv_set_fields rc=%d", rc);
        return;
    }

    struct ble_hs_adv_fields rsp = {0};
    rsp.uuids128 = &k_svc_uuid;
    rsp.num_uuids128 = 1;
    rsp.uuids128_is_complete = 1;
    rc = ble_gap_adv_rsp_set_fields(&rsp);
    if (rc != 0) {
        ESP_LOGW(TAG, "adv_rsp_set_fields rc=%d", rc);
    }

    struct ble_gap_adv_params params = {0};
    params.conn_mode = BLE_GAP_CONN_MODE_UND;
    params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    params.itvl_min = 160;
    params.itvl_max = 240;

    rc = ble_gap_adv_start(s_own_addr_type, NULL, BLE_HS_FOREVER, &params, gap_event_cb, NULL);
    if (rc == 0) {
        ESP_LOGI(TAG, "BLE advertising '%s'", BLE_DEV_NAME);
    } else {
        ESP_LOGW(TAG, "adv_start rc=%d", rc);
    }
}

static void on_ble_sync(void)
{
    ble_hs_util_ensure_addr(0);
    if (ble_hs_id_infer_auto(0, &s_own_addr_type) != 0) {
        ESP_LOGW(TAG, "ble_hs_id_infer_auto failed");
        return;
    }
    s_synced = true;
    if (s_want_adv) {
        start_advertising();
    }
}

static void on_ble_reset(int reason)
{
    ESP_LOGW(TAG, "NimBLE reset reason=%d", reason);
    s_synced = false;
}

static void ble_host_task(void *param)
{
    (void)param;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

esp_err_t ride_ble_start(void)
{
    s_want_adv = true;
    if (!s_inited) {
        esp_err_t err = nimble_port_init();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "nimble_port_init: %s", esp_err_to_name(err));
            return err;
        }
        ble_hs_cfg.sync_cb = on_ble_sync;
        ble_hs_cfg.reset_cb = on_ble_reset;

        ble_svc_gap_init();
        ble_svc_gatt_init();
        int rc = ble_gatts_count_cfg(k_gatt_svcs);
        if (rc == 0) {
            rc = ble_gatts_add_svcs(k_gatt_svcs);
        }
        if (rc != 0) {
            ESP_LOGE(TAG, "ble_gatts add_svcs failed rc=%d", rc);
            return ESP_FAIL;
        }
        ble_svc_gap_device_name_set(BLE_DEV_NAME);
        nimble_port_freertos_init(ble_host_task);
        s_inited = true;
        ESP_LOGI(TAG, "NimBLE started");
    } else if (s_synced && s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        start_advertising();
    }
    return ESP_OK;
}

void ride_ble_stop(void)
{
    s_want_adv = false;
    if (!s_inited || !s_synced) {
        return;
    }
    if (ble_gap_adv_active()) {
        ble_gap_adv_stop();
    }
    if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
        ble_gap_terminate(s_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
    }
}

#else

esp_err_t ride_ble_start(void)
{
    ESP_LOGW(TAG, "CONFIG_BT_NIMBLE_ENABLED=n: BLE HUD disabled");
    return ESP_ERR_NOT_SUPPORTED;
}

void ride_ble_stop(void)
{
}

#endif

void ride_ble_get(ride_nav_t *out)
{
    if (!out) {
        return;
    }
    nav_lock();
    *out = s_nav;
    nav_unlock();
}

bool ride_ble_connected(void)
{
    bool c;
    nav_lock();
    c = s_nav.connected;
    nav_unlock();
    return c;
}

int ride_ble_get_route(ride_pt_t *out, int max_pts)
{
    if (!out || max_pts <= 0) {
        return 0;
    }
    int n;
    nav_lock();
    n = s_route_n < max_pts ? s_route_n : max_pts;
    if (n > 0) {
        memcpy(out, s_route, (size_t)n * sizeof(ride_pt_t));
    }
    nav_unlock();
    return n;
}

int ride_ble_get_trail(ride_pt_t *out, int max_pts)
{
    if (!out || max_pts <= 0) {
        return 0;
    }
    int n;
    nav_lock();
    n = s_trail_n < max_pts ? s_trail_n : max_pts;
    if (n > 0) {
        memcpy(out, s_trail, (size_t)n * sizeof(ride_pt_t));
    }
    nav_unlock();
    return n;
}

uint32_t ride_ble_path_gen(void)
{
    uint32_t g;
    nav_lock();
    g = s_path_gen;
    nav_unlock();
    return g;
}

void ride_ble_clear_trail(void)
{
    nav_lock();
    s_trail_n = 0;
    s_path_gen++;
    nav_unlock();
}

void ride_ble_clear_route(void)
{
    nav_lock();
    s_route_n = 0;
    s_path_gen++;
    nav_unlock();
}

int ride_ble_take_cmd(void)
{
    int c;
    nav_lock();
    c = s_pending_cmd;
    s_pending_cmd = RIDE_CMD_NONE;
    nav_unlock();
    return c;
}

void ride_ble_set_fallback_loc(double lat, double lon, const char *city)
{
    if (lat < -85.0 || lat > 85.0 || lon < -180.0 || lon > 180.0 || (lat == 0.0 && lon == 0.0)) {
        return;
    }
    nav_lock();
    if (!s_nav.has_gps) {
        s_nav.lat = lat;
        s_nav.lon = lon;
        s_nav.has_loc = true;
        if (city && city[0]) {
            snprintf(s_nav.city, sizeof(s_nav.city), "%s", city);
        }
    }
    nav_unlock();
}
