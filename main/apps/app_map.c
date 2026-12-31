// SMARTPHONEMINI - Ride Map HUD App (Phong cach HUD ngang 320x240, OpenStreetMap + Cache SD + Bluetooth GPS)
// Toan bo framebuffer ban do (132 KB), cache 8 tile (1 MB), HTTP buffer (64 KB) va stack task mang
// deu dat trong PSRAM de tranh tran/phan manh SRAM noi va giu hinh anh muot, khong vo hinh.
#include "apps/apps.h"

#include "ui/glass_icons.h"
#include <errno.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include "board.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sys/gemini_live.h"
#include "sys/player.h"
#include "sys/ride_ble.h"
#include "sys/sdcard.h"
#include "sys/timesync.h"
#include "sys/wifi_mgr.h"
#include "ui/app_mgr.h"
#include "ui/ctrlcenter.h"
#include "ui/font_vi.h"
#include "ui/i18n.h"
#include "ui/kit.h"
#include "ui/theme.h"

// LodePNG tich hop san trong LVGL (cap phat tren PSRAM qua lv_mem_psram.c)
unsigned lodepng_decode32(unsigned char **out, unsigned *w, unsigned *h, const unsigned char *in, size_t insize);

static const char *TAG = "ride_map";

#define PSRAM_CAPS     (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define SCR_W          320
#define SCR_H          240
#define DOCK_W         44
#define MAP_W          (SCR_W - DOCK_W)    // 276 px
#define MAP_H          SCR_H               // 240 px
#define TILE_SZ        256
#define TILE_CACHE_N   8                   // 8 x 128 KB = 1 MB trong PSRAM
#define PNG_MAX_BYTES  (96 * 1024)
#define WK_STACK       12288               // 12 KB trong PSRAM (du cho TLS + LodePNG)
#define RETRY_FAIL_US  5000000LL           // thu tai lai tile loi sau 5 giay khi co mang
#define ZOOM_MIN       11
#define ZOOM_MAX       18
#define ZOOM_DEFAULT   15
#define MAP_SD_DIR     SDCARD_ROOT "/Maps"

// ---------------------------------------------------------------- tien ich toa do Slippy Map

static void latlon_to_px(double lat, double lon, int zoom, double *px, double *py)
{
    if (lat > 85.0511) lat = 85.0511;
    if (lat < -85.0511) lat = -85.0511;
    double n = (double)(1 << zoom);
    double lat_rad = lat * M_PI / 180.0;
    *px = ((lon + 180.0) / 360.0) * n * TILE_SZ;
    *py = (1.0 - log(tan(lat_rad) + 1.0 / cos(lat_rad)) / M_PI) * 0.5 * n * TILE_SZ;
}

static void px_to_latlon(double px, double py, int zoom, double *lat, double *lon)
{
    double n = (double)(1 << zoom);
    *lon = (px / (n * TILE_SZ)) * 360.0 - 180.0;
    double y = M_PI * (1.0 - 2.0 * py / (n * TILE_SZ));
    *lat = atan(sinh(y)) * 180.0 / M_PI;
    if (*lat > 85.0511) *lat = 85.0511;
    if (*lat < -85.0511) *lat = -85.0511;
}

static inline uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

// Chuyen 1 pixel RGBA tu OSM sang RGB565 (che do Toi: xanh navy phat sang phong cach EZRide HUD)
static inline uint16_t osm_pixel_to_565(uint8_t r, uint8_t g, uint8_t b, bool dark)
{
    if (!dark) {
        return rgb565(r, g, b);
    }
    // Dao sang thong minh: nen trang -> xanh dem (#0B1830), duong -> xanh cyan/trang sang ro net
    int inv_r = 255 - r;
    int inv_g = 255 - g;
    int inv_b = 255 - b;
    // Giu do tuong phan cao cho duong chinh (vang/cam/trang tren OSM)
    int lum = (r * 77 + g * 150 + b * 29) >> 8;
    int out_r, out_g, out_b;
    if (lum > 235) {
        // Duong trang/nen sang tren OSM -> xanh cyan nhat noi bat tren nen toi
        out_r = 46;
        out_g = 112;
        out_b = 178;
    } else if (r > g + 25 && r > 180) {
        // Quoc lo / cao toc (cam/vang) -> xanh ngoc sang ro
        out_r = 72;
        out_g = 205;
        out_b = 255;
    } else if (b > r + 20 && b > 170) {
        // Song / ho -> xanh dam sau
        out_r = 6;
        out_g = 20;
        out_b = 48;
    } else {
        // Nen dat / nha / chu -> xanh dem + chu sang nhe
        out_r = 10 + (inv_r * 55) / 255;
        out_g = 22 + (inv_g * 105) / 255;
        out_b = 46 + (inv_b * 150) / 255;
    }
    if (out_r > 255) out_r = 255;
    if (out_g > 255) out_g = 255;
    if (out_b > 255) out_b = 255;
    return rgb565((uint8_t)out_r, (uint8_t)out_g, (uint8_t)out_b);
}

// ---------------------------------------------------------------- bo dem tile (PSRAM)

typedef struct {
    int z, x, y;
    bool dark;
    bool valid;
    bool failed;
    int64_t retry_after_us;
    uint32_t stamp;
    uint16_t *pix;      // 256 x 256 RGB565 trong PSRAM
} tile_slot_t;

typedef struct {
    int z, x, y;
    bool dark;
} tile_req_t;

typedef struct {
    volatile bool stop;
    volatile bool hud_open;
    uint16_t *fb;                  // MAP_W x MAP_H RGB565 trong PSRAM
    ride_pt_t *draw_pts;           // bo dem 5000 diem polyline trong PSRAM (40 KB PSRAM, 0 byte SRAM/stack)
    bool saved_bg_wake;            // luu trang thai AI nghe ngam de tam tat khi chuyen vao Ban do
    tile_slot_t cache[TILE_CACHE_N];
    uint32_t stamp_seq;
    SemaphoreHandle_t cache_mtx;
    QueueHandle_t req_q;
    TaskHandle_t wk_task;

    // Trang thai ban do (chi task LVGL doc/ghi)
    double center_lat;
    double center_lon;
    int zoom;
    bool dark_mode;
    bool follow_gps;
    bool dirty_map;
    uint32_t last_path_gen;
    bool dragging;
    lv_point_t drag_p0;
    double drag_px0, drag_py0;

    // UI Portrait (man cho/dieu khien ngan + yeu cau the nho)
    lv_obj_t *port_root;
    lv_obj_t *port_ready_box;
    lv_obj_t *port_sd_box;
    lv_obj_t *port_ble_lbl;
    lv_obj_t *port_gps_lbl;
    lv_timer_t *auto_hud_tm;
    bool sd_listener_reg;

    // UI Landscape HUD 320x240
    lv_obj_t *hud_page;
    lv_obj_t *canvas;
    lv_obj_t *dock_time;
    lv_obj_t *dock_ble;
    lv_obj_t *dock_bat;
    lv_obj_t *btn_gps;
    lv_obj_t *btn_theme;
    lv_obj_t *top_pill;
    lv_obj_t *top_lbl;
    lv_obj_t *road_pill;
    lv_obj_t *road_lbl;
    lv_obj_t *spd_ring;
    lv_obj_t *spd_val;
    lv_obj_t *lim_lbl;
    lv_timer_t *hud_tm;
} map_state_t;

static map_state_t *s_m;

