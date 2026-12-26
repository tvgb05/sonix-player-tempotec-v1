// Integration test for V1-NCT-FLOW-03:
// Real addons.c, config.c, playlist.c, json.c, http.c, tls.c, streambridge.c,
// nctflow_online.c, nctteststream.c, subsonicstream.c, and real decode.c (dr_mp3 + dr_flac).
#include "src/system/addons/addons.h"
#include "src/system/core/config.h"
#include "src/system/decode/decode.h"
#include "src/system/net/tls.h"
#include "src/system/playback/playlist.h"
#include "src/system/streaming/nctflow_online.h"
#include "src/system/streaming/nctteststream.h"
#include "src/system/streaming/streambridge.h"
#include "src/system/streaming/subsonicstream.h"

#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef NCTTEST_STUB_EXTRA_CODECS
#include "src/system/decode/opusdec.h"
#include "src/system/decode/wavpackdec.h"
opusdec_t *opusdec_open(const char *p) { (void)p; return NULL; }
opusdec_t *opusdec_open_stream(void *u, int (*cb)(void *, unsigned char *, int)) { (void)u; (void)cb; return NULL; }
void opusdec_close(opusdec_t *d) { (void)d; }
int opusdec_channels(const opusdec_t *d) { (void)d; return 0; }
int opusdec_sample_rate(const opusdec_t *d) { (void)d; return 0; }
uint64_t opusdec_total_frames(const opusdec_t *d) { (void)d; return 0; }
bool opusdec_seek(opusdec_t *d, uint64_t f) { (void)d; (void)f; return false; }
uint64_t opusdec_read_s16(opusdec_t *d, uint64_t n, short *b) { (void)d; (void)n; (void)b; return 0; }
wavpackdec_t *wavpackdec_open(const char *p) { (void)p; return NULL; }
void wavpackdec_close(wavpackdec_t *d) { (void)d; }
int wavpackdec_channels(const wavpackdec_t *d) { (void)d; return 0; }
int wavpackdec_sample_rate(const wavpackdec_t *d) { (void)d; return 0; }
int wavpackdec_bits(const wavpackdec_t *d) { (void)d; return 0; }
uint64_t wavpackdec_total_frames(const wavpackdec_t *d) { (void)d; return 0; }
bool wavpackdec_seek(wavpackdec_t *d, uint64_t f) { (void)d; (void)f; return false; }
uint64_t wavpackdec_read_s16(wavpackdec_t *d, uint64_t n, short *b) { (void)d; (void)n; (void)b; return 0; }
uint64_t wavpackdec_read_s32(wavpackdec_t *d, uint64_t n, int32_t *b) { (void)d; (void)n; (void)b; return 0; }
#endif

static char http_base[256];
static char https_self[256];
static char https_wrong[256];
static char https_expired[256];
static char work_dir[512];
static char sd_dir[560];
static char internal_dir[560];
static char media_dir[512];
static uint64_t expected_mp3_frames;
static uint64_t expected_flac_frames;

static _Atomic bool abort_flag;
static bool should_abort(void) { return atomic_load(&abort_flag); }

static double now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static void write_cfg(const char *mp3_url, const char *flac_url) {
	char p[700];
	snprintf(p, sizeof(p), "%s/%s", work_dir, NCTTEST_CONFIG_FILENAME);
	FILE *f = fopen(p, "w");
	assert(f);
	fprintf(f, "[nct_test]\nmp3_url = %s\nflac_url = %s\n", mp3_url, flac_url);
	fclose(f);
}

static void remove_cfg(void) {
	char p[700];
	snprintf(p, sizeof(p), "%s/%s", work_dir, NCTTEST_CONFIG_FILENAME);
	unlink(p);
}

static void http_control(const char *query) {
	char url[512];
	snprintf(url, sizeof(url), "%s/%s", http_base, query);
	streambridge_t *sb = streambridge_create(4096);
	assert(sb);
	assert(streambridge_start(sb, url, false));
	char buf[64];
	assert(streambridge_prime(sb));
	(void)streambridge_read(sb, buf, sizeof(buf) - 1);
	streambridge_destroy(sb);
}

static void mark_server(const char *key) {
	char q[160];
	snprintf(q, sizeof(q), "__mark?key=%s", key);
	http_control(q);
}

static void set_mock_mode(const char *api_mode, const char *verify_mode, bool reset_counts) {
	char q[256];
	snprintf(q, sizeof(q), "__set?api_mode=%s&verify_mode=%s&reset_counts=%d",
			 api_mode, verify_mode, reset_counts ? 1 : 0);
	http_control(q);
}

static void read_server_stats(const char *key, uint64_t *bytes_out, double *first_byte_ms_out,
							  double *eof_ms_out, bool wait_eof) {
	char url[512];
	if (wait_eof) {
		snprintf(url, sizeof(url), "%s/__stats?key=%s&wait_eof=1&timeout_ms=2000", http_base, key);
	} else {
		snprintf(url, sizeof(url), "%s/__stats?key=%s", http_base, key);
	}
	streambridge_t *sb = streambridge_create(65536);
	assert(sb);
	assert(streambridge_start(sb, url, false));
	char buf[256];
	memset(buf, 0, sizeof(buf));
	assert(streambridge_prime(sb));
	size_t n = streambridge_read(sb, buf, sizeof(buf) - 1);
	buf[n] = '\0';
	streambridge_destroy(sb);
	unsigned long long b = 0;
	double fb = -1.0;
	double e = -1.0;
	if (sscanf(buf, "%llu %lf %lf", &b, &fb, &e) >= 1) {
		if (bytes_out) *bytes_out = (uint64_t)b;
		if (first_byte_ms_out) *first_byte_ms_out = fb;
		if (eof_ms_out) *eof_ms_out = e;
	}
}

static double zero_cross_hz(const short *pcm, size_t frames, int rate) {
	size_t zc = 0;
	for (size_t i = 1; i < frames; i++) {
		int a = pcm[(i - 1) * 2];
		int b = pcm[i * 2];
		if ((a < 0 && b >= 0) || (a >= 0 && b < 0)) {
			zc++;
		}
	}
	return (zc * 0.5 * (double)rate) / (double)(frames > 0 ? frames : 1);
}

static bool file_contains(const char *path, const char *needle) {
	FILE *f = fopen(path, "rb");
	if (!f) return false;
	char buf[4096];
	size_t n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	buf[n] = '\0';
	return strstr(buf, needle) != NULL;
}

static bool all_zero(const char *buf, size_t len) {
	for (size_t i = 0; i < len; i++) {
		if (buf[i] != 0) return false;
	}
	return true;
}

static void setup_internal_dir(void) {
	snprintf(sd_dir, sizeof(sd_dir), "%s/sd_card", work_dir);
	snprintf(internal_dir, sizeof(internal_dir), "%s/internal_data", work_dir);
	(void)mkdir(sd_dir, 0700);
	(void)mkdir(internal_dir, 0700);
	char ini[700];
	snprintf(ini, sizeof(ini), "%s/device_config.ini", internal_dir);
	(void)config_init(ini);
}

// ============================================================================
// Group 1-4: V1-NCT-FLOW-03 Online Auth, Session, Selection & Playback Tests
// ============================================================================

typedef struct {
	char phone[32];
	char password[64];
	bool ok;
	char err[192];
} login_arg_t;

static void *login_thread(void *arg) {
	login_arg_t *a = arg;
	a->ok = nctflow_online_login(a->phone, a->password, sizeof(a->password), a->err, sizeof(a->err));
	return NULL;
}

