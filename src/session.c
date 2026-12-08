/*
 * session.c — CollectCallSession lifecycle
 */
#include "session.h"
#include "config.h"
#include "runtime_config.h"
#include "rtpengine.h"
#include "sip_method_log.h"
#include "x_orig_sbc.h"
#include "utils.h"
#include "worker.h"

#include <pj/pool.h>
#include <pj/os.h>
#include <pjsua-lib/pjsua_internal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#if defined(__GLIBC__)
#include <malloc.h>
#endif

#define THIS_FILE "session"

/* Progressive log ctx: always same keys; "-" when unknown. */
void cc_log_ctx(const cc_session_t *s, char *buf, size_t buflen)
{
    char a_buf[16], b_buf[16];
    const char *a_slot_s = "-";
    const char *b_slot_s = "-";
    const char *sip = "-";
    const char *re  = "-";
    const char *a_ms = "-";
    const char *b_ms = "-";
    unsigned serial = 0;
    int a_slot = -1, b_slot = -1;

    if (!buf || buflen == 0)
        return;
    if (!s) {
        snprintf(buf, buflen,
                 "sip_call_id=- serial=- a_slot=- b_slot=- "
                 "re_call_id=- a_msisdn=- b_msisdn=-");
        return;
    }

    serial = s->session_serial;
    if (s->call_id[0])
        sip = s->call_id;
    if (s->rtpengine_call_id[0])
        re = s->rtpengine_call_id;
    if (s->caller_msisdn[0])
        a_ms = s->caller_msisdn;
    else if (s->caller_msisdn_normalized[0])
        a_ms = s->caller_msisdn_normalized;
    if (s->sponsor_msisdn_normalized[0])
        b_ms = s->sponsor_msisdn_normalized;
    else if (s->b_number[0])
        b_ms = s->b_number;

    if (s->call_a != PJSUA_INVALID_ID)
        a_slot = (int)s->call_a;
    else if (s->call_a_last != PJSUA_INVALID_ID)
        a_slot = (int)s->call_a_last;
    if (s->call_b != PJSUA_INVALID_ID)
        b_slot = (int)s->call_b;
    else if (s->call_b_last != PJSUA_INVALID_ID)
        b_slot = (int)s->call_b_last;

    if (a_slot >= 0) {
        snprintf(a_buf, sizeof(a_buf), "%d", a_slot);
        a_slot_s = a_buf;
    }
    if (b_slot >= 0) {
        snprintf(b_buf, sizeof(b_buf), "%d", b_slot);
        b_slot_s = b_buf;
    }

    snprintf(buf, buflen,
             "sip_call_id=%s serial=%u a_slot=%s b_slot=%s "
             "re_call_id=%s a_msisdn=%s b_msisdn=%s",
             sip, serial, a_slot_s, b_slot_s, re, a_ms, b_ms);
}

/*
 * Dedicated caching pool for session objects.
 *
 * WHY NOT pjsua_get_pool_factory():
 *   pj_caching_pool never returns freed blocks to the OS — it holds them
 *   in a free list bounded by max_capacity (PJSUA's default = 0 = unlimited).
 *   Under load, every destroyed session's 8KB pool block accumulates in
 *   PJSUA's cache. RSS grows monotonically with peak session count and
 *   never shrinks, even after all calls end.
 *
 * FIX: own caching pool with max_capacity = peak_sessions * pool_block_size.
 *   Blocks beyond the cap are freed directly to the OS via free().
 *   Peak = CC_MAX_CALLS/2 sessions * CC_POOL_INIT_SIZE bytes each.
 *   This bounds the cached pool memory to ~64MB at CC_MAX_CALLS=8192.
 */
#define CC_SESSION_POOL_CAP  ((pj_size_t)(CC_MAX_CALLS / 2) * CC_POOL_INIT_SIZE)

static pj_caching_pool g_session_cp;
static int             g_session_cp_init = 0;

