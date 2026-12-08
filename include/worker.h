#ifndef CC_WORKER_H
#define CC_WORKER_H

/*
 * worker.h — Fixed worker thread pool + event queue
 *
 * General pool: CC_WORKER_POOL_SIZE threads, CC_WORKER_QUEUE_SIZE slots.
 * Answer pool:  CC_ANSWER_WORKER_POOL_SIZE threads dedicated to
 *               CC_EV_RTPENGINE_A_ANSWER (A 200 OK) so SIP answer
 *               latency is not blocked behind prompts / sleeps.
 *               CC_EV_RTPENGINE_A_OFFER runs on the general pool first;
 *               on success it patches SDP and queues ANSWER (RE ports
 *               in the initial 200 — offer-then-answer).
 *               Pool is intentionally small: pjsua_call_answer2 holds the
 *               global PJSUA mutex (UDP bind + media); too many concurrent
 *               answer2 calls starve SIP I/O (late 100 Trying → Kam 408).
 *
 * Ring/DTMF/prompt timers use post_delayed so the timer heap handles waiting —
 * workers only run actual work and return immediately when possible.
 */

#include "session.h"
#include <pjsua-lib/pjsua.h>
#include <stdint.h>

#define CC_WORKER_POOL_SIZE   128    /* general: originate/prompts/timers/bypass */
#define CC_WORKER_QUEUE_SIZE  32768  /* must be power of 2; 32K covers 100 CPS bursts */

/*
 * A-leg 200 OK lane. Keep low so at most a few answer2 critical sections
 * contend for PJSUA; cc_call_answer2_serialized() further serializes answer2.
 * 4 workers × ~5–20ms answer2 ≈ 200–800 answers/sec capacity.
 */
#define CC_ANSWER_WORKER_POOL_SIZE  4
#define CC_ANSWER_QUEUE_SIZE        8192   /* must be power of 2 */

/* ── Event types ─────────────────────────────────────────────────────────── */
typedef enum {
    CC_EV_NONE = 0,

    /* B-leg origination (was cc_originate_b_thread) */
    CC_EV_ORIGINATE_B,

    /* A-leg: play WAV then hangup (was wav_then_hangup_thread) */
    CC_EV_WAV_HANGUP_A,
    /* play treatment WAV (non-blocking) then hangup via timer */
    CC_EV_HANGUP_A_ONLY,

    /* A-leg MCA: delayed timeout / stop-offer / digit resolve (no worker sleep) */
    CC_EV_MCA_WAIT,
    CC_EV_MCA_STOP_PROMPT,
    CC_EV_MCA_RESOLVE,

    /* B-leg: start collect prompt after CONFIRMED+RTP ready (was cc_b_prompt_start_thread) */
    CC_EV_B_PROMPT_START,

    /* B-leg: signal b_collect_done after prompt duration (was cc_b_prompt_done_thread) */
    CC_EV_B_PROMPT_DONE,

    /* B-leg: accept transition phases (continuation pattern — no worker sleep) */
    CC_EV_ACCEPT_TRANSITION,      /* phase 1: wait b_collect_done, start 4.1.wav */
    CC_EV_ACCEPT_BRIDGE_WAIT,     /* phase 2: after 4.1.wav, wait remaining free period */
    CC_EV_ACCEPT_BRIDGE,          /* phase 3: stop prompts, bridge/UPDATE */

    /* Ring / DTMF timers (was timer_thread) */
    CC_EV_RING_TIMER,
    CC_EV_DTMF_TIMER,

    /* UPDATE bypass — non-blocking RTP-poll + UPDATE send (replaces blocking sleep loops) */
    CC_EV_UPDATE_A_BYPASS,
    CC_EV_UPDATE_B_BYPASS,

    /* re-INVITE bypass — non-blocking RTP-poll + re-INVITE send (same pattern as UPDATE bypass) */
    CC_EV_REINVITE_A_BYPASS,
    CC_EV_REINVITE_B_BYPASS,

    /* Mode 2 hold/resume propagation to B-leg (REQ-11..REQ-20) */
    CC_EV_HOLD_PROPAGATE_B,    /* send sendonly UPDATE/re-INVITE to B; wait 200 OK; play MOH to A */
    CC_EV_RESUME_PROPAGATE_B,  /* send sendrecv UPDATE/re-INVITE to B; wait 200 OK; re-run bypass */

	CC_EV_HOLD_PROPAGATE_A,
	CC_EV_RESUME_PROPAGATE_A,

    /* UPDATE 491 retry (was update_a/b_retry_thread) */
    CC_EV_UPDATE_A_RETRY,
    CC_EV_UPDATE_B_RETRY,

    /* UPDATE ack watchdog (was update_ack_watchdog_thread) */
    CC_EV_UPDATE_ACK_WATCHDOG,

    /* RTP bypass watchdog (was cc_bypass_rtp_watchdog_thread) */
    CC_EV_BYPASS_RTP_WATCHDOG,

    /* DTMF detected by RTPengine (RFC2833) — sip_code holds the digit */
    CC_EV_RTPENGINE_DTMF,

    /*
     * A-leg: deferred 200 OK on answer worker pool (keeps SIP I/O free).
     * data = NULL → pjsua_call_answer2 (after offer patched SDP in rtpengine mode).
     * data = SDP  → legacy combined path (offer then queue answer).
     */
    CC_EV_RTPENGINE_A_ANSWER,

    /*
     * A-leg rtpengine: ng offer (+ dummy answer) on general pool, then
     * patch A SDP and queue CC_EV_RTPENGINE_A_ANSWER (offer-then-answer).
     * data = malloc'd A INVITE SDP.
     */
    CC_EV_RTPENGINE_A_OFFER,

    /* Async validation callback — fired by validation_async dispatcher */
    CC_EV_VASYNC_CB,

    /* TalkXtra: menu no-entry timer (tx_seq), hold-done timer (tx_seq),
     * A digit, UDP reply (data) */
    CC_EV_TX_MENU_TIMEOUT,
    CC_EV_TX_HOLD_DONE,
    CC_EV_TX_DIGIT,
    CC_EV_TX_CB,
} cc_ev_type_t;

