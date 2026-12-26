#ifndef NCTFLOW_ONLINE_H
#define NCTFLOW_ONLINE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NCTFLOW_URL_MAX 1024
#define NCTFLOW_HEADERS_MAX 512
#define NCTFLOW_PHONE_MAX 32
#define NCTFLOW_PASSWORD_MAX 128
#define NCTFLOW_TOKEN_MAX 256
#define NCTFLOW_SESSION_FILENAME "nctflow-session.json"

typedef enum {
	NCTFLOW_QUALITY_MP3_320 = 0,
	NCTFLOW_QUALITY_FLAC_ONLY = 1,
	NCTFLOW_QUALITY_PREFER_FLAC_320 = 2,
} nctflow_quality_t;

typedef enum {
	NCTFLOW_VERDICT_UNVERIFIED = 0,
	NCTFLOW_VERDICT_ALLOWED,
	NCTFLOW_VERDICT_DENIED,
} nctflow_verdict_t;

typedef enum {
	NCTFLOW_ACCT_SIGNED_OUT = 0,
	NCTFLOW_ACCT_BUSY,
	NCTFLOW_ACCT_UNAVAILABLE,
	NCTFLOW_ACCT_SESSION_UNVERIFIED,
	NCTFLOW_ACCT_SESSION_EXPIRED,
	NCTFLOW_ACCT_VIP_FOUNDER,
	NCTFLOW_ACCT_VIP_FLOW,
	NCTFLOW_ACCT_NO_ENTITLEMENT,
	NCTFLOW_ACCT_ENTITLEMENT_UNVERIFIED,
	NCTFLOW_ACCT_OTP_REQUIRED,
	NCTFLOW_ACCT_DEVICE_LIMIT,
	NCTFLOW_ACCT_CLOCK_SKEW,
	NCTFLOW_ACCT_SESSION_REVOKED,
	NCTFLOW_ACCT_TRANSIENT_ERROR,
} nctflow_acct_state_t;

typedef enum {
	NCTFLOW_EXP_UNKNOWN = 0,
	NCTFLOW_EXP_CLOCK_UNSYNCED,
	NCTFLOW_EXP_EXPIRED,
	NCTFLOW_EXP_VALID,
} nctflow_exp_status_t;

typedef enum {
	NCTFLOW_STORE_NONE = 0,
	NCTFLOW_STORE_INTERNAL_0600,
	NCTFLOW_STORE_RAM_ONLY,
} nctflow_store_mode_t;

typedef struct {
	nctflow_acct_state_t state;
	nctflow_store_mode_t store_mode;
	bool has_session;
	nctflow_verdict_t founder_verdict;
	bool founder_verified;
	int founder_no;
	nctflow_verdict_t flow_vip_verdict;
	bool flow_vip_verified;
	int64_t session_expires_at;
	int64_t entitlement_checked_at;
	unsigned auth_generation;
	char display_name[64];
	char error_key[64];
} nctflow_account_status_t;

typedef struct {
	char url[NCTFLOW_URL_MAX];
	char extra_headers[NCTFLOW_HEADERS_MAX];
	bool flac;
	int claimed_kbps;
	int claimed_sample_rate;
	int duration_sec;
	int64_t url_expires_at;
	nctflow_verdict_t full_track_verdict;
	bool full_track_verified;
} nctflow_resolved_source_t;

typedef struct {
	bool valid;
	bool is_flac;
	int claimed_kbps;
	int measured_kbps;
	int actual_sample_rate;
	int actual_bits;
	bool verified_flac_44100;
	bool verified_mp3_320;
} nctflow_audio_verify_t;

// Test/harness binding. Inactive (NULL) in production firmware, which reports
// nctflow_service_unavailable instead of using extracted secrets or spoofing.
typedef struct {
	const char *api_base;
	const char *allowed_cdn_host;
	bool allow_http_loopback;
	bool allow_relaxed_tls_for_test;
	const char *session_dir_override;
	bool force_ram_only;
	int64_t now_override;
	bool fail_session_save;
} nctflow_test_config_t;

void nctflow_secure_zero(void *ptr, size_t len);
bool nctflow_normalize_vn_phone(const char *raw, char *out, size_t out_size);
int64_t nctflow_online_now(void);
nctflow_exp_status_t nctflow_check_expiry(int64_t expires_at, int64_t now_sec);

void nctflow_online_set_card_root(const char *sd_root);
void nctflow_online_init(void);
void nctflow_online_status(nctflow_account_status_t *out);
bool nctflow_online_busy(void);
bool nctflow_online_configured(void);
bool nctflow_online_has_entitlement(void);

nctflow_quality_t nctflow_online_quality(void);
void nctflow_online_set_quality(nctflow_quality_t q);

// Always scrubs password_buf via nctflow_secure_zero() before returning.
bool nctflow_online_login(const char *raw_phone, char *password_buf, size_t password_buf_size,
						  char *error_out, size_t error_size);
bool nctflow_online_verify_session(char *error_out, size_t error_size);
void nctflow_online_logout(bool notify_server);

bool nctflow_online_resolve_track(const char *track_key, nctflow_quality_t quality,
								  nctflow_resolved_source_t *out, char *error_out, size_t error_size);

bool nctflow_online_verify_audio_props(const nctflow_resolved_source_t *src, nctflow_quality_t req_quality,
									   bool is_lossy, int measured_kbps, int actual_sample_rate, int actual_bits,
									   nctflow_audio_verify_t *out, char *error_out, size_t error_size);

// Full explanation and short row-value translation keys for the account state.
const char *nctflow_acct_state_key(nctflow_acct_state_t state);
const char *nctflow_acct_short_key(nctflow_acct_state_t state);

// Test harness hooks (safe no-op defaults when unused).
void nctflow_online_set_test_config(const nctflow_test_config_t *cfg);
void nctflow_online_reset_for_test(void);

#endif /* NCTFLOW_ONLINE_H */