static void test_v3_group1_login(void) {
	nctflow_online_reset_for_test();
	nctteststream_set_card_root(sd_dir);

	// Production default MUST report unavailable (no fake login, no TSV fallback).
	nctflow_online_init();
	nctflow_account_status_t st;
	nctflow_online_status(&st);
	assert(st.state == NCTFLOW_ACCT_UNAVAILABLE);
	assert(!nctflow_online_configured());

	char pw[64] = "SuperSecret!123";
	char err[192] = "";
	assert(!nctflow_online_login("0912345678", pw, sizeof(pw), err, sizeof(err)));
	assert(strcmp(err, "nctflow_service_unavailable") == 0);
	assert(all_zero(pw, sizeof(pw))); // scrubbed even when unavailable!

	nctflow_list_t flist;
	memset(&flist, 0, sizeof(flist));
	flist.count = 1;
	strcpy(flist.tracks[0].key, "KeyMixedA");
	strcpy(flist.tracks[0].title, "Mock A");
	strcpy(flist.tracks[0].artist, "Artist");
	char paths[NCTTEST_TRACK_COUNT][96];
	const char *ptrs[NCTTEST_TRACK_COUNT];
	int q = 0, sel = 0;
	assert(!nctteststream_queue_online(0, &flist, paths, ptrs, &q, &sel, err, sizeof(err)));
	assert(strcmp(err, "nctflow_service_unavailable") == 0);

	// Vietnam phone normalization.
	char norm[32];
	assert(nctflow_normalize_vn_phone("0912345678", norm, sizeof(norm)) && strcmp(norm, "84912345678") == 0);
	assert(nctflow_normalize_vn_phone(" +84 912-345-678 ", norm, sizeof(norm)) && strcmp(norm, "84912345678") == 0);
	assert(nctflow_normalize_vn_phone("84387654321", norm, sizeof(norm)) && strcmp(norm, "84387654321") == 0);
	assert(nctflow_normalize_vn_phone("0551234567", norm, sizeof(norm)) && strcmp(norm, "84551234567") == 0);
	assert(nctflow_normalize_vn_phone("0701234567", norm, sizeof(norm)) && strcmp(norm, "84701234567") == 0);
	assert(nctflow_normalize_vn_phone("0881234567", norm, sizeof(norm)) && strcmp(norm, "84881234567") == 0);
	const char *bad_phones[] = {
		"", "0112345678", "0212345678", "091234567", "09123456789",
		"user@example.com", "+1234567890", "++84912345678", "09123abc78", "+840912345678"
	};
	for (size_t i = 0; i < sizeof(bad_phones) / sizeof(bad_phones[0]); i++) {
		assert(!nctflow_normalize_vn_phone(bad_phones[i], norm, sizeof(norm)));
	}

	// Bind mock local API server (explicit test config; inactive in firmware).
	nctflow_test_config_t tcfg = {
		.api_base = http_base,
		.allowed_cdn_host = "127.0.0.1",
		.allow_http_loopback = true,
		.session_dir_override = internal_dir,
		.force_ram_only = false,
	};
	nctflow_online_set_test_config(&tcfg);
	nctflow_online_init();
	nctflow_online_status(&st);
	assert(st.state == NCTFLOW_ACCT_SIGNED_OUT);

	// Invalid phone & bad password scrubbing.
	strcpy(pw, "pw123");
	assert(!nctflow_online_login("not-a-phone", pw, sizeof(pw), err, sizeof(err)));
	assert(strcmp(err, "nctflow_err_bad_phone") == 0 && all_zero(pw, sizeof(pw)));

	set_mock_mode("bad_creds", "ok", true);
	strcpy(pw, "wrongpw");
	assert(!nctflow_online_login("0912345678", pw, sizeof(pw), err, sizeof(err)));
	assert(strcmp(err, "nctflow_err_bad_credentials") == 0 && all_zero(pw, sizeof(pw)));

	// OTP, Device limit (NO force logout!), Clock skew, transient 500.
	set_mock_mode("otp", "ok", false);
	strcpy(pw, "pw123");
	assert(!nctflow_online_login("0912345678", pw, sizeof(pw), err, sizeof(err)));
	nctflow_online_status(&st);
	assert(st.state == NCTFLOW_ACCT_OTP_REQUIRED && strcmp(err, "nctflow_err_otp_required") == 0);

	set_mock_mode("device_limit", "ok", false);
	strcpy(pw, "pw123");
	assert(!nctflow_online_login("0912345678", pw, sizeof(pw), err, sizeof(err)));
	nctflow_online_status(&st);
	assert(st.state == NCTFLOW_ACCT_DEVICE_LIMIT && strcmp(err, "nctflow_err_device_limit") == 0);

	set_mock_mode("clock_skew", "ok", false);
	strcpy(pw, "pw123");
	assert(!nctflow_online_login("0912345678", pw, sizeof(pw), err, sizeof(err)));
	nctflow_online_status(&st);
	assert(st.state == NCTFLOW_ACCT_CLOCK_SKEW && strcmp(err, "nctflow_err_clock_skew") == 0);

	set_mock_mode("login_500", "ok", false);
	strcpy(pw, "pw123");
	assert(!nctflow_online_login("0912345678", pw, sizeof(pw), err, sizeof(err)));
	nctflow_online_status(&st);
	assert(st.state == NCTFLOW_ACCT_TRANSIENT_ERROR && strcmp(err, "nctflow_err_network") == 0);

	// Generic VIP without Flow grant MUST be rejected as NO_ENTITLEMENT.
	set_mock_mode("generic_vip", "ok", false);
	strcpy(pw, "pw123");
	assert(!nctflow_online_login("0912345678", pw, sizeof(pw), err, sizeof(err)));
	nctflow_online_status(&st);
	assert(st.has_session && st.state == NCTFLOW_ACCT_NO_ENTITLEMENT && !nctflow_online_has_entitlement());
	nctflow_online_logout(false);

	// Flow VIP grant (not founder).
	set_mock_mode("flow_vip", "ok", false);
	strcpy(pw, "pw123");
	assert(nctflow_online_login("+84 912 345 678", pw, sizeof(pw), err, sizeof(err)));
	nctflow_online_status(&st);
	assert(st.state == NCTFLOW_ACCT_VIP_FLOW && !st.founder_verified && st.flow_vip_verified);
	nctflow_online_logout(false);

	// Founder VIP (explicit earlyUser + founderNo > 0).
	set_mock_mode("founder", "ok", false);
	strcpy(pw, "UniqueSecretPw_XYZ");
	assert(nctflow_online_login("0912345678", pw, sizeof(pw), err, sizeof(err)));
	assert(all_zero(pw, sizeof(pw)));
	nctflow_online_status(&st);
	assert(st.state == NCTFLOW_ACCT_VIP_FOUNDER && st.founder_verified && st.founder_no == 42);
	assert(st.store_mode == NCTFLOW_STORE_INTERNAL_0600);
	puts("PASS V3 Group 1: unavailable default, VN phone norm, password scrub, OTP/device-limit/clock-skew/500, generic-VIP reject, Flow VIP, Founder VIP");
}

