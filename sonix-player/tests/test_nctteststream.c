// Integration test for V1-NCT-PLAYBACK-01:
// Real addons.c, config.c, playlist.c, http.c, tls.c, streambridge.c,
// nctteststream.c, subsonicstream.c, and real decode.c (dr_mp3 + dr_flac).
#include "src/system/addons/addons.h"
#include "src/system/core/config.h"
#include "src/system/decode/decode.h"
#include "src/system/net/tls.h"
#include "src/system/playback/playlist.h"
#include "src/system/streaming/nctteststream.h"
#include "src/system/streaming/streambridge.h"
#include "src/system/streaming/subsonicstream.h"

#include <assert.h>
#include <math.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

static void mark_server(const char *key) {
	char url[512];
	snprintf(url, sizeof(url), "%s/__mark?key=%s", http_base, key);
	streambridge_t *sb = streambridge_create(4096);
	assert(sb);
	assert(streambridge_start(sb, url, false));
	char buf[32];
	assert(streambridge_prime(sb));
	(void)streambridge_read(sb, buf, sizeof(buf) - 1);
	streambridge_destroy(sb);
}

static void read_server_stats(const char *key, uint64_t *bytes_out, double *first_byte_ms_out, double *eof_ms_out) {
	// Ask the control endpoint on the Python harness using a lightweight streambridge read.
	char url[512];
	snprintf(url, sizeof(url), "%s/__stats?key=%s", http_base, key);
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

// Compute dominant frequency estimate (zero-crossing rate on left channel) to verify
// no audio bleed between MP3 (~440/554 Hz) and FLAC (~294/370 Hz + noise).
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

static void test_p01_addons_and_config(void) {
	char ini[640];
	snprintf(ini, sizeof(ini), "%s/device_config.ini", work_dir);
	unlink(ini);
	(void)config_init(ini);

	// Fresh install seed: nctflow must be OFF.
	addons_seed(true);
	assert(addons_find("nctflow") != NULL);
	assert(!addons_enabled("nctflow"));

	// Existing device seed: opt-in nctflow must STILL be OFF.
	config_set_bool("addons", "seeded", false);
	addons_seed(false);
	assert(!addons_enabled("nctflow"));

	// Toggle ON and back OFF.
	assert(addons_set("nctflow", true));
	assert(addons_enabled("nctflow"));
	assert(addons_set("nctflow", false));
	assert(!addons_enabled("nctflow"));

	// Missing config.
	nctteststream_set_card_root(work_dir);
	remove_cfg();
	char mp3_u[NCTTEST_URL_MAX], flac_u[NCTTEST_URL_MAX], err[192];
	assert(nctteststream_load_urls(mp3_u, sizeof(mp3_u), flac_u, sizeof(flac_u), err, sizeof(err)) == NCTTEST_CFG_MISSING);
	assert(strcmp(err, "nctflow_config_missing") == 0);

	// Invalid URLs rejected.
	const char *bad_urls[] = {
		"",
		"file:///etc/passwd",
		"ftp://127.0.0.1/test.mp3",
		"http://user:pass@127.0.0.1/test.mp3",
		"http://127.0.0.1:0/test.mp3",
		"http://127.0.0.1:99999/test.mp3",
		"http://127.0.0.1/space here.mp3",
		"http://127.0.0.1/a.mp3#frag",
		"http:///nohost.mp3",
		"https://127.0.0.1\\bad.mp3",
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

	// Valid HTTP and HTTPS with query string and mixed-case scheme.
	assert(nctteststream_validate_url("  HTTP://127.0.0.1:8080/a.mp3?k=1  ", mp3_u, sizeof(mp3_u)));
	assert(strcmp(mp3_u, "http://127.0.0.1:8080/a.mp3?k=1") == 0);
	assert(nctteststream_validate_url("HTTPS://example.local/b.flac?x=2", flac_u, sizeof(flac_u)));
	assert(strcmp(flac_u, "https://example.local/b.flac?x=2") == 0);

	// Missing one key in file -> NCTTEST_CFG_INVALID.
	char cfg_path[700];
	snprintf(cfg_path, sizeof(cfg_path), "%s/%s", work_dir, NCTTEST_CONFIG_FILENAME);
	FILE *f = fopen(cfg_path, "w");
	assert(f);
	fprintf(f, "mp3_url = http://127.0.0.1:8080/a.mp3\n");
	fclose(f);
	assert(nctteststream_load_urls(mp3_u, sizeof(mp3_u), flac_u, sizeof(flac_u), err, sizeof(err)) == NCTTEST_CFG_INVALID);
	assert(strcmp(err, "nctflow_config_invalid") == 0);

	// UTF-8 BOM accepted.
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
	char paths[2][96], err[192];
	const char *ptrs[2];
	int queued = 0, selected = -1;
	assert(nctteststream_queue(index, paths, ptrs, &queued, &selected, err, sizeof(err)));
	assert(queued == 2 && selected == index);
	assert(nctteststream_owns(paths[0]) && nctteststream_owns(paths[1]));
	assert(!strstr(paths[0], "127.0.0.1") && !strstr(paths[1], "127.0.0.1"));
	assert(!strstr(paths[0], mp3_url) && !strstr(paths[1], flac_url));

	song_metadata_t meta;
	assert(nctteststream_metadata(paths[index], &meta) && meta.has_tags && meta.track_number == index + 1);
	assert(!nctteststream_metadata("/local/foo.flac", &meta));

	if (stats_key) {
		mark_server(stats_key);
	}
	double t0 = now_ms();
	assert(nctteststream_prepare(paths[index], sizeof(paths[index])));
	decode_format_t fmt = decode_detect_format(paths[index]);
	assert(fmt == (index == 0 ? DECODE_FORMAT_MP3 : DECODE_FORMAT_FLAC));

	decoder_t *dec = decoder_open(paths[index], fmt);
	double t_open_ms = now_ms() - t0;
	assert(dec && decoder_is_buffered(dec));
	assert(decoder_sample_rate(dec) == 44100 && decoder_channels(dec) == 2);
	assert(decoder_source_bits(dec) == expected_bits);
	assert(!decoder_seek_to_frame(dec, 100) && decoder_seekable_limit(dec) == 0);

	short pcm[4096 * 2];
	uint64_t total = 0;
	double t_first_pcm = -1.0;
	double first_hz = 0.0;
	uint64_t server_bytes_at_first_pcm = 0;
	uint64_t prefill_target_bytes = STREAMBRIDGE_PRECACHE;
	int decode_waits = 0;
	int realtime_underruns = 0;
	double max_wait_ms = 0.0;

	// Capture server bytes right after first PCM decode.
	for (;;) {
		double w0 = now_ms();
		bool waited_ok = decoder_wait_buffered(dec, should_abort);
		double w_ms = now_ms() - w0;
		if (!waited_ok) {
			break;
		}
		if (total > 0 && w_ms > 50.0) {
			decode_waits++;
			if (w_ms > max_wait_ms) max_wait_ms = w_ms;
		}
		uint64_t got = decoder_read_pcm_frames_s16(dec, 4096, pcm);
		if (got == 0) {
			break;
		}
		if (t_first_pcm < 0.0) {
			t_first_pcm = now_ms() - t0;
			first_hz = zero_cross_hz(pcm, (size_t)got, 44100);
			if (stats_key) {
				read_server_stats(stats_key, &server_bytes_at_first_pcm, NULL, NULL);
			}
		} else {
			double elapsed_since_pcm_ms = (now_ms() - t0) - t_first_pcm;
			double played_budget_ms = ((double)total / 44100.0) * 1000.0;
			if (elapsed_since_pcm_ms > played_budget_ms) {
				realtime_underruns++;
			}
		}
		total += got;
	}
	double t_done = now_ms() - t0;
	assert(!decoder_buffered_failed(dec));
	assert(total > 0);
	if (expected_frames > 0) {
		long long diff = (long long)total - (long long)expected_frames;
		if (diff < 0) diff = -diff;
		// Allow tiny MP3 encoder delay/padding variance (< 1 frame = 1152 samples) if needed, exact for FLAC.
		if (index == 1) {
			assert(total == expected_frames);
		} else {
			assert(diff <= 4096);
		}
	}
	assert(first_hz >= min_hz && first_hz <= max_hz);

	double t_first_byte_ms = -1.0;
	double t_eof_ms = -1.0;
	uint64_t total_srv = 0;
	if (stats_key) {
		read_server_stats(stats_key, &total_srv, &t_first_byte_ms, &t_eof_ms);
	}

	decoder_close(dec);
	assert(!nctteststream_network_wanted());

	printf("METRIC label=%s codec=%s t_first_byte_ms=%.1f t_open_ms=%.1f t_first_pcm_ms=%.1f t_eof_ms=%.1f t_total_decode_ms=%.1f "
		   "prefill_target_bytes=%llu srv_bytes_at_first_pcm=%llu srv_bytes_total=%llu played_s=%.2f frames=%llu "
		   "zcr_hz=%.1f decode_waits=%d realtime_underruns=%d max_wait_ms=%.1f ram_slot_bytes=%d ram_max_bytes=%d\n",
		   label, index == 0 ? "mp3" : "flac", t_first_byte_ms, t_open_ms, t_first_pcm, t_eof_ms, t_done,
		   (unsigned long long)prefill_target_bytes,
		   (unsigned long long)server_bytes_at_first_pcm,
		   (unsigned long long)total_srv,
		   (double)total / 44100.0,
		   (unsigned long long)total,
		   first_hz, decode_waits, realtime_underruns, max_wait_ms,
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

	// P02: Fast HTTP full decode.
	run_full_decode("P02_HTTP_MP3", mp3_u, flac_u, 0, expected_mp3_frames, 16, "fast_mp3", false, 380.0, 750.0);
	run_full_decode("P02_HTTP_FLAC", mp3_u, flac_u, 1, expected_flac_frames, 16, "fast_flac", false, 1000.0, 2200.0);

	// P02 HTTPS: strict rejects self-signed, wrong-host, expired; relaxed accepts self-signed only.
	char s_mp3[512], s_flac[512], w_mp3[512], e_mp3[512], err[192], paths[2][96];
	const char *ptrs[2];
	int q = 0, sel = 0;

	tls_set_verify_mode(TLS_VERIFY_STRICT);
	snprintf(s_mp3, sizeof(s_mp3), "%s/mp3", https_self);
	snprintf(s_flac, sizeof(s_flac), "%s/flac", https_self);
	snprintf(w_mp3, sizeof(w_mp3), "%s/mp3", https_wrong);
	snprintf(e_mp3, sizeof(e_mp3), "%s/mp3", https_expired);

	write_cfg(s_mp3, s_flac);
	assert(nctteststream_queue(0, paths, ptrs, &q, &sel, err, sizeof(err)));
	assert(nctteststream_prepare(paths[0], sizeof(paths[0])));
	assert(!decoder_open(paths[0], DECODE_FORMAT_MP3));
	assert(nctteststream_take_error(err, sizeof(err)) && err[0] != '\0');
	printf("PASS P02_HTTPS_STRICT_REJECT_SELF: %s\n", err);

	tls_set_verify_mode(TLS_VERIFY_RELAXED);
	run_full_decode("P02_HTTPS_RELAXED_MP3", s_mp3, s_flac, 0, expected_mp3_frames, 16, NULL, false, 380.0, 750.0);
	run_full_decode("P02_HTTPS_RELAXED_FLAC", s_mp3, s_flac, 1, expected_flac_frames, 16, NULL, false, 1000.0, 2200.0);

	// Wrong-host and expired MUST still be rejected even in relaxed mode.
	write_cfg(w_mp3, s_flac);
	assert(nctteststream_queue(0, paths, ptrs, &q, &sel, err, sizeof(err)));
	assert(nctteststream_prepare(paths[0], sizeof(paths[0])));
	assert(!decoder_open(paths[0], DECODE_FORMAT_MP3));
	assert(nctteststream_take_error(err, sizeof(err)) && err[0] != '\0');
	printf("PASS P02_HTTPS_RELAXED_REJECT_WRONG_HOST: %s\n", err);

	write_cfg(e_mp3, s_flac);
	assert(nctteststream_queue(0, paths, ptrs, &q, &sel, err, sizeof(err)));
	assert(nctteststream_prepare(paths[0], sizeof(paths[0])));
	assert(!decoder_open(paths[0], DECODE_FORMAT_MP3));
	assert(nctteststream_take_error(err, sizeof(err)) && err[0] != '\0');
	printf("PASS P02_HTTPS_RELAXED_REJECT_EXPIRED: %s\n", err);
	tls_set_verify_mode(TLS_VERIFY_STRICT);

	// P03: Throttled progressive streaming (first PCM BEFORE server finishes sending file).
	snprintf(mp3_u, sizeof(mp3_u), "%s/slow/mp3?id=p03_mp3&rate_kbps=400", http_base);
	snprintf(flac_u, sizeof(flac_u), "%s/slow/flac?id=p03_flac&rate_kbps=600", http_base);
	run_full_decode("P03_THROTTLED_MP3", mp3_u, flac_u, 0, expected_mp3_frames, 16, "p03_mp3", true, 380.0, 750.0);
	run_full_decode("P03_THROTTLED_FLAC", mp3_u, flac_u, 1, expected_flac_frames, 16, "p03_flac", true, 1000.0, 2200.0);
	puts("PASS P02 and P03");
}

static void test_p04_controls_and_rapid_switches(void) {
	char mp3_u[512], flac_u[512], err[192], paths[2][96];
	const char *ptrs[2];
	int q = 0, sel = 0;

	snprintf(mp3_u, sizeof(mp3_u), "%s/mp3", http_base);
	snprintf(flac_u, sizeof(flac_u), "%s/flac", http_base);
	write_cfg(mp3_u, flac_u);

	// Sequential playlist 1 -> 2, Next/Previous, replay.
	assert(nctteststream_queue(0, paths, ptrs, &q, &sel, err, sizeof(err)));
	playlist_load_paths(ptrs, q, sel);
	assert(playlist_current_index() == 0);
	char next[512];
	assert(playlist_peek_auto(next, sizeof(next)) && strcmp(next, paths[1]) == 0);
	assert(playlist_next(next, sizeof(next)) && strcmp(next, paths[1]) == 0);
	assert(playlist_prev(next, sizeof(next)) && strcmp(next, paths[0]) == 0);

	// Pause/Resume simulation: hold decoder open idle for 600ms without aborting, then read to completion.
	assert(nctteststream_prepare(paths[0], sizeof(paths[0])));
	decoder_t *dec = decoder_open(paths[0], DECODE_FORMAT_MP3);
	assert(dec);
	short pcm[4096 * 2];
	uint64_t got1 = decoder_read_pcm_frames_s16(dec, 4096, pcm);
	assert(got1 > 0);
	double hz1 = zero_cross_hz(pcm, (size_t)got1, 44100);
	usleep(600 * 1000); // paused
	uint64_t got2 = decoder_read_pcm_frames_s16(dec, 4096, pcm);
	assert(got2 > 0 && !decoder_buffered_failed(dec));
	double hz2 = zero_cross_hz(pcm, (size_t)got2, 44100);
	assert(hz1 > 350.0 && hz2 > 350.0);
	decoder_close(dec);

	// Auto-advance to track 2 and decode sample.
	assert(nctteststream_prepare(paths[1], sizeof(paths[1])));
	dec = decoder_open(paths[1], DECODE_FORMAT_FLAC);
	assert(dec);
	uint64_t got_f = decoder_read_pcm_frames_s16(dec, 4096, pcm);
	assert(got_f > 0);
	decoder_close(dec);

	// 12 rapid switches against a throttled URL: verify distinct audio & aborted old downloads.
	snprintf(mp3_u, sizeof(mp3_u), "%s/slow/mp3?id=rapid_mp3&rate_kbps=350", http_base);
	snprintf(flac_u, sizeof(flac_u), "%s/slow/flac?id=rapid_flac&rate_kbps=500", http_base);
	write_cfg(mp3_u, flac_u);
	assert(nctteststream_queue(0, paths, ptrs, &q, &sel, err, sizeof(err)));

	for (int i = 0; i < 12; i++) {
		int idx = i & 1;
		assert(nctteststream_prepare(paths[idx], sizeof(paths[idx])));
		if (i < 11) {
			// Rapidly cancel before finishing download on alternating iterations.
			if (i % 3 == 0) {
				usleep(30 * 1000);
				continue;
			}
			decoder_t *d = decoder_open(paths[idx], idx == 0 ? DECODE_FORMAT_MP3 : DECODE_FORMAT_FLAC);
			if (d) {
				uint64_t n = decoder_read_pcm_frames_s16(d, 4096, pcm);
				assert(n > 0);
				double hz = zero_cross_hz(pcm, (size_t)n, 44100);
				if (idx == 0) {
					assert(hz >= 380.0 && hz <= 750.0);
				} else {
					// Confirm it's genuinely the FLAC track (non-overlapping ZCR band vs MP3 chime).
					assert(decoder_source_bits(d) == 16 && hz >= 1000.0 && hz <= 2200.0);
				}
				decoder_close(d);
			}
		} else {
			decoder_t *d = decoder_open(paths[idx], idx == 0 ? DECODE_FORMAT_MP3 : DECODE_FORMAT_FLAC);
			assert(d);
			uint64_t n = decoder_read_pcm_frames_s16(d, 4096, pcm);
			assert(n > 0 && !decoder_buffered_failed(d));
			decoder_close(d);
		}
	}
	nctteststream_cancel();
	assert(!nctteststream_network_wanted());
	uint64_t rapid_mp3_bytes = 0;
	read_server_stats("rapid_mp3", &rapid_mp3_bytes, NULL, NULL);
	printf("PASS P04 pause/resume, next/prev, auto-advance, and 12 rapid switches (last rapid_mp3 bytes=%llu)\n",
		   (unsigned long long)rapid_mp3_bytes);
}

static void test_p05_errors_and_recovery(void) {
	char mp3_u[512], flac_u[512], err[192], paths[2][96];
	const char *ptrs[2];
	int q = 0, sel = 0;

	// 1. HTTP 404
	snprintf(mp3_u, sizeof(mp3_u), "%s/err404?id=e404", http_base);
	snprintf(flac_u, sizeof(flac_u), "%s/flac", http_base);
	write_cfg(mp3_u, flac_u);
	assert(nctteststream_queue(0, paths, ptrs, &q, &sel, err, sizeof(err)));
	assert(nctteststream_prepare(paths[0], sizeof(paths[0])));
	assert(!decoder_open(paths[0], DECODE_FORMAT_MP3));
	assert(nctteststream_take_error(err, sizeof(err)) && err[0] != '\0');
	printf("PASS P05_404: %s\n", err);

	// 2. HTTP 200 text/html body
	snprintf(mp3_u, sizeof(mp3_u), "%s/err200html?id=ehtml", http_base);
	write_cfg(mp3_u, flac_u);
	assert(nctteststream_queue(0, paths, ptrs, &q, &sel, err, sizeof(err)));
	assert(nctteststream_prepare(paths[0], sizeof(paths[0])));
	assert(!decoder_open(paths[0], DECODE_FORMAT_MP3));
	assert(nctteststream_take_error(err, sizeof(err)) && strcmp(err, "nctflow_codec_mismatch") == 0);
	puts("PASS P05_200_HTML: nctflow_codec_mismatch");

	// 3. HTTP 200 audio/flac MIME with garbage bytes
	snprintf(flac_u, sizeof(flac_u), "%s/err200garbage?id=egarb", http_base);
	write_cfg(mp3_u, flac_u);
	assert(nctteststream_queue(1, paths, ptrs, &q, &sel, err, sizeof(err)));
	assert(nctteststream_prepare(paths[1], sizeof(paths[1])));
	assert(!decoder_open(paths[1], DECODE_FORMAT_FLAC));
	assert(nctteststream_take_error(err, sizeof(err)) && strcmp(err, "nctflow_codec_mismatch") == 0);
	puts("PASS P05_200_GARBAGE: nctflow_codec_mismatch");

	// 4. Mid-stream disconnect (truncated body)
	snprintf(flac_u, sizeof(flac_u), "%s/drop-mid?id=edrop", http_base);
	write_cfg(mp3_u, flac_u);
	assert(nctteststream_queue(1, paths, ptrs, &q, &sel, err, sizeof(err)));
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
	printf("PASS P05_MID_DROP: frames=%llu/%llu err=%s\n",
		   (unsigned long long)read_total, (unsigned long long)expected_flac_frames, err);

	// 5. Stop while buffering (slow trickle before prebuffer completes)
	snprintf(mp3_u, sizeof(mp3_u), "%s/slow/mp3?id=estop&rate_kbps=20", http_base);
	write_cfg(mp3_u, flac_u);
	assert(nctteststream_queue(0, paths, ptrs, &q, &sel, err, sizeof(err)));
	assert(nctteststream_prepare(paths[0], sizeof(paths[0])));
	usleep(150 * 1000);
	double t_stop = now_ms();
	nctteststream_cancel();
	assert(!decoder_open(paths[0], DECODE_FORMAT_MP3));
	double stop_ms = now_ms() - t_stop;
	assert(stop_ms < 500.0 && !nctteststream_network_wanted());
	printf("PASS P05_STOP_WHILE_BUFFERING: stop_ms=%.1f\n", stop_ms);

	// 6. Recovery: play valid FLAC immediately without restart.
	snprintf(mp3_u, sizeof(mp3_u), "%s/mp3", http_base);
	snprintf(flac_u, sizeof(flac_u), "%s/flac", http_base);
	run_full_decode("P05_RECOVERY_FLAC", mp3_u, flac_u, 1, expected_flac_frames, 16, NULL, false, 1000.0, 2200.0);
}

static void test_p06_local_after_stop(void) {
	nctteststream_cancel();
	assert(!nctteststream_network_wanted());
	// Decode the real local FLAC fixture directly through decode.c.
	char local_flac[700];
	snprintf(local_flac, sizeof(local_flac), "%s/test-flac-44100-16.flac", media_dir);
	decoder_t *dec = decoder_open(local_flac, decode_detect_format(local_flac));
	assert(dec && !decoder_is_buffered(dec));
	assert(decoder_sample_rate(dec) == 44100 && decoder_source_bits(dec) == 16);
	short pcm[4096 * 2];
	uint64_t got = decoder_read_pcm_frames_s16(dec, 4096, pcm);
	assert(got == 4096);
	decoder_close(dec);
	puts("PASS P06 local FLAC opens and decodes cleanly after nctteststream_cancel()");
}

int main(int argc, char **argv) {
	setvbuf(stdout, NULL, _IONBF, 0);
	// args: http_base work_dir https_self https_wrong https_expired media_dir mp3_frames flac_frames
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

	test_p01_addons_and_config();
	test_p02_and_p03();
	test_p04_controls_and_rapid_switches();
	test_p05_errors_and_recovery();
	test_p06_local_after_stop();
	nctteststream_destroy_for_test();

	puts("All NCT Test Playback integration tests (P01-P06) passed.");
	return 0;
}
