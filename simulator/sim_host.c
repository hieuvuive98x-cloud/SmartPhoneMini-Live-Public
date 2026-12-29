// SmartPhoneMini-Live Native C + LVGL 9.6.1 Host Simulator Runtime
// Compiles & runs the REAL SmartPhoneMini-Live C UI & Apps on Linux/Termux,
// streaming 240x320 / 320x240 RGB565 frames over TCP:18765 to server.js <-> Chrome.

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "lvgl.h"
#include "cJSON.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_lvgl_port.h"
#include "esp_http_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "board.h"
#include "apps/apps.h"
#include "ui/alerts.h"
#include "ui/app_mgr.h"
#include "ui/idle.h"
#include "ui/lockscreen.h"
#include "sys/settings.h"
#include "sys/wifi_mgr.h"
#include "sys/timesync.h"
#include "sys/storage.h"
#include "sys/sdcard.h"
#include "sys/audio.h"
#include "sys/player.h"
#include "sys/ride_ble.h"
#include "sys/gemini_live.h"
#include "sys/j2me_reg.h"
#include "sys/j2me_vm.h"
#include "sys/jar.h"
#include "sys/ytclient.h"

#define SIM_BASE_DIR "/storage/emulated/0/Download/SmartPhoneMini-Live/simulator/sim_fs"
#define NVS_DIR      SIM_BASE_DIR "/nvs"
#define TCP_PORT     18765

// Embedded licenses.txt symbol referenced by app_settings.c
const char _binary_licenses_txt_start[] =
    "SmartPhoneMini-Live (GPL-3.0) - Running Native C + LVGL v9.6.1 Simulator\n";
const char _binary_licenses_txt_end[] = "";

// ==================== TIME & HEAP ====================
static int64_t s_start_us = 0;

static int64_t mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000LL + ts.tv_nsec / 1000LL;
}

int64_t esp_timer_get_time(void) {
    if (!s_start_us) s_start_us = mono_us();
    return mono_us() - s_start_us;
}

static uint32_t lv_tick_cb(void) {
    return (uint32_t)(esp_timer_get_time() / 1000LL);
}

TickType_t xTaskGetTickCount(void) {
    return (TickType_t)(esp_timer_get_time() / 1000LL);
}

size_t heap_caps_get_free_size(uint32_t caps) {
    return (caps & MALLOC_CAP_SPIRAM) ? (5u * 1024u * 1024u) : (180u * 1024u);
}
size_t heap_caps_get_total_size(uint32_t caps) {
    return (caps & MALLOC_CAP_SPIRAM) ? (8u * 1024u * 1024u) : (320u * 1024u);
}
size_t heap_caps_get_largest_free_block(uint32_t caps) {
    return (caps & MALLOC_CAP_SPIRAM) ? (4u * 1024u * 1024u) : (96u * 1024u);
}
size_t heap_caps_get_minimum_free_size(uint32_t caps) {
    return (caps & MALLOC_CAP_SPIRAM) ? (4u * 1024u * 1024u) : (120u * 1024u);
}

// ==================== FREERTOS PTHREAD SHIM ====================
static pthread_mutex_t s_lvgl_mtx;

void vTaskDelay(TickType_t ticks) {
    usleep((useconds_t)ticks * 1000u);
}

typedef struct { TaskFunction_t fn; void *arg; } task_wrap_t;
static void *task_trampoline(void *p) {
    task_wrap_t *w = (task_wrap_t *)p;
    TaskFunction_t fn = w->fn;
    void *arg = w->arg;
    free(w);
    fn(arg);
    return NULL;
}

BaseType_t xTaskCreate(TaskFunction_t fn, const char *name, uint32_t stack, void *arg, UBaseType_t prio, TaskHandle_t *out) {
    (void)name; (void)stack; (void)prio;
    task_wrap_t *w = malloc(sizeof(*w));
    if (!w) return pdFAIL;
    w->fn = fn; w->arg = arg;
    pthread_t tid;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 512 * 1024);
    int rc = pthread_create(&tid, &attr, task_trampoline, w);
    pthread_attr_destroy(&attr);
    if (rc != 0) { free(w); return pdFAIL; }
    if (out) *out = (TaskHandle_t)(uintptr_t)tid;
    return pdPASS;
}
BaseType_t xTaskCreatePinnedToCore(TaskFunction_t fn, const char *n, uint32_t s, void *a, UBaseType_t p, TaskHandle_t *o, BaseType_t c) {
    (void)c; return xTaskCreate(fn, n, s, a, p, o);
}
BaseType_t xTaskCreatePinnedToCoreWithCaps(TaskFunction_t fn, const char *n, uint32_t s, void *a, UBaseType_t p, TaskHandle_t *o, BaseType_t c, uint32_t caps) {
    (void)c; (void)caps; return xTaskCreate(fn, n, s, a, p, o);
}
BaseType_t xTaskCreateWithCaps(TaskFunction_t fn, const char *n, uint32_t s, void *a, UBaseType_t p, TaskHandle_t *o, uint32_t caps) {
    (void)caps; return xTaskCreate(fn, n, s, a, p, o);
}
void vTaskDelete(TaskHandle_t h) {
    if (!h) pthread_exit(NULL);
}
void vTaskDeleteWithCaps(TaskHandle_t h) { vTaskDelete(h); }
TaskHandle_t xTaskGetCurrentTaskHandle(void) { return (TaskHandle_t)(uintptr_t)pthread_self(); }
uint32_t uxTaskGetStackHighWaterMark(TaskHandle_t h) { (void)h; return 4096; }

typedef struct {
    pthread_mutex_t mtx;
    pthread_cond_t cond;
    bool is_binary;
    bool signaled;
} sim_sem_t;

SemaphoreHandle_t xSemaphoreCreateMutex(void) {
    sim_sem_t *s = calloc(1, sizeof(*s));
    pthread_mutex_init(&s->mtx, NULL);
    return s;
}
SemaphoreHandle_t xSemaphoreCreateRecursiveMutex(void) {
    sim_sem_t *s = calloc(1, sizeof(*s));
    pthread_mutexattr_t a; pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&s->mtx, &a);
    pthread_mutexattr_destroy(&a);
    return s;
}
SemaphoreHandle_t xSemaphoreCreateBinary(void) {
    sim_sem_t *s = calloc(1, sizeof(*s));
    s->is_binary = true;
    pthread_mutex_init(&s->mtx, NULL);
    pthread_cond_init(&s->cond, NULL);
    return s;
}
void vSemaphoreDelete(SemaphoreHandle_t h) {
    if (!h) return;
    sim_sem_t *s = (sim_sem_t *)h;
    pthread_mutex_destroy(&s->mtx);
    if (s->is_binary) pthread_cond_destroy(&s->cond);
    free(s);
}
BaseType_t xSemaphoreTake(SemaphoreHandle_t h, TickType_t ticks) {
    if (!h) return pdFALSE;
    sim_sem_t *s = (sim_sem_t *)h;
    if (!s->is_binary) {
        if (ticks == 0) return pthread_mutex_trylock(&s->mtx) == 0 ? pdTRUE : pdFALSE;
        pthread_mutex_lock(&s->mtx);
        return pdTRUE;
    }
    pthread_mutex_lock(&s->mtx);
    if (!s->signaled && ticks > 0) {
        if (ticks == portMAX_DELAY) {
            while (!s->signaled) pthread_cond_wait(&s->cond, &s->mtx);
        } else {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += ticks / 1000;
            ts.tv_nsec += (ticks % 1000) * 1000000L;
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
            while (!s->signaled) {
                if (pthread_cond_timedwait(&s->cond, &s->mtx, &ts) == ETIMEDOUT) break;
            }
        }
    }
    BaseType_t ok = s->signaled ? pdTRUE : pdFALSE;
    if (ok) s->signaled = false;
    pthread_mutex_unlock(&s->mtx);
    return ok;
}
BaseType_t xSemaphoreGive(SemaphoreHandle_t h) {
    if (!h) return pdFALSE;
    sim_sem_t *s = (sim_sem_t *)h;
    if (!s->is_binary) { pthread_mutex_unlock(&s->mtx); return pdTRUE; }
    pthread_mutex_lock(&s->mtx);
    s->signaled = true;
    pthread_cond_signal(&s->cond);
    pthread_mutex_unlock(&s->mtx);
    return pdTRUE;
}
BaseType_t xSemaphoreTakeRecursive(SemaphoreHandle_t h, TickType_t t) { return xSemaphoreTake(h, t); }
BaseType_t xSemaphoreGiveRecursive(SemaphoreHandle_t h) { return xSemaphoreGive(h); }

