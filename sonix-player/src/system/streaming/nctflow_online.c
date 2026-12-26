#include "nctflow_online.h"

#include "src/system/core/config.h"
#include "src/system/core/json.h"
#include "src/system/net/http.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define NCTFLOW_API_BODY_LIMIT (256 * 1024)
#define NCTFLOW_API_TIMEOUT 12
#define NCTFLOW_SESSION_FILE_MAX 4096
// 2024-01-01T00:00:00Z: earlier device wall clocks are treated as unsynced.
#define NCTFLOW_MIN_VALID_EPOCH 1704067200LL

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t session_io_lock = PTHREAD_MUTEX_INITIALIZER;

static nctflow_account_status_t account_state = {.state = NCTFLOW_ACCT_UNAVAILABLE};
static char session_token[NCTFLOW_TOKEN_MAX];
static char session_path[640];
static char card_root[512];
static unsigned inflight_count;
static bool login_inflight;
static bool quality_loaded;
static nctflow_quality_t cached_quality = NCTFLOW_QUALITY_PREFER_FLAC_320;

static bool test_cfg_active;
static char cfg_api_base[256];
static char cfg_allowed_cdn_host[256];
static bool cfg_allow_http_loopback;
static bool cfg_allow_relaxed_tls_for_test;
static char cfg_session_dir[512];
static bool cfg_force_ram_only;
static int64_t cfg_now_override;
static bool cfg_fail_session_save;

int64_t nctflow_online_now(void) {
	pthread_mutex_lock(&lock);
	int64_t now = (test_cfg_active && cfg_now_override > 0) ? cfg_now_override : (int64_t)time(NULL);
	pthread_mutex_unlock(&lock);
	return now;
}

nctflow_exp_status_t nctflow_check_expiry(int64_t expires_at, int64_t now_sec) {
	if (expires_at <= 0) {
		return NCTFLOW_EXP_UNKNOWN;
	}
	if (now_sec < NCTFLOW_MIN_VALID_EPOCH) {
		return NCTFLOW_EXP_CLOCK_UNSYNCED;
	}
	if (now_sec >= expires_at) {
		return NCTFLOW_EXP_EXPIRED;
	}
	return NCTFLOW_EXP_VALID;
}

void nctflow_secure_zero(void *ptr, size_t len) {
	if (!ptr || !len) {
		return;
	}
	volatile unsigned char *p = (volatile unsigned char *)ptr;
	while (len--) {
		*p++ = 0;
	}
}

static void set_err(char *out, size_t size, const char *msg) {
	if (out && size) {
		snprintf(out, size, "%s", msg ? msg : "");
	}
}

static bool has_prefix_ci(const char *path, const char *prefix) {
	size_t n = strlen(prefix);
	return n > 0 && strncasecmp(path, prefix, n) == 0 &&
		   (path[n] == '\0' || path[n] == '/' || path[n] == '\\');
}

static bool is_sd_path_locked(const char *path) {
	if (!path || !path[0]) {
		return true;
	}
	if (has_prefix_ci(path, "/mnt/sd") || has_prefix_ci(path, "/mnt/sdcard") ||
		has_prefix_ci(path, "/sdcard")) {
		return true;
	}
	if (card_root[0] && has_prefix_ci(path, card_root)) {
		return true;
	}
	return false;
}

static void build_session_path_ex_locked(char *out, size_t out_size, bool ignore_ram_only) {
	out[0] = '\0';
	if (!ignore_ram_only && test_cfg_active && cfg_force_ram_only) {
		return;
	}
	char dir[560];
	dir[0] = '\0';
	if (test_cfg_active && cfg_session_dir[0]) {
		if (snprintf(dir, sizeof(dir), "%s", cfg_session_dir) >= (int)sizeof(dir)) {
			return;
		}
	} else {
		const char *cp = config_path();
		if (!cp || !cp[0] || strlen(cp) >= sizeof(dir)) {
			return;
		}
		snprintf(dir, sizeof(dir), "%s", cp);
		char *slash = strrchr(dir, '/');
		char *bslash = strrchr(dir, '\\');
		if (bslash && (!slash || bslash > slash)) {
			slash = bslash;
		}
		if (!slash) {
			return;
		}
		*slash = '\0';
	}
	size_t dlen = strlen(dir);
	while (dlen > 1 && (dir[dlen - 1] == '/' || dir[dlen - 1] == '\\')) {
		dir[--dlen] = '\0';
	}
	if (!dir[0] || is_sd_path_locked(dir)) {
		return;
	}
	if (snprintf(out, out_size, "%s/%s", dir, NCTFLOW_SESSION_FILENAME) >= (int)out_size) {
		out[0] = '\0';
		return;
	}
	if (is_sd_path_locked(out)) {
		out[0] = '\0';
	}
}

static void build_session_path_locked(void) {
	build_session_path_ex_locked(session_path, sizeof(session_path), false);
}

static bool write_json_str(FILE *f, const char *s) {
	if (fputc('"', f) == EOF) {
		return false;
	}
	for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
		if (*p == '"' || *p == '\\') {
			if (fputc('\\', f) == EOF || fputc(*p, f) == EOF) {
				return false;
			}
		} else if (*p < 32) {
			if (fprintf(f, "\\u%04x", *p) < 0) {
				return false;
			}
		} else if (fputc(*p, f) == EOF) {
			return false;
		}
	}
	return fputc('"', f) != EOF;
}

static bool write_json_body_append(char *buf, size_t cap, size_t *used, const char *s) {
	size_t n = strlen(s);
	if (*used + n >= cap) {
		return false;
	}
	memcpy(buf + *used, s, n);
	*used += n;
	buf[*used] = '\0';
	return true;
}

static bool write_json_body_str(char *buf, size_t cap, size_t *used, const char *s) {
	if (!write_json_body_append(buf, cap, used, "\"")) {
		return false;
	}
	for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
		char esc[8];
		if (*p == '"' || *p == '\\') {
			esc[0] = '\\';
			esc[1] = (char)*p;
			esc[2] = '\0';
		} else if (*p < 32) {
			snprintf(esc, sizeof(esc), "\\u%04x", *p);
		} else {
			esc[0] = (char)*p;
			esc[1] = '\0';
		}
		if (!write_json_body_append(buf, cap, used, esc)) {
			return false;
		}
	}
	return write_json_body_append(buf, cap, used, "\"");
}

static bool save_session_file(const char *path, const char *token, const char *display_name, int64_t session_exp) {
	if (!path || !path[0] || !token || !token[0]) {
		return false;
	}
	char tmp[700];
	if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp)) {
		return false;
	}
	int flags = O_WRONLY | O_CREAT | O_TRUNC;
#ifdef O_NOFOLLOW
	flags |= O_NOFOLLOW;
#endif
#ifdef O_CLOEXEC
	flags |= O_CLOEXEC;
#endif
	int fd = open(tmp, flags, 0600);
	if (fd < 0) {
		return false;
	}
	if (fchmod(fd, 0600) != 0) {
		close(fd);
		unlink(tmp);
		return false;
	}
	FILE *f = fdopen(fd, "w");
	if (!f) {
		close(fd);
		unlink(tmp);
		return false;
	}
	// Never persist password, phone number, or media URLs.
	bool ok = fputs("{\"version\":1,\"token\":", f) >= 0 &&
			  write_json_str(f, token) &&
			  fputs(",\"displayName\":", f) >= 0 &&
			  write_json_str(f, display_name ? display_name : "") &&
			  fprintf(f, ",\"sessionExp\":%lld}\n", (long long)session_exp) > 0;
	if (fflush(f) != 0 || fsync(fd) != 0) {
		ok = false;
	}
	if (fclose(f) != 0) {
		ok = false;
	}
	if (ok) {
		ok = rename(tmp, path) == 0;
	}
	if (!ok) {
		unlink(tmp);
	}
	return ok;
}

static void remove_session_file(const char *path) {
	if (path && path[0]) {
		unlink(path);
	}
}

static bool load_session_file(const char *path, char *token_out, size_t token_size,
							  char *name_out, size_t name_size, int64_t *exp_out) {
	token_out[0] = '\0';
	name_out[0] = '\0';
	*exp_out = 0;
	if (!path || !path[0]) {
		return false;
	}
	int flags = O_RDONLY;
#ifdef O_NOFOLLOW
	flags |= O_NOFOLLOW;
#endif
#ifdef O_CLOEXEC
	flags |= O_CLOEXEC;
#endif
	int fd = open(path, flags);
	if (fd < 0) {
		return false;
	}
	struct stat st;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > NCTFLOW_SESSION_FILE_MAX) {
		close(fd);
		return false;
	}
	char buf[NCTFLOW_SESSION_FILE_MAX + 1];
	size_t total = 0;
	while (total < (size_t)st.st_size && total < NCTFLOW_SESSION_FILE_MAX) {
		ssize_t n = read(fd, buf + total, sizeof(buf) - 1 - total);
		if (n <= 0) {
			break;
		}
		total += (size_t)n;
	}
	close(fd);
	if (total == 0 || memchr(buf, '\0', total) != NULL) {
		nctflow_secure_zero(buf, sizeof(buf));
		return false;
	}
	buf[total] = '\0';

	bool ok = false;
	json_doc_t doc;
	if (json_parse_limited(buf, &doc, 64)) {
		int root = json_root(&doc);
		long ver = json_obj_long(&doc, root, "version", 0);
		if (ver == 1 &&
			json_str_exact(&doc, json_get(&doc, root, "token"), token_out, token_size) &&
			token_out[0] != '\0') {
			json_str(&doc, json_get(&doc, root, "displayName"), name_out, name_size);
			*exp_out = (int64_t)json_obj_llong(&doc, root, "sessionExp", 0);
			ok = true;
		}
		json_free(&doc);
	}
	if (!ok) {
		nctflow_secure_zero(token_out, token_size);
		name_out[0] = '\0';
		*exp_out = 0;
	}
	nctflow_secure_zero(buf, sizeof(buf));
	return ok;
}

