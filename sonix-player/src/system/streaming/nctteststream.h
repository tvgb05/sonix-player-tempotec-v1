#ifndef NCTTESTSTREAM_H
#define NCTTESTSTREAM_H

#include "streambridge.h"
#include "src/system/library/metadata.h"
#include "src/system/streaming/nctflow_online.h"

#include <stdbool.h>
#include <stddef.h>

#define NCTTEST_URL_MAX 1024
#define NCTTEST_CONFIG_FILENAME "nct-test-urls.ini"
#define NCTTEST_TRACK_COUNT 16

typedef struct {
	char key[41];
	char title[128];
	char artist[96];
	bool flac;
} nctflow_track_t;

typedef struct {
	int count;
	nctflow_track_t tracks[NCTTEST_TRACK_COUNT];
} nctflow_list_t;

typedef enum {
	NCTTEST_CFG_OK = 0,
	NCTTEST_CFG_MISSING,
	NCTTEST_CFG_INVALID,
} ncttest_cfg_status_t;

void nctteststream_set_card_root(const char *sd_root);
bool nctteststream_validate_url(const char *raw, char *out, size_t out_size);
ncttest_cfg_status_t nctteststream_load_urls(char *mp3_url, size_t mp3_size, char *flac_url, size_t flac_size,
											 char *error, size_t error_size);

// Empty keys identify the two legacy test rows. Never expose media URLs to LVGL.
ncttest_cfg_status_t nctteststream_list(nctflow_list_t *list, char *error, size_t error_size);
bool nctteststream_owns(const char *path);
bool nctteststream_queue(int start_index, const nctflow_list_t *displayed,
						 char paths[NCTTEST_TRACK_COUNT][96],
						 const char *pointers[NCTTEST_TRACK_COUNT], int *queued, int *selected,
						 char *error, size_t error_size);

// Online Flow queue (strictly separated from v2 TSV/INI test playback).
// Uses opaque .auto URIs finalized to .mp3/.flac inside nctteststream_prepare().
bool nctteststream_queue_online(int start_index, const nctflow_list_t *displayed,
								char paths[NCTTEST_TRACK_COUNT][96],
								const char *pointers[NCTTEST_TRACK_COUNT], int *queued, int *selected,
								char *error, size_t error_size);

typedef void (*nctteststream_ready_cb)(const char *finalized_path, void *user);

void nctteststream_set_ready_cb(nctteststream_ready_cb cb, void *user);
bool nctteststream_ready_current(const char *finalized_path);

bool nctteststream_validate_opened(const char *path, bool is_lossy, int measured_kbps,
								   int actual_sample_rate, int actual_bits,
								   char *error, size_t error_size);
bool nctteststream_last_verified_audio(nctflow_audio_verify_t *out);

bool nctteststream_verify_audio_props(const char *path, bool is_lossy, int measured_kbps,
									  int actual_sample_rate, int actual_bits,
									  nctflow_audio_verify_t *out, char *error, size_t error_size);

// Registered with device_state_add_prepare_cb() when the nctflow addon is on.
// For online mode, the first call queues async resolution and returns false so
// LVGL never waits on HTTP; ready_cb restarts playback with the finalized path.
bool nctteststream_prepare(char *path, size_t path_size);
void nctteststream_cancel(void);
bool nctteststream_network_wanted(void);

streambridge_t *nctteststream_acquire(const char *path, int *duration, int *bitrate);
void nctteststream_release(streambridge_t *bridge);
bool nctteststream_metadata(const char *path, song_metadata_t *out);
bool nctteststream_take_error(char *out, size_t size);

// For test teardown/sync only.
bool nctteststream_wait_prepare_for_test(int timeout_ms);
void nctteststream_destroy_for_test(void);

#endif /* NCTTESTSTREAM_H */