/* ── Event payload ───────────────────────────────────────────────────────── */
/*
 * Fixed 56-byte payload — fits in one 64-byte cache line with the type tag.
 * All fields are optional; unused ones are zero.
 */
typedef struct {
    cc_ev_type_t    type;           /* discriminator                        */
    cc_session_t   *session;        /* always set                           */
    unsigned        session_serial; /* copied from session->session_serial at post time;
                                     * worker verifies match before acting  */
    pjsua_call_id   call_a;         /* PJSUA_INVALID_ID if not applicable   */
    pjsua_call_id   call_b;         /* PJSUA_INVALID_ID if not applicable   */
    int             delay_ms;       /* free-period delay for accept         */
    int             timeout_sec;    /* ring/dtmf timer duration             */
    int             prompt_ms;      /* WAV duration for b_prompt_done       */
    const char     *wav_path;       /* static string — no ownership         */
    int             sip_code;       /* hangup SIP status code               */
    int             prompt_tag;     /* cc_prompt_tag_t cast to int          */
    int             wait_ms;        /* WAV_HANGUP_A: waiting-prompt deferral sleep ms */
    pjsua_player_id player_a;       /* WAV_HANGUP_A: waiting-prompt player to stop */
    unsigned        tx_seq;         /* TX_MENU_TIMEOUT: tx_menu_seq; TX_HOLD_DONE: tx_hold_seq */
    char            reason[32];     /* session release reason tag           */
    void           *data;           /* CC_EV_VASYNC_CB: vasync_cb_event_t *; CC_EV_TX_CB: cc_tx_cb_event_t * */
} cc_event_t;

/* ── API ─────────────────────────────────────────────────────────────────── */

/** Start the single worker thread. Call once from main() after pjsua_start(). */
int  cc_worker_start(void);

/** Stop the worker thread. Call before pjsua_destroy(). */
void cc_worker_stop(void);

/**
 * Post an event to the worker queue.
 * Acquires a session ref with reason ev->reason before enqueuing.
 * Returns 0 on success, -1 if queue full or session already torn down.
 */
int  cc_worker_post(cc_event_t *ev);

/**
 * Post an event to fire after wait_ms milliseconds.
 * Uses a single timer thread (min-heap); does not block the caller.
 * Returns 0 on success, -1 on failure.
 */
int  cc_worker_post_delayed(cc_event_t *ev, int wait_ms);

/**
 * Snapshot for [SESSION] leak-stats / ops greps.
 * Depths are approximate (head−tail); drop counters are cumulative.
 */
void cc_worker_get_queue_stats(int *timer_heap,
                               int *wq_depth,
                               int *aq_depth,
                               unsigned long *timer_post_drops,
                               unsigned long *wq_drops);

#endif /* CC_WORKER_H */
