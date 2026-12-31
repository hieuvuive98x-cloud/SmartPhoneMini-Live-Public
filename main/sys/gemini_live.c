// SMARTPHONEMINI - Gemini Live Voice Assistant Engine (Direct WebSocket + Background Wake)
// Copyright (c) 2026 Xuan.NHT & custom Gemini Live integration - GPL-3.0 (see LICENSE)
//
// Kien truc:
//   - "glive_net"  (PSRAM stack): so huu TLS WebSocket toi Google AI Studio BidiGenerateContent,
//                                 gui setup + realtimeInput PCM 16kHz (base64), nhan audio 24kHz
//                                 (resample 3:2 -> 16kHz) + transcription + toolCall.
//   - "glive_play" (PSRAM stack): giu quyen audio duplex ES8311, phat PCM 16kHz ra loa + bip.
//   - "glive_mic"  (PSRAM stack): doc mic 16kHz + AGC, gui khung 60ms khi khong bi echo-mute.
//   - "glive_bg"   (PSRAM stack): chay ngam khi bat che do "Ngam", dung audio_try_acquire("bg_wake")
//                                 (khong bao gio gianh loa cua Nhac/YouTube/Bao thuc), tat ampli loa
//                                 de im lang tuyet doi; khi nghe tu danh thuc -> bat man hinh, mo khoa
//                                 va mo thang app Tro ly de tu ket noi Live.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "sys/gemini_live.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_timer.h"
#include "esp_transport.h"
#include "esp_transport_ssl.h"
#include "esp_transport_ws.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"
#include "nvs.h"
#include "apps/apps.h"
#include "sys/audio.h"
#include "sys/settings.h"
#include "sys/wakeword.h"
#include "sys/wifi_mgr.h"
#include "ui/alerts.h"
#include "ui/app_mgr.h"
#include "ui/idle.h"
#include "ui/lockscreen.h"

static const char *TAG = "glive";

// 2 khoa API mac dinh (co the ghi de qua NVS namespace "glive", key "api_key" va "api_key2").
// Tu dong xoay tua khi het han muc: API 1 (Live 1 -> Live 4) -> API 2 (Live 1 -> Live 4) -> quay lai API 1 (Live 1).
#define GLIVE_DEFAULT_API_KEY_1 "" // Dien Gemini API key 1 cua ban tai day (lay tai https://aistudio.google.com/apikey)
#define GLIVE_DEFAULT_API_KEY_2 "" // Dien Gemini API key 2 du phong tai day (de trong neu chi dung 1 khoa)
#define GLIVE_MAX_KEYS          2
#define GLIVE_WS_HOST           "generativelanguage.googleapis.com"
#define GLIVE_WS_PORT         443
#define GLIVE_WS_PATH_PREFIX  "/ws/google.ai.generativelanguage.v1beta.GenerativeService.BidiGenerateContent?key="

#define AUDIO_OWNER           "glive"
#define BG_AUDIO_OWNER        "bg_wake"
#define RATE                  16000
#define FRAME_MS              60
#define FRAME_SAMPLES         (RATE * FRAME_MS / 1000)   // 960 mau = 1920 byte
#define FRAME_BYTES           (FRAME_SAMPLES * 2)
#define RX_CAP                (64 * 1024)                // chua tron khung JSON audio 24kHz (~18 KB b64)
#define TX_CAP                4096
#define CONNECT_MS            12000
#define SETUP_MS              12000
#define OUTQ_LEN              24
#define INQ_LEN               160
#define NET_STACK             12288
#define MIC_STACK             12288
#define PLAY_STACK            10240
#define BG_STACK              28672
#define BEEP_MS               110
#define ECHO_TAIL_US          280000LL                   // 280 ms duoi vang sau khi loa dung
#define CLOSE_WAIT_US         2800000LL                  // cho cau tam biet toi da 2.8 s
#define PSRAM                 (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)

// AGC mic cho ES3C28P (da do thuc te tren bo)
#define AGC_TARGET            16000.0f
#define AGC_FLOOR             120
#define AGC_MAX               12.0f
#define AGC_MIN               0.5f
#define AGC_START             4.0f

enum { CMD_BARGE_IN = 1, CMD_RECONNECT, CMD_SWITCH_MODEL };

typedef enum {
    SESS_OK = 0,          // dung theo yeu cau / ngat sach
    SESS_MANUAL,          // nguoi dung doi model / bam ket noi lai
    SESS_WAIT_WIFI,       // chua co Wi-Fi hoac chua co API key
    SESS_ROTATE,          // het han muc / loi server / dut giua chung -> xoay tua sang slot ke tiep
} session_res_t;

typedef struct {
    uint16_t len;
    uint8_t data[];
} pcm_pkt_t;

typedef struct {
    volatile bool stop;
    volatile uint8_t model_idx;
    glive_cbs_t cb;
    char api_keys[GLIVE_MAX_KEYS][128];
    uint8_t key_count;
    volatile uint8_t api_idx;
    uint8_t fail_streak;
    int last_http_status;
    uint16_t last_close_code;
    char last_close_reason[96];
    bool quota_hit;

    QueueHandle_t outq;        // pcm_pkt_t* (16kHz PCM mic -> net)
    QueueHandle_t inq;         // pcm_pkt_t* (16kHz PCM net -> loa)
    QueueHandle_t cmdq;        // int (LVGL -> net)
    SemaphoreHandle_t preempt_done;

    volatile bool ws_ready;    // da nhan setupComplete
    volatile bool flush;       // xa hang loa (interrupted / barge-in)
    volatile bool beep;        // phat bip xac nhan
    volatile bool have_audio;
    volatile bool audio_lost;
    volatile bool model_speaking;   // server dang gui audio (chua turnComplete)
    volatile bool closing;          // dang cho phat xong loi chao roi tu thoat
    volatile int64_t close_deadline_us;
    volatile int64_t mic_mute_until_us;
    volatile glive_state_t st;

    // Resampler 24kHz -> 16kHz (3:2) giu trang thai giua cac goi
    int16_t rs_rem[2];
    int rs_rem_n;

    // Theo doi luot chat + kiem tra tu khoa tat
    bool user_turn_open;
    bool bot_turn_open;
    char user_accum[256];

    int refs;
} glive_ctx_t;

typedef struct {
    esp_transport_handle_t base;
    esp_transport_handle_t ws;
} wsconn_t;

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static glive_ctx_t *s_ctx;
static volatile int s_alive;
static uint8_t s_last_api_idx; // ghi nho API dang dung trong RAM giua cac lan mo app

// Trang thai dich vu nghe ngam
static volatile bool s_bg_started;
static volatile bool s_bg_enabled;
static volatile bool s_bg_paused;
static volatile bool s_bg_preempted;
static volatile bool s_bg_has_audio;
static SemaphoreHandle_t s_bg_preempt_done;

// ---------------------------------------------------------------- tien ich

static void *ps_malloc(size_t n)
{
    return heap_caps_malloc(n, PSRAM);
}

static pcm_pkt_t *pcm_pkt_new(const void *data, size_t len)
{
    pcm_pkt_t *p = ps_malloc(sizeof(pcm_pkt_t) + len);
    if (!p) {
        return NULL;
    }
    p->len = (uint16_t)len;
    if (len && data) {
        memcpy(p->data, data, len);
    }
    return p;
}

static void q_drain(QueueHandle_t q)
{
    pcm_pkt_t *p;
    while (q && xQueueReceive(q, &p, 0) == pdTRUE) {
        free(p);
    }
}

static void agc_apply(float *g, int16_t *pcm, int n, int fpeak)
{
    if (fpeak > AGC_FLOOR) {
        float want = AGC_TARGET / (float)fpeak;
        want = want > AGC_MAX ? AGC_MAX : (want < AGC_MIN ? AGC_MIN : want);
        *g = want < *g ? want : *g + (want - *g) * 0.15f;
    }
    float k = *g;
    for (int i = 0; i < n; i++) {
        float v = pcm[i] * k;
        pcm[i] = (int16_t)(v > 32767.0f ? 32767 : (v < -32768.0f ? -32768 : v));
    }
}