static void set_landscape(bool on)
{
    lv_display_set_rotation(NULL, on ? LV_DISPLAY_ROTATION_90 : LV_DISPLAY_ROTATION_0);
    if (on) {
        lv_obj_add_flag(lv_layer_top(), LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_remove_flag(lv_layer_top(), LV_OBJ_FLAG_HIDDEN);
    }
}

static void render_map_async(void *p);

// ---------------------------------------------------------------- tai & cache tile (task nen)

static void ensure_sd_dir(int z, int x)
{
    char p[96];
    mkdir(MAP_SD_DIR, 0775);
    snprintf(p, sizeof(p), MAP_SD_DIR "/%d", z);
    mkdir(p, 0775);
    snprintf(p, sizeof(p), MAP_SD_DIR "/%d/%d", z, x);
    mkdir(p, 0775);
}

static size_t sd_read_tile(int z, int x, int y, uint8_t *buf, size_t cap)
{
    if (!sdcard_present() || !sdcard_io_begin()) {
        return 0;
    }
    char path[112];
    snprintf(path, sizeof(path), MAP_SD_DIR "/%d/%d/%d.png", z, x, y);
    FILE *f = fopen(path, "rb");
    size_t n = 0;
    if (f) {
        n = fread(buf, 1, cap, f);
        fclose(f);
    }
    sdcard_io_end();
    return n;
}

static void sd_write_tile(int z, int x, int y, const uint8_t *buf, size_t len)
{
    if (!sdcard_present() || !sdcard_io_begin()) {
        return;
    }
    ensure_sd_dir(z, x);
    char path[112];
    snprintf(path, sizeof(path), MAP_SD_DIR "/%d/%d/%d.png", z, x, y);
    FILE *f = fopen(path, "wb");
    if (f) {
        fwrite(buf, 1, len, f);
        fclose(f);
    }
    sdcard_io_end();
}

static size_t http_fetch_url(const char *url, uint8_t *buf, size_t cap)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_GET,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 4500,
        .buffer_size = 2048,
        .user_agent = "SmartPhoneMini-HUD/1.0 (ESP32-S3)",
    };
    esp_http_client_handle_t h = esp_http_client_init(&cfg);
    if (!h) {
        return 0;
    }
    size_t got = 0;
    if (esp_http_client_open(h, 0) == ESP_OK) {
        esp_http_client_fetch_headers(h);
        int st = esp_http_client_get_status_code(h);
        if (st == 200) {
            while (got < cap) {
                int r = esp_http_client_read(h, (char *)buf + got, (int)(cap - got));
                if (r <= 0) {
                    break;
                }
                got += (size_t)r;
            }
        } else {
            ESP_LOGW(TAG, "OSM HTTP %d (%s)", st, url);
        }
        esp_http_client_close(h);
    }
    esp_http_client_cleanup(h);
    return got;
}

static size_t http_download_tile(map_state_t *m, int z, int x, int y, uint8_t *buf, size_t cap)
{
    if (m->stop || wifi_mgr_get_state() != WIFI_MGR_CONNECTED) {
        return 0;
    }
    static const char *const hosts[] = {
        "https://tile.openstreetmap.org",
        "https://tile.openstreetmap.de",
    };
    char url[128];
    for (int i = 0; i < 2 && !m->stop; i++) {
        snprintf(url, sizeof(url), "%s/%d/%d/%d.png", hosts[i], z, x, y);
        size_t got = http_fetch_url(url, buf, cap);
        if (got > 0) {
            return got;
        }
    }
    return 0;
}

static int find_slot_locked(map_state_t *m, int z, int x, int y, bool dark)
{
    int64_t now = esp_timer_get_time();
    for (int i = 0; i < TILE_CACHE_N; i++) {
        if (m->cache[i].z == z && m->cache[i].x == x && m->cache[i].y == y && m->cache[i].dark == dark) {
            if (m->cache[i].valid) {
                return i;
            }
            if (m->cache[i].failed) {
                if (now >= m->cache[i].retry_after_us) {
                    m->cache[i].failed = false;
                    return -1;
                }
                return i;
            }
        }
    }
    return -1;
}

static int alloc_lru_slot_locked(map_state_t *m)
{
    int best = 0;
    uint32_t oldest = UINT32_MAX;
    for (int i = 0; i < TILE_CACHE_N; i++) {
        if (!m->cache[i].valid && !m->cache[i].failed) {
            return i;
        }
        if (m->cache[i].stamp < oldest) {
            oldest = m->cache[i].stamp;
            best = i;
        }
    }
    return best;
}

static void free_map_state(map_state_t *m)
{
    if (!m) return;
    for (int i = 0; i < TILE_CACHE_N; i++) {
        if (m->cache[i].pix) {
            free(m->cache[i].pix);
        }
    }
    if (m->draw_pts) free(m->draw_pts);
    if (m->fb) free(m->fb);
    if (m->req_q) vQueueDeleteWithCaps(m->req_q);
    if (m->cache_mtx) vSemaphoreDelete(m->cache_mtx);
    free(m);
}

static void map_worker_task(void *arg)
{
    map_state_t *m = arg;
    uint8_t *png_buf = heap_caps_malloc(PNG_MAX_BYTES, PSRAM_CAPS);

    while (!m->stop && png_buf) {
        tile_req_t req;
        if (xQueueReceive(m->req_q, &req, pdMS_TO_TICKS(150)) != pdTRUE) {
            continue;
        }
        if (m->stop || !sdcard_present()) {
            continue;
        }

        // Bo qua neu da co trong cache
        xSemaphoreTake(m->cache_mtx, portMAX_DELAY);
        int exist = find_slot_locked(m, req.z, req.x, req.y, req.dark);
        xSemaphoreGive(m->cache_mtx);
        if (exist >= 0) {
            continue;
        }

        size_t png_len = sd_read_tile(req.z, req.x, req.y, png_buf, PNG_MAX_BYTES);
        bool from_sd = png_len > 0;
        if (!from_sd) {
            png_len = http_download_tile(m, req.z, req.x, req.y, png_buf, PNG_MAX_BYTES);
            if (png_len > 0 && !m->stop) {
                sd_write_tile(req.z, req.x, req.y, png_buf, png_len);
                ESP_LOGI(TAG, "Saved tile to SD: %d/%d/%d.png (%u B)", req.z, req.x, req.y, (unsigned)png_len);
            }
        }

        bool ok = false;
        lv_draw_buf_t *dbuf = NULL;
        unsigned w = 0, h = 0;
        if (png_len > 0 && !m->stop) {
            // LVGL 9.6 lodepng tra ve lv_draw_buf_t* (du lieu RGBA nam tai dbuf->data, giai phong bang lv_draw_buf_destroy)
            if (lodepng_decode32((unsigned char **)&dbuf, &w, &h, png_buf, png_len) == 0 &&
                dbuf && dbuf->data && w == TILE_SZ && h == TILE_SZ) {
                ok = true;
            }
        }

        if (!m->stop) {
            xSemaphoreTake(m->cache_mtx, portMAX_DELAY);
            int slot = alloc_lru_slot_locked(m);
            tile_slot_t *s = &m->cache[slot];
            if (!s->pix) {
                s->pix = heap_caps_malloc(TILE_SZ * TILE_SZ * 2, PSRAM_CAPS);
            }
            s->z = req.z;
            s->x = req.x;
            s->y = req.y;
            s->dark = req.dark;
            s->stamp = ++m->stamp_seq;
            if (ok && s->pix) {
                const uint8_t *p = dbuf->data;
                uint16_t *dst = s->pix;
                for (int i = 0; i < TILE_SZ * TILE_SZ; i++, p += 4) {
                    dst[i] = osm_pixel_to_565(p[0], p[1], p[2], req.dark);
                }
                s->valid = true;
                s->failed = false;
                s->retry_after_us = 0;
            } else {
                s->valid = false;
                s->failed = true;
                s->retry_after_us = esp_timer_get_time() + RETRY_FAIL_US;
            }
            xSemaphoreGive(m->cache_mtx);
        }

        if (dbuf) {
            lv_draw_buf_destroy(dbuf);
        }

        if (!m->stop && m->hud_open && lvgl_port_lock(0)) {
            lv_async_call(render_map_async, m);
            lvgl_port_unlock();
        }
    }

    free(png_buf);
    // Cho hieu ung dong cua app_mgr ket thuc truoc khi giai phong fb/state (tranh use-after-free)
    vTaskDelay(pdMS_TO_TICKS(350));
    free_map_state(m);
    vTaskDeleteWithCaps(NULL);
}

