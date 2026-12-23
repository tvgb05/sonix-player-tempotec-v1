#include "nctflowpage.h"

#include "lvgl/lvgl.h"

#include "src/gui/fonts/fonts.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/shell/toast.h"
#include "src/system/core/lang.h"
#include "src/system/device/system.h"
#include "src/system/playback/device_state.h"
#include "src/system/streaming/nctteststream.h"
#include "src/system/streaming/streamturn.h"

#include <stdio.h>
#include <string.h>

lv_obj_t *nctflow_screen;

static lv_obj_t *status_label;
static lv_timer_t *poll_timer;

static void refresh_config_status(void) {
	if (!status_label) {
		return;
	}
	nctteststream_set_card_root(storage_sd_root());
	char mp3_url[NCTTEST_URL_MAX];
	char flac_url[NCTTEST_URL_MAX];
	char error[192] = "";
	ncttest_cfg_status_t st = nctteststream_load_urls(mp3_url, sizeof(mp3_url), flac_url, sizeof(flac_url),
													  error, sizeof(error));
	memset(mp3_url, 0, sizeof(mp3_url));
	memset(flac_url, 0, sizeof(flac_url));
	if (st == NCTTEST_CFG_OK) {
		lv_label_set_text(status_label, "");
		lv_obj_set_hidden(status_label, true);
	} else {
		char msg[512];
		snprintf(msg, sizeof(msg), "%s\n%s",
				 tr(error[0] ? error : "nctflow_config_missing"),
				 tr("nctflow_config_hint"));
		lv_label_set_text(status_label, msg);
		lv_obj_set_hidden(status_label, false);
	}
}

static void screen_loaded_cb(lv_event_t *e) {
	(void)e;
	refresh_config_status();
}

static void track_row_cb(lv_event_t *e) {
	if (switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}
	int index = (int)(intptr_t)lv_event_get_user_data(e);
	if (index < 0 || index >= NCTTEST_TRACK_COUNT) {
		return;
	}
	nctteststream_set_card_root(storage_sd_root());
	char paths[NCTTEST_TRACK_COUNT][96];
	const char *pointers[NCTTEST_TRACK_COUNT];
	int count = 0;
	int selected = 0;
	char error[192] = "";
	if (!nctteststream_queue(index, paths, pointers, &count, &selected, error, sizeof(error))) {
		refresh_config_status();
		toast_error(error[0] ? error : "nctflow_config_missing");
		return;
	}
	streamturn_abandon_all();
	device_state_play_list(pointers, count, selected);
	player_refresh_now_playing();
	player_sheet_open(true);
}

static void poll_cb(lv_timer_t *timer) {
	(void)timer;
	char error[192];
	if (nctteststream_take_error(error, sizeof(error))) {
		toast_error(error);
	}
}

static lv_obj_t *add_note_label(lv_obj_t *parent, const char *text) {
	lv_obj_t *note = lv_label_create(parent);
	lv_obj_add_style(note, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(note, &font_ui_18, 0);
	lv_obj_set_width(note, lv_pct(100));
	lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
	lv_obj_set_style_pad_left(note, 6, 0);
	lv_obj_set_style_pad_right(note, 6, 0);
	lv_obj_set_style_pad_top(note, 6, 0);
	lv_obj_set_style_pad_bottom(note, 6, 0);
	lv_label_set_text(note, text);
	return note;
}

void nctflowpage_init(gui_config_t *cfg) {
	nctteststream_set_card_root(storage_sd_root());
	device_state_add_prepare_cb(nctteststream_prepare);
	streamturn_register_abandon(nctteststream_cancel);

	nctflow_screen = lv_obj_create(NULL);
	lv_obj_add_style(nctflow_screen, &theme_style_screen, 0);
	lv_obj_add_event_cb(nctflow_screen, screen_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);

	lv_obj_t *list = settingsrow_page(nctflow_screen, cfg, "nctflow_test_playback");
	add_note_label(list, tr("nctflow_test_note"));

	lv_obj_t *mp3_row = settingsrow_add(list, "nctflow_track_mp3", NULL, track_row_cb, (void *)(intptr_t)0);
	settingsrow_add_icon(mp3_row, &icon_music_note, THEME_SEMANTIC_CYAN);

	lv_obj_t *flac_row = settingsrow_add(list, "nctflow_track_flac", NULL, track_row_cb, (void *)(intptr_t)1);
	settingsrow_add_icon(flac_row, &icon_music_note, THEME_SEMANTIC_GREEN);

	status_label = add_note_label(list, "");
	refresh_config_status();

	if (!poll_timer) {
		poll_timer = lv_timer_create(poll_cb, 500, NULL);
	}
	player_sheet_attach_drag(list, true);
	switcher_attach_back_gesture(nctflow_screen);
}
