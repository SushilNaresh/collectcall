#ifndef CC_UTILS_H
#define CC_UTILS_H

#include <pthread.h>
#include <pjsua-lib/pjsua.h>
#include <pjmedia/sdp.h>
#include "session.h"

typedef struct {
    char dialed_digits[128];
    char matched_prefix[32];
    char sponsor_raw[128];
    int  prefix_matched;
    int  already_stripped;
} cc_collect_number_t;

/*
 * utils.h — SDP, SIP header, URI and media helpers
 */

/* ── URI / number ───────────────────────────────────────────────────────── */

/**
 * Return the effective collect-call prefix.
 * CC_COLLECT_PREFIX from the environment overrides the compile-time default
 * when it contains only digits and fits the configured prefix buffer.
 */
const char *cc_collect_prefix(void);

/** Return PJ_TRUE when the effective prefix came from the environment. */
pj_bool_t cc_collect_prefix_is_env_override(void);

/** Extract the user part from a raw URI/header value without normalizing it. */
pj_status_t cc_extract_uri_user(const char *identity,
                                char *user,
                                pj_size_t user_len);

/** Extract Request-URI text and user from the raw incoming INVITE. */
pj_status_t cc_extract_request_uri_user(pjsip_rx_data *rdata,
                                        char *raw_uri,
                                        pj_size_t raw_uri_len,
                                        char *user,
                                        pj_size_t user_len);

/** Extract To header user from the raw incoming INVITE. */
pj_status_t cc_extract_to_header_user(pjsip_rx_data *rdata,
                                      char *user,
                                      pj_size_t user_len);

/** Extract user from the Diversion header (call-forward scenarios). */
pj_status_t cc_extract_diversion_user(pjsip_msg *msg,
                                      char *user,
                                      pj_size_t user_len);

/** Extract user from a pj_str_t URI-like value. */
pj_status_t cc_extract_pj_uri_user(const pj_str_t *uri,
                                   char *user,
                                   pj_size_t user_len);

/** Apply configured collect-call prefix list and prefix mode. */
pj_status_t cc_split_collect_number(const char *dialed_raw,
                                    cc_collect_number_t *result);

/** Normalize phone/user input into an MSISDN using CC_DEFAULT_COUNTRY_CODE. */
pj_status_t cc_normalize_msisdn(const char *input,
                                char *normalized,
                                pj_size_t normalized_len);

/**
 * Validate a normalized B-party MSISDN.
 * Rules:
 *   - Exactly 10 digits → valid (local format already stripped)
 *   - More than 10 digits → strip a known prefix (0, 234, 313, or
 *     whatever CC_B_NUMBER_PREFIXES lists); remaining must be 10 digits
 *   - Less than 10 digits → invalid
 * Returns PJ_SUCCESS if valid, PJ_EINVAL if not.
 */
pj_status_t cc_validate_b_number(const char *normalized);

/**
 * Strip the collect prefix from a Request-URI user part.
 * Input:  "sip:<prefix>9876543@ims.operator.net"
 * Output: fills b_number (e.g. "9876543"), returns PJ_SUCCESS or PJ_ENOTFOUND
 */
pj_status_t cc_extract_b_number(const pj_str_t *local_uri,
                                 char *b_number, pj_size_t b_number_len);

/**
 * Build a SIP Request-URI for B (uses SBC host:port).
 * Output: "sip:9876543@sbc_host:sbc_port" in buf.
 */
pj_status_t cc_build_b_uri(const char *b_number,
                           char *buf,
                           pj_size_t buf_len);

/**
 * Build a SIP From URI for the B-leg INVITE (uses local host:port).
 * Output: "sip:9876543@local_host:local_port;user=phone" in buf.
 */
pj_status_t cc_build_b_from_uri(const char *b_number,
                                char *buf,
                                pj_size_t buf_len);

/** Extract the user part from a SIP/SIPS/TEL identity string. */
pj_status_t cc_extract_identity_user(const char *identity,
                                     char *user,
                                     pj_size_t user_len);

/** Extract icid-value from a P-Charging-Vector header value. */
pj_status_t cc_extract_pcv_icid(const char *pcv,
                                char *icid,
                                pj_size_t icid_len);

/** Format epoch seconds as fixed Nigeria local time (UTC+01:00). */
pj_status_t cc_format_nigeria_time(time_t timestamp,
                                   char *buf,
                                   size_t buf_len);

/* ── SDP helpers ────────────────────────────────────────────────────────── */

/**
 * Extract the RTP ip:port from a parsed SDP session.
 * Returns PJ_SUCCESS and fills ep on success.
 */
pj_status_t cc_sdp_extract_rtp(const pjmedia_sdp_session *sdp,
                                cc_rtp_ep_t *ep);

/**
 * Parse SDP text and store the phone's audio c=/m= into session->rtp_a
 * (for_a=1) or session->rtp_b (for_a=0). Used by rtpengine_update hairpin.
 */
void cc_session_stash_phone_rtp_from_sdp(cc_session_t *session, int for_a,
                                         const char *sdp_text);

/**
 * Detect bypass mode from the SDP connection address.
 * Compares c= IP against CC_MGW_SUBNETS.
 */
cc_bypass_mode_t cc_sdp_detect_bypass(const pjmedia_sdp_session *sdp);

/**
 * Build a new SDP session (cloned from orig) with the connection address
 * and audio port replaced by new_ip:new_port.
 * Used for DIRECT hairpin UPDATE SDP.
 * Returns a pool-allocated pjmedia_sdp_session on success, NULL on error.
 */
