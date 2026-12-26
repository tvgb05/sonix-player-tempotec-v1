#include "nctflowpage.h"

#include "lvgl/lvgl.h"

#include "src/gui/fonts/fonts.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/keyboard.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/shell/toast.h"
#include "src/system/audio/audio.h"
#include "src/system/core/lang.h"
#include "src/system/core/utils.h"
#include "src/system/device/system.h"
#include "src/system/playback/device_state.h"
#include "src/system/playback/playlist.h"
#include "src/system/streaming/nctflow_online.h"
#include "src/system/streaming/nctteststream.h"
#include "src/system/streaming/streamturn.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

lv_obj_t *nctflow_screen;

static gui_config_t *config;
static lv_obj_t *account_screen;
static lv_obj_t *edit_screen;
static lv_obj_t *edit_title;
static lv_obj_t *edit_field;
static keyboard_t *keyboard;

static lv_obj_t *list;
static lv_obj_t *acct_value;
static lv_obj_t *mode_pills[2];
static lv_obj_t *quality_pills[3];
static lv_obj_t *status_label;
static lv_obj_t *rows[NCTTEST_TRACK_COUNT];

static lv_obj_t *phone_value;
static lv_obj_t *password_value;
static lv_obj_t *phone_row;
static lv_obj_t *password_row;
static lv_obj_t *signin_row;
static lv_obj_t *verify_row;
static lv_obj_t *account_note;

static lv_timer_t *poll_timer;
static nctflow_list_t displayed;
static bool online_mode;
static int editing;
static char draft_phone[NCTFLOW_PHONE_MAX];
static char draft_password[NCTFLOW_PASSWORD_MAX];
static bool has_draft_password;

// Async mailbox mirroring subsonicpage.c: LVGL stays strictly on GUI thread.
typedef enum { JOB_LOGIN = 0, JOB_VERIFY, JOB_LOGOUT } job_kind_t;
typedef struct {
	unsigned serial;
	job_kind_t kind;
	char phone[NCTFLOW_PHONE_MAX];
	char password[NCTFLOW_PASSWORD_MAX];
} job_t;

typedef struct {
	unsigned serial;
	job_kind_t kind;
	bool ok;
	char error[192];
} result_t;

static pthread_mutex_t job_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t job_ready = PTHREAD_COND_INITIALIZER;
static bool worker_started;
static bool have_job;
static bool busy;
static unsigned job_serial;
static job_t pending_job;
static result_t *mail;

static void clear_draft_password(void) {
	nctflow_secure_zero(draft_password, sizeof(draft_password));
	has_draft_password = false;
	if (edit_field && editing == 1) {
		lv_textarea_set_text(edit_field, "");
	}
}

static void *worker_main(void *arg) {
	(void)arg;
	thread_be_low_priority("nctflow API");
	for (;;) {
		pthread_mutex_lock(&job_lock);
		while (!have_job) {
			pthread_cond_wait(&job_ready, &job_lock);
		}
		job_t job = pending_job;
		nctflow_secure_zero(&pending_job, sizeof(pending_job));
		have_job = false;
		if (job.serial != job_serial) {
			nctflow_secure_zero(&job, sizeof(job));
			pthread_mutex_unlock(&job_lock);
			continue;
		}
		pthread_mutex_unlock(&job_lock);

		result_t *res = calloc(1, sizeof(*res));
		if (res) {
			res->serial = job.serial;
			res->kind = job.kind;
			if (job.kind == JOB_LOGIN) {
				res->ok = nctflow_online_login(job.phone, job.password, sizeof(job.password),
											   res->error, sizeof(res->error));
			} else if (job.kind == JOB_VERIFY) {
				res->ok = nctflow_online_verify_session(res->error, sizeof(res->error));
			} else {
				nctflow_online_logout(true);
				res->ok = true;
			}
		}
		nctflow_secure_zero(&job, sizeof(job));

		pthread_mutex_lock(&job_lock);
		free(mail);
		mail = res;
		pthread_mutex_unlock(&job_lock);
	}
	return NULL;
}

