// SMARTPHONEMINI - Copyright (c) 2026 Xuan.NHT - GPL-3.0 (see LICENSE)
// Giao dien app "Tro ly" (Gemini Live 1 / Live 4 + Mic ngam):
//   - thanh chuyen nhanh phia tren: [Live 1 / Live 4] va [Ngam: Bat / Tat]
//   - khung chat cuon doc (cap nhat realtime theo tung doan phu de)
//   - qua cau sang (cham de ngat loi khi AI dang noi, hoac ket noi lai) + dong trang thai.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { AUI_IDLE, AUI_CONNECTING, AUI_ACTIVATION, AUI_LISTENING, AUI_THINKING, AUI_SPEAKING, AUI_ERROR } aui_state_t;

typedef struct {
    void (*on_tap_orb)(void);
    void (*on_toggle_model)(void);
    void (*on_toggle_bg)(void);
    void (*on_close)(void);
} aui_cb_t;

lv_obj_t *aui_create(lv_obj_t *parent, const aui_cb_t *cb);
void aui_destroy(void);
void aui_set_state(aui_state_t s);
void aui_set_model_badge(uint8_t model_idx);   // 0 = Live 1, 1 = Live 4
void aui_set_bg_badge(bool enabled);           // true = Ngam: Bat, false = Ngam: Tat
void aui_append_user_text(const char *t, bool new_turn);
void aui_append_bot_text(const char *t, bool new_turn);
void aui_set_status(const char *t);

#ifdef __cplusplus
}
#endif