static void test_v3_group2_session_lifecycle(void) {
	char sfile[700];
	snprintf(sfile, sizeof(sfile), "%s/%s", internal_dir, NCTFLOW_SESSION_FILENAME);
	struct stat sb;
	assert(stat(sfile, &sb) == 0);
	// Assert internal session file contains NO password, NO phone, NO media URL.
	assert(!file_contains(sfile, "UniqueSecretPw_XYZ"));
	assert(!file_contains(sfile, "0912345678"));
	assert(!file_contains(sfile, "84912345678"));
	assert(!file_contains(sfile, "http://"));
	assert(!file_contains(sfile, "https://"));

	// Simulate restart: loaded session MUST start as SESSION_UNVERIFIED.
	nctflow_online_init();
	nctflow_account_status_t st;
	nctflow_online_status(&st);
	assert(st.has_session && st.state == NCTFLOW_ACCT_SESSION_UNVERIFIED);

	// Transient 503 during verify MUST NOT log out existing session.
	char err[192] = "";
	set_mock_mode("founder", "transient_503", false);
	assert(!nctflow_online_verify_session(err, sizeof(err)));
	nctflow_online_status(&st);
	assert(st.has_session && strcmp(err, "nctflow_err_network") == 0);

	// Recovery verify succeeds.
	set_mock_mode("founder", "ok", false);
	assert(nctflow_online_verify_session(err, sizeof(err)));
	nctflow_online_status(&st);
	assert(st.state == NCTFLOW_ACCT_VIP_FOUNDER);

	// loggedOutElsewhere clears session & removes file.
	set_mock_mode("founder", "logged_out_elsewhere", false);
	assert(!nctflow_online_verify_session(err, sizeof(err)));
	nctflow_online_status(&st);
	assert(!st.has_session && st.state == NCTFLOW_ACCT_SESSION_REVOKED);
	assert(stat(sfile, &sb) != 0);

	// RAM-only fallback works without touching disk.
	nctflow_test_config_t ram_cfg = {
		.api_base = http_base,
		.allowed_cdn_host = "127.0.0.1",
		.allow_http_loopback = true,
		.session_dir_override = internal_dir,
		.force_ram_only = true,
	};
	nctflow_online_set_test_config(&ram_cfg);
	nctflow_online_init();
	set_mock_mode("founder", "ok", false);
	char pw[64] = "pw123";
	assert(nctflow_online_login("0912345678", pw, sizeof(pw), err, sizeof(err)));
	nctflow_online_status(&st);
	assert(st.store_mode == NCTFLOW_STORE_RAM_ONLY && stat(sfile, &sb) != 0);

	// Refuse microSD path as session store.
	nctflow_test_config_t sd_cfg = {
		.api_base = http_base,
		.allowed_cdn_host = "127.0.0.1",
		.allow_http_loopback = true,
		.session_dir_override = sd_dir,
		.force_ram_only = false,
	};
	nctflow_online_set_card_root(sd_dir);
	nctflow_online_set_test_config(&sd_cfg);
	nctflow_online_init();
	strcpy(pw, "pw123");
	assert(nctflow_online_login("0912345678", pw, sizeof(pw), err, sizeof(err)));
	char sd_sfile[700];
	snprintf(sd_sfile, sizeof(sd_sfile), "%s/%s", sd_dir, NCTFLOW_SESSION_FILENAME);
	assert(stat(sd_sfile, &sb) != 0);

	// Logout during slow in-flight login: stale login response MUST NOT restore session.
	nctflow_test_config_t tcfg = {
		.api_base = http_base,
		.allowed_cdn_host = "127.0.0.1",
		.allow_http_loopback = true,
		.session_dir_override = internal_dir,
		.force_ram_only = false,
	};
	nctflow_online_set_test_config(&tcfg);
	nctflow_online_logout(false);

	// Finding 1: Cross-origin 307/308 redirects on auth POST MUST be blocked before hop #2.
	set_mock_mode("redirect_307", "ok", false);
	strcpy(pw, "LeakGuardSecret307!");
	assert(!nctflow_online_login("0912345678", pw, sizeof(pw), err, sizeof(err)));
	assert(all_zero(pw, sizeof(pw)));
	set_mock_mode("redirect_308", "ok", false);
	strcpy(pw, "LeakGuardSecret308!");
	assert(!nctflow_online_login("0912345678", pw, sizeof(pw), err, sizeof(err)));
	assert(all_zero(pw, sizeof(pw)));

	// Finding 1: Auth TLS MUST stay strict even when global [network] tls_verify = relaxed.
	tls_set_verify_mode(TLS_VERIFY_RELAXED);
	nctflow_test_config_t strict_auth_cfg = {
		.api_base = https_self,
		.allowed_cdn_host = "127.0.0.1",
		.allow_http_loopback = false,
		.allow_relaxed_tls_for_test = false,
		.session_dir_override = internal_dir,
		.force_ram_only = true,
	};
	nctflow_online_set_test_config(&strict_auth_cfg);
	nctflow_online_init();
	strcpy(pw, "StrictTlsSecret!");
	assert(!nctflow_online_login("0912345678", pw, sizeof(pw), err, sizeof(err)));
	assert(all_zero(pw, sizeof(pw)));
	tls_set_verify_mode(TLS_VERIFY_STRICT);
	nctflow_online_set_test_config(&tcfg);

	// Finding 5: Persist account A, then simulate failed save on account switch -> old file MUST be unlinked.
	set_mock_mode("founder", "ok", false);
	strcpy(pw, "pw123");
	assert(nctflow_online_login("0912345678", pw, sizeof(pw), err, sizeof(err)));
	assert(stat(sfile, &sb) == 0);
	nctflow_test_config_t fail_save_cfg = tcfg;
	fail_save_cfg.fail_session_save = true;
	nctflow_online_set_test_config(&fail_save_cfg);
	set_mock_mode("flow_vip", "ok", false);
	strcpy(pw, "pw123");
	assert(nctflow_online_login("0912345678", pw, sizeof(pw), err, sizeof(err)));
	nctflow_online_status(&st);
	assert(st.store_mode == NCTFLOW_STORE_RAM_ONLY && stat(sfile, &sb) != 0);

	// Also verify switching into force_ram_only unlinks prior persisted file.
	nctflow_online_set_test_config(&tcfg);
	set_mock_mode("founder", "ok", false);
	strcpy(pw, "pw123");
	assert(nctflow_online_login("0912345678", pw, sizeof(pw), err, sizeof(err)));
	assert(stat(sfile, &sb) == 0);
	nctflow_online_set_test_config(&ram_cfg);
	set_mock_mode("flow_vip", "ok", false);
	strcpy(pw, "pw123");
	assert(nctflow_online_login("0912345678", pw, sizeof(pw), err, sizeof(err)));
	assert(stat(sfile, &sb) != 0);

	// Finding 5: Expired persisted session on init -> SESSION_EXPIRED + file removed (no auto-renew).
	nctflow_online_set_test_config(&tcfg);
	FILE *ef = fopen(sfile, "w");
	assert(ef);
	fprintf(ef, "{\"version\":1,\"token\":\"tok_exp\",\"displayName\":\"Old\",\"sessionExp\":1704067205}\n");
	fclose(ef);
	nctflow_online_init();
	nctflow_online_status(&st);
	assert(!st.has_session && st.state == NCTFLOW_ACCT_SESSION_EXPIRED);
	assert(stat(sfile, &sb) != 0);

	// Finding 5: Unsynced device clock (< 2024-01-01) -> CLOCK_SKEW without deleting persisted file.
	ef = fopen(sfile, "w");
	assert(ef);
	fprintf(ef, "{\"version\":1,\"token\":\"tok_future\",\"displayName\":\"ClockTest\",\"sessionExp\":%lld}\n",
			(long long)(time(NULL) + 86400));
	fclose(ef);
	nctflow_test_config_t bad_clock_cfg = tcfg;
	bad_clock_cfg.now_override = 1000;
	nctflow_online_set_test_config(&bad_clock_cfg);
	nctflow_online_init();
	nctflow_online_status(&st);
	assert(st.has_session && st.state == NCTFLOW_ACCT_CLOCK_SKEW);
	assert(stat(sfile, &sb) == 0);
	assert(!nctflow_online_verify_session(err, sizeof(err)) && strcmp(err, "nctflow_err_clock_skew") == 0);
	nctflow_online_set_test_config(&tcfg);
	unlink(sfile);

	// Finding 3: Tri-state entitlement verification (error / wrong-type / missing / contradict != No VIP).
	set_mock_mode("founder", "ok", false);
	strcpy(pw, "pw123");
	assert(nctflow_online_login("0912345678", pw, sizeof(pw), err, sizeof(err)));
	const char *unv_modes[] = {"early_500", "early_wrong_type", "grant_missing", "grant_contradict"};
	for (size_t i = 0; i < sizeof(unv_modes) / sizeof(unv_modes[0]); i++) {
		set_mock_mode("founder", unv_modes[i], false);
		assert(!nctflow_online_verify_session(err, sizeof(err)));
		nctflow_online_status(&st);
		assert(st.has_session && st.state == NCTFLOW_ACCT_ENTITLEMENT_UNVERIFIED);
		assert(st.state != NCTFLOW_ACCT_NO_ENTITLEMENT);
		assert(strcmp(err, "nctflow_entitlement_unverified") == 0);
	}

	// Verify short labels for all account states (Finding 6).
	assert(strcmp(nctflow_acct_short_key(NCTFLOW_ACCT_UNAVAILABLE), "nctflow_short_unavailable") == 0);
	assert(strcmp(nctflow_acct_short_key(NCTFLOW_ACCT_SESSION_EXPIRED), "nctflow_state_expired") == 0);
	assert(strcmp(nctflow_acct_short_key(NCTFLOW_ACCT_ENTITLEMENT_UNVERIFIED), "nctflow_short_unverified") == 0);
	assert(strcmp(nctflow_acct_short_key(NCTFLOW_ACCT_NO_ENTITLEMENT), "nctflow_short_no_vip") == 0);

	nctflow_online_logout(false);
	set_mock_mode("login_slow", "ok", false);
	login_arg_t arg = {.phone = "0912345678", .password = "pw123"};
	login_arg_t arg2 = {.phone = "0912345678", .password = "pw123"};
	pthread_t th, th2;
	assert(pthread_create(&th, NULL, login_thread, &arg) == 0);
	usleep(120 * 1000);
	// Second concurrent login must be deduplicated cleanly.
	assert(pthread_create(&th2, NULL, login_thread, &arg2) == 0);
	pthread_join(th2, NULL);
	assert(!arg2.ok && strcmp(arg2.err, "loading") == 0);
	// Logout while first login is still in flight.
	nctflow_online_logout(false);
	pthread_join(th, NULL);
	nctflow_online_status(&st);
	assert(!st.has_session && st.state != NCTFLOW_ACCT_VIP_FOUNDER);

	// Re-login cleanly as founder for Groups 3 & 4.
	set_mock_mode("founder", "ok", true);
	strcpy(pw, "pw123");
	assert(nctflow_online_login("0912345678", pw, sizeof(pw), err, sizeof(err)));
	puts("PASS V3.1 Group 2: auth 307/308 block, strict TLS auth under relaxed global, account-switch unlink, expiry/clock, tri-state entitlement, dedupe & logout race");
}