static bool submit_job(job_t *job) {
	if (busy) {
		nctflow_secure_zero(job, sizeof(*job));
		return false;
	}
	if (!worker_started) {
		pthread_t worker;
		pthread_attr_t attr;
		int err = pthread_attr_init(&attr);
		if (!err) {
			err = pthread_attr_setstacksize(&attr, 256 * 1024);
			if (!err) {
				err = pthread_create(&worker, &attr, worker_main, NULL);
			}
			pthread_attr_destroy(&attr);
		}
		if (err) {
			nctflow_secure_zero(job, sizeof(*job));
			toast_error("nctflow_err_network");
			return false;
		}
		pthread_detach(worker);
		worker_started = true;
	}
	pthread_mutex_lock(&job_lock);
	job->serial = ++job_serial;
	pending_job = *job;
	have_job = true;
	pthread_cond_signal(&job_ready);
	pthread_mutex_unlock(&job_lock);
	nctflow_secure_zero(job, sizeof(*job));
	busy = true;
	toast_busy("loading");
	return true;
}

static void invalidate_pending(void) {
	pthread_mutex_lock(&job_lock);
	job_serial++;
	have_job = false;
	nctflow_secure_zero(&pending_job, sizeof(pending_job));
	free(mail);
	mail = NULL;
	pthread_mutex_unlock(&job_lock);
	if (busy) {
		busy = false;
		toast_busy_end();
	}
}

static void track_row_cb(lv_event_t *e);

static void refresh_account_ui(void) {
	nctflow_account_status_t st;
	nctflow_online_status(&st);
	bool configured = nctflow_online_configured();
	const char *state_text = tr(nctflow_acct_state_key(st.state));
	const char *short_text = tr(nctflow_acct_short_key(st.state));
	if (acct_value) {
		if (st.display_name[0] && (st.state == NCTFLOW_ACCT_VIP_FOUNDER || st.state == NCTFLOW_ACCT_VIP_FLOW)) {
			lv_label_set_text(acct_value, st.display_name);
		} else {
			lv_label_set_text(acct_value, short_text);
		}
	}
	lv_opa_t auth_opa = configured ? LV_OPA_COVER : LV_OPA_50;
	if (phone_row) {
		lv_obj_set_style_opa(phone_row, auth_opa, 0);
	}
	if (password_row) {
		lv_obj_set_style_opa(password_row, auth_opa, 0);
	}
	if (signin_row) {
		lv_obj_set_style_opa(signin_row, auth_opa, 0);
	}
	if (verify_row) {
		lv_obj_set_style_opa(verify_row, auth_opa, 0);
	}
	if (phone_value) {
		lv_label_set_text(phone_value, draft_phone[0] ? draft_phone : tr("nctflow_not_set"));
	}
	if (password_value) {
		lv_label_set_text(password_value, has_draft_password ? "••••••" : tr("nctflow_not_set"));
	}
	if (account_note) {
		const char *store_key = st.store_mode == NCTFLOW_STORE_INTERNAL_0600
									? "nctflow_store_internal"
									: "nctflow_store_ram";
		char msg[512];
		if (st.error_key[0] && strcmp(st.error_key, nctflow_acct_state_key(st.state)) != 0) {
			snprintf(msg, sizeof(msg), "%s\n%s\n%s", state_text, tr(st.error_key), tr(store_key));
		} else {
			snprintf(msg, sizeof(msg), "%s\n%s", state_text, tr(store_key));
		}
		lv_label_set_text(account_note, msg);
	}
}

static void refresh_pills(void) {
	settingsrow_pill_active(mode_pills[0], online_mode);
	settingsrow_pill_active(mode_pills[1], !online_mode);
	nctflow_quality_t q = nctflow_online_quality();
	for (int i = 0; i < 3; i++) {
		settingsrow_pill_active(quality_pills[i], (int)q == i);
	}
}