static bool is_loopback_host(const char *host) {
	return host && (strcasecmp(host, "127.0.0.1") == 0 || strcasecmp(host, "localhost") == 0);
}

static bool parse_url_origin(const char *raw, char *host_out, size_t host_size, int *port_out, bool *secure_out) {
	if (!raw || !host_out || !host_size || !port_out || !secure_out) {
		return false;
	}
	bool secure = strncasecmp(raw, "https://", 8) == 0;
	if (!secure && strncasecmp(raw, "http://", 7) != 0) {
		return false;
	}
	const char *auth = raw + (secure ? 8 : 7);
	const char *end = auth + strcspn(auth, "/?#");
	if (end == auth || memchr(auth, '@', (size_t)(end - auth)) != NULL) {
		return false;
	}
	const char *colon = memchr(auth, ':', (size_t)(end - auth));
	const char *host_end = colon ? colon : end;
	size_t hlen = (size_t)(host_end - auth);
	if (hlen == 0 || hlen >= host_size) {
		return false;
	}
	for (size_t i = 0; i < hlen; i++) {
		unsigned char c = (unsigned char)auth[i];
		if (!isalnum(c) && c != '.' && c != '-' && c != '_') {
			return false;
		}
	}
	memcpy(host_out, auth, hlen);
	host_out[hlen] = '\0';
	int port = secure ? 443 : 80;
	if (colon) {
		if (colon + 1 >= end) {
			return false;
		}
		unsigned p = 0;
		for (const char *c = colon + 1; c < end; c++) {
			if (*c < '0' || *c > '9') {
				return false;
			}
			p = p * 10 + (unsigned)(*c - '0');
			if (p > 65535) {
				return false;
			}
		}
		if (p == 0) {
			return false;
		}
		port = (int)p;
	}
	*port_out = port;
	*secure_out = secure;
	return true;
}

static bool validate_media_url(const char *raw, bool allow_http_loopback, char *out, size_t out_size,
							   char *host_out, size_t host_size) {
	if (out && out_size) {
		out[0] = '\0';
	}
	if (host_out && host_size) {
		host_out[0] = '\0';
	}
	if (!raw || !out || out_size < 12) {
		return false;
	}
	size_t len = strnlen(raw, out_size);
	if (len == 0 || len >= out_size || len >= NCTFLOW_URL_MAX) {
		return false;
	}
	for (size_t i = 0; i < len; i++) {
		unsigned char c = (unsigned char)raw[i];
		if (isspace(c) || c < 32 || c == 127 || c == '\\' || c == '#') {
			return false;
		}
	}
	char host[256];
	int port = 0;
	bool secure = false;
	if (!parse_url_origin(raw, host, sizeof(host), &port, &secure)) {
		return false;
	}
	if (!secure && !(allow_http_loopback && is_loopback_host(host))) {
		return false;
	}
	memcpy(out, raw, len + 1);
	if (host_out && host_size) {
		snprintf(host_out, host_size, "%s", host);
	}
	return true;
}

static bool is_manifest_url(const char *url) {
	if (!url || !url[0]) {
		return false;
	}
	size_t path_len = strcspn(url, "?#");
	if (path_len >= 5 && strncasecmp(url + path_len - 5, ".m3u8", 5) == 0) {
		return true;
	}
	if (path_len >= 4 && strncasecmp(url + path_len - 4, ".mpd", 4) == 0) {
		return true;
	}
	return false;
}

static bool is_manifest_mime(const char *mime) {
	if (!mime || !mime[0]) {
		return false;
	}
	char lower[96];
	size_t i = 0;
	for (; mime[i] && mime[i] != ';' && i + 1 < sizeof(lower); i++) {
		lower[i] = (char)tolower((unsigned char)mime[i]);
	}
	lower[i] = '\0';
	return strstr(lower, "mpegurl") != NULL || strstr(lower, "dash+xml") != NULL;
}

static bool has_valid_track_key(const char *key) {
	if (!key || !key[0]) {
		return false;
	}
	size_t n = strnlen(key, 65);
	if (n == 0 || n >= 64) {
		return false;
	}
	for (size_t i = 0; i < n; i++) {
		unsigned char c = (unsigned char)key[i];
		if (!isalnum(c) && c != '_' && c != '-') {
			return false;
		}
	}
	return true;
}

bool nctflow_normalize_vn_phone(const char *raw, char *out, size_t out_size) {
	if (out && out_size) {
		out[0] = '\0';
	}
	if (!raw || !out || out_size < 12) {
		return false;
	}
	while (*raw && isspace((unsigned char)*raw)) {
		raw++;
	}
	size_t rlen = strlen(raw);
	while (rlen > 0 && isspace((unsigned char)raw[rlen - 1])) {
		rlen--;
	}
	if (rlen == 0 || rlen >= 32) {
		return false;
	}
	char digits[24];
	size_t d = 0;
	bool saw_plus = false;
	for (size_t i = 0; i < rlen; i++) {
		char c = raw[i];
		if (c == '+') {
			if (i != 0 || saw_plus) {
				return false;
			}
			saw_plus = true;
		} else if (c == ' ' || c == '-') {
			continue;
		} else if (c >= '0' && c <= '9') {
			if (d + 1 >= sizeof(digits)) {
				return false;
			}
			digits[d++] = c;
		} else {
			return false;
		}
	}
	digits[d] = '\0';
	const char *nat = NULL;
	if (saw_plus) {
		if (d == 11 && strncmp(digits, "84", 2) == 0) {
			nat = digits + 2;
		} else {
			return false;
		}
	} else if (d == 10 && digits[0] == '0') {
		nat = digits + 1;
	} else if (d == 11 && strncmp(digits, "84", 2) == 0) {
		nat = digits + 2;
	} else {
		return false;
	}
	// Vietnam mobile prefixes: 3, 5, 7, 8, 9 followed by 8 digits.
	if (strlen(nat) != 9 || (nat[0] != '3' && nat[0] != '5' && nat[0] != '7' && nat[0] != '8' && nat[0] != '9')) {
		return false;
	}
	if (snprintf(out, out_size, "84%s", nat) >= (int)out_size) {
		out[0] = '\0';
		return false;
	}
	return true;
}

const char *nctflow_acct_state_key(nctflow_acct_state_t state) {
	switch (state) {
	case NCTFLOW_ACCT_SIGNED_OUT:
		return "nctflow_state_signed_out";
	case NCTFLOW_ACCT_BUSY:
		return "loading";
	case NCTFLOW_ACCT_UNAVAILABLE:
		return "nctflow_service_unavailable";
	case NCTFLOW_ACCT_SESSION_UNVERIFIED:
		return "nctflow_state_unverified";
	case NCTFLOW_ACCT_SESSION_EXPIRED:
		return "nctflow_state_expired";
	case NCTFLOW_ACCT_VIP_FOUNDER:
		return "nctflow_state_founder";
	case NCTFLOW_ACCT_VIP_FLOW:
		return "nctflow_state_flow_vip";
	case NCTFLOW_ACCT_NO_ENTITLEMENT:
		return "nctflow_no_entitlement";
	case NCTFLOW_ACCT_ENTITLEMENT_UNVERIFIED:
		return "nctflow_entitlement_unverified";
	case NCTFLOW_ACCT_OTP_REQUIRED:
		return "nctflow_err_otp_required";
	case NCTFLOW_ACCT_DEVICE_LIMIT:
		return "nctflow_err_device_limit";
	case NCTFLOW_ACCT_CLOCK_SKEW:
		return "nctflow_err_clock_skew";
	case NCTFLOW_ACCT_SESSION_REVOKED:
		return "nctflow_err_session_revoked";
	case NCTFLOW_ACCT_TRANSIENT_ERROR:
		return "nctflow_err_network";
	default:
		return "nctflow_service_unavailable";
	}
}

const char *nctflow_acct_short_key(nctflow_acct_state_t state) {
	switch (state) {
	case NCTFLOW_ACCT_SIGNED_OUT:
		return "nctflow_short_signed_out";
	case NCTFLOW_ACCT_BUSY:
		return "loading";
	case NCTFLOW_ACCT_UNAVAILABLE:
		return "nctflow_short_unavailable";
	case NCTFLOW_ACCT_SESSION_UNVERIFIED:
	case NCTFLOW_ACCT_ENTITLEMENT_UNVERIFIED:
		return "nctflow_short_unverified";
	case NCTFLOW_ACCT_SESSION_EXPIRED:
		return "nctflow_state_expired";
	case NCTFLOW_ACCT_VIP_FOUNDER:
		return "nctflow_short_founder";
	case NCTFLOW_ACCT_VIP_FLOW:
		return "nctflow_short_flow_vip";
	case NCTFLOW_ACCT_NO_ENTITLEMENT:
		return "nctflow_short_no_vip";
	case NCTFLOW_ACCT_OTP_REQUIRED:
	case NCTFLOW_ACCT_DEVICE_LIMIT:
	case NCTFLOW_ACCT_CLOCK_SKEW:
	case NCTFLOW_ACCT_SESSION_REVOKED:
	case NCTFLOW_ACCT_TRANSIENT_ERROR:
		return "nctflow_short_error";
	default:
		return "nctflow_short_unavailable";
	}
}

void nctflow_online_set_card_root(const char *sd_root) {
	pthread_mutex_lock(&lock);
	if (sd_root && sd_root[0]) {
		snprintf(card_root, sizeof(card_root), "%s", sd_root);
	} else {
		card_root[0] = '\0';
	}
	pthread_mutex_unlock(&lock);
}

static bool has_api_base_locked(void) {
	return test_cfg_active && cfg_api_base[0] != '\0';
}

bool nctflow_online_configured(void) {
	pthread_mutex_lock(&lock);
	bool ok = has_api_base_locked();
	pthread_mutex_unlock(&lock);
	return ok;
}

bool nctflow_online_busy(void) {
	pthread_mutex_lock(&lock);
	bool b = inflight_count > 0 || login_inflight;
	pthread_mutex_unlock(&lock);
	return b;
}

