CC = gcc
MAIN = ../main
CFLAGS = -O2 -DLV_CONF_INCLUDE_SIMPLE -I. -Iesp_shim -Ideps/lvgl -Ideps/cjson \
         -I../components/board/include -I$(MAIN) \
         -Wno-unused-function -Wno-unused-variable -Wno-deprecated-declarations -Wno-format-truncation

LDFLAGS = -pthread -lm \
  -Wl,--wrap=lv_label_set_text \
  -Wl,--wrap=lv_label_set_text_static \
  -Wl,--wrap=lv_label_set_text_fmt \
  -Wl,--wrap=lv_dropdown_set_options \
  -Wl,--wrap=lv_roller_set_options \
  -Wl,--wrap=lv_textarea_set_placeholder_text \
  -Wl,--wrap=lv_checkbox_set_text \
  -Wl,--wrap=fopen -Wl,--wrap=stat -Wl,--wrap=mkdir -Wl,--wrap=opendir \
  -Wl,--wrap=remove -Wl,--wrap=unlink -Wl,--wrap=rename

APP_SRCS = \
  sim_host.c \
  $(MAIN)/main.c \
  $(MAIN)/sys/settings.c \
  $(MAIN)/sys/fsutil.c \
  $(MAIN)/sys/sdstore.c \
  $(MAIN)/sys/media.c \
  $(MAIN)/sys/ride_ble.c \
  $(MAIN)/sys/j2me_keys.c \
  $(MAIN)/sys/xfer_util.c \
  $(MAIN)/sys/tjpgd/pj_tjpgd.c \
  $(MAIN)/ui/kit.c \
  $(MAIN)/ui/miniplayer.c \
  $(MAIN)/ui/notify.c \
  $(MAIN)/ui/ctrlcenter.c \
  $(MAIN)/ui/alerts.c \
  $(MAIN)/ui/theme.c \
  $(MAIN)/ui/statusbar.c \
  $(MAIN)/ui/lockscreen.c \
  $(MAIN)/ui/musicfx.c \
  $(MAIN)/ui/lockviz.c \
  $(MAIN)/ui/lockweather.c \
  $(MAIN)/ui/home.c \
  $(MAIN)/ui/app_mgr.c \
  $(MAIN)/ui/idle.c \
  $(MAIN)/ui/screenshot.c \
  $(MAIN)/ui/i18n.c \
  $(MAIN)/ui/vi_ime.c \
  $(MAIN)/ui/touch_fx.c \
  $(MAIN)/ui/font_vi.c \
  $(MAIN)/apps/apps.c \
  $(MAIN)/apps/app_settings.c \
  $(MAIN)/apps/app_calc.c \
  $(MAIN)/apps/app_clock.c \
  $(MAIN)/apps/app_weather.c \
  $(MAIN)/apps/app_notes.c \
  $(MAIN)/apps/notes_store.c \
  $(MAIN)/apps/app_calendar.c \
  $(MAIN)/apps/app_flashlight.c \
  $(MAIN)/apps/app_system.c \
  $(MAIN)/apps/reminders_model.c \
  $(MAIN)/apps/app_reminders.c \
  $(MAIN)/apps/sketch_store.c \
  $(MAIN)/apps/app_sketch.c \
  $(MAIN)/apps/units.c \
  $(MAIN)/apps/app_converter.c \
  $(MAIN)/apps/app_currency.c \
  $(MAIN)/apps/game2048.c \
  $(MAIN)/apps/snake.c \
  $(MAIN)/apps/tictactoe.c \
  $(MAIN)/apps/app_2048.c \
  $(MAIN)/apps/app_snake.c \
  $(MAIN)/apps/app_tictactoe.c \
  $(MAIN)/apps/game_host.c \
  $(MAIN)/apps/games/arcade.c \
  $(MAIN)/apps/games/brick.c \
  $(MAIN)/apps/games/game_brick.c \
  $(MAIN)/apps/games/game_list.c \
  $(MAIN)/apps/games/mines.c \
  $(MAIN)/apps/games/connect4.c \
  $(MAIN)/apps/games/memory.c \
  $(MAIN)/apps/games/game_mines.c \
  $(MAIN)/apps/games/game_c4.c \
  $(MAIN)/apps/games/game_memory.c \
  $(MAIN)/apps/games/flyer.c \
  $(MAIN)/apps/games/runner.c \
  $(MAIN)/apps/games/paddle.c \
  $(MAIN)/apps/games/star.c \
  $(MAIN)/apps/games/game_flyer.c \
  $(MAIN)/apps/games/game_runner.c \
  $(MAIN)/apps/games/game_paddle.c \
  $(MAIN)/apps/games/game_star.c \
  $(MAIN)/apps/app_games.c \
  $(MAIN)/apps/app_j2me.c \
  $(MAIN)/apps/app_files.c \
  $(MAIN)/apps/app_music.c \
  $(MAIN)/apps/music_viz.c \
  $(MAIN)/apps/photo_util.c \
  $(MAIN)/apps/photo_dec.c \
  $(MAIN)/apps/photo_wall.c \
  $(MAIN)/apps/app_photos.c \
  $(MAIN)/apps/app_youtube.c \
  $(MAIN)/apps/yt_player.c \
  $(MAIN)/apps/yt_stream.c \
  $(MAIN)/apps/assistant_ui.c \
  $(MAIN)/apps/assistant_icon.c \
  $(MAIN)/apps/app_assistant.c \
  $(MAIN)/apps/app_map.c \
  $(MAIN)/apps/app_cleaner.c

OBJS = $(patsubst %.c,build/app/%.o,$(subst ../main/,main/,$(APP_SRCS)))

all: build/spm_sim

build/app/sim_host.o: sim_host.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

build/app/main/%.o: ../main/%.c
	@mkdir -p $(dir $@)
	@$(CC) $(CFLAGS) -c $< -o $@

build/spm_sim: $(OBJS) build/liblvgl.a
	$(CC) $(OBJS) build/liblvgl.a -o $@ $(LDFLAGS)
	@echo "=== BUILT build/spm_sim ==="
