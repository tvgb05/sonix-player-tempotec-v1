#ifndef NCTTESTSTREAM_H
#define NCTTESTSTREAM_H

#include "streambridge.h"
#include "src/system/library/metadata.h"

#include <stdbool.h>
#include <stddef.h>

#define NCTTEST_URL_MAX 1024
#define NCTTEST_CONFIG_FILENAME "nct-test-urls.ini"
#define NCTTEST_TRACK_COUNT 2

typedef enum {
	NCTTEST_CFG_OK = 0,
	NCTTEST_CFG_MISSING,
	NCTTEST_CFG_INVALID,
} ncttest_cfg_status_t;

void nctteststream_set_card_root(const char *sd_root);
bool nctteststream_validate_url(const char *raw, char *out, size_t out_size);
ncttest_cfg_status_t nctteststream_load_urls(char *mp3_url, size_t mp3_size, char *flac_url, size_t flac_size,
											 char *error, size_t error_size);

bool nctteststream_owns(const char *path);
bool nctteststream_queue(int start_index, char paths[NCTTEST_TRACK_COUNT][96],
						 const char *pointers[NCTTEST_TRACK_COUNT], int *queued, int *selected,
						 char *error, size_t error_size);

// Registered with device_state_add_prepare_cb() when the nctflow addon is on.
bool nctteststream_prepare(char *path, size_t path_size);
void nctteststream_cancel(void);
bool nctteststream_network_wanted(void);

streambridge_t *nctteststream_acquire(const char *path, int *duration, int *bitrate);
void nctteststream_release(streambridge_t *bridge);
bool nctteststream_metadata(const char *path, song_metadata_t *out);
bool nctteststream_take_error(char *out, size_t size);

// For test teardown only: joins worker threads and frees unleased slot memory.
void nctteststream_destroy_for_test(void);

#endif /* NCTTESTSTREAM_H */
