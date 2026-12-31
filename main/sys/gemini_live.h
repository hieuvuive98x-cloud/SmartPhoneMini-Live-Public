// SMARTPHONEMINI - Gemini Live Voice Assistant Engine (Live 1 / Live 4 + Background Wake)
// Copyright (c) 2026 Xuan.NHT & custom Gemini Live integration - GPL-3.0 (see LICENSE)
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// 2 model Live chuyen nhanh (da kiem thu hoat dong voi API key nguoi dung)
#define GLIVE_MODEL_1_ID    0
#define GLIVE_MODEL_4_ID    1
#define GLIVE_MODEL_1_NAME  "models/gemini-3.1-flash-live-preview"
#define GLIVE_MODEL_4_NAME  "models/gemini-4-live"

typedef enum {
    GLIVE_ST_IDLE,
    GLIVE_ST_CONNECTING,
    GLIVE_ST_LISTENING,
    GLIVE_ST_THINKING,
    GLIVE_ST_SPEAKING,
    GLIVE_ST_ERROR,
} glive_state_t;

typedef struct {
    void (*state)(glive_state_t s);
    void (*user_delta)(const char *text, bool new_turn);
    void (*bot_delta)(const char *text, bool new_turn);
    void (*status)(const char *text);
    void (*model_changed)(uint8_t model_idx); // tu dong xoay tua Live 1 <-> Live 4 -> cap nhat nut tren UI
    void (*request_close)(void);   // AI nhan lenh tat/thoat -> dong app & ngat ket noi
} glive_cbs_t;

// Bat dau phien Gemini Live (tu dong ket noi ngay bang model trong settings). Goi trong ngu canh LVGL.
esp_err_t glive_start(const glive_cbs_t *cbs);
// Dung phien (khong chan: cac task tu giai phong va tra mic/loa).
void glive_stop(void);
// Doi nhanh giua Live 1 (0) va Live 4 (1): luu NVS va tu dong ket noi lai ngay. Goi trong ngu canh LVGL.
void glive_switch_model(uint8_t model_idx);
// Cham qua cau: dang noi -> ngat loi (barge-in) ngay; dang loi/idle -> thu ket noi lai.
void glive_tap_orb(void);
// Co dang hoat dong / con task chua thoat hay khong.
bool glive_busy(void);
glive_state_t glive_get_state(void);
uint8_t glive_get_model(void);
const char *glive_model_label(uint8_t model_idx);

// Dich vu nghe mic ngam (tu danh thuc WakeNet9: "Jarvis" / "Alexa" / "Hi ESP").
// Goi glive_bg_init() mot lan luc khoi dong (main.c).
void glive_bg_init(void);
void glive_bg_set_enabled(bool on);
void glive_bg_pause(bool paused);   // Tam dung trong RAM (khong ghi NVS) khi app nang can toan bo CPU/RAM
bool glive_bg_is_enabled(void);

#ifdef __cplusplus
}
#endif