pjmedia_sdp_session *cc_sdp_rewrite_rtp(pj_pool_t *pool,
                                          const pjmedia_sdp_session *orig,
                                          const char *new_ip, int new_port);
/**
 * Log local/remote RTP transport info for a call.
 * Returns PJ_SUCCESS if info was read.
 */
pj_status_t cc_log_call_rtp_info(pjsua_call_id call_id, const char *tag);

/**
 * Read learned remote RTP source address for a call into ep.
 * Works after RTP packets have started flowing.
 */
pj_status_t cc_get_call_remote_rtp(pjsua_call_id call_id, cc_rtp_ep_t *ep);

/* ── SIP header helpers ─────────────────────────────────────────────────── */

/**
 * Capture forwarded operator headers from a received SIP message into
 * the session's fwd_hdrs array.
 * msg is the pjsip_rx_data->msg_info.msg from the incoming INVITE.
 */
void cc_capture_fwd_headers(pjsip_msg *msg, cc_session_t *session);

/**
 * Append all forwarded headers from the session to a pjsip_tx_data.
 * Note: X-Orig-SBC is also injected on every B2BUA→Kamailio TX by
 * mod-cc-x-orig-sbc (`src/x_orig_sbc.c`); this helper is idempotent-safe
 * with that path when used on make_call.
 */
void cc_append_fwd_headers(pjsip_tx_data *tdata, const cc_session_t *session);

/**
 * Append a single name:value header to a tx_data.
 */
void cc_append_header(pjsip_tx_data *tdata,
                      pj_pool_t *pool,
                      const char *name,
                      const char *value);

/* ── Media / conf helpers ───────────────────────────────────────────────── */

/**
 * Create a looping (or one-shot) WAV player and connect it to the
 * given call's conference port. Prefers the in-memory PCM cache.
 * Returns a player handle on success, PJSUA_INVALID_ID on error.
 */
pjsua_player_id cc_start_wav(pjsua_call_id call_id,
                              const char *wav_path,
                              pj_bool_t loop);

/**
 * Stop and destroy a WAV player, disconnecting it from the call.
 */
void cc_stop_wav(pjsua_player_id player_id, pjsua_call_id call_id);

/** Duration of an active player (cached PCM or file), milliseconds. */
int cc_wav_player_duration_ms(pjsua_player_id player_id);

void cc_media_qos_init(int max_calls);
int  cc_line_echo_enabled(void);
void cc_tune_audio_codecs(void);
void cc_on_stream_precreate(pjsua_call_id call_id,
                            pjsua_on_stream_precreate_param *param);
void cc_on_stream_created2(pjsua_call_id call_id,
                           pjsua_on_stream_created_param *param);
void cc_on_stream_destroyed(pjsua_call_id call_id,
                            pjmedia_stream *strm,
                            unsigned stream_idx);

/**
 * Disconnect a call's conf slot from the master mix (slot 0) in both
 * directions, preventing audio leaking between unrelated calls.
 */
void cc_isolate_call_from_master(pjsua_call_id call_id);

/**
 * Bridge two calls — connect their conference ports bidirectionally.
 */
pj_status_t cc_bridge_calls(pjsua_call_id call_a, pjsua_call_id call_b);


/**
 * Unbridge two calls — disconnect their conference ports bidirectionally.
 */
pj_status_t cc_unbridge_calls(pjsua_call_id call_a, pjsua_call_id call_b);
void        cc_silence_call(pjsua_call_id call_id);
void cc_resume_call_tx(pjsua_call_id call_id);   /* NEW */
void        cc_spawn_bypass_rtp_watchdog(cc_session_t *session,
                                         pjsua_call_id call_a,
                                         pjsua_call_id call_b);


/* ── Misc ───────────────────────────────────────────────────────────────── */

/** Mark and log the final collect-call end status once. */
void cc_session_mark_end(cc_session_t *session,
                         const char *status,
                         const char *reason);

/** Log final collect-call end fields once using status/reason already in session. */
void cc_session_log_end(cc_session_t *session);

/** Hangup a call safely, ignoring all errors. */
pj_status_t cc_safe_hangup(pjsua_call_id call_id, pjsip_status_code code);

/**
 * Serialize pjsua_call_answer2 across the process.
 * Concurrent answer2 holds the global PJSUA mutex (media/UDP bind) and
 * starves SIP threads — INVITE sits unanswered until Kam fr_timer (~5s).
 * If lock_wait_ms_out is non-NULL, stores milliseconds spent waiting for
 * the answer2 lock (0 if acquired immediately).
 */
pj_status_t cc_call_answer2_serialized(pjsua_call_id call_id,
                                       const pjsua_call_setting *opt,
                                       unsigned code,
                                       const pj_str_t *reason,
                                       const pjsua_msg_data *msg_data,
                                       long long *lock_wait_ms_out);

/** Portable millisecond sleep. */
void cc_sleep_ms(int ms);

/** CLOCK_MONOTONIC milliseconds (for [A-TIMING] / latency logs). */
long long cc_monotonic_ms(void);

/**
 * pthread_create wrapper that sets a reduced stack size (128 KB).
 * All per-call threads use this to keep memory footprint manageable
 * at high session counts. 128 KB gives ~9x headroom over measured
 * peak stack usage (~14 KB) across all thread functions.
 */
int cc_pthread_create(pthread_t *t, void *(*fn)(void *), void *arg);

#endif /* CC_UTILS_H */