static void test_v3_group3_source_selection(void) {
	nctflow_resolved_source_t src;
	char err[192] = "";

	// Case-sensitive keys + quality policies.
	assert(nctflow_online_resolve_track("KeyMixedA", NCTFLOW_QUALITY_FLAC_ONLY, &src, err, sizeof(err)));
	assert(src.flac && src.full_track_verified && strstr(src.url, "/cdn/flac"));
	assert(strstr(src.extra_headers, "Authorization: Bearer tok_founder_001") != NULL);

	assert(nctflow_online_resolve_track("KeyMixedA", NCTFLOW_QUALITY_MP3_320, &src, err, sizeof(err)));
	assert(!src.flac && src.claimed_kbps == 320 && strstr(src.url, "/cdn/mp3?id=on_mp3_320"));

	assert(nctflow_online_resolve_track("KeyMixedA", NCTFLOW_QUALITY_PREFER_FLAC_320, &src, err, sizeof(err)));
	assert(src.flac);

	// Lowercase 'a' track has MP3 320 only (NO FLAC).
	assert(!nctflow_online_resolve_track("KeyMixeda", NCTFLOW_QUALITY_FLAC_ONLY, &src, err, sizeof(err)));
	assert(strcmp(err, "nctflow_quality_unavailable") == 0);
	assert(nctflow_online_resolve_track("KeyMixeda", NCTFLOW_QUALITY_PREFER_FLAC_320, &src, err, sizeof(err)));
	assert(!src.flac && src.claimed_kbps == 320 && strstr(src.url, "on_lower_a"));

	// NEVER downgrade to 128 kbps in ANY mode.
	assert(!nctflow_online_resolve_track("KeyOnly128", NCTFLOW_QUALITY_MP3_320, &src, err, sizeof(err)));
	assert(!nctflow_online_resolve_track("KeyOnly128", NCTFLOW_QUALITY_FLAC_ONLY, &src, err, sizeof(err)));
	assert(!nctflow_online_resolve_track("KeyOnly128", NCTFLOW_QUALITY_PREFER_FLAC_320, &src, err, sizeof(err)));
	assert(strcmp(err, "nctflow_quality_unavailable") == 0);

	// Stream vs download separation.
	assert(!nctflow_online_resolve_track("KeyDownloadOnly", NCTFLOW_QUALITY_PREFER_FLAC_320, &src, err, sizeof(err)));
	assert(strcmp(err, "nctflow_source_missing") == 0);

	// Preview/30s trial rejected even with isVip + SQ label.
	assert(!nctflow_online_resolve_track("KeyPreview30", NCTFLOW_QUALITY_PREFER_FLAC_320, &src, err, sizeof(err)));
	assert(strcmp(err, "nctflow_preview_only") == 0);
	assert(!nctflow_online_resolve_track("KeyPreviewFlag", NCTFLOW_QUALITY_PREFER_FLAC_320, &src, err, sizeof(err)));
	assert(strcmp(err, "nctflow_preview_only") == 0);

	// HLS manifest and DRM rejected cleanly.
	assert(!nctflow_online_resolve_track("KeyHLS", NCTFLOW_QUALITY_PREFER_FLAC_320, &src, err, sizeof(err)));
	assert(strcmp(err, "nctflow_manifest_unsupported") == 0);
	assert(!nctflow_online_resolve_track("KeyDRM", NCTFLOW_QUALITY_PREFER_FLAC_320, &src, err, sizeof(err)));
	assert(strcmp(err, "nctflow_drm_unsupported") == 0);

	// Overlong URL (> NCTFLOW_URL_MAX) rejected without truncation.
	assert(!nctflow_online_resolve_track("KeyOverlongUrl", NCTFLOW_QUALITY_PREFER_FLAC_320, &src, err, sizeof(err)));

	// Finding 3: Positive full-track verdict checks.
	assert(!nctflow_online_resolve_track("KeyMissingFullTrack", NCTFLOW_QUALITY_PREFER_FLAC_320, &src, err, sizeof(err)));
	assert(strcmp(err, "nctflow_entitlement_unverified") == 0);
	assert(!nctflow_online_resolve_track("KeyWrongTypeFullTrack", NCTFLOW_QUALITY_PREFER_FLAC_320, &src, err, sizeof(err)));
	assert(strcmp(err, "nctflow_entitlement_unverified") == 0);
	assert(!nctflow_online_resolve_track("KeyContradictFullTrack", NCTFLOW_QUALITY_PREFER_FLAC_320, &src, err, sizeof(err)));
	assert(strcmp(err, "nctflow_preview_only") == 0);
	assert(!nctflow_online_resolve_track("KeyDurationMismatch", NCTFLOW_QUALITY_PREFER_FLAC_320, &src, err, sizeof(err)));
	assert(strcmp(err, "nctflow_preview_only") == 0);
	assert(!nctflow_online_resolve_track("KeyDownloadOnlyFlag", NCTFLOW_QUALITY_PREFER_FLAC_320, &src, err, sizeof(err)));
	assert(strcmp(err, "nctflow_preview_only") == 0);

	// Finding 2: Unmeasured MP3 (measured_kbps == 0) MUST NOT pass as verified 320 kbps.
	nctflow_resolved_source_t fake_src;
	memset(&fake_src, 0, sizeof(fake_src));
	fake_src.flac = false;
	fake_src.claimed_kbps = 320;
	nctflow_audio_verify_t unm;
	assert(!nctflow_online_verify_audio_props(&fake_src, NCTFLOW_QUALITY_MP3_320, true, 0, 44100, 16, &unm, err, sizeof(err)));
	assert(strcmp(err, "nctflow_quality_mismatch") == 0 && !unm.verified_mp3_320);

	puts("PASS V3.1 Group 3: case-sensitive keys, quality policy (no 128), positive fullTrack verdicts, unmeasured MP3 reject, stream-vs-download, preview-30s, HLS/DRM, overlong URL");
}

static bool prepare_online_sync(char *path, size_t path_size, double *first_call_ms_out) {
	double t0 = now_ms();
	bool immediate = nctteststream_prepare(path, path_size);
	double dt = now_ms() - t0;
	if (first_call_ms_out) *first_call_ms_out = dt;
	assert(!immediate); // Finding 4: online prepare MUST defer off caller (LVGL) thread!
	assert(nctteststream_wait_prepare_for_test(5000));
	if (!nctteststream_ready_current(path)) {
		// On async failure or cancel, caller must not proceed; try checking finalized state.
	}
	return nctteststream_prepare(path, path_size);
}

static void play_online_slot(const char *key, nctflow_quality_t quality, bool expect_flac,
							 nctflow_audio_verify_t *v_out, bool expect_open_ok) {
	nctflow_online_set_quality(quality);
	nctflow_list_t flist;
	memset(&flist, 0, sizeof(flist));
	flist.count = 1;
	snprintf(flist.tracks[0].key, sizeof(flist.tracks[0].key), "%s", key);
	snprintf(flist.tracks[0].title, sizeof(flist.tracks[0].title), "Track %s", key);
	snprintf(flist.tracks[0].artist, sizeof(flist.tracks[0].artist), "NCT Mock");

	char paths[NCTTEST_TRACK_COUNT][96], err[192];
	const char *ptrs[NCTTEST_TRACK_COUNT];
	int q = 0, sel = 0;
	assert(nctteststream_queue_online(0, &flist, paths, ptrs, &q, &sel, err, sizeof(err)));
	assert(strstr(paths[0], ".auto") != NULL);
	double call_ms = 0.0;
	assert(prepare_online_sync(paths[0], sizeof(paths[0]), &call_ms));
	assert(call_ms < 50.0);
	assert(nctteststream_network_wanted()); // Wi-Fi hold active during stream
	decode_format_t fmt = decode_detect_format(paths[0]);
	assert(fmt == (expect_flac ? DECODE_FORMAT_FLAC : DECODE_FORMAT_MP3));
	// Finding 2: Quality verification runs INSIDE decoder_open() BEFORE returning PCM!
	decoder_t *dec = decoder_open(paths[0], fmt);
	if (expect_open_ok) {
		assert(dec && decoder_is_buffered(dec));
		short pcm[4096 * 2];
		assert(decoder_wait_buffered(dec, should_abort));
		assert(decoder_read_pcm_frames_s16(dec, 4096, pcm) > 0);
		decoder_close(dec);
	} else {
		assert(!dec);
	}
	if (v_out) {
		assert(nctteststream_last_verified_audio(v_out));
	}
	assert(!nctteststream_network_wanted());
}