/* Live session count — leak canary: should track active calls, not grow. */
static _Atomic int     g_sessions_live = 0;
static _Atomic long    g_sessions_created = 0;
static _Atomic long    g_sessions_destroyed = 0;
static _Atomic long    g_finalize_ok = 0;
static _Atomic long    g_finalize_blocked_hits = 0;
static _Atomic long    g_blk_b_orig = 0;
static _Atomic long    g_blk_accept = 0;
static _Atomic long    g_blk_treat = 0;
static _Atomic long    g_blk_mca = 0;
static _Atomic long    g_blk_ring = 0;
static _Atomic long    g_blk_dtmf = 0;

int cc_session_live_count(void)
{
    return atomic_load_explicit(&g_sessions_live, memory_order_relaxed);
}

/* Read /proc/self/status fields (KiB). Missing keys stay 0. */
static void read_self_vm(long *rss_kib, long *peak_kib, long *data_kib,
                         long *threads)
{
    FILE *f;
    char line[128];

    if (rss_kib) *rss_kib = 0;
    if (peak_kib) *peak_kib = 0;
    if (data_kib) *data_kib = 0;
    if (threads) *threads = 0;

    f = fopen("/proc/self/status", "r");
    if (!f)
        return;
    while (fgets(line, sizeof(line), f)) {
        long v = 0;
        if (rss_kib && sscanf(line, "VmRSS: %ld", &v) == 1)
            *rss_kib = v;
        else if (peak_kib && sscanf(line, "VmHWM: %ld", &v) == 1)
            *peak_kib = v;
        else if (data_kib && sscanf(line, "VmData: %ld", &v) == 1)
            *data_kib = v;
        else if (threads && sscanf(line, "Threads: %ld", &v) == 1)
            *threads = v;
    }
    fclose(f);
}

/*
 * glibc heap view (MiB). in_use = live malloc'd bytes (pools + PJSUA + app);
 * free = freed but still held by glibc (fragmentation / per-thread arenas —
 * never shows in caching-pool counters); mmap = large blocks. -1 if unknown.
 */
static void read_heap_mib(long *in_use, long *free_held, long *mmap_mib)
{
    *in_use = *free_held = *mmap_mib = -1;
#if defined(__GLIBC__) && \
    (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 33))
    {
        struct mallinfo2 mi = mallinfo2();
        *in_use = (long)(mi.uordblks / (1024 * 1024));
        *free_held = (long)(mi.fordblks / (1024 * 1024));
        *mmap_mib = (long)(mi.hblkhd / (1024 * 1024));
    }
#endif
}

static _Atomic long long g_leak_stats_last_ms = 0;

