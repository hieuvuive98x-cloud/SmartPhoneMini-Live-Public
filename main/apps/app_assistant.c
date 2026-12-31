// SMARTPHONEMINI - Copyright (c) 2026 Xuan.NHT - GPL-3.0 (see LICENSE)
// App "Tro ly": Gemini Live truc tiep (doi nhanh Live 1 / Live 4 + mic nghe ngam tu mo/tu tat).
#include "apps/apps.h"

#include "ui/glass_icons.h"
#include "esp_log.h"
#include "apps/assistant_ui.h"
#include "sys/gemini_live.h"
#include "sys/settings.h"
#include "ui/app_mgr.h"
#include "ui/lockscreen.h"

static const char *TAG = "assistant";

extern const lv_image_dsc_t assistant_icon;

static lv_timer_t *s_keepalive;

static void keepalive_cb(lv_timer_t *t)
{
    (void)t;
    if (!lockscreen_is_active()) {
        lv_display_trigger_activity(NULL);
    }
}

static void ev_state(glive_state_t s)
{
    static const aui_state_t map[] = {
        [GLIVE_ST_IDLE] = AUI_IDLE,
        [GLIVE_ST_CONNECTING] = AUI_CONNECTING,
        [GLIVE_ST_LISTENING] = AUI_LISTENING,
        [GLIVE_ST_THINKING] = AUI_THINKING,
        [GLIVE_ST_SPEAKING] = AUI_SPEAKING,
        [GLIVE_ST_ERROR] = AUI_ERROR,
    };
    aui_set_state(map[s]);
}

static void ev_request_close(void)
{
    app_mgr_close();
}

static const glive_cbs_t k_cbs = {
    .state = ev_state,
    .user_delta = aui_append_user_text,
    .bot_delta = aui_append_bot_text,
    .status = aui_set_status,
    .model_changed = aui_set_model_badge,
    .request_close = ev_request_close,
};

static void on_tap_orb(void)
{
    glive_tap_orb();
}

static void on_toggle_model(void)
{
    uint8_t next = (glive_get_model() == GLIVE_MODEL_1_ID) ? GLIVE_MODEL_4_ID : GLIVE_MODEL_1_ID;
    glive_switch_model(next);
    aui_set_model_badge(next);
}

static void on_toggle_bg(void)
{
    bool next = !glive_bg_is_enabled();
    glive_bg_set_enabled(next);
    aui_set_bg_badge(next);
}

static void on_close(void)
{
    app_mgr_close();
}

static void assistant_create(lv_obj_t *content)
{
    static const aui_cb_t cb = {
        .on_tap_orb = on_tap_orb,
        .on_toggle_model = on_toggle_model,
        .on_toggle_bg = on_toggle_bg,
        .on_close = on_close,
    };
    aui_create(content, &cb);
    aui_set_model_badge(settings_get_ai_model());
    aui_set_bg_badge(glive_bg_is_enabled());
    s_keepalive = lv_timer_create(keepalive_cb, 1000, NULL);

    esp_err_t err = glive_start(&k_cbs);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "glive_start: %s", esp_err_to_name(err));
        aui_set_state(AUI_ERROR);
        aui_set_status("Không khởi động được Gemini Live");
    }
}

static void assistant_destroy(void)
{
    glive_stop();
    if (s_keepalive) {
        lv_timer_delete(s_keepalive);
        s_keepalive = NULL;
    }
    aui_destroy();
}

const app_desc_t app_assistant = {
    .name = "Trợ lý",
    .icon = LV_SYMBOL_AUDIO,
    .icon_img = &glass_ico_assistant,
    .color = LV_COLOR_MAKE(0x2A, 0x14, 0x4A),
    .create = assistant_create,
    .destroy = assistant_destroy,
};