static void test_v3_group4_online_playback(void) {
	// 1. Late codec finalization in ONE queue: KeyMixedA (FLAC) -> KeyMixeda (MP3 320 only).
	nctflow_online_set_quality(NCTFLOW_QUALITY_PREFER_FLAC_320);
	nctflow_list_t flist;
	memset(&flist, 0, sizeof(flist));
	flist.count = 2;
	strcpy(flist.tracks[0].key, "KeyMixedA");
	strcpy(flist.tracks[0].title, "Upper A");
	strcpy(flist.tracks[0].artist, "Artist");
	strcpy(flist.tracks[1].key, "KeyMixeda");
	strcpy(flist.tracks[1].title, "Lower a");
	strcpy(flist.tracks[1].artist, "Artist");

	char paths[NCTTEST_TRACK_COUNT][96], err[192];
	const char *ptrs[NCTTEST_TRACK_COUNT];
	int q = 0, sel = 0;
	assert(nctteststream_queue_online(0, &flist, paths, ptrs, &q, &sel, err, sizeof(err)));
	assert(strstr(paths[0], ".auto") && strstr(paths[1], ".auto"));

	// Slot 0 resolves async to .flac; decoder_open() verifies 44.1 kHz internally.
	double call_ms = 0.0;
	assert(prepare_online_sync(paths[0], sizeof(paths[0]), &call_ms));
	assert(call_ms < 50.0 && strstr(paths[0], ".flac") != NULL);
	decoder_t *d0 = decoder_open(paths[0], decode_detect_format(paths[0]));
	assert(d0);
	nctflow_audio_verify_t v0;
	assert(nctteststream_last_verified_audio(&v0));
	assert(v0.valid && v0.verified_flac_44100 && v0.actual_sample_rate == 44100 && v0.actual_bits == 16);
	decoder_close(d0);

	// Slot 1 resolves async to .mp3 (measured 320 kbps inside decoder_open()!).
	assert(prepare_online_sync(paths[1], sizeof(paths[1]), &call_ms));
	assert(call_ms < 50.0 && strstr(paths[1], ".mp3") != NULL);
	decoder_t *d1 = decoder_open(paths[1], decode_detect_format(paths[1]));
	assert(d1);
	nctflow_audio_verify_t v1;
	assert(nctteststream_last_verified_audio(&v1));
	assert(v1.valid && v1.verified_mp3_320 && v1.measured_kbps == 320);
	decoder_close(d1);

	// 2. Fake-320 detection INSIDE decoder_open() (ZERO PCM emitted, slot & Wi-Fi released!).
	nctflow_audio_verify_t vf;
	play_online_slot("KeyFake320", NCTFLOW_QUALITY_MP3_320, false, &vf, false);
	assert(!vf.valid && !vf.verified_mp3_320 && vf.measured_kbps >= 120 && vf.measured_kbps <= 136);
	assert(nctteststream_take_error(err, sizeof(err)) && strcmp(err, "nctflow_quality_mismatch") == 0);
	printf("PASS V3.1_FAKE_320_REJECTED_IN_DECODER_OPEN: claimed=%d measured=%d kbps err=%s\n",
		   vf.claimed_kbps, vf.measured_kbps, err);

	// 3. Finding 4: Slow resolve is non-blocking (<50 ms) across cancel, Next, and logout races.
	memset(&flist, 0, sizeof(flist));
	flist.count = 1;
	strcpy(flist.tracks[0].key, "KeySlowResolve");
	strcpy(flist.tracks[0].title, "Slow");
	strcpy(flist.tracks[0].artist, "Artist");
	// 3a: Immediate cancel right after queueing (before worker may have popped job).
	assert(nctteststream_queue_online(0, &flist, paths, ptrs, &q, &sel, err, sizeof(err)));
	double t_slow = now_ms();
	assert(!nctteststream_prepare(paths[0], sizeof(paths[0])));
	assert((now_ms() - t_slow) < 50.0);
	assert(nctteststream_network_wanted());
	nctteststream_cancel();
	assert(nctteststream_wait_prepare_for_test(5000));
	assert(!nctteststream_network_wanted());
	assert(!nctteststream_acquire(paths[0], NULL, NULL));

	// 3b: Cancel mid-HTTP resolve.
	assert(nctteststream_queue_online(0, &flist, paths, ptrs, &q, &sel, err, sizeof(err)));
	t_slow = now_ms();
	assert(!nctteststream_prepare(paths[0], sizeof(paths[0])));
	assert((now_ms() - t_slow) < 50.0);
	usleep(80 * 1000);
	nctteststream_cancel();
	assert(nctteststream_wait_prepare_for_test(5000));
	assert(!nctteststream_network_wanted());
	assert(!nctteststream_acquire(paths[0], NULL, NULL));

	// 3c: Next track mid-resolve supersedes slow track cleanly with FLAC.
	assert(nctteststream_queue_online(0, &flist, paths, ptrs, &q, &sel, err, sizeof(err)));
	assert(!nctteststream_prepare(paths[0], sizeof(paths[0])));
	usleep(80 * 1000);
	nctflow_audio_verify_t vnext;
	play_online_slot("KeyMixedA", NCTFLOW_QUALITY_FLAC_ONLY, true, &vnext, true);
	assert(vnext.valid && vnext.verified_flac_44100);

	// 3d: Logout mid-resolve discards stale result and never holds Wi-Fi or session.
	assert(nctteststream_queue_online(0, &flist, paths, ptrs, &q, &sel, err, sizeof(err)));
	assert(!nctteststream_prepare(paths[0], sizeof(paths[0])));
	usleep(80 * 1000);
	nctflow_online_logout(false);
	assert(nctteststream_wait_prepare_for_test(5000));
	assert(!nctteststream_network_wanted());
	assert(!nctteststream_acquire(paths[0], NULL, NULL));
	// Re-login cleanly as founder for tests 4-9.
	set_mock_mode("founder", "ok", false);
	char pw_relogin[32] = "pw123";
	assert(nctflow_online_login("0912345678", pw_relogin, sizeof(pw_relogin), err, sizeof(err)));
	puts("PASS V3.1_ASYNC_SLOW_RESOLVE_CANCEL_NEXT_LOGOUT");

	// 4. Finding 5: URL expired twice stops after 1 refresh (2 total resolves).
	memset(&flist, 0, sizeof(flist));
	flist.count = 1;
	strcpy(flist.tracks[0].key, "KeyExpireTwice");
	strcpy(flist.tracks[0].title, "ExpTwice");
	strcpy(flist.tracks[0].artist, "Artist");
	assert(nctteststream_queue_online(0, &flist, paths, ptrs, &q, &sel, err, sizeof(err)));
	assert(!nctteststream_prepare(paths[0], sizeof(paths[0])));
	assert(nctteststream_wait_prepare_for_test(5000));
	assert(nctteststream_take_error(err, sizeof(err)) && strcmp(err, "nctflow_source_expired") == 0);
	assert(!nctteststream_network_wanted());

	// 5. Finding 5: Pre-open expired URL + CDN 403 shares ONE refresh budget (total resolves == 2!).
	memset(&flist, 0, sizeof(flist));
	flist.count = 1;
	strcpy(flist.tracks[0].key, "KeyExpireThen403");
	strcpy(flist.tracks[0].title, "ExpThen403");
	strcpy(flist.tracks[0].artist, "Artist");
	assert(nctteststream_queue_online(0, &flist, paths, ptrs, &q, &sel, err, sizeof(err)));
	assert(prepare_online_sync(paths[0], sizeof(paths[0]), &call_ms));
	assert(!decoder_open(paths[0], decode_detect_format(paths[0])));
	nctflow_account_status_t st;
	nctflow_online_status(&st);
	assert(st.has_session && st.state == NCTFLOW_ACCT_VIP_FOUNDER);
	assert(!nctteststream_network_wanted());

	// 6. Single refresh retry on CDN 403 WITHOUT logging out.
	nctflow_audio_verify_t vr;
	play_online_slot("KeyExpireOnce", NCTFLOW_QUALITY_FLAC_ONLY, true, &vr, true);
	assert(vr.verified_flac_44100);
	nctflow_online_status(&st);
	assert(st.has_session && st.state == NCTFLOW_ACCT_VIP_FOUNDER);

	// 7. Double 403 stops after 1 retry (no infinite loop, session STILL intact).
	memset(&flist, 0, sizeof(flist));
	flist.count = 1;
	strcpy(flist.tracks[0].key, "KeyExpireAlways");
	strcpy(flist.tracks[0].title, "Always403");
	strcpy(flist.tracks[0].artist, "Artist");
	assert(nctteststream_queue_online(0, &flist, paths, ptrs, &q, &sel, err, sizeof(err)));
	assert(prepare_online_sync(paths[0], sizeof(paths[0]), &call_ms));
	assert(!decoder_open(paths[0], decode_detect_format(paths[0])));
	nctflow_online_status(&st);
	assert(st.has_session && st.state == NCTFLOW_ACCT_VIP_FOUNDER);

	// 8. Cross-origin redirect strips Authorization header (asserted server-side on CDN B!).
	play_online_slot("KeyRedirectXOrigin", NCTFLOW_QUALITY_FLAC_ONLY, true, &vr, true);
	assert(vr.verified_flac_44100);

	// 9. HTTPS online playback: strict rejects self-signed, relaxed accepts self-signed for CDN only.
	tls_set_verify_mode(TLS_VERIFY_STRICT);
	memset(&flist, 0, sizeof(flist));
	flist.count = 1;
	strcpy(flist.tracks[0].key, "KeyHttpsFlac");
	strcpy(flist.tracks[0].title, "HTTPS FLAC");
	strcpy(flist.tracks[0].artist, "Artist");
	assert(nctteststream_queue_online(0, &flist, paths, ptrs, &q, &sel, err, sizeof(err)));
	assert(prepare_online_sync(paths[0], sizeof(paths[0]), &call_ms));
	assert(!decoder_open(paths[0], decode_detect_format(paths[0])));
	tls_set_verify_mode(TLS_VERIFY_RELAXED);
	play_online_slot("KeyHttpsFlac", NCTFLOW_QUALITY_FLAC_ONLY, true, &vr, true);
	assert(vr.verified_flac_44100);
	tls_set_verify_mode(TLS_VERIFY_STRICT);

	// Clear online mode cleanly before v2 regression tests.
	nctflow_online_logout(true);
	nctflow_online_set_test_config(NULL);
	puts("PASS V3.1 Group 4: async prepare/cancel, late codec finalization, decoder_open fake-320 gate, shared refresh budget, cross-origin redirect, HTTPS CDN TLS");
}

// ============================================================================
// Group 5: Preserved v1/v2 Regression Tests (P01-P06 + Flow v2 TSV)
// ============================================================================