bool nctflow_online_has_entitlement(void) {
	pthread_mutex_lock(&lock);
	bool ok = account_state.has_session &&
			  (account_state.state == NCTFLOW_ACCT_VIP_FOUNDER || account_state.state == NCTFLOW_ACCT_VIP_FLOW);
	pthread_mutex_unlock(&lock);
	return ok;
}

void nctflow_online_status(nctflow_account_status_t *out) {
	if (!out) {
		return;
	}
	pthread_mutex_lock(&lock);
	*out = account_state;
	if (login_inflight) {
		out->state = NCTFLOW_ACCT_BUSY;
	}
	pthread_mutex_unlock(&lock);
}

static nctflow_quality_t clamp_quality(long v) {
	if (v == NCTFLOW_QUALITY_MP3_320 || v == NCTFLOW_QUALITY_FLAC_ONLY ||
		v == NCTFLOW_QUALITY_PREFER_FLAC_320) {
		return (nctflow_quality_t)v;
	}
	return NCTFLOW_QUALITY_PREFER_FLAC_320;
}

nctflow_quality_t nctflow_online_quality(void) {
	pthread_mutex_lock(&lock);
	if (!quality_loaded) {
		cached_quality = clamp_quality(config_get_int("nctflow", "quality", NCTFLOW_QUALITY_PREFER_FLAC_320));
		quality_loaded = true;
	}
	nctflow_quality_t q = cached_quality;
	pthread_mutex_unlock(&lock);
	return q;
}

void nctflow_online_set_quality(nctflow_quality_t q) {
	q = clamp_quality((long)q);
	pthread_mutex_lock(&lock);
	cached_quality = q;
	quality_loaded = true;
	pthread_mutex_unlock(&lock);
	config_set_int("nctflow", "quality", (long)q);
	config_save();
}

void nctflow_online_init(void) {
	pthread_mutex_lock(&lock);
	build_session_path_locked();
	char path_copy[sizeof(session_path)];
	snprintf(path_copy, sizeof(path_copy), "%s", session_path);
	bool configured = has_api_base_locked();
	bool ram_only = test_cfg_active && cfg_force_ram_only;
	cached_quality = clamp_quality(config_get_int("nctflow", "quality", NCTFLOW_QUALITY_PREFER_FLAC_320));
	quality_loaded = true;
	pthread_mutex_unlock(&lock);

	char loaded_tok[NCTFLOW_TOKEN_MAX];
	char loaded_name[64];
	int64_t loaded_exp = 0;
	bool have = false;
	if (!ram_only && path_copy[0]) {
		pthread_mutex_lock(&session_io_lock);
		have = load_session_file(path_copy, loaded_tok, sizeof(loaded_tok), loaded_name, sizeof(loaded_name), &loaded_exp);
		pthread_mutex_unlock(&session_io_lock);
	}

	int64_t now_ts = nctflow_online_now();
	bool remove_expired = false;

	pthread_mutex_lock(&lock);
	nctflow_secure_zero(session_token, sizeof(session_token));
	memset(&account_state, 0, sizeof(account_state));
	account_state.auth_generation++;
	if (!account_state.auth_generation) {
		account_state.auth_generation = 1;
	}
	if (have) {
		nctflow_exp_status_t exp_st = nctflow_check_expiry(loaded_exp, now_ts);
		if (exp_st == NCTFLOW_EXP_EXPIRED) {
			remove_expired = true;
			account_state.store_mode = NCTFLOW_STORE_NONE;
			account_state.state = configured ? NCTFLOW_ACCT_SESSION_EXPIRED : NCTFLOW_ACCT_UNAVAILABLE;
			snprintf(account_state.error_key, sizeof(account_state.error_key), "%s",
					 configured ? "nctflow_state_expired" : "nctflow_service_unavailable");
		} else {
			snprintf(session_token, sizeof(session_token), "%s", loaded_tok);
			snprintf(account_state.display_name, sizeof(account_state.display_name), "%s", loaded_name);
			account_state.has_session = true;
			account_state.session_expires_at = loaded_exp;
			account_state.store_mode = NCTFLOW_STORE_INTERNAL_0600;
			if (!configured) {
				account_state.state = NCTFLOW_ACCT_UNAVAILABLE;
				snprintf(account_state.error_key, sizeof(account_state.error_key), "nctflow_service_unavailable");
			} else if (exp_st == NCTFLOW_EXP_CLOCK_UNSYNCED) {
				account_state.state = NCTFLOW_ACCT_CLOCK_SKEW;
				snprintf(account_state.error_key, sizeof(account_state.error_key), "nctflow_err_clock_skew");
			} else {
				// Loaded sessions MUST be re-verified with the server before granting access.
				account_state.state = NCTFLOW_ACCT_SESSION_UNVERIFIED;
				snprintf(account_state.error_key, sizeof(account_state.error_key), "nctflow_state_unverified");
			}
		}
	} else {
		account_state.store_mode = (ram_only || !path_copy[0]) ? NCTFLOW_STORE_RAM_ONLY : NCTFLOW_STORE_NONE;
		account_state.state = configured ? NCTFLOW_ACCT_SIGNED_OUT : NCTFLOW_ACCT_UNAVAILABLE;
		snprintf(account_state.error_key, sizeof(account_state.error_key), "%s",
				 configured ? "" : "nctflow_service_unavailable");
	}
	pthread_mutex_unlock(&lock);
	if (remove_expired && path_copy[0]) {
		pthread_mutex_lock(&session_io_lock);
		remove_session_file(path_copy);
		pthread_mutex_unlock(&session_io_lock);
	}
	nctflow_secure_zero(loaded_tok, sizeof(loaded_tok));
}

static bool build_api_url(const char *base, const char *path, char *out, size_t out_size) {
	if (!base || !base[0] || !path || !out || !out_size) {
		return false;
	}
	int n = snprintf(out, out_size, "%s%s", base, path);
	return n > 0 && (size_t)n < out_size;
}

static bool do_api_json(const char *url, const char *method, const char *body, const char *token,
						bool allow_http_loopback, bool allow_relaxed_tls, char **resp_out, int *status_out) {
	*resp_out = NULL;
	*status_out = 0;

	char host[256];
	int port = 0;
	bool secure = false;
	if (!parse_url_origin(url, host, sizeof(host), &port, &secure)) {
		return false;
	}
	if (!secure && !(allow_http_loopback && is_loopback_host(host))) {
		return false;
	}

	char hdrs[NCTFLOW_TOKEN_MAX + 64];
	hdrs[0] = '\0';
	if (token && token[0]) {
		if (snprintf(hdrs, sizeof(hdrs), "Authorization: Bearer %s\r\n", token) >= (int)sizeof(hdrs)) {
			nctflow_secure_zero(hdrs, sizeof(hdrs));
			return false;
		}
	}

	// Uses default HTTP_USER_AGENT ("SonixPlayer/1.0") -- never impersonates Android.
	// Auth requests always block cross-origin redirects (incl. 307/308 POST body)
	// and require strict TLS regardless of global [network] tls_verify.
	http_req_t req = {
		.method = method,
		.extra_headers = hdrs[0] ? hdrs : NULL,
		.body = body,
		.content_type = body ? "application/json" : NULL,
		.want_error_body = true,
		.allow_empty_body = true,
		.no_https_downgrade = true,
		.no_cross_origin_redirect = true,
		.require_strict_tls = !allow_relaxed_tls,
	};
	bool ok = http_request(url, &req, resp_out, NULL, NCTFLOW_API_BODY_LIMIT, NCTFLOW_API_TIMEOUT, status_out);
	nctflow_secure_zero(hdrs, sizeof(hdrs));
	return ok;
}

static void clear_session_locked(nctflow_acct_state_t next_state, const char *err_key, char *path_out, size_t path_size) {
	nctflow_secure_zero(session_token, sizeof(session_token));
	account_state.auth_generation++;
	if (!account_state.auth_generation) {
		account_state.auth_generation = 1;
	}
	account_state.has_session = false;
	account_state.founder_verdict = NCTFLOW_VERDICT_UNVERIFIED;
	account_state.founder_verified = false;
	account_state.founder_no = 0;
	account_state.flow_vip_verdict = NCTFLOW_VERDICT_UNVERIFIED;
	account_state.flow_vip_verified = false;
	account_state.session_expires_at = 0;
	account_state.entitlement_checked_at = 0;
	account_state.display_name[0] = '\0';
	account_state.state = next_state;
	snprintf(account_state.error_key, sizeof(account_state.error_key), "%s", err_key ? err_key : "");
	if (path_out && path_size) {
		build_session_path_ex_locked(path_out, path_size, true);
	}
}

static bool extract_error_code(const char *body, char *out, size_t size) {
	out[0] = '\0';
	if (!body || !body[0]) {
		return false;
	}
	json_doc_t doc;
	if (!json_parse_limited(body, &doc, 128)) {
		return false;
	}
	int root = json_root(&doc);
	bool got = json_obj_str(&doc, root, "code", out, size) ||
			   json_obj_str(&doc, root, "error", out, size);
	if (!got) {
		int err_obj = json_get(&doc, root, "data");
		got = err_obj >= 0 && json_obj_str(&doc, err_obj, "code", out, size);
	}
	json_free(&doc);
	return got && out[0] != '\0';
}

