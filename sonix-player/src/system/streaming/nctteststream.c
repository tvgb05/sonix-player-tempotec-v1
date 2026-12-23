#include "nctteststream.h"

#include "src/system/core/lang.h"

#include <ctype.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define NCTTEST_CONFIG_MAX_BYTES 8192

typedef struct {
	streambridge_t *bridge;
	char path[96];
	bool leased;
	bool error_reported;
} slot_t;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static slot_t slots[2];
static char card_root[512];
static char queue_urls[NCTTEST_TRACK_COUNT][NCTTEST_URL_MAX];
static bool queue_loaded;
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
		*status = NCTTEST_CFG_MISSING;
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
		*status = NCTTEST_CFG_MISSING;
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
	if (total >= NCTTEST_CONFIG_MAX_BYTES) {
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

ncttest_cfg_status_t nctteststream_load_urls(char *mp3_url, size_t mp3_size, char *flac_url, size_t flac_size,
											 char *error, size_t error_size) {
	if (mp3_url && mp3_size) {
		mp3_url[0] = '\0';
	}
	if (flac_url && flac_size) {
		flac_url[0] = '\0';
	}
	set_err(error, error_size, "");

	char root[512];
	pthread_mutex_lock(&lock);
	snprintf(root, sizeof(root), "%s", card_root);
	pthread_mutex_unlock(&lock);

	if (!root[0]) {
		set_err(error, error_size, "nctflow_config_missing");
		return NCTTEST_CFG_MISSING;
	}

	char cfg_path[600];
	size_t rlen = strlen(root);
	while (rlen > 1 && root[rlen - 1] == '/') {
		root[--rlen] = '\0';
	}
	if (snprintf(cfg_path, sizeof(cfg_path), "%s/%s", root, NCTTEST_CONFIG_FILENAME) >= (int)sizeof(cfg_path)) {
		set_err(error, error_size, "nctflow_config_invalid");
		return NCTTEST_CFG_INVALID;
	}

	char content[NCTTEST_CONFIG_MAX_BYTES + 2];
	ncttest_cfg_status_t status = NCTTEST_CFG_OK;
	if (!read_config_file(cfg_path, content, sizeof(content), &status)) {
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

bool nctteststream_owns(const char *path) { return path && strncmp(path, "ncttest://", 10) == 0; }

static const char *track_ext(int index) {
	return index == 0 ? "mp3" : index == 1 ? "flac" : NULL;
}

static int index_of(const char *path) {
	unsigned generation = 0;
	int index = -1;
	int end = 0;
	if (!queue_loaded || !nctteststream_owns(path) ||
		sscanf(path, "ncttest://%u/%d.%*s%n", &generation, &index, &end) != 2 ||
		!end || path[end] || generation != queue_generation ||
		index < 0 || index >= NCTTEST_TRACK_COUNT) {
		return -1;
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

bool nctteststream_queue(int start_index, char paths[NCTTEST_TRACK_COUNT][96],
						 const char *pointers[NCTTEST_TRACK_COUNT], int *queued, int *selected,
						 char *error, size_t error_size) {
	set_err(error, error_size, "");
	if (!paths || !pointers || !queued || !selected ||
		start_index < 0 || start_index >= NCTTEST_TRACK_COUNT) {
		set_err(error, error_size, "nctflow_config_invalid");
		return false;
	}

	char mp3_url[NCTTEST_URL_MAX];
	char flac_url[NCTTEST_URL_MAX];
	ncttest_cfg_status_t st = nctteststream_load_urls(mp3_url, sizeof(mp3_url), flac_url, sizeof(flac_url),
													  error, error_size);
	if (st != NCTTEST_CFG_OK) {
		memset(mp3_url, 0, sizeof(mp3_url));
		memset(flac_url, 0, sizeof(flac_url));
		return false;
	}

	pthread_mutex_lock(&lock);
	if (!allocate_slots()) {
		pthread_mutex_unlock(&lock);
		memset(mp3_url, 0, sizeof(mp3_url));
		memset(flac_url, 0, sizeof(flac_url));
		set_err(error, error_size, "nctflow_stream_failed");
		return false;
	}
	for (int i = 0; i < 2; i++) {
		streambridge_cancel(slots[i].bridge);
		if (!slots[i].leased) {
			slots[i].path[0] = '\0';
		}
	}
	snprintf(queue_urls[0], sizeof(queue_urls[0]), "%s", mp3_url);
	snprintf(queue_urls[1], sizeof(queue_urls[1]), "%s", flac_url);
	memset(mp3_url, 0, sizeof(mp3_url));
	memset(flac_url, 0, sizeof(flac_url));

	queue_loaded = true;
	queue_generation++;
	if (!queue_generation) {
		queue_generation++;
	}
	wanted_slot = -1;
	last_error[0] = '\0';

	for (int i = 0; i < NCTTEST_TRACK_COUNT; i++) {
		snprintf(paths[i], 96, "ncttest://%u/%d.%s", queue_generation, i, track_ext(i));
		pointers[i] = paths[i];
	}
	*queued = NCTTEST_TRACK_COUNT;
	*selected = start_index;
	pthread_mutex_unlock(&lock);
	return true;
}

static void cancel_locked(void) {
	for (int i = 0; i < 2; i++) {
		if (slots[i].bridge) {
			streambridge_cancel(slots[i].bridge);
		}
		if (!slots[i].leased) {
			slots[i].path[0] = '\0';
		}
	}
	wanted_slot = -1;
	last_error[0] = '\0';
}

bool nctteststream_prepare(char *path, size_t path_size) {
	(void)path_size;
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

	// Cancel every other slot immediately (even if leased) so an outgoing track
	// shuts down its socket right away and never keeps downloading behind the new one.
	// Only an unleased slot may be reused for the new stream.
	int free_slot = -1;
	for (int i = 0; i < 2; i++) {
		if (slots[i].bridge) {
			streambridge_cancel(slots[i].bridge);
		}
		if (!slots[i].leased) {
			slots[i].path[0] = '\0';
			if (free_slot < 0) {
				free_slot = i;
			}
		}
	}
	wanted_slot = -1;
	if (free_slot < 0 || !slots[free_slot].bridge) {
		snprintf(last_error, sizeof(last_error), "nctflow_stream_failed");
		pthread_mutex_unlock(&lock);
		return true;
	}

	char url[NCTTEST_URL_MAX];
	snprintf(url, sizeof(url), "%s", queue_urls[index]);
	bool started = streambridge_start(slots[free_slot].bridge, url, false);
	memset(url, 0, sizeof(url));
	if (!started) {
		snprintf(last_error, sizeof(last_error), "nctflow_stream_failed");
		pthread_mutex_unlock(&lock);
		return true;
	}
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
	return wanted;
}

streambridge_t *nctteststream_acquire(const char *path, int *duration, int *bitrate) {
	pthread_mutex_lock(&lock);
	int index = index_of(path);
	int slot = wanted_slot;
	streambridge_t *bridge = NULL;
	if (index >= 0 && slot >= 0 && !slots[slot].leased && strcmp(slots[slot].path, path) == 0) {
		slots[slot].leased = true;
		bridge = slots[slot].bridge;
		if (duration) {
			*duration = 0;
		}
		if (bitrate) {
			*bitrate = (index == 0) ? 320 : 0;
		}
	}
	pthread_mutex_unlock(&lock);
	return bridge;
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
			slots[i].path[0] = '\0';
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
	pthread_mutex_unlock(&lock);
	if (index == 0) {
		snprintf(out->title, sizeof(out->title), "%s", tr("nctflow_track_mp3"));
		snprintf(out->artist, sizeof(out->artist), "%s", tr("nctflow"));
		snprintf(out->album, sizeof(out->album), "%s", tr("nctflow_test_playback"));
		out->track_number = 1;
		out->has_tags = true;
	} else if (index == 1) {
		snprintf(out->title, sizeof(out->title), "%s", tr("nctflow_track_flac"));
		snprintf(out->artist, sizeof(out->artist), "%s", tr("nctflow"));
		snprintf(out->album, sizeof(out->album), "%s", tr("nctflow_test_playback"));
		out->track_number = 2;
		out->has_tags = true;
	}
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
	memset(queue_urls, 0, sizeof(queue_urls));
	queue_loaded = false;
	pthread_mutex_unlock(&lock);
	for (int i = 0; i < 2; i++) {
		if (to_destroy[i]) {
			streambridge_destroy(to_destroy[i]);
		}
	}
}