static void refresh_config_status(void) {
	refresh_account_ui();
	refresh_pills();
	if (!status_label) {
		return;
	}
	nctteststream_set_card_root(storage_sd_root());
	char error[192] = "";
	ncttest_cfg_status_t st = nctteststream_list(&displayed, error, sizeof(error));
	for (int i = 0; i < NCTTEST_TRACK_COUNT; i++) {
		if (i >= displayed.count) {
			if (rows[i]) {
				lv_obj_set_hidden(rows[i], true);
			}
			continue;
		}
		const nctflow_track_t *track = &displayed.tracks[i];
		if (!rows[i]) {
			rows[i] = settingsrow_add(list, "", NULL, track_row_cb, (void *)(intptr_t)i);
			settingsrow_add_icon(rows[i], &icon_music_note, THEME_SEMANTIC_CYAN);
			settingsrow_name_lines(rows[i], 2);
		}
		lv_obj_set_hidden(rows[i], false);
		lv_obj_t *label = settingsrow_name_label(rows[i]);
		if (track->key[0]) {
			if (online_mode) {
				lv_label_set_text_fmt(label, "%s\n%s", track->title, track->artist);
			} else {
				lv_label_set_text_fmt(label, "%s · %s\n%s", track->flac ? "FLAC" : "MP3", track->title, track->artist);
			}
		} else {
			lv_label_set_text(label, tr(track->flac ? "nctflow_track_flac" : "nctflow_track_mp3"));
		}
	}
	if (online_mode) {
		nctflow_account_status_t ast;
		nctflow_online_status(&ast);
		if (ast.state == NCTFLOW_ACCT_VIP_FOUNDER || ast.state == NCTFLOW_ACCT_VIP_FLOW) {
			lv_label_set_text(status_label, tr(nctflow_acct_state_key(ast.state)));
		} else {
			lv_label_set_text(status_label, tr(ast.error_key[0] ? ast.error_key : nctflow_acct_state_key(ast.state)));
		}
		lv_obj_set_hidden(status_label, false);
	} else if (st == NCTTEST_CFG_OK) {
		lv_label_set_text(status_label, tr("nctflow_test_note"));
		lv_obj_set_hidden(status_label, false);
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

static void mode_cb(lv_event_t *e) {
	online_mode = (int)(intptr_t)lv_event_get_user_data(e) == 1;
	refresh_config_status();
}

static void quality_cb(lv_event_t *e) {
	nctflow_quality_t q = (nctflow_quality_t)(intptr_t)lv_event_get_user_data(e);
	nctflow_online_set_quality(q);
	refresh_pills();
}

static void open_account_cb(lv_event_t *e) {
	(void)e;
	if (switcher_back_drag_active()) {
		return;
	}
	refresh_account_ui();
	switch_screen(account_screen);
}

static void edit_cb(lv_event_t *e) {
	if (busy || switcher_back_drag_active()) {
		return;
	}
	if (!nctflow_online_configured()) {
		toast_error("nctflow_service_unavailable");
		return;
	}
	editing = (int)(intptr_t)lv_event_get_user_data(e);
	bool is_pw = (editing == 1);
	lv_label_set_text(edit_title, tr(is_pw ? "password" : "nctflow_phone"));
	lv_textarea_set_max_length(edit_field, is_pw ? NCTFLOW_PASSWORD_MAX - 1 : NCTFLOW_PHONE_MAX - 1);
	lv_textarea_set_password_mode(edit_field, is_pw);
	if (is_pw) {
		keyboard_style_password(edit_field, 0);
		lv_textarea_set_text(edit_field, "");
	} else {
		keyboard_refresh_password(edit_field);
		lv_textarea_set_text(edit_field, draft_phone);
	}
	lv_textarea_set_placeholder_text(edit_field, is_pw ? tr("password") : "09xxxxxxxx");
	keyboard_reset(keyboard);
	keyboard_set_visible(keyboard, true);
	switch_screen(edit_screen);
}

static void accept_edit_cb(lv_event_t *e) {
	(void)e;
	const char *text = lv_textarea_get_text(edit_field);
	if (editing == 1) {
		if (strlen(text) >= sizeof(draft_password)) {
			lv_textarea_set_text(edit_field, "");
			toast_error("nctflow_err_bad_credentials");
			return;
		}
		nctflow_secure_zero(draft_password, sizeof(draft_password));
		snprintf(draft_password, sizeof(draft_password), "%s", text);
		has_draft_password = draft_password[0] != '\0';
	} else {
		if (strlen(text) >= sizeof(draft_phone)) {
			toast_error("nctflow_err_bad_phone");
			return;
		}
		snprintf(draft_phone, sizeof(draft_phone), "%s", text);
	}
	lv_textarea_set_text(edit_field, "");
	refresh_account_ui();
	switch_screen_return_to(account_screen);
}

static void edit_left_cb(lv_event_t *e) {
	(void)e;
	lv_textarea_set_text(edit_field, "");
}

static void account_left_cb(lv_event_t *e) {
	(void)e;
	clear_draft_password();
}

static void signin_cb(lv_event_t *e) {
	(void)e;
	if (busy || switcher_back_drag_active()) {
		return;
	}
	if (!nctflow_online_configured()) {
		clear_draft_password();
		refresh_account_ui();
		toast_error("nctflow_service_unavailable");
		return;
	}
	job_t job;
	memset(&job, 0, sizeof(job));
	job.kind = JOB_LOGIN;
	snprintf(job.phone, sizeof(job.phone), "%s", draft_phone);
	snprintf(job.password, sizeof(job.password), "%s", draft_password);
	// Always clear password buffer immediately on submit.
	clear_draft_password();
	refresh_account_ui();
	submit_job(&job);
}

static void verify_cb(lv_event_t *e) {
	(void)e;
	if (busy || switcher_back_drag_active()) {
		return;
	}
	if (!nctflow_online_configured()) {
		toast_error("nctflow_service_unavailable");
		return;
	}
	job_t job;
	memset(&job, 0, sizeof(job));
	job.kind = JOB_VERIFY;
	submit_job(&job);
}

static void signout_cb(lv_event_t *e) {
	(void)e;
	if (switcher_back_drag_active()) {
		return;
	}
	clear_draft_password();
	invalidate_pending();
	char current[512];
	audio_get_current_file(current, sizeof(current));
	if (nctteststream_owns(current)) {
		audio_stop();
	}
	nctteststream_cancel();
	job_t job;
	memset(&job, 0, sizeof(job));
	job.kind = JOB_LOGOUT;
	submit_job(&job);
}

static void track_row_cb(lv_event_t *e) {
	if (switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}
	int index = (int)(intptr_t)lv_event_get_user_data(e);
	if (index < 0 || index >= displayed.count) {
		return;
	}
	nctteststream_set_card_root(storage_sd_root());
	char paths[NCTTEST_TRACK_COUNT][96];
	const char *pointers[NCTTEST_TRACK_COUNT];
	int count = 0;
	int selected = 0;
	char error[192] = "";
	bool ok = online_mode
				  ? nctteststream_queue_online(index, &displayed, paths, pointers, &count, &selected, error, sizeof(error))
				  : nctteststream_queue(index, &displayed, paths, pointers, &count, &selected, error, sizeof(error));
	if (!ok) {
		refresh_config_status();
		toast_error(error[0] ? error : (online_mode ? "nctflow_service_unavailable" : "nctflow_config_missing"));
		return;
	}
	streamturn_abandon_all();
	device_state_play_list(pointers, count, selected);
	player_refresh_now_playing();
	player_sheet_open(true);
}

static void poll_cb(lv_timer_t *timer) {
	(void)timer;
	pthread_mutex_lock(&job_lock);
	result_t *res = mail;
	mail = NULL;
	unsigned latest = job_serial;
	pthread_mutex_unlock(&job_lock);

	if (res) {
		if (res->serial == latest) {
			busy = false;
			toast_busy_end();
			if (!res->ok && res->error[0]) {
				toast_error(res->error);
			}
			refresh_config_status();
		}
		free(res);
	}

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

static void resume_online_async(void *user) {
	char *finalized = user;
	if (!finalized) {
		return;
	}
	if (nctteststream_ready_current(finalized)) {
		unsigned fgen = 0;
		int fidx = -1;
		char fext[16] = "";
		char cur[512] = "";
		if (sscanf(finalized, "ncttest://%u/%d.%15s", &fgen, &fidx, fext) == 3 &&
			playlist_current_path(cur, sizeof(cur)) && nctteststream_owns(cur)) {
			unsigned cgen = 0;
			int cidx = -1;
			char cext[16] = "";
			if (sscanf(cur, "ncttest://%u/%d.%15s", &cgen, &cidx, cext) == 3 &&
				cgen == fgen && cidx == fidx) {
				int qidx = playlist_current_index();
				if (qidx >= 0) {
					device_state_play_queue_index(qidx);
					player_refresh_now_playing();
				}
			}
		}
	}
	free(finalized);
}

static void online_ready_cb(const char *finalized_path, void *user) {
	(void)user;
	if (!finalized_path || !finalized_path[0]) {
		return;
	}
	char *copy = strdup(finalized_path);
	if (!copy) {
		return;
	}
	if (!gui_post(resume_online_async, copy)) {
		free(copy);
	}
}

static void constrain_row_value(lv_obj_t *label) {
	if (!label) {
		return;
	}
	lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
	lv_obj_set_style_max_width(label, lv_pct(48), 0);
	lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_RIGHT, 0);
}

static void build_account_screens(gui_config_t *cfg) {
	account_screen = lv_obj_create(NULL);
	lv_obj_add_style(account_screen, &theme_style_screen, 0);
	lv_obj_add_event_cb(account_screen, account_left_cb, LV_EVENT_SCREEN_UNLOADED, NULL);
	switcher_attach_back_gesture(account_screen);

	lv_obj_t *ac = settingsrow_page(account_screen, cfg, "nctflow_account");
	phone_row = settingsrow_add(ac, "nctflow_phone", &phone_value, edit_cb, (void *)(intptr_t)0);
	constrain_row_value(phone_value);
	password_row = settingsrow_add(ac, "password", &password_value, edit_cb, (void *)(intptr_t)1);
	constrain_row_value(password_value);
	signin_row = settingsrow_action(ac, "nctflow_sign_in", signin_cb, NULL);
	settingsrow_add_icon(signin_row, &icon_check, THEME_SEMANTIC_GREEN);
	verify_row = settingsrow_action(ac, "nctflow_verify_session", verify_cb, NULL);
	lv_obj_t *row = settingsrow_action(ac, "nctflow_sign_out", signout_cb, NULL);
	settingsrow_add_icon(row, &icon_log_out, THEME_SEMANTIC_RED);
	account_note = add_note_label(ac, "");
	player_sheet_attach_drag(ac, true);

	edit_screen = lv_obj_create(NULL);
	lv_obj_add_style(edit_screen, &theme_style_screen, 0);
	lv_obj_add_event_cb(edit_screen, edit_left_cb, LV_EVENT_SCREEN_UNLOADED, NULL);
	switcher_attach_back_gesture(edit_screen);

	edit_title = settingsrow_title(edit_screen, cfg, "nctflow_phone");
	edit_field = lv_textarea_create(edit_screen);
	lv_textarea_set_one_line(edit_field, true);
	lv_obj_add_style(edit_field, &theme_style_card, 0);
	lv_obj_set_style_text_font(edit_field, &font_ui_24, 0);
	lv_obj_set_style_pad_all(edit_field, 8, 0);
	lv_obj_set_size(edit_field, cfg->screen_width - 2 * cfg->padding, cfg->screen_width < 320 ? 44 : 64);
	lv_obj_align(edit_field, LV_ALIGN_TOP_LEFT, cfg->padding, settingsrow_content_top(cfg));
	keyboard_style_caret(edit_field);
	keyboard = keyboard_create(edit_screen, cfg->screen_width, cfg->screen_width < 320 ? 144 : 316,
							   edit_field, NULL, "ok", accept_edit_cb, NULL);
}

void nctflowpage_init(gui_config_t *cfg) {
	config = cfg;
	nctteststream_set_card_root(storage_sd_root());
	nctteststream_set_ready_cb(online_ready_cb, NULL);
	nctflow_online_init();
	device_state_add_prepare_cb(nctteststream_prepare);
	streamturn_register_abandon(nctteststream_cancel);

	nctflow_screen = lv_obj_create(NULL);
	lv_obj_add_style(nctflow_screen, &theme_style_screen, 0);
	lv_obj_add_event_cb(nctflow_screen, screen_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);

	list = settingsrow_page(nctflow_screen, cfg, "nctflow");
	settingsrow_add(list, "nctflow_account", &acct_value, open_account_cb, NULL);
	constrain_row_value(acct_value);

	lv_obj_t *mp;
	settingsrow_pills(list, "nctflow_mode", &mp);
	mode_pills[0] = settingsrow_pill(mp, "nctflow_mode_online", 1, mode_cb);
	mode_pills[1] = settingsrow_pill(mp, "nctflow_mode_test", 0, mode_cb);

	lv_obj_t *qp;
	settingsrow_pills(list, "nctflow_quality", &qp);
	quality_pills[0] = settingsrow_pill(qp, "nctflow_q_mp3_320", NCTFLOW_QUALITY_MP3_320, quality_cb);
	quality_pills[1] = settingsrow_pill(qp, "nctflow_q_flac_only", NCTFLOW_QUALITY_FLAC_ONLY, quality_cb);
	quality_pills[2] = settingsrow_pill(qp, "nctflow_q_prefer_flac", NCTFLOW_QUALITY_PREFER_FLAC_320, quality_cb);

	status_label = add_note_label(list, "");
	build_account_screens(cfg);
	refresh_config_status();

	if (!poll_timer) {
		poll_timer = lv_timer_create(poll_cb, 500, NULL);
	}
	player_sheet_attach_drag(list, true);
	switcher_attach_back_gesture(nctflow_screen);
}