typedef struct {
    pthread_mutex_t mtx;
    pthread_cond_t not_empty;
    pthread_cond_t not_full;
    uint8_t *buf;
    size_t cap, item_sz, head, tail, count;
} sim_queue_t;

QueueHandle_t xQueueCreate(UBaseType_t len, UBaseType_t item_sz) {
    sim_queue_t *q = calloc(1, sizeof(*q));
    q->cap = len ? len : 1; q->item_sz = item_sz ? item_sz : 1;
    q->buf = calloc(q->cap, q->item_sz);
    pthread_mutex_init(&q->mtx, NULL);
    pthread_cond_init(&q->not_empty, NULL);
    pthread_cond_init(&q->not_full, NULL);
    return q;
}
QueueHandle_t xQueueCreateWithCaps(UBaseType_t l, UBaseType_t s, uint32_t c) { (void)c; return xQueueCreate(l, s); }
void vQueueDelete(QueueHandle_t h) {
    if (!h) return;
    sim_queue_t *q = (sim_queue_t *)h;
    free(q->buf); pthread_mutex_destroy(&q->mtx);
    pthread_cond_destroy(&q->not_empty); pthread_cond_destroy(&q->not_full);
    free(q);
}
void vQueueDeleteWithCaps(QueueHandle_t h) { vQueueDelete(h); }

BaseType_t xQueueSend(QueueHandle_t h, const void *item, TickType_t ticks) {
    if (!h) return pdFALSE;
    sim_queue_t *q = (sim_queue_t *)h;
    pthread_mutex_lock(&q->mtx);
    if (q->count == q->cap && ticks > 0) {
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += (ticks == portMAX_DELAY ? 3600 : ticks / 1000);
        ts.tv_nsec += (ticks == portMAX_DELAY ? 0 : (ticks % 1000) * 1000000L);
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        while (q->count == q->cap) {
            if (pthread_cond_timedwait(&q->not_full, &q->mtx, &ts) == ETIMEDOUT) break;
        }
    }
    if (q->count == q->cap) { pthread_mutex_unlock(&q->mtx); return pdFALSE; }
    memcpy(q->buf + q->tail * q->item_sz, item, q->item_sz);
    q->tail = (q->tail + 1) % q->cap;
    q->count++;
    pthread_cond_signal(&q->not_empty);
    pthread_mutex_unlock(&q->mtx);
    return pdTRUE;
}
BaseType_t xQueueSendToBack(QueueHandle_t h, const void *i, TickType_t t) { return xQueueSend(h, i, t); }
BaseType_t xQueueSendToFront(QueueHandle_t h, const void *item, TickType_t ticks) {
    if (!h) return pdFALSE;
    sim_queue_t *q = (sim_queue_t *)h;
    (void)ticks;
    pthread_mutex_lock(&q->mtx);
    if (q->count == q->cap) { pthread_mutex_unlock(&q->mtx); return pdFALSE; }
    q->head = (q->head + q->cap - 1) % q->cap;
    memcpy(q->buf + q->head * q->item_sz, item, q->item_sz);
    q->count++;
    pthread_cond_signal(&q->not_empty);
    pthread_mutex_unlock(&q->mtx);
    return pdTRUE;
}
BaseType_t xQueueReset(QueueHandle_t h) {
    if (!h) return pdFALSE;
    sim_queue_t *q = (sim_queue_t *)h;
    pthread_mutex_lock(&q->mtx);
    q->head = q->tail = q->count = 0;
    pthread_cond_broadcast(&q->not_full);
    pthread_mutex_unlock(&q->mtx);
    return pdTRUE;
}
BaseType_t xQueueOverwrite(QueueHandle_t h, const void *item) {
    if (!h) return pdFALSE;
    sim_queue_t *q = (sim_queue_t *)h;
    pthread_mutex_lock(&q->mtx);
    q->head = 0; q->tail = 1 % q->cap; q->count = 1;
    memcpy(q->buf, item, q->item_sz);
    pthread_cond_signal(&q->not_empty);
    pthread_mutex_unlock(&q->mtx);
    return pdTRUE;
}
BaseType_t xQueueReceive(QueueHandle_t h, void *buf, TickType_t ticks) {
    if (!h) return pdFALSE;
    sim_queue_t *q = (sim_queue_t *)h;
    pthread_mutex_lock(&q->mtx);
    if (q->count == 0 && ticks > 0) {
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += (ticks == portMAX_DELAY ? 3600 : ticks / 1000);
        ts.tv_nsec += (ticks == portMAX_DELAY ? 0 : (ticks % 1000) * 1000000L);
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        while (q->count == 0) {
            if (pthread_cond_timedwait(&q->not_empty, &q->mtx, &ts) == ETIMEDOUT) break;
        }
    }
    if (q->count == 0) { pthread_mutex_unlock(&q->mtx); return pdFALSE; }
    memcpy(buf, q->buf + q->head * q->item_sz, q->item_sz);
    q->head = (q->head + 1) % q->cap;
    q->count--;
    pthread_cond_signal(&q->not_full);
    pthread_mutex_unlock(&q->mtx);
    return pdTRUE;
}
UBaseType_t uxQueueMessagesWaiting(QueueHandle_t h) {
    if (!h) return 0;
    sim_queue_t *q = (sim_queue_t *)h;
    pthread_mutex_lock(&q->mtx);
    UBaseType_t n = (UBaseType_t)q->count;
    pthread_mutex_unlock(&q->mtx);
    return n;
}

bool lvgl_port_lock(uint32_t timeout_ms) {
    (void)timeout_ms;
    pthread_mutex_lock(&s_lvgl_mtx);
    return true;
}
void lvgl_port_unlock(void) {
    pthread_mutex_unlock(&s_lvgl_mtx);
}

// ==================== PERSISTENT NVS ON DISK ====================
static char s_nvs_ns[64][32];
static uint32_t s_nvs_cnt = 0;
static pthread_mutex_t s_nvs_mtx = PTHREAD_MUTEX_INITIALIZER;