static void play_beep(const char *owner, int16_t *buf, int cap, float freq_hz)
{
    int n = RATE * BEEP_MS / 1000;
    int ramp = RATE / 100;
    if (n > cap) {
        n = cap;
    }
    for (int i = 0; i < n; i++) {
        float env = i < ramp ? (float)i / ramp : (i > n - ramp ? (float)(n - i) / ramp : 1.0f);
        buf[i] = (int16_t)(sinf(2.0f * (float)M_PI * freq_hz * i / RATE) * 5500.0f * env);
    }
    audio_write(owner, buf, (size_t)n * 2, 1000);
}

static void ctx_unref(glive_ctx_t *c)
{
    bool last;
    taskENTER_CRITICAL(&s_mux);
    last = --c->refs == 0;
    s_alive--;
    taskEXIT_CRITICAL(&s_mux);
    if (!last) {
        return;
    }
    q_drain(c->outq);
    q_drain(c->inq);
    if (c->outq) {
        vQueueDeleteWithCaps(c->outq);
    }
    if (c->inq) {
        vQueueDeleteWithCaps(c->inq);
    }
    if (c->cmdq) {
        vQueueDeleteWithCaps(c->cmdq);
    }
    if (c->preempt_done) {
        vSemaphoreDelete(c->preempt_done);
    }
    ESP_LOGI(TAG, "session freed");
    heap_caps_free(c);
}

static void set_state(glive_ctx_t *c, glive_state_t s)
{
    if (c->st == s) {
        return;
    }
    c->st = s;
    if (!c->stop && c->cb.state) {
        c->cb.state(s);
    }
}

static void set_status(glive_ctx_t *c, const char *t)
{
    if (!c->stop && c->cb.status) {
        c->cb.status(t);
    }
}

static void nap(glive_ctx_t *c, int ms)
{
    while (ms > 0 && !c->stop) {
        vTaskDelay(pdMS_TO_TICKS(ms > 100 ? 100 : ms));
        ms -= 100;
    }
}

const char *glive_model_label(uint8_t model_idx)
{
    return model_idx == GLIVE_MODEL_4_ID ? "Live 4" : "Live 1";
}

static const char *model_api_name(uint8_t model_idx)
{
    return model_idx == GLIVE_MODEL_4_ID ? GLIVE_MODEL_4_NAME : GLIVE_MODEL_1_NAME;
}

// ---------------------------------------------------------------- chay tren task LVGL (NVS / UI / tool)

typedef struct {
    void (*fn)(void *arg);
    void *arg;
    SemaphoreHandle_t done;
} lv_job_t;

static void lv_job_cb(void *p)
{
    lv_job_t *j = p;
    j->fn(j->arg);
    xSemaphoreGive(j->done);
}

static bool run_on_lvgl(void (*fn)(void *), void *arg)
{
    lv_job_t j = {.fn = fn, .arg = arg, .done = xSemaphoreCreateBinary()};
    if (!j.done) {
        return false;
    }
    bool ok = false;
    if (lvgl_port_lock(0)) {
        ok = lv_async_call(lv_job_cb, &j) == LV_RESULT_OK;
        lvgl_port_unlock();
    }
    if (ok) {
        xSemaphoreTake(j.done, portMAX_DELAY);
    }
    vSemaphoreDelete(j.done);
    return ok;
}

typedef struct {
    int h, m;
    bool ok;
} alarm_job_t;

static void job_alarm(void *p)
{
    alarm_job_t *j = p;
    j->ok = alarm_add((uint8_t)j->h, (uint8_t)j->m);
}

static void job_timer(void *p)
{
    timer_start(*(uint32_t *)p);
}

static void job_save_volume(void *p)
{
    settings_set_volume(*(uint8_t *)p);
}

static void request_close_async(void *p)
{
    (void)p;
    if (s_ctx && s_ctx->cb.request_close) {
        s_ctx->cb.request_close();
    }
}

static void trigger_app_close(glive_ctx_t *c)
{
    if (c->stop) {
        return;
    }
    if (lvgl_port_lock(0)) {
        lv_async_call(request_close_async, NULL);
        lvgl_port_unlock();
    }
}

// ---------------------------------------------------------------- WebSocket (TLS)

static void ws_close(wsconn_t *w)
{
    if (w->ws) {
        esp_transport_close(w->ws);
        esp_transport_destroy(w->ws);
        w->ws = NULL;
    }
    if (w->base) {
        esp_transport_destroy(w->base);
        w->base = NULL;
    }
}

static void format_slot_label(const glive_ctx_t *c, char *out, size_t cap)
{
    if (c->key_count > 1) {
        snprintf(out, cap, "API%u %s", (unsigned)(c->api_idx + 1), glive_model_label(c->model_idx));
    } else {
        snprintf(out, cap, "%s", glive_model_label(c->model_idx));
    }
}

static bool ci_contains(const char *hay, const char *needle)
{
    if (!hay || !needle || !needle[0]) {
        return false;
    }
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) {
            return true;
        }
    }
    return false;
}

static bool close_looks_quota_or_limit(uint16_t code, const char *reason)
{
    if (code == 1008 || code == 1011 || code == 1013 || code == 1007) {
        return true;
    }
    if (reason && reason[0]) {
        if (ci_contains(reason, "quota") || ci_contains(reason, "exhaust") || ci_contains(reason, "limit") ||
            ci_contains(reason, "rate") || ci_contains(reason, "429") || ci_contains(reason, "billing") ||
            ci_contains(reason, "overload") || ci_contains(reason, "unavailable") || ci_contains(reason, "exceeded") ||
            ci_contains(reason, "not found") || ci_contains(reason, "permission")) {
            return true;
        }
    }
    return false;
}

static void rotate_next_slot(glive_ctx_t *c)
{
    if (c->model_idx == GLIVE_MODEL_1_ID) {
        // Het han muc Live 1 -> nhay sang Live 4 tren cung API hien tai
        c->model_idx = GLIVE_MODEL_4_ID;
    } else {
        // Het han muc Live 4 -> nhay sang API tiep theo (API 1 -> API 2 -> quay lai API 1), bat dau tu Live 1
        c->model_idx = GLIVE_MODEL_1_ID;
        if (c->key_count > 1) {
            c->api_idx = (uint8_t)((c->api_idx + 1) % c->key_count);
        }
    }
    s_last_api_idx = c->api_idx;
    if (!c->stop && c->cb.model_changed) {
        c->cb.model_changed(c->model_idx);
    }
}

static bool ws_open(glive_ctx_t *c, wsconn_t *w)
{
    memset(w, 0, sizeof(*w));
    c->last_http_status = 0;
    if (c->key_count == 0 || c->api_idx >= c->key_count) {
        return false;
    }
    w->base = esp_transport_ssl_init();
    if (!w->base) {
        return false;
    }
    esp_transport_ssl_crt_bundle_attach(w->base, esp_crt_bundle_attach);
    w->ws = esp_transport_ws_init(w->base);
    if (!w->ws) {
        ws_close(w);
        return false;
    }
    char path[256];
    snprintf(path, sizeof(path), "%s%s", GLIVE_WS_PATH_PREFIX, c->api_keys[c->api_idx]);
    esp_transport_ws_set_path(w->ws, path);

    if (esp_transport_connect(w->ws, GLIVE_WS_HOST, GLIVE_WS_PORT, CONNECT_MS) < 0) {
        c->last_http_status = esp_transport_ws_get_upgrade_request_status(w->ws);
        char slot[24];
        format_slot_label(c, slot, sizeof(slot));
        ESP_LOGW(TAG, "ws connect failed [%s] (upgrade status %d)", slot, c->last_http_status);
        ws_close(w);
        return false;
    }
    char slot[24];
    format_slot_label(c, slot, sizeof(slot));
    ESP_LOGI(TAG, "ws connected [%s]", slot);
    return true;
}

static bool ws_send_text_buf(wsconn_t *w, char *buf, int len)
{
    if (!w->ws || len <= 0) {
        return false;
    }
    // esp_transport_ws_send_raw che mat na tai cho len buf
    int n = esp_transport_ws_send_raw(w->ws, WS_TRANSPORT_OPCODES_TEXT | WS_TRANSPORT_OPCODES_FIN, buf, len, 5000);
    return n == len;
}