// ---------------------------------------------------------------- ve ban do + mui ten len canvas PSRAM

static void draw_filled_circle(uint16_t *fb, int cx, int cy, int r, uint16_t col)
{
    int r2 = r * r;
    for (int dy = -r; dy <= r; dy++) {
        int y = cy + dy;
        if (y < 0 || y >= MAP_H) continue;
        for (int dx = -r; dx <= r; dx++) {
            int x = cx + dx;
            if (x < 0 || x >= MAP_W) continue;
            if (dx * dx + dy * dy <= r2) {
                fb[y * MAP_W + x] = col;
            }
        }
    }
}

// Cat doan thang vao khung [minx..maxx, miny..maxy] bang thuat toan Liang-Barsky (chinh xac tung pixel, khong lech duong)
static bool clip_segment(float *x0, float *y0, float *x1, float *y1, float minx, float miny, float maxx, float maxy)
{
    float dx = *x1 - *x0, dy = *y1 - *y0;
    float t0 = 0.0f, t1 = 1.0f;
    float p[4] = { -dx, dx, -dy, dy };
    float q[4] = { *x0 - minx, maxx - *x0, *y0 - miny, maxy - *y0 };
    for (int i = 0; i < 4; i++) {
        if (p[i] == 0.0f) {
            if (q[i] < 0.0f) return false;
        } else {
            float t = q[i] / p[i];
            if (p[i] < 0.0f) {
                if (t > t1) return false;
                if (t > t0) t0 = t;
            } else {
                if (t < t0) return false;
                if (t < t1) t1 = t;
            }
        }
    }
    float nx0 = *x0 + t0 * dx, ny0 = *y0 + t0 * dy;
    float nx1 = *x0 + t1 * dx, ny1 = *y0 + t1 * dy;
    *x0 = nx0; *y0 = ny0; *x1 = nx1; *y1 = ny1;
    return true;
}

// Ve doan thang co do day (radius px) tren framebuffer PSRAM (cat chinh xac vao man hinh -> bam sat duong 100%)
static void draw_thick_line(uint16_t *fb, int x0, int y0, int x1, int y1, int radius, uint16_t col)
{
    float pad = (float)(radius + 2);
    float fx0 = (float)x0, fy0 = (float)y0, fx1 = (float)x1, fy1 = (float)y1;
    if (!clip_segment(&fx0, &fy0, &fx1, &fy1, -pad, -pad, (float)MAP_W + pad, (float)MAP_H + pad)) {
        return;
    }
    int cx0 = (int)lroundf(fx0), cy0 = (int)lroundf(fy0);
    int cx1 = (int)lroundf(fx1), cy1 = (int)lroundf(fy1);
    int dx = abs(cx1 - cx0), dy = abs(cy1 - cy0);
    int steps = dx > dy ? dx : dy;
    if (steps == 0) {
        draw_filled_circle(fb, cx0, cy0, radius, col);
        return;
    }
    float fx = (float)cx0, fy = (float)cy0;
    float sx = (float)(cx1 - cx0) / (float)steps;
    float sy = (float)(cy1 - cy0) / (float)steps;
    for (int i = 0; i <= steps; i++) {
        int px = (int)(fx + 0.5f);
        int py = (int)(fy + 0.5f);
        if (radius <= 0) {
            if (px >= 0 && px < MAP_W && py >= 0 && py < MAP_H) fb[py * MAP_W + px] = col;
        } else {
            draw_filled_circle(fb, px, py, radius, col);
        }
        fx += sx;
        fy += sy;
    }
}

// Loc nhanh theo khung toa do (min_lat..max_lat, min_lon..max_lon) dang hien tren man hinh:
// bo qua ngay cac doan ngoai man hinh (< 0.05 ms cho ca 5000 diem!), chi tinh luong giac & ve doan nhin thay!
static void draw_polyline_pts(uint16_t *fb, const ride_pt_t *pts, int n, int zoom, int left_px, int top_px,
                              float min_lat, float max_lat, float min_lon, float max_lon,
                              int radius, uint16_t col)
{
    if (n < 2) return;
    for (int i = 0; i < n - 1; i++) {
        float la0 = pts[i].lat, lo0 = pts[i].lon;
        float la1 = pts[i + 1].lat, lo1 = pts[i + 1].lon;
        if ((la0 < min_lat && la1 < min_lat) || (la0 > max_lat && la1 > max_lat) ||
            (lo0 < min_lon && lo1 < min_lon) || (lo0 > max_lon && lo1 > max_lon)) {
            continue;
        }
        double px0, py0, px1, py1;
        latlon_to_px(la0, lo0, zoom, &px0, &py0);
        latlon_to_px(la1, lo1, zoom, &px1, &py1);
        int x0 = (int)floor(px0) - left_px;
        int y0 = (int)floor(py0) - top_px;
        int x1 = (int)floor(px1) - left_px;
        int y1 = (int)floor(py1) - top_px;
        draw_thick_line(fb, x0, y0, x1, y1, radius, col);
    }
}

static void draw_nav_arrow(uint16_t *fb, int cx, int cy, float heading_deg, bool dark)
{
    // Vong tron nen trang/xanh quanh mui ten giong EZRide HUD
    draw_filled_circle(fb, cx, cy, 15, dark ? rgb565(18, 42, 78) : rgb565(240, 246, 255));
    draw_filled_circle(fb, cx, cy, 13, rgb565(0, 180, 255));
    draw_filled_circle(fb, cx, cy, 11, rgb565(12, 32, 64));

    // Ve mui ten huong (tam giac xoay theo heading_deg; 0 = Bac/Len)
    float rad = (heading_deg - 90.0f) * (float)M_PI / 180.0f;
    float ca = cosf(rad), sa = sinf(rad);
    float tip_x = cx + ca * 9.0f, tip_y = cy + sa * 9.0f;
    float l_x = cx + cosf(rad + 2.4f) * 7.5f, l_y = cy + sinf(rad + 2.4f) * 7.5f;
    float r_x = cx + cosf(rad - 2.4f) * 7.5f, r_y = cy + sinf(rad - 2.4f) * 7.5f;

    int minx = cx - 10, maxx = cx + 10;
    int miny = cy - 10, maxy = cy + 10;
    uint16_t col = rgb565(110, 235, 255);
    for (int y = miny; y <= maxy; y++) {
        if (y < 0 || y >= MAP_H) continue;
        for (int x = minx; x <= maxx; x++) {
            if (x < 0 || x >= MAP_W) continue;
            float e1 = (l_x - tip_x) * (y - tip_y) - (l_y - tip_y) * (x - tip_x);
            float e2 = (r_x - l_x) * (y - l_y) - (r_y - l_y) * (x - l_x);
            float e3 = (tip_x - r_x) * (y - r_y) - (tip_y - r_y) * (x - r_x);
            if ((e1 >= 0 && e2 >= 0 && e3 >= 0) || (e1 <= 0 && e2 <= 0 && e3 <= 0)) {
                fb[y * MAP_W + x] = col;
            }
        }
    }
}