static void classify_auth_failure(int status, const char *body, nctflow_acct_state_t *state_out, const char **key_out) {
	char code[64];
	extract_error_code(body, code, sizeof(code));
	if (strcasecmp(code, "OTP_REQUIRED") == 0 || strcasecmp(code, "2FA_REQUIRED") == 0) {
		*state_out = NCTFLOW_ACCT_OTP_REQUIRED;
		*key_out = "nctflow_err_otp_required";
		return;
	}
	if (strcasecmp(code, "DEVICE_LIMIT") == 0) {
		*state_out = NCTFLOW_ACCT_DEVICE_LIMIT;
		*key_out = "nctflow_err_device_limit";
		return;
	}
	if (strcasecmp(code, "CLOCK_SKEW") == 0) {
		*state_out = NCTFLOW_ACCT_CLOCK_SKEW;
		*key_out = "nctflow_err_clock_skew";
		return;
	}
	if (strcasecmp(code, "SESSION_REVOKED") == 0 || strcasecmp(code, "LOGGED_OUT_ELSEWHERE") == 0 ||
		strcasecmp(code, "SESSION_CHANGED") == 0) {
		*state_out = NCTFLOW_ACCT_SESSION_REVOKED;
		*key_out = "nctflow_err_session_revoked";
		return;
	}
	if (status == 401 || strcasecmp(code, "INVALID_CREDENTIALS") == 0) {
		*state_out = NCTFLOW_ACCT_SIGNED_OUT;
		*key_out = "nctflow_err_bad_credentials";
		return;
	}
	*state_out = NCTFLOW_ACCT_TRANSIENT_ERROR;
	*key_out = "nctflow_err_network";
}

static bool json_obj_strict_bool(const json_doc_t *doc, int obj, const char *key, bool *out) {
	int tok = json_get(doc, obj, key);
	if (tok < 0 || doc->toks[tok].type != JSON_BOOL) {
		return false;
	}
	if (out) {
		*out = json_bool(doc, tok, false);
	}
	return true;
}

static bool json_obj_strict_pos_int(const json_doc_t *doc, int obj, const char *key, int *out) {
	int tok = json_get(doc, obj, key);
	if (tok < 0 || doc->toks[tok].type != JSON_NUMBER) {
		return false;
	}
	int start = doc->toks[tok].start;
	int end = doc->toks[tok].end;
	if (end <= start || end - start >= 16) {
		return false;
	}
	char num[16];
	memcpy(num, doc->text + start, (size_t)(end - start));
	num[end - start] = '\0';
	for (int i = 0; i < end - start; i++) {
		if (!isdigit((unsigned char)num[i])) {
			return false;
		}
	}
	long v = strtol(num, NULL, 10);
	if (v <= 0 || v > 100000000) {
		return false;
	}
	if (out) {
		*out = (int)v;
	}
	return true;
}

static bool check_bool_flag_strict(const json_doc_t *doc, int obj, const char *key, bool *val_out, bool *bad_type_out) {
	int tok = json_get(doc, obj, key);
	if (tok < 0) {
		return false;
	}
	if (doc->toks[tok].type != JSON_BOOL) {
		if (bad_type_out) {
			*bad_type_out = true;
		}
		return false;
	}
	if (val_out) {
		*val_out = json_bool(doc, tok, false);
	}
	return true;
}

static bool verify_session_internal(unsigned expected_gen, const char *api_base, bool allow_http_loopback,
									bool allow_relaxed_tls, const char *token, char *error_out, size_t error_size) {
	char url[384];
	char *resp = NULL;
	int status = 0;

	// 1. Account profile & session validity check.
	// NOTE: JSON fields below (displayName, sessionExpiresAt, loggedOutElsewhere,
	// sessionChanged, earlyUser, founderNo, flowVip, grantActive) belong to the
	// local test mock contract, not a confirmed production NCT Flow API schema.
	if (!build_api_url(api_base, "/v1/user/account/info", url, sizeof(url))) {
		set_err(error_out, error_size, "nctflow_err_network");
		return false;
	}
	bool ok = do_api_json(url, "GET", NULL, token, allow_http_loopback, allow_relaxed_tls, &resp, &status);
	if (!ok || status >= 500 || status == 0) {
		free(resp);
		pthread_mutex_lock(&lock);
		if (account_state.auth_generation == expected_gen && account_state.has_session) {
			// NEVER log out on a single network error or 5xx.
			if (account_state.state == NCTFLOW_ACCT_SESSION_UNVERIFIED) {
				snprintf(account_state.error_key, sizeof(account_state.error_key), "nctflow_err_network");
			} else {
				account_state.state = NCTFLOW_ACCT_TRANSIENT_ERROR;
				snprintf(account_state.error_key, sizeof(account_state.error_key), "nctflow_err_network");
			}
		}
		pthread_mutex_unlock(&lock);
		set_err(error_out, error_size, "nctflow_err_network");
		return false;
	}
	if (status == 401 || status == 403) {
		char code[64];
		extract_error_code(resp, code, sizeof(code));
		free(resp);
		bool revoked = (status == 401 || strcasecmp(code, "SESSION_REVOKED") == 0 ||
						strcasecmp(code, "LOGGED_OUT_ELSEWHERE") == 0 ||
						strcasecmp(code, "SESSION_CHANGED") == 0);
		if (revoked) {
			char spath[sizeof(session_path)] = "";
			pthread_mutex_lock(&lock);
			if (account_state.auth_generation == expected_gen) {
				clear_session_locked(NCTFLOW_ACCT_SESSION_REVOKED, "nctflow_err_session_revoked", spath, sizeof(spath));
			}
			pthread_mutex_unlock(&lock);
			if (spath[0]) {
				pthread_mutex_lock(&session_io_lock);
				remove_session_file(spath);
				pthread_mutex_unlock(&session_io_lock);
			}
			set_err(error_out, error_size, "nctflow_err_session_revoked");
			return false;
		}
		set_err(error_out, error_size, "nctflow_err_network");
		return false;
	}

	char display_name[64] = "";
	int64_t session_exp = 0;
	bool logged_out_elsewhere = false;
	json_doc_t doc;
	if (!resp || !json_parse_limited(resp, &doc, 256)) {
		free(resp);
		set_err(error_out, error_size, "nctflow_err_network");
		return false;
	}
	int root = json_root(&doc);
	int data = json_get(&doc, root, "data");
	if (data < 0) {
		data = root;
	}
	logged_out_elsewhere = json_obj_bool(&doc, data, "loggedOutElsewhere", false) ||
						   json_obj_bool(&doc, data, "sessionChanged", false);
	json_obj_str(&doc, data, "displayName", display_name, sizeof(display_name));
	session_exp = (int64_t)json_obj_llong(&doc, data, "sessionExpiresAt", 0);
	json_free(&doc);
	free(resp);
	resp = NULL;

	if (logged_out_elsewhere) {
		char spath[sizeof(session_path)] = "";
		pthread_mutex_lock(&lock);
		if (account_state.auth_generation == expected_gen) {
			clear_session_locked(NCTFLOW_ACCT_SESSION_REVOKED, "nctflow_err_session_revoked", spath, sizeof(spath));
		}
		pthread_mutex_unlock(&lock);
		if (spath[0]) {
			pthread_mutex_lock(&session_io_lock);
			remove_session_file(spath);
			pthread_mutex_unlock(&session_io_lock);
		}
		set_err(error_out, error_size, "nctflow_err_session_revoked");
		return false;
	}

	// Check server-supplied session expiry immediately.
	if (session_exp > 0) {
		nctflow_exp_status_t exp_st = nctflow_check_expiry(session_exp, nctflow_online_now());
		if (exp_st == NCTFLOW_EXP_EXPIRED) {
			char spath[sizeof(session_path)] = "";
			pthread_mutex_lock(&lock);
			if (account_state.auth_generation == expected_gen) {
				clear_session_locked(NCTFLOW_ACCT_SESSION_EXPIRED, "nctflow_state_expired", spath, sizeof(spath));
			}
			pthread_mutex_unlock(&lock);
			if (spath[0]) {
				pthread_mutex_lock(&session_io_lock);
				remove_session_file(spath);
				pthread_mutex_unlock(&session_io_lock);
			}
			set_err(error_out, error_size, "nctflow_state_expired");
			return false;
		}
	}

	// 2. Separate founder check (/v1/vip/early, test mock contract).
	// Missing, wrong-type, malformed, or failed responses stay UNVERIFIED
	// rather than being collapsed into DENIED ("No VIP").
	nctflow_verdict_t founder_verdict = NCTFLOW_VERDICT_UNVERIFIED;
	int founder_no = 0;
	if (build_api_url(api_base, "/v1/vip/early", url, sizeof(url))) {
		if (do_api_json(url, "GET", NULL, token, allow_http_loopback, allow_relaxed_tls, &resp, &status) &&
			status == 200 && resp) {
			if (json_parse_limited(resp, &doc, 128)) {
				int r = json_root(&doc);
				int d = json_get(&doc, r, "data");
				if (d < 0) {
					d = r;
				}
				if (d >= 0 && doc.toks[d].type == JSON_OBJECT) {
					bool early = false;
					if (json_obj_strict_bool(&doc, d, "earlyUser", &early)) {
						if (!early) {
							founder_verdict = NCTFLOW_VERDICT_DENIED;
						} else {
							int fno = 0;
							if (json_obj_strict_pos_int(&doc, d, "founderNo", &fno)) {
								founder_verdict = NCTFLOW_VERDICT_ALLOWED;
								founder_no = fno;
							} else {
								founder_verdict = NCTFLOW_VERDICT_UNVERIFIED;
							}
						}
					}
				}
				json_free(&doc);
			}
		} else if (status == 401) {
			free(resp);
			char spath[sizeof(session_path)] = "";
			pthread_mutex_lock(&lock);
			if (account_state.auth_generation == expected_gen) {
				clear_session_locked(NCTFLOW_ACCT_SESSION_REVOKED, "nctflow_err_session_revoked", spath, sizeof(spath));
			}
			pthread_mutex_unlock(&lock);
			if (spath[0]) {
				pthread_mutex_lock(&session_io_lock);
				remove_session_file(spath);
				pthread_mutex_unlock(&session_io_lock);
			}
			set_err(error_out, error_size, "nctflow_err_session_revoked");
			return false;
		}
		free(resp);
		resp = NULL;
	}

	// 3. Separate Flow VIP grant check (/v1/vip/grant, test mock contract).
	nctflow_verdict_t flow_verdict = NCTFLOW_VERDICT_UNVERIFIED;
	if (founder_verdict != NCTFLOW_VERDICT_ALLOWED && build_api_url(api_base, "/v1/vip/grant", url, sizeof(url))) {
		if (do_api_json(url, "GET", NULL, token, allow_http_loopback, allow_relaxed_tls, &resp, &status) &&
			status == 200 && resp) {
			if (json_parse_limited(resp, &doc, 128)) {
				int r = json_root(&doc);
				int d = json_get(&doc, r, "data");
				if (d < 0) {
					d = r;
				}
				if (d >= 0 && doc.toks[d].type == JSON_OBJECT) {
					bool fv = false;
					bool ga = false;
					bool bad_type = false;
					bool has_fv = check_bool_flag_strict(&doc, d, "flowVip", &fv, &bad_type);
					bool has_ga = check_bool_flag_strict(&doc, d, "grantActive", &ga, &bad_type);
					if (!bad_type && (has_fv || has_ga)) {
						if (has_fv && has_ga && fv != ga) {
							flow_verdict = NCTFLOW_VERDICT_UNVERIFIED;
						} else if ((has_fv && fv) || (has_ga && ga)) {
							flow_verdict = NCTFLOW_VERDICT_ALLOWED;
						} else {
							flow_verdict = NCTFLOW_VERDICT_DENIED;
						}
					}
				}
				json_free(&doc);
			}
		} else if (status == 401) {
			free(resp);
			char spath[sizeof(session_path)] = "";
			pthread_mutex_lock(&lock);
			if (account_state.auth_generation == expected_gen) {
				clear_session_locked(NCTFLOW_ACCT_SESSION_REVOKED, "nctflow_err_session_revoked", spath, sizeof(spath));
			}
			pthread_mutex_unlock(&lock);
			if (spath[0]) {
				pthread_mutex_lock(&session_io_lock);
				remove_session_file(spath);
				pthread_mutex_unlock(&session_io_lock);
			}
			set_err(error_out, error_size, "nctflow_err_session_revoked");
			return false;
		}
		free(resp);
		resp = NULL;
	}

	int64_t now_ts = nctflow_online_now();
	pthread_mutex_lock(&lock);
	if (account_state.auth_generation != expected_gen) {
		// Stale response after logout/account switch: discard silently.
		pthread_mutex_unlock(&lock);
		set_err(error_out, error_size, "nctflow_login_required");
		return false;
	}
	if (display_name[0]) {
		snprintf(account_state.display_name, sizeof(account_state.display_name), "%s", display_name);
	}
	if (session_exp > 0) {
		account_state.session_expires_at = session_exp;
	}
	account_state.founder_verdict = founder_verdict;
	account_state.founder_verified = (founder_verdict == NCTFLOW_VERDICT_ALLOWED);
	account_state.founder_no = (founder_verdict == NCTFLOW_VERDICT_ALLOWED) ? founder_no : 0;
	account_state.flow_vip_verdict = flow_verdict;
	account_state.flow_vip_verified = (flow_verdict == NCTFLOW_VERDICT_ALLOWED);
	account_state.entitlement_checked_at = now_ts;
	if (founder_verdict == NCTFLOW_VERDICT_ALLOWED) {
		account_state.state = NCTFLOW_ACCT_VIP_FOUNDER;
		account_state.error_key[0] = '\0';
		pthread_mutex_unlock(&lock);
		set_err(error_out, error_size, "");
		return true;
	}
	if (flow_verdict == NCTFLOW_VERDICT_ALLOWED) {
		account_state.state = NCTFLOW_ACCT_VIP_FLOW;
		account_state.error_key[0] = '\0';
		pthread_mutex_unlock(&lock);
		set_err(error_out, error_size, "");
		return true;
	}
	if (founder_verdict == NCTFLOW_VERDICT_DENIED && flow_verdict == NCTFLOW_VERDICT_DENIED) {
		account_state.state = NCTFLOW_ACCT_NO_ENTITLEMENT;
		snprintf(account_state.error_key, sizeof(account_state.error_key), "nctflow_no_entitlement");
		pthread_mutex_unlock(&lock);
		set_err(error_out, error_size, "nctflow_no_entitlement");
		return false;
	}
	account_state.state = NCTFLOW_ACCT_ENTITLEMENT_UNVERIFIED;
	snprintf(account_state.error_key, sizeof(account_state.error_key), "nctflow_entitlement_unverified");
	pthread_mutex_unlock(&lock);
	set_err(error_out, error_size, "nctflow_entitlement_unverified");
	return false;
}

