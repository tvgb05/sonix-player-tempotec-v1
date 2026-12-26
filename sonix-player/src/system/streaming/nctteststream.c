#include "nctteststream.h"

#include "src/system/core/lang.h"
#include "src/system/library/tagtext.h"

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

#define NCTTEST_CONFIG_MAX_BYTES 8192
_Static_assert(NCTFLOW_URL_MAX == NCTTEST_URL_MAX, "URL max mismatch");

typedef struct {
	streambridge_t *bridge;
	char path[96];
	char track_key[41];
	bool leased;
	bool error_reported;
	bool online;
	bool online_refreshed;
	bool resolved_flac;
	int resolved_claimed_kbps;
	int resolved_duration_sec;
	int64_t resolved_url_expires_at;
	nctflow_quality_t requested_quality;
	unsigned auth_generation;
	unsigned ticket;
} slot_t;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static slot_t slots[2];
static char card_root[512];
static nctflow_list_t queue_list;
static bool queue_online;
static unsigned queue_auth_gen;
static unsigned prepare_ticket;
static unsigned queue_generation;
static int wanted_slot = -1;
static char last_error[192];

static void set_err(char *out, size_t size, const char *msg) {
	if (out && size) {
		snprintf(out, size, "%s", msg ? msg : "");
	}
}

static const char *map_error(const char *msg) {
	if (!msg || !msg[0]) {
		return "nctflow_stream_failed";
	}
	if (strcmp(msg, "subsonic_stream_failed") == 0 || strcmp(msg, "subsonic_out_of_memory") == 0) {
		return "nctflow_stream_failed";
	}
	if (strcmp(msg, "subsonic_stream_timeout") == 0) {
		return "nctflow_stream_timeout";
	}
	if (strcmp(msg, "subsonic_codec_mismatch") == 0 || strcmp(msg, "subsonic_stream_refused") == 0) {
		return "nctflow_codec_mismatch";
	}
	return msg;
}

static void trim_inplace(char *s) {
	size_t start = 0;
	while (s[start] && isspace((unsigned char)s[start])) {
		start++;
	}
	size_t end = strlen(s);
	while (end > start && isspace((unsigned char)s[end - 1])) {
		end--;
	}
	if (start) {
		memmove(s, s + start, end - start);
	}
	s[end - start] = '\0';
}

void nctteststream_set_card_root(const char *sd_root) {
	pthread_mutex_lock(&lock);
	if (sd_root && sd_root[0]) {
		snprintf(card_root, sizeof(card_root), "%s", sd_root);
	} else {
		card_root[0] = '\0';
	}
	pthread_mutex_unlock(&lock);
	nctflow_online_set_card_root(sd_root);
}

bool nctteststream_validate_url(const char *raw, char *out, size_t out_size) {
	if (out && out_size) {
		out[0] = '\0';
	}
	if (!raw || !out || out_size < 10) {
		return false;
	}
	size_t raw_len = strnlen(raw, NCTTEST_URL_MAX + 64);
	if (raw_len == 0 || raw_len >= NCTTEST_URL_MAX + 64) {
		return false;
	}
	char buf[NCTTEST_URL_MAX];
	if (raw_len >= sizeof(buf)) {
		// Trim whitespace first in case padding pushed raw over the limit.
		while (*raw && isspace((unsigned char)*raw)) {
			raw++;
			raw_len--;
		}
		while (raw_len > 0 && isspace((unsigned char)raw[raw_len - 1])) {
			raw_len--;
		}
		if (raw_len == 0 || raw_len >= sizeof(buf)) {
			return false;
		}
	}
	memcpy(buf, raw, raw_len);
	buf[raw_len] = '\0';
	trim_inplace(buf);

	size_t len = strlen(buf);
	if (len == 0 || len >= out_size || len >= NCTTEST_URL_MAX) {
		return false;
	}

	bool secure = strncasecmp(buf, "https://", 8) == 0;
	if (!secure && strncasecmp(buf, "http://", 7) != 0) {
		return false;
	}
	size_t scheme_len = secure ? 8 : 7;
	memcpy(buf, secure ? "https://" : "http://", scheme_len);

	const char *authority = buf + scheme_len;
	if (!*authority || *authority == '/') {
		return false;
	}

	for (const unsigned char *p = (const unsigned char *)buf; *p; p++) {
		if (isspace(*p) || *p < 32 || *p == 127 || *p == '\\' || *p == '#') {
			return false;
		}
	}

	const char *path = strchr(authority, '/');
	const char *query = strchr(authority, '?');
	const char *auth_end = authority + strlen(authority);
	if (path && path < auth_end) {
		auth_end = path;
	}
	if (query && query < auth_end) {
		auth_end = query;
	}

	if (memchr(authority, '@', (size_t)(auth_end - authority))) {
		return false;
	}

	const char *colon = memchr(authority, ':', (size_t)(auth_end - authority));
	const char *host_end = colon ? colon : auth_end;
	if (host_end == authority || host_end - authority >= 256) {
		return false;
	}
	for (const unsigned char *p = (const unsigned char *)authority; p < (const unsigned char *)host_end; p++) {
		if (!isalnum(*p) && *p != '.' && *p != '-' && *p != '_') {
			return false;
		}
	}
	if (colon) {
		if (colon + 1 >= auth_end) {
			return false;
		}
		unsigned port = 0;
		for (const char *p = colon + 1; p < auth_end; p++) {
			if (*p < '0' || *p > '9') {
				return false;
			}
			port = port * 10 + (unsigned)(*p - '0');
			if (port > 65535) {
				return false;
			}
		}
		if (port == 0) {
			return false;
		}
	}

	snprintf(out, out_size, "%s", buf);
	memset(buf, 0, sizeof(buf));
	return true;
}