static bool ws_send_cstr(wsconn_t *w, const char *s)
{
    size_t len = strlen(s);
    char *b = ps_malloc(len + 1);
    if (!b) {
        return false;
    }
    memcpy(b, s, len + 1);
    bool ok = ws_send_text_buf(w, b, (int)len);
    free(b);
    return ok;
}

// Doc mot thong diep WebSocket hoan chinh (ho tro ca frame TEXT/BINARY va ghep fragment FIN=0).
// Tra ve: >0 do dai payload trong buf, 0 khong co du lieu / frame bo qua, <0 mat ket noi.
static int ws_recv_msg(glive_ctx_t *c, wsconn_t *w, char *buf, int cap, int wait_ms)
{
    int pr = esp_transport_poll_read(w->ws, wait_ms);
    if (pr < 0) {
        return -1;
    }
    if (pr == 0) {
        return 0;
    }

    int msg_len = 0;
    bool overflow = false;
    bool first = true;

    for (;;) {
        int space = overflow ? cap : (cap - msg_len);
        char *dst = overflow ? buf : (buf + msg_len);
        int n = esp_transport_read(w->ws, dst, space > 0 ? space : cap, first ? 5000 : 3000);
        if (n < 0) {
            return -1;
        }
        int opcode = esp_transport_ws_get_read_opcode(w->ws) & 0x0F;
        int frame_total = esp_transport_ws_get_read_payload_len(w->ws);
        bool fin = esp_transport_ws_get_fin_flag(w->ws);

        if (opcode == WS_TRANSPORT_OPCODES_CLOSE) {
            c->last_close_code = 0;
            c->last_close_reason[0] = 0;
            if (n >= 2) {
                c->last_close_code = (uint16_t)(((uint8_t)dst[0] << 8) | (uint8_t)dst[1]);
                int rlen = n - 2;
                if (rlen > (int)sizeof(c->last_close_reason) - 1) {
                    rlen = (int)sizeof(c->last_close_reason) - 1;
                }
                if (rlen > 0) {
                    memcpy(c->last_close_reason, dst + 2, (size_t)rlen);
                    c->last_close_reason[rlen] = 0;
                }
            }
            ESP_LOGW(TAG, "ws close frame: code=%u reason=%s", c->last_close_code,
                     c->last_close_reason[0] ? c->last_close_reason : "(none)");
            return -1;
        }
        if (opcode == WS_TRANSPORT_OPCODES_PING || opcode == WS_TRANSPORT_OPCODES_PONG ||
            (n == 0 && frame_total == 0 && fin)) {
            if (first) {
                return 0;
            }
            continue;
        }

        // Doc not phan con lai cua cung mot WS frame (neu TCP cat nho)
        int frame_got = n;
        if (!overflow && msg_len + frame_total > cap) {
            overflow = true;
        }
        if (!overflow) {
            msg_len += n;
        }
        while (frame_got < frame_total) {
            int rem = frame_total - frame_got;
            int chunk = overflow ? (rem > cap ? cap : rem) : rem;
            int m = esp_transport_read(w->ws, overflow ? buf : (buf + msg_len), chunk, 5000);
            if (m <= 0) {
                return -1;
            }
            frame_got += m;
            if (!overflow) {
                msg_len += m;
            }
        }
        first = false;
        if (fin) {
            break;
        }
        // Con fragment tiep theo (FIN=0): cho toi 2s de nhan not
        if (esp_transport_poll_read(w->ws, 2000) <= 0) {
            return -1;
        }
    }

    if (overflow) {
        ESP_LOGW(TAG, "dropped oversized ws message (> %d B)", cap);
        return 0;
    }
    return msg_len;
}

// ---------------------------------------------------------------- Gemini Live Protocol

static bool send_setup(glive_ctx_t *c, wsconn_t *w)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *setup = cJSON_AddObjectToObject(root, "setup");
    cJSON_AddStringToObject(setup, "model", model_api_name(c->model_idx));

    cJSON *gen = cJSON_AddObjectToObject(setup, "generationConfig");
    cJSON *mods = cJSON_AddArrayToObject(gen, "responseModalities");
    cJSON_AddItemToArray(mods, cJSON_CreateString("AUDIO"));

    cJSON_AddObjectToObject(setup, "inputAudioTranscription");
    cJSON_AddObjectToObject(setup, "outputAudioTranscription");

    cJSON *sys = cJSON_AddObjectToObject(setup, "systemInstruction");
    cJSON *sparts = cJSON_AddArrayToObject(sys, "parts");
    cJSON *sp = cJSON_CreateObject();
    cJSON_AddStringToObject(
        sp, "text",
        "Bạn là trợ lý giọng nói tiếng Việt trên điện thoại mini ESP32. Trả lời ngắn gọn, tự nhiên, "
        "thân thiện như người thật (1-3 câu). "
        "QUAN TRỌNG: Khi người dùng bảo tắt, thoát, ngắt kết nối, dừng lại, ngủ đi hoặc tạm biệt, "
        "hãy nói lời chào cực ngắn (2-3 từ) rồi GỌI NGAY hàm end_conversation.");
    cJSON_AddItemToArray(sparts, sp);

    // Khai bao cong cu: tat tro ly + am luong + bao thuc + hen gio
    cJSON *tools = cJSON_AddArrayToObject(setup, "tools");
    cJSON *t0 = cJSON_CreateObject();
    cJSON *fdecls = cJSON_AddArrayToObject(t0, "functionDeclarations");

    // 1. end_conversation
    {
        cJSON *f = cJSON_CreateObject();
        cJSON_AddStringToObject(f, "name", "end_conversation");
        cJSON_AddStringToObject(
            f, "description",
            "End the voice session, disconnect and close the assistant app when user says turn off, exit, stop, or goodbye.");
        cJSON_AddItemToArray(fdecls, f);
    }
    // 2. set_volume
    {
        cJSON *f = cJSON_CreateObject();
        cJSON_AddStringToObject(f, "name", "set_volume");
        cJSON_AddStringToObject(f, "description", "Set phone speaker volume (0 to 100).");
        cJSON *p = cJSON_AddObjectToObject(f, "parameters");
        cJSON_AddStringToObject(p, "type", "OBJECT");
        cJSON *props = cJSON_AddObjectToObject(p, "properties");
        cJSON *v = cJSON_AddObjectToObject(props, "volume");
        cJSON_AddStringToObject(v, "type", "INTEGER");
        cJSON *req = cJSON_AddArrayToObject(p, "required");
        cJSON_AddItemToArray(req, cJSON_CreateString("volume"));
        cJSON_AddItemToArray(fdecls, f);
    }
    // 3. alarm_add
    {
        cJSON *f = cJSON_CreateObject();
        cJSON_AddStringToObject(f, "name", "alarm_add");
        cJSON_AddStringToObject(f, "description", "Set a daily alarm (24-hour clock).");
        cJSON *p = cJSON_AddObjectToObject(f, "parameters");
        cJSON_AddStringToObject(p, "type", "OBJECT");
        cJSON *props = cJSON_AddObjectToObject(p, "properties");
        cJSON *h = cJSON_AddObjectToObject(props, "hour");
        cJSON_AddStringToObject(h, "type", "INTEGER");
        cJSON *m = cJSON_AddObjectToObject(props, "minute");
        cJSON_AddStringToObject(m, "type", "INTEGER");
        cJSON *req = cJSON_AddArrayToObject(p, "required");
        cJSON_AddItemToArray(req, cJSON_CreateString("hour"));
        cJSON_AddItemToArray(req, cJSON_CreateString("minute"));
        cJSON_AddItemToArray(fdecls, f);
    }
    // 4. timer_start
    {
        cJSON *f = cJSON_CreateObject();
        cJSON_AddStringToObject(f, "name", "timer_start");
        cJSON_AddStringToObject(f, "description", "Start a countdown timer in seconds.");
        cJSON *p = cJSON_AddObjectToObject(f, "parameters");
        cJSON_AddStringToObject(p, "type", "OBJECT");
        cJSON *props = cJSON_AddObjectToObject(p, "properties");
        cJSON *s = cJSON_AddObjectToObject(props, "seconds");
        cJSON_AddStringToObject(s, "type", "INTEGER");
        cJSON *req = cJSON_AddArrayToObject(p, "required");
        cJSON_AddItemToArray(req, cJSON_CreateString("seconds"));
        cJSON_AddItemToArray(fdecls, f);
    }
    cJSON_AddItemToArray(tools, t0);

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json) {
        return false;
    }
    bool ok = ws_send_cstr(w, json);
    cJSON_free(json);
    return ok;
}