static void mkdir_p(const char *path) {
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') { *p = '\0'; mkdir(tmp, 0775); *p = '/'; }
    }
    mkdir(tmp, 0775);
}

static void nvs_path(nvs_handle_t h, const char *key, char *out, size_t cap) {
    const char *ns = (h > 0 && h <= s_nvs_cnt) ? s_nvs_ns[h - 1] : "def";
    snprintf(out, cap, "%s/%s__%s.bin", NVS_DIR, ns, key);
}

esp_err_t nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *out) {
    (void)mode;
    mkdir_p(NVS_DIR);
    pthread_mutex_lock(&s_nvs_mtx);
    for (uint32_t i = 0; i < s_nvs_cnt; i++) {
        if (strcmp(s_nvs_ns[i], ns) == 0) { *out = i + 1; pthread_mutex_unlock(&s_nvs_mtx); return ESP_OK; }
    }
    if (s_nvs_cnt >= 64) { pthread_mutex_unlock(&s_nvs_mtx); return ESP_ERR_NO_MEM; }
    snprintf(s_nvs_ns[s_nvs_cnt], sizeof(s_nvs_ns[0]), "%s", ns);
    *out = ++s_nvs_cnt;
    pthread_mutex_unlock(&s_nvs_mtx);
    return ESP_OK;
}
void nvs_close(nvs_handle_t h) { (void)h; }
esp_err_t nvs_commit(nvs_handle_t h) { (void)h; return ESP_OK; }
esp_err_t nvs_erase_key(nvs_handle_t h, const char *key) {
    char p[512]; nvs_path(h, key, p, sizeof(p)); unlink(p); return ESP_OK;
}
esp_err_t nvs_erase_all(nvs_handle_t h) { (void)h; return ESP_OK; }

esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *out, size_t *len) {
    char p[512]; nvs_path(h, key, p, sizeof(p));
    FILE *f = fopen(p, "rb");
    if (!f) return ESP_ERR_NVS_NOT_FOUND;
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    if (!out) { *len = (size_t)sz; fclose(f); return ESP_OK; }
    if ((size_t)sz > *len) { *len = (size_t)sz; fclose(f); return ESP_ERR_INVALID_SIZE; }
    size_t r = fread(out, 1, (size_t)sz, f);
    fclose(f); *len = r;
    return ESP_OK;
}
esp_err_t nvs_set_blob(nvs_handle_t h, const char *key, const void *v, size_t len) {
    char p[512]; nvs_path(h, key, p, sizeof(p));
    FILE *f = fopen(p, "wb");
    if (!f) return ESP_FAIL;
    fwrite(v, 1, len, f); fclose(f);
    return ESP_OK;
}
esp_err_t nvs_get_str(nvs_handle_t h, const char *key, char *out, size_t *len) { return nvs_get_blob(h, key, out, len); }
esp_err_t nvs_set_str(nvs_handle_t h, const char *key, const char *v) { return nvs_set_blob(h, key, v, strlen(v) + 1); }
esp_err_t nvs_get_u8(nvs_handle_t h, const char *k, uint8_t *o) { size_t l=1; return nvs_get_blob(h,k,o,&l); }
esp_err_t nvs_set_u8(nvs_handle_t h, const char *k, uint8_t v) { return nvs_set_blob(h,k,&v,1); }
esp_err_t nvs_get_u16(nvs_handle_t h, const char *k, uint16_t *o) { size_t l=2; return nvs_get_blob(h,k,o,&l); }
esp_err_t nvs_set_u16(nvs_handle_t h, const char *k, uint16_t v) { return nvs_set_blob(h,k,&v,2); }
esp_err_t nvs_get_u32(nvs_handle_t h, const char *k, uint32_t *o) { size_t l=4; return nvs_get_blob(h,k,o,&l); }
esp_err_t nvs_set_u32(nvs_handle_t h, const char *k, uint32_t v) { return nvs_set_blob(h,k,&v,4); }
esp_err_t nvs_get_i32(nvs_handle_t h, const char *k, int32_t *o) { size_t l=4; return nvs_get_blob(h,k,o,&l); }
esp_err_t nvs_set_i32(nvs_handle_t h, const char *k, int32_t v) { return nvs_set_blob(h,k,&v,4); }

// ==================== REAL HTTPS CLIENT VIA CURL ====================
typedef struct {
    char url[512];
    char ua[128];
    int timeout_ms;
    http_event_handle_cb cb;
    void *user_data;
    uint8_t *resp;
    size_t resp_len;
    size_t read_pos;
    int status;
} sim_http_t;

esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *cfg) {
    sim_http_t *h = calloc(1, sizeof(*h));
    if (cfg && cfg->url) {
        // Rewrite tile.openstreetmap.org -> tile.openstreetmap.de (real OSM PNG, no API key needed!)
        const char *osm = strstr(cfg->url, "tile.openstreetmap.org/");
        if (osm) {
            snprintf(h->url, sizeof(h->url), "https://tile.openstreetmap.de/%s", osm + strlen("tile.openstreetmap.org/"));
        } else {
            snprintf(h->url, sizeof(h->url), "%s", cfg->url);
        }
    }
    snprintf(h->ua, sizeof(h->ua), "%s", (cfg && cfg->user_agent) ? cfg->user_agent : "SmartPhoneMini-Live/1.0");
    h->timeout_ms = (cfg && cfg->timeout_ms > 0) ? cfg->timeout_ms : 8000;
    h->cb = cfg ? cfg->event_handler : NULL;
    h->user_data = cfg ? cfg->user_data : NULL;
    return h;
}
esp_err_t esp_http_client_set_header(esp_http_client_handle_t c, const char *k, const char *v) { (void)c;(void)k;(void)v; return ESP_OK; }
esp_err_t esp_http_client_set_method(esp_http_client_handle_t c, esp_http_client_method_t m) { (void)c;(void)m; return ESP_OK; }
esp_err_t esp_http_client_set_post_field(esp_http_client_handle_t c, const char *d, int l) { (void)c;(void)d;(void)l; return ESP_OK; }

extern char **environ;

static esp_err_t sim_http_fetch(sim_http_t *h) {
    if (h->resp) { free(h->resp); h->resp = NULL; h->resp_len = 0; h->read_pos = 0; }
    char tmp_body[160], tmp_code[160];
    static int seq = 0;
    int id = __sync_fetch_and_add(&seq, 1);
    const char *td = getenv("TMPDIR"); if (!td) td = "/data/user/0/ai.antigem/files/usr/tmp";
    snprintf(tmp_body, sizeof(tmp_body), "%s/spm_http_%d.bin", td, id);
    snprintf(tmp_code, sizeof(tmp_code), "%s/spm_code_%d.txt", td, id);
    char sec_str[16];
    int sec = (h->timeout_ms + 999) / 1000; if (sec < 3) sec = 3;
    snprintf(sec_str, sizeof(sec_str), "%d", sec);

    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, tmp_code, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);

    char *argv[] = {
        "/data/user/0/ai.antigem/files/usr/bin/curl",
        "-sL", "-m", sec_str, "-A", h->ua,
        "-o", tmp_body, "-w", "%{http_code}", h->url, NULL
    };
    pid_t pid = -1;
    if (posix_spawn(&pid, argv[0], &fa, NULL, argv, environ) == 0 && pid > 0) {
        int wstatus = 0;
        waitpid(pid, &wstatus, 0);
    }
    posix_spawn_file_actions_destroy(&fa);

    FILE *fc = fopen(tmp_code, "r");
    h->status = 0;
    if (fc) { fscanf(fc, "%d", &h->status); fclose(fc); }
    unlink(tmp_code);
    FILE *fb = fopen(tmp_body, "rb");
    if (fb) {
        fseek(fb, 0, SEEK_END); long sz = ftell(fb); fseek(fb, 0, SEEK_SET);
        if (sz > 0) {
            h->resp = malloc((size_t)sz + 1);
            h->resp_len = fread(h->resp, 1, (size_t)sz, fb);
            h->resp[h->resp_len] = 0;
        }
        fclose(fb);
    }
    unlink(tmp_body);
    ESP_LOGI("http", "GET %s -> HTTP %d (%u B)", h->url, h->status, (unsigned)h->resp_len);
    return (h->status >= 200 && h->status < 400) ? ESP_OK : ESP_FAIL;
}