static bool read_config_file(const char *path, char *out, size_t out_size, ncttest_cfg_status_t *status) {
	struct stat st;
	if (lstat(path, &st) != 0) {
		*status = errno == ENOENT ? NCTTEST_CFG_MISSING : NCTTEST_CFG_INVALID;
		return false;
	}
	if (S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > NCTTEST_CONFIG_MAX_BYTES) {
		*status = NCTTEST_CFG_INVALID;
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
		*status = NCTTEST_CFG_INVALID;
		return false;
	}
	struct stat fst;
	if (fstat(fd, &fst) != 0 || !S_ISREG(fst.st_mode) || fst.st_size <= 0 || fst.st_size > NCTTEST_CONFIG_MAX_BYTES) {
		close(fd);
		*status = NCTTEST_CFG_INVALID;
		return false;
	}
	size_t total = 0;
	while (total + 1 < out_size && total < (size_t)NCTTEST_CONFIG_MAX_BYTES) {
		ssize_t n = read(fd, out + total, out_size - 1 - total);
		if (n < 0) {
			close(fd);
			*status = NCTTEST_CFG_INVALID;
			return false;
		}
		if (n == 0) {
			break;
		}
		total += (size_t)n;
	}
	close(fd);
	if (!total || total >= NCTTEST_CONFIG_MAX_BYTES) {
		// Make sure the file didn't exceed the limit while reading.
		*status = NCTTEST_CFG_INVALID;
		return false;
	}
	out[total] = '\0';
	if (memchr(out, '\0', total) != NULL) {
		*status = NCTTEST_CFG_INVALID;
		return false;
	}
	return true;
}

static ncttest_cfg_status_t read_card(const char *name, char *buf, size_t size) {
	char path[600];
	pthread_mutex_lock(&lock);
	bool mounted = card_root[0] != '\0';
	snprintf(path, sizeof(path), "%s/%s", card_root, name);
	pthread_mutex_unlock(&lock);
	if (!mounted) {
		return NCTTEST_CFG_MISSING;
	}
	ncttest_cfg_status_t status = NCTTEST_CFG_OK;
	read_config_file(path, buf, size, &status);
	return status;
}