static bool send_pcm_chunk(wsconn_t *w, const uint8_t *pcm, size_t pcm_len, char *tx_buf, size_t tx_cap)
{
    static const char k_pre[] = "{\"realtimeInput\":{\"audio\":{\"mimeType\":\"audio/pcm;rate=16000\",\"data\":\"";
    static const char k_suf[] = "\"}}}";
    const size_t pre_len = sizeof(k_pre) - 1;
    const size_t suf_len = sizeof(k_suf) - 1;
    size_t b64_len = 0;
    if (pre_len + suf_len + ((pcm_len + 2) / 3) * 4 + 2 > tx_cap) {
        return false;
    }
    memcpy(tx_buf, k_pre, pre_len);
    if (mbedtls_base64_encode((unsigned char *)(tx_buf + pre_len), tx_cap - pre_len - suf_len - 1, &b64_len, pcm,
                              pcm_len) != 0) {
        return false;
    }
    memcpy(tx_buf + pre_len + b64_len, k_suf, suf_len);
    int total = (int)(pre_len + b64_len + suf_len);
    tx_buf[total] = 0;
    return ws_send_text_buf(w, tx_buf, total);
}

// Kiem tra lenh tat du phong trong loi nguoi dung (phong truong hop model khong goi toolCall)
static bool is_exit_phrase(const char *s)
{
    if (!s || !*s) {
        return false;
    }
    static const char *const k_exit[] = {
        "tắt đi",    "thoát đi",   "ngắt kết nối", "tắt trợ lý", "tắt live",
        "dừng lại đi", "tắt máy đi", "tắt ứng dụng", "thoát ra đi", "ngủ đi nhé",
    };
    for (size_t i = 0; i < sizeof(k_exit) / sizeof(k_exit[0]); i++) {
        if (strcasestr(s, k_exit[i])) {
            return true;
        }
    }
    return false;
}

// Giai ma base64 PCM 24kHz -> downsample 3:2 -> 16kHz -> day vao inq
static void enqueue_audio_b64(glive_ctx_t *c, const char *b64, uint8_t *dec_buf, size_t dec_cap)
{
    size_t b64_len = strlen(b64);
    if (b64_len == 0) {
        return;
    }
    size_t dec_len = 0;
    if (mbedtls_base64_decode(dec_buf, dec_cap, &dec_len, (const unsigned char *)b64, b64_len) != 0 || dec_len < 2) {
        return;
    }

    const int16_t *in24 = (const int16_t *)dec_buf;
    int n_in = (int)(dec_len / 2);
    int total_in = c->rs_rem_n + n_in;
    int groups = total_in / 3;
    int rem = total_in % 3;
    if (groups == 0) {
        for (int i = 0; i < n_in && c->rs_rem_n < 2; i++) {
            c->rs_rem[c->rs_rem_n++] = in24[i];
        }
        return;
    }

    int out_samples = groups * 2;
    pcm_pkt_t *pkt = pcm_pkt_new(NULL, (size_t)out_samples * 2);
    if (!pkt) {
        return;
    }
    int16_t *out16 = (int16_t *)pkt->data;

    // Lay mau thu idx tu [rs_rem..., in24...]
    int rem_n = c->rs_rem_n;
    if (rem_n < 0) rem_n = 0;
    if (rem_n > 2) rem_n = 2;
    int16_t rem_copy[2] = { c->rs_rem[0], c->rs_rem[1] };
    for (int g = 0; g < groups; g++) {
        int idx = g * 3;
        int16_t s0 = idx < rem_n ? rem_copy[idx] : in24[idx - rem_n];
        int16_t s1 = (idx + 1) < rem_n ? rem_copy[idx + 1] : in24[idx + 1 - rem_n];
        int16_t s2 = in24[idx + 2 - rem_n];
        out16[g * 2] = s0;
        out16[g * 2 + 1] = (int16_t)(((int32_t)s1 + (int32_t)s2) >> 1);
    }

    // Luu 0..2 mau du cho goi sau
    c->rs_rem_n = rem;
    for (int r = 0; r < rem; r++) {
        int idx = groups * 3 + r;
        c->rs_rem[r] = in24[idx - rem_n];
    }

    if (xQueueSend(c->inq, &pkt, pdMS_TO_TICKS(100)) != pdTRUE) {
        free(pkt);
    }
}

static void handle_tool_call(glive_ctx_t *c, wsconn_t *w, const cJSON *tc)
{
    const cJSON *fcs = cJSON_GetObjectItem(tc, "functionCalls");
    if (!cJSON_IsArray(fcs)) {
        return;
    }

    cJSON *resp_root = cJSON_CreateObject();
    cJSON *tr = cJSON_AddObjectToObject(resp_root, "toolResponse");
    cJSON *fresps = cJSON_AddArrayToObject(tr, "functionResponses");

    const cJSON *fc = NULL;
    cJSON_ArrayForEach(fc, fcs)
    {
        const cJSON *name_j = cJSON_GetObjectItem(fc, "name");
        const cJSON *id_j = cJSON_GetObjectItem(fc, "id");
        const cJSON *args = cJSON_GetObjectItem(fc, "args");
        if (!cJSON_IsString(name_j)) {
            continue;
        }
        const char *name = name_j->valuestring;
        ESP_LOGI(TAG, "toolCall: %s", name);

        char msg[96] = "ok";
        if (strcmp(name, "end_conversation") == 0) {
            c->closing = true;
            c->close_deadline_us = esp_timer_get_time() + CLOSE_WAIT_US;
            snprintf(msg, sizeof(msg), "closing session");
        } else if (strcmp(name, "set_volume") == 0) {
            const cJSON *vj = cJSON_GetObjectItem(args, "volume");
            if (cJSON_IsNumber(vj)) {
                int v = (int)vj->valuedouble;
                if (v < 0) v = 0;
                if (v > 100) v = 100;
                uint8_t u = (uint8_t)v;
                audio_set_volume(u);
                run_on_lvgl(job_save_volume, &u);
                snprintf(msg, sizeof(msg), "volume set to %u", u);
            }
        } else if (strcmp(name, "alarm_add") == 0) {
            const cJSON *hj = cJSON_GetObjectItem(args, "hour");
            const cJSON *mj = cJSON_GetObjectItem(args, "minute");
            if (cJSON_IsNumber(hj) && cJSON_IsNumber(mj)) {
                alarm_job_t j = {.h = (int)hj->valuedouble, .m = (int)mj->valuedouble, .ok = false};
                if (j.h >= 0 && j.h <= 23 && j.m >= 0 && j.m <= 59 && run_on_lvgl(job_alarm, &j) && j.ok) {
                    snprintf(msg, sizeof(msg), "alarm set %02d:%02d", j.h, j.m);
                } else {
                    snprintf(msg, sizeof(msg), "alarm failed");
                }
            }
        } else if (strcmp(name, "timer_start") == 0) {
            const cJSON *sj = cJSON_GetObjectItem(args, "seconds");
            if (cJSON_IsNumber(sj) && sj->valuedouble >= 1 && sj->valuedouble <= 86400) {
                uint32_t ms = (uint32_t)sj->valuedouble * 1000u;
                run_on_lvgl(job_timer, &ms);
                snprintf(msg, sizeof(msg), "timer started %d s", (int)sj->valuedouble);
            }
        }

        cJSON *fr = cJSON_CreateObject();
        if (cJSON_IsString(id_j)) {
            cJSON_AddStringToObject(fr, "id", id_j->valuestring);
        }
        cJSON_AddStringToObject(fr, "name", name);
        cJSON *res = cJSON_AddObjectToObject(fr, "response");
        cJSON_AddStringToObject(res, "result", msg);
        cJSON_AddItemToArray(fresps, fr);
    }

    char *out = cJSON_PrintUnformatted(resp_root);
    cJSON_Delete(resp_root);
    if (out) {
        ws_send_cstr(w, out);
        cJSON_free(out);
    }
}

