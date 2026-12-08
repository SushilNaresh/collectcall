#ifndef CC_RUNTIME_CONFIG_H
#define CC_RUNTIME_CONFIG_H

typedef enum {
    CC_PREFIX_MODE_STRIP_REQUIRED = 0,
    CC_PREFIX_MODE_ALLOW_ALREADY_STRIPPED
} cc_prefix_mode_t;

typedef enum {
    CC_SERVICE_KEY_MODE_DISABLED = 0,
    CC_SERVICE_KEY_MODE_FROM_ONLY,
    CC_SERVICE_KEY_MODE_REQUEST_URI,
    CC_SERVICE_KEY_MODE_REQUEST_URI_AND_FROM
} cc_service_key_mode_t;

typedef enum {
    CC_MEDIA_MODE_UPDATE = 0,
    CC_MEDIA_MODE_REINVITE,
    CC_MEDIA_MODE_LOCAL_BRIDGE,
    CC_MEDIA_MODE_RTPENGINE,
    /** RE for collect prompts/DTMF; SIP UPDATE hairpin after B accepts. */
    CC_MEDIA_MODE_RTPENGINE_UPDATE
} cc_media_mode_t;

const char *cc_cfg_local_host(void);
int         cc_cfg_local_sip_port(void);

const char *cc_cfg_sbc_host(void);
const char *cc_cfg_sbc_route2(void);
int         cc_cfg_sbc_port(void);
const char *cc_cfg_sbc_next_hop(void);

const char *cc_cfg_collect_prefixes(void);
const char *cc_cfg_default_country_code(void);

cc_prefix_mode_t cc_cfg_prefix_mode(void);
const char       *cc_cfg_prefix_mode_name(void);

cc_service_key_mode_t cc_cfg_service_key_mode(void);
const char            *cc_cfg_service_key_mode_name(void);
const char            *cc_cfg_service_key_placeholder(void);

const char *cc_cfg_validation_host(void);
int         cc_cfg_validation_port(void);

const char *cc_cfg_endcall_host(void);
int         cc_cfg_endcall_port(void);

const char *cc_cfg_pani_value(void);
/* TalkXtra B INVITE only. 'N' when the env is exactly N or n.
 * C, unset, and every other value return 'C' (gstn-location from the
 * resolved subscriptionIdLocation). Collect ignores this. */
char        cc_cfg_gstn_location_source(void);

const char *cc_cfg_user_agent(void);

cc_media_mode_t cc_cfg_media_mode(void);
const char     *cc_cfg_media_mode_name(void);
/** True for update and rtpengine_update — post-accept hairpin + silence-after-ack. */
int             cc_cfg_media_uses_update(void);
/** True only for pure rtpengine — conversation stays on RE (no UPDATE). */
int             cc_cfg_media_stays_on_rtpengine(void);
/**
 * Lab/ops flag CC_RTPENGINE_UPDATE_TIMEOUT_DELETE (default 0).
 * Meaningful for update and rtpengine_update hairpin ack watchdog:
 *   0 = rtpengine_update: stay on RE if 0 acks (partial ack → delete RE);
 *       update: fallback local bridge
 *   1 = hairpin not successful → delete RE (if any) and drop the call
 *       (whitelist and non-whitelist alike)
 */
int             cc_cfg_rtpengine_update_timeout_delete(void);
/**
 * CC_RTPENGINE_ONESIDED (default 1 when unset).
 * 1 = publish A + create/create-answer B; connect (or hairpin) only on allow.
 * 0 = legacy offer + dummy answer.
 */
int             cc_cfg_rtpengine_onesided(void);

/**
 * CC_RTPENGINE_B_CREATE_ANSWER (default 0 when unset; onesided only).
 * 0 = ng "publish" B (pre-create-answer / without create answer).
 * 1 = B 200 → ng "create answer" + discard subscribe sink.
 */
int             cc_cfg_rtpengine_b_create_answer(void);

/**
 * CC_RTPENGINE_DTMF_STAMP (default 0). Onesided only: after publish A, send a
 * disposable ng offer so RE 26.2 sets call->dtmf_log_dest. Prefer 0 with a
 * dedicated RE and rtpengine.conf `dtmf-log-dest=…` (no extra port pair).
 * Set 1 only when conf has no global dest.
 */