bool nctflow_online_login(const char *raw_phone, char *password_buf, size_t password_buf_size,
						  char *error_out, size_t error_size) {
	set_err(error_out, error_size, "");
	bool ok = false;
	char norm_phone[NCTFLOW_PHONE_MAX] = "";
	char body[NCTFLOW_PHONE_MAX + NCTFLOW_PASSWORD_MAX * 2 + 128];
	char token_copy[NCTFLOW_TOKEN_MAX];
	nctflow_secure_zero(body, sizeof(body));
	nctflow_secure_zero(token_copy, sizeof(token_copy));

	if (!password_buf || password_buf_size == 0) {
		set_err(error_out, error_size, "nctflow_err_bad_credentials");
		return false;
	}

	pthread_mutex_lock(&lock);
	if (!has_api_base_locked()) {
		account_state.state = NCTFLOW_ACCT_UNAVAILABLE;
		snprintf(account_state.error_key, sizeof(account_state.error_key), "nctflow_service_unavailable");
		pthread_mutex_unlock(&lock);
		nctflow_secure_zero(password_buf, password_buf_size);
		set_err(error_out, error_size, "nctflow_service_unavailable");
		return false;
	}
	if (login_inflight) {
		pthread_mutex_unlock(&lock);
		nctflow_secure_zero(password_buf, password_buf_size);
		set_err(error_out, error_size, "loading");
		return false;
	}
	char api_base[sizeof(cfg_api_base)];
	snprintf(api_base, sizeof(api_base), "%s", cfg_api_base);
	bool allow_http = cfg_allow_http_loopback;
	bool allow_relaxed_tls = test_cfg_active && cfg_allow_relaxed_tls_for_test;
	build_session_path_locked();
	char spath[sizeof(session_path)];
	snprintf(spath, sizeof(spath), "%s", session_path);
	char disk_spath[sizeof(session_path)];
	build_session_path_ex_locked(disk_spath, sizeof(disk_spath), true);
	bool force_ram = cfg_force_ram_only;
	bool fail_save = test_cfg_active && cfg_fail_session_save;

	if (!nctflow_normalize_vn_phone(raw_phone, norm_phone, sizeof(norm_phone))) {
		pthread_mutex_unlock(&lock);
		nctflow_secure_zero(password_buf, password_buf_size);
		set_err(error_out, error_size, "nctflow_err_bad_phone");
		return false;
	}
	size_t pw_len = strnlen(password_buf, password_buf_size);
	if (pw_len == 0 || pw_len >= password_buf_size || pw_len >= NCTFLOW_PASSWORD_MAX) {
		pthread_mutex_unlock(&lock);
		nctflow_secure_zero(password_buf, password_buf_size);
		set_err(error_out, error_size, "nctflow_err_bad_credentials");
		return false;
	}
	login_inflight = true;
	inflight_count++;
	unsigned gen_before = account_state.auth_generation;
	pthread_mutex_unlock(&lock);

	size_t used = 0;
	bool body_ok = write_json_body_append(body, sizeof(body), &used, "{\"phone\":") &&
				   write_json_body_str(body, sizeof(body), &used, norm_phone) &&
				   write_json_body_append(body, sizeof(body), &used, ",\"password\":") &&
				   write_json_body_str(body, sizeof(body), &used, password_buf) &&
				   write_json_body_append(body, sizeof(body), &used, "}");
	// Scrub password immediately after serializing request body.
	nctflow_secure_zero(password_buf, password_buf_size);
	nctflow_secure_zero(norm_phone, sizeof(norm_phone));

	char url[384];
	char *resp = NULL;
	int status = 0;
	if (!body_ok || !build_api_url(api_base, "/v1/user/login/loginByAccount", url, sizeof(url))) {
		nctflow_secure_zero(body, sizeof(body));
		pthread_mutex_lock(&lock);
		login_inflight = false;
		inflight_count--;
		pthread_mutex_unlock(&lock);
		set_err(error_out, error_size, "nctflow_err_bad_credentials");
		return false;
	}

	bool http_ok = do_api_json(url, "POST", body, NULL, allow_http, allow_relaxed_tls, &resp, &status);
	nctflow_secure_zero(body, sizeof(body));

	if (!http_ok || status != 200 || !resp) {
		nctflow_acct_state_t next_state = NCTFLOW_ACCT_TRANSIENT_ERROR;
		const char *err_key = "nctflow_err_network";
		if (http_ok && status >= 400 && status < 500) {
			classify_auth_failure(status, resp, &next_state, &err_key);
		}
		free(resp);
		pthread_mutex_lock(&lock);
		login_inflight = false;
		inflight_count--;
		if (account_state.auth_generation == gen_before) {
			account_state.state = next_state;
			snprintf(account_state.error_key, sizeof(account_state.error_key), "%s", err_key);
		}
		pthread_mutex_unlock(&lock);
		set_err(error_out, error_size, err_key);
		return false;
	}

	char display_name[64] = "";
	int64_t session_exp = 0;
	bool parsed_token = false;
	json_doc_t doc;
	if (json_parse_limited(resp, &doc, 256)) {
		int root = json_root(&doc);
		int data = json_get(&doc, root, "data");
		if (data < 0) {
			data = root;
		}
		long api_code = json_obj_long(&doc, root, "code", 0);
		char str_code[64];
		json_obj_str(&doc, root, "code", str_code, sizeof(str_code));
		if (api_code == 0 && !str_code[0]) {
			parsed_token = json_str_exact(&doc, json_get(&doc, data, "sessionToken"),
										  token_copy, sizeof(token_copy)) &&
						   token_copy[0] != '\0';
			json_obj_str(&doc, data, "displayName", display_name, sizeof(display_name));
			session_exp = (int64_t)json_obj_llong(&doc, data, "sessionExpiresAt", 0);
		}
		json_free(&doc);
	}
	if (!parsed_token) {
		nctflow_acct_state_t next_state = NCTFLOW_ACCT_SIGNED_OUT;
		const char *err_key = "nctflow_err_bad_credentials";
		classify_auth_failure(status, resp, &next_state, &err_key);
		free(resp);
		pthread_mutex_lock(&lock);
		login_inflight = false;
		inflight_count--;
		if (account_state.auth_generation == gen_before) {
			account_state.state = next_state;
			snprintf(account_state.error_key, sizeof(account_state.error_key), "%s", err_key);
		}
		pthread_mutex_unlock(&lock);
		set_err(error_out, error_size, err_key);
		return false;
	}
	free(resp);

	// Persist ONLY opaque session token + non-secret display label to internal 0600 file.
	// On account switch, if saving the new session fails (or force_ram_only is active),
	// remove any previously persisted session file so the old account cannot resurrect.
	bool saved = false;
	if (!force_ram && !fail_save && spath[0]) {
		pthread_mutex_lock(&session_io_lock);
		saved = save_session_file(spath, token_copy, display_name, session_exp);
		pthread_mutex_unlock(&session_io_lock);
	}
	if (!saved && disk_spath[0]) {
		pthread_mutex_lock(&session_io_lock);
		remove_session_file(disk_spath);
		pthread_mutex_unlock(&session_io_lock);
	}

	unsigned new_gen = 0;
	pthread_mutex_lock(&lock);
	if (account_state.auth_generation != gen_before) {
		// Logged out or switched while login POST was in flight: drop session immediately.
		login_inflight = false;
		inflight_count--;
		pthread_mutex_unlock(&lock);
		if (saved && spath[0]) {
			pthread_mutex_lock(&session_io_lock);
			remove_session_file(spath);
			pthread_mutex_unlock(&session_io_lock);
		}
		nctflow_secure_zero(token_copy, sizeof(token_copy));
		set_err(error_out, error_size, "nctflow_login_required");
		return false;
	}
	nctflow_secure_zero(session_token, sizeof(session_token));
	snprintf(session_token, sizeof(session_token), "%s", token_copy);
	account_state.auth_generation++;
	if (!account_state.auth_generation) {
		account_state.auth_generation = 1;
	}
	new_gen = account_state.auth_generation;
	account_state.has_session = true;
	account_state.founder_verdict = NCTFLOW_VERDICT_UNVERIFIED;
	account_state.founder_verified = false;
	account_state.founder_no = 0;
	account_state.flow_vip_verdict = NCTFLOW_VERDICT_UNVERIFIED;
	account_state.flow_vip_verified = false;
	account_state.session_expires_at = session_exp;
	account_state.entitlement_checked_at = 0;
	account_state.store_mode = saved ? NCTFLOW_STORE_INTERNAL_0600 : NCTFLOW_STORE_RAM_ONLY;
	account_state.state = NCTFLOW_ACCT_SESSION_UNVERIFIED;
	snprintf(account_state.display_name, sizeof(account_state.display_name), "%s", display_name);
	snprintf(account_state.error_key, sizeof(account_state.error_key), "nctflow_state_unverified");
	pthread_mutex_unlock(&lock);

	// Immediately verify profile + founder + Flow grant against server.
	ok = verify_session_internal(new_gen, api_base, allow_http, allow_relaxed_tls, token_copy, error_out, error_size);
	nctflow_secure_zero(token_copy, sizeof(token_copy));

	pthread_mutex_lock(&lock);
	login_inflight = false;
	inflight_count--;
	pthread_mutex_unlock(&lock);
	return ok;
}