esp_err_t esp_http_client_open(esp_http_client_handle_t c, int wlen) { (void)wlen; return sim_http_fetch((sim_http_t *)c); }
int64_t esp_http_client_fetch_headers(esp_http_client_handle_t c) { return (int64_t)((sim_http_t *)c)->resp_len; }
int esp_http_client_read(esp_http_client_handle_t c, char *buf, int len) {
    sim_http_t *h = (sim_http_t *)c;
    if (!h->resp || h->read_pos >= h->resp_len) return 0;
    size_t avail = h->resp_len - h->read_pos;
    size_t n = (size_t)len < avail ? (size_t)len : avail;
    memcpy(buf, h->resp + h->read_pos, n);
    h->read_pos += n;
    return (int)n;
}
int esp_http_client_read_response(esp_http_client_handle_t c, char *b, int l) { return esp_http_client_read(c, b, l); }
esp_err_t esp_http_client_perform(esp_http_client_handle_t c) {
    sim_http_t *h = (sim_http_t *)c;
    esp_err_t err = sim_http_fetch(h);
    if (err == ESP_OK && h->cb && h->resp && h->resp_len > 0) {
        esp_http_client_event_t ev = { .event_id = HTTP_EVENT_ON_DATA, .client = c, .data = h->resp, .data_len = (int)h->resp_len, .user_data = h->user_data };
        h->cb(&ev);
    }
    return err;
}
int esp_http_client_get_status_code(esp_http_client_handle_t c) { return ((sim_http_t *)c)->status; }
int64_t esp_http_client_get_content_length(esp_http_client_handle_t c) { return (int64_t)((sim_http_t *)c)->resp_len; }
esp_err_t esp_http_client_close(esp_http_client_handle_t c) { (void)c; return ESP_OK; }
esp_err_t esp_http_client_cleanup(esp_http_client_handle_t c) {
    sim_http_t *h = (sim_http_t *)c;
    if (h) { free(h->resp); free(h); }
    return ESP_OK;
}

// ==================== TCP IPC BRIDGE (FRAMEBUFFER & EVENTS) ====================
static int s_client_fd = -1;
static pthread_mutex_t s_net_mtx = PTHREAD_MUTEX_INITIALIZER;
static uint16_t s_fb[320 * 240];
static volatile int s_fb_w = 240, s_fb_h = 320;
static volatile bool s_dirty = true;
static volatile uint8_t s_backlight = 85;
static volatile uint8_t s_rgb[3] = {0, 0, 0};
static volatile bool s_boot_down = false;
static volatile int s_ptr_x = 0, s_ptr_y = 0;
static volatile bool s_ptr_down = false;
static lv_display_t *s_disp = NULL;
static lv_indev_t *s_indev = NULL;

static void net_send_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
        ssize_t w = send(fd, p, len, MSG_NOSIGNAL);
        if (w <= 0) break;
        p += w; len -= (size_t)w;
    }
}

static void emit_event_json(const char *json) {
    pthread_mutex_lock(&s_net_mtx);
    if (s_client_fd >= 0) {
        uint8_t hdr[8];
        hdr[0]='E'; hdr[1]='V'; hdr[2]='T'; hdr[3]='1';
        uint32_t len = (uint32_t)strlen(json);
        memcpy(hdr + 4, &len, 4);
        net_send_all(s_client_fd, hdr, 8);
        net_send_all(s_client_fd, json, len);
    }
    pthread_mutex_unlock(&s_net_mtx);
}

static void send_frame_if_dirty(void) {
    if (!s_dirty) return;
    pthread_mutex_lock(&s_net_mtx);
    if (s_client_fd >= 0) {
        uint16_t w = (uint16_t)s_fb_w, h = (uint16_t)s_fb_h;
        uint8_t hdr[12];
        hdr[0]='F'; hdr[1]='R'; hdr[2]='M'; hdr[3]='1';
        memcpy(hdr + 4, &w, 2);
        memcpy(hdr + 6, &h, 2);
        hdr[8] = s_backlight;
        hdr[9] = s_rgb[0]; hdr[10] = s_rgb[1]; hdr[11] = s_rgb[2];
        net_send_all(s_client_fd, hdr, 12);
        net_send_all(s_client_fd, s_fb, (size_t)w * h * 2);
        s_dirty = false;
    }
    pthread_mutex_unlock(&s_net_mtx);
}

// ==================== BOARD HAL (board.h) ====================
static void disp_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map) {
    int32_t w = lv_display_get_horizontal_resolution(disp);
    int32_t h = lv_display_get_vertical_resolution(disp);
    s_fb_w = w; s_fb_h = h;
    const uint16_t *src = (const uint16_t *)px_map;
    for (int32_t y = area->y1; y <= area->y2; y++) {
        if (y < 0 || y >= h) continue;
        int32_t row_w = area->x2 - area->x1 + 1;
        if (area->x1 >= 0 && area->x2 < w) {
            memcpy(&s_fb[y * w + area->x1], src, (size_t)row_w * 2);
        }
        src += row_w;
    }
    s_dirty = true;
    lv_display_flush_ready(disp);
}