static void render_map(map_state_t *m)
{
    if (!m || !m->fb || !m->canvas || !m->hud_open) {
        return;
    }
    double cpx, cpy;
    latlon_to_px(m->center_lat, m->center_lon, m->zoom, &cpx, &cpy);

    // Goc tren-trai cua khung nhin (tam GPS dat hoi thap xuong y = 62% de nhin xa phia truoc giong HUD)
    int cursor_y = m->follow_gps ? (MAP_H * 62 / 100) : (MAP_H / 2);
    int left_px = (int)floor(cpx) - (MAP_W / 2);
    int top_px = (int)floor(cpy) - cursor_y;

    int tx0 = left_px >= 0 ? (left_px / TILE_SZ) : ((left_px - TILE_SZ + 1) / TILE_SZ);
    int ty0 = top_px >= 0 ? (top_px / TILE_SZ) : ((top_px - TILE_SZ + 1) / TILE_SZ);
    int tx1 = (left_px + MAP_W - 1) / TILE_SZ;
    int ty1 = (top_px + MAP_H - 1) / TILE_SZ;
    int max_t = 1 << m->zoom;

    // Nen luoi xanh dem (hien thi khi tile dang tai hoac offline)
    uint16_t bg_c = m->dark_mode ? rgb565(10, 22, 46) : rgb565(220, 228, 236);
    uint16_t grid_c = m->dark_mode ? rgb565(22, 46, 86) : rgb565(196, 206, 218);
    for (int y = 0; y < MAP_H; y++) {
        uint16_t *row = m->fb + y * MAP_W;
        bool gy = ((top_px + y) & 31) == 0;
        for (int x = 0; x < MAP_W; x++) {
            row[x] = (gy || ((left_px + x) & 31) == 0) ? grid_c : bg_c;
        }
    }

    // Ghep cac tile da co vao framebuffer PSRAM, yeu cau tai cac tile thieu
    xSemaphoreTake(m->cache_mtx, portMAX_DELAY);
    for (int ty = ty0; ty <= ty1; ty++) {
        if (ty < 0 || ty >= max_t) continue;
        for (int tx = tx0; tx <= tx1; tx++) {
            int wx = ((tx % max_t) + max_t) % max_t;
            int idx = find_slot_locked(m, m->zoom, wx, ty, m->dark_mode);
            if (idx >= 0 && m->cache[idx].valid && m->cache[idx].pix) {
                m->cache[idx].stamp = ++m->stamp_seq;
                int dst_x0 = tx * TILE_SZ - left_px;
                int dst_y0 = ty * TILE_SZ - top_px;
                int sx0 = dst_x0 < 0 ? -dst_x0 : 0;
                int sy0 = dst_y0 < 0 ? -dst_y0 : 0;
                int dx0 = dst_x0 < 0 ? 0 : dst_x0;
                int dy0 = dst_y0 < 0 ? 0 : dst_y0;
                int cw = TILE_SZ - sx0;
                if (dx0 + cw > MAP_W) cw = MAP_W - dx0;
                int ch = TILE_SZ - sy0;
                if (dy0 + ch > MAP_H) ch = MAP_H - dy0;
                if (cw > 0 && ch > 0) {
                    const uint16_t *src = m->cache[idx].pix;
                    for (int r = 0; r < ch; r++) {
                        memcpy(m->fb + (dy0 + r) * MAP_W + dx0,
                               src + (sy0 + r) * TILE_SZ + sx0,
                               (size_t)cw * 2);
                    }
                }
            } else if (idx < 0 && m->req_q) {
                tile_req_t rq = {.z = m->zoom, .x = wx, .y = ty, .dark = m->dark_mode};
                xQueueSend(m->req_q, &rq, 0);
            }
        }
    }
    xSemaphoreGive(m->cache_mtx);

    // Tinh khung dia ly dang hien tren man hinh (+ le 16px) de loc nhanh 5000 diem
    double vp_lat_top, vp_lon_left, vp_lat_bot, vp_lon_right;
    px_to_latlon((double)(left_px - 16), (double)(top_px - 16), m->zoom, &vp_lat_top, &vp_lon_left);
    px_to_latlon((double)(left_px + MAP_W + 16), (double)(top_px + MAP_H + 16), m->zoom, &vp_lat_bot, &vp_lon_right);
    float min_lat = (float)(vp_lat_bot < vp_lat_top ? vp_lat_bot : vp_lat_top);
    float max_lat = (float)(vp_lat_bot > vp_lat_top ? vp_lat_bot : vp_lat_top);
    float min_lon = (float)(vp_lon_left < vp_lon_right ? vp_lon_left : vp_lon_right);
    float max_lon = (float)(vp_lon_left > vp_lon_right ? vp_lon_left : vp_lon_right);

    // 1. Ve tuyen duong dan duong (toi da 5000 diem OSRM bam sat tung met, dung bo dem PSRAM) + ghim diem den
    ride_pt_t *pts = m->draw_pts;
    int rn = pts ? ride_ble_get_route(pts, RIDE_ROUTE_MAX) : 0;
    if (rn >= 2) {
        uint16_t outline_c = m->dark_mode ? rgb565(6, 18, 38) : rgb565(255, 255, 255);
        uint16_t route_c   = m->dark_mode ? rgb565(0, 240, 175) : rgb565(10, 132, 255);
        draw_polyline_pts(m->fb, pts, rn, m->zoom, left_px, top_px, min_lat, max_lat, min_lon, max_lon, 3, outline_c);
        draw_polyline_pts(m->fb, pts, rn, m->zoom, left_px, top_px, min_lat, max_lat, min_lon, max_lon, 2, route_c);
        // Ve ghim diem den (vong trang + tam do)
        double dpx, dpy;
        latlon_to_px(pts[rn - 1].lat, pts[rn - 1].lon, m->zoom, &dpx, &dpy);
        int dx = (int)floor(dpx) - left_px;
        int dy = (int)floor(dpy) - top_px;
        if (dx >= -10 && dx < MAP_W + 10 && dy >= -10 && dy < MAP_H + 10) {
            draw_filled_circle(m->fb, dx, dy, 7, rgb565(255, 255, 255));
            draw_filled_circle(m->fb, dx, dy, 5, rgb565(255, 59, 48));
            draw_filled_circle(m->fb, dx, dy, 2, rgb565(255, 255, 255));
        }
    }

    // 2. Ve vet hanh trinh da di chuyen (breadcrumb trail mau cam phat sang)
    int tn = pts ? ride_ble_get_trail(pts, RIDE_TRAIL_MAX) : 0;
    if (tn >= 2) {
        uint16_t trail_c = m->dark_mode ? rgb565(255, 178, 30) : rgb565(255, 102, 0);
        draw_polyline_pts(m->fb, pts, tn, m->zoom, left_px, top_px, min_lat, max_lat, min_lon, max_lon, 1, trail_c);
    }

    // 3. Ve mui ten vi tri GPS len tren cung
    ride_nav_t nav;
    ride_ble_get(&nav);
    double gpx, gpy;
    latlon_to_px(nav.lat, nav.lon, m->zoom, &gpx, &gpy);
    int gx = (int)floor(gpx) - left_px;
    int gy = (int)floor(gpy) - top_px;
    if (gx >= -16 && gx < MAP_W + 16 && gy >= -16 && gy < MAP_H + 16) {
        draw_nav_arrow(m->fb, gx, gy, (float)nav.heading_deg, m->dark_mode);
    }

    m->last_path_gen = ride_ble_path_gen();
    lv_obj_invalidate(m->canvas);
    m->dirty_map = false;
}