bool nctflow_online_verify_session(char *error_out, size_t error_size) {
	set_err(error_out, error_size, "");
	char api_base[sizeof(cfg_api_base)];
	char token_copy[NCTFLOW_TOKEN_MAX];
	bool allow_http = false;
	bool allow_relaxed_tls = false;
	unsigned gen = 0;
	int64_t sess_exp = 0;

	pthread_mutex_lock(&lock);
	if (!has_api_base_locked()) {
		account_state.state = NCTFLOW_ACCT_UNAVAILABLE;
		snprintf(account_state.error_key, sizeof(account_state.error_key), "nctflow_service_unavailable");
		pthread_mutex_unlock(&lock);
		set_err(error_out, error_size, "nctflow_service_unavailable");
		return false;
	}
	if (!account_state.has_session || !session_token[0]) {
		pthread_mutex_unlock(&lock);
		set_err(error_out, error_size, "nctflow_login_required");
		return false;
	}
	sess_exp = account_state.session_expires_at;
	int64_t now_ts = (test_cfg_active && cfg_now_override > 0) ? cfg_now_override : (int64_t)time(NULL);
	nctflow_exp_status_t exp_st = nctflow_check_expiry(sess_exp, now_ts);
	if (exp_st == NCTFLOW_EXP_EXPIRED) {
		char spath[sizeof(session_path)] = "";
		clear_session_locked(NCTFLOW_ACCT_SESSION_EXPIRED, "nctflow_state_expired", spath, sizeof(spath));
		pthread_mutex_unlock(&lock);
		if (spath[0]) {
			pthread_mutex_lock(&session_io_lock);
			remove_session_file(spath);
			pthread_mutex_unlock(&session_io_lock);
		}
		set_err(error_out, error_size, "nctflow_state_expired");
		return false;
	}
	if (exp_st == NCTFLOW_EXP_CLOCK_UNSYNCED) {
		account_state.state = NCTFLOW_ACCT_CLOCK_SKEW;
		snprintf(account_state.error_key, sizeof(account_state.error_key), "nctflow_err_clock_skew");
		pthread_mutex_unlock(&lock);
		set_err(error_out, error_size, "nctflow_err_clock_skew");
		return false;
	}
	snprintf(api_base, sizeof(api_base), "%s", cfg_api_base);
	snprintf(token_copy, sizeof(token_copy), "%s", session_token);
	allow_http = cfg_allow_http_loopback;
	allow_relaxed_tls = test_cfg_active && cfg_allow_relaxed_tls_for_test;
	gen = account_state.auth_generation;
	inflight_count++;
	pthread_mutex_unlock(&lock);

	bool ok = verify_session_internal(gen, api_base, allow_http, allow_relaxed_tls, token_copy, error_out, error_size);
	nctflow_secure_zero(token_copy, sizeof(token_copy));

	pthread_mutex_lock(&lock);
	inflight_count--;
	pthread_mutex_unlock(&lock);
	return ok;
}

void nctflow_online_logout(bool notify_server) {
	char api_base[sizeof(cfg_api_base)] = "";
	char token_copy[NCTFLOW_TOKEN_MAX];
	char spath[sizeof(session_path)] = "";
	bool allow_http = false;
	bool allow_relaxed_tls = false;
	bool should_notify = false;
	nctflow_secure_zero(token_copy, sizeof(token_copy));

	pthread_mutex_lock(&lock);
	bool configured = has_api_base_locked();
	if (notify_server && configured && account_state.has_session && session_token[0]) {
		snprintf(api_base, sizeof(api_base), "%s", cfg_api_base);
		snprintf(token_copy, sizeof(token_copy), "%s", session_token);
		allow_http = cfg_allow_http_loopback;
		allow_relaxed_tls = test_cfg_active && cfg_allow_relaxed_tls_for_test;
		should_notify = true;
	}
	clear_session_locked(configured ? NCTFLOW_ACCT_SIGNED_OUT : NCTFLOW_ACCT_UNAVAILABLE,
						 configured ? "" : "nctflow_service_unavailable",
						 spath, sizeof(spath));
	account_state.store_mode = (test_cfg_active && cfg_force_ram_only) ? NCTFLOW_STORE_RAM_ONLY : NCTFLOW_STORE_NONE;
	pthread_mutex_unlock(&lock);

	if (spath[0]) {
		pthread_mutex_lock(&session_io_lock);
		remove_session_file(spath);
		pthread_mutex_unlock(&session_io_lock);
	}

	if (should_notify) {
		char url[384];
		if (build_api_url(api_base, "/v1/user/login/logOut", url, sizeof(url))) {
			char *resp = NULL;
			int status = 0;
			(void)do_api_json(url, "POST", "{}", token_copy, allow_http, allow_relaxed_tls, &resp, &status);
			free(resp);
		}
	}
	nctflow_secure_zero(token_copy, sizeof(token_copy));
}

static bool host_matches_allowlist(const char *host, const char *allowed) {
	if (!host || !host[0] || !allowed || !allowed[0]) {
		return false;
	}
	if (strcasecmp(host, allowed) == 0) {
		return true;
	}
	size_t hlen = strlen(host);
	size_t alen = strlen(allowed);
	if (hlen > alen + 1 && host[hlen - alen - 1] == '.' &&
		strcasecmp(host + hlen - alen, allowed) == 0) {
		return true;
	}
	return false;
}