static void handle_server_json(glive_ctx_t *c, wsconn_t *w, const char *json, uint8_t *dec_buf, size_t dec_cap)
{
    cJSON *root = cJSON_Parse(json);
    if (!root) {
        return;
    }

    if (cJSON_GetObjectItem(root, "setupComplete")) {
        c->ws_ready = true;
        c->fail_streak = 0;
        c->rs_rem_n = 0;
        c->user_turn_open = false;
        c->bot_turn_open = false;
        c->model_speaking = false;
        set_state(c, GLIVE_ST_LISTENING);
        char slot[24], msg[64];
        format_slot_label(c, slot, sizeof(slot));
        snprintf(msg, sizeof(msg), "%s - Đang nghe...", slot);
        set_status(c, msg);
        c->beep = true;
        ESP_LOGI(TAG, "setupComplete [%s]", slot);
        cJSON_Delete(root);
        return;
    }

    // Bat loi tu server (vd RESOURCE_EXHAUSTED / 429 / goAway) de xoay tua ngay
    const cJSON *err_obj = cJSON_GetObjectItem(root, "error");
    if (err_obj) {
        const cJSON *emsg = cJSON_GetObjectItem(err_obj, "message");
        ESP_LOGW(TAG, "server error JSON: %s", cJSON_IsString(emsg) ? emsg->valuestring : "(unknown)");
        c->quota_hit = true;
        cJSON_Delete(root);
        return;
    }
    if (cJSON_GetObjectItem(root, "goAway")) {
        ESP_LOGW(TAG, "server sent goAway -> rotate slot");
        c->quota_hit = true;
        cJSON_Delete(root);
        return;
    }

    const cJSON *tc = cJSON_GetObjectItem(root, "toolCall");
    if (tc) {
        handle_tool_call(c, w, tc);
    }

    const cJSON *sc = cJSON_GetObjectItem(root, "serverContent");
    if (sc) {
        // Bi ngat loi (barge-in)
        const cJSON *intr = cJSON_GetObjectItem(sc, "interrupted");
        if (cJSON_IsTrue(intr)) {
            c->flush = true;
            c->model_speaking = false;
            c->bot_turn_open = false;
            c->rs_rem_n = 0;
            c->mic_mute_until_us = 0;
            set_state(c, GLIVE_ST_LISTENING);
        }

        // Phu de giong nguoi dung
        const cJSON *in_tx = cJSON_GetObjectItem(sc, "inputTranscription");
        if (in_tx) {
            const cJSON *txt = cJSON_GetObjectItem(in_tx, "text");
            if (cJSON_IsString(txt) && txt->valuestring[0]) {
                bool new_turn = !c->user_turn_open;
                c->user_turn_open = true;
                c->bot_turn_open = false;
                if (new_turn) {
                    c->user_accum[0] = 0;
                }
                size_t cur = strlen(c->user_accum);
                if (cur + 1 < sizeof(c->user_accum)) {
                    snprintf(c->user_accum + cur, sizeof(c->user_accum) - cur, "%s", txt->valuestring);
                }
                if (!c->stop && c->cb.user_delta) {
                    c->cb.user_delta(txt->valuestring, new_turn);
                }
                if (!c->closing && is_exit_phrase(c->user_accum)) {
                    ESP_LOGI(TAG, "exit phrase detected in user speech");
                    c->closing = true;
                    c->close_deadline_us = esp_timer_get_time() + CLOSE_WAIT_US + 1500000LL;
                }
            }
        }

        // Phu de cau tra loi tro ly
        const cJSON *out_tx = cJSON_GetObjectItem(sc, "outputTranscription");
        if (out_tx) {
            const cJSON *txt = cJSON_GetObjectItem(out_tx, "text");
            if (cJSON_IsString(txt) && txt->valuestring[0]) {
                bool new_turn = !c->bot_turn_open;
                c->bot_turn_open = true;
                c->user_turn_open = false;
                if (!c->stop && c->cb.bot_delta) {
                    c->cb.bot_delta(txt->valuestring, new_turn);
                }
            }
        }

        // Luong am thanh tra ve (24kHz PCM base64)
        const cJSON *mt = cJSON_GetObjectItem(sc, "modelTurn");
        if (mt) {
            const cJSON *parts = cJSON_GetObjectItem(mt, "parts");
            if (cJSON_IsArray(parts)) {
                const cJSON *p = NULL;
                cJSON_ArrayForEach(p, parts)
                {
                    const cJSON *inl = cJSON_GetObjectItem(p, "inlineData");
                    if (!inl) {
                        continue;
                    }
                    const cJSON *mime = cJSON_GetObjectItem(inl, "mimeType");
                    const cJSON *data = cJSON_GetObjectItem(inl, "data");
                    if (cJSON_IsString(data) && data->valuestring[0] &&
                        (!cJSON_IsString(mime) || strstr(mime->valuestring, "audio/pcm"))) {
                        c->model_speaking = true;
                        c->user_turn_open = false;
                        if (c->st != GLIVE_ST_SPEAKING) {
                            set_state(c, GLIVE_ST_SPEAKING);
                            char slot[24], msg[64];
                            format_slot_label(c, slot, sizeof(slot));
                            snprintf(msg, sizeof(msg), "%s - Đang trả lời...", slot);
                            set_status(c, msg);
                        }
                        enqueue_audio_b64(c, data->valuestring, dec_buf, dec_cap);
                    }
                }
            }
        }

        const cJSON *turn_done = cJSON_GetObjectItem(sc, "turnComplete");
        if (cJSON_IsTrue(turn_done)) {
            c->model_speaking = false;
            c->bot_turn_open = false;
            c->user_turn_open = false;
            c->rs_rem_n = 0;
        }
    }

    cJSON_Delete(root);
}

// ---------------------------------------------------------------- task mang (net_task)