static void render_map_async(void *p)
{
    map_state_t *m = p;
    if (s_m == m && m->hud_open) {
        render_map(m);
    }
}

// ---------------------------------------------------------------- su kien HUD

static void hud_zoom_in_cb(lv_event_t *e)
{
    (void)e;
    if (!s_m || s_m->zoom >= ZOOM_MAX) return;
    s_m->zoom++;
    render_map(s_m);
}

static void hud_zoom_out_cb(lv_event_t *e)
{
    (void)e;
    if (!s_m || s_m->zoom <= ZOOM_MIN) return;
    s_m->zoom--;
    render_map(s_m);
}

static void hud_theme_cb(lv_event_t *e)
{
    (void)e;
    if (!s_m) return;
    s_m->dark_mode = !s_m->dark_mode;
    lv_obj_set_style_border_color(s_m->btn_theme, lv_color_hex(s_m->dark_mode ? 0x64D2FF : 0xFFB340), 0);
    render_map(s_m);
}

static void update_gps_btn_style(map_state_t *m)
{
    if (!m || !m->btn_gps) return;
    lv_obj_set_style_border_color(m->btn_gps, lv_color_hex(m->follow_gps ? 0x30D158 : 0x8E8E93), 0);
    lv_obj_set_style_bg_color(m->btn_gps, lv_color_hex(m->follow_gps ? 0x124A28 : 0x13223D), 0);
}

static void hud_gps_cb(lv_event_t *e)
{
    (void)e;
    if (!s_m) return;
    // Bam nut GPS de BAT/TAT che do khoa cung vi tri ban than o tam man hinh
    s_m->follow_gps = !s_m->follow_gps;
    if (s_m->follow_gps) {
        ride_nav_t nav;
        ride_ble_get(&nav);
        s_m->center_lat = nav.lat;
        s_m->center_lon = nav.lon;
        s_m->dragging = false;
    }
    update_gps_btn_style(s_m);
    render_map(s_m);
}

static void close_map_async(void *p)
{
    (void)p;
    app_mgr_close();
}

static void hud_exit_cb(lv_event_t *e)
{
    (void)e;
    lv_async_call(close_map_async, NULL);
}

static void map_touch_cb(lv_event_t *e)
{
    if (!s_m || !s_m->hud_open) return;
    lv_indev_t *indev = lv_indev_active();
    if (!indev) return;
    lv_point_t pt;
    lv_indev_get_point(indev, &pt);
    lv_event_code_t code = lv_event_get_code(e);

    if (code == LV_EVENT_PRESSED) {
        // Khi dang bat Khoa vi tri (follow_gps = true): khong cho vuot troi khoi tam ban than
        if (s_m->follow_gps) {
            s_m->dragging = false;
            return;
        }
        s_m->dragging = true;
        s_m->drag_p0 = pt;
        latlon_to_px(s_m->center_lat, s_m->center_lon, s_m->zoom, &s_m->drag_px0, &s_m->drag_py0);
    } else if (code == LV_EVENT_PRESSING && s_m->dragging && !s_m->follow_gps) {
        int dx = pt.x - s_m->drag_p0.x;
        int dy = pt.y - s_m->drag_p0.y;
        if (abs(dx) > 3 || abs(dy) > 3) {
            px_to_latlon(s_m->drag_px0 - dx, s_m->drag_py0 - dy, s_m->zoom, &s_m->center_lat, &s_m->center_lon);
            render_map(s_m);
        }
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        s_m->dragging = false;
    }
}

static const char *turn_arrow_str(int code)
{
    switch (code) {
    case RIDE_TURN_STRAIGHT: return "^ ";
    case RIDE_TURN_RIGHT:    return "> ";
    case RIDE_TURN_LEFT:     return "< ";
    case RIDE_TURN_UTURN:    return "U ";
    case RIDE_TURN_ARRIVE:   return "* ";
    default:                 return "";
    }
}

static void set_lbl_if_changed(lv_obj_t *lbl, const char *txt)
{
    if (lbl && txt && strcmp(lv_label_get_text(lbl), txt) != 0) {
        i18n_label_raw(lbl, txt);
    }
}