// Evaluates full-track rights strictly from positive evidence in the test mock
// contract (explicit boolean fullTrack == true) with zero contradictions.
// Never assumes full-track permission merely from the absence of preview flags.
static nctflow_verdict_t evaluate_full_track_verdict(const json_doc_t *doc, int obj, bool song_preview,
													 int song_full_duration) {
	if (song_preview) {
		return NCTFLOW_VERDICT_DENIED;
	}
	static const char *const deny_flags[] = {
		"isPreview", "preview", "trial", "previewOnly", "downloadOnly",
		"drm", "regionBlocked", "copyrightBlocked",
	};
	bool bad_type = false;
	for (size_t i = 0; i < sizeof(deny_flags) / sizeof(deny_flags[0]); i++) {
		bool flag = false;
		if (check_bool_flag_strict(doc, obj, deny_flags[i], &flag, &bad_type) && flag) {
			return NCTFLOW_VERDICT_DENIED;
		}
	}
	char drm_scheme[32] = "";
	if (json_obj_str(doc, obj, "drmScheme", drm_scheme, sizeof(drm_scheme)) && drm_scheme[0]) {
		return NCTFLOW_VERDICT_DENIED;
	}
	int sdur = (int)json_obj_long(doc, obj, "streamDurationSec", 0);
	if (sdur <= 0) {
		sdur = (int)json_obj_long(doc, obj, "durationSec", 0);
	}
	if (sdur > 0 && song_full_duration >= 60 && sdur <= 35 && sdur * 2 < song_full_duration) {
		return NCTFLOW_VERDICT_DENIED;
	}
	if (sdur > 0 && song_full_duration > 0) {
		int diff = sdur - song_full_duration;
		if (diff < 0) diff = -diff;
		if (diff > 5) {
			return NCTFLOW_VERDICT_DENIED;
		}
	}
	bool full_track = false;
	if (!json_obj_strict_bool(doc, obj, "fullTrack", &full_track)) {
		return NCTFLOW_VERDICT_UNVERIFIED;
	}
	if (bad_type) {
		return NCTFLOW_VERDICT_UNVERIFIED;
	}
	return full_track ? NCTFLOW_VERDICT_ALLOWED : NCTFLOW_VERDICT_DENIED;
}

bool nctflow_online_resolve_track(const char *track_key, nctflow_quality_t quality,
								  nctflow_resolved_source_t *out, char *error_out, size_t error_size) {
	if (out) {
		memset(out, 0, sizeof(*out));
	}
	set_err(error_out, error_size, "");
	if (!out || !has_valid_track_key(track_key)) {
		set_err(error_out, error_size, "nctflow_config_invalid");
		return false;
	}
	quality = clamp_quality((long)quality);

	char api_base[sizeof(cfg_api_base)];
	char allowed_host[sizeof(cfg_allowed_cdn_host)];
	char token_copy[NCTFLOW_TOKEN_MAX];
	bool allow_http = false;
	bool allow_relaxed_tls = false;
	unsigned gen = 0;

	pthread_mutex_lock(&lock);
	if (!has_api_base_locked()) {
		pthread_mutex_unlock(&lock);
		set_err(error_out, error_size, "nctflow_service_unavailable");
		return false;
	}
	if (!account_state.has_session || !session_token[0]) {
		pthread_mutex_unlock(&lock);
		set_err(error_out, error_size, "nctflow_login_required");
		return false;
	}
	int64_t now_ts = (test_cfg_active && cfg_now_override > 0) ? cfg_now_override : (int64_t)time(NULL);
	nctflow_exp_status_t exp_st = nctflow_check_expiry(account_state.session_expires_at, now_ts);
	if (exp_st == NCTFLOW_EXP_EXPIRED) {
		char spath[sizeof(session_path)] = "";
		clear_session_locked(NCTFLOW_ACCT_SESSION_EXPIRED, "nctflow_state_expired", spath, sizeof(spath));
		pthread_mutex_unlock(&lock);
		if (spath[0]) {
			pthread_mutex_lock(&session_io_lock);
			remove_session_file(spath);
			pthread_mutex_unlock(&session_io_lock);
		}
		set_err(error_out, error_size, "nctflow_state_expired");
		return false;
	}
	if (exp_st == NCTFLOW_EXP_CLOCK_UNSYNCED) {
		pthread_mutex_unlock(&lock);
		set_err(error_out, error_size, "nctflow_err_clock_skew");
		return false;
	}
	if (account_state.state != NCTFLOW_ACCT_VIP_FOUNDER && account_state.state != NCTFLOW_ACCT_VIP_FLOW) {
		const char *err_k = (account_state.state == NCTFLOW_ACCT_SESSION_UNVERIFIED)
								? "nctflow_state_unverified"
								: (account_state.state == NCTFLOW_ACCT_ENTITLEMENT_UNVERIFIED
									   ? "nctflow_entitlement_unverified"
									   : "nctflow_no_entitlement");
		pthread_mutex_unlock(&lock);
		set_err(error_out, error_size, err_k);
		return false;
	}
	snprintf(api_base, sizeof(api_base), "%s", cfg_api_base);
	snprintf(allowed_host, sizeof(allowed_host), "%s", cfg_allowed_cdn_host);
	snprintf(token_copy, sizeof(token_copy), "%s", session_token);
	allow_http = cfg_allow_http_loopback;
	allow_relaxed_tls = test_cfg_active && cfg_allow_relaxed_tls_for_test;
	gen = account_state.auth_generation;
	inflight_count++;
	pthread_mutex_unlock(&lock);

	char enc_key[192];
	http_url_encode(track_key, enc_key, sizeof(enc_key));
	char path[256];
	char url[512];
	if (snprintf(path, sizeof(path), "/v1/song/detail/%s", enc_key) >= (int)sizeof(path) ||
		!build_api_url(api_base, path, url, sizeof(url))) {
		nctflow_secure_zero(token_copy, sizeof(token_copy));
		pthread_mutex_lock(&lock);
		inflight_count--;
		pthread_mutex_unlock(&lock);
		set_err(error_out, error_size, "nctflow_config_invalid");
		return false;
	}

	char *resp = NULL;
	int status = 0;
	bool http_ok = do_api_json(url, "GET", NULL, token_copy, allow_http, allow_relaxed_tls, &resp, &status);

	pthread_mutex_lock(&lock);
	inflight_count--;
	bool still_current = (account_state.auth_generation == gen && account_state.has_session);
	pthread_mutex_unlock(&lock);

	if (!still_current) {
		free(resp);
		nctflow_secure_zero(token_copy, sizeof(token_copy));
		set_err(error_out, error_size, "nctflow_login_required");
		return false;
	}

	if (!http_ok || status == 0 || status >= 500 || !resp) {
		free(resp);
		nctflow_secure_zero(token_copy, sizeof(token_copy));
		set_err(error_out, error_size, "nctflow_err_network");
		return false;
	}
	if (status == 401) {
		free(resp);
		nctflow_secure_zero(token_copy, sizeof(token_copy));
		char spath[sizeof(session_path)] = "";
		pthread_mutex_lock(&lock);
		if (account_state.auth_generation == gen) {
			clear_session_locked(NCTFLOW_ACCT_SESSION_REVOKED, "nctflow_err_session_revoked", spath, sizeof(spath));
		}
		pthread_mutex_unlock(&lock);
		if (spath[0]) {
			pthread_mutex_lock(&session_io_lock);
			remove_session_file(spath);
			pthread_mutex_unlock(&session_io_lock);
		}
		set_err(error_out, error_size, "nctflow_err_session_revoked");
		return false;
	}
	if (status != 200) {
		free(resp);
		nctflow_secure_zero(token_copy, sizeof(token_copy));
		set_err(error_out, error_size, status == 404 ? "nctflow_source_missing" : "nctflow_no_entitlement");
		return false;
	}

	json_doc_t doc;
	if (!json_parse_limited(resp, &doc, 512)) {
		free(resp);
		nctflow_secure_zero(token_copy, sizeof(token_copy));
		set_err(error_out, error_size, "nctflow_err_network");
		return false;
	}

	int root = json_root(&doc);
	int data = json_get(&doc, root, "data");
	if (data < 0) {
		data = root;
	}

	// Preserve exact case-sensitive track key check when server echoes key.
	char echoed_key[64] = "";
	if (json_obj_str(&doc, data, "key", echoed_key, sizeof(echoed_key)) && echoed_key[0] &&
		strcmp(echoed_key, track_key) != 0) {
		json_free(&doc);
		free(resp);
		nctflow_secure_zero(token_copy, sizeof(token_copy));
		set_err(error_out, error_size, "nctflow_source_missing");
		return false;
	}

	if (json_obj_bool(&doc, data, "drm", false) ||
		json_obj_bool(&doc, data, "regionBlocked", false) ||
		json_obj_bool(&doc, data, "copyrightBlocked", false)) {
		const char *k = json_obj_bool(&doc, data, "drm", false) ? "nctflow_drm_unsupported" : "nctflow_no_entitlement";
		json_free(&doc);
		free(resp);
		nctflow_secure_zero(token_copy, sizeof(token_copy));
		set_err(error_out, error_size, k);
		return false;
	}
	char drm_scheme[32] = "";
	if (json_obj_str(&doc, data, "drmScheme", drm_scheme, sizeof(drm_scheme)) && drm_scheme[0]) {
		json_free(&doc);
		free(resp);
		nctflow_secure_zero(token_copy, sizeof(token_copy));
		set_err(error_out, error_size, "nctflow_drm_unsupported");
		return false;
	}

	int full_duration = (int)json_obj_long(&doc, data, "durationSec", 0);
	bool song_preview = json_obj_bool(&doc, data, "isPreview", false) ||
						json_obj_bool(&doc, data, "previewOnly", false);

	// Read ONLY streamUrls / streams; NEVER downloadUrls.
	int streams = json_get(&doc, data, "streamUrls");
	if (streams < 0) {
		streams = json_get(&doc, data, "streams");
	}
	if (streams < 0 || doc.toks[streams].type != JSON_ARRAY) {
		json_free(&doc);
		free(resp);
		nctflow_secure_zero(token_copy, sizeof(token_copy));
		set_err(error_out, error_size, "nctflow_source_missing");
		return false;
	}

	bool saw_manifest = false;
	bool saw_drm = false;
	bool saw_preview = song_preview;
	bool saw_unverified = false;
	bool have_flac = false;
	bool have_mp3_320 = false;
	nctflow_resolved_source_t cand_flac;
	nctflow_resolved_source_t cand_mp3;
	memset(&cand_flac, 0, sizeof(cand_flac));
	memset(&cand_mp3, 0, sizeof(cand_mp3));
	char host_flac[256] = "";
	char host_mp3[256] = "";

	int count = json_len(&doc, streams);
	for (int i = 0; i < count; i++) {
		int item = json_at(&doc, streams, i);
		if (item < 0 || doc.toks[item].type != JSON_OBJECT) {
			continue;
		}
		if (json_obj_bool(&doc, item, "drm", false)) {
			saw_drm = true;
			continue;
		}
		char fmt[32] = "";
		char mime[64] = "";
		char raw_url[NCTFLOW_URL_MAX];
		json_obj_str(&doc, item, "format", fmt, sizeof(fmt));
		json_obj_str(&doc, item, "mime", mime, sizeof(mime));
		if (!json_str_exact(&doc, json_get(&doc, item, "url"), raw_url, sizeof(raw_url))) {
			continue;
		}
		if (is_manifest_url(raw_url) || is_manifest_mime(mime) ||
			strcasecmp(fmt, "hls") == 0 || strcasecmp(fmt, "dash") == 0) {
			saw_manifest = true;
			continue;
		}
		nctflow_verdict_t verdict = evaluate_full_track_verdict(&doc, item, song_preview, full_duration);
		if (verdict == NCTFLOW_VERDICT_DENIED) {
			saw_preview = true;
			nctflow_secure_zero(raw_url, sizeof(raw_url));
			continue;
		}
		if (verdict != NCTFLOW_VERDICT_ALLOWED) {
			saw_unverified = true;
			nctflow_secure_zero(raw_url, sizeof(raw_url));
			continue;
		}
		char valid_url[NCTFLOW_URL_MAX];
		char item_host[256];
		if (!validate_media_url(raw_url, allow_http, valid_url, sizeof(valid_url), item_host, sizeof(item_host))) {
			nctflow_secure_zero(raw_url, sizeof(raw_url));
			continue;
		}
		int kbps = (int)json_obj_long(&doc, item, "bitrateKbps", 0);
		if (kbps <= 0) {
			kbps = (int)json_obj_long(&doc, item, "bitrate", 0);
		}
		int srate = (int)json_obj_long(&doc, item, "sampleRate", 0);
		int64_t exp = (int64_t)json_obj_llong(&doc, item, "expiresAt", 0);
		int dur = (int)json_obj_long(&doc, item, "durationSec", full_duration);

		bool is_flac = (strcasecmp(fmt, "flac") == 0 || strcasecmp(mime, "audio/flac") == 0);
		bool is_mp3 = (strcasecmp(fmt, "mp3") == 0 || strcasecmp(mime, "audio/mpeg") == 0);

		if (is_flac && !have_flac) {
			snprintf(cand_flac.url, sizeof(cand_flac.url), "%s", valid_url);
			cand_flac.flac = true;
			cand_flac.claimed_kbps = kbps;
			cand_flac.claimed_sample_rate = srate;
			cand_flac.duration_sec = dur;
			cand_flac.url_expires_at = exp;
			cand_flac.full_track_verdict = NCTFLOW_VERDICT_ALLOWED;
			cand_flac.full_track_verified = true;
			snprintf(host_flac, sizeof(host_flac), "%s", item_host);
			have_flac = true;
		} else if (is_mp3 && kbps >= 320 && !have_mp3_320) {
			// Strict: NEVER select MP3 128 or < 320.
			snprintf(cand_mp3.url, sizeof(cand_mp3.url), "%s", valid_url);
			cand_mp3.flac = false;
			cand_mp3.claimed_kbps = kbps;
			cand_mp3.claimed_sample_rate = srate;
			cand_mp3.duration_sec = dur;
			cand_mp3.url_expires_at = exp;
			cand_mp3.full_track_verdict = NCTFLOW_VERDICT_ALLOWED;
			cand_mp3.full_track_verified = true;
			snprintf(host_mp3, sizeof(host_mp3), "%s", item_host);
			have_mp3_320 = true;
		}
		nctflow_secure_zero(raw_url, sizeof(raw_url));
		nctflow_secure_zero(valid_url, sizeof(valid_url));
	}

	json_free(&doc);
	free(resp);

	const nctflow_resolved_source_t *picked = NULL;
	const char *picked_host = NULL;
	if (quality == NCTFLOW_QUALITY_FLAC_ONLY) {
		if (have_flac) {
			picked = &cand_flac;
			picked_host = host_flac;
		}
	} else if (quality == NCTFLOW_QUALITY_MP3_320) {
		if (have_mp3_320) {
			picked = &cand_mp3;
			picked_host = host_mp3;
		}
	} else {
		if (have_flac) {
			picked = &cand_flac;
			picked_host = host_flac;
		} else if (have_mp3_320) {
			picked = &cand_mp3;
			picked_host = host_mp3;
		}
	}

	if (!picked) {
		nctflow_secure_zero(&cand_flac, sizeof(cand_flac));
		nctflow_secure_zero(&cand_mp3, sizeof(cand_mp3));
		nctflow_secure_zero(token_copy, sizeof(token_copy));
		if (saw_drm) {
			set_err(error_out, error_size, "nctflow_drm_unsupported");
		} else if (saw_manifest) {
			set_err(error_out, error_size, "nctflow_manifest_unsupported");
		} else if (saw_preview) {
			set_err(error_out, error_size, "nctflow_preview_only");
		} else if (saw_unverified) {
			set_err(error_out, error_size, "nctflow_entitlement_unverified");
		} else {
			set_err(error_out, error_size, "nctflow_quality_unavailable");
		}
		return false;
	}

	*out = *picked;
	// Scope sensitive auth headers strictly to explicitly allowed CDN host(s).
	if (allowed_host[0] && host_matches_allowlist(picked_host, allowed_host)) {
		snprintf(out->extra_headers, sizeof(out->extra_headers), "Authorization: Bearer %s\r\n", token_copy);
	}
	nctflow_secure_zero(&cand_flac, sizeof(cand_flac));
	nctflow_secure_zero(&cand_mp3, sizeof(cand_mp3));
	nctflow_secure_zero(token_copy, sizeof(token_copy));
	return true;
}