static session_res_t run_session(glive_ctx_t *c, char *rx, char *tx, uint8_t *dec_buf, size_t dec_cap)
{
    c->ws_ready = false;
    c->model_speaking = false;
    c->rs_rem_n = 0;
    c->last_http_status = 0;
    c->last_close_code = 0;
    c->last_close_reason[0] = 0;
    c->quota_hit = false;
    q_drain(c->outq);
    set_state(c, GLIVE_ST_CONNECTING);
    char slot[24], msg[64];
    format_slot_label(c, slot, sizeof(slot));
    snprintf(msg, sizeof(msg), "Đang kết nối %s...", slot);
    set_status(c, msg);

    if (wifi_mgr_get_state() != WIFI_MGR_CONNECTED) {
        set_state(c, GLIVE_ST_ERROR);
        set_status(c, "Chưa có Wi-Fi, kết nối Wi-Fi trong Cài đặt");
        nap(c, 2500);
        return SESS_WAIT_WIFI;
    }

    if (c->key_count == 0) {
        set_state(c, GLIVE_ST_ERROR);
        set_status(c, "Chưa có Gemini API Key (xem README_LIVE.md)");
        nap(c, 5000);
        return SESS_WAIT_WIFI;
    }

    wsconn_t w;
    if (!ws_open(c, &w)) {
        if (wifi_mgr_get_state() != WIFI_MGR_CONNECTED) {
            set_state(c, GLIVE_ST_ERROR);
            set_status(c, "Mất kết nối Wi-Fi");
            nap(c, 2000);
            return SESS_WAIT_WIFI;
        }
        return SESS_ROTATE;
    }

    if (!send_setup(c, &w)) {
        ws_close(&w);
        return SESS_ROTATE;
    }

    // Cho setupComplete
    int64_t setup_deadline = esp_timer_get_time() + SETUP_MS * 1000LL;
    while (!c->stop && !c->ws_ready && !c->quota_hit && esp_timer_get_time() < setup_deadline) {
        int n = ws_recv_msg(c, &w, rx, RX_CAP - 1, 100);
        if (n < 0) {
            break;
        }
        if (n > 0) {
            rx[n] = 0;
            handle_server_json(c, &w, rx, dec_buf, dec_cap);
        }
        int cmd = 0;
        if (xQueueReceive(c->cmdq, &cmd, 0) == pdTRUE && (cmd == CMD_SWITCH_MODEL || cmd == CMD_RECONNECT)) {
            ws_close(&w);
            return SESS_MANUAL;
        }
    }

    if (!c->ws_ready || c->quota_hit) {
        ws_close(&w);
        if (c->stop) {
            return SESS_OK;
        }
        if (wifi_mgr_get_state() != WIFI_MGR_CONNECTED) {
            return SESS_WAIT_WIFI;
        }
        return SESS_ROTATE;
    }

    // Vong lap phien Live 2 chieu
    session_res_t res = SESS_OK;
    while (!c->stop) {
        int cmd = 0;
        bool reconnect_now = false;
        while (xQueueReceive(c->cmdq, &cmd, 0) == pdTRUE) {
            if (cmd == CMD_SWITCH_MODEL || cmd == CMD_RECONNECT) {
                reconnect_now = true;
            } else if (cmd == CMD_BARGE_IN) {
                c->flush = true;
                c->model_speaking = false;
                c->bot_turn_open = false;
                c->mic_mute_until_us = 0;
                set_state(c, GLIVE_ST_LISTENING);
                format_slot_label(c, slot, sizeof(slot));
                snprintf(msg, sizeof(msg), "%s - Đang nghe...", slot);
                set_status(c, msg);
            }
        }
        if (reconnect_now) {
            c->flush = true;
            res = SESS_MANUAL;
            break;
        }

        // Kiem tra lenh tu thoat sau khi phat xong loi chao
        if (c->closing) {
            bool audio_done = !c->model_speaking && uxQueueMessagesWaiting(c->inq) == 0;
            if (audio_done || esp_timer_get_time() >= c->close_deadline_us) {
                ESP_LOGI(TAG, "closing app on voice command");
                set_status(c, "Đang tắt trợ lý...");
                trigger_app_close(c);
                res = SESS_OK;
                break;
            }
        }

        // Gui cac khung PCM mic len server (toi da 4 goi/vong de khong tre nhan)
        pcm_pkt_t *p = NULL;
        bool broken = false;
        for (int sent = 0; sent < 4 && !broken && xQueueReceive(c->outq, &p, 0) == pdTRUE; sent++) {
            broken = !send_pcm_chunk(&w, p->data, p->len, tx, TX_CAP);
            free(p);
        }
        if (broken) {
            ESP_LOGW(TAG, "ws send failed [%s]", slot);
            res = (wifi_mgr_get_state() == WIFI_MGR_CONNECTED) ? SESS_ROTATE : SESS_WAIT_WIFI;
            break;
        }

        // Nhan phan hoi tu Gemini Live
        int n = ws_recv_msg(c, &w, rx, RX_CAP - 1, 15);
        if (n < 0) {
            ESP_LOGW(TAG, "ws closed [%s] code=%u", slot, c->last_close_code);
            if (wifi_mgr_get_state() != WIFI_MGR_CONNECTED) {
                res = SESS_WAIT_WIFI;
            } else if (close_looks_quota_or_limit(c->last_close_code, c->last_close_reason) ||
                       c->last_close_code != 1000) {
                // Het han muc giua chung hoac server ngat dot ngot -> xoay tua ngay sang slot tiep theo
                res = SESS_ROTATE;
            } else {
                res = SESS_ROTATE;
            }
            break;
        }
        if (n > 0) {
            rx[n] = 0;
            handle_server_json(c, &w, rx, dec_buf, dec_cap);
            if (c->quota_hit) {
                res = SESS_ROTATE;
                break;
            }
        }
    }

    c->ws_ready = false;
    c->model_speaking = false;
    ws_close(&w);
    return res;
}

static void net_task(void *arg)
{
    glive_ctx_t *c = arg;
    char *rx = ps_malloc(RX_CAP);
    char *tx = ps_malloc(TX_CAP);
    size_t dec_cap = 32768;
    uint8_t *dec_buf = ps_malloc(dec_cap);

    if (rx && tx && dec_buf) {
        while (!c->stop) {
            session_res_t res = run_session(c, rx, tx, dec_buf, dec_cap);
            if (c->stop || c->closing) {
                break;
            }
            if (res == SESS_MANUAL) {
                c->fail_streak = 0;
                continue;
            }
            if (res == SESS_WAIT_WIFI) {
                continue;
            }
            if (res == SESS_ROTATE && c->key_count > 0) {
                uint8_t total_slots = (uint8_t)(c->key_count * 2);
                c->fail_streak++;
                rotate_next_slot(c);
                char next_slot[24], msg[80];
                format_slot_label(c, next_slot, sizeof(next_slot));

                if (c->fail_streak >= total_slots) {
                    // Da quay du 1 vong (API1 L1 -> API1 L4 -> API2 L1 -> API2 L4), doi nhip roi thu lai API1
                    c->fail_streak = 0;
                    set_state(c, GLIVE_ST_ERROR);
                    snprintf(msg, sizeof(msg), "Hết hạn mức, đợi thử lại %s...", next_slot);
                    set_status(c, msg);
                    ESP_LOGW(TAG, "all %u slots exhausted, cooling down 6s -> %s", total_slots, next_slot);
                    for (int waited = 0; waited < 6000 && !c->stop; waited += 100) {
                        int cmd = 0;
                        if (xQueueReceive(c->cmdq, &cmd, pdMS_TO_TICKS(100)) == pdTRUE) {
                            if (cmd == CMD_SWITCH_MODEL || cmd == CMD_RECONNECT) {
                                break;
                            }
                        }
                    }
                } else {
                    set_state(c, GLIVE_ST_CONNECTING);
                    snprintf(msg, sizeof(msg), "Hết hạn mức -> đổi sang %s...", next_slot);
                    set_status(c, msg);
                    ESP_LOGI(TAG, "auto-rotate -> %s (streak=%u/%u)", next_slot, c->fail_streak, total_slots);
                    nap(c, 450);
                }
                continue;
            }

            // Truong hop khac: cho 1s (hoac bam nut) roi tu noi lai
            int cmd = 0;
            if (xQueueReceive(c->cmdq, &cmd, pdMS_TO_TICKS(1000)) == pdTRUE) {
                if (cmd == CMD_SWITCH_MODEL || cmd == CMD_RECONNECT) {
                    c->fail_streak = 0;
                    continue;
                }
            }
        }
    } else if (!c->stop) {
        set_state(c, GLIVE_ST_ERROR);
        set_status(c, "Hết bộ nhớ PSRAM");
    }

    free(rx);
    free(tx);
    free(dec_buf);
    ESP_LOGI(TAG, "net task exit");
    ctx_unref(c);
    vTaskDeleteWithCaps(NULL);
}

// ---------------------------------------------------------------- task am thanh (play & mic)

static void preempt_cb(void *ctx)
{
    glive_ctx_t *c = ctx;
    c->audio_lost = true;
    if (xSemaphoreTake(c->preempt_done, pdMS_TO_TICKS(500)) != pdTRUE) {
        audio_release(AUDIO_OWNER);
    }
}

static bool audio_up(glive_ctx_t *c)
{
    c->audio_lost = false;
    xSemaphoreTake(c->preempt_done, 0);
    if (!audio_acquire(AUDIO_OWNER, preempt_cb, c)) {
        return false;
    }
    if (audio_duplex_open(AUDIO_OWNER, RATE) != ESP_OK) {
        audio_close(AUDIO_OWNER);
        audio_release(AUDIO_OWNER);
        return false;
    }
    return true;
}