static void hud_timer_cb(lv_timer_t *t)
{
    (void)t;
    map_state_t *m = s_m;
    if (!m || !m->hud_open) return;

    // Giu man hinh sang khi dang xem HUD dan duong
    lv_display_trigger_activity(NULL);

    // Cap nhat dong ho & pin o dock trai (chi doi khi khac de tranh invalidate LVGL moi 350ms)
    char buf[96];
    if (timesync_is_valid()) {
        time_t now = time(NULL);
        struct tm tm_now;
        localtime_r(&now, &tm_now);
        snprintf(buf, sizeof(buf), "%02d:%02d", tm_now.tm_hour, tm_now.tm_min);
        set_lbl_if_changed(m->dock_time, buf);
    }
    int bp = board_battery_percent();
    if (bp >= 0) {
        snprintf(buf, sizeof(buf), "%d%%", bp);
        set_lbl_if_changed(m->dock_bat, buf);
    }

    ride_nav_t nav;
    ride_ble_get(&nav);

    lv_color_t ble_col = lv_color_hex(nav.connected ? 0x38B6FF : 0x5A6678);
    if (!lv_color_eq(lv_obj_get_style_text_color(m->dock_ble, 0), ble_col)) {
        lv_obj_set_style_text_color(m->dock_ble, ble_col, 0);
    }

    // Cap nhat toc do & vong canh bao gioi han
    snprintf(buf, sizeof(buf), "%d", nav.speed_kmh);
    set_lbl_if_changed(m->spd_val, buf);
    bool over = nav.speed_limit > 0 && nav.speed_kmh > nav.speed_limit;
    lv_color_t ring_col = lv_color_hex(over ? 0xFF453A : (nav.connected ? 0x64D2FF : 0x7A869A));
    if (!lv_color_eq(lv_obj_get_style_border_color(m->spd_ring, 0), ring_col)) {
        lv_obj_set_style_border_color(m->spd_ring, ring_col, 0);
    }
    if (nav.speed_limit > 0) {
        snprintf(buf, sizeof(buf), "MAX %d", nav.speed_limit);
        set_lbl_if_changed(m->lim_lbl, buf);
    } else {
        set_lbl_if_changed(m->lim_lbl, "km/h");
    }

    // Thanh chi duong phia tren
    if (nav.nav_text[0]) {
        if (nav.nav_dist[0]) {
            snprintf(buf, sizeof(buf), "%s%s - %s", turn_arrow_str(nav.turn_code), nav.nav_text, nav.nav_dist);
        } else {
            snprintf(buf, sizeof(buf), "%s%s", turn_arrow_str(nav.turn_code), nav.nav_text);
        }
        set_lbl_if_changed(m->top_lbl, buf);
    } else if (nav.connected) {
        snprintf(buf, sizeof(buf), "BLE GPS - Z%d%s", m->zoom,
                 wifi_mgr_get_state() == WIFI_MGR_CONNECTED ? " - OSM" : " - Offline");
        set_lbl_if_changed(m->top_lbl, buf);
    } else {
        set_lbl_if_changed(m->top_lbl, "Chờ BLE: SmartPhoneMini-HUD");
    }

    // Nhan ten duong / thanh pho phia duoi
    if (nav.road[0]) {
        set_lbl_if_changed(m->road_lbl, nav.road);
    } else if (nav.city[0]) {
        set_lbl_if_changed(m->road_lbl, nav.city);
    } else {
        snprintf(buf, sizeof(buf), "%.4f, %.4f", m->center_lat, m->center_lon);
        set_lbl_if_changed(m->road_lbl, buf);
    }

    // Tu dong bam theo GPS dien thoai (hoac vi tri IP dinh vi)
    if (m->follow_gps && (nav.has_gps || nav.has_loc)) {
        double dlat = fabs(m->center_lat - nav.lat);
        double dlon = fabs(m->center_lon - nav.lon);
        if (dlat > 0.00001 || dlon > 0.00001) {
            m->center_lat = nav.lat;
            m->center_lon = nav.lon;
            m->dirty_map = true;
        }
    }
    // Xu ly lenh dieu khien Ban do tu xa gui tu app dien thoai (BLE / APK)
    int rcmd = ride_ble_take_cmd();
    if (rcmd == RIDE_CMD_ZOOM_IN && m->zoom < ZOOM_MAX) {
        m->zoom++;
        m->dirty_map = true;
    } else if (rcmd == RIDE_CMD_ZOOM_OUT && m->zoom > ZOOM_MIN) {
        m->zoom--;
        m->dirty_map = true;
    } else if (rcmd == RIDE_CMD_TOGGLE_THEME) {
        m->dark_mode = !m->dark_mode;
        if (m->btn_theme) {
            lv_obj_set_style_border_color(m->btn_theme, lv_color_hex(m->dark_mode ? 0x64D2FF : 0xFFB340), 0);
        }
        m->dirty_map = true;
    } else if (rcmd == RIDE_CMD_TOGGLE_LOCK) {
        m->follow_gps = !m->follow_gps;
        if (m->follow_gps) {
            m->center_lat = nav.lat;
            m->center_lon = nav.lon;
            m->dragging = false;
        }
        update_gps_btn_style(m);
        m->dirty_map = true;
    }

    if (ride_ble_path_gen() != m->last_path_gen) {
        m->dirty_map = true;
    }
    if (m->dirty_map) {
        render_map(m);
    }
}

// ---------------------------------------------------------------- dung giao dien HUD ngang 320x240

static lv_obj_t *make_dock_btn(lv_obj_t *parent, const char *sym, uint32_t border_hex, lv_event_cb_t cb)
{
    lv_obj_t *b = lv_obj_create(parent);
    lv_obj_remove_style_all(b);
    lv_obj_set_size(b, 32, 32);
    lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(0x13223D), 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(0x284778), LV_STATE_PRESSED);
    lv_obj_set_style_border_width(b, 1, 0);
    lv_obj_set_style_border_color(b, lv_color_hex(border_hex), 0);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(b, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *l = lv_label_create(b);
    i18n_label_raw(l, sym);
    lv_obj_set_style_text_font(l, &font_vi_14, 0);
    lv_obj_set_style_text_color(l, lv_color_white(), 0);
    lv_obj_center(l);
    return b;
}

static void on_hud_pop(void)
{
    if (!s_m) {
        set_landscape(false);
        return;
    }
    s_m->hud_open = false;
    if (s_m->hud_tm) {
        lv_timer_delete(s_m->hud_tm);
        s_m->hud_tm = NULL;
    }
    if (s_m->canvas) {
        lv_obj_add_flag(s_m->canvas, LV_OBJ_FLAG_HIDDEN);
    }
    s_m->hud_page = NULL;
    s_m->canvas = NULL;
    set_landscape(false);
}