bool nctflow_online_verify_audio_props(const nctflow_resolved_source_t *src, nctflow_quality_t req_quality,
									   bool is_lossy, int measured_kbps, int actual_sample_rate, int actual_bits,
									   nctflow_audio_verify_t *out, char *error_out, size_t error_size) {
	if (out) {
		memset(out, 0, sizeof(*out));
	}
	set_err(error_out, error_size, "");
	if (!src || !out) {
		set_err(error_out, error_size, "nctflow_codec_mismatch");
		return false;
	}
	out->is_flac = !is_lossy;
	out->claimed_kbps = src->claimed_kbps;
	out->measured_kbps = measured_kbps;
	out->actual_sample_rate = actual_sample_rate;
	out->actual_bits = actual_bits;
	out->verified_flac_44100 = (!is_lossy && actual_sample_rate == 44100);
	out->verified_mp3_320 = (is_lossy && measured_kbps >= 315 && measured_kbps <= 325);

	if (src->flac && is_lossy) {
		set_err(error_out, error_size, "nctflow_codec_mismatch");
		return false;
	}
	if (!src->flac && !is_lossy) {
		set_err(error_out, error_size, "nctflow_codec_mismatch");
		return false;
	}
	if (req_quality == NCTFLOW_QUALITY_FLAC_ONLY && is_lossy) {
		set_err(error_out, error_size, "nctflow_quality_mismatch");
		return false;
	}
	if (!src->flac && (src->claimed_kbps >= 320 || req_quality == NCTFLOW_QUALITY_MP3_320)) {
		// Reject unmeasured MP3 and fake-320 (e.g. 128 kbps labeled 320).
		if (measured_kbps < 315 || measured_kbps > 325) {
			set_err(error_out, error_size, "nctflow_quality_mismatch");
			return false;
		}
	}
	out->valid = true;
	return true;
}

void nctflow_online_set_test_config(const nctflow_test_config_t *cfg) {
	pthread_mutex_lock(&lock);
	if (!cfg) {
		test_cfg_active = false;
		cfg_api_base[0] = '\0';
		cfg_allowed_cdn_host[0] = '\0';
		cfg_allow_http_loopback = false;
		cfg_allow_relaxed_tls_for_test = false;
		cfg_session_dir[0] = '\0';
		cfg_force_ram_only = false;
		cfg_now_override = 0;
		cfg_fail_session_save = false;
	} else {
		test_cfg_active = true;
		snprintf(cfg_api_base, sizeof(cfg_api_base), "%s", cfg->api_base ? cfg->api_base : "");
		size_t blen = strlen(cfg_api_base);
		while (blen > 0 && cfg_api_base[blen - 1] == '/') {
			cfg_api_base[--blen] = '\0';
		}
		snprintf(cfg_allowed_cdn_host, sizeof(cfg_allowed_cdn_host), "%s",
				 cfg->allowed_cdn_host ? cfg->allowed_cdn_host : "");
		cfg_allow_http_loopback = cfg->allow_http_loopback;
		cfg_allow_relaxed_tls_for_test = cfg->allow_relaxed_tls_for_test;
		snprintf(cfg_session_dir, sizeof(cfg_session_dir), "%s",
				 cfg->session_dir_override ? cfg->session_dir_override : "");
		cfg_force_ram_only = cfg->force_ram_only;
		cfg_now_override = cfg->now_override;
		cfg_fail_session_save = cfg->fail_session_save;
	}
	build_session_path_locked();
	pthread_mutex_unlock(&lock);
}

void nctflow_online_reset_for_test(void) {
	pthread_mutex_lock(&lock);
	nctflow_secure_zero(session_token, sizeof(session_token));
	memset(&account_state, 0, sizeof(account_state));
	account_state.state = NCTFLOW_ACCT_UNAVAILABLE;
	session_path[0] = '\0';
	card_root[0] = '\0';
	inflight_count = 0;
	login_inflight = false;
	quality_loaded = false;
	cached_quality = NCTFLOW_QUALITY_PREFER_FLAC_320;
	test_cfg_active = false;
	cfg_api_base[0] = '\0';
	cfg_allowed_cdn_host[0] = '\0';
	cfg_allow_http_loopback = false;
	cfg_allow_relaxed_tls_for_test = false;
	cfg_session_dir[0] = '\0';
	cfg_force_ram_only = false;
	cfg_now_override = 0;
	cfg_fail_session_save = false;
	pthread_mutex_unlock(&lock);
}