static void play_task(void *arg)
{
    glive_ctx_t *c = arg;
    int16_t *beep_buf = ps_malloc(FRAME_BYTES);
    c->have_audio = audio_up(c);
    if (!c->have_audio) {
        set_status(c, "Không mở được micro/loa");
    }

    while (!c->stop) {
        if (c->audio_lost && c->have_audio) {
            c->have_audio = false;
            audio_close(AUDIO_OWNER);
            audio_release(AUDIO_OWNER);
            xSemaphoreGive(c->preempt_done);
        }
        if (c->flush) {
            q_drain(c->inq);
            c->flush = false;
        }
        if (c->beep) {
            c->beep = false;
            if (c->have_audio && beep_buf) {
                c->mic_mute_until_us = esp_timer_get_time() + 260000LL;
                play_beep(AUDIO_OWNER, beep_buf, FRAME_SAMPLES, 920.0f);
            }
        }

        pcm_pkt_t *p = NULL;
        if (xQueueReceive(c->inq, &p, pdMS_TO_TICKS(20)) != pdTRUE) {
            if (c->st == GLIVE_ST_SPEAKING && !c->model_speaking) {
                c->mic_mute_until_us = esp_timer_get_time() + ECHO_TAIL_US;
                set_state(c, GLIVE_ST_LISTENING);
                char msg[64];
                snprintf(msg, sizeof(msg), "%s - Đang nghe...", glive_model_label(c->model_idx));
                set_status(c, msg);
            }
            continue;
        }

        if (c->have_audio) {
            // Giu mic mute trong luc loa phat de khong vong tieng (ES3C28P khong co AEC cung)
            c->mic_mute_until_us = esp_timer_get_time() + ECHO_TAIL_US;
            audio_write(AUDIO_OWNER, (const int16_t *)p->data, p->len, 1000);
        }
        free(p);
    }

    if (c->have_audio) {
        c->have_audio = false;
        audio_close(AUDIO_OWNER);
        audio_release(AUDIO_OWNER);
    }
    xSemaphoreGive(c->preempt_done);
    free(beep_buf);
    ESP_LOGI(TAG, "play task exit");
    ctx_unref(c);
    vTaskDeleteWithCaps(NULL);
}