ncttest_cfg_status_t nctteststream_load_urls(char *mp3_url, size_t mp3_size, char *flac_url, size_t flac_size,
											 char *error, size_t error_size) {
	if (mp3_url && mp3_size) {
		mp3_url[0] = '\0';
	}
	if (flac_url && flac_size) {
		flac_url[0] = '\0';
	}
	set_err(error, error_size, "");

	char content[NCTTEST_CONFIG_MAX_BYTES + 2];
	ncttest_cfg_status_t status = read_card(NCTTEST_CONFIG_FILENAME, content, sizeof(content));
	if (status != NCTTEST_CFG_OK) {
		set_err(error, error_size, status == NCTTEST_CFG_MISSING ? "nctflow_config_missing" : "nctflow_config_invalid");
		return status;
	}

	const char *p = content;
	if ((unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF) {
		p += 3;
	}

	char tmp_mp3[NCTTEST_URL_MAX] = "";
	char tmp_flac[NCTTEST_URL_MAX] = "";
	bool saw_mp3 = false;
	bool saw_flac = false;
	bool bad = false;

	while (*p) {
		const char *line = p;
		while (*p && *p != '\n' && *p != '\r') {
			p++;
		}
		size_t len = (size_t)(p - line);
		while (*p == '\n' || *p == '\r') {
			p++;
		}
		if (len >= NCTTEST_URL_MAX + 64) {
			bad = true;
			break;
		}
		char buf[NCTTEST_URL_MAX + 64];
		memcpy(buf, line, len);
		buf[len] = '\0';
		trim_inplace(buf);
		if (!buf[0] || buf[0] == '#' || buf[0] == ';' || buf[0] == '[') {
			continue;
		}
		char *eq = strchr(buf, '=');
		if (!eq) {
			bad = true;
			break;
		}
		*eq = '\0';
		char *key = buf;
		char *val = eq + 1;
		trim_inplace(key);
		trim_inplace(val);
		if (strcasecmp(key, "mp3_url") == 0) {
			saw_mp3 = true;
			if (!nctteststream_validate_url(val, tmp_mp3, sizeof(tmp_mp3))) {
				bad = true;
				break;
			}
		} else if (strcasecmp(key, "flac_url") == 0) {
			saw_flac = true;
			if (!nctteststream_validate_url(val, tmp_flac, sizeof(tmp_flac))) {
				bad = true;
				break;
			}
		}
	}
	memset(content, 0, sizeof(content));

	if (bad || !saw_mp3 || !saw_flac || !tmp_mp3[0] || !tmp_flac[0]) {
		memset(tmp_mp3, 0, sizeof(tmp_mp3));
		memset(tmp_flac, 0, sizeof(tmp_flac));
		set_err(error, error_size, "nctflow_config_invalid");
		return NCTTEST_CFG_INVALID;
	}

	if (mp3_url && mp3_size) {
		if (strlen(tmp_mp3) >= mp3_size) {
			memset(tmp_mp3, 0, sizeof(tmp_mp3));
			memset(tmp_flac, 0, sizeof(tmp_flac));
			set_err(error, error_size, "nctflow_config_invalid");
			return NCTTEST_CFG_INVALID;
		}
		snprintf(mp3_url, mp3_size, "%s", tmp_mp3);
	}
	if (flac_url && flac_size) {
		if (strlen(tmp_flac) >= flac_size) {
			memset(tmp_mp3, 0, sizeof(tmp_mp3));
			memset(tmp_flac, 0, sizeof(tmp_flac));
			set_err(error, error_size, "nctflow_config_invalid");
			return NCTTEST_CFG_INVALID;
		}
		snprintf(flac_url, flac_size, "%s", tmp_flac);
	}
	memset(tmp_mp3, 0, sizeof(tmp_mp3));
	memset(tmp_flac, 0, sizeof(tmp_flac));
	return NCTTEST_CFG_OK;
}

// Exactly four tab-separated fields. Preserve empty fields so a missing
// value can never shift an expiry, URL or title into a different column.
static bool split_row(char *row, char *fields[4]) {
	for (int i = 0; i < 4; i++) {
		fields[i] = row;
		char *tab = strchr(row, '\t');
		if ((tab != NULL) != (i < 3)) {
			return false;
		}
		if (tab) {
			*tab = '\0';
		}
		if (!*row) {
			return false;
		}
		for (const unsigned char *p = (unsigned char *)row; *p; p++) {
			if (*p < 32 || *p == 127) {
				return false;
			}
		}
		if (tab) {
			row = tab + 1;
		}
	}
	return true;
}

static bool parse_key(const char *input, char *key, size_t size) {
	static const char prefix[] = "https://flow-share.nct.vn/s/song/";
	bool link = strncmp(input, prefix, sizeof(prefix) - 1) == 0;
	if (link) {
		input += sizeof(prefix) - 1;
	}
	size_t n = link ? strcspn(input, "?#") : strlen(input);
	if (!n || n >= size || strspn(input, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != n) {
		return false;
	}
	memcpy(key, input, n);
	key[n] = '\0';
	return true;
}

static char *first_row(char *data, char **state) {
	if (!strncmp(data, "\xef\xbb\xbf", 3)) {
		data += 3;
	}
	return strtok_r(data, "\r\n", state);
}

static bool parse_list(char *data, nctflow_list_t *list) {
	char *state;
	for (char *row = first_row(data, &state); row; row = strtok_r(NULL, "\r\n", &state)) {
		if (*row == '#') {
			continue;
		}
		char *fields[4];
		if (list->count == NCTTEST_TRACK_COUNT || !split_row(row, fields)) {
			return false;
		}
		nctflow_track_t *track = &list->tracks[list->count];
		if (!parse_key(fields[0], track->key, sizeof(track->key)) ||
			strlen(fields[1]) >= sizeof(track->title) || strlen(fields[2]) >= sizeof(track->artist) ||
			(strcmp(fields[3], "mp3") && strcmp(fields[3], "flac"))) {
			return false;
		}
		strcpy(track->title, fields[1]);
		strcpy(track->artist, fields[2]);
		track->flac = !strcmp(fields[3], "flac");
		for (int i = 0; i < list->count; i++) {
			if (track->flac == list->tracks[i].flac && !strcmp(track->key, list->tracks[i].key)) {
				return false;
			}
		}
		list->count++;
	}
	return list->count > 0;
}

ncttest_cfg_status_t nctteststream_list(nctflow_list_t *list, char *error, size_t error_size) {
	memset(list, 0, sizeof(*list));
	set_err(error, error_size, "");
	char data[NCTTEST_CONFIG_MAX_BYTES + 2];
	ncttest_cfg_status_t status = read_card("nct-flow.tsv", data, sizeof(data));
	if (status == NCTTEST_CFG_MISSING) {
		status = nctteststream_load_urls(NULL, 0, NULL, 0, error, error_size);
		if (status == NCTTEST_CFG_OK) {
			list->count = 2;
			list->tracks[1].flac = true;
		}
		return status;
	}
	if (status != NCTTEST_CFG_OK || !tagtext_is_utf8((const uint8_t *)data, strlen(data)) || !parse_list(data, list)) {
		memset(list, 0, sizeof(*list));
		set_err(error, error_size, "nctflow_config_invalid");
		return NCTTEST_CFG_INVALID;
	}
	return NCTTEST_CFG_OK;
}

bool nctteststream_owns(const char *path) { return path && strncmp(path, "ncttest://", 10) == 0; }

static const char *track_ext(int index) {
	return queue_list.tracks[index].flac ? "flac" : "mp3";
}

static int index_of(const char *path) {
	unsigned generation = 0;
	int index = -1;
	int end = 0;
	char ext[16] = "";
	if (!nctteststream_owns(path) ||
		sscanf(path, "ncttest://%u/%d.%15s%n", &generation, &index, ext, &end) != 3 ||
		!end || path[end] || generation != queue_generation ||
		index < 0 || index >= queue_list.count) {
		return -1;
	}
	if (queue_online) {
		if (strcmp(ext, "auto") != 0 && strcmp(ext, "mp3") != 0 && strcmp(ext, "flac") != 0) {
			return -1;
		}
		char expected[96];
		snprintf(expected, sizeof(expected), "ncttest://%u/%d.%s", generation, index, ext);
		return strcmp(path, expected) == 0 ? index : -1;
	}
	char expected[96];
	snprintf(expected, sizeof(expected), "ncttest://%u/%d.%s", generation, index, track_ext(index));
	return strcmp(path, expected) == 0 ? index : -1;
}

static bool allocate_slots(void) {
	for (int i = 0; i < 2; i++) {
		if (!slots[i].bridge) {
			slots[i].bridge = streambridge_create(STREAMBRIDGE_CAPACITY);
			if (!slots[i].bridge) {
				return false;
			}
		}
	}
	return true;
}

// Only use a source explicitly supplied for this recording and format.
// Never derive an audio URL or a VIP grant from a public share link.
static const char *resolve_track(const nctflow_track_t *track, char url[NCTTEST_URL_MAX]) {
	if (!track->key[0]) {
		ncttest_cfg_status_t status = nctteststream_load_urls(track->flac ? NULL : url, NCTTEST_URL_MAX,
			track->flac ? url : NULL, NCTTEST_URL_MAX, NULL, 0);
		return status == NCTTEST_CFG_OK ? NULL :
			(status == NCTTEST_CFG_MISSING ? "nctflow_config_missing" : "nctflow_config_invalid");
	}
	char data[NCTTEST_CONFIG_MAX_BYTES + 2];
	ncttest_cfg_status_t status = read_card("nct-flow-sources.tsv", data, sizeof(data));
	if (status != NCTTEST_CFG_OK) {
		return status == NCTTEST_CFG_MISSING ? "nctflow_source_missing" : "nctflow_config_invalid";
	}
	bool found = false;
	unsigned long long expires = 0;
	char *state;
	for (char *row = first_row(data, &state); row; row = strtok_r(NULL, "\r\n", &state)) {
		if (*row == '#') {
			continue;
		}
		char *fields[4], key[41];
		if (!split_row(row, fields) || !parse_key(fields[0], key, sizeof(key)) || strcmp(fields[0], key) ||
			(strcmp(fields[1], "mp3") && strcmp(fields[1], "flac"))) {
			return "nctflow_config_invalid";
		}
		if (strcmp(key, track->key) || strcmp(fields[1], track->flac ? "flac" : "mp3")) {
			continue;
		}
		if (found || strlen(fields[2]) > 10 || strspn(fields[2], "0123456789") != strlen(fields[2]) ||
			!nctteststream_validate_url(fields[3], url, NCTTEST_URL_MAX) ||
			!strncasecmp(url, "https://flow-share.nct.vn/", sizeof("https://flow-share.nct.vn/") - 1)) {
			return "nctflow_config_invalid";
		}
		found = true;
		expires = strtoull(fields[2], NULL, 10);
	}
	if (!found) {
		return "nctflow_source_missing";
	}
	time_t now = time(NULL);
	if (expires && (now <= 0 || (unsigned long long)now >= expires)) {
		return "nctflow_source_expired";
	}
	return NULL;
}

static void cancel_locked(void);

bool nctteststream_queue(int start_index, const nctflow_list_t *displayed,
						 char paths[NCTTEST_TRACK_COUNT][96],
						 const char *pointers[NCTTEST_TRACK_COUNT], int *queued, int *selected,
						 char *error, size_t error_size) {
	set_err(error, error_size, "");
	nctflow_list_t list;
	if (!paths || !pointers || !queued || !selected || start_index < 0) {
		set_err(error, error_size, "nctflow_config_invalid");
		return false;
	}
	if (nctteststream_list(&list, error, error_size) != NCTTEST_CFG_OK) {
		return false;
	}
	if (start_index >= list.count ||
		(displayed && (displayed->count != list.count ||
		 memcmp(displayed->tracks, list.tracks, sizeof(list.tracks)) != 0))) {
		set_err(error, error_size, "nctflow_config_invalid");
		return false;
	}
	// A missing source must not interrupt the listener's current track.
	if (list.tracks[start_index].key[0]) {
		char url[NCTTEST_URL_MAX];
		const char *failure = resolve_track(&list.tracks[start_index], url);
		memset(url, 0, sizeof(url));
		if (failure) {
			set_err(error, error_size, failure);
			return false;
		}
	}
	pthread_mutex_lock(&lock);
	if (!allocate_slots()) {
		pthread_mutex_unlock(&lock);
		set_err(error, error_size, "nctflow_stream_failed");
		return false;
	}
	cancel_locked();
	queue_list = list;
	queue_online = false;
	queue_auth_gen = 0;
	queue_generation++;
	if (!queue_generation) {
		queue_generation++;
	}

	for (int i = 0; i < list.count; i++) {
		snprintf(paths[i], 96, "ncttest://%u/%d.%s", queue_generation, i, track_ext(i));
		pointers[i] = paths[i];
	}
	*queued = list.count;
	*selected = start_index;
	pthread_mutex_unlock(&lock);
	return true;
}

bool nctteststream_queue_online(int start_index, const nctflow_list_t *displayed,
								char paths[NCTTEST_TRACK_COUNT][96],
								const char *pointers[NCTTEST_TRACK_COUNT], int *queued, int *selected,
								char *error, size_t error_size) {
	set_err(error, error_size, "");
	if (!displayed || !paths || !pointers || !queued || !selected ||
		displayed->count <= 0 || displayed->count > NCTTEST_TRACK_COUNT ||
		start_index < 0 || start_index >= displayed->count) {
		set_err(error, error_size, "nctflow_config_invalid");
		return false;
	}
	for (int i = 0; i < displayed->count; i++) {
		if (!displayed->tracks[i].key[0]) {
			set_err(error, error_size, "nctflow_config_invalid");
			return false;
		}
	}
	// Strictly never fall back to TSV/INI test playback.
	nctflow_account_status_t st;
	nctflow_online_status(&st);
	if (!nctflow_online_configured()) {
		set_err(error, error_size, "nctflow_service_unavailable");
		return false;
	}
	if (!st.has_session) {
		set_err(error, error_size, "nctflow_login_required");
		return false;
	}
	if (!nctflow_online_has_entitlement()) {
		set_err(error, error_size, st.state == NCTFLOW_ACCT_SESSION_UNVERIFIED
										   ? "nctflow_state_unverified"
										   : "nctflow_no_entitlement");
		return false;
	}

	pthread_mutex_lock(&lock);
	if (!allocate_slots()) {
		pthread_mutex_unlock(&lock);
		set_err(error, error_size, "nctflow_stream_failed");
		return false;
	}
	cancel_locked();
	queue_list = *displayed;
	queue_online = true;
	queue_auth_gen = st.auth_generation;
	queue_generation++;
	if (!queue_generation) {
		queue_generation++;
	}
	for (int i = 0; i < displayed->count; i++) {
		snprintf(paths[i], 96, "ncttest://%u/%d.auto", queue_generation, i);
		pointers[i] = paths[i];
	}
	*queued = displayed->count;
	*selected = start_index;
	pthread_mutex_unlock(&lock);
	return true;
}

static void clear_slot_meta_locked(slot_t *s) {
	s->path[0] = '\0';
	s->track_key[0] = '\0';
	s->online = false;
	s->online_refreshed = false;
	s->resolved_flac = false;
	s->resolved_claimed_kbps = 0;
	s->resolved_duration_sec = 0;
	s->resolved_url_expires_at = 0;
	s->requested_quality = NCTFLOW_QUALITY_PREFER_FLAC_320;
	s->auth_generation = 0;
	s->ticket = 0;
}

static void cancel_locked(void) {
	prepare_ticket++;
	for (int i = 0; i < 2; i++) {
		if (slots[i].bridge) {
			streambridge_cancel(slots[i].bridge);
		}
		if (!slots[i].leased) {
			clear_slot_meta_locked(&slots[i]);
		}
	}
	wanted_slot = -1;
	last_error[0] = '\0';
}

bool nctteststream_prepare(char *path, size_t path_size) {
	if (!nctteststream_owns(path)) {
		nctteststream_cancel();
		return true;
	}
	pthread_mutex_lock(&lock);
	int index = index_of(path);
	if (index < 0) {
		cancel_locked();
		snprintf(last_error, sizeof(last_error), "nctflow_config_invalid");
		pthread_mutex_unlock(&lock);
		return true;
	}

	cancel_locked();
	unsigned ticket = prepare_ticket;
	unsigned qgen = queue_generation;
	bool online = queue_online;
	unsigned expected_auth_gen = queue_auth_gen;
	nctflow_track_t track = queue_list.tracks[index];
	pthread_mutex_unlock(&lock);

	if (online) {
		nctflow_account_status_t st;
		nctflow_online_status(&st);
		if (!st.has_session || st.auth_generation != expected_auth_gen) {
			pthread_mutex_lock(&lock);
			if (ticket == prepare_ticket) {
				set_err(last_error, sizeof(last_error), "nctflow_login_required");
			}
			pthread_mutex_unlock(&lock);
			return true;
		}
		nctflow_quality_t req_q = nctflow_online_quality();
		nctflow_resolved_source_t resolved;
		char err[192] = "";
		bool ok = nctflow_online_resolve_track(track.key, req_q, &resolved, err, sizeof(err));
		// If URL is already expired before even opening, perform one refresh right away.
		if (ok && resolved.url_expires_at > 0 && (int64_t)time(NULL) >= resolved.url_expires_at) {
			nctflow_secure_zero(&resolved, sizeof(resolved));
			ok = nctflow_online_resolve_track(track.key, req_q, &resolved, err, sizeof(err));
		}

		nctflow_online_status(&st);
		pthread_mutex_lock(&lock);
		if (ticket != prepare_ticket || !st.has_session || st.auth_generation != expected_auth_gen) {
			nctflow_secure_zero(&resolved, sizeof(resolved));
			if (ticket == prepare_ticket && (!st.has_session || st.auth_generation != expected_auth_gen)) {
				set_err(last_error, sizeof(last_error), "nctflow_login_required");
			}
			pthread_mutex_unlock(&lock);
			return true;
		}
		int free_slot = slots[0].leased ? 1 : 0;
		if (!ok || slots[free_slot].leased || !slots[free_slot].bridge) {
			nctflow_secure_zero(&resolved, sizeof(resolved));
			set_err(last_error, sizeof(last_error), err[0] ? err : "nctflow_stream_failed");
			pthread_mutex_unlock(&lock);
			return true;
		}
		// Late codec finalization: rewrite URI extension BEFORE decode_detect_format()/decoder_open().
		char finalized[96];
		int fn = snprintf(finalized, sizeof(finalized), "ncttest://%u/%d.%s",
						  qgen, index, resolved.flac ? "flac" : "mp3");
		if (fn <= 0 || fn >= (int)sizeof(finalized) || (path_size > 0 && (size_t)fn >= path_size)) {
			nctflow_secure_zero(&resolved, sizeof(resolved));
			set_err(last_error, sizeof(last_error), "nctflow_stream_failed");
			pthread_mutex_unlock(&lock);
			return true;
		}
		bool started = streambridge_start_ex(slots[free_slot].bridge, resolved.url, false, resolved.extra_headers);
		if (!started) {
			nctflow_secure_zero(&resolved, sizeof(resolved));
			set_err(last_error, sizeof(last_error), "nctflow_stream_failed");
			pthread_mutex_unlock(&lock);
			return true;
		}
		if (path_size > 0) {
			memcpy(path, finalized, (size_t)fn + 1);
		}
		slot_t *s = &slots[free_slot];
		snprintf(s->path, sizeof(s->path), "%s", finalized);
		snprintf(s->track_key, sizeof(s->track_key), "%s", track.key);
		s->error_reported = false;
		s->online = true;
		s->online_refreshed = false;
		s->resolved_flac = resolved.flac;
		s->resolved_claimed_kbps = resolved.claimed_kbps;
		s->resolved_duration_sec = resolved.duration_sec;
		s->resolved_url_expires_at = resolved.url_expires_at;
		s->requested_quality = req_q;
		s->auth_generation = expected_auth_gen;
		s->ticket = ticket;
		wanted_slot = free_slot;
		last_error[0] = '\0';
		nctflow_secure_zero(&resolved, sizeof(resolved));
		pthread_mutex_unlock(&lock);
		return true;
	}

	// Read the latest mapping outside the mutex. A concurrent stop, new
	// queue or next-track request invalidates this in-flight preparation.
	char url[NCTTEST_URL_MAX];
	const char *failure = resolve_track(&track, url);
	pthread_mutex_lock(&lock);
	if (ticket != prepare_ticket) {
		memset(url, 0, sizeof(url));
		pthread_mutex_unlock(&lock);
		return true;
	}
	int free_slot = slots[0].leased ? 1 : 0;
	if (failure || slots[free_slot].leased || !slots[free_slot].bridge) {
		memset(url, 0, sizeof(url));
		set_err(last_error, sizeof(last_error), failure ? failure : "nctflow_stream_failed");
		pthread_mutex_unlock(&lock);
		return true;
	}
	bool started = streambridge_start(slots[free_slot].bridge, url, false);
	memset(url, 0, sizeof(url));
	if (!started) {
		snprintf(last_error, sizeof(last_error), "nctflow_stream_failed");
		pthread_mutex_unlock(&lock);
		return true;
	}
	clear_slot_meta_locked(&slots[free_slot]);
	snprintf(slots[free_slot].path, sizeof(slots[free_slot].path), "%s", path);
	slots[free_slot].error_reported = false;
	wanted_slot = free_slot;
	last_error[0] = '\0';
	pthread_mutex_unlock(&lock);
	return true;
}

void nctteststream_cancel(void) {
	pthread_mutex_lock(&lock);
	cancel_locked();
	pthread_mutex_unlock(&lock);
}

bool nctteststream_network_wanted(void) {
	pthread_mutex_lock(&lock);
	bool wanted = false;
	for (int i = 0; i < 2; i++) {
		if (slots[i].bridge && slots[i].path[0]) {
			streambridge_state_t state;
			streambridge_state(slots[i].bridge, &state);
			wanted |= !state.canceled && !state.failed && !state.eof;
		}
	}
	pthread_mutex_unlock(&lock);
	return wanted || nctflow_online_busy();
}

streambridge_t *nctteststream_acquire(const char *path, int *duration, int *bitrate) {
	pthread_mutex_lock(&lock);
	int index = index_of(path);
	int slot = wanted_slot;
	streambridge_t *bridge = NULL;
	bool check_refresh = false;
	char track_key[41] = "";
	nctflow_quality_t req_q = NCTFLOW_QUALITY_PREFER_FLAC_320;
	bool expected_flac = false;
	unsigned expected_auth_gen = 0;
	unsigned ticket = 0;
	int out_dur = 0;
	int out_kbps = 0;

	if (index >= 0 && slot >= 0 && !slots[slot].leased && strcmp(slots[slot].path, path) == 0) {
		slot_t *s = &slots[slot];
		bridge = s->bridge;
		if (s->online) {
			out_dur = s->resolved_duration_sec;
			out_kbps = (!s->resolved_flac && s->resolved_claimed_kbps > 0) ? s->resolved_claimed_kbps : 0;
			if (!s->online_refreshed) {
				check_refresh = true;
				snprintf(track_key, sizeof(track_key), "%s", s->track_key);
				req_q = s->requested_quality;
				expected_flac = s->resolved_flac;
				expected_auth_gen = s->auth_generation;
				ticket = s->ticket;
			}
		} else {
			out_kbps = (index == 0 && !queue_list.tracks[index].key[0]) ? 320 : 0;
		}
		s->leased = true;
	}
	pthread_mutex_unlock(&lock);

	if (!bridge) {
		return NULL;
	}

	// Single refresh retry on CDN 403/410 while session remains valid. Never logs out.
	if (check_refresh) {
		streambridge_state_t bst;
		int waited_ms = 0;
		for (;;) {
			streambridge_state(bridge, &bst);
			if (bst.opened || bst.failed || bst.canceled || waited_ms >= 12000) {
				break;
			}
			usleep(10 * 1000);
			waited_ms += 10;
		}
		if (bst.failed && !bst.canceled && (bst.http_status == 403 || bst.http_status == 410)) {
			nctflow_account_status_t ast;
			nctflow_online_status(&ast);
			nctflow_resolved_source_t refreshed;
			char err[192] = "";
			bool ok = ast.has_session && ast.auth_generation == expected_auth_gen &&
					  nctflow_online_resolve_track(track_key, req_q, &refreshed, err, sizeof(err));
			nctflow_online_status(&ast);
			pthread_mutex_lock(&lock);
			if (ticket != prepare_ticket || !ast.has_session || ast.auth_generation != expected_auth_gen) {
				nctflow_secure_zero(&refreshed, sizeof(refreshed));
				slots[slot].leased = false;
				clear_slot_meta_locked(&slots[slot]);
				if (wanted_slot == slot) {
					wanted_slot = -1;
				}
				pthread_mutex_unlock(&lock);
				return NULL;
			}
			slots[slot].online_refreshed = true;
			if (!ok || refreshed.flac != expected_flac ||
				!streambridge_start_ex(bridge, refreshed.url, false, refreshed.extra_headers)) {
				nctflow_secure_zero(&refreshed, sizeof(refreshed));
				streambridge_cancel(bridge);
				slots[slot].leased = false;
				slots[slot].error_reported = true;
				set_err(last_error, sizeof(last_error), err[0] ? err : "nctflow_source_expired");
				clear_slot_meta_locked(&slots[slot]);
				if (wanted_slot == slot) {
					wanted_slot = -1;
				}
				pthread_mutex_unlock(&lock);
				return NULL;
			}
			slots[slot].resolved_claimed_kbps = refreshed.claimed_kbps;
			slots[slot].resolved_duration_sec = refreshed.duration_sec;
			slots[slot].resolved_url_expires_at = refreshed.url_expires_at;
			out_dur = refreshed.duration_sec;
			out_kbps = (!refreshed.flac && refreshed.claimed_kbps > 0) ? refreshed.claimed_kbps : 0;
			nctflow_secure_zero(&refreshed, sizeof(refreshed));
			pthread_mutex_unlock(&lock);
		}
	}

	if (duration) {
		*duration = out_dur;
	}
	if (bitrate) {
		*bitrate = out_kbps;
	}
	return bridge;
}

bool nctteststream_verify_audio_props(const char *path, bool is_lossy, int measured_kbps,
									  int actual_sample_rate, int actual_bits,
									  nctflow_audio_verify_t *out, char *error, size_t error_size) {
	if (out) {
		memset(out, 0, sizeof(*out));
	}
	set_err(error, error_size, "");
	if (!path || !out) {
		set_err(error, error_size, "nctflow_codec_mismatch");
		return false;
	}
	pthread_mutex_lock(&lock);
	int match = -1;
	for (int i = 0; i < 2; i++) {
		if (slots[i].path[0] && strcmp(slots[i].path, path) == 0) {
			match = i;
			break;
		}
	}
	if (match < 0) {
		pthread_mutex_unlock(&lock);
		set_err(error, error_size, "nctflow_codec_mismatch");
		return false;
	}
	nctflow_resolved_source_t src;
	memset(&src, 0, sizeof(src));
	src.flac = slots[match].resolved_flac;
	src.claimed_kbps = slots[match].resolved_claimed_kbps;
	src.duration_sec = slots[match].resolved_duration_sec;
	nctflow_quality_t req_q = slots[match].requested_quality;
	bool online = slots[match].online;
	pthread_mutex_unlock(&lock);

	if (!online) {
		out->is_flac = !is_lossy;
		out->measured_kbps = measured_kbps;
		out->actual_sample_rate = actual_sample_rate;
		out->actual_bits = actual_bits;
		out->verified_flac_44100 = (!is_lossy && actual_sample_rate == 44100);
		out->verified_mp3_320 = (is_lossy && measured_kbps >= 315 && measured_kbps <= 325);
		out->valid = true;
		return true;
	}
	return nctflow_online_verify_audio_props(&src, req_q, is_lossy, measured_kbps, actual_sample_rate, actual_bits,
											 out, error, error_size);
}

void nctteststream_release(streambridge_t *bridge) {
	if (!bridge) {
		return;
	}
	pthread_mutex_lock(&lock);
	for (int i = 0; i < 2; i++) {
		if (slots[i].bridge == bridge) {
			streambridge_state_t state;
			streambridge_state(bridge, &state);
			if (state.failed && !state.canceled && !slots[i].error_reported) {
				snprintf(last_error, sizeof(last_error), "%s", map_error(state.error));
				slots[i].error_reported = true;
			}
			streambridge_cancel(bridge);
			slots[i].leased = false;
			clear_slot_meta_locked(&slots[i]);
			if (wanted_slot == i) {
				wanted_slot = -1;
			}
			break;
		}
	}
	pthread_mutex_unlock(&lock);
}

bool nctteststream_metadata(const char *path, song_metadata_t *out) {
	if (!nctteststream_owns(path)) {
		return false;
	}
	if (!out) {
		return true;
	}
	memset(out, 0, sizeof(*out));
	pthread_mutex_lock(&lock);
	int index = index_of(path);
	if (index >= 0) {
		const nctflow_track_t *track = &queue_list.tracks[index];
		const char *title = track->key[0] ? track->title : tr(track->flac ? "nctflow_track_flac" : "nctflow_track_mp3");
		snprintf(out->title, sizeof(out->title), "%s", title);
		snprintf(out->artist, sizeof(out->artist), "%s", track->key[0] ? track->artist : tr("nctflow"));
		snprintf(out->album, sizeof(out->album), "%s", tr(track->key[0] ? "nctflow" : "nctflow_test_playback"));
		out->track_number = index + 1;
		out->has_tags = true;
	}
	pthread_mutex_unlock(&lock);
	return true;
}

bool nctteststream_take_error(char *out, size_t size) {
	if (!out || !size) {
		return false;
	}
	pthread_mutex_lock(&lock);
	if (!last_error[0] && wanted_slot >= 0 && slots[wanted_slot].bridge) {
		slot_t *slot = &slots[wanted_slot];
		streambridge_state_t state;
		streambridge_state(slot->bridge, &state);
		if (state.failed && !state.canceled && !slot->error_reported) {
			snprintf(last_error, sizeof(last_error), "%s", map_error(state.error));
			slot->error_reported = true;
		}
	}
	bool have = last_error[0] != '\0';
	if (have) {
		snprintf(out, size, "%s", last_error);
		last_error[0] = '\0';
	} else {
		out[0] = '\0';
	}
	pthread_mutex_unlock(&lock);
	return have;
}

void nctteststream_destroy_for_test(void) {
	streambridge_t *to_destroy[2] = {NULL, NULL};
	pthread_mutex_lock(&lock);
	cancel_locked();
	for (int i = 0; i < 2; i++) {
		if (!slots[i].leased) {
			to_destroy[i] = slots[i].bridge;
			slots[i].bridge = NULL;
			slots[i].path[0] = '\0';
			slots[i].error_reported = false;
		}
	}
	memset(&queue_list, 0, sizeof(queue_list));
	queue_online = false;
	queue_auth_gen = 0;
	pthread_mutex_unlock(&lock);
	for (int i = 0; i < 2; i++) {
		if (to_destroy[i]) {
			streambridge_destroy(to_destroy[i]);
		}
	}
	nctflow_online_reset_for_test();
}