static void test_p01_addons_and_config(void) {
	char ini[640];
	snprintf(ini, sizeof(ini), "%s/device_config.ini", work_dir);
	unlink(ini);
	(void)config_init(ini);

	addons_seed(true);
	assert(addons_find("nctflow") != NULL);
	assert(!addons_enabled("nctflow"));

	config_set_bool("addons", "seeded", false);
	addons_seed(false);
	assert(!addons_enabled("nctflow"));

	assert(addons_set("nctflow", true));
	assert(addons_enabled("nctflow"));
	assert(addons_set("nctflow", false));
	assert(!addons_enabled("nctflow"));

	nctteststream_set_card_root(work_dir);
	remove_cfg();
	char mp3_u[NCTTEST_URL_MAX], flac_u[NCTTEST_URL_MAX], err[192];
	assert(nctteststream_load_urls(mp3_u, sizeof(mp3_u), flac_u, sizeof(flac_u), err, sizeof(err)) == NCTTEST_CFG_MISSING);
	assert(strcmp(err, "nctflow_config_missing") == 0);

	const char *bad_urls[] = {
		"", "file:///etc/passwd", "ftp://127.0.0.1/test.mp3", "http://user:pass@127.0.0.1/test.mp3",
		"http://127.0.0.1:0/test.mp3", "http://127.0.0.1:99999/test.mp3", "http://127.0.0.1/space here.mp3",
		"http://127.0.0.1/a.mp3#frag", "http:///nohost.mp3", "https://127.0.0.1\\bad.mp3",
	};
	for (size_t i = 0; i < sizeof(bad_urls) / sizeof(bad_urls[0]); i++) {
		char out[NCTTEST_URL_MAX];
		assert(!nctteststream_validate_url(bad_urls[i], out, sizeof(out)));
	}
	char overlong[NCTTEST_URL_MAX + 32];
	memset(overlong, 'a', sizeof(overlong) - 1);
	memcpy(overlong, "http://127.0.0.1/", 17);
	overlong[sizeof(overlong) - 1] = '\0';
	assert(!nctteststream_validate_url(overlong, mp3_u, sizeof(mp3_u)));

	assert(nctteststream_validate_url("  HTTP://127.0.0.1:8080/a.mp3?k=1  ", mp3_u, sizeof(mp3_u)));
	assert(strcmp(mp3_u, "http://127.0.0.1:8080/a.mp3?k=1") == 0);
	assert(nctteststream_validate_url("HTTPS://example.local/b.flac?x=2", flac_u, sizeof(flac_u)));
	assert(strcmp(flac_u, "https://example.local/b.flac?x=2") == 0);

	char cfg_path[700];
	snprintf(cfg_path, sizeof(cfg_path), "%s/%s", work_dir, NCTTEST_CONFIG_FILENAME);
	FILE *f = fopen(cfg_path, "w");
	assert(f);
	fprintf(f, "mp3_url = http://127.0.0.1:8080/a.mp3\n");
	fclose(f);
	assert(nctteststream_load_urls(mp3_u, sizeof(mp3_u), flac_u, sizeof(flac_u), err, sizeof(err)) == NCTTEST_CFG_INVALID);
	assert(strcmp(err, "nctflow_config_invalid") == 0);

	f = fopen(cfg_path, "wb");
	assert(f);
	fprintf(f, "\xEF\xBB\xBFmp3_url = http://127.0.0.1:8080/a.mp3\nflac_url = http://127.0.0.1:8080/b.flac\n");
	fclose(f);
	assert(nctteststream_load_urls(mp3_u, sizeof(mp3_u), flac_u, sizeof(flac_u), err, sizeof(err)) == NCTTEST_CFG_OK);
	assert(!nctteststream_network_wanted());
	puts("PASS P01 addons opt-in default, toggle, and config/URL validation");
}

static void run_full_decode(const char *label, const char *mp3_url, const char *flac_url,
							int index, uint64_t expected_frames, int expected_bits,
							const char *stats_key, bool expect_early_pcm, double min_hz, double max_hz) {
	write_cfg(mp3_url, flac_url);
	char paths[NCTTEST_TRACK_COUNT][96], err[192];
	const char *ptrs[NCTTEST_TRACK_COUNT];
	int queued = 0, selected = -1;
	assert(nctteststream_queue(index, NULL, paths, ptrs, &queued, &selected, err, sizeof(err)));
	assert(queued == 2 && selected == index);
	assert(nctteststream_owns(paths[0]) && nctteststream_owns(paths[1]));
	assert(!strstr(paths[0], "127.0.0.1") && !strstr(paths[1], "127.0.0.1"));
	assert(!strstr(paths[0], mp3_url) && !strstr(paths[1], flac_url));

	song_metadata_t meta;
	assert(nctteststream_metadata(paths[index], &meta) && meta.has_tags && meta.track_number == index + 1);
	assert(!nctteststream_metadata("/local/foo.flac", &meta));

	if (stats_key) mark_server(stats_key);
	double t0 = now_ms();
	assert(nctteststream_prepare(paths[index], sizeof(paths[index])));
	decode_format_t fmt = decode_detect_format(paths[index]);
	assert(fmt == (index == 0 ? DECODE_FORMAT_MP3 : DECODE_FORMAT_FLAC));

	decoder_t *dec = decoder_open(paths[index], fmt);
	double t_open_ms = now_ms() - t0;
	assert(dec && decoder_is_buffered(dec));
	assert(decoder_sample_rate(dec) == 44100 && decoder_channels(dec) == 2);
	assert(decoder_source_bits(dec) == expected_bits);
	if (index == 0) {
		assert(decoder_bitrate_kbps(dec) == 320);
	}
	assert(!decoder_seek_to_frame(dec, 100) && decoder_seekable_limit(dec) == 0);

	short pcm[4096 * 2];
	uint64_t total = 0;
	double t_first_pcm = -1.0;
	double first_hz = 0.0;
	uint64_t server_bytes_at_first_pcm = 0;
	int decode_waits = 0;
	int realtime_underruns = 0;
	double max_wait_ms = 0.0;

	for (;;) {
		double w0 = now_ms();
		bool waited_ok = decoder_wait_buffered(dec, should_abort);
		double w_ms = now_ms() - w0;
		if (!waited_ok) break;
		if (total > 0 && w_ms > 50.0) {
			decode_waits++;
			if (w_ms > max_wait_ms) max_wait_ms = w_ms;
		}
		uint64_t got = decoder_read_pcm_frames_s16(dec, 4096, pcm);
		if (got == 0) break;
		if (t_first_pcm < 0.0) {
			t_first_pcm = now_ms() - t0;
			first_hz = zero_cross_hz(pcm, (size_t)got, 44100);
			if (stats_key) read_server_stats(stats_key, &server_bytes_at_first_pcm, NULL, NULL, false);
		} else {
			double elapsed_since_pcm_ms = (now_ms() - t0) - t_first_pcm;
			double played_budget_ms = ((double)total / 44100.0) * 1000.0;
			if (elapsed_since_pcm_ms > played_budget_ms) realtime_underruns++;
		}
		total += got;
	}
	double t_done = now_ms() - t0;
	assert(!decoder_buffered_failed(dec) && total > 0);
	if (expected_frames > 0) {
		if (index == 1) assert(total == expected_frames);
		else {
			long long diff = (long long)total - (long long)expected_frames;
			if (diff < 0) diff = -diff;
			assert(diff <= 4096);
		}
	}
	assert(first_hz >= min_hz && first_hz <= max_hz);

	double t_first_byte_ms = -1.0, t_eof_ms = -1.0;
	uint64_t total_srv = 0;
	if (stats_key) read_server_stats(stats_key, &total_srv, &t_first_byte_ms, &t_eof_ms, true);
	decoder_close(dec);
	assert(!nctteststream_network_wanted());

	printf("METRIC label=%s codec=%s t_first_byte_ms=%.1f t_open_ms=%.1f t_first_pcm_ms=%.1f t_eof_ms=%.1f t_total_decode_ms=%.1f "
		   "prefill_target_bytes=%d srv_bytes_at_first_pcm=%llu srv_bytes_total=%llu played_s=%.2f frames=%llu "
		   "zcr_hz=%.1f decode_waits=%d realtime_underruns=%d max_wait_ms=%.1f ram_slot_bytes=%d ram_max_bytes=%d\n",
		   label, index == 0 ? "mp3" : "flac", t_first_byte_ms, t_open_ms, t_first_pcm, t_eof_ms, t_done,
		   STREAMBRIDGE_PRECACHE, (unsigned long long)server_bytes_at_first_pcm, (unsigned long long)total_srv,
		   (double)total / 44100.0, (unsigned long long)total, first_hz, decode_waits, realtime_underruns, max_wait_ms,
		   STREAMBRIDGE_CAPACITY, 2 * STREAMBRIDGE_CAPACITY);

	if (expect_early_pcm) {
		assert(server_bytes_at_first_pcm > 0 && server_bytes_at_first_pcm < total_srv);
		assert(t_eof_ms > t_first_pcm);
	}
}