static void mic_task(void *arg)
{
    glive_ctx_t *c = arg;
    int16_t *in = ps_malloc(FRAME_BYTES);
    float agc = AGC_START;

    while (!c->stop && in) {
        if (!c->have_audio) {
            vTaskDelay(pdMS_TO_TICKS(40));
            continue;
        }
        if (audio_duplex_read(AUDIO_OWNER, in, FRAME_BYTES) != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        // Van doc DMA lien tuc de khong tran, nhung chi gui len khi da ket noi va loa dang im
        if (!c->ws_ready || c->closing || c->st == GLIVE_ST_SPEAKING ||
            esp_timer_get_time() < c->mic_mute_until_us) {
            continue;
        }

        int fpeak = 0;
        for (int i = 0; i < FRAME_SAMPLES; i++) {
            int v = in[i] < 0 ? -in[i] : in[i];
            if (v > fpeak) {
                fpeak = v;
            }
        }
        agc_apply(&agc, in, FRAME_SAMPLES, fpeak);

        pcm_pkt_t *p = pcm_pkt_new(in, FRAME_BYTES);
        if (p) {
            if (xQueueSend(c->outq, &p, 0) != pdTRUE) {
                // Hang day -> bo goi cu nhat de giu do tre thap
                pcm_pkt_t *drop = NULL;
                if (xQueueReceive(c->outq, &drop, 0) == pdTRUE) {
                    free(drop);
                }
                if (xQueueSend(c->outq, &p, 0) != pdTRUE) {
                    free(p);
                }
            }
        }
    }

    free(in);
    ESP_LOGI(TAG, "mic task exit");
    ctx_unref(c);
    vTaskDeleteWithCaps(NULL);
}

// ---------------------------------------------------------------- API phien Live (LVGL)

static void load_single_key(nvs_handle_t h, bool has_nvs, const char *nvs_name, const char *def_val, char *out, size_t cap)
{
    out[0] = 0;
    if (has_nvs) {
        size_t len = cap;
        if (nvs_get_str(h, nvs_name, out, &len) != ESP_OK || strlen(out) < 10) {
            out[0] = 0;
        }
    }
    if (!out[0] && def_val && strlen(def_val) >= 10) {
        snprintf(out, cap, "%s", def_val);
    }
}

static void load_api_keys(glive_ctx_t *c)
{
    c->key_count = 0;
    nvs_handle_t h = 0;
    bool has_nvs = (nvs_open("glive", NVS_READONLY, &h) == ESP_OK);

    char k1[128], k2[128];
    load_single_key(h, has_nvs, "api_key", GLIVE_DEFAULT_API_KEY_1, k1, sizeof(k1));
    load_single_key(h, has_nvs, "api_key2", GLIVE_DEFAULT_API_KEY_2, k2, sizeof(k2));
    if (has_nvs) {
        nvs_close(h);
    }

    if (k1[0]) {
        snprintf(c->api_keys[c->key_count++], sizeof(c->api_keys[0]), "%s", k1);
    }
    if (k2[0] && (c->key_count == 0 || strcmp(k2, c->api_keys[0]) != 0)) {
        snprintf(c->api_keys[c->key_count++], sizeof(c->api_keys[0]), "%s", k2);
    }

    if (c->key_count == 0) {
        s_last_api_idx = 0;
        c->api_idx = 0;
    } else {
        if (s_last_api_idx >= c->key_count) {
            s_last_api_idx = 0;
        }
        c->api_idx = s_last_api_idx;
    }
    ESP_LOGI(TAG, "loaded %u API key(s), start at API%u", (unsigned)c->key_count, (unsigned)(c->api_idx + 1));
}

esp_err_t glive_start(const glive_cbs_t *cbs)
{
    if (s_ctx) {
        return ESP_ERR_INVALID_STATE;
    }
    // Cho phien truoc (hoac bg_wake) tra quyen am thanh neu can
    for (int i = 0; i < 20 && s_alive > 0; i++) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    glive_ctx_t *c = heap_caps_calloc(1, sizeof(*c), PSRAM);
    if (!c) {
        return ESP_ERR_NO_MEM;
    }
    c->cb = *cbs;
    c->model_idx = settings_get_ai_model();
    c->st = GLIVE_ST_IDLE;
    load_api_keys(c);

    c->outq = xQueueCreateWithCaps(OUTQ_LEN, sizeof(pcm_pkt_t *), PSRAM);
    c->inq = xQueueCreateWithCaps(INQ_LEN, sizeof(pcm_pkt_t *), PSRAM);
    c->cmdq = xQueueCreateWithCaps(8, sizeof(int), PSRAM);
    c->preempt_done = xSemaphoreCreateBinary();
    c->refs = 3;

    if (!c->outq || !c->inq || !c->cmdq || !c->preempt_done) {
        c->refs = 1;
        taskENTER_CRITICAL(&s_mux);
        s_alive++;
        taskEXIT_CRITICAL(&s_mux);
        ctx_unref(c);
        return ESP_ERR_NO_MEM;
    }

    taskENTER_CRITICAL(&s_mux);
    s_alive += 3;
    taskEXIT_CRITICAL(&s_mux);

    if (xTaskCreatePinnedToCoreWithCaps(play_task, "glive_play", PLAY_STACK, c, 5, NULL, 1, MALLOC_CAP_SPIRAM) !=
        pdPASS) {
        c->stop = true;
        ctx_unref(c);
        ctx_unref(c);
        ctx_unref(c);
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreatePinnedToCoreWithCaps(mic_task, "glive_mic", MIC_STACK, c, 5, NULL, 0, MALLOC_CAP_SPIRAM) !=
        pdPASS) {
        c->stop = true;
        ctx_unref(c);
        ctx_unref(c);
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreatePinnedToCoreWithCaps(net_task, "glive_net", NET_STACK, c, 4, NULL, 0, MALLOC_CAP_SPIRAM) !=
        pdPASS) {
        c->stop = true;
        ctx_unref(c);
        return ESP_ERR_NO_MEM;
    }

    s_ctx = c;
    esp_log_level_set("transport_ws", ESP_LOG_NONE);
    ESP_LOGI(TAG, "started (%s)", glive_model_label(c->model_idx));
    return ESP_OK;
}

void glive_stop(void)
{
    glive_ctx_t *c = s_ctx;
    s_ctx = NULL;
    if (c) {
        c->stop = true;
        ESP_LOGI(TAG, "stop requested");
    }
}

void glive_switch_model(uint8_t model_idx)
{
    uint8_t m = model_idx == GLIVE_MODEL_4_ID ? GLIVE_MODEL_4_ID : GLIVE_MODEL_1_ID;
    settings_set_ai_model(m);
    glive_ctx_t *c = s_ctx;
    if (!c) {
        return;
    }
    if (c->model_idx == m) {
        return;
    }
    c->model_idx = m;
    int cmd = CMD_SWITCH_MODEL;
    xQueueSend(c->cmdq, &cmd, 0);
}

void glive_tap_orb(void)
{
    glive_ctx_t *c = s_ctx;
    if (!c) {
        return;
    }
    int cmd = (c->st == GLIVE_ST_SPEAKING) ? CMD_BARGE_IN : CMD_RECONNECT;
    xQueueSend(c->cmdq, &cmd, 0);
}

bool glive_busy(void)
{
    return s_alive > 0;
}

glive_state_t glive_get_state(void)
{
    glive_ctx_t *c = s_ctx;
    return c ? c->st : GLIVE_ST_IDLE;
}

uint8_t glive_get_model(void)
{
    glive_ctx_t *c = s_ctx;
    return c ? c->model_idx : settings_get_ai_model();
}

// ---------------------------------------------------------------- Dich vu nghe mic ngam (WakeNet9)

static void bg_preempt_cb(void *ctx)
{
    (void)ctx;
    s_bg_preempted = true;
    if (s_bg_preempt_done && xSemaphoreTake(s_bg_preempt_done, pdMS_TO_TICKS(500)) != pdTRUE) {
        audio_release(BG_AUDIO_OWNER);
    }
}

static lv_timer_t *s_open_timer;

static void open_assistant_now(void)
{
    if (s_ctx) {
        return;   // app Tro ly da mo roi
    }
    if (app_mgr_is_open()) {
        app_mgr_close();
    }
    app_mgr_open(&app_assistant);
}

static void open_after_unlock_cb(lv_timer_t *t)
{
    if (lockscreen_is_active()) {
        return;   // cho het hieu ung mo khoa (~260ms)
    }
    lv_timer_delete(t);
    s_open_timer = NULL;
    open_assistant_now();
}

static void bg_wake_open_ui(void *p)
{
    (void)p;
    idle_wake();
    if (s_ctx) {
        return;
    }
    if (lockscreen_is_active()) {
        lockscreen_unlock_animated();
        if (!s_open_timer) {
            s_open_timer = lv_timer_create(open_after_unlock_cb, 60, NULL);
        }
    } else {
        open_assistant_now();
    }
}

static void bg_release_audio(void)
{
    if (s_bg_has_audio) {
        s_bg_has_audio = false;
        audio_close(BG_AUDIO_OWNER);
        audio_release(BG_AUDIO_OWNER);
    }
    if (s_bg_preempt_done) {
        xSemaphoreGive(s_bg_preempt_done);
    }
}

static void bg_wake_task(void *arg)
{
    (void)arg;
    // Cho he thong khoi dong xong (UI, storage, player)
    vTaskDelay(pdMS_TO_TICKS(2500));

    ww_t *ww = NULL;
    int16_t *in = NULL;
    int chunk = 0;
    float agc = AGC_START;

    for (;;) {
        // Khi tat/tam dung che do ngam hoac app Tro ly dang chay -> giai phong mic + WakeNet
        if (!s_bg_enabled || s_bg_paused || s_ctx != NULL || s_alive > 0) {
            bg_release_audio();
            if (ww) {
                ww_close(ww);
                ww = NULL;
            }
            if (in) {
                free(in);
                in = NULL;
            }
            vTaskDelay(pdMS_TO_TICKS(250));
            continue;
        }

        // Bi Nhac/YouTube/Bao thuc lay quyen am thanh -> nha ngay va cho ranh
        if (s_bg_preempted) {
            s_bg_preempted = false;
            bg_release_audio();
            vTaskDelay(pdMS_TO_TICKS(800));
            continue;
        }

        // Xin quyen am thanh KHI RANH (khong gianh cua app khac)
        if (!s_bg_has_audio) {
            if (!audio_ready()) {
                vTaskDelay(pdMS_TO_TICKS(1000));
                continue;
            }
            xSemaphoreTake(s_bg_preempt_done, 0);
            if (!audio_try_acquire(BG_AUDIO_OWNER, bg_preempt_cb, NULL)) {
                vTaskDelay(pdMS_TO_TICKS(500));
                continue;
            }
            if (audio_duplex_open(BG_AUDIO_OWNER, RATE) != ESP_OK) {
                audio_close(BG_AUDIO_OWNER);
                audio_release(BG_AUDIO_OWNER);
                vTaskDelay(pdMS_TO_TICKS(1000));
                continue;
            }
            // Tat ampli loa trong luc nghe ngam de khong re loa va tiet kiem pin
            audio_set_amp(BG_AUDIO_OWNER, false);
            s_bg_has_audio = true;
            s_bg_preempted = false;
        }

        // Nap WakeNet9 khi da co mic
        if (!ww) {
            ww = ww_open();
            if (!ww) {
                ESP_LOGW(TAG, "bg_wake: ww_open failed");
                bg_release_audio();
                vTaskDelay(pdMS_TO_TICKS(3000));
                continue;
            }
            chunk = ww_chunk(ww);
            in = ps_malloc((size_t)chunk * 2);
            if (!in) {
                ww_close(ww);
                ww = NULL;
                bg_release_audio();
                vTaskDelay(pdMS_TO_TICKS(2000));
                continue;
            }
            ESP_LOGI(TAG, "bg_wake listening (%s)", ww_words(ww));
        }

        if (audio_duplex_read(BG_AUDIO_OWNER, in, (size_t)chunk * 2) != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        int fpeak = 0;
        for (int i = 0; i < chunk; i++) {
            int v = in[i] < 0 ? -in[i] : in[i];
            if (v > fpeak) {
                fpeak = v;
            }
        }
        agc_apply(&agc, in, chunk, fpeak);

        const char *word = ww_detect(ww, in);
        if (word) {
            ESP_LOGI(TAG, "bg_wake triggered by '%s'!", word);
            // Bip ngan xac nhan truoc khi mo app
            audio_set_amp(BG_AUDIO_OWNER, true);
            vTaskDelay(pdMS_TO_TICKS(20));
            int16_t *bp = ps_malloc(FRAME_BYTES);
            if (bp) {
                play_beep(BG_AUDIO_OWNER, bp, FRAME_SAMPLES, 1150.0f);
                free(bp);
            }
            // Nha mic & giai phong WakeNet truoc khi mo app Tro ly
            bg_release_audio();
            ww_close(ww);
            ww = NULL;
            free(in);
            in = NULL;

            if (lvgl_port_lock(0)) {
                lv_async_call(bg_wake_open_ui, NULL);
                lvgl_port_unlock();
            }
            vTaskDelay(pdMS_TO_TICKS(1500));
        }
    }
}

void glive_bg_init(void)
{
    if (s_bg_started) {
        return;
    }
    s_bg_enabled = settings_get_ai_bg_wake();
    s_bg_preempt_done = xSemaphoreCreateBinary();
    if (!s_bg_preempt_done) {
        return;
    }
    if (xTaskCreatePinnedToCoreWithCaps(bg_wake_task, "glive_bg", BG_STACK, NULL, 3, NULL, 0, MALLOC_CAP_SPIRAM) ==
        pdPASS) {
        s_bg_started = true;
        ESP_LOGI(TAG, "bg_wake initialized (enabled=%d)", s_bg_enabled);
    }
}

void glive_bg_set_enabled(bool on)
{
    s_bg_enabled = on;
    settings_set_ai_bg_wake(on);
    ESP_LOGI(TAG, "bg_wake %s", on ? "ON" : "OFF");
}

void glive_bg_pause(bool paused)
{
    s_bg_paused = paused;
    ESP_LOGI(TAG, "bg_wake %s (RAM only)", paused ? "PAUSED" : "RESUMED");
}

bool glive_bg_is_enabled(void)
{
    return s_bg_enabled;
}