static void open_hud_landscape(void)
{
    map_state_t *m = s_m;
    if (!m || m->hud_open || !sdcard_present()) return;

    ctrlcenter_close(false);
    set_landscape(true);
    lv_obj_t *root = app_mgr_push_fullscreen(on_hud_pop);
    if (!root) {
        set_landscape(false);
        return;
    }
    m->hud_page = root;
    m->hud_open = true;
    lv_obj_set_style_bg_color(root, lv_color_hex(0x081120), 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
    lv_obj_remove_flag(root, LV_OBJ_FLAG_SCROLLABLE);

    // 1. Vung ban do ben phai (276 x 240, canvas RGB565 nam trong PSRAM)
    m->canvas = lv_canvas_create(root);
    lv_obj_set_pos(m->canvas, DOCK_W, 0);
    lv_obj_set_size(m->canvas, MAP_W, MAP_H);
    lv_canvas_set_buffer(m->canvas, m->fb, MAP_W, MAP_H, LV_COLOR_FORMAT_RGB565);
    lv_obj_add_flag(m->canvas, LV_OBJ_FLAG_CLICKABLE | APP_MGR_NO_BACK_GESTURE);
    lv_obj_remove_flag(m->canvas, LV_OBJ_FLAG_GESTURE_BUBBLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(m->canvas, map_touch_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(m->canvas, map_touch_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(m->canvas, map_touch_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(m->canvas, map_touch_cb, LV_EVENT_PRESS_LOST, NULL);

    // 2. Thanh Dock ben trai (44 x 240) kieu EZRide
    lv_obj_t *dock = lv_obj_create(root);
    lv_obj_remove_style_all(dock);
    lv_obj_set_pos(dock, 0, 0);
    lv_obj_set_size(dock, DOCK_W, SCR_H);
    lv_obj_set_style_bg_color(dock, lv_color_hex(0x09101E), 0);
    lv_obj_set_style_bg_opa(dock, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(dock, LV_BORDER_SIDE_RIGHT, 0);
    lv_obj_set_style_border_width(dock, 1, 0);
    lv_obj_set_style_border_color(dock, lv_color_hex(0x1E3557), 0);
    lv_obj_set_flex_flow(dock, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(dock, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_ver(dock, 6, 0);
    lv_obj_remove_flag(dock, LV_OBJ_FLAG_SCROLLABLE);

    // Gio + BLE + Pin
    lv_obj_t *top_info = lv_obj_create(dock);
    lv_obj_remove_style_all(top_info);
    lv_obj_set_size(top_info, DOCK_W - 4, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(top_info, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(top_info, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(top_info, 1, 0);

    m->dock_time = lv_label_create(top_info);
    i18n_label_raw(m->dock_time, "--:--");
    lv_obj_set_style_text_font(m->dock_time, &font_vi_12, 0);
    lv_obj_set_style_text_color(m->dock_time, lv_color_white(), 0);

    m->dock_ble = lv_label_create(top_info);
    i18n_label_raw(m->dock_ble, LV_SYMBOL_BLUETOOTH);
    lv_obj_set_style_text_font(m->dock_ble, &font_vi_14, 0);
    lv_obj_set_style_text_color(m->dock_ble, lv_color_hex(0x5A6678), 0);

    m->dock_bat = lv_label_create(top_info);
    i18n_label_raw(m->dock_bat, "--%");
    lv_obj_set_style_text_font(m->dock_bat, &font_vi_12, 0);
    lv_obj_set_style_text_color(m->dock_bat, lv_color_hex(0xA0B4CE), 0);

    // Nut chuc nang dock trai
    make_dock_btn(dock, "+", 0x3D6BA6, hud_zoom_in_cb);
    make_dock_btn(dock, "-", 0x3D6BA6, hud_zoom_out_cb);
    m->btn_theme = make_dock_btn(dock, LV_SYMBOL_EYE_OPEN, m->dark_mode ? 0x64D2FF : 0xFFB340, hud_theme_cb);
    m->btn_gps = make_dock_btn(dock, LV_SYMBOL_GPS, m->follow_gps ? 0x30D158 : 0x8E8E93, hud_gps_cb);
    update_gps_btn_style(m);
    make_dock_btn(dock, LV_SYMBOL_LEFT, 0xFF6961, hud_exit_cb);

    // 3. Thanh noi phia tren ban do (Chi duong / Trang thai BLE)
    m->top_pill = lv_obj_create(root);
    lv_obj_remove_style_all(m->top_pill);
    lv_obj_set_size(m->top_pill, MAP_W - 16, 30);
    lv_obj_set_pos(m->top_pill, DOCK_W + 8, 8);
    lv_obj_set_style_radius(m->top_pill, 15, 0);
    lv_obj_set_style_bg_color(m->top_pill, lv_color_hex(0x0B1528), 0);
    lv_obj_set_style_bg_opa(m->top_pill, 220, 0);
    lv_obj_set_style_border_width(m->top_pill, 1, 0);
    lv_obj_set_style_border_color(m->top_pill, lv_color_hex(0x38B6FF), 0);
    lv_obj_set_style_border_opa(m->top_pill, 180, 0);
    lv_obj_remove_flag(m->top_pill, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    m->top_lbl = lv_label_create(m->top_pill);
    lv_obj_set_width(m->top_lbl, MAP_W - 32);
    lv_label_set_long_mode(m->top_lbl, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_align(m->top_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(m->top_lbl, &font_vi_14, 0);
    lv_obj_set_style_text_color(m->top_lbl, lv_color_white(), 0);
    i18n_label_raw(m->top_lbl, "Chờ BLE: SmartPhoneMini-HUD");
    lv_obj_center(m->top_lbl);

    // 4. Nhan ten duong phia duoi giua (giong QL1A)
    m->road_pill = lv_obj_create(root);
    lv_obj_remove_style_all(m->road_pill);
    lv_obj_set_size(m->road_pill, 146, 24);
    lv_obj_set_pos(m->road_pill, DOCK_W + 64, SCR_H - 32);
    lv_obj_set_style_radius(m->road_pill, 12, 0);
    lv_obj_set_style_bg_color(m->road_pill, lv_color_hex(0x0B1528), 0);
    lv_obj_set_style_bg_opa(m->road_pill, 225, 0);
    lv_obj_set_style_border_width(m->road_pill, 1, 0);
    lv_obj_set_style_border_color(m->road_pill, lv_color_hex(0x64D2FF), 0);
    lv_obj_remove_flag(m->road_pill, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    m->road_lbl = lv_label_create(m->road_pill);
    lv_obj_set_width(m->road_lbl, 134);
    lv_label_set_long_mode(m->road_lbl, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_align(m->road_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(m->road_lbl, &font_vi_12, 0);
    lv_obj_set_style_text_color(m->road_lbl, lv_color_hex(0x8EE4FF), 0);
    i18n_label_raw(m->road_lbl, "Đang định vị...");
    lv_obj_center(m->road_lbl);

    // 5. Vong tron toc do goc duoi phai (54 x 54 px, giong vong 95 km/h)
    m->spd_ring = lv_obj_create(root);
    lv_obj_remove_style_all(m->spd_ring);
    lv_obj_set_size(m->spd_ring, 54, 54);
    lv_obj_set_pos(m->spd_ring, SCR_W - 62, SCR_H - 62);
    lv_obj_set_style_radius(m->spd_ring, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(m->spd_ring, lv_color_hex(0x091324), 0);
    lv_obj_set_style_bg_opa(m->spd_ring, 235, 0);
    lv_obj_set_style_border_width(m->spd_ring, 3, 0);
    lv_obj_set_style_border_color(m->spd_ring, lv_color_hex(0x64D2FF), 0);
    lv_obj_remove_flag(m->spd_ring, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    m->spd_val = lv_label_create(m->spd_ring);
    i18n_label_raw(m->spd_val, "0");
    lv_obj_set_style_text_font(m->spd_val, &font_vi_20, 0);
    lv_obj_set_style_text_color(m->spd_val, lv_color_white(), 0);
    lv_obj_align(m->spd_val, LV_ALIGN_CENTER, 0, -6);

    m->lim_lbl = lv_label_create(m->spd_ring);
    i18n_label_raw(m->lim_lbl, "km/h");
    lv_obj_set_style_text_font(m->lim_lbl, &font_vi_12, 0);
    lv_obj_set_style_text_color(m->lim_lbl, lv_color_hex(0xA6C8EB), 0);
    lv_obj_align(m->lim_lbl, LV_ALIGN_CENTER, 0, 12);

    render_map(m);
    m->hud_tm = lv_timer_create(hud_timer_cb, 350, NULL);
}

// ---------------------------------------------------------------- man hinh mo dau (doc) + kiem tra the nho SD

static void auto_open_hud_cb(lv_timer_t *t)
{
    lv_timer_delete(t);
    if (s_m) {
        s_m->auto_hud_tm = NULL;
        if (sdcard_present()) {
            open_hud_landscape();
        }
    }
}

static void sync_sd_ui(map_state_t *m, bool auto_open)
{
    if (!m) return;
    bool has_sd = sdcard_present();
    if (m->port_sd_box) {
        if (has_sd) lv_obj_add_flag(m->port_sd_box, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_remove_flag(m->port_sd_box, LV_OBJ_FLAG_HIDDEN);
    }
    if (m->port_ready_box) {
        if (has_sd) lv_obj_remove_flag(m->port_ready_box, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(m->port_ready_box, LV_OBJ_FLAG_HIDDEN);
    }
    if (!has_sd) {
        if (m->auto_hud_tm) {
            lv_timer_delete(m->auto_hud_tm);
            m->auto_hud_tm = NULL;
        }
        if (m->hud_open) {
            app_mgr_pop_page();
        }
    } else {
        ride_ble_start();
        if (auto_open && !m->hud_open && !m->auto_hud_tm) {
            m->auto_hud_tm = lv_timer_create(auto_open_hud_cb, 350, NULL);
        }
    }
}

static void on_sd_change(bool present)
{
    (void)present;
    if (!s_m) return;
    sync_sd_ui(s_m, true);
}

static void open_hud_btn_cb(lv_event_t *e)
{
    (void)e;
    if (!s_m) return;
    if (!sdcard_present()) {
        sync_sd_ui(s_m, false);
        return;
    }
    open_hud_landscape();
}

static void retry_sd_btn_cb(lv_event_t *e)
{
    (void)e;
    if (!s_m) return;
    sync_sd_ui(s_m, true);
}

static void map_create(lv_obj_t *content)
{
    map_state_t *m = heap_caps_calloc(1, sizeof(*m), PSRAM_CAPS);
    if (!m) {
        return;
    }
    m->fb = heap_caps_calloc(MAP_W * MAP_H, sizeof(uint16_t), PSRAM_CAPS);
    m->draw_pts = heap_caps_malloc(RIDE_ROUTE_MAX * sizeof(ride_pt_t), PSRAM_CAPS);
    m->cache_mtx = xSemaphoreCreateMutex();
    m->req_q = xQueueCreateWithCaps(16, sizeof(tile_req_t), PSRAM_CAPS);
    if (!m->fb || !m->draw_pts || !m->cache_mtx || !m->req_q) {
        free_map_state(m);
        return;
    }

    // CHE DO CHUYEN BAN DO (nhu firmware doc lap): tam dung AI nghe ngam trong RAM (khong ghi NVS)
    // + dung nhac + tat LED de don toan bo CPU & RAM cho Ban do + BLE GPS muot nhat!
    m->saved_bg_wake = glive_bg_is_enabled();
    if (m->saved_bg_wake) {
        glive_bg_pause(true);
        ESP_LOGI(TAG, "Dedicated Map Mode: paused background AI wake listener");
    }
    player_stop();
    board_rgb_set(0, 0, 0);

    ride_nav_t nav;
    ride_ble_get(&nav);
    m->center_lat = nav.lat;
    m->center_lon = nav.lon;
    m->zoom = ZOOM_DEFAULT;
    m->dark_mode = true;
    m->follow_gps = true;
    m->port_root = content;
    s_m = m;

    // Khoi dong task tai & luu tile vao the nho (stack 12 KB trong PSRAM)
    if (xTaskCreatePinnedToCoreWithCaps(map_worker_task, "map_wk", WK_STACK, m, 3, &m->wk_task, 0, MALLOC_CAP_SPIRAM) != pdPASS) {
        m->wk_task = NULL;
    }

    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(content, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_all(content, 14, 0);
    lv_obj_set_style_pad_row(content, 10, 0);

    // 1. Khung yeu cau lap the nho SD (hien khi chua co the nho)
    m->port_sd_box = lv_obj_create(content);
    lv_obj_remove_style_all(m->port_sd_box);
    lv_obj_set_size(m->port_sd_box, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(m->port_sd_box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(m->port_sd_box, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(m->port_sd_box, 10, 0);

    lv_obj_t *sd_card = kit_card(m->port_sd_box);
    lv_obj_set_style_pad_all(sd_card, 14, 0);
    lv_obj_set_style_pad_row(sd_card, 8, 0);
    lv_obj_set_flex_align(sd_card, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *sd_ico = lv_label_create(sd_card);
    i18n_label_raw(sd_ico, LV_SYMBOL_SD_CARD);
    lv_obj_set_style_text_font(sd_ico, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(sd_ico, lv_color_hex(0xFFB340), 0);

    lv_obj_t *sd_ttl = lv_label_create(sd_card);
    i18n_label_raw(sd_ttl, "Cần lắp thẻ nhớ");
    lv_obj_set_style_text_font(sd_ttl, &font_vi_20, 0);
    lv_obj_set_style_text_color(sd_ttl, lv_color_white(), 0);

    lv_obj_t *sd_desc = lv_label_create(sd_card);
    i18n_label_raw(sd_desc, "Bản đồ cần thẻ nhớ microSD (FAT32) để tự tải & lưu bản đồ vào /sdcard/Maps. Vui lòng lắp thẻ nhớ rồi thử lại.");
    lv_obj_set_width(sd_desc, 184);
    lv_label_set_long_mode(sd_desc, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_text_align(sd_desc, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(sd_desc, &font_vi_12, 0);
    lv_obj_set_style_text_opa(sd_desc, 220, 0);

    lv_obj_t *btn_retry = kit_button(m->port_sd_box, "Kiểm tra lại thẻ nhớ", lv_color_hex(0x0A84FF));
    lv_obj_add_event_cb(btn_retry, retry_sd_btn_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *btn_back = kit_button(m->port_sd_box, "Quay lại", lv_color_hex(0x3A3A3C));
    lv_obj_add_event_cb(btn_back, hud_exit_cb, LV_EVENT_CLICKED, NULL);

    // 2. Khung san sang (hien khi da co the nho SD -> tu dong mo HUD ngang sau 350ms)
    m->port_ready_box = lv_obj_create(content);
    lv_obj_remove_style_all(m->port_ready_box);
    lv_obj_set_size(m->port_ready_box, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(m->port_ready_box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(m->port_ready_box, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(m->port_ready_box, 12, 0);

    lv_obj_t *card = kit_card(m->port_ready_box);
    lv_obj_set_style_pad_all(card, 14, 0);
    lv_obj_set_style_pad_row(card, 6, 0);

    lv_obj_t *t = lv_label_create(card);
    i18n_label_raw(t, "Ride HUD - Bản đồ BLE");
    lv_obj_set_style_text_font(t, &font_vi_20, 0);

    m->port_ble_lbl = lv_label_create(card);
    i18n_label_raw(m->port_ble_lbl, "Bluetooth: SmartPhoneMini-HUD");
    lv_obj_set_style_text_font(m->port_ble_lbl, &font_vi_14, 0);
    lv_obj_set_style_text_color(m->port_ble_lbl, lv_color_hex(0x64D2FF), 0);

    m->port_gps_lbl = lv_label_create(card);
    i18n_label_raw(m->port_gps_lbl, "Thẻ nhớ OK - Tự tải & lưu bản đồ tại /sdcard/Maps.");
    lv_obj_set_width(m->port_gps_lbl, 180);
    lv_label_set_long_mode(m->port_gps_lbl, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_text_font(m->port_gps_lbl, &font_vi_12, 0);
    lv_obj_set_style_text_opa(m->port_gps_lbl, 200, 0);

    lv_obj_t *btn = kit_button(m->port_ready_box, "Mở HUD ngang (320x240)", lv_color_hex(0x0A84FF));
    lv_obj_add_event_cb(btn, open_hud_btn_cb, LV_EVENT_CLICKED, NULL);

    sdcard_add_listener(on_sd_change);
    m->sd_listener_reg = true;
    sync_sd_ui(m, true);
}

static void map_destroy(void)
{
    map_state_t *m = s_m;
    s_m = NULL;
    if (!m) {
        return;
    }
    if (m->sd_listener_reg) {
        sdcard_remove_listener(on_sd_change);
        m->sd_listener_reg = false;
    }
    m->stop = true;
    m->hud_open = false;
    if (m->auto_hud_tm) {
        lv_timer_delete(m->auto_hud_tm);
        m->auto_hud_tm = NULL;
    }
    if (m->hud_tm) {
        lv_timer_delete(m->hud_tm);
        m->hud_tm = NULL;
    }
    set_landscape(false);

    // Dung quang ba BLE khi thoat app Ban do & khoi phuc AI nghe ngam (chi trong RAM, khong ghi NVS)
    ride_ble_stop();
    if (m->saved_bg_wake) {
        glive_bg_pause(false);
        ESP_LOGI(TAG, "Exited Map Mode: restored background AI wake listener");
    }

    // Neu task nen dang chay, task nen tu giai phong m an toan khi thoat (tranh use-after-free)
    if (!m->wk_task) {
        free_map_state(m);
    }
}

const app_desc_t app_map = {
    .name = "Bản đồ",
    .icon = LV_SYMBOL_GPS,
    .icon_img = &glass_ico_map,
    .color = LV_COLOR_MAKE(0x0A, 0x6E, 0xBD),
    .create = map_create,
    .destroy = map_destroy,
};