static void indev_read_cb(lv_indev_t *indev, lv_indev_data_t *data) {
    (void)indev;
    int cx = s_ptr_x;
    int cy = s_ptr_y;
    // LVGL 9.6 lv_display_rotate_point() rotates raw panel (240x320) coords by display rotation.
    // Browser canvas sends already-rotated logical coords -> invert rotation so LVGL maps 1:1!
    lv_display_rotation_t rot = s_disp ? lv_display_get_rotation(s_disp) : LV_DISPLAY_ROTATION_0;
    if (rot == LV_DISPLAY_ROTATION_90) {
        data->point.x = cy;
        data->point.y = 320 - 1 - cx;
    } else if (rot == LV_DISPLAY_ROTATION_180) {
        data->point.x = 240 - 1 - cx;
        data->point.y = 320 - 1 - cy;
    } else if (rot == LV_DISPLAY_ROTATION_270) {
        data->point.x = 240 - 1 - cy;
        data->point.y = cx;
    } else {
        data->point.x = cx;
        data->point.y = cy;
    }
    data->state = s_ptr_down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

static uint16_t s_draw_buf1[320 * 240];
static uint16_t s_draw_buf2[320 * 240];

esp_err_t board_init(void) {
    lv_init();
    lv_tick_set_cb(lv_tick_cb);
    s_disp = lv_display_create(240, 320);
    lv_display_set_color_format(s_disp, LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(s_disp, s_draw_buf1, s_draw_buf2, sizeof(s_draw_buf1), LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(s_disp, disp_flush_cb);

    s_indev = lv_indev_create();
    lv_indev_set_type(s_indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(s_indev, indev_read_cb);
    lv_indev_set_display(s_indev, s_disp);
    return ESP_OK;
}
lv_display_t *board_display(void) { return s_disp; }
lv_indev_t *board_touch_indev(void) { return s_indev; }
i2c_master_bus_handle_t board_i2c_bus(void) { return NULL; }
void board_backlight_set(uint8_t pct) { s_backlight = pct; s_dirty = true; }
void board_rgb_set(uint8_t r, uint8_t g, uint8_t b) { s_rgb[0]=r; s_rgb[1]=g; s_rgb[2]=b; s_dirty = true; }
bool board_boot_pressed(void) { return s_boot_down; }
int board_touch_points(int16_t *x, int16_t *y, int max) {
    if (!s_ptr_down || max < 1) return 0;
    x[0] = (int16_t)s_ptr_x; y[0] = (int16_t)s_ptr_y;
    return 1;
}
int board_battery_mv(void) { return 4050; }
int board_battery_percent(void) { return 88; }

// ==================== SYS SUBSYSTEMS (Wi-Fi, Storage, SD, Audio, RideBLE, GeminiLive) ====================
static bool s_wifi_on = true;
static char s_wifi_ssid[33] = "Home_WiFi_2.4G";
static wifi_mgr_cb_t s_wifi_cb = NULL;
static void *s_wifi_user = NULL;

esp_err_t wifi_mgr_init(void) { return ESP_OK; }
esp_err_t wifi_mgr_set_enabled(bool on) { s_wifi_on = on; if (s_wifi_cb) s_wifi_cb(s_wifi_user); return ESP_OK; }
bool wifi_mgr_is_enabled(void) { return s_wifi_on; }
wifi_mgr_state_t wifi_mgr_get_state(void) { return s_wifi_on ? WIFI_MGR_CONNECTED : WIFI_MGR_OFF; }
int8_t wifi_mgr_get_rssi(void) { return s_wifi_on ? -46 : 0; }
int wifi_mgr_signal_bars(void) { return s_wifi_on ? 3 : 0; }
const char *wifi_mgr_get_ssid(void) { return s_wifi_on ? s_wifi_ssid : ""; }
void wifi_mgr_get_ip(char *buf, size_t len) { snprintf(buf, len, "%s", s_wifi_on ? "127.0.0.1" : ""); }
esp_err_t wifi_mgr_scan_start(void) { if (s_wifi_cb) s_wifi_cb(s_wifi_user); return ESP_OK; }
bool wifi_mgr_is_scanning(void) { return false; }
int wifi_mgr_scan_results(wifi_mgr_ap_t *out, int max) {
    if (max < 1) return 0;
    snprintf(out[0].ssid, 33, "%s", s_wifi_ssid); out[0].rssi = -46; out[0].secure = true;
    return 1;
}
esp_err_t wifi_mgr_connect(const char *ssid, const char *pass) {
    (void)pass; if (ssid) snprintf(s_wifi_ssid, 33, "%s", ssid); s_wifi_on = true;
    if (s_wifi_cb) s_wifi_cb(s_wifi_user); return ESP_OK;
}
esp_err_t wifi_mgr_forget(void) { return ESP_OK; }
bool wifi_mgr_is_saved(const char *ssid) { return ssid && strcmp(ssid, s_wifi_ssid) == 0; }
void wifi_mgr_set_callback(wifi_mgr_cb_t cb, void *user) { s_wifi_cb = cb; s_wifi_user = user; }

void timesync_init(void) { setenv("TZ", "ICT-7", 1); tzset(); }
bool timesync_is_valid(void) { return true; }
void timesync_on_connected(void) {}

esp_err_t storage_init(void) { mkdir_p(STORAGE_ROOT); return ESP_OK; }
bool storage_ready(void) { return true; }
esp_err_t storage_reclaim(size_t b) { (void)b; return ESP_OK; }

static SemaphoreHandle_t s_sd_mtx = NULL;
esp_err_t sdcard_init(void) {
    mkdir_p(SDCARD_ROOT);
    mkdir_p(SDCARD_ROOT "/Maps");
    mkdir_p(SDCARD_ROOT "/Music");
    mkdir_p(SDCARD_ROOT "/Photos");
    s_sd_mtx = xSemaphoreCreateRecursiveMutex();
    return ESP_OK;
}
static volatile bool s_sd_present = true;
static uint32_t s_sd_gen = 1;
static sdcard_listener_t s_sd_listeners[8];

static void sd_notify_async(void *arg) {
    bool present = (arg != NULL);
    for (int i = 0; i < 8; i++) {
        if (s_sd_listeners[i]) s_sd_listeners[i](present);
    }
}

bool sdcard_present(void) { return s_sd_present; }
bool sdcard_io_begin(void) {
    if (!s_sd_present) return false;
    if (s_sd_mtx) xSemaphoreTakeRecursive(s_sd_mtx, portMAX_DELAY);
    return true;
}
void sdcard_io_end(void) { if (s_sd_mtx) xSemaphoreGiveRecursive(s_sd_mtx); }
uint32_t sdcard_mount_gen(void) { return s_sd_gen; }
bool sdcard_info(uint64_t *total, uint64_t *free_b) {
    if (!s_sd_present) return false;
    if (total) *total = 32ULL * 1024 * 1024 * 1024;
    if (free_b) *free_b = 24ULL * 1024 * 1024 * 1024;
    return true;
}
void sdcard_add_listener(sdcard_listener_t cb) {
    for (int i = 0; i < 8; i++) if (s_sd_listeners[i] == cb) return;
    for (int i = 0; i < 8; i++) if (!s_sd_listeners[i]) { s_sd_listeners[i] = cb; return; }
}
void sdcard_remove_listener(sdcard_listener_t cb) {
    for (int i = 0; i < 8; i++) if (s_sd_listeners[i] == cb) s_sd_listeners[i] = NULL;
}

// Audio HAL -> emits real speaker events to Chrome
static uint8_t s_vol = 80;
esp_err_t audio_init(void) { return ESP_OK; }
bool audio_ready(void) { return true; }
esp_err_t audio_open(const char *o, uint32_t r, uint8_t c) { (void)o;(void)r;(void)c; return ESP_OK; }
esp_err_t audio_write(const char *o, const int16_t *p, size_t b, uint32_t t) { (void)o;(void)p;(void)b;(void)t; return ESP_OK; }
void audio_close(const char *o) { (void)o; }
esp_err_t audio_duplex_open(const char *o, uint32_t r) { (void)o;(void)r; return ESP_OK; }
esp_err_t audio_duplex_read(const char *o, int16_t *p, size_t b) { (void)o; memset(p,0,b); usleep(20000); return ESP_OK; }
void audio_set_volume(uint8_t pct) {
    s_vol = pct;
    char j[64]; snprintf(j, sizeof(j), "{\"type\":\"volume\",\"vol\":%u}", pct);
    emit_event_json(j);
}
uint8_t audio_get_volume(void) { return s_vol; }
bool audio_acquire(const char *o, audio_preempt_cb_t cb, void *ctx) { (void)o;(void)cb;(void)ctx; return true; }
bool audio_try_acquire(const char *o, audio_preempt_cb_t cb, void *ctx) { (void)o;(void)cb;(void)ctx; return true; }
void audio_release(const char *o) { (void)o; }
void audio_set_amp(const char *o, bool on) { (void)o;(void)on; }
void audio_tone(uint32_t freq_hz, uint32_t ms, uint8_t vol_pct) {
    char j[96]; snprintf(j, sizeof(j), "{\"type\":\"beep\",\"freq\":%u,\"ms\":%u,\"vol\":%u}", freq_hz, ms, vol_pct);
    emit_event_json(j);
}
void audio_tap_enable(bool on) { (void)on; }
uint32_t audio_tap_read(int16_t *out, int n, uint32_t *rate) {
    if (out && n > 0) memset(out, 0, (size_t)n * 2);
    if (rate) *rate = 16000;
    return 0;
}

// Player stub (music UI works)
static player_state_t s_pl_st = PLAYER_STOPPED;
void player_init(void) {}
esp_err_t player_play_list(const char *const *p, int n, int st) { (void)p;(void)n;(void)st; s_pl_st = PLAYER_PLAYING; return ESP_OK; }
void player_toggle(void) { s_pl_st = (s_pl_st == PLAYER_PLAYING) ? PLAYER_PAUSED : PLAYER_PLAYING; }
void player_pause(void) { s_pl_st = PLAYER_PAUSED; }
void player_resume(void) { s_pl_st = PLAYER_PLAYING; }
void player_stop(void) { s_pl_st = PLAYER_STOPPED; }
void player_next(void) {}
void player_prev(void) {}
void player_seek(uint32_t ms) { (void)ms; }
void player_set_shuffle(bool on) { (void)on; }
void player_set_repeat(uint8_t m) { (void)m; }
player_state_t player_state(void) { return s_pl_st; }
uint32_t player_pos_ms(void) { return 0; }
uint32_t player_dur_ms(void) { return 0; }
void player_title(char *b, size_t n) { snprintf(b, n, "ES3C28P Audio"); }
void player_artist(char *b, size_t n) { snprintf(b, n, "SmartPhoneMini"); }
bool player_shuffle(void) { return false; }
uint8_t player_repeat(void) { return 0; }
const char *player_last_error(void) { return ""; }
void player_add_listener(player_listener_t cb) { (void)cb; }
void player_remove_listener(player_listener_t cb) { (void)cb; }
bool player_take_dirty(void) { return false; }

// Ride BLE HUD -> compiled directly from REAL main/sys/ride_ble.c!

// Gemini Live Bridge -> drives REAL Chrome 16kHz Mic + Gemini Live 1/4 WebSocket + 24kHz Speaker!
static glive_cbs_t s_glive_cb;
static bool s_glive_active = false;
static glive_state_t s_glive_st = GLIVE_ST_IDLE;
static bool s_glive_bg = true;

const char *glive_model_label(uint8_t idx) { return idx == GLIVE_MODEL_4_ID ? "Live 4" : "Live 1"; }
esp_err_t glive_start(const glive_cbs_t *cbs) {
    if (cbs) s_glive_cb = *cbs;
    s_glive_active = true;
    s_glive_st = GLIVE_ST_CONNECTING;
    if (s_glive_cb.state) s_glive_cb.state(s_glive_st);
    char j[96];
    snprintf(j, sizeof(j), "{\"type\":\"glive_start\",\"model\":%u}", settings_get_ai_model());
    emit_event_json(j);
    return ESP_OK;
}
void glive_stop(void) {
    s_glive_active = false;
    s_glive_st = GLIVE_ST_IDLE;
    emit_event_json("{\"type\":\"glive_stop\"}");
}
void glive_switch_model(uint8_t idx) {
    settings_set_ai_model(idx);
    char j[96];
    snprintf(j, sizeof(j), "{\"type\":\"glive_switch\",\"model\":%u}", idx);
    emit_event_json(j);
}
void glive_tap_orb(void) {
    emit_event_json("{\"type\":\"glive_tap_orb\"}");
}
bool glive_busy(void) { return s_glive_active; }
glive_state_t glive_get_state(void) { return s_glive_st; }
void glive_bg_init(void) { s_glive_bg = settings_get_ai_bg_wake(); }
void glive_bg_set_enabled(bool on) {
    s_glive_bg = on; settings_set_ai_bg_wake(on);
    char j[64]; snprintf(j, sizeof(j), "{\"type\":\"glive_bg\",\"on\":%s}", on ? "true" : "false");
    emit_event_json(j);
}
bool glive_bg_is_enabled(void) { return s_glive_bg; }

// J2ME & YouTube clean stubs (Xtensa binary libnano_j2me.a cannot run on ARM64)
void j2me_reg_load(void) {}
int j2me_reg_count(void) { return 0; }
const j2me_game_t *j2me_reg_get(int i) { (void)i; return NULL; }
const j2me_game_t *j2me_reg_find_path(const char *p) { (void)p; return NULL; }
const j2me_game_t *j2me_reg_find_id(uint32_t id) { (void)id; return NULL; }
esp_err_t j2me_reg_install(const char *p, const jar_info_t *i) { (void)p;(void)i; return ESP_ERR_NOT_SUPPORTED; }
esp_err_t j2me_reg_uninstall(uint32_t id) { (void)id; return ESP_OK; }
const lv_image_dsc_t *j2me_reg_icon(uint32_t id) { (void)id; return NULL; }
void j2me_reg_set_listener(void (*cb)(void)) { (void)cb; }
void j2me_reg_card_sync(void) {}
int j2me_reg_migrate(int *l, int *f) { if(l)*l=0; if(f)*f=0; return 0; }

esp_err_t j2me_vm_start(const char *p, uint32_t id, int w, int h) { (void)p;(void)id;(void)w;(void)h; return ESP_ERR_NOT_SUPPORTED; }
void j2me_vm_stop(void) {}
bool j2me_vm_busy(void) { return false; }
bool j2me_vm_done(void) { return true; }
j2me_end_t j2me_vm_end_info(char *m, size_t c) { snprintf(m, c, "J2ME VM only runs on ESP32-S3"); return J2ME_END_ERROR; }
bool j2me_vm_frame(const uint16_t **px, int *w, int *h) { (void)px;(void)w;(void)h; return false; }
bool j2me_vm_layout(bool *f, bool *l) { (void)f;(void)l; return false; }
bool j2me_vm_map_point(int dx, int dy, int *gx, int *gy) { (void)dx;(void)dy;(void)gx;(void)gy; return false; }
bool j2me_vm_set_full(bool f, bool *l) { (void)f;(void)l; return false; }
void j2me_vm_detach(void) {}
uint32_t j2me_vm_ime_get(j2me_ime_t *o) { if(o) memset(o,0,sizeof(*o)); return 0; }
uint32_t j2me_vm_ime_submit(uint32_t s, const char *u) { (void)s;(void)u; return 0; }
esp_err_t jar_read_info(const char *p, jar_info_t *o) { (void)p;(void)o; return ESP_ERR_NOT_FOUND; }
esp_err_t jar_extract(const char *p, const char *e, uint8_t **d, size_t *l, size_t m) { (void)p;(void)e;(void)d;(void)l;(void)m; return ESP_ERR_NOT_FOUND; }
esp_err_t jar_icon_rgb565(const uint8_t *p, size_t l, uint16_t *o, int s) { (void)p;(void)l;(void)o;(void)s; return ESP_FAIL; }

bool yt_discover(char *h, size_t n, uint32_t t) { (void)h;(void)n;(void)t; return false; }
void yt_forget_server(void) {}
static char s_yt_host[64] = "";
void yt_set_manual_host(const char *h) { snprintf(s_yt_host, sizeof(s_yt_host), "%s", h ? h : ""); }
const char *yt_manual_host(void) { return s_yt_host; }
int yt_get(const char *p, uint8_t **b, size_t *l) { (void)p;(void)b;(void)l; return -1; }
int yt_feed(const char *t, yt_item_t *o, int m) { (void)t;(void)o;(void)m; return -1; }
int yt_search(const char *q, yt_item_t *o, int m) { (void)q;(void)o;(void)m; return -1; }
bool yt_thumb(const char *id, uint16_t *d) { (void)id;(void)d; return false; }
int yt_parse_hdr(const uint8_t *b, size_t n, yt_hdr_t *h) { (void)b;(void)n;(void)h; return -1; }
int yt_parse_rec(const uint8_t *b, size_t n, uint8_t *t, uint32_t *l) { (void)b;(void)n;(void)t;(void)l; return -1; }
int yt_play_open(const char *i, uint32_t s, yt_hdr_t *h, volatile bool *st) { (void)i;(void)s;(void)h;(void)st; return -1; }
int yt_stream_open(const char *p, uint32_t s, yt_hdr_t *h, volatile bool *st) { (void)p;(void)s;(void)h;(void)st; return -1; }
int yt_read_full(int fd, void *b, size_t n, uint32_t t, volatile bool *st) { (void)fd;(void)b;(void)n;(void)t;(void)st; return -1; }
bool yt_jpeg_decode(int sl, const uint8_t *j, size_t l, uint16_t *d, int w, int h) { (void)sl;(void)j;(void)l;(void)d;(void)w;(void)h; return false; }
void yt_jpeg_hold(void) {}
void yt_jpeg_drop(void) {}

// ==================== INCOMING JSON COMMAND DISPATCH ====================
static void handle_cmd_line(const char *line) {
    cJSON *j = cJSON_Parse(line);
    if (!j) return;
    const char *t = cJSON_GetStringValue(cJSON_GetObjectItem(j, "t"));
    if (!t) { cJSON_Delete(j); return; }

    if (strcmp(t, "ptr") == 0) {
        s_ptr_x = cJSON_GetObjectItem(j, "x") ? cJSON_GetObjectItem(j, "x")->valueint : s_ptr_x;
        s_ptr_y = cJSON_GetObjectItem(j, "y") ? cJSON_GetObjectItem(j, "y")->valueint : s_ptr_y;
        s_ptr_down = cJSON_GetObjectItem(j, "d") && cJSON_GetObjectItem(j, "d")->valueint != 0;
    } else if (strcmp(t, "boot") == 0) {
        s_boot_down = cJSON_GetObjectItem(j, "d") && cJSON_GetObjectItem(j, "d")->valueint != 0;
    } else if (strcmp(t, "glive_state") == 0) {
        int s = cJSON_GetObjectItem(j, "s") ? cJSON_GetObjectItem(j, "s")->valueint : 0;
        s_glive_st = (glive_state_t)s;
        lvgl_port_lock(0);
        if (s_glive_active && s_glive_cb.state) s_glive_cb.state(s_glive_st);
        lvgl_port_unlock();
    } else if (strcmp(t, "glive_status") == 0) {
        const char *m = cJSON_GetStringValue(cJSON_GetObjectItem(j, "m"));
        if (m) {
            lvgl_port_lock(0);
            if (s_glive_active && s_glive_cb.status) s_glive_cb.status(m);
            lvgl_port_unlock();
        }
    } else if (strcmp(t, "glive_user") == 0) {
        const char *m = cJSON_GetStringValue(cJSON_GetObjectItem(j, "m"));
        bool nt = cJSON_GetObjectItem(j, "n") && cJSON_GetObjectItem(j, "n")->valueint != 0;
        if (m) {
            lvgl_port_lock(0);
            if (s_glive_active && s_glive_cb.user_delta) s_glive_cb.user_delta(m, nt);
            lvgl_port_unlock();
        }
    } else if (strcmp(t, "glive_bot") == 0) {
        const char *m = cJSON_GetStringValue(cJSON_GetObjectItem(j, "m"));
        bool nt = cJSON_GetObjectItem(j, "n") && cJSON_GetObjectItem(j, "n")->valueint != 0;
        if (m) {
            lvgl_port_lock(0);
            if (s_glive_active && s_glive_cb.bot_delta) s_glive_cb.bot_delta(m, nt);
            lvgl_port_unlock();
        }
    } else if (strcmp(t, "glive_close") == 0) {
        lvgl_port_lock(0);
        if (s_glive_active && s_glive_cb.request_close) s_glive_cb.request_close();
        lvgl_port_unlock();
    } else if (strcmp(t, "glive_tool") == 0) {
        const char *name = cJSON_GetStringValue(cJSON_GetObjectItem(j, "name"));
        lvgl_port_lock(0);
        if (name && strcmp(name, "set_volume") == 0) {
            int v = cJSON_GetObjectItem(j, "vol") ? cJSON_GetObjectItem(j, "vol")->valueint : 80;
            if (v < 0) v = 0; if (v > 100) v = 100;
            settings_set_volume((uint8_t)v);
        } else if (name && strcmp(name, "alarm_add") == 0) {
            int h = cJSON_GetObjectItem(j, "h") ? cJSON_GetObjectItem(j, "h")->valueint : 7;
            int m = cJSON_GetObjectItem(j, "m") ? cJSON_GetObjectItem(j, "m")->valueint : 0;
            alarm_add((uint8_t)h, (uint8_t)m);
        } else if (name && strcmp(name, "timer_start") == 0) {
            int s = cJSON_GetObjectItem(j, "s") ? cJSON_GetObjectItem(j, "s")->valueint : 10;
            timer_start((uint32_t)s);
        }
        lvgl_port_unlock();
    } else if (strcmp(t, "glive_wake") == 0) {
        lvgl_port_lock(0);
        idle_wake();
        if (lockscreen_is_active()) lockscreen_unlock_animated();
        app_mgr_open(&app_assistant);
        lvgl_port_unlock();
    } else if (strcmp(t, "ble_rx") == 0) {
        const char *js = cJSON_GetStringValue(cJSON_GetObjectItem(j, "json"));
        if (js && js[0]) {
            ride_ble_feed_json(js);
            s_dirty = true;
        }
    } else if (strcmp(t, "gps") == 0) {
        // Convert legacy simulator gps command to exact BLE JSON format
        cJSON *pkt = cJSON_CreateObject();
        if (cJSON_GetObjectItem(j, "lat")) cJSON_AddNumberToObject(pkt, "lat", cJSON_GetObjectItem(j, "lat")->valuedouble);
        if (cJSON_GetObjectItem(j, "lon")) cJSON_AddNumberToObject(pkt, "lon", cJSON_GetObjectItem(j, "lon")->valuedouble);
        if (cJSON_GetObjectItem(j, "spd")) cJSON_AddNumberToObject(pkt, "spd", cJSON_GetObjectItem(j, "spd")->valueint);
        if (cJSON_GetObjectItem(j, "lim")) cJSON_AddNumberToObject(pkt, "lim", cJSON_GetObjectItem(j, "lim")->valueint);
        if (cJSON_GetObjectItem(j, "hdg")) cJSON_AddNumberToObject(pkt, "hdg", cJSON_GetObjectItem(j, "hdg")->valueint);
        if (cJSON_GetObjectItem(j, "turn")) cJSON_AddNumberToObject(pkt, "t", cJSON_GetObjectItem(j, "turn")->valueint);
        const char *r = cJSON_GetStringValue(cJSON_GetObjectItem(j, "road"));
        const char *ci = cJSON_GetStringValue(cJSON_GetObjectItem(j, "city"));
        const char *nav = cJSON_GetStringValue(cJSON_GetObjectItem(j, "nav"));
        const char *dist = cJSON_GetStringValue(cJSON_GetObjectItem(j, "dist"));
        if (r) cJSON_AddStringToObject(pkt, "rd", r);
        if (ci) cJSON_AddStringToObject(pkt, "city", ci);
        if (nav) cJSON_AddStringToObject(pkt, "nav", nav);
        if (dist) cJSON_AddStringToObject(pkt, "dist", dist);
        char *s = cJSON_PrintUnformatted(pkt);
        if (s) { ride_ble_feed_json(s); free(s); }
        cJSON_Delete(pkt);
        s_dirty = true;
    } else if (strcmp(t, "sd") == 0) {
        bool p = cJSON_GetObjectItem(j, "present") && cJSON_GetObjectItem(j, "present")->valueint != 0;
        if (s_sd_present != p) {
            s_sd_present = p;
            if (!p) s_sd_gen++;
            ESP_LOGI("sdcard", "Simulator SD card %s", p ? "INSERTED" : "REMOVED");
            lvgl_port_lock(0);
            lv_async_call(sd_notify_async, (void *)(intptr_t)(p ? 1 : 0));
            lvgl_port_unlock();
            s_dirty = true;
        }
    } else if (strcmp(t, "refresh") == 0) {
        lvgl_port_lock(0);
        idle_wake();
        lvgl_port_unlock();
        s_dirty = true;
    }
    cJSON_Delete(j);
}

static void *tcp_server_thread(void *arg) {
    (void)arg;
    int srv = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    int opt = 1; setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_port = htons(TCP_PORT), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        fprintf(stderr, "TCP bind :%d failed: %s\n", TCP_PORT, strerror(errno));
        return NULL;
    }
    listen(srv, 4);
    fprintf(stderr, "I (0) sim_host: LVGL Framebuffer TCP server listening on 127.0.0.1:%d\n", TCP_PORT);

    while (1) {
        int cfd = accept(srv, NULL, NULL);
        if (cfd < 0) continue;
        fcntl(cfd, F_SETFD, FD_CLOEXEC);
        pthread_mutex_lock(&s_net_mtx);
        if (s_client_fd >= 0) close(s_client_fd);
        s_client_fd = cfd;
        s_dirty = true;
        pthread_mutex_unlock(&s_net_mtx);

        char buf[4096];
        size_t len = 0;
        while (1) {
            ssize_t n = recv(cfd, buf + len, sizeof(buf) - len - 1, 0);
            if (n <= 0) break;
            len += (size_t)n;
            buf[len] = '\0';
            char *nl;
            while ((nl = strchr(buf, '\n')) != NULL) {
                *nl = '\0';
                if (buf[0]) handle_cmd_line(buf);
                size_t rem = len - (size_t)(nl - buf + 1);
                memmove(buf, nl + 1, rem);
                len = rem;
                buf[len] = '\0';
            }
            if (len >= sizeof(buf) - 1) len = 0;
        }
        pthread_mutex_lock(&s_net_mtx);
        if (s_client_fd == cfd) s_client_fd = -1;
        pthread_mutex_unlock(&s_net_mtx);
        close(cfd);
    }
    return NULL;
}

// ==================== TRANSPARENT /data & /sdcard PATH REMAP ====================
static const char *remap_path(const char *path, char *buf, size_t cap) {
    if (!path) return path;
    if ((strcmp(path, "/data") == 0 || strncmp(path, "/data/", 6) == 0) &&
        strncmp(path, "/data/user/", 11) != 0 && strncmp(path, "/data/data/", 11) != 0) {
        snprintf(buf, cap, "%s/data%s", SIM_BASE_DIR, path + 5);
        return buf;
    }
    if (strcmp(path, "/sdcard") == 0 || strncmp(path, "/sdcard/", 8) == 0) {
        snprintf(buf, cap, "%s/sdcard%s", SIM_BASE_DIR, path + 7);
        return buf;
    }
    return path;
}
FILE *__real_fopen(const char *p, const char *m);
FILE *__wrap_fopen(const char *p, const char *m) { char b[512]; return __real_fopen(remap_path(p, b, sizeof(b)), m); }
int __real_stat(const char *p, struct stat *st);
int __wrap_stat(const char *p, struct stat *st) { char b[512]; return __real_stat(remap_path(p, b, sizeof(b)), st); }
int __real_mkdir(const char *p, mode_t m);
int __wrap_mkdir(const char *p, mode_t m) { char b[512]; return __real_mkdir(remap_path(p, b, sizeof(b)), m); }
DIR *__real_opendir(const char *p);
DIR *__wrap_opendir(const char *p) { char b[512]; return __real_opendir(remap_path(p, b, sizeof(b))); }
int __real_remove(const char *p);
int __wrap_remove(const char *p) { char b[512]; return __real_remove(remap_path(p, b, sizeof(b))); }
int __real_unlink(const char *p);
int __wrap_unlink(const char *p) { char b[512]; return __real_unlink(remap_path(p, b, sizeof(b))); }
int __real_rename(const char *a, const char *b);
int __wrap_rename(const char *a, const char *b) { char ba[512], bb[512]; return __real_rename(remap_path(a, ba, sizeof(ba)), remap_path(b, bb, sizeof(bb))); }

// Entry point calls REAL app_main() from SmartPhoneMini-Live/main/main.c!
extern void app_main(void);

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    srand((unsigned)time(NULL));
    mkdir_p(SIM_BASE_DIR);

    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&s_lvgl_mtx, &ma);
    pthread_mutexattr_destroy(&ma);

    pthread_t net_tid;
    pthread_create(&net_tid, NULL, tcp_server_thread, NULL);
    pthread_detach(net_tid);

    // Boot the REAL SmartPhoneMini-Live firmware!
    app_main();

    // Main LVGL loop (~60 FPS)
    while (1) {
        lvgl_port_lock(0);
        uint32_t delay_ms = lv_timer_handler();
        lvgl_port_unlock();
        send_frame_if_dirty();
        if (delay_ms > 16) delay_ms = 16;
        if (delay_ms < 5) delay_ms = 5;
        usleep(delay_ms * 1000u);
    }
    return 0;
}