static void emit_leak_stats(const char *why)
{
    /* Deltas are vs the previous leak-stats line of any why=. A heartbeat
     * racing a throttled line only skews one delta; absolutes stay exact. */
    static long prev_rss_kib = -1;
    static long prev_created = 0, prev_destroyed = 0;
    int timer_heap = 0, wq = 0, aq = 0;
    unsigned long timer_drops = 0, wq_drops = 0;
    unsigned active_calls = 0;
    int re_map = 0;
    long rss_kib = 0, peak_kib = 0, data_kib = 0, threads = 0;
    long heap_used = -1, heap_free = -1, heap_mmap = -1;
    long created, destroyed, d_rss, d_created, d_destroyed;
    size_t pjsua_cap_mib = 0, pjsua_free_mib = 0, pjsua_used = 0;
    size_t sess_cap_mib = 0, sess_free_mib = 0, sess_used = 0;

    read_self_vm(&rss_kib, &peak_kib, &data_kib, &threads);
    read_heap_mib(&heap_used, &heap_free, &heap_mmap);
    created = (long)atomic_load_explicit(&g_sessions_created,
                                         memory_order_relaxed);
    destroyed = (long)atomic_load_explicit(&g_sessions_destroyed,
                                           memory_order_relaxed);
    d_rss = (prev_rss_kib < 0) ? 0 : (rss_kib - prev_rss_kib) / 1024;
    d_created = created - prev_created;
    d_destroyed = destroyed - prev_destroyed;
    prev_rss_kib = rss_kib;
    prev_created = created;
    prev_destroyed = destroyed;
    /* Safe before workers / after pjsua_create: queue stats are atomics;
     * call_get_count needs library up (boot is after pjsua_start). */
    cc_worker_get_queue_stats(&timer_heap, &wq, &aq, &timer_drops, &wq_drops);
    if (pjsua_get_state() >= PJSUA_STATE_INIT)
        active_calls = pjsua_call_get_count();
    re_map = cc_rtpengine_re_map_count();

    /* Caching-pool free-list size vs cap — explains RSS that stays high
     * after live drops (retention). used_count = pools still checked out. */
    if (pjsua_get_state() >= PJSUA_STATE_INIT && pjsua_var.pool) {
        pjsua_cap_mib = (size_t)(pjsua_var.cp.max_capacity / (1024 * 1024));
        pjsua_free_mib = (size_t)(pjsua_var.cp.capacity / (1024 * 1024));
        pjsua_used = (size_t)pjsua_var.cp.used_count;
    }
    if (g_session_cp_init) {
        sess_cap_mib = (size_t)(g_session_cp.max_capacity / (1024 * 1024));
        sess_free_mib = (size_t)(g_session_cp.capacity / (1024 * 1024));
        sess_used = (size_t)g_session_cp.used_count;
    }

    PJ_LOG(2, ("session",
               "[SESSION] leak-stats why=%s live=%d created=%ld destroyed=%ld "
               "d_created=%ld d_destroyed=%ld "
               "active_calls=%u re_map=%d "
               "rss_mib=%ld d_rss_mib=%ld peak_mib=%ld data_mib=%ld threads=%ld "
               "heap_used_mib=%ld heap_free_mib=%ld heap_mmap_mib=%ld "
               "pjsua_cp_free_mib=%zu/%zu pjsua_used_pools=%zu "
               "sess_cp_free_mib=%zu/%zu sess_used_pools=%zu "
               "finalize_ok=%ld blocked_hits=%ld "
               "blk_b_orig=%ld blk_accept=%ld blk_treat=%ld blk_mca=%ld "
               "blk_ring=%ld blk_dtmf=%ld "
               "timer_heap=%d wq=%d aq=%d timer_post_drops=%lu wq_drops=%lu",
               why ? why : "-",
               cc_session_live_count(),
               created, destroyed, d_created, d_destroyed,
               active_calls, re_map,
               rss_kib / 1024, d_rss, peak_kib / 1024, data_kib / 1024, threads,
               heap_used, heap_free, heap_mmap,
               pjsua_free_mib, pjsua_cap_mib, pjsua_used,
               sess_free_mib, sess_cap_mib, sess_used,
               (long)atomic_load_explicit(&g_finalize_ok, memory_order_relaxed),
               (long)atomic_load_explicit(&g_finalize_blocked_hits,
                                          memory_order_relaxed),
               (long)atomic_load_explicit(&g_blk_b_orig, memory_order_relaxed),
               (long)atomic_load_explicit(&g_blk_accept, memory_order_relaxed),
               (long)atomic_load_explicit(&g_blk_treat, memory_order_relaxed),
               (long)atomic_load_explicit(&g_blk_mca, memory_order_relaxed),
               (long)atomic_load_explicit(&g_blk_ring, memory_order_relaxed),
               (long)atomic_load_explicit(&g_blk_dtmf, memory_order_relaxed),
               timer_heap, wq, aq, timer_drops, wq_drops));
}

