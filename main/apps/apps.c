// SMARTPHONEMINI - Copyright (c) 2026 Xuan.NHT - GPL-3.0 (see LICENSE)
// Bảng app của màn hình chính.
// Dock: 3 app cố định (không lặp lại trong lưới). Lưới: 6 app/trang, > 6 → nhiều trang vuốt ngang.
#include "apps/apps.h"

const app_desc_t *const app_dock[3] = {&app_settings, &app_assistant, &app_clock};

// Thêm app: viết apps/app_xxx.c (xem apps/app_template.c.txt), khai báo extern trong apps.h,
// thêm &app_xxx vào đây và thêm file vào SRCS của main/CMakeLists.txt.
const app_desc_t *const app_grid[] = {
    // Trang 1
    &app_weather,
    &app_notes,
    &app_calendar,
    &app_music,
    &app_photos,
    &app_youtube,
    // Trang 2
    &app_map,
    &app_files,
    &app_cleaner,
    &app_system,
};
const int app_grid_count = (int)(sizeof(app_grid) / sizeof(app_grid[0]));