static void test_p02_and_p03(void) {
	char mp3_u[512], flac_u[512];
	snprintf(mp3_u, sizeof(mp3_u), "%s/mp3?id=fast_mp3", http_base);
	snprintf(flac_u, sizeof(flac_u), "%s/flac?id=fast_flac", http_base);
	run_full_decode("P02_HTTP_MP3", mp3_u, flac_u, 0, expected_mp3_frames, 16, "fast_mp3", false, 380.0, 750.0);
	run_full_decode("P02_HTTP_FLAC", mp3_u, flac_u, 1, expected_flac_frames, 16, "fast_flac", false, 1000.0, 2200.0);

	char s_mp3[512], s_flac[512], w_mp3[512], e_mp3[512], err[192], paths[NCTTEST_TRACK_COUNT][96];
	const char *ptrs[NCTTEST_TRACK_COUNT];
	int q = 0, sel = 0;

	tls_set_verify_mode(TLS_VERIFY_STRICT);
	snprintf(s_mp3, sizeof(s_mp3), "%s/mp3", https_self);
	snprintf(s_flac, sizeof(s_flac), "%s/flac", https_self);
	snprintf(w_mp3, sizeof(w_mp3), "%s/mp3", https_wrong);
	snprintf(e_mp3, sizeof(e_mp3), "%s/mp3", https_expired);

	write_cfg(s_mp3, s_flac);
	assert(nctteststream_queue(0, NULL, paths, ptrs, &q, &sel, err, sizeof(err)));
	assert(nctteststream_prepare(paths[0], sizeof(paths[0])));
	assert(!decoder_open(paths[0], DECODE_FORMAT_MP3));
	assert(nctteststream_take_error(err, sizeof(err)) && err[0] != '\0');
	printf("PASS P02_HTTPS_STRICT_REJECT_SELF: %s\n", err);

	tls_set_verify_mode(TLS_VERIFY_RELAXED);
	run_full_decode("P02_HTTPS_RELAXED_MP3", s_mp3, s_flac, 0, expected_mp3_frames, 16, NULL, false, 380.0, 750.0);
	run_full_decode("P02_HTTPS_RELAXED_FLAC", s_mp3, s_flac, 1, expected_flac_frames, 16, NULL, false, 1000.0, 2200.0);

	write_cfg(w_mp3, s_flac);
	assert(nctteststream_queue(0, NULL, paths, ptrs, &q, &sel, err, sizeof(err)));
	assert(nctteststream_prepare(paths[0], sizeof(paths[0])));
	assert(!decoder_open(paths[0], DECODE_FORMAT_MP3));
	assert(nctteststream_take_error(err, sizeof(err)) && err[0] != '\0');
	printf("PASS P02_HTTPS_RELAXED_REJECT_WRONG_HOST: %s\n", err);

	write_cfg(e_mp3, s_flac);
	assert(nctteststream_queue(0, NULL, paths, ptrs, &q, &sel, err, sizeof(err)));
	assert(nctteststream_prepare(paths[0], sizeof(paths[0])));
	assert(!decoder_open(paths[0], DECODE_FORMAT_MP3));
	assert(nctteststream_take_error(err, sizeof(err)) && err[0] != '\0');
	printf("PASS P02_HTTPS_RELAXED_REJECT_EXPIRED: %s\n", err);
	tls_set_verify_mode(TLS_VERIFY_STRICT);

	snprintf(mp3_u, sizeof(mp3_u), "%s/slow/mp3?id=p03_mp3&rate_kbps=400", http_base);
	snprintf(flac_u, sizeof(flac_u), "%s/slow/flac?id=p03_flac&rate_kbps=600", http_base);
	run_full_decode("P03_THROTTLED_MP3", mp3_u, flac_u, 0, expected_mp3_frames, 16, "p03_mp3", true, 380.0, 750.0);
	run_full_decode("P03_THROTTLED_FLAC", mp3_u, flac_u, 1, expected_flac_frames, 16, "p03_flac", true, 1000.0, 2200.0);
	puts("PASS P02 and P03");
}

static void test_p04_controls_and_rapid_switches(void) {
	char mp3_u[512], flac_u[512], err[192], paths[NCTTEST_TRACK_COUNT][96];
	const char *ptrs[NCTTEST_TRACK_COUNT];
	int q = 0, sel = 0;

	snprintf(mp3_u, sizeof(mp3_u), "%s/mp3", http_base);
	snprintf(flac_u, sizeof(flac_u), "%s/flac", http_base);
	write_cfg(mp3_u, flac_u);

	assert(nctteststream_queue(0, NULL, paths, ptrs, &q, &sel, err, sizeof(err)));
	playlist_load_paths(ptrs, q, sel);
	assert(playlist_current_index() == 0);
	char next[512];
	assert(playlist_peek_auto(next, sizeof(next)) && strcmp(next, paths[1]) == 0);
	assert(playlist_next(next, sizeof(next)) && strcmp(next, paths[1]) == 0);
	assert(playlist_prev(next, sizeof(next)) && strcmp(next, paths[0]) == 0);

	assert(nctteststream_prepare(paths[0], sizeof(paths[0])));
	decoder_t *dec = decoder_open(paths[0], DECODE_FORMAT_MP3);
	assert(dec);
	short pcm[4096 * 2];
	uint64_t got1 = decoder_read_pcm_frames_s16(dec, 4096, pcm);
	assert(got1 > 0);
	usleep(600 * 1000);
	uint64_t got2 = decoder_read_pcm_frames_s16(dec, 4096, pcm);
	assert(got2 > 0 && !decoder_buffered_failed(dec));
	decoder_close(dec);

	assert(nctteststream_prepare(paths[1], sizeof(paths[1])));
	dec = decoder_open(paths[1], DECODE_FORMAT_FLAC);
	assert(dec);
	assert(decoder_read_pcm_frames_s16(dec, 4096, pcm) > 0);
	decoder_close(dec);

	snprintf(mp3_u, sizeof(mp3_u), "%s/slow/mp3?id=rapid_mp3&rate_kbps=350", http_base);
	snprintf(flac_u, sizeof(flac_u), "%s/slow/flac?id=rapid_flac&rate_kbps=500", http_base);
	write_cfg(mp3_u, flac_u);
	assert(nctteststream_queue(0, NULL, paths, ptrs, &q, &sel, err, sizeof(err)));

	for (int i = 0; i < 12; i++) {
		int idx = i & 1;
		assert(nctteststream_prepare(paths[idx], sizeof(paths[idx])));
		if (i < 11) {
			if (i % 3 == 0) {
				usleep(30 * 1000);
				continue;
			}
			decoder_t *d = decoder_open(paths[idx], idx == 0 ? DECODE_FORMAT_MP3 : DECODE_FORMAT_FLAC);
			if (d) {
				uint64_t n = decoder_read_pcm_frames_s16(d, 4096, pcm);
				assert(n > 0);
				double hz = zero_cross_hz(pcm, (size_t)n, 44100);
				if (idx == 0) assert(hz >= 380.0 && hz <= 750.0);
				else assert(decoder_source_bits(d) == 16 && hz >= 1000.0 && hz <= 2200.0);
				decoder_close(d);
			}
		} else {
			decoder_t *d = decoder_open(paths[idx], idx == 0 ? DECODE_FORMAT_MP3 : DECODE_FORMAT_FLAC);
			assert(d);
			assert(decoder_read_pcm_frames_s16(d, 4096, pcm) > 0 && !decoder_buffered_failed(d));
			decoder_close(d);
		}
	}
	nctteststream_cancel();
	assert(!nctteststream_network_wanted());
	puts("PASS P04 pause/resume, next/prev, auto-advance, and 12 rapid switches");
}