int             cc_cfg_rtpengine_dtmf_stamp(void);

const char *cc_cfg_rtpengine_host(void);
int         cc_cfg_rtpengine_port(void);
int         cc_cfg_rtpengine_timeout_ms(void);
const char *cc_cfg_rtpengine_flags(void);
int         cc_cfg_rtpengine_dtmf_port(void);
const char *cc_cfg_rtpengine_dtmf_dest(void);
const char *cc_cfg_rtpengine_media_dir(void);

int cc_cfg_free_period_ms(void);

const char *cc_cfg_fundless_prefixes(void);
const char *cc_cfg_negative_prefixes(void);
/* CC_FUNDLESS_PREFIXES — TalkXtra candidate (ENABLE=1 → PROFILE) and
 * low-balance wait / collect initiate source=LOW_BALANCE. */
int         cc_cfg_is_fundless_prefix(const char *prefix);
/* CC_NEGATIVE_PREFIXES — straight NEGATIVE_BALANCE; never TalkXtra.
 * If also in FUNDLESS, negative wins (no PROFILE). */
int         cc_cfg_is_negative_prefix(const char *prefix);

int cc_cfg_validation_timeout_ms(void);
int cc_cfg_b_dtmf_timeout_sec(void);
const char *cc_cfg_b_number_prefixes(void);
int cc_cfg_rtp_port_start(void);
int cc_cfg_rtp_port_count(void);
int cc_cfg_max_calls(void);
int cc_cfg_log_level(void);
/* CC_LOG_DIR: directory for collect_call_*.log. Unset/empty → CC_APP_LOG_DIR
 * ("logs", relative to process CWD). */
const char *cc_cfg_log_dir(void);
/* CC_SIP_METHOD_LOG: level-3 one-line [SIP] method+Call-ID (default 1).
 * Full SIP dumps remain PJSUA msg_logging at level 4. Set 0 to disable. */
int cc_cfg_sip_method_log(void);

/**
 * Soft admission caps (0 = disabled). Reject new A INVITEs with 503 when
 * exceeded so PJSUA SIP/timer paths stay responsive under CPS.
 * CC_ADMISSION_MAX_CALLS — max pjsua_call_get_count() (A+B legs).
 * CC_ADMISSION_TIMER_HEAP_MAX — max pj_timer_heap_count().
 */
int cc_cfg_admission_max_calls(void);
int cc_cfg_admission_timer_heap_max(void);

/*
 * TalkXtra (CC_TALKXTRA_*). Each API has its own UDP host/port so they can
 * be split later without code changes.
 */
int         cc_cfg_talkxtra_enabled(void);
const char *cc_cfg_talkxtra_profile_host(void);
int         cc_cfg_talkxtra_profile_port(void);
int         cc_cfg_talkxtra_profile_timeout_ms(void);
/* CC_TALKXTRA_PROFILE_STRIP_PREFIXES: comma list (e.g. "08084") removed from
 * the caller before it is sent to the profile API only. */
const char *cc_cfg_talkxtra_profile_strip_prefixes(void);
const char *cc_cfg_talkxtra_initiate_host(void);
int         cc_cfg_talkxtra_initiate_port(void);
int         cc_cfg_talkxtra_initiate_timeout_ms(void);
const char *cc_cfg_talkxtra_end_host(void);
int         cc_cfg_talkxtra_end_port(void);
int         cc_cfg_talkxtra_end_retries(void);
const char *cc_cfg_talkxtra_source(void);
const char *cc_cfg_talkxtra_api_key(void);
const char *cc_cfg_talkxtra_tenant_id(void);
int         cc_cfg_talkxtra_dtmf_wait_ms(void);
int         cc_cfg_talkxtra_max_attempts(void);
/** digit '1' or '2'; "" for anything else or when unset. */
const char *cc_cfg_talkxtra_location_id(char digit);
/* CC_TALKXTRA_B_PREFIX: digits prepended to the B INVITE Request-URI
 * (before serviceKey+B) on TalkXtra only. Empty = no extra prefix. */
const char *cc_cfg_talkxtra_b_prefix(void);

#endif /* CC_RUNTIME_CONFIG_H */