void cc_session_log_leak_stats(const char *why)
{
    long long now_ms, last_ms;
    struct timespec ts;

    /*
     * Cap to ≤1 line / 10s. create-500 / destroy-500 / timer-drop all share
     * this gate — otherwise pjsua_call_get_count (PJSUA_LOCK) + timer mutex
     * + fat PJ_LOG under CPS or queue-full storms burns CPU (seen ~190%).
     */
    clock_gettime(CLOCK_MONOTONIC, &ts);
    now_ms = (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    last_ms = atomic_load_explicit(&g_leak_stats_last_ms, memory_order_relaxed);
    if (now_ms - last_ms < 10000)
        return;
    if (!atomic_compare_exchange_strong_explicit(
            &g_leak_stats_last_ms, &last_ms, now_ms,
            memory_order_relaxed, memory_order_relaxed))
        return;

    emit_leak_stats(why);
}

void cc_session_log_leak_stats_now(const char *why)
{
    long long now_ms;
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    now_ms = (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    atomic_store_explicit(&g_leak_stats_last_ms, now_ms, memory_order_relaxed);
    emit_leak_stats(why);
}

void cc_session_pool_init(void)
{
    pj_caching_pool_init(&g_session_cp, NULL, CC_SESSION_POOL_CAP);
    g_session_cp_init = 1;
    PJ_LOG(3, ("session",
               "[SESSION] pool init cap=%zu KB",
               (size_t)(CC_SESSION_POOL_CAP / 1024)));
}

void cc_session_pool_destroy(void)
{
    if (g_session_cp_init) {
        pj_caching_pool_destroy(&g_session_cp);
        g_session_cp_init = 0;
    }
}

cc_session_t *cc_session_create(void)
{
    pj_pool_t    *pool;
    cc_session_t *s;

    if (!g_session_cp_init) {
        PJ_LOG(1, ("session", "[SESSION] pool not initialised"));
        return NULL;
    }

    pool = pj_pool_create(&g_session_cp.factory,
                          "cc_session",
                          CC_POOL_INIT_SIZE, CC_POOL_INC_SIZE, NULL);
    if (!pool)
        return NULL;

    s = (cc_session_t *)pj_pool_zalloc(pool, sizeof(*s));
    if (!s) {
        pj_pool_release(pool);
        return NULL;
    }

    s->pool          = pool;
    s->ref_count     = 1;
    s->final_cleanup_started = 0;
    s->call_a        = PJSUA_INVALID_ID;
    s->call_b        = PJSUA_INVALID_ID;
    s->call_a_last   = PJSUA_INVALID_ID;
    s->call_b_last   = PJSUA_INVALID_ID;
    s->acc_id        = PJSUA_INVALID_ID;
    s->b_number[0]   = '\0';
    s->service_key[0] = '\0';
    s->b_dial_number[0] = '\0';
    s->b_validation_started = 0;
    s->b_leg_started = 0;
    s->b_origination_pending = 0;
    s->call_id[0]    = '\0';
    s->caller_msisdn[0] = '\0';
    s->caller_msisdn_raw[0] = '\0';
    s->caller_msisdn_normalized[0] = '\0';
    s->caller_msisdn_source[0] = '\0';
    s->dialed_number_raw[0] = '\0';
    s->dialed_number_digits[0] = '\0';
    s->dialed_number_source[0] = '\0';
    s->matched_prefix[0] = '\0';
    s->sponsor_msisdn_raw[0] = '\0';
    s->sponsor_msisdn_normalized[0] = '\0';
    s->icid[0]       = '\0';
    s->call_start_ts = 0;
    s->a_confirmed_ts = 0;
    s->b_originate_ts = 0;
    s->b_answer_ts = 0;
    s->b_prompt_start_ts = 0;
    s->a_disconnect_ts = 0;
    s->b_disconnect_ts = 0;
    s->a_confirmed_ms = 0;
    s->a_invite_cb_ms = 0;
    s->a_100_sent_ms = 0;
    s->a_answer_queued_ms = 0;
    s->a_200_worker_ms = 0;
    s->a_200_sent_ms = 0;
    s->a_offer_start_ms = 0;
    s->a_offer_done_ms = 0;
    s->a_advertise_ms = 0;
    s->b_confirmed_ms = 0;
    s->free_period_ms = cc_cfg_free_period_ms();
    s->call_connected_ts = 0;
    s->call_end_ts   = 0;
    s->end_reported  = 0;
    s->final_status[0] = '\0';
    s->final_reason[0] = '\0';
    s->decision_completed = 0;
    s->decision_digit = '\0';
    s->accepted      = 0;
    s->torn_down     = 0;
    s->a_prompt_starting = 0;
    s->b_prompt_starting = 0;
    s->a_treatment_running = 0;
    s->a_pending_incomplete = 0;
    s->mca_waiting = 0;
    s->mca_decided = 0;
    s->ring_timer_started = 0;
    s->dtmf_timer_started = 0;
    s->finalize_blocked_logged = 0;
    s->bypass_mode   = BYPASS_NONE;
    s->fwd_hdr_count = 0;
    s->player_a      = PJSUA_INVALID_ID;
    s->player_b      = PJSUA_INVALID_ID;
    s->hold_player_a = PJSUA_INVALID_ID;
    s->hold_player_b = PJSUA_INVALID_ID;

    memset(&s->rtp_a, 0, sizeof(s->rtp_a));
    memset(&s->rtp_b, 0, sizeof(s->rtp_b));
    memset(&s->rtpengine_ep_a, 0, sizeof(s->rtpengine_ep_a));
    memset(&s->rtpengine_ep_b, 0, sizeof(s->rtpengine_ep_b));
    s->rtpengine_pub_a = 0;
    s->rtpengine_invite_b = 0;
    s->rtpengine_pub_b = 0;
    s->rtpengine_connected = 0;
    s->rtpengine_a_te_pt = 0;
    s->rtpengine_b_te_pt = 0;
    s->rtpengine_a_sink_tag[0] = '\0';
    s->rtpengine_b_sink_tag[0] = '\0';
    s->rtpengine_a_advertised = 0;
    s->rtpengine_a_answer_pending = 0;
    s->rtpengine_a_offer_pending = 0;
    s->rtpengine_a_need_advertise = 0;
    s->rtpengine_a_reinvite_done = 0;
    s->rtpengine_a_ep_changed = 0;
    s->rtpengine_a_play_file[0] = '\0';
    s->rtpengine_a_play_loop = 0;
    s->rtpengine_media_blocked = 0;

    /*
     * A wait/MOH: sendrecv (not sendonly). Softphones treat remote sendonly
     * as "placed on hold" and may mute/ignore playout (lab 2026-11-26:
     * Linphone + 1.1.wav collect). Fundless/TalkXtra already forced
     * sendrecv. B collect needs DTMF: sendrecv.
     */
    s->a_prompt_dir = 2;
    s->b_prompt_dir = 2;
    s->a_prompt_dir_pending = 0;
    s->b_prompt_dir_pending = 0;

    s->update_a_pending = 0;
    s->update_b_pending = 0;
    s->reinvite_a_pending = 0;
    s->reinvite_b_pending = 0;
    s->a_hairpin_started = 0;
    s->a_leave_tx_armed = 0;

    s->lock = (pthread_mutex_t *)malloc(sizeof(pthread_mutex_t));
    if (!s->lock) {
        pj_pool_release(pool);
        return NULL;
    }
    if (pthread_mutex_init(s->lock, NULL) != 0) {
        free(s->lock);
        pj_pool_release(pool);
        return NULL;
    }

    /* Monotonic serial — incremented globally; never zero.
     * Copied into every cc_event_t at post time so workers can detect
     * stale events even when the call_id slot has been reused. */
    {
        static _Atomic unsigned g_serial = 1;
        s->session_serial = atomic_fetch_add_explicit(
            &g_serial, 1u, memory_order_relaxed);
        if (s->session_serial == 0)   /* wrap-around guard */
            s->session_serial = atomic_fetch_add_explicit(
                &g_serial, 1u, memory_order_relaxed);
    }

    {
        long created;
        int live;

        live = atomic_fetch_add_explicit(&g_sessions_live, 1,
                                         memory_order_relaxed) + 1;
        created = atomic_fetch_add_explicit(&g_sessions_created, 1,
                                            memory_order_relaxed) + 1;
        CC_SLOG(3, s, "[SESSION] create session=%p refs=%u live=%d",
                s, s->ref_count, live);
        /* Periodic dashboard (throttled inside to ≤1/10s). */
        if ((created % 500) == 0)
            cc_session_log_leak_stats("create-500");
    }
    return s;
}

void cc_session_destroy(cc_session_t *s)
{
    pthread_mutex_t *lock;
    pjsua_player_id pa, pb, ha, hb;

    if (!s) return;

    cc_sip_method_log_unbind_session(s);
    cc_x_orig_sbc_unbind_session(s);

    /*
     * Take any live players under lock before freeing the pool.
     * session->player_* / hold_player_* store CollectCall g_players[] slot
     * indices from cc_start_wav — NOT raw pjsua_player_id. Passing them to
     * pjsua_player_destroy() asserts (port==NULL) when the slot is rtpengine/
     * mem or already stopped (core 2026-11-06 instance_6 SIGABRT).
     * Always tear down via cc_stop_wav (no-op if slot already free).
     */
    CC_SESSION_LOCK(s);
    pa = s->player_a;      s->player_a      = PJSUA_INVALID_ID;
    pb = s->player_b;      s->player_b      = PJSUA_INVALID_ID;
    ha = s->hold_player_a; s->hold_player_a = PJSUA_INVALID_ID;
    hb = s->hold_player_b; s->hold_player_b = PJSUA_INVALID_ID;
    CC_SESSION_UNLOCK(s);

    if (pa != PJSUA_INVALID_ID) cc_stop_wav(pa, PJSUA_INVALID_ID);
    if (pb != PJSUA_INVALID_ID) cc_stop_wav(pb, PJSUA_INVALID_ID);
    if (ha != PJSUA_INVALID_ID) cc_stop_wav(ha, PJSUA_INVALID_ID);
    if (hb != PJSUA_INVALID_ID) cc_stop_wav(hb, PJSUA_INVALID_ID);

    cc_rtpengine_delete(s);

    {
        long destroyed;
        int live;

        live = atomic_fetch_sub_explicit(&g_sessions_live, 1,
                                         memory_order_relaxed) - 1;
        destroyed = atomic_fetch_add_explicit(&g_sessions_destroyed, 1,
                                              memory_order_relaxed) + 1;
        CC_SLOG(3, s, "[SESSION] destroyed session=%p live=%d", s, live);
        if ((destroyed % 500) == 0)
            cc_session_log_leak_stats("destroy-500");
    }
    lock = s->lock;
    pj_pool_release(s->pool);   /* frees s itself (pool-allocated) */
    pthread_mutex_destroy(lock);
    free(lock);
}

int cc_session_acquire(cc_session_t *s)
{
    return cc_session_acquire_reason(s, "unspecified");
}

int cc_session_acquire_reason(cc_session_t *s, const char *reason)
{
    int acquired = 0;
    unsigned refs = 0;

    if (!s)
        return 0;

    CC_SESSION_LOCK(s);
    if (s->ref_count > 0 && !s->final_cleanup_started) {
        s->ref_count++;
        refs = s->ref_count;
        acquired = 1;
    }
    CC_SESSION_UNLOCK(s);

    if (acquired) {
        PJ_LOG(4, ("session",
                   "[SESSION] acquire reason=%s session=%p refs=%u",
                   reason ? reason : "unspecified", s, refs));
    }

    return acquired;
}

void cc_session_release(cc_session_t *s)
{
    cc_session_release_reason(s, "unspecified");
}

void cc_session_release_reason(cc_session_t *s, const char *reason)
{
    int destroy = 0;
    unsigned refs = 0;
    pthread_mutex_t *lock;

    if (!s)
        return;

    /* s->lock is pool-allocated and freed by pj_pool_release inside
     * cc_session_destroy.  Read it into a local BEFORE locking so that
     * if another thread already destroyed the session the heap mutex
     * pointer itself (malloc'd separately) is still valid to lock.
     * All fields of s (including ref_count) are only touched while the
     * mutex is held, so once we hold it we know whether s is still live
     * by checking ref_count > 0. */
    lock = s->lock;
    if (!lock)
        return;

    pthread_mutex_lock(lock);
    if (s->ref_count == 0) {
        /* Session already destroyed by another thread — nothing to do. */
        pthread_mutex_unlock(lock);
        return;
    }
    s->ref_count--;
    refs    = s->ref_count;
    destroy = (refs == 0);
    pthread_mutex_unlock(lock);

    PJ_LOG(4, ("session",
               "[SESSION] release reason=%s session=%p refs=%u",
               reason ? reason : "unspecified", s, refs));

    if (destroy)
        cc_session_destroy(s);
}

void cc_session_maybe_finalize(cc_session_t *s)
{
    int release_owner = 0;
    unsigned refs = 0;
    int legs_gone = 0;
    int already_final = 0;
    int b_orig = 0, accept = 0, treat = 0, mca = 0, ring = 0, dtmf = 0;
    int log_blocked = 0;
    char gates[96];

    if (!s)
        return;

    CC_SESSION_LOCK(s);
    already_final = s->final_cleanup_started;
    legs_gone = (s->call_a == PJSUA_INVALID_ID &&
                 s->call_b == PJSUA_INVALID_ID);
    b_orig = s->b_origination_pending;
    accept = s->accept_transition_pending;
    treat = s->a_treatment_running;
    mca = s->mca_waiting;
    ring = s->ring_timer_started;
    dtmf = s->dtmf_timer_started;
    refs = s->ref_count;

    if (!already_final &&
        legs_gone &&
        !b_orig && !accept && !treat && !mca && !ring && !dtmf)
    {
        s->final_cleanup_started = 1;
        release_owner = 1;
    } else if (!already_final && legs_gone &&
               (b_orig || accept || treat || mca || ring || dtmf))
    {
        /* Both legs gone but a gate still holds the owner ref — leak canary. */
        if (!s->finalize_blocked_logged) {
            s->finalize_blocked_logged = 1;
            log_blocked = 1;
        }
    }
    CC_SESSION_UNLOCK(s);

    if (release_owner) {
        atomic_fetch_add_explicit(&g_finalize_ok, 1, memory_order_relaxed);
        CC_SLOG(3, s, "[SESSION] final cleanup session=%p refs=%u", s, refs);
        /*
         * Safety net: both legs gone but worker refs may keep the session
         * alive. Delete RE here so a ref leak cannot leave media until
         * rtpengine TIMEOUT. Idempotent with mark_end / destroy (flag).
         */
        if (cc_rtpengine_enabled())
            cc_rtpengine_delete(s);
        cc_session_release_reason(s, "initial-owner");
        return;
    }

    /* Count + log once per stuck session — not on every maybe_finalize hit. */
    if (log_blocked) {
        atomic_fetch_add_explicit(&g_finalize_blocked_hits, 1,
                                  memory_order_relaxed);
        if (b_orig)
            atomic_fetch_add_explicit(&g_blk_b_orig, 1, memory_order_relaxed);
        if (accept)
            atomic_fetch_add_explicit(&g_blk_accept, 1, memory_order_relaxed);
        if (treat)
            atomic_fetch_add_explicit(&g_blk_treat, 1, memory_order_relaxed);
        if (mca)
            atomic_fetch_add_explicit(&g_blk_mca, 1, memory_order_relaxed);
        if (ring)
            atomic_fetch_add_explicit(&g_blk_ring, 1, memory_order_relaxed);
        if (dtmf)
            atomic_fetch_add_explicit(&g_blk_dtmf, 1, memory_order_relaxed);

        snprintf(gates, sizeof(gates),
                 "%s%s%s%s%s%s",
                 b_orig ? "b_orig," : "",
                 accept ? "accept," : "",
                 treat  ? "treat,"  : "",
                 mca    ? "mca,"    : "",
                 ring   ? "ring,"   : "",
                 dtmf   ? "dtmf,"   : "");
        if (gates[0] != '\0')
            gates[strlen(gates) - 1] = '\0';
        CC_SLOG(2, s,
                "[SESSION] finalize-blocked session=%p refs=%u gates=%s",
                s, refs, gates[0] ? gates : "-");
    }
}

static void cc_session_invalidate_leg(cc_session_t *s,
                                      pjsua_call_id call_id,
                                      int is_a_leg)
{
    int invalidated = 0;

    if (!s || call_id == PJSUA_INVALID_ID)
        return;

    if (pjsua_call_get_user_data(call_id) == s) {
        pjsua_call_set_user_data(call_id, NULL);
    }

    CC_SESSION_LOCK(s);
    if (is_a_leg && s->call_a == call_id) {
        s->call_a = PJSUA_INVALID_ID;
        s->update_a_pending = 0;
        s->reinvite_a_pending = 0;
        s->a_prompt_dir_pending = 0;
        /*
         * A is gone — these gates only made sense while A lived. Clear so
         * maybe_finalize is not blocked until a delayed ORIGINATE_B /
         * ACCEPT_* / treatment timer eventually fires (or forever if that
         * timer was dropped on a full worker queue).
         */
        s->b_origination_pending = 0;
        s->accept_transition_pending = 0;
        s->a_treatment_running = 0;
        s->mca_waiting = 0;
        if (s->a_disconnect_ts == 0)
            s->a_disconnect_ts = time(NULL);
        invalidated = 1;
    } else if (!is_a_leg && s->call_b == call_id) {
        s->call_b = PJSUA_INVALID_ID;
        s->update_b_pending = 0;
        s->reinvite_b_pending = 0;
        s->b_prompt_dir_pending = 0;
        /* B gone — ring/DTMF timers are stale; do not wait for them to fire. */
        s->ring_timer_started = 0;
        s->dtmf_timer_started = 0;
        if (s->b_disconnect_ts == 0)
            s->b_disconnect_ts = time(NULL);
        invalidated = 1;
    }
    CC_SESSION_UNLOCK(s);

    if (invalidated) {
        CC_SLOG(3, s, "[SESSION] %s-leg invalidated call=%d session=%p",
                is_a_leg ? "A" : "B", call_id, s);
    }
}

void cc_session_invalidate_a(cc_session_t *s, pjsua_call_id call_id)
{
    cc_session_invalidate_leg(s, call_id, 1);
}

void cc_session_invalidate_b(cc_session_t *s, pjsua_call_id call_id)
{
    cc_session_invalidate_leg(s, call_id, 0);
}

int cc_session_call_is_current(cc_session_t *s,
                               pjsua_call_id call_id,
                               int is_a_leg)
{
    int matches;

    if (!s || call_id == PJSUA_INVALID_ID)
        return 0;

    CC_SESSION_LOCK(s);
    matches = is_a_leg ? (s->call_a == call_id) : (s->call_b == call_id);
    CC_SESSION_UNLOCK(s);

    if (!matches || pjsua_call_get_user_data(call_id) != s)
        return 0;

    return pjsua_call_is_active(call_id) == PJ_TRUE;
}