static void test_p05_errors_and_recovery(void) {
	char mp3_u[512], flac_u[512], err[192], paths[NCTTEST_TRACK_COUNT][96];
	const char *ptrs[NCTTEST_TRACK_COUNT];
	int q = 0, sel = 0;

	snprintf(mp3_u, sizeof(mp3_u), "%s/err404?id=e404", http_base);
	snprintf(flac_u, sizeof(flac_u), "%s/flac", http_base);
	write_cfg(mp3_u, flac_u);
	assert(nctteststream_queue(0, NULL, paths, ptrs, &q, &sel, err, sizeof(err)));
	assert(nctteststream_prepare(paths[0], sizeof(paths[0])));
	assert(!decoder_open(paths[0], DECODE_FORMAT_MP3));
	assert(nctteststream_take_error(err, sizeof(err)) && err[0] != '\0');

	snprintf(mp3_u, sizeof(mp3_u), "%s/err200html?id=ehtml", http_base);
	write_cfg(mp3_u, flac_u);
	assert(nctteststream_queue(0, NULL, paths, ptrs, &q, &sel, err, sizeof(err)));
	assert(nctteststream_prepare(paths[0], sizeof(paths[0])));
	assert(!decoder_open(paths[0], DECODE_FORMAT_MP3));
	assert(nctteststream_take_error(err, sizeof(err)) && strcmp(err, "nctflow_codec_mismatch") == 0);

	snprintf(flac_u, sizeof(flac_u), "%s/err200garbage?id=egarb", http_base);
	write_cfg(mp3_u, flac_u);
	assert(nctteststream_queue(1, NULL, paths, ptrs, &q, &sel, err, sizeof(err)));
	assert(nctteststream_prepare(paths[1], sizeof(paths[1])));
	assert(!decoder_open(paths[1], DECODE_FORMAT_FLAC));
	assert(nctteststream_take_error(err, sizeof(err)) && strcmp(err, "nctflow_codec_mismatch") == 0);

	// HLS manifest rejected at StreamBridge MIME layer too.
	snprintf(flac_u, sizeof(flac_u), "%s/cdn/master.m3u8", http_base);
	write_cfg(mp3_u, flac_u);
	assert(nctteststream_queue(1, NULL, paths, ptrs, &q, &sel, err, sizeof(err)));
	assert(nctteststream_prepare(paths[1], sizeof(paths[1])));
	assert(!decoder_open(paths[1], DECODE_FORMAT_FLAC));
	assert(nctteststream_take_error(err, sizeof(err)) && strcmp(err, "nctflow_manifest_unsupported") == 0);

	snprintf(flac_u, sizeof(flac_u), "%s/drop-mid?id=edrop", http_base);
	write_cfg(mp3_u, flac_u);
	assert(nctteststream_queue(1, NULL, paths, ptrs, &q, &sel, err, sizeof(err)));
	assert(nctteststream_prepare(paths[1], sizeof(paths[1])));
	decoder_t *dec = decoder_open(paths[1], DECODE_FORMAT_FLAC);
	assert(dec);
	short pcm[4096 * 2];
	uint64_t read_total = 0;
	while (decoder_wait_buffered(dec, should_abort)) {
		uint64_t n = decoder_read_pcm_frames_s16(dec, 4096, pcm);
		if (!n) break;
		read_total += n;
	}
	assert(decoder_buffered_failed(dec) && read_total > 0 && read_total < expected_flac_frames);
	decoder_close(dec);
	assert(nctteststream_take_error(err, sizeof(err)) && err[0] != '\0');

	snprintf(mp3_u, sizeof(mp3_u), "%s/slow/mp3?id=estop&rate_kbps=20", http_base);
	write_cfg(mp3_u, flac_u);
	assert(nctteststream_queue(0, NULL, paths, ptrs, &q, &sel, err, sizeof(err)));
	assert(nctteststream_prepare(paths[0], sizeof(paths[0])));
	usleep(150 * 1000);
	double t_stop = now_ms();
	nctteststream_cancel();
	assert(!decoder_open(paths[0], DECODE_FORMAT_MP3));
	assert((now_ms() - t_stop) < 500.0 && !nctteststream_network_wanted());

	snprintf(mp3_u, sizeof(mp3_u), "%s/mp3", http_base);
	snprintf(flac_u, sizeof(flac_u), "%s/flac", http_base);
	run_full_decode("P05_RECOVERY_FLAC", mp3_u, flac_u, 1, expected_flac_frames, 16, NULL, false, 1000.0, 2200.0);
	puts("PASS P05 errors (404, HTML, garbage, HLS manifest, mid-drop, stop) and recovery");
}

static void test_p06_local_after_stop(void) {
	nctteststream_cancel();
	assert(!nctteststream_network_wanted());
	char local_flac[700];
	snprintf(local_flac, sizeof(local_flac), "%s/test-flac-44100-16.flac", media_dir);
	decoder_t *dec = decoder_open(local_flac, decode_detect_format(local_flac));
	assert(dec && !decoder_is_buffered(dec));
	assert(decoder_sample_rate(dec) == 44100 && decoder_source_bits(dec) == 16);
	short pcm[4096 * 2];
	assert(decoder_read_pcm_frames_s16(dec, 4096, pcm) == 4096);
	decoder_close(dec);
	puts("PASS P06 local FLAC opens and decodes cleanly after nctteststream_cancel()");
}

static void write_rows(const char *name, const char *rows) {
	char file[700];
	snprintf(file, sizeof(file), "%s/%s", work_dir, name);
	if (!rows) {
		assert(unlink(file) == 0);
		return;
	}
	FILE *f = fopen(file, "wb");
	assert(f);
	fputs(rows, f);
	assert(fclose(f) == 0);
}

static void test_flow_list(void) {
	char err[192], paths[NCTTEST_TRACK_COUNT][96], data[1400];
	const char *ptrs[NCTTEST_TRACK_COUNT];
	int q, sel;
	nctflow_list_t list;
	const char *file = "nct-flow.tsv", *sources = "nct-flow-sources.tsv";
	const char *rows = "\xef\xbb\xbf# Flow\r\n"
		"https://flow-share.nct.vn/s/song/m4OopfbooS9C?from=share&u=private\tTrack A\tArtist A\tflac\r\n"
		"m4OopfbooS9C\tTrack A\tArtist A\tmp3\n"
		"m4OopfbooS9c\tTrack A\tArtist B\tmp3\n";
	write_rows(file, rows);
	assert(nctteststream_list(&list, err, sizeof(err)) == NCTTEST_CFG_OK);
	assert(list.count == 3 && !strcmp(list.tracks[0].key, "m4OopfbooS9C"));
	assert(list.tracks[0].flac && !list.tracks[1].flac);
	assert(!nctteststream_queue(0, &list, paths, ptrs, &q, &sel, err, sizeof(err)));
	assert(!strcmp(err, "nctflow_source_missing"));
	write_rows(sources, "m4OopfbooS9c\tflac\t0\thttps://example.invalid/other\n"
						"m4OopfbooS9C\tmp3\t0\thttps://example.invalid/other\n");
	assert(!nctteststream_queue(0, &list, paths, ptrs, &q, &sel, err, sizeof(err)));
	assert(!strcmp(err, "nctflow_source_missing"));
	write_rows(sources, "m4OopfbooS9C\tflac\t0\thttps://example.invalid/stale\n");
	assert(nctteststream_queue(0, &list, paths, ptrs, &q, &sel, err, sizeof(err)));
	assert(q == 3 && sel == 0 && !strstr(paths[0], "private") && !strstr(paths[0], "m4Oopf"));
	song_metadata_t meta;
	assert(nctteststream_metadata(paths[2], &meta) && meta.has_tags && meta.track_number == 3);
	write_rows(sources, "m4OopfbooS9C\tflac\t1\thttps://example.invalid/expired\n");
	assert(nctteststream_prepare(paths[0], sizeof(paths[0])));
	assert(nctteststream_take_error(err, sizeof(err)) && !strcmp(err, "nctflow_source_expired"));
	assert(!nctteststream_network_wanted() && !nctteststream_acquire(paths[0], NULL, NULL));
	snprintf(data, sizeof(data), "m4OopfbooS9c\tmp3\t0\t%s/mp3\nm4OopfbooS9C\tflac\t0\t%s/flac\n",
			 http_base, http_base);
	write_rows(sources, data);
	for (int i = 0; i <= 2; i += 2) {
		assert(nctteststream_prepare(paths[i], sizeof(paths[i])));
		decode_format_t fmt = decode_detect_format(paths[i]);
		assert(fmt == (i == 0 ? DECODE_FORMAT_FLAC : DECODE_FORMAT_MP3));
		decoder_t *dec = decoder_open(paths[i], fmt);
		assert(dec && decoder_is_buffered(dec));
		short pcm[4096 * 2];
		assert(decoder_wait_buffered(dec, should_abort));
		assert(decoder_read_pcm_frames_s16(dec, 4096, pcm) > 0);
		decoder_close(dec);
	}
	write_rows(file, NULL);
	write_rows(sources, NULL);
	assert(nctteststream_list(&list, err, sizeof(err)) == NCTTEST_CFG_OK && list.count == 2);
	puts("PASS Flow v2 regression: key and codec, expiry, replacement, metadata, real FLAC/MP3 PCM, legacy fallback");
}

int main(int argc, char **argv) {
	setvbuf(stdout, NULL, _IONBF, 0);
	assert(argc == 9);
	signal(SIGPIPE, SIG_IGN);
	snprintf(http_base, sizeof(http_base), "%s", argv[1]);
	snprintf(work_dir, sizeof(work_dir), "%s", argv[2]);
	snprintf(https_self, sizeof(https_self), "%s", argv[3]);
	snprintf(https_wrong, sizeof(https_wrong), "%s", argv[4]);
	snprintf(https_expired, sizeof(https_expired), "%s", argv[5]);
	snprintf(media_dir, sizeof(media_dir), "%s", argv[6]);
	expected_mp3_frames = strtoull(argv[7], NULL, 10);
	expected_flac_frames = strtoull(argv[8], NULL, 10);

	streambridge_set_reader_abort(should_abort);
	setup_internal_dir();

	// V3 Online Integration Groups 1-4
	test_v3_group1_login();
	test_v3_group2_session_lifecycle();
	test_v3_group3_source_selection();
	test_v3_group4_online_playback();

	// V1/V2 Preserved Regression Group 5
	test_p01_addons_and_config();
	test_flow_list();
	test_p02_and_p03();
	test_p04_controls_and_rapid_switches();
	test_p05_errors_and_recovery();
	test_p06_local_after_stop();
	nctteststream_destroy_for_test();

	puts("ALL V1-NCT-FLOW-03.1 integration tests (Groups 1-5 + P01-P06) PASSED.");
	return 0;
}
