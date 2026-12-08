/*
 * worker.c — Fixed worker thread pool replacing all per-call pthreads
 *
 * General pool: CC_WORKER_POOL_SIZE threads on g_ring.
 * Answer pool:  CC_ANSWER_WORKER_POOL_SIZE threads on g_answer_ring for
 *               CC_EV_RTPENGINE_A_ANSWER only (keeps A 200 OK off the slow lane).
 *               CC_EV_RTPENGINE_A_OFFER runs on the general pool in parallel.
 *               Answer pool is small; answer2 is process-wide serialized.
 *
 * PJSUA callbacks post events and return immediately — they never block on ng.
 */

#include "worker.h"
#include "handlers.h"
#include "b2bua.h"
#include "utils.h"
#include "config.h"
#include "prompt_mapping.h"
#include "runtime_config.h"
#include "rtpengine.h"
#include "validation_async.h"
#include "talkxtra.h"

#include <pjsua-lib/pjsua.h>
#include <pj/log.h>

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdio.h>

#define THIS_FILE "worker.c"

/* ── MPSC ring queue ─────────────────────────────────────────────────────── */
/*
 * Multiple producers (PJSUA callback threads) write to the ring.
 * Multiple consumers (worker threads) read from it.
 * Each slot has an atomic sequence number for lock-free coordination.
 *
 * Two rings: g_ring (general) and g_answer_ring (A-answer hot path).
 */

typedef struct {
    cc_event_t          ev;
    _Atomic unsigned    seq;   /* sequence number for this slot */
} cc_ring_slot_t;

typedef struct {
    cc_ring_slot_t     *slots;
    unsigned            mask;  /* size - 1; size must be power of 2 */
    _Atomic unsigned    head;  /* next slot to write (producers) */
    _Atomic unsigned    tail;  /* next slot to read  (consumers) */
    pthread_mutex_t    *wake_mutex;
    pthread_cond_t     *wake_cond;
} cc_ring_t;

static cc_ring_slot_t   g_ring_slots[CC_WORKER_QUEUE_SIZE];
static cc_ring_slot_t   g_answer_slots[CC_ANSWER_QUEUE_SIZE];
static cc_ring_t        g_ring;
static cc_ring_t        g_answer_ring;

static pthread_mutex_t  g_wake_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t   g_wake_cond  = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t  g_answer_wake_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t   g_answer_wake_cond  = PTHREAD_COND_INITIALIZER;

static void ring_init_one(cc_ring_t *r, cc_ring_slot_t *slots, unsigned size,
                          pthread_mutex_t *wake_mutex, pthread_cond_t *wake_cond)
{
    unsigned i;

    r->slots = slots;
    r->mask = size - 1;
    r->wake_mutex = wake_mutex;
    r->wake_cond = wake_cond;
    for (i = 0; i < size; i++)
        atomic_store_explicit(&slots[i].seq, i, memory_order_relaxed);
    atomic_store_explicit(&r->head, 0, memory_order_relaxed);
    atomic_store_explicit(&r->tail, 0, memory_order_relaxed);
}

static void ring_init(void)
{
    ring_init_one(&g_ring, g_ring_slots, CC_WORKER_QUEUE_SIZE,
                  &g_wake_mutex, &g_wake_cond);
    ring_init_one(&g_answer_ring, g_answer_slots, CC_ANSWER_QUEUE_SIZE,
                  &g_answer_wake_mutex, &g_answer_wake_cond);
}

/*
 * Bound CAS busy-retries. Vyukov MPMC treats dif>0 as "retry", but a stuck
 * seq/head (producer sees seq==head+N with N>0 forever) used to burn 100% CPU
 * in ring_push — seen 2026-11-11 inst1: LWP in ring_push + pjsua_* also in
 * cc_worker_post→ring_push ≈ 200% with live≈0 and main loop idle.
 */
enum { CC_RING_SPIN_MAX = 100000 };

/* Returns 0 on success, -1 if queue full (or spin abort) */
static int ring_push(cc_ring_t *r, const cc_event_t *ev)
{
    unsigned head, seq;
    cc_ring_slot_t *slot;
    unsigned spins = 0;

    for (;;) {
        head = atomic_load_explicit(&r->head, memory_order_relaxed);
        slot = &r->slots[head & r->mask];
        seq  = atomic_load_explicit(&slot->seq, memory_order_acquire);

        if (seq == head) {
            if (atomic_compare_exchange_weak_explicit(
                    &r->head, &head, head + 1,
                    memory_order_relaxed, memory_order_relaxed))
            {
                slot->ev = *ev;
                atomic_store_explicit(&slot->seq, head + 1,
                                      memory_order_release);
                pthread_mutex_lock(r->wake_mutex);
                pthread_cond_signal(r->wake_cond);
                pthread_mutex_unlock(r->wake_mutex);
                return 0;
            }
        } else if ((int)(seq - head) < 0) {
            return -1; /* queue full */
        }
        /* another producer won the CAS — retry, but never forever */
        if (++spins >= CC_RING_SPIN_MAX) {
            PJ_LOG(1, (THIS_FILE,
                       "[WORKER] ring_push spin abort head=%u seq=%u "
                       "(treat as full)",
                       head, seq));
            return -1;
        }
#if defined(__x86_64__) || defined(__i386__)
        __asm__ __volatile__("pause");
#endif
    }
}

/* Returns 1 if an event was popped, 0 if queue empty (or spin abort) */
static int ring_pop(cc_ring_t *r, cc_event_t *ev)
{
    unsigned tail, seq;
    cc_ring_slot_t *slot;
    unsigned spins = 0;

    for (;;) {
        tail = atomic_load_explicit(&r->tail, memory_order_relaxed);
        slot = &r->slots[tail & r->mask];
        seq  = atomic_load_explicit(&slot->seq, memory_order_acquire);

        if (seq == tail + 1) {
            if (atomic_compare_exchange_weak_explicit(
                    &r->tail, &tail, tail + 1,
                    memory_order_relaxed, memory_order_relaxed))
            {
                *ev = slot->ev;
                atomic_store_explicit(&slot->seq,
                                      tail + (r->mask + 1),
                                      memory_order_release);
                return 1;
            }
        } else if (seq == tail) {
            return 0; /* queue empty */
        }
        if (++spins >= CC_RING_SPIN_MAX) {
            PJ_LOG(1, (THIS_FILE,
                       "[WORKER] ring_pop spin abort tail=%u seq=%u "
                       "(treat as empty)",
                       tail, seq));
            return 0;
        }
#if defined(__x86_64__) || defined(__i386__)
        __asm__ __volatile__("pause");
#endif
    }
}

/* ── Worker pool ─────────────────────────────────────────────────────────── */

static pthread_t        g_workers[CC_WORKER_POOL_SIZE];
static pthread_t        g_answer_workers[CC_ANSWER_WORKER_POOL_SIZE];
static volatile int     g_running = 0;

/* forward declaration */
static void process_event(cc_event_t *ev);

static void *worker_thread_loop(void *arg, cc_ring_t *ring, const char *name_pfx)
{
    pj_thread_desc  desc;
    pj_thread_t    *pj_thread = NULL;
    char            name[32];
    int             idx = (int)(intptr_t)arg;

    snprintf(name, sizeof(name), "%s_%d", name_pfx, idx);
    pj_bzero(desc, sizeof(desc));
    if (pj_thread_register(name, desc, &pj_thread) != PJ_SUCCESS) {
        PJ_LOG(1, (THIS_FILE, "[WORKER] pj_thread_register failed %s", name));
        return NULL;
    }

    PJ_LOG(3, (THIS_FILE, "[WORKER] thread %s started", name));

    while (g_running) {
        cc_event_t ev;
        if (ring_pop(ring, &ev)) {
            process_event(&ev);
        } else {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += 1;
            pthread_mutex_lock(ring->wake_mutex);
            if (!ring_pop(ring, &ev)) {
                pthread_cond_timedwait(ring->wake_cond, ring->wake_mutex, &ts);
                pthread_mutex_unlock(ring->wake_mutex);
            } else {
                pthread_mutex_unlock(ring->wake_mutex);
                process_event(&ev);
            }
        }
    }

    {
        cc_event_t ev;
        while (ring_pop(ring, &ev))
            process_event(&ev);
    }

    PJ_LOG(3, (THIS_FILE, "[WORKER] thread %s stopped", name));
    return NULL;
}

static void *worker_thread(void *arg)
{
    return worker_thread_loop(arg, &g_ring, "cc_worker");
}

static void *answer_worker_thread(void *arg)
{
    return worker_thread_loop(arg, &g_answer_ring, "cc_answer");
}

/* ── Timer queue (min-heap) ──────────────────────────────────────────────── */
/*
 * One timer thread sleeps until the nearest deadline using
 * pthread_cond_timedwait, then posts the event to the worker pool.
 * O(log n) insert/remove. Zero per-call threads.
 */

#define CC_TIMER_HEAP_MAX  16384  /* 100 CPS x 60s hold = 6000 sessions x ~2 timers each */

typedef struct {
    long long   fire_at_ms;   /* CLOCK_MONOTONIC deadline */
    cc_event_t  ev;
} cc_timer_entry_t;

static cc_timer_entry_t  g_timer_heap[CC_TIMER_HEAP_MAX];
static _Atomic unsigned long g_timer_post_drops = 0;
static _Atomic unsigned long g_wq_drops = 0;
static int               g_timer_count = 0;
static pthread_mutex_t   g_timer_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t    g_timer_cond  = PTHREAD_COND_INITIALIZER;
static pthread_t         g_timer_thread;

static long long timer_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Min-heap: parent <= children by fire_at_ms */
static void timer_heap_up(int i)
{
    while (i > 0) {
        int p = (i - 1) / 2;
        if (g_timer_heap[p].fire_at_ms <= g_timer_heap[i].fire_at_ms) break;
        cc_timer_entry_t tmp = g_timer_heap[p];
        g_timer_heap[p] = g_timer_heap[i];
        g_timer_heap[i] = tmp;
        i = p;
    }
}

static void timer_heap_down(int i)
{
    for (;;) {
        int l = 2*i+1, r = 2*i+2, m = i;
        if (l < g_timer_count &&
            g_timer_heap[l].fire_at_ms < g_timer_heap[m].fire_at_ms) m = l;
        if (r < g_timer_count &&
            g_timer_heap[r].fire_at_ms < g_timer_heap[m].fire_at_ms) m = r;
        if (m == i) break;
        cc_timer_entry_t tmp = g_timer_heap[m];
        g_timer_heap[m] = g_timer_heap[i];
        g_timer_heap[i] = tmp;
        i = m;
    }
}

static void *timer_thread_fn(void *arg)
{
    (void)arg;

    /* Register with PJLIB so any future PJSIP calls from this thread work */
    pj_thread_desc desc;
    pj_thread_t   *pj_thr = NULL;
    pj_bzero(desc, sizeof(desc));
    pj_thread_register("cc_timer", desc, &pj_thr);

    pthread_mutex_lock(&g_timer_mutex);
    while (g_running) {
        if (g_timer_count == 0) {
            /* Nothing pending — wait indefinitely for a signal */
            pthread_cond_wait(&g_timer_cond, &g_timer_mutex);
            continue;
        }

        long long now  = timer_now_ms();
        long long fire = g_timer_heap[0].fire_at_ms;

        if (now < fire) {
            /* Sleep until nearest deadline */
            struct timespec abs;
            clock_gettime(CLOCK_REALTIME, &abs);
            long long wait = fire - now;
            abs.tv_sec  += wait / 1000;
            abs.tv_nsec += (wait % 1000) * 1000000L;
            if (abs.tv_nsec >= 1000000000L) {
                abs.tv_sec++;
                abs.tv_nsec -= 1000000000L;
            }
            pthread_cond_timedwait(&g_timer_cond, &g_timer_mutex, &abs);
            continue;
        }

        /* Fire: pop the min entry */
        cc_event_t ev = g_timer_heap[0].ev;
        g_timer_heap[0] = g_timer_heap[--g_timer_count];
        timer_heap_down(0);
        pthread_mutex_unlock(&g_timer_mutex);

        /* For CC_EV_WAV_HANGUP_A: stop the waiting-prompt player immediately
         * to prevent EOF spam while the event waits in the worker queue.
	 *          * ev.player_a was captured at queue time and stays in_use until
         * cc_stop_wav, so it cannot have been handed to a new call.
         * Always stop it — even if A already DISCONNECTED — otherwise the
         * slot leaks. Do not hang up here; the worker still checks ownership.
         * For CC_EV_HANGUP_A_ONLY: player_a is the treatment player —
         * leave it running, ev_hangup_a_only stops it after the delay. */
        if (ev.type == CC_EV_WAV_HANGUP_A && ev.player_a != PJSUA_INVALID_ID) {
            int session_owns_slot = 0;
            if (ev.session && ev.call_a != PJSUA_INVALID_ID) {
                cc_session_t *s = ev.session;
                pthread_mutex_t *lk = s->lock;
                pthread_mutex_lock(lk);
                session_owns_slot = (s->call_a == ev.call_a);
                pthread_mutex_unlock(lk);
            }
            if (session_owns_slot)
                CC_SLOG(3, ev.session,
                        "[TIMER] Stop A waiting prompt before treatment");
            else
                CC_SLOG(3, ev.session,
                        "[TIMER] Stop orphaned A waiting prompt (A-leg gone)");
            cc_stop_wav(ev.player_a, PJSUA_INVALID_ID);
            ev.player_a = PJSUA_INVALID_ID;
        }

        /* Post to worker pool — cc_worker_post acquires its own ref for the
         * worker's copy of the event.  The timer held its own ref (ev.reason)
         * while the event sat in the heap; that timer ref must be released
         * here regardless of whether the post succeeded.
         * On failure clear every maybe_finalize gate that this event owns —
         * previously only a_treatment_running was cleared, so a queue-full
         * drop of RING/DTMF/ORIGINATE_B/ACCEPT_* left the flag stuck and the
         * owner ref leaked forever (live= climb under overload).
         * For HANGUP_A_ONLY / WAV_HANGUP_A / ORIGINATE_B also force hangup. */
        int posted = (cc_worker_post(&ev) == 0);
        if (!posted && ev.session) {
            cc_session_t *s = ev.session;
            pthread_mutex_t *lock = s->lock;
            char status[32];
            char reason[64];
            int need_end = 0;
            int gate_drop = 0;
            int already_final = 0;
            pjsua_call_id call_a = ev.call_a;
            pjsip_status_code code = (pjsip_status_code)ev.sip_code;

            /*
             * Early invalidate clears ring/dtmf/b_orig gates so maybe_finalize
             * can run while the timer entry is still in the heap. When it
             * later fires, cc_worker_post fails acquire (final_cleanup_started)
             * — that is expected, not a queue-full. Do not count/log as drop.
             */
            pthread_mutex_lock(lock);
            already_final = s->final_cleanup_started;
            pthread_mutex_unlock(lock);
            if (already_final) {
                PJ_LOG(4, (THIS_FILE,
                           "[TIMER] stale type=%d after finalize — skip drop path",
                           ev.type));
                goto timer_release_ref;
            }

            atomic_fetch_add_explicit(&g_timer_post_drops, 1,
                                      memory_order_relaxed);

            if (ev.type == CC_EV_HANGUP_A_ONLY) {
                if (ev.player_a != PJSUA_INVALID_ID) {
                    cc_stop_wav(ev.player_a, PJSUA_INVALID_ID);
                    ev.player_a = PJSUA_INVALID_ID;
                }
                if (cc_session_call_is_current(s, call_a, 1))
                    cc_safe_hangup(call_a, code);
                pthread_mutex_lock(lock);
                if (!s->end_reported && s->final_status[0] != '\0') {
                    snprintf(status, sizeof(status), "%s", s->final_status);
                    snprintf(reason, sizeof(reason), "%s", s->final_reason);
                    need_end = 1;
                }
                s->a_treatment_running = 0;
                pthread_mutex_unlock(lock);
                if (need_end)
                    cc_session_mark_end(s, status, reason);
                PJ_LOG(1, (THIS_FILE,
                           "[TIMER] HANGUP_A_ONLY dropped (queue full) — "
                           "forced hangup call_a=%d",
                           call_a));
            } else if (ev.type == CC_EV_WAV_HANGUP_A) {
                if (ev.player_a != PJSUA_INVALID_ID) {
                    cc_stop_wav(ev.player_a, PJSUA_INVALID_ID);
                    ev.player_a = PJSUA_INVALID_ID;
                }
                if (cc_session_call_is_current(s, call_a, 1))
                    cc_safe_hangup(call_a, code != 0 ? code
                                                     : PJSIP_SC_TEMPORARILY_UNAVAILABLE);
                pthread_mutex_lock(lock);
                s->a_treatment_running = 0;
                pthread_mutex_unlock(lock);
                PJ_LOG(1, (THIS_FILE,
                           "[TIMER] WAV_HANGUP_A dropped (queue full) — "
                           "forced hangup call_a=%d",
                           call_a));
            } else if (ev.type == CC_EV_ORIGINATE_B) {
                void *orig_arg = NULL;
                pjsua_call_id call_a_cur = PJSUA_INVALID_ID;

                gate_drop = 1;
                pthread_mutex_lock(lock);
                orig_arg = s->originate_arg;
                s->originate_arg = NULL;
                s->b_origination_pending = 0;
                s->torn_down = 1;
                call_a_cur = s->call_a;
                pthread_mutex_unlock(lock);
                free(orig_arg);
                cc_session_mark_end(s, "FAILED", "SYSTEM_ERROR");
                if (call_a_cur != PJSUA_INVALID_ID)
                    cc_safe_hangup(call_a_cur, PJSIP_SC_SERVICE_UNAVAILABLE);
                PJ_LOG(1, (THIS_FILE,
                           "[TIMER] ORIGINATE_B dropped (queue full) — "
                           "cleared b_origination_pending call_a=%d",
                           call_a_cur));
            } else if (ev.type == CC_EV_RING_TIMER ||
                       ev.type == CC_EV_DTMF_TIMER) {
                gate_drop = 1;
                pthread_mutex_lock(lock);
                if (ev.type == CC_EV_RING_TIMER)
                    s->ring_timer_started = 0;
                else
                    s->dtmf_timer_started = 0;
                pthread_mutex_unlock(lock);
                PJ_LOG(1, (THIS_FILE,
                           "[TIMER] %s dropped (queue full) — cleared gate "
                           "call_b=%d",
                           ev.type == CC_EV_RING_TIMER ? "RING_TIMER"
                                                       : "DTMF_TIMER",
                           ev.call_b));
            } else if (ev.type == CC_EV_ACCEPT_TRANSITION ||
                       ev.type == CC_EV_ACCEPT_BRIDGE_WAIT ||
                       ev.type == CC_EV_ACCEPT_BRIDGE) {
                gate_drop = 1;
                pthread_mutex_lock(lock);
                s->accept_transition_pending = 0;
                pthread_mutex_unlock(lock);
                PJ_LOG(1, (THIS_FILE,
                           "[TIMER] ACCEPT phase type=%d dropped (queue full) — "
                           "cleared accept_transition_pending",
                           ev.type));
            } else {
                pthread_mutex_lock(lock);
                s->a_treatment_running = 0;
                pthread_mutex_unlock(lock);
            }
            /* Dropped post bypasses process_event (which runs maybe_finalize).
             * Gate clears above may be the last blocker — finalize here while
             * the timer ref still keeps s alive. */
            cc_session_maybe_finalize(s);
            if (gate_drop)
                cc_session_log_leak_stats("timer-gate-drop");
        }
timer_release_ref:
        if (ev.session)
            cc_session_release_reason(ev.session, ev.reason);

        pthread_mutex_lock(&g_timer_mutex);
    }
    pthread_mutex_unlock(&g_timer_mutex);
    return NULL;
}

int cc_worker_post_delayed(cc_event_t *ev, int wait_ms)
{
    if (!ev || wait_ms <= 0)
        return cc_worker_post(ev);

    if (ev->reason[0] == '\0')
        snprintf(ev->reason, sizeof(ev->reason), "worker-ev-%d", ev->type);

    /* Acquire ref for the timer entry */
    if (ev->session && !cc_session_acquire_reason(ev->session, ev->reason))
        return -1;

    /* Stamp serial now (session alive, we hold a ref) — not at timer fire. */
    if (ev->session && ev->session_serial == 0) {
        CC_SESSION_LOCK(ev->session);
        ev->session_serial = ev->session->session_serial;
        CC_SESSION_UNLOCK(ev->session);
    }

    pthread_mutex_lock(&g_timer_mutex);
    if (g_timer_count >= CC_TIMER_HEAP_MAX) {
        pthread_mutex_unlock(&g_timer_mutex);
        atomic_fetch_add_explicit(&g_timer_post_drops, 1, memory_order_relaxed);
        if (ev->session)
            cc_session_release_reason(ev->session, ev->reason);
        PJ_LOG(1, (THIS_FILE, "[TIMER] heap full — delayed event dropped"));
        return -1;
    }
    g_timer_heap[g_timer_count].fire_at_ms = timer_now_ms() + wait_ms;
    g_timer_heap[g_timer_count].ev         = *ev;
    timer_heap_up(g_timer_count++);
    pthread_cond_signal(&g_timer_cond);
    pthread_mutex_unlock(&g_timer_mutex);
    return 0;
}
int cc_worker_start(void)
{
    int i;
    pthread_attr_t attr;

    ring_init();
    g_running = 1;

    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256 * 1024); /* 256 KB per worker */

    for (i = 0; i < CC_WORKER_POOL_SIZE; i++) {
        if (pthread_create(&g_workers[i], &attr,
                           worker_thread, (void *)(intptr_t)i) != 0)
        {
            PJ_LOG(1, (THIS_FILE,
                       "[WORKER] failed to create worker thread %d", i));
            pthread_attr_destroy(&attr);
            return -1;
        }
    }

    for (i = 0; i < CC_ANSWER_WORKER_POOL_SIZE; i++) {
        if (pthread_create(&g_answer_workers[i], &attr,
                           answer_worker_thread, (void *)(intptr_t)i) != 0)
        {
            PJ_LOG(1, (THIS_FILE,
                       "[WORKER] failed to create answer worker thread %d", i));
            pthread_attr_destroy(&attr);
            return -1;
        }
    }

    pthread_attr_destroy(&attr);
    PJ_LOG(3, (THIS_FILE,
               "[WORKER] pools started: general=%d q=%d, answer=%d q=%d",
               CC_WORKER_POOL_SIZE, CC_WORKER_QUEUE_SIZE,
               CC_ANSWER_WORKER_POOL_SIZE, CC_ANSWER_QUEUE_SIZE));

    if (pthread_create(&g_timer_thread, NULL, timer_thread_fn, NULL) != 0) {
        PJ_LOG(1, (THIS_FILE, "[WORKER] failed to create timer thread"));
        return -1;
    }

    return 0;
}

void cc_worker_stop(void)
{
    int i;
    g_running = 0;
    pthread_cond_signal(&g_timer_cond);   /* wake timer thread to exit */
    pthread_join(g_timer_thread, NULL);
    /* Wake all workers so they see g_running=0 and exit */
    pthread_mutex_lock(&g_wake_mutex);
    pthread_cond_broadcast(&g_wake_cond);
    pthread_mutex_unlock(&g_wake_mutex);
    pthread_mutex_lock(&g_answer_wake_mutex);
    pthread_cond_broadcast(&g_answer_wake_cond);
    pthread_mutex_unlock(&g_answer_wake_mutex);
    for (i = 0; i < CC_WORKER_POOL_SIZE; i++)
        pthread_join(g_workers[i], NULL);
    for (i = 0; i < CC_ANSWER_WORKER_POOL_SIZE; i++)
        pthread_join(g_answer_workers[i], NULL);
    PJ_LOG(3, (THIS_FILE, "[WORKER] pools stopped"));
}

/* ── Public post API ─────────────────────────────────────────────────────── */

int cc_worker_post(cc_event_t *ev)
{
    cc_ring_t *dest;
    const char *qname;

    if (!ev)
        return -1;

    if (ev->reason[0] == '\0')
        snprintf(ev->reason, sizeof(ev->reason), "worker-ev-%d", ev->type);

    if (ev->session) {
        /* Stamp the serial at post time under the session lock so the
         * worker can detect stale events from reused call_id slots. */
        /* Delayed events are stamped at schedule time (cc_worker_post_delayed)
         * so a reused session address at timer-fire time is caught by the
         * serial guard; only stamp here if not already stamped. */
        CC_SESSION_LOCK(ev->session);
        if (ev->session_serial == 0)
            ev->session_serial = ev->session->session_serial;
        CC_SESSION_UNLOCK(ev->session);

        if (!cc_session_acquire_reason(ev->session, ev->reason))
            return -1;
    }

    if (ev->type == CC_EV_RTPENGINE_A_ANSWER) {
        dest = &g_answer_ring;
        qname = "answer";
    } else {
        dest = &g_ring;
        qname = "general";
    }

    if (ring_push(dest, ev) != 0) {
        atomic_fetch_add_explicit(&g_wq_drops, 1, memory_order_relaxed);
        if (ev->session)
            cc_session_release_reason(ev->session, ev->reason);
        PJ_LOG(1, (THIS_FILE,
                   "[WORKER] %s queue full — event type=%d dropped",
                   qname, ev->type));
        return -1;
    }

    return 0;
}

void cc_worker_get_queue_stats(int *timer_heap,
                               int *wq_depth,
                               int *aq_depth,
                               unsigned long *timer_post_drops,
                               unsigned long *wq_drops)
{
    unsigned head, tail;

    if (timer_heap) {
        pthread_mutex_lock(&g_timer_mutex);
        *timer_heap = g_timer_count;
        pthread_mutex_unlock(&g_timer_mutex);
    }
    if (wq_depth) {
        head = atomic_load_explicit(&g_ring.head, memory_order_relaxed);
        tail = atomic_load_explicit(&g_ring.tail, memory_order_relaxed);
        *wq_depth = (int)(head - tail);
    }
    if (aq_depth) {
        head = atomic_load_explicit(&g_answer_ring.head, memory_order_relaxed);
        tail = atomic_load_explicit(&g_answer_ring.tail, memory_order_relaxed);
        *aq_depth = (int)(head - tail);
    }
    if (timer_post_drops)
        *timer_post_drops = atomic_load_explicit(&g_timer_post_drops,
                                                 memory_order_relaxed);
    if (wq_drops)
        *wq_drops = atomic_load_explicit(&g_wq_drops, memory_order_relaxed);
}

/* ── Helper: WAV player duration ─────────────────────────────────────────── */

static int worker_player_duration_ms(pjsua_player_id pid)
{
    return cc_wav_player_duration_ms(pid);
}

/* ── Event handlers ──────────────────────────────────────────────────────── */

/* CC_EV_ORIGINATE_B — was cc_originate_b_thread */
static void ev_originate_b(cc_event_t *ev)
{
    cc_session_t       *session = ev->session;
    cc_originate_arg_t *arg;

    CC_SESSION_LOCK(session);
    arg = (cc_originate_arg_t *)session->originate_arg;
    session->originate_arg = NULL;
    CC_SESSION_UNLOCK(session);

    if (!arg) {
        PJ_LOG(1, (THIS_FILE, "[WORKER] ev_originate_b: arg is NULL"));
        CC_SESSION_LOCK(session);
        session->b_origination_pending = 0;
        CC_SESSION_UNLOCK(session);
        return;
    }

    /* Run the origination logic directly (same body as cc_originate_b_thread) */
    cc_originate_b_thread(arg);
}

/* Hang up A after treatment — prefer session ownership, then active-call fallback. */
static void hangup_a_after_treatment(cc_session_t *s,
                                     pjsua_call_id call_a,
                                     pjsip_status_code code)
{
    pjsua_call_id cur = PJSUA_INVALID_ID;

    if (!s || call_a == PJSUA_INVALID_ID)
        return;

    if (cc_session_call_is_current(s, call_a, 1)) {
        PJ_LOG(3, (THIS_FILE,
                   "[VOICE] Hangup A after treatment call=%d code=%d",
                   call_a, (int)code));
        cc_safe_hangup(call_a, code);
        return;
    }

    CC_SESSION_LOCK(s);
    cur = s->call_a;
    CC_SESSION_UNLOCK(s);

    /*
     * call_is_current can fail if user_data was cleared early while the SIP
     * dialog is still up — still BYE so A does not stay connected after
     * reject/timeout prompts.
     */
    if (cur == call_a && pjsua_call_is_active(call_a) == PJ_TRUE) {
        PJ_LOG(2, (THIS_FILE,
                   "[VOICE] Hangup A after treatment (session match, "
                   "user_data mismatch) call=%d code=%d",
                   call_a, (int)code));
        cc_safe_hangup(call_a, code);
        return;
    }

    if (pjsua_call_is_active(call_a) == PJ_TRUE) {
        PJ_LOG(2, (THIS_FILE,
                   "[VOICE] Hangup A after treatment (active fallback) "
                   "call=%d cur=%d code=%d",
                   call_a, cur, (int)code));
        cc_safe_hangup(call_a, code);
        return;
    }

    PJ_LOG(3, (THIS_FILE,
               "[VOICE] Hangup A after treatment skipped — call gone "
               "call=%d cur=%d",
               call_a, cur));
}

/* CC_EV_WAV_HANGUP_A — was wav_then_hangup_thread */
static void ev_wav_hangup_a(cc_event_t *ev)
{
    cc_session_t      *s       = ev->session;
    const char        *wav_path = ev->wav_path;
    pjsip_status_code  code    = (pjsip_status_code)ev->sip_code;
    pjsua_call_id      call_a  = ev->call_a;

    /* Stale-session guard: if the session no longer owns this call_id slot
         * (A already gone, or PJSUA call_id reused), do not play treatment and
     * do not hang up. Still release the waiting player captured on this
     * event — take_a_waiting_prompt moved it off session->player_a, so
     * DISCONNECTED / destroy would not stop it. */
    {
        int session_owns_slot = 0;
        CC_SESSION_LOCK(s);
        session_owns_slot = (s->call_a == call_a);
        CC_SESSION_UNLOCK(s);
        if (!session_owns_slot) {
            if (ev->player_a != PJSUA_INVALID_ID) {
                CC_SLOG(3, s,
                        "[WAV] stale CC_EV_WAV_HANGUP_A — stop orphaned player=%d",
                        (int)ev->player_a);
                cc_stop_wav(ev->player_a, PJSUA_INVALID_ID);
                ev->player_a = PJSUA_INVALID_ID;
            } else {
                CC_SLOG(3, s,
                        "[WAV] stale CC_EV_WAV_HANGUP_A — A-leg gone, aborting");
            }
            pthread_mutex_t *lock = s->lock;
            pthread_mutex_lock(lock);
            s->a_treatment_running = 0;
            pthread_mutex_unlock(lock);
            return;
        }
    }

    /* Step 1: stop the waiting-prompt player immediately — prevents EOF spam. */
    if (ev->player_a != PJSUA_INVALID_ID) {
        PJ_LOG(3, (THIS_FILE, "[VOICE] Stop A waiting prompt before treatment"));
        cc_stop_wav(ev->player_a, PJSUA_INVALID_ID);
        ev->player_a = PJSUA_INVALID_ID;
    }

    /* Step 2: start treatment WAV, then post a delayed CC_EV_HANGUP_A_ONLY
     * so this worker is free immediately — no sleeping for wav duration. */
    if (cc_session_call_is_current(s, call_a, 1) ||
        pjsua_call_is_active(call_a) == PJ_TRUE)
    {
        pjsua_player_id pid = cc_start_wav(call_a, wav_path, PJ_FALSE);
        int wav_ms = worker_player_duration_ms(pid);
        cc_event_t hev;

        if (pid == PJSUA_INVALID_ID) {
            /* Still hang up after a short delay so logs show the failure. */
            int cached = 0;
            if (wav_path && cc_prompt_cache_get(wav_path))
                cached = cc_prompt_cache_get(wav_path)->duration_ms;
            wav_ms = cached > 0 ? cached : 4000;
            PJ_LOG(1, (THIS_FILE,
                       "[VOICE] treatment start failed path=%s — hangup in %dms",
                       wav_path ? wav_path : "(null)", wav_ms));
        }

        /* Clamp: too-small ends the call mid-prompt; absurd values leave A up. */
        if (wav_ms < 500)
            wav_ms = 500;
        if (wav_ms > 120000)
            wav_ms = 120000;

        PJ_LOG(3, (THIS_FILE,
                   "[VOICE] treatment armed path=%s — hangup A in %dms call=%d",
                   wav_path ? wav_path : "(null)", wav_ms, call_a));

        memset(&hev, 0, sizeof(hev));
        hev.type     = CC_EV_HANGUP_A_ONLY;
        hev.session  = s;
        hev.call_a   = call_a;
        hev.sip_code = (int)code;
        hev.player_a = pid;   /* treatment player — stopped in HANGUP_A_ONLY */
        snprintf(hev.reason, sizeof(hev.reason), "hangup-a-only");
        if (cc_worker_post_delayed(&hev, wav_ms) != 0) {
            /* fallback: stop player and hang up inline */
            cc_stop_wav(pid, PJSUA_INVALID_ID);
            hangup_a_after_treatment(s, call_a, code);
            {
                char status[32], reason[64];
                int need_end = 0;
                pthread_mutex_t *lock = s->lock;
                pthread_mutex_lock(lock);
                s->a_treatment_running = 0;
                if (!s->end_reported && s->final_status[0] != '\0') {
                    snprintf(status, sizeof(status), "%s", s->final_status);
                    snprintf(reason, sizeof(reason), "%s", s->final_reason);
                    need_end = 1;
                }
                pthread_mutex_unlock(lock);
                if (need_end)
                    cc_session_mark_end(s, status, reason);
            }
        }
        /* a_treatment_running stays set when post succeeded —
         * HANGUP_A_ONLY is the terminal event and clears it via process_event */
        return;
    }
    /* Stale path: call already gone, HANGUP_A_ONLY was never posted.
     * Clear a_treatment_running here so maybe_finalize can proceed.
     * process_event tail must NOT clear it for WAV_HANGUP_A (it would
     * race with an already-queued HANGUP_A_ONLY on the non-stale path). */
    {
        pthread_mutex_t *lock = s->lock;
        pthread_mutex_lock(lock);
        s->a_treatment_running = 0;
        pthread_mutex_unlock(lock);
    }
}

/* CC_EV_HANGUP_A_ONLY — fires after treatment WAV duration expires */
static void ev_hangup_a_only(cc_event_t *ev)
{
    cc_session_t      *s      = ev->session;
    pjsua_call_id      call_a = ev->call_a;
    pjsip_status_code  code   = (pjsip_status_code)ev->sip_code;
    char status[32];
    char reason[64];
    int need_end = 0;

    /* Stop the treatment player */
    if (ev->player_a != PJSUA_INVALID_ID) {
        cc_stop_wav(ev->player_a, PJSUA_INVALID_ID);
        ev->player_a = PJSUA_INVALID_ID;
    }
    hangup_a_after_treatment(s, call_a, code);

    /*
     * Validation-reject / B-reject / DTMF-timeout set torn_down + final_*
     * before playing the treatment WAV and defer mark_end so RTPengine stays
     * up for audio. Emit CDR / delete now that treatment is done.
     */
    CC_SESSION_LOCK(s);
    if (!s->end_reported && s->final_status[0] != '\0') {
        snprintf(status, sizeof(status), "%s", s->final_status);
        snprintf(reason, sizeof(reason), "%s", s->final_reason);
        need_end = 1;
    }
    CC_SESSION_UNLOCK(s);
    if (need_end)
        cc_session_mark_end(s, status, reason);
    /* a_treatment_running cleared by process_event after maybe_finalize */
}

/* Take session->player_a if it still matches expected (or any if expected is
 * PJSUA_INVALID_ID). Returns the id to stop, or PJSUA_INVALID_ID. */
static pjsua_player_id mca_take_player_a(cc_session_t *s,
                                         pjsua_player_id expected)
{
    pjsua_player_id pid = PJSUA_INVALID_ID;

    CC_SESSION_LOCK(s);
    if (s->player_a != PJSUA_INVALID_ID &&
        (expected == PJSUA_INVALID_ID || s->player_a == expected))
    {
        pid = s->player_a;
        s->player_a = PJSUA_INVALID_ID;
    }
    CC_SESSION_UNLOCK(s);
    return pid;
}

static void mca_clear_treatment(cc_session_t *s)
{
    pthread_mutex_t *lock = s->lock;
    pthread_mutex_lock(lock);
    s->a_treatment_running = 0;
    pthread_mutex_unlock(lock);
}

/* CC_EV_MCA_STOP_PROMPT — offer WAV finished; keep waiting for DTMF. */
static void ev_mca_stop_prompt(cc_event_t *ev)
{
    cc_session_t *s = ev->session;
    pjsua_player_id take;
    int waiting;

    CC_SESSION_LOCK(s);
    waiting = s->mca_waiting && s->call_a == ev->call_a && !s->mca_decided;
    CC_SESSION_UNLOCK(s);
    if (!waiting)
        return;

    take = mca_take_player_a(s, ev->player_a);
    if (take != PJSUA_INVALID_ID)
        cc_stop_wav(take, PJSUA_INVALID_ID);
}

/* CC_EV_MCA_WAIT — DTMF window expired. Worker runs only at fire time. */
static void ev_mca_wait(cc_event_t *ev)
{
    cc_session_t *s = ev->session;
    pjsua_call_id call_a = ev->call_a;
    pjsua_player_id take;
    int decided;
    int waiting;
    int end_reported;

    CC_SESSION_LOCK(s);
    decided = s->mca_decided;
    waiting = s->mca_waiting;
    end_reported = s->end_reported;
    s->mca_waiting = 0;
    CC_SESSION_UNLOCK(s);

    /* Digit already claimed this wait — follow-up event owns treatment. */
    if (decided)
        return;

    /* MCA DTMF window expired — drop A discard sink. */
    cc_rtpengine_dtmf_sink_detach(s, 1, "mca-timeout");

    take = mca_take_player_a(s, PJSUA_INVALID_ID);
    if (take != PJSUA_INVALID_ID)
        cc_stop_wav(take, PJSUA_INVALID_ID);

    if (waiting && cc_session_call_is_current(s, call_a, 1)) {
        PJ_LOG(3, (THIS_FILE, "[MCA] timeout — no DTMF, hangup A"));
        cc_session_mark_end(s, "FAILED", "SPONSOR_UNREACHABLE_NoMCA");
        cc_safe_hangup(call_a, PJSIP_SC_TEMPORARILY_UNAVAILABLE);
    } else if (!end_reported) {
        /*
         * A already left MCA (BYE cleared mca_waiting) or A-leg gone, but
         * mark_end never ran — still emit CDR + RTPengine delete. Without
         * this, final cleanup can leave RE until TIMEOUT (prod cc-1000).
         */
        PJ_LOG(3, (THIS_FILE,
                   "[MCA] timeout — A already gone, emit "
                   "SPONSOR_UNREACHABLE_NoMCA (waiting=%d)",
                   waiting));
        cc_session_mark_end(s, "FAILED", "SPONSOR_UNREACHABLE_NoMCA");
    }

    mca_clear_treatment(s);
}

/* CC_EV_MCA_RESOLVE — A pressed a key during the DTMF window. */
static void ev_mca_resolve(cc_event_t *ev)
{
    cc_session_t *s = ev->session;
    pjsua_call_id call_a = ev->call_a;
    pjsua_player_id take;
    int decided;
    const char *end_reason;

    CC_SESSION_LOCK(s);
    decided = s->mca_decided;
    s->mca_waiting = 0;
    CC_SESSION_UNLOCK(s);

    /* Safety: detach if digit path missed it (e.g. duplicate resolve). */
    cc_rtpengine_dtmf_sink_detach(s, 1, "mca-resolve-safety");

    take = mca_take_player_a(s, PJSUA_INVALID_ID);
    if (take != PJSUA_INVALID_ID)
        cc_stop_wav(take, PJSUA_INVALID_ID);

    if (decided == 1 || decided == 2) {
        /*
         * Digit 1 = MCA requested → SPONSOR_UNREACHABLE_MCA.
         * Digit 2 / other = declined → SPONSOR_UNREACHABLE_NoMCA.
         * Both: immediate mark_end + hangup — no MCA_SENT / MCA_NOT_SENT
         * confirmation prompts.
         */
        end_reason = (decided == 1) ? "SPONSOR_UNREACHABLE_MCA"
                                    : "SPONSOR_UNREACHABLE_NoMCA";

        CC_SESSION_LOCK(s);
        s->torn_down = 1;
        snprintf(s->final_status, sizeof(s->final_status), "FAILED");
        snprintf(s->final_reason, sizeof(s->final_reason), "%s", end_reason);
        CC_SESSION_UNLOCK(s);

        PJ_LOG(3, (THIS_FILE,
                   "[MCA] resolve decided=%d reason=%s — drop A (no MCA "
                   "confirmation prompt)",
                   decided, end_reason));
        cc_session_mark_end(s, "FAILED", end_reason);
        if (cc_session_call_is_current(s, call_a, 1))
            cc_safe_hangup(call_a, PJSIP_SC_OK);
        mca_clear_treatment(s);
    } else {
        cc_session_mark_end(s, "FAILED", "SPONSOR_UNREACHABLE_NoMCA");
        if (cc_session_call_is_current(s, call_a, 1))
            cc_safe_hangup(call_a, PJSIP_SC_TEMPORARILY_UNAVAILABLE);
        mca_clear_treatment(s);
    }
}

/* CC_EV_B_PROMPT_START — was cc_b_prompt_start_thread */
static void ev_b_prompt_start(cc_event_t *ev)
{
    cc_session_t  *session = ev->session;
    pjsua_call_id  call_id = ev->call_b;
    pjsua_player_id pid;
    int keep_player = 0;
    const char *path;

    /* Poll until CONFIRMED (max 30s) */
    {
        int wait_ms = 0, aborted = 0;
        while (wait_ms < 30000) {
            pjsua_call_info ci;
            if (pjsua_call_get_info(call_id, &ci) == PJ_SUCCESS &&
                ci.state == PJSIP_INV_STATE_CONFIRMED)
                break;
            cc_sleep_ms(100);
            wait_ms += 100;
            CC_SESSION_LOCK(session);
            aborted = session->accepted || session->torn_down ||
                      session->call_b != call_id;
            CC_SESSION_UNLOCK(session);
            if (aborted) goto bps_done;
        }
        CC_SESSION_LOCK(session);
        aborted = session->accepted || session->torn_down ||
                  session->call_b != call_id;
        CC_SESSION_UNLOCK(session);
        if (aborted) goto bps_done;
    }

    /* Poll until B RTP ready (max 3s) — skip when RTPengine owns media. */
    if (!cc_rtpengine_enabled())
    {
        cc_rtp_ep_t rtp;
        int rtp_ms = 0, aborted = 0;
        while (rtp_ms < 3000) {
            if (cc_get_call_remote_rtp(call_id, &rtp) == PJ_SUCCESS &&
                rtp.port != 0)
                break;
            cc_sleep_ms(100);
            rtp_ms += 100;
            CC_SESSION_LOCK(session);
            aborted = session->accepted || session->torn_down ||
                      session->call_b != call_id;
            CC_SESSION_UNLOCK(session);
            if (aborted) goto bps_done;
        }
    }

    path = cc_prompt_get_path(CC_PROMPT_COLLECT_PROMPT);
    CC_SESSION_LOCK(session);
    if (session->accepted || session->torn_down ||
        session->call_b != call_id ||
        session->player_b != PJSUA_INVALID_ID)
    {
        session->b_prompt_starting = 0;
        CC_SESSION_UNLOCK(session);
        PJ_LOG(3, (THIS_FILE,
                   "[VOICE] B collect prompt skip — already active/accepted/"
                   "torn (call=%d)", call_id));
        return;
    }
    if (session->b_prompt_start_ts == 0)
        session->b_prompt_start_ts = time(NULL);
    CC_SESSION_UNLOCK(session);

    /*
     * Single B-facing announcement: stop any prior B play, stop relaying A's
     * audio, then start collect once. Without the block RTPengine sends the
     * prompt SSRC and the relayed A SSRC to B at the same time — Linphone
     * locks the first SSRC and never plays the prompt, Zoiper mixes both and
     * sounds choppy. The block is directional (A party only) so B's RFC2833
     * still reaches DTMF-log-dest.
     */
    if (cc_rtpengine_enabled()) {
        cc_rtpengine_stop_play(session, 0);
        /* Onesided: no A↔B bridge until connect — block media not needed. */
        if (!cc_cfg_rtpengine_onesided())
            cc_rtpengine_block_media(session);
        /* B DTMF window: discard sink only while collect prompt / digits. */
        cc_rtpengine_dtmf_sink_attach(session, 0, "collect-prompt-start");
    }

    pid = cc_start_wav(call_id, path, PJ_FALSE);

    CC_SESSION_LOCK(session);
    if (pid != PJSUA_INVALID_ID && !session->accepted &&
        !session->torn_down && session->call_b == call_id &&
        session->player_b == PJSUA_INVALID_ID)
    {
        session->player_b = pid;
        keep_player = 1;
    }
    session->b_prompt_starting = 0;
    CC_SESSION_UNLOCK(session);

    if (keep_player) {
        int prompt_ms = worker_player_duration_ms(pid);
        CC_SESSION_LOCK(session);
        session->b_collect_done = 0;
        CC_SESSION_UNLOCK(session);

        /* Post b_prompt_done event delayed by prompt duration —
         * ev_b_prompt_done is now fire-and-return; the timer heap
         * handles the wait so no worker is blocked. */
        {
            cc_event_t done_ev;
            memset(&done_ev, 0, sizeof(done_ev));
            done_ev.type      = CC_EV_B_PROMPT_DONE;
            done_ev.session   = session;
            done_ev.call_b    = call_id;
            done_ev.prompt_ms = prompt_ms;
            snprintf(done_ev.reason, sizeof(done_ev.reason), "b-prompt-done");
            if (cc_worker_post_delayed(&done_ev, prompt_ms) != 0) {
                CC_SESSION_LOCK(session);
                session->b_collect_done = 1;
                CC_SESSION_UNLOCK(session);
            }
        }
        leg_b_start_dtmf_timer(session);
    } else {
        if (cc_rtpengine_enabled())
            cc_rtpengine_dtmf_sink_detach(session, 0, "collect-prompt-start-failed");
        if (pid != PJSUA_INVALID_ID)
            cc_stop_wav(pid, PJSUA_INVALID_ID);
    }

    return;

bps_done:
    CC_SESSION_LOCK(session);
    session->b_prompt_starting = 0;
    CC_SESSION_UNLOCK(session);
}

/* CC_EV_B_PROMPT_DONE
 *
 * No sleep loop. Posted via cc_worker_post_delayed(prompt_ms) from
 * ev_b_prompt_start. When the timer fires the worker sets b_collect_done.
 * The 1s RTP log is handled by a separate CC_EV_B_RTP_LOG delayed event.
 * Zero workers blocked for the prompt duration.
 */
static void ev_b_prompt_done(cc_event_t *ev)
{
    cc_session_t *s = ev->session;
    CC_SESSION_LOCK(s);
    s->b_collect_done = 1;
    CC_SESSION_UNLOCK(s);
    PJ_LOG(3, (THIS_FILE, "[WORKER] B collect prompt finished"));
}

/* ── Accept transition — 3-phase continuation, zero worker sleep ─────────── *
 *
 * Phase 1 (CC_EV_ACCEPT_TRANSITION):
 *   - If b_collect_done not yet set AND free period not expired, re-arm via
 *     cc_worker_post_delayed(50ms) and return immediately.
 *   - Once b_collect_done or free-period expired: stop B collect prompt,
 *     stop A waiting prompt, start 4.1.wav on B (whitelisted) or dial-tone
 *     on both legs (non-whitelisted), then post CC_EV_ACCEPT_BRIDGE_WAIT
 *     delayed by the WAV/tone duration.
 *
 * Phase 2 (CC_EV_ACCEPT_BRIDGE_WAIT):
 *   - Recompute remaining free period from wall clock.
 *   - If still remaining, post CC_EV_ACCEPT_BRIDGE delayed by that amount.
 *   - Otherwise post CC_EV_ACCEPT_BRIDGE immediately.
 *
 * Phase 3 (CC_EV_ACCEPT_BRIDGE):
 *   - Stop any lingering players, set call_connected_ts, bridge/UPDATE.
 *   - Clear accept_transition_pending.
 */

/* Shared stale-check: returns 1 if session is no longer valid for transition */
static int accept_is_stale(cc_session_t *s,
                            pjsua_call_id call_a,
                            pjsua_call_id call_b)
{
    int stale;
    CC_SESSION_LOCK(s);
    stale = s->torn_down || !s->accepted ||
            s->call_a != call_a || s->call_b != call_b;
    CC_SESSION_UNLOCK(s);
    return stale;
}

/* Post next phase; on failure clear accept_transition_pending */
static void post_accept_phase(cc_session_t *s,
                               cc_ev_type_t type,
                               pjsua_call_id call_a,
                               pjsua_call_id call_b,
                               int delay_ms,
                               pjsua_player_id player_phase)
{
    cc_event_t nev;
    memset(&nev, 0, sizeof(nev));
    nev.type     = type;
    nev.session  = s;
    nev.call_a   = call_a;
    nev.call_b   = call_b;
    nev.delay_ms = delay_ms;
    nev.player_a = player_phase;  /* reused to carry phase player across events */
    snprintf(nev.reason, sizeof(nev.reason), "accept-transition-worker");

    int rc = (delay_ms > 0)
             ? cc_worker_post_delayed(&nev, delay_ms)
             : cc_worker_post(&nev);

    if (rc != 0) {
        PJ_LOG(1, (THIS_FILE, "[ACCEPT] phase post failed type=%d — clearing pending", type));
        CC_SESSION_LOCK(s);
        s->accept_transition_pending = 0;
        CC_SESSION_UNLOCK(s);
        cc_session_maybe_finalize(s);
    }
}

/* Phase 1 */
static void ev_accept_transition(cc_event_t *ev)
{
    cc_session_t  *s      = ev->session;
    pjsua_call_id  call_a = ev->call_a;
    pjsua_call_id  call_b = ev->call_b;

    if (accept_is_stale(s, call_a, call_b)) {
        PJ_LOG(3, (THIS_FILE, "[ACCEPT] phase1 stale — abort"));
        CC_SESSION_LOCK(s);
        s->accept_transition_pending = 0;
        CC_SESSION_UNLOCK(s);
        return;
    }

    /* Check if b_collect_done or free period expired */
    {
        int collect_done;
        long long b_confirmed_ms;
        int free_period;
        CC_SESSION_LOCK(s);
        collect_done   = s->b_collect_done || s->torn_down;
        b_confirmed_ms = s->b_confirmed_ms;
        free_period    = s->free_period_ms > 0
                         ? s->free_period_ms : cc_cfg_free_period_ms();
        CC_SESSION_UNLOCK(s);

        if (!collect_done && b_confirmed_ms > 0) {
            long long now_ms = timer_now_ms();
            if ((now_ms - b_confirmed_ms) >= free_period) {
                /* Free period expired — force-stop collect prompt */
                pjsua_player_id pb = PJSUA_INVALID_ID;
                CC_SESSION_LOCK(s);
                if (s->player_b != PJSUA_INVALID_ID) {
                    pb = s->player_b;
                    s->player_b = PJSUA_INVALID_ID;
                }
                s->b_collect_done = 1;
                CC_SESSION_UNLOCK(s);
                if (pb != PJSUA_INVALID_ID)
                    cc_stop_wav(pb, PJSUA_INVALID_ID);
                collect_done = 1;
            }
        }

        if (!collect_done) {
            /* Not ready yet — re-check in 50ms, return worker immediately */
            post_accept_phase(s, CC_EV_ACCEPT_TRANSITION,
                              call_a, call_b, 50, PJSUA_INVALID_ID);
            return;
        }
    }

    /* b_collect_done: stop B collect prompt if still running */
    {
        pjsua_player_id pb = PJSUA_INVALID_ID;
        CC_SESSION_LOCK(s);
        if (s->player_b != PJSUA_INVALID_ID) {
            pb = s->player_b;
            s->player_b = PJSUA_INVALID_ID;
        }
        CC_SESSION_UNLOCK(s);
        if (pb != PJSUA_INVALID_ID)
            cc_stop_wav(pb, PJSUA_INVALID_ID);
    }

    if (accept_is_stale(s, call_a, call_b)) {
        PJ_LOG(3, (THIS_FILE, "[ACCEPT] phase1 stale after collect-done — abort"));
        CC_SESSION_LOCK(s);
        s->accept_transition_pending = 0;
        CC_SESSION_UNLOCK(s);
        return;
    }

    PJ_LOG(3, (THIS_FILE, "[B] ACCEPTED — charging/communication starts now"));

    /* Start phase WAV and post phase 2 delayed by its duration */
    {
        int whitelisted;
        CC_SESSION_LOCK(s);
        whitelisted = s->whitelisted;
        CC_SESSION_UNLOCK(s);

        if (whitelisted) {
            /* Play 4.1.wav to B; A keeps 4.wav */
            pjsua_player_id b_conn_pid = PJSUA_INVALID_ID;
            const char *b_conn_path = cc_prompt_get_path(CC_PROMPT_B_CONNECTED);
            if (cc_session_call_is_current(s, call_b, 0))
                b_conn_pid = cc_start_wav(call_b, b_conn_path, PJ_FALSE);
            int b_conn_ms = worker_player_duration_ms(b_conn_pid);
            PJ_LOG(3, (THIS_FILE,
                       "[WHITELIST] Playing 4.1.wav to B: %s (%dms); A keeps 4.wav",
                       b_conn_path, b_conn_ms));
            /* Phase 2 fires after 4.1.wav finishes; carry player in player_a field.
             * If post fails, stop the player here to avoid a leaked port. */
            cc_event_t nev;
            memset(&nev, 0, sizeof(nev));
            nev.type     = CC_EV_ACCEPT_BRIDGE_WAIT;
            nev.session  = s;
            nev.call_a   = call_a;
            nev.call_b   = call_b;
            nev.delay_ms = b_conn_ms;
            nev.player_a = b_conn_pid;
            snprintf(nev.reason, sizeof(nev.reason), "accept-transition-worker");
            int rc = (b_conn_ms > 0)
                     ? cc_worker_post_delayed(&nev, b_conn_ms)
                     : cc_worker_post(&nev);
            if (rc != 0) {
                PJ_LOG(1, (THIS_FILE, "[ACCEPT] phase2 post failed — stopping 4.1.wav and clearing pending"));
                if (b_conn_pid != PJSUA_INVALID_ID)
                    cc_stop_wav(b_conn_pid, PJSUA_INVALID_ID);
                CC_SESSION_LOCK(s);
                s->accept_transition_pending = 0;
                CC_SESSION_UNLOCK(s);
                cc_session_maybe_finalize(s);
            }
        } else {
            /* Non-whitelisted: stop A prompt now, play dial tone for free period */
            pjsua_player_id pa = PJSUA_INVALID_ID;
            CC_SESSION_LOCK(s);
            if (s->player_a != PJSUA_INVALID_ID) {
                pa = s->player_a;
                s->player_a = PJSUA_INVALID_ID;
            }
            CC_SESSION_UNLOCK(s);
            if (pa != PJSUA_INVALID_ID)
                cc_stop_wav(pa, PJSUA_INVALID_ID);

            /* Compute remaining free period */
            int fp_remaining = 0;
            {
                long long b_confirmed_ms;
                int free_period;
                CC_SESSION_LOCK(s);
                b_confirmed_ms = s->b_confirmed_ms;
                free_period    = s->free_period_ms > 0
                                 ? s->free_period_ms : cc_cfg_free_period_ms();
                CC_SESSION_UNLOCK(s);
                if (b_confirmed_ms > 0) {
                    long long elapsed = timer_now_ms() - b_confirmed_ms;
                    long long rem = (long long)free_period - elapsed;
                    fp_remaining = rem > 0 ? (int)rem : 0;
                }
            }

            if (fp_remaining > 0) {
                const char *tone = cc_prompt_get_path(CC_PROMPT_DIAL_TONE);
                pjsua_player_id ta = PJSUA_INVALID_ID, tb = PJSUA_INVALID_ID;
                if (cc_session_call_is_current(s, call_a, 1))
                    ta = cc_start_wav(call_a, tone, PJ_TRUE);
                if (cc_session_call_is_current(s, call_b, 0))
                    tb = cc_start_wav(call_b, tone, PJ_TRUE);
                PJ_LOG(3, (THIS_FILE,
                           "[FREE-PERIOD] waiting %dms before bridge; playing dial tone",
                           fp_remaining));
                /* Store tone players in session so phase 3 can stop them */
                CC_SESSION_LOCK(s);
                if (ta != PJSUA_INVALID_ID && s->player_a == PJSUA_INVALID_ID)
                    s->player_a = ta;
                else if (ta != PJSUA_INVALID_ID)
                    cc_stop_wav(ta, PJSUA_INVALID_ID);
                if (tb != PJSUA_INVALID_ID && s->player_b == PJSUA_INVALID_ID)
                    s->player_b = tb;
                else if (tb != PJSUA_INVALID_ID)
                    cc_stop_wav(tb, PJSUA_INVALID_ID);
                CC_SESSION_UNLOCK(s);
                post_accept_phase(s, CC_EV_ACCEPT_BRIDGE,
                                  call_a, call_b, fp_remaining, PJSUA_INVALID_ID);
            } else {
                PJ_LOG(3, (THIS_FILE,
                           "[FREE-PERIOD] already elapsed; bridging immediately"));
                post_accept_phase(s, CC_EV_ACCEPT_BRIDGE,
                                  call_a, call_b, 0, PJSUA_INVALID_ID);
            }
        }
    }
}

/* Phase 2 — after 4.1.wav finished (whitelisted only) */
static void ev_accept_bridge_wait(cc_event_t *ev)
{
    cc_session_t  *s        = ev->session;
    pjsua_call_id  call_a   = ev->call_a;
    pjsua_call_id  call_b   = ev->call_b;
    pjsua_player_id b_conn_pid = (pjsua_player_id)ev->player_a;

    /* Stop 4.1.wav player */
    if (b_conn_pid != PJSUA_INVALID_ID)
        cc_stop_wav(b_conn_pid, PJSUA_INVALID_ID);

    if (accept_is_stale(s, call_a, call_b)) {
        PJ_LOG(3, (THIS_FILE, "[ACCEPT] phase2 stale after 4.1.wav — abort"));
        CC_SESSION_LOCK(s);
        s->accept_transition_pending = 0;
        CC_SESSION_UNLOCK(s);
        return;
    }

    /* Recompute remaining free period from wall clock */
    int fp_remaining = 0;
    {
        long long b_confirmed_ms;
        int free_period;
        CC_SESSION_LOCK(s);
        b_confirmed_ms = s->b_confirmed_ms;
        free_period    = s->free_period_ms > 0
                         ? s->free_period_ms : cc_cfg_free_period_ms();
        CC_SESSION_UNLOCK(s);
        if (b_confirmed_ms > 0) {
            long long elapsed = timer_now_ms() - b_confirmed_ms;
            long long rem = (long long)free_period - elapsed;
            fp_remaining = rem > 0 ? (int)rem : 0;
        }
    }

    if (fp_remaining > 0)
        PJ_LOG(3, (THIS_FILE,
                   "[FREE-PERIOD] whitelist: waiting remaining %dms after 4.1.wav",
                   fp_remaining));

    post_accept_phase(s, CC_EV_ACCEPT_BRIDGE,
                      call_a, call_b, fp_remaining, PJSUA_INVALID_ID);
}

/* Phase 3 — do the actual bridge/UPDATE */
static void ev_accept_bridge(cc_event_t *ev)
{
    cc_session_t  *s      = ev->session;
    pjsua_call_id  call_a = ev->call_a;
    pjsua_call_id  call_b = ev->call_b;

    /* Stop A MOH / dial-tone player */
    {
        pjsua_player_id pa = PJSUA_INVALID_ID;
        CC_SESSION_LOCK(s);
        if (s->player_a != PJSUA_INVALID_ID) {
            pa = s->player_a;
            s->player_a = PJSUA_INVALID_ID;
        }
        CC_SESSION_UNLOCK(s);
        if (pa != PJSUA_INVALID_ID)
            cc_stop_wav(pa, PJSUA_INVALID_ID);
    }
    /* Stop B dial-tone player (non-whitelisted free-period tone) */
    {
        pjsua_player_id pb = PJSUA_INVALID_ID;
        CC_SESSION_LOCK(s);
        if (s->player_b != PJSUA_INVALID_ID) {
            pb = s->player_b;
            s->player_b = PJSUA_INVALID_ID;
        }
        CC_SESSION_UNLOCK(s);
        if (pb != PJSUA_INVALID_ID)
            cc_stop_wav(pb, PJSUA_INVALID_ID);
    }

    /*
     * Legacy offer/answer: unblock A→B only when we stay on RE (pure
     * rtpengine connect). For rtpengine_update / update hairpin, do NOT
     * unblock first — that opens A↔B on RE while B hairpin may still 404
     * (voice leak after digit-1). Onesided never blocked; this is a no-op.
     */
    if (cc_cfg_media_mode() == CC_MEDIA_MODE_RTPENGINE)
        cc_rtpengine_unblock_media(s);

    if (accept_is_stale(s, call_a, call_b)) {
        PJ_LOG(3, (THIS_FILE, "[ACCEPT] phase3 stale — abort"));
        CC_SESSION_LOCK(s);
        s->accept_transition_pending = 0;
        CC_SESSION_UNLOCK(s);
        return;
    }

    if (!cc_session_call_is_current(s, call_a, 1) ||
        !cc_session_call_is_current(s, call_b, 0))
    {
        PJ_LOG(3, (THIS_FILE, "[ACCEPT] phase3 call gone — abort"));
        CC_SESSION_LOCK(s);
        s->accept_transition_pending = 0;
        CC_SESSION_UNLOCK(s);
        return;
    }

    /* Set call_connected_ts */
    CC_SESSION_LOCK(s);
    if (s->call_connected_ts == 0)
        s->call_connected_ts = s->b_prompt_start_ts > 0
                               ? s->b_prompt_start_ts : time(NULL);
    /* Talk path: both legs sendrecv (A may still be wait-phase sendonly). */
    s->a_prompt_dir = 2;
    s->b_prompt_dir = 2;
    CC_SESSION_UNLOCK(s);

    /* Bridge / UPDATE */
    {
        cc_media_mode_t mode = cc_cfg_media_mode();
        if (mode == CC_MEDIA_MODE_LOCAL_BRIDGE) {
            PJ_LOG(3, (THIS_FILE, "[MEDIA-MODE] local_bridge: bridging A<->B"));
            cc_bridge_calls(call_a, call_b);
        } else if (mode == CC_MEDIA_MODE_REINVITE) {
            PJ_LOG(3, (THIS_FILE, "[MEDIA-MODE] reinvite: bridge then re-INVITEs"));
            cc_bridge_calls(call_a, call_b);
            leg_a_send_reinvite_bypass(s);
            leg_b_send_reinvite_bypass(s);
        } else if (mode == CC_MEDIA_MODE_RTPENGINE) {
            /*
             * Onesided: connect A↔B only on allow. Legacy offer/answer already
             * bridged at answer time — stay on RE, no post-accept UPDATE.
             * Restore A sendrecv before connect so A can talk (wait was sendonly).
             */
            leg_a_renegotiate_prompt_direction(s, 2);
            if (cc_cfg_rtpengine_onesided()) {
                pj_status_t cst = cc_rtpengine_connect_ab(s);
                PJ_LOG(3, (THIS_FILE,
                           "[MEDIA-MODE] rtpengine: onesided connect status=%d "
                           "(call_a=%d call_b=%d)",
                           cst, call_a, call_b));
            } else {
                PJ_LOG(3, (THIS_FILE,
                           "[MEDIA-MODE] rtpengine: skip UPDATE — media already on "
                           "RTPengine (call_a=%d call_b=%d)",
                           call_a, call_b));
            }
            cc_silence_call(call_a);
            cc_silence_call(call_b);
        } else if (mode == CC_MEDIA_MODE_RTPENGINE_UPDATE ||
                   mode == CC_MEDIA_MODE_UPDATE) {
            /*
             * Leave B2BUA (+ RE for rtpengine_update) after accept via hairpin.
             * Prefer UPDATE only when Allow listed it; otherwise re-INVITE
             * (Linphone/Zoiper often 405 UPDATE). Whitelist uses the same path.
             */
            int a_upd = 0, b_upd = 0;

            CC_SESSION_LOCK(s);
            a_upd = s->a_update_allowed;
            b_upd = s->b_update_allowed;
            CC_SESSION_UNLOCK(s);

            PJ_LOG(3, (THIS_FILE,
                       "[MEDIA-MODE] %s: hairpin leave path "
                       "A=%s B=%s call_a=%d call_b=%d "
                       "rtp_a=%s:%d rtp_b=%s:%d "
                       "(B first — A after B 200)",
                       cc_cfg_media_mode_name(),
                       a_upd ? "UPDATE" : "re-INVITE",
                       b_upd ? "UPDATE" : "re-INVITE",
                       call_a, call_b,
                       s->rtp_a.ip, s->rtp_a.port,
                       s->rtp_b.ip, s->rtp_b.port));

            /*
             * Serialize hairpin: B first. If B fails (lab GRUU 404 on UPDATE),
             * A must stay on RE — parallel A re-INVITE to B's phone RTP lets
             * B hear A while B is still on RE (pcap / MEDIA_BYPASS_FAILED).
             * A starts from on_call_media_state when update_b_acked.
             */
            if (b_upd)
                leg_b_send_update_bypass(call_b, s);
            else
                leg_b_send_reinvite_bypass(s);
            (void)a_upd;
        }
    }

    CC_SESSION_LOCK(s);
    s->accept_transition_pending = 0;
    CC_SESSION_UNLOCK(s);
}

/* CC_EV_RING_TIMER / CC_EV_DTMF_TIMER
 *
 * No sleep loop. The caller posts this event via cc_worker_post_delayed
 * with the full timeout as wait_ms. When the timer fires, the worker
 * checks whether the session is still waiting and acts immediately.
 * Zero workers blocked for the duration of the timeout.
 */
static void ev_timer(cc_event_t *ev, int is_ring)
{
    cc_session_t  *s      = ev->session;
    pjsua_call_id  call_b = ev->call_b;
    int done = 0;

    CC_SESSION_LOCK(s);
    done = s->accepted || s->torn_down ||
           s->call_b != call_b || s->final_cleanup_started;
    if (is_ring)
        s->ring_timer_started = 0;
    else
        s->dtmf_timer_started = 0;
    CC_SESSION_UNLOCK(s);

    if (done)
        return;

    if (!cc_session_call_is_current(s, call_b, 0))
        return;

    if (is_ring) {
        int fired = 0;
        int tx_flow = 0;
        PJ_LOG(2, (THIS_FILE, "[WORKER] ring timeout — NO_ANSWER"));
        CC_SESSION_LOCK(s);
        if (!s->accepted && !s->torn_down && s->call_b == call_b) {
            tx_flow = s->tx_flow;
            if (tx_flow)
                s->tx_phase = CC_TX_ENDING;
            s->decision_completed = 1;
            s->decision_digit = '\0';
            s->torn_down = 1;
            snprintf(s->final_status, sizeof(s->final_status), "FAILED");
            snprintf(s->final_reason, sizeof(s->final_reason), "NO_ANSWER");
            fired = 1;
        }
        CC_SESSION_UNLOCK(s);
        if (fired) {
            int treatment_armed = 0;
            pjsua_call_id call_a = PJSUA_INVALID_ID;
            if (cc_session_call_is_current(s, call_b, 0))
                cc_safe_hangup(call_b, PJSIP_SC_REQUEST_TIMEOUT);
            /* NOT_AVAILABLE_TO_PAY (1.45.wav) — defer mark_end until after play */
            leg_a_play_prompt_then_hangup(s,
                                          tx_flow ? CC_PROMPT_TX_B_NOT_CHARGED
                                                  : CC_PROMPT_NOT_AVAILABLE_TO_PAY,
                                          PJSIP_SC_TEMPORARILY_UNAVAILABLE);
            CC_SESSION_LOCK(s);
            treatment_armed = s->a_treatment_running;
            call_a = s->call_a;
            CC_SESSION_UNLOCK(s);
            if (!treatment_armed) {
                if (call_a != PJSUA_INVALID_ID &&
                    (cc_session_call_is_current(s, call_a, 1) ||
                     pjsua_call_is_active(call_a) == PJ_TRUE))
                    cc_safe_hangup(call_a, PJSIP_SC_TEMPORARILY_UNAVAILABLE);
                cc_session_mark_end(s, "FAILED", "NO_ANSWER");
            }
        }
    } else {
        PJ_LOG(2, (THIS_FILE, "[WORKER] DTMF timeout — ELIGIBILITY_TIMEOUT"));
        leg_b_on_dtmf_timeout(call_b, s);
    }
}

/* After hold, PJSUA transport src_rtp is often invalid:0 because the SBC
 * no longer sends RTP to the B2BUA. Use the bypass endpoints learned at
 * the first UPDATE (session->rtp_a / rtp_b) instead of giving up. */
static int cc_rtp_live_or_cached(pjsua_call_id call_id,
                                 const cc_rtp_ep_t *cached,
                                 cc_rtp_ep_t *out,
                                 const char *tag)
{
    if (cc_get_call_remote_rtp(call_id, out) == PJ_SUCCESS && out->port != 0)
        return 1;
    if (cached && cached->valid && cached->port != 0) {
        *out = *cached;
        PJ_LOG(3, (THIS_FILE, "[%s] using cached RTP %s:%d (transport src empty)",
                   tag, out->ip, out->port));
        return 1;
    }
    return 0;
}

/*
 * UPDATE-ack timeout watchdog tuning. Defined here (not just above
 * ev_update_ack_watchdog further down) because cc_maybe_arm_update_ack_watchdog
 * needs it too, and it's now armed from the send path.
 */
#define CC_UPDATE_ACK_TIMEOUT_MS  8000
#define CC_UPDATE_ACK_POLL_MS       100

/*
 * Arm the UPDATE-ack timeout watchdog as soon as BOTH legs' bypass
 * negotiation has actually been sent to the network — whether via UPDATE
 * (update_a_sent/update_b_sent) or the re-INVITE fallback
 * (reinvite_a_pending/reinvite_b_pending, set true on successful send and
 * only cleared back to 0 if the send itself failed).
 *
 * WHY THIS LIVES HERE AND NOT IN cc_on_call_media_state():
 * The previous implementation only spawned the watchdog from inside
 * cc_on_call_media_state(), which PJSUA only invokes on a SUCCESSFUL media
 * renegotiation. A rejected UPDATE (e.g. 405 Method Not Allowed) or one
 * that never gets any response at all produces no media-state change, so
 * that callback — and the watchdog living inside it — never ran in exactly
 * the failure case it was meant to catch (confirmed against
 * rtp_test_1.pcap / collect_call log: 10s of silence with no UPDATE ack,
 * no watchdog log line, ending in the call being killed by a PJSIP-level
 * transaction timeout instead of falling back to local bridge).
 *
 * Calling this from the send path itself arms the watchdog unconditionally
 * the moment both UPDATEs/re-INVITEs are out on the wire, independent of
 * whether a response — successful or not — ever arrives.
 *
 * Safe to call from both legs' send paths and from cc_on_call_media_state()
 * concurrently: update_ack_watchdog_started is checked-and-set atomically
 * under the session lock, so only the first caller actually posts the
 * event; the rest are no-ops.
 */
static void cc_maybe_arm_update_ack_watchdog(cc_session_t *s,
                                              pjsua_call_id call_a,
                                              pjsua_call_id call_b)
{
    int a_sent, b_sent, need_watchdog = 0;
    cc_event_t ev;

    CC_SESSION_LOCK(s);
    a_sent = s->update_a_sent || s->reinvite_a_pending;
    b_sent = s->update_b_sent || s->reinvite_b_pending;
    /*
     * Serialized hairpin sends B first; arm as soon as B is on the wire so a
     * GRUU/404 B failure still hits UPDATE-WD (A may never be sent).
     * Parallel path still has both sent before arm in practice.
     */
    if (b_sent &&
        !s->media_bypassed &&
        !s->torn_down &&
        s->accepted &&
        s->call_a == call_a &&
        s->call_b == call_b &&
        !s->update_ack_watchdog_started)
    {
        s->update_ack_watchdog_started = 1;
        need_watchdog = 1;
    }
    CC_SESSION_UNLOCK(s);

    if (!need_watchdog)
        return;

    (void)a_sent;

    memset(&ev, 0, sizeof(ev));
    ev.type    = CC_EV_UPDATE_ACK_WATCHDOG;
    ev.session = s;
    ev.call_a  = call_a;
    ev.call_b  = call_b;
    snprintf(ev.reason, sizeof(ev.reason), "update-ack-watchdog-send-path");

    if (cc_worker_post_delayed(&ev, CC_UPDATE_ACK_TIMEOUT_MS) != 0) {
        CC_SESSION_LOCK(s);
        s->update_ack_watchdog_started = 0;
        CC_SESSION_UNLOCK(s);
        PJ_LOG(1, (THIS_FILE, "[UPDATE-WD] watchdog post failed at send path"));
        return;
    }

    PJ_LOG(3, (THIS_FILE,
               "[UPDATE-WD] watchdog armed at send path — fallback if no 200 OK in %dms%s",
               CC_UPDATE_ACK_TIMEOUT_MS,
               cc_cfg_media_uses_update()
                   ? (cc_cfg_rtpengine_update_timeout_delete()
                          ? " (TIMEOUT_DELETE=1 drop if hairpin fails)"
                          : (cc_cfg_media_mode() == CC_MEDIA_MODE_RTPENGINE_UPDATE
                                 ? " (rtpengine_update stay-on-RE if 0 acks)"
                                 : " (update local bridge if fail)"))
                   : " (local bridge)"));
}

/* Returns:
 *   0  not rtpengine mode
 *   1  rtpengine ready
 *  -1  waiting (re-posted)
 *  -2  timeout
 */
static int rtpengine_wait_ready(cc_event_t *ev, cc_session_t *s, const char *tag)
{
    if (!cc_rtpengine_enabled())
        return 0;
    /*
     * rtpengine_update hairpin must advertise phone RTP, not RE ports.
     * Do not short-circuit to "arm UPDATE" just because RE is ready.
     */
    if (cc_cfg_media_mode() == CC_MEDIA_MODE_RTPENGINE_UPDATE)
        return 0;
    if (cc_rtpengine_ready(s)) {
        PJ_LOG(3, (THIS_FILE, "[%s] RTPengine ready for SDP rewrite", tag));
        return 1;
    }
    if (ev->delay_ms >= 5000) {
        PJ_LOG(1, (THIS_FILE,
                   "[%s] RTPengine not ready after 5s — falling back to peer RTP",
                   tag));
        return -2;
    }
    ev->delay_ms += 50;
    cc_worker_post_delayed(ev, 50);
    return -1;
}

static int rewrite_ep_ready(cc_session_t *s, int for_a_leg)
{
    cc_rtp_ep_t ep;
    /* Hairpin / update: peer phone RTP is authoritative. */
    if (cc_cfg_media_uses_update()) {
        if (for_a_leg)
            return s->rtp_b.valid && s->rtp_b.port != 0;
        return s->rtp_a.valid && s->rtp_a.port != 0;
    }
    if (cc_rtpengine_sdp_target(s, for_a_leg, &ep))
        return 1;
    return for_a_leg ? (s->rtp_b.port != 0) : (s->rtp_a.port != 0);
}

/* CC_EV_UPDATE_A_BYPASS — non-blocking A-leg UPDATE with RTP poll re-post
 *
 * Polls b_reinvite_active + B RTP readiness every 50ms via re-post.
 * Once both conditions are met, arms update_a_pending and sends UPDATE.
 * ev->delay_ms tracks elapsed wait time (max 5000ms).
 */
static void ev_update_a_bypass(cc_event_t *ev)
{
    cc_session_t  *s      = ev->session;
    pjsua_call_id  call_a = ev->call_a;
    pjsua_call_id  call_b = ev->call_b;
    cc_rtp_ep_t    rtp_a, rtp_b, cached_b;
    int            ri_active, torn;
    pjsua_msg_data msg_data;
    pj_status_t    status;

    if (cc_cfg_media_stays_on_rtpengine()) {
        PJ_LOG(3, (THIS_FILE,
                   "[A] UPDATE bypass skipped — rtpengine mode (no hairpin UPDATE)"));
        return;
    }

    memset(&rtp_a, 0, sizeof(rtp_a));
    memset(&rtp_b, 0, sizeof(rtp_b));
    memset(&cached_b, 0, sizeof(cached_b));

    CC_SESSION_LOCK(s);
    ri_active = s->b_reinvite_active;
    torn = s->torn_down || s->call_a != call_a || s->call_b != call_b;
    cached_b = s->rtp_b;
    if (!torn && (s->media_bypassed || s->update_a_acked ||
                  (s->a_leave_tx_armed && s->update_a_sent)))
    {
        int bypassed = s->media_bypassed;
        int acked = s->update_a_acked;
        CC_SESSION_UNLOCK(s);
        PJ_LOG(3, (THIS_FILE,
                   "[A] UPDATE bypass skipped — leave already done/in-flight "
                   "(bypassed=%d acked=%d)",
                   bypassed, acked));
        return;
    }
    CC_SESSION_UNLOCK(s);

    if (torn) return;

    /* Check B-leg CONFIRMED */
    {
        pjsua_call_info ci_b;
        if (pjsua_call_get_info(call_b, &ci_b) != PJ_SUCCESS ||
            ci_b.state != PJSIP_INV_STATE_CONFIRMED)
        {
            PJ_LOG(1, (THIS_FILE, "[A] UPDATE skipped: B-leg not CONFIRMED"));
            return;
        }
    }

    /*
     * rtpengine_update: phone RTP was stashed from original SDP while media
     * was on RE — PJSUA will not see live remote RTP. Prefer the stash.
     * Pure update mode: fall through to live/cached learn + optional RE wait.
     */
    if (cc_cfg_media_mode() == CC_MEDIA_MODE_RTPENGINE_UPDATE &&
        cached_b.valid && cached_b.port != 0)
    {
        rtp_b = cached_b;
        PJ_LOG(3, (THIS_FILE,
                   "[A] using stashed B phone RTP %s:%d (rtpengine_update)",
                   rtp_b.ip, rtp_b.port));
        goto arm_a_update;
    }

    {
        int ng = rtpengine_wait_ready(ev, s, "A");
        if (ng == -1)
            return;
        if (ng == 1)
            goto arm_a_update;
    }

    /* If re-INVITE still active or B RTP not ready, re-post after 50ms */
    if (ri_active || !cc_rtp_live_or_cached(call_b, &cached_b, &rtp_b, "A"))
    {
        if (ev->delay_ms >= 5000) {
            PJ_LOG(1, (THIS_FILE, "[A] UPDATE bypass: B RTP not ready after 5s, giving up"));
            return;
        }
        ev->delay_ms += 50;
        cc_worker_post_delayed(ev, 50);
        /* release_reason will be called by process_event for this iteration;
         * post_delayed acquires a new ref for the next iteration */
        return;
    }

    PJ_LOG(3, (THIS_FILE, "[A] B RTP ready after %dms: %s:%d",
               ev->delay_ms, rtp_b.ip, rtp_b.port));

    /* A-leg UPDATE SDP only needs rtp_b (what to tell A to send to).
     * rtp_a is not required here — after bypass the SBC stops sending
     * RTP to B2BUA so cc_get_call_remote_rtp(call_a) returns stale/zero.
     * Conditioning update_a_pending on rtp_a caused the SDP rewrite to
     * be skipped, sending the UPDATE with B2BUA's own IP instead. */
    if (cc_get_call_remote_rtp(call_a, &rtp_a) == PJ_SUCCESS && rtp_a.port != 0)
        PJ_LOG(3, (THIS_FILE, "[A] A RTP: %s:%d", rtp_a.ip, rtp_a.port));
    else
        PJ_LOG(3, (THIS_FILE, "[A] A RTP not readable (post-bypass normal) — arming rewrite with rtp_b only"));

arm_a_update:
    CC_SESSION_LOCK(s);
    if (s->torn_down || s->call_a != call_a || s->call_b != call_b ||
        s->media_bypassed || s->update_a_acked)
    {
        CC_SESSION_UNLOCK(s);
        PJ_LOG(3, (THIS_FILE,
                   "[A] UPDATE arm skipped — session left or leave complete"));
        return;
    }
    /* Single in-flight A leave UPDATE (duplicate worker posts no-op). */
    if (s->a_leave_tx_armed) {
        CC_SESSION_UNLOCK(s);
        PJ_LOG(3, (THIS_FILE,
                   "[A] UPDATE arm skipped — A leave UPDATE already armed/sent"));
        return;
    }
    s->a_leave_tx_armed = 1;
    if (rtp_b.port != 0)
        s->rtp_b = rtp_b;
    s->update_a_pending = 1;
    CC_SESSION_UNLOCK(s);
    PJ_LOG(3, (THIS_FILE, "[A] UPDATE rewrite armed"));

    pjsua_msg_data_init(&msg_data);
    PJ_LOG(3, (THIS_FILE, "[A] Sending SIP UPDATE"));
    status = pjsua_call_update(call_a, 0, &msg_data);

    CC_SESSION_LOCK(s);
    if (status == PJ_SUCCESS) {
        s->update_a_sent = 1;
        PJ_LOG(3, (THIS_FILE, "[A] SIP UPDATE sent"));
    } else {
        s->update_a_pending = 0;
        s->a_leave_tx_armed = 0; /* allow 491/retry path to arm again */
        PJ_LOG(1, (THIS_FILE, "[A] SIP UPDATE failed: %d — retry path will handle", status));
    }
    CC_SESSION_UNLOCK(s);

    if (status == PJ_SUCCESS)
        cc_maybe_arm_update_ack_watchdog(s, call_a, call_b);
}

/* CC_EV_UPDATE_B_BYPASS — non-blocking B-leg UPDATE with RTP poll re-post */
static void ev_update_b_bypass(cc_event_t *ev)
{
    cc_session_t  *s      = ev->session;
    pjsua_call_id  call_a = ev->call_a;
    pjsua_call_id  call_b = ev->call_b;
    cc_rtp_ep_t    rtp_a, rtp_b, cached_a, cached_b;
    int            ri_active, torn;
    pjsua_msg_data msg_data;
    pj_status_t    status;

    if (cc_cfg_media_stays_on_rtpengine()) {
        PJ_LOG(3, (THIS_FILE,
                   "[B] UPDATE bypass skipped — rtpengine mode (no hairpin UPDATE)"));
        return;
    }

    CC_SESSION_LOCK(s);
    ri_active = s->b_reinvite_active;
    torn = s->torn_down || s->call_a != call_a || s->call_b != call_b;
    cached_a = s->rtp_a;
    cached_b = s->rtp_b;
    CC_SESSION_UNLOCK(s);

    if (torn) return;

    /* Check B-leg CONFIRMED */
    {
        pjsua_call_info ci_b;
        if (pjsua_call_get_info(call_b, &ci_b) != PJ_SUCCESS ||
            ci_b.state != PJSIP_INV_STATE_CONFIRMED)
        {
            PJ_LOG(1, (THIS_FILE, "[B] UPDATE skipped: B-leg not CONFIRMED"));
            return;
        }
    }

    memset(&rtp_a, 0, sizeof(rtp_a));
    memset(&rtp_b, 0, sizeof(rtp_b));

    if (cc_cfg_media_mode() == CC_MEDIA_MODE_RTPENGINE_UPDATE &&
        cached_a.valid && cached_a.port != 0 &&
        cached_b.valid && cached_b.port != 0)
    {
        rtp_a = cached_a;
        rtp_b = cached_b;
        PJ_LOG(3, (THIS_FILE,
                   "[B] using stashed phone RTP A=%s:%d B=%s:%d (rtpengine_update)",
                   rtp_a.ip, rtp_a.port, rtp_b.ip, rtp_b.port));
        goto arm_b_update;
    }

    {
        int ng = rtpengine_wait_ready(ev, s, "B");
        if (ng == -1)
            return;
        if (ng == 1)
            goto arm_b_update;
    }

    /* If re-INVITE still active or B RTP not ready, re-post after 50ms */
    if (ri_active || !cc_rtp_live_or_cached(call_b, &cached_b, &rtp_b, "B"))
    {
        if (ev->delay_ms >= 5000) {
            PJ_LOG(1, (THIS_FILE, "[B] UPDATE bypass: B RTP not ready after 5s, giving up"));
            return;
        }
        ev->delay_ms += 50;
        cc_worker_post_delayed(ev, 50);
        return;
    }

    PJ_LOG(3, (THIS_FILE, "[B] B RTP ready after %dms: %s:%d",
               ev->delay_ms, rtp_b.ip, rtp_b.port));

    /* Also wait for A RTP (typically instant) */
    if (!cc_rtp_live_or_cached(call_a, &cached_a, &rtp_a, "B")) {
        if (ev->delay_ms >= 5000) {
            PJ_LOG(1, (THIS_FILE, "[B] UPDATE bypass: A RTP not ready after 5s, giving up"));
            return;
        }
        ev->delay_ms += 50;
        cc_worker_post_delayed(ev, 50);
        return;
    }

    PJ_LOG(3, (THIS_FILE, "[B] A RTP ready: %s:%d", rtp_a.ip, rtp_a.port));

arm_b_update:
    CC_SESSION_LOCK(s);
    if (s->call_a == call_a && s->call_b == call_b && !s->torn_down) {
        if (rtp_a.port != 0)
            s->rtp_a = rtp_a;
        if (rtp_b.port != 0)
            s->rtp_b = rtp_b;
        s->update_b_pending = 1;
    }
    CC_SESSION_UNLOCK(s);
    PJ_LOG(3, (THIS_FILE, "[B] UPDATE rewrite armed"));

    pjsua_msg_data_init(&msg_data);
    PJ_LOG(3, (THIS_FILE, "[B] Sending SIP UPDATE"));
    status = pjsua_call_update(call_b, 0, &msg_data);

    CC_SESSION_LOCK(s);
    if (status == PJ_SUCCESS) {
        s->update_b_sent = 1;
        PJ_LOG(3, (THIS_FILE, "[B] SIP UPDATE sent"));
    } else {
        s->update_b_pending = 0;
        PJ_LOG(1, (THIS_FILE, "[B] SIP UPDATE failed: %d — retry path will handle", status));
    }
    CC_SESSION_UNLOCK(s);

    if (status == PJ_SUCCESS)
        cc_maybe_arm_update_ack_watchdog(s, call_a, call_b);
}

/* CC_EV_REINVITE_A_BYPASS — non-blocking A-leg re-INVITE with RTP poll re-post
 *
 * Mirrors ev_update_a_bypass exactly:
 *   - checks b_reinvite_active (SBC late-offer re-INVITE in progress)
 *   - checks B RTP ready (src_rtp_name valid)
 *   - checks A RTP ready
 *   - re-posts every 50ms if not ready (max 5s via ev->delay_ms)
 *   - arms reinvite_a_pending, stores rtp_a/rtp_b, calls pjsua_call_reinvite once
 */
static void ev_reinvite_a_bypass(cc_event_t *ev)
{
    cc_session_t  *s      = ev->session;
    pjsua_call_id  call_a = ev->call_a;
    pjsua_call_id  call_b = ev->call_b;
    cc_rtp_ep_t    rtp_a, rtp_b, cached_a, cached_b;
    int            ri_active, torn;
    pjsua_msg_data msg_data;
    pj_status_t    status;

    CC_SESSION_LOCK(s);
    ri_active = s->b_reinvite_active;
    torn = s->torn_down || s->call_a != call_a || s->call_b != call_b;
    cached_a = s->rtp_a;
    cached_b = s->rtp_b;
    if (!torn && (s->media_bypassed || s->update_a_acked ||
                  (s->a_leave_tx_armed && s->update_a_sent)))
    {
        CC_SESSION_UNLOCK(s);
        PJ_LOG(3, (THIS_FILE,
                   "[A] re-INVITE bypass skipped — leave already done/in-flight"));
        return;
    }
    CC_SESSION_UNLOCK(s);

    if (torn) return;

    /* Check B-leg CONFIRMED */
    {
        pjsua_call_info ci_b;
        if (pjsua_call_get_info(call_b, &ci_b) != PJ_SUCCESS ||
            ci_b.state != PJSIP_INV_STATE_CONFIRMED)
        {
            PJ_LOG(1, (THIS_FILE, "[A] re-INVITE skipped: B-leg not CONFIRMED"));
            return;
        }
    }

    memset(&rtp_a, 0, sizeof(rtp_a));
    memset(&rtp_b, 0, sizeof(rtp_b));

    /*
     * rtpengine_update: phone RTP was stashed while media was on RE —
     * PJSUA will not see live remote RTP. Prefer the stash (same as UPDATE).
     */
    if (cc_cfg_media_mode() == CC_MEDIA_MODE_RTPENGINE_UPDATE &&
        cached_b.valid && cached_b.port != 0)
    {
        rtp_b = cached_b;
        if (cached_a.valid && cached_a.port != 0)
            rtp_a = cached_a;
        PJ_LOG(3, (THIS_FILE,
                   "[A] re-INVITE using stashed B phone RTP %s:%d (rtpengine_update)",
                   rtp_b.ip, rtp_b.port));
        goto arm_a_reinvite;
    }

    {
        int ng = rtpengine_wait_ready(ev, s, "A-REINVITE");
        if (ng == -1)
            return;
        if (ng == 1)
            goto arm_a_reinvite;
    }

    /* If SBC re-INVITE active or B RTP not ready, re-post after 50ms */
    if (ri_active ||
        cc_get_call_remote_rtp(call_b, &rtp_b) != PJ_SUCCESS ||
        rtp_b.port == 0)
    {
        if (ev->delay_ms >= 5000) {
            PJ_LOG(1, (THIS_FILE, "[A] re-INVITE bypass: B RTP not ready after 5s, giving up"));
            return;
        }
        ev->delay_ms += 50;
        cc_worker_post_delayed(ev, 50);
        return;
    }

    PJ_LOG(3, (THIS_FILE, "[A] re-INVITE: B RTP ready after %dms: %s:%d",
               ev->delay_ms, rtp_b.ip, rtp_b.port));

    /* Also wait for A RTP */
    if (cc_get_call_remote_rtp(call_a, &rtp_a) != PJ_SUCCESS || rtp_a.port == 0) {
        if (ev->delay_ms >= 5000) {
            PJ_LOG(1, (THIS_FILE, "[A] re-INVITE bypass: A RTP not ready after 5s, giving up"));
            return;
        }
        ev->delay_ms += 50;
        cc_worker_post_delayed(ev, 50);
        return;
    }

arm_a_reinvite:
    CC_SESSION_LOCK(s);
    if (s->torn_down || s->call_a != call_a || s->call_b != call_b ||
        s->media_bypassed || s->update_a_acked)
    {
        CC_SESSION_UNLOCK(s);
        PJ_LOG(3, (THIS_FILE,
                   "[A] re-INVITE arm skipped — session left or leave complete"));
        return;
    }
    if (s->a_leave_tx_armed) {
        CC_SESSION_UNLOCK(s);
        PJ_LOG(3, (THIS_FILE,
                   "[A] re-INVITE arm skipped — A leave already armed/sent"));
        return;
    }
    s->a_leave_tx_armed = 1;
    if (rtp_a.port != 0)
        s->rtp_a = rtp_a;
    if (rtp_b.port != 0)
        s->rtp_b = rtp_b;
    s->reinvite_a_pending = 1;
    CC_SESSION_UNLOCK(s);

    PJ_LOG(3, (THIS_FILE, "[A] re-INVITE rewrite armed"));

    pjsua_msg_data_init(&msg_data);
    PJ_LOG(3, (THIS_FILE, "[A] Sending SIP re-INVITE"));
    status = pjsua_call_reinvite(call_a, 0, &msg_data);

    if (status != PJ_SUCCESS) {
        CC_SESSION_LOCK(s);
        s->reinvite_a_pending = 0;
        s->a_leave_tx_armed = 0;
        CC_SESSION_UNLOCK(s);
        PJ_LOG(1, (THIS_FILE, "[A] SIP re-INVITE failed: %d", status));
    } else {
        /* Track hairpin ack the same way as UPDATE (pending cleared at SDP create). */
        if (cc_cfg_media_uses_update()) {
            CC_SESSION_LOCK(s);
            s->update_a_sent = 1;
            CC_SESSION_UNLOCK(s);
        }
        PJ_LOG(3, (THIS_FILE, "[A] SIP re-INVITE sent"));
        cc_maybe_arm_update_ack_watchdog(s, call_a, call_b);
    }
}

/* CC_EV_REINVITE_B_BYPASS — non-blocking B-leg re-INVITE with RTP poll re-post */
static void ev_reinvite_b_bypass(cc_event_t *ev)
{
    cc_session_t  *s      = ev->session;
    pjsua_call_id  call_a = ev->call_a;
    pjsua_call_id  call_b = ev->call_b;
    cc_rtp_ep_t    rtp_a, rtp_b, cached_a, cached_b;
    int            ri_active, torn;
    pjsua_msg_data msg_data;
    pj_status_t    status;

    CC_SESSION_LOCK(s);
    ri_active = s->b_reinvite_active;
    torn = s->torn_down || s->call_a != call_a || s->call_b != call_b;
    cached_a = s->rtp_a;
    cached_b = s->rtp_b;
    CC_SESSION_UNLOCK(s);

    if (torn) return;

    /* Check B-leg CONFIRMED */
    {
        pjsua_call_info ci_b;
        if (pjsua_call_get_info(call_b, &ci_b) != PJ_SUCCESS ||
            ci_b.state != PJSIP_INV_STATE_CONFIRMED)
        {
            PJ_LOG(1, (THIS_FILE, "[B] re-INVITE skipped: B-leg not CONFIRMED"));
            return;
        }
    }

    memset(&rtp_a, 0, sizeof(rtp_a));
    memset(&rtp_b, 0, sizeof(rtp_b));

    if (cc_cfg_media_mode() == CC_MEDIA_MODE_RTPENGINE_UPDATE &&
        cached_a.valid && cached_a.port != 0 &&
        cached_b.valid && cached_b.port != 0)
    {
        rtp_a = cached_a;
        rtp_b = cached_b;
        PJ_LOG(3, (THIS_FILE,
                   "[B] re-INVITE using stashed phone RTP A=%s:%d B=%s:%d "
                   "(rtpengine_update)",
                   rtp_a.ip, rtp_a.port, rtp_b.ip, rtp_b.port));
        goto arm_b_reinvite;
    }

    {
        int ng = rtpengine_wait_ready(ev, s, "B-REINVITE");
        if (ng == -1)
            return;
        if (ng == 1)
            goto arm_b_reinvite;
    }

    /* If SBC re-INVITE active or B RTP not ready, re-post after 50ms */
    if (ri_active ||
        cc_get_call_remote_rtp(call_b, &rtp_b) != PJ_SUCCESS ||
        rtp_b.port == 0)
    {
        if (ev->delay_ms >= 5000) {
            PJ_LOG(1, (THIS_FILE, "[B] re-INVITE bypass: B RTP not ready after 5s, giving up"));
            return;
        }
        ev->delay_ms += 50;
        cc_worker_post_delayed(ev, 50);
        return;
    }

    PJ_LOG(3, (THIS_FILE, "[B] re-INVITE: B RTP ready after %dms: %s:%d",
               ev->delay_ms, rtp_b.ip, rtp_b.port));

    /* Also wait for A RTP */
    if (cc_get_call_remote_rtp(call_a, &rtp_a) != PJ_SUCCESS || rtp_a.port == 0) {
        if (ev->delay_ms >= 5000) {
            PJ_LOG(1, (THIS_FILE, "[B] re-INVITE bypass: A RTP not ready after 5s, giving up"));
            return;
        }
        ev->delay_ms += 50;
        cc_worker_post_delayed(ev, 50);
        return;
    }

    PJ_LOG(3, (THIS_FILE, "[B] re-INVITE: A RTP ready: %s:%d", rtp_a.ip, rtp_a.port));

arm_b_reinvite:
    CC_SESSION_LOCK(s);
    if (s->call_a == call_a && s->call_b == call_b && !s->torn_down) {
        if (rtp_a.port != 0)
            s->rtp_a = rtp_a;
        if (rtp_b.port != 0)
            s->rtp_b = rtp_b;
        s->reinvite_b_pending = 1;
    }
    CC_SESSION_UNLOCK(s);

    PJ_LOG(3, (THIS_FILE, "[B] re-INVITE rewrite armed"));

    pjsua_msg_data_init(&msg_data);
    PJ_LOG(3, (THIS_FILE, "[B] Sending SIP re-INVITE"));
    status = pjsua_call_reinvite(call_b, 0, &msg_data);

    if (status != PJ_SUCCESS) {
        CC_SESSION_LOCK(s);
        s->reinvite_b_pending = 0;
        CC_SESSION_UNLOCK(s);
        PJ_LOG(1, (THIS_FILE, "[B] SIP re-INVITE failed: %d", status));
    } else {
        if (cc_cfg_media_uses_update()) {
            CC_SESSION_LOCK(s);
            s->update_b_sent = 1;
            CC_SESSION_UNLOCK(s);
        }
        PJ_LOG(3, (THIS_FILE, "[B] SIP re-INVITE sent"));
        cc_maybe_arm_update_ack_watchdog(s, call_a, call_b);
    }
}

/* CC_EV_HOLD_PROPAGATE_B — Mode 2 (REQ-11..REQ-15)
 *
 * A put the call on hold (sendonly re-INVITE). PJSUA already answered A
 * locally with recvonly. This worker propagates the hold to B:
 *   1. Send UPDATE sendonly to B (fallback: re-INVITE if !b_update_allowed)
 *   2. Poll hold_update_b_acked up to 5s (set by cc_on_call_media_state
 *      when B's media state fires after the UPDATE 200 OK)
 *   3. On success: play MOH to A (A hears audio while B is on hold)
 *   4. On failure (REQ-15): log and play MOH anyway — call stays up
 *
 * REQ-20: hold_propagate_pending guards against overlapping hold UPDATEs.
 */
static void ev_hold_propagate_b(cc_event_t *ev)
{
    cc_session_t  *s      = ev->session;
    pjsua_call_id  call_a = ev->call_a;
    pjsua_call_id  call_b = ev->call_b;
    int            torn, b_update_ok;
    pjsua_msg_data msg_data;
    pj_status_t    status;

    CC_SESSION_LOCK(s);
    torn        = s->torn_down || s->call_a != call_a || s->call_b != call_b;
    b_update_ok = s->b_update_allowed;
    /* Reset ack flag for this new hold transaction */
    s->hold_update_b_sent  = 0;
    s->hold_update_b_acked = 0;
    CC_SESSION_UNLOCK(s);

    if (torn) {
        CC_SESSION_LOCK(s);
        s->hold_propagate_pending = 0;
        CC_SESSION_UNLOCK(s);
        return;
    }

    PJ_LOG(3, (THIS_FILE, "[HOLD/M2] propagating sendonly to B via %s",
               b_update_ok ? "UPDATE" : "re-INVITE"));

    /* Arm SDP rewrite before pjsua_call_update/reinvite: cc_on_call_sdp_created
     * runs synchronously inside that call and must see hold_sdp_b_pending set. */
    CC_SESSION_LOCK(s);
    s->resume_sdp_b_pending = 0;
    s->update_b_pending = 0;
    s->reinvite_b_pending = 0;
    if (rewrite_ep_ready(s, 0) && !s->torn_down && s->call_b == call_b)
        s->hold_sdp_b_pending = 1;
    else {
        s->hold_sdp_b_pending = 0;
        PJ_LOG(1, (THIS_FILE,
                   "[HOLD/M2] hold SDP rewrite not armed (rtp_a=%s:%d) — "
                   "UPDATE would advertise B2BUA local IP",
                   s->rtp_a.ip, s->rtp_a.port));
    }
    CC_SESSION_UNLOCK(s);

    pjsua_msg_data_init(&msg_data);
    if (b_update_ok)
        status = pjsua_call_update(call_b, 0, &msg_data);
    else
        status = pjsua_call_reinvite(call_b, 0, &msg_data);

    if (status != PJ_SUCCESS) {
        CC_SESSION_LOCK(s);
        s->hold_sdp_b_pending = 0;
        CC_SESSION_UNLOCK(s);
    }

    if (status != PJ_SUCCESS) {
        PJ_LOG(1, (THIS_FILE, "[HOLD/M2] hold %s to B failed: %d — playing MOH anyway",
                   b_update_ok ? "UPDATE" : "re-INVITE", status));
        goto hold_play_moh;
    }

    CC_SESSION_LOCK(s);
    s->hold_update_b_sent = 1;
    CC_SESSION_UNLOCK(s);

    /* Poll for B's 200 OK (hold_update_b_acked set by cc_on_call_media_state) */
    {
        int waited = 0, acked = 0;
        while (waited < 5000) {
            cc_sleep_ms(100);
            waited += 100;
            CC_SESSION_LOCK(s);
            acked = s->hold_update_b_acked;
            torn  = s->torn_down || s->call_b != call_b;
            CC_SESSION_UNLOCK(s);
            if (acked || torn) break;
        }
        if (!acked)
            PJ_LOG(2, (THIS_FILE, "[HOLD/M2] B hold UPDATE 200 OK not received in 5s — continuing"));
        else
            PJ_LOG(3, (THIS_FILE, "[HOLD/M2] B confirmed hold UPDATE"));
    }

hold_play_moh:
    /* MOH policy (REQ-5):
     * If CC_HOLD_MOH_SOURCE=b2bua (default when SBC does not inject MOH):
     *   re-enter RTP path and play WAV toward A.
     * If CC_HOLD_MOH_SOURCE=sbc or CC_HOLD_MOH_SOURCE=none:
     *   do nothing — SBC injects MOH or A's handset plays local hold tone.
     * In Mode 2 the B2BUA is a signalling relay; MOH from B2BUA is only
     * needed when the SBC has no MOH capability. */
    {
        const char *moh_src = getenv("CC_HOLD_MOH_SOURCE");
        int b2bua_moh = (!moh_src || moh_src[0] == '\0' ||
                         strcasecmp(moh_src, "b2bua") == 0);
        if (b2bua_moh && !torn && cc_session_call_is_current(s, call_a, 1)) {
            pjsua_player_id moh_pid = PJSUA_INVALID_ID;
            /* Undo the TX pause set by cc_silence_call() at bypass time —
             * otherwise the stream is still paused and this WAV would
             * never actually reach the wire even though conf_connect
             * succeeds. Only call_a needs TX back (it's the leg carrying
             * MOH); call_b stays paused so no stray B2BUA-origin RTP goes
             * toward B's real address while B is signaled sendonly. */
            cc_resume_call_tx(call_a);
            cc_bridge_calls(call_a, call_b);
            moh_pid = cc_start_wav(call_a, cc_prompt_get_path(CC_PROMPT_MOH), PJ_TRUE);
            CC_SESSION_LOCK(s);
            if (moh_pid != PJSUA_INVALID_ID &&
                s->hold_player_a == PJSUA_INVALID_ID &&
                !s->torn_down)
            {
                s->hold_player_a = moh_pid;
            } else if (moh_pid != PJSUA_INVALID_ID) {
                CC_SESSION_UNLOCK(s);
                cc_stop_wav(moh_pid, PJSUA_INVALID_ID);
                goto hold_done;
            }
            CC_SESSION_UNLOCK(s);
            PJ_LOG(3, (THIS_FILE, "[HOLD/M2] MOH source=b2bua: playing WAV to A"));
        } else if (!b2bua_moh) {
            PJ_LOG(3, (THIS_FILE, "[HOLD/M2] MOH source=%s: no B2BUA MOH injection",
                       moh_src));
        }
    }
hold_done:
    CC_SESSION_LOCK(s);
    s->hold_propagate_pending = 0;
    CC_SESSION_UNLOCK(s);
}

/* CC_EV_RESUME_PROPAGATE_B — Mode 2 (REQ-17..REQ-20)
 *
 * A resumed (sendrecv re-INVITE). PJSUA already answered A locally.
 * This worker propagates the resume to B:
 *   1. Stop MOH on A
 *   2. Send UPDATE sendrecv to B (fallback: re-INVITE)
 *   3. Poll for B's 200 OK up to 5s
 *   4. Reset hold state and re-run bypass UPDATEs to restore direct RTP
 *
 * REQ-20: resume_propagate_pending guards against overlapping transactions.
 */
static void ev_resume_propagate_b(cc_event_t *ev)
{
    cc_session_t  *s      = ev->session;
    pjsua_call_id  call_a = ev->call_a;
    pjsua_call_id  call_b = ev->call_b;
    int            torn, b_update_ok;
    pjsua_player_id moh_pid = PJSUA_INVALID_ID;
    pjsua_msg_data  msg_data;
    pj_status_t     status;

    CC_SESSION_LOCK(s);
    torn        = s->torn_down || s->call_a != call_a || s->call_b != call_b;
    b_update_ok = s->b_update_allowed;
    if (s->hold_player_a != PJSUA_INVALID_ID) {
        moh_pid = s->hold_player_a;
        s->hold_player_a = PJSUA_INVALID_ID;
    }
    CC_SESSION_UNLOCK(s);

    /* Stop MOH on A immediately */
    if (moh_pid != PJSUA_INVALID_ID)
        cc_stop_wav(moh_pid, PJSUA_INVALID_ID);

    if (torn) {
        CC_SESSION_LOCK(s);
        s->resume_propagate_pending = 0;
        CC_SESSION_UNLOCK(s);
        return;
    }

    PJ_LOG(3, (THIS_FILE, "[HOLD/M2] propagating sendrecv resume to B via %s",
               b_update_ok ? "UPDATE" : "re-INVITE"));

    /* Arm before pjsua_call_update/reinvite — sdp_created is synchronous. */
    CC_SESSION_LOCK(s);
    s->hold_sdp_b_pending = 0;
    s->hold_sdp_direction = 0;
    s->update_b_pending = 0;
    s->reinvite_b_pending = 0;
    if (rewrite_ep_ready(s, 0) && !s->torn_down && s->call_b == call_b)
        s->resume_sdp_b_pending = 1;
    else {
        s->resume_sdp_b_pending = 0;
        PJ_LOG(1, (THIS_FILE,
                   "[HOLD/M2] resume SDP rewrite not armed (rtp_a=%s:%d)",
                   s->rtp_a.ip, s->rtp_a.port));
    }
    CC_SESSION_UNLOCK(s);

    pjsua_msg_data_init(&msg_data);
    if (b_update_ok)
        status = pjsua_call_update(call_b, 0, &msg_data);
    else
        status = pjsua_call_reinvite(call_b, 0, &msg_data);

    if (status != PJ_SUCCESS) {
        CC_SESSION_LOCK(s);
        s->resume_sdp_b_pending = 0;
        CC_SESSION_UNLOCK(s);
        PJ_LOG(1, (THIS_FILE, "[HOLD/M2] resume %s to B failed: %d — attempting bypass anyway",
                   b_update_ok ? "UPDATE" : "re-INVITE", status));
        goto resume_bypass;
    }

    /* Poll for B's media state to return ACTIVE (resume confirmed) */
    {
        int waited = 0, active = 0;
        while (waited < 5000) {
            cc_sleep_ms(100);
            waited += 100;
            CC_SESSION_LOCK(s);
            torn = s->torn_down || s->call_b != call_b;
            CC_SESSION_UNLOCK(s);
            if (torn) goto resume_done;
            pjsua_call_info ci_b;
            if (pjsua_call_get_info(call_b, &ci_b) == PJ_SUCCESS &&
                ci_b.media_cnt > 0 &&
                ci_b.media[0].status == PJSUA_CALL_MEDIA_ACTIVE)
            {
                active = 1;
                break;
            }
        }
        if (!active)
            PJ_LOG(2, (THIS_FILE, "[HOLD/M2] B resume not confirmed in 5s — continuing"));
        else
            PJ_LOG(3, (THIS_FILE, "[HOLD/M2] B confirmed resume"));
    }

resume_bypass:
    /* Reset bypass flags and re-run bypass UPDATEs to restore direct RTP */
    CC_SESSION_LOCK(s);
    torn = s->torn_down || s->call_a != call_a || s->call_b != call_b;
    if (!torn) {
        s->hold_update_b_sent    = 0;
        s->hold_update_b_acked   = 0;
        s->media_bypassed        = 0;
        s->update_a_sent         = 0;
        s->update_b_sent         = 0;
        s->update_a_acked        = 0;
        s->update_b_acked        = 0;
        s->update_b_retry_pending  = 0;
        s->update_a_retry_pending  = 0;
        s->update_ack_watchdog_started = 0;
        s->a_hairpin_started     = 0;
        s->a_leave_tx_armed      = 0;
        s->b_reinvite_active     = 0;
    }
    CC_SESSION_UNLOCK(s);

    if (!torn) {
        PJ_LOG(3, (THIS_FILE, "[HOLD/M2] resume: re-running bypass UPDATEs"));
        leg_a_send_update_bypass(call_a, s);
        leg_b_send_update_bypass(call_b, s);
    }

resume_done:
    CC_SESSION_LOCK(s);
    s->resume_propagate_pending = 0;
    CC_SESSION_UNLOCK(s);
}

/* CC_EV_HOLD_PROPAGATE_A — mirror of ev_hold_propagate_b (A<->B swapped)
 *
 * B put the call on hold (sendonly re-INVITE). PJSUA already answered B
 * locally. This worker propagates the hold to A:
 *   1. Send UPDATE sendonly to A (fallback: re-INVITE if !a_update_allowed)
 *   2. Poll hold_update_a_acked up to 5s (set by cc_on_call_media_state
 *      when A's media state fires after the UPDATE 200 OK)
 *   3. On success: play MOH to B (B hears audio while A is on hold) —
 *      matches the target convention ev_hold_propagate_b already uses
 *      (MOH goes to the leg that is NOT being re-signaled).
 *   4. On failure: log and play MOH anyway — call stays up
 *
 * hold_propagate_a_pending guards against overlapping hold UPDATEs.
 *
 * IMPORTANT (stray RTP): only call_b's TX is resumed here (cc_resume_call_tx)
 * before re-entering the conf bridge for MOH. call_a's B2BUA-side stream
 * stays paused throughout — A's SBC is expecting direct bypass RTP from B's
 * real address, and resuming call_a's TX too would put a second,
 * B2BUA-origin RTP stream on the wire toward A. That duplicate-source
 * scenario is exactly the "stray RTP after UPDATE" issue seen in the pcap.
 */
static void ev_hold_propagate_a(cc_event_t *ev)
{
    cc_session_t  *s      = ev->session;
    pjsua_call_id  call_a = ev->call_a;
    pjsua_call_id  call_b = ev->call_b;
    int            torn, a_update_ok;
    pjsua_msg_data msg_data;
    pj_status_t    status;

    CC_SESSION_LOCK(s);
    torn        = s->torn_down || s->call_a != call_a || s->call_b != call_b;
    a_update_ok = s->a_update_allowed;
    /* Reset ack flag for this new hold transaction */
    s->hold_update_a_sent  = 0;
    s->hold_update_a_acked = 0;
    CC_SESSION_UNLOCK(s);

    if (torn) {
        CC_SESSION_LOCK(s);
        s->hold_propagate_a_pending = 0;
        CC_SESSION_UNLOCK(s);
        return;
    }

    PJ_LOG(3, (THIS_FILE, "[HOLD/M2] propagating sendonly to A via %s",
               a_update_ok ? "UPDATE" : "re-INVITE"));

    /* Arm SDP rewrite before pjsua_call_update/reinvite: cc_on_call_sdp_created
     * runs synchronously inside that call and must see hold_sdp_a_pending set. */
    CC_SESSION_LOCK(s);
    s->resume_sdp_a_pending = 0;
    s->update_a_pending = 0;
    s->reinvite_a_pending = 0;
    if (rewrite_ep_ready(s, 1) && !s->torn_down && s->call_a == call_a)
        s->hold_sdp_a_pending = 1;
    else {
        s->hold_sdp_a_pending = 0;
        PJ_LOG(1, (THIS_FILE,
                   "[HOLD/M2] hold SDP rewrite not armed (rtp_b=%s:%d) — "
                   "UPDATE would advertise B2BUA local IP",
                   s->rtp_b.ip, s->rtp_b.port));
    }
    CC_SESSION_UNLOCK(s);

    pjsua_msg_data_init(&msg_data);
    if (a_update_ok)
        status = pjsua_call_update(call_a, 0, &msg_data);
    else
        status = pjsua_call_reinvite(call_a, 0, &msg_data);

    if (status != PJ_SUCCESS) {
        CC_SESSION_LOCK(s);
        s->hold_sdp_a_pending = 0;
        CC_SESSION_UNLOCK(s);
    }

    if (status != PJ_SUCCESS) {
        PJ_LOG(1, (THIS_FILE, "[HOLD/M2] hold %s to A failed: %d — playing MOH anyway",
                   a_update_ok ? "UPDATE" : "re-INVITE", status));
        goto hold_play_moh_b;
    }

    CC_SESSION_LOCK(s);
    s->hold_update_a_sent = 1;
    CC_SESSION_UNLOCK(s);

    /* Poll for A's 200 OK (hold_update_a_acked set by cc_on_call_media_state) */
    {
        int waited = 0, acked = 0;
        while (waited < 5000) {
            cc_sleep_ms(100);
            waited += 100;
            CC_SESSION_LOCK(s);
            acked = s->hold_update_a_acked;
            torn  = s->torn_down || s->call_a != call_a;
            CC_SESSION_UNLOCK(s);
            if (acked || torn) break;
        }
        if (!acked)
            PJ_LOG(2, (THIS_FILE, "[HOLD/M2] A hold UPDATE 200 OK not received in 5s — continuing"));
        else
            PJ_LOG(3, (THIS_FILE, "[HOLD/M2] A confirmed hold UPDATE"));
    }

hold_play_moh_b:
    /* MOH policy — same CC_HOLD_MOH_SOURCE env var as ev_hold_propagate_b. */
    {
        const char *moh_src = getenv("CC_HOLD_MOH_SOURCE");
        int b2bua_moh = (!moh_src || moh_src[0] == '\0' ||
                         strcasecmp(moh_src, "b2bua") == 0);
        if (b2bua_moh && !torn && cc_session_call_is_current(s, call_b, 0)) {
            pjsua_player_id moh_pid = PJSUA_INVALID_ID;
            /* Resume only call_b's TX — call_a stays paused (see header
             * comment: no stray B2BUA-origin RTP toward A). */
            cc_resume_call_tx(call_b);
            cc_bridge_calls(call_a, call_b);
            moh_pid = cc_start_wav(call_b, cc_prompt_get_path(CC_PROMPT_MOH), PJ_TRUE);
            CC_SESSION_LOCK(s);
            if (moh_pid != PJSUA_INVALID_ID &&
                s->hold_player_b == PJSUA_INVALID_ID &&
                !s->torn_down)
            {
                s->hold_player_b = moh_pid;
            } else if (moh_pid != PJSUA_INVALID_ID) {
                CC_SESSION_UNLOCK(s);
                cc_stop_wav(moh_pid, PJSUA_INVALID_ID);
                goto hold_a_done;
            }
            CC_SESSION_UNLOCK(s);
            PJ_LOG(3, (THIS_FILE, "[HOLD/M2] MOH source=b2bua: playing WAV to B"));
        } else if (!b2bua_moh) {
            PJ_LOG(3, (THIS_FILE, "[HOLD/M2] MOH source=%s: no B2BUA MOH injection",
                       moh_src));
        }
    }
hold_a_done:
    CC_SESSION_LOCK(s);
    s->hold_propagate_a_pending = 0;
    CC_SESSION_UNLOCK(s);
}

/* CC_EV_RESUME_PROPAGATE_A — mirror of ev_resume_propagate_b (A<->B swapped)
 *
 * B resumed (sendrecv re-INVITE). PJSUA already answered B locally.
 * This worker propagates the resume to A:
 *   1. Stop MOH on B
 *   2. Send UPDATE sendrecv to A (fallback: re-INVITE)
 *   3. Poll for A's 200 OK up to 5s
 *   4. Reset hold state and re-run bypass UPDATEs to restore direct RTP —
 *      this also re-silences (pauses TX on) both legs via the normal
 *      do_silence path once both bypass UPDATEs are re-acked, so no extra
 *      cc_silence_call() call is needed here.
 *
 * resume_propagate_a_pending guards against overlapping transactions.
 */
static void ev_resume_propagate_a(cc_event_t *ev)
{
    cc_session_t  *s      = ev->session;
    pjsua_call_id  call_a = ev->call_a;
    pjsua_call_id  call_b = ev->call_b;
    int            torn, a_update_ok;
    pjsua_player_id moh_pid = PJSUA_INVALID_ID;
    pjsua_msg_data  msg_data;
    pj_status_t     status;

    CC_SESSION_LOCK(s);
    torn        = s->torn_down || s->call_a != call_a || s->call_b != call_b;
    a_update_ok = s->a_update_allowed;
    if (s->hold_player_b != PJSUA_INVALID_ID) {
        moh_pid = s->hold_player_b;
        s->hold_player_b = PJSUA_INVALID_ID;
    }
    CC_SESSION_UNLOCK(s);

    /* Stop MOH on B immediately */
    if (moh_pid != PJSUA_INVALID_ID)
        cc_stop_wav(moh_pid, PJSUA_INVALID_ID);

    if (torn) {
        CC_SESSION_LOCK(s);
        s->resume_propagate_a_pending = 0;
        CC_SESSION_UNLOCK(s);
        return;
    }

    PJ_LOG(3, (THIS_FILE, "[HOLD/M2] propagating sendrecv resume to A via %s",
               a_update_ok ? "UPDATE" : "re-INVITE"));

    /* Arm before pjsua_call_update/reinvite — sdp_created is synchronous. */
    CC_SESSION_LOCK(s);
    s->hold_sdp_a_pending = 0;
    s->hold_sdp_direction = 0;
    s->update_a_pending = 0;
    s->reinvite_a_pending = 0;
    if (rewrite_ep_ready(s, 1) && !s->torn_down && s->call_a == call_a)
        s->resume_sdp_a_pending = 1;
    else {
        s->resume_sdp_a_pending = 0;
        PJ_LOG(1, (THIS_FILE,
                   "[HOLD/M2] resume SDP rewrite not armed (rtp_b=%s:%d)",
                   s->rtp_b.ip, s->rtp_b.port));
    }
    CC_SESSION_UNLOCK(s);

    pjsua_msg_data_init(&msg_data);
    if (a_update_ok)
        status = pjsua_call_update(call_a, 0, &msg_data);
    else
        status = pjsua_call_reinvite(call_a, 0, &msg_data);

    if (status != PJ_SUCCESS) {
        CC_SESSION_LOCK(s);
        s->resume_sdp_a_pending = 0;
        CC_SESSION_UNLOCK(s);
        PJ_LOG(1, (THIS_FILE, "[HOLD/M2] resume %s to A failed: %d — attempting bypass anyway",
                   a_update_ok ? "UPDATE" : "re-INVITE", status));
        goto resume_bypass_a;
    }

    /* Poll for A's media state to return ACTIVE (resume confirmed) */
    {
        int waited = 0, active = 0;
        while (waited < 5000) {
            cc_sleep_ms(100);
            waited += 100;
            CC_SESSION_LOCK(s);
            torn = s->torn_down || s->call_a != call_a;
            CC_SESSION_UNLOCK(s);
            if (torn) goto resume_a_done;
            pjsua_call_info ci_a;
            if (pjsua_call_get_info(call_a, &ci_a) == PJ_SUCCESS &&
                ci_a.media_cnt > 0 &&
                ci_a.media[0].status == PJSUA_CALL_MEDIA_ACTIVE)
            {
                active = 1;
                break;
            }
        }
        if (!active)
            PJ_LOG(2, (THIS_FILE, "[HOLD/M2] A resume not confirmed in 5s — continuing"));
        else
            PJ_LOG(3, (THIS_FILE, "[HOLD/M2] A confirmed resume"));
    }

resume_bypass_a:
    /* Reset bypass flags and re-run bypass UPDATEs to restore direct RTP */
    CC_SESSION_LOCK(s);
    torn = s->torn_down || s->call_a != call_a || s->call_b != call_b;
    if (!torn) {
        s->hold_update_a_sent    = 0;
        s->hold_update_a_acked   = 0;
        s->media_bypassed        = 0;
        s->update_a_sent         = 0;
        s->update_b_sent         = 0;
        s->update_a_acked        = 0;
        s->update_b_acked        = 0;
        s->update_b_retry_pending  = 0;
        s->update_a_retry_pending  = 0;
        s->update_ack_watchdog_started = 0;
        s->a_hairpin_started     = 0;
        s->a_leave_tx_armed      = 0;
        s->b_reinvite_active     = 0;
    }
    CC_SESSION_UNLOCK(s);

    if (!torn) {
        PJ_LOG(3, (THIS_FILE, "[HOLD/M2] resume: re-running bypass UPDATEs"));
        leg_a_send_update_bypass(call_a, s);
        leg_b_send_update_bypass(call_b, s);
    }

resume_a_done:
    CC_SESSION_LOCK(s);
    s->resume_propagate_a_pending = 0;
    CC_SESSION_UNLOCK(s);
}

/* CC_EV_UPDATE_A_RETRY — was update_a_retry_thread */
static void ev_update_a_retry(cc_event_t *ev)
{
    cc_session_t  *s      = ev->session;
    pjsua_call_id  call_a = ev->call_a;
    int skip;

    if (cc_cfg_media_stays_on_rtpengine()) {
        CC_SESSION_LOCK(s);
        s->update_a_retry_pending = 0;
        CC_SESSION_UNLOCK(s);
        return;
    }

    /* Delay is applied via cc_worker_post_delayed(3000) at spawn — no sleep. */

    CC_SESSION_LOCK(s);
    skip = s->torn_down || s->media_bypassed ||
           s->update_a_acked || s->call_a != call_a;
    s->update_a_retry_pending = 0;
    CC_SESSION_UNLOCK(s);

    if (!skip) {
        PJ_LOG(3, (THIS_FILE, "[WORKER] retrying A-leg UPDATE after 491"));
        CC_SESSION_LOCK(s);
        s->update_a_sent = 0;
        s->a_leave_tx_armed = 0; /* allow one more send */
        CC_SESSION_UNLOCK(s);
        leg_a_send_update_bypass(call_a, s);
    }

}

/* CC_EV_UPDATE_B_RETRY — was update_b_retry_thread */
static void ev_update_b_retry(cc_event_t *ev)
{
    cc_session_t  *s      = ev->session;
    pjsua_call_id  call_b = ev->call_b;
    int skip;

    if (cc_cfg_media_stays_on_rtpengine()) {
        CC_SESSION_LOCK(s);
        s->update_b_retry_pending = 0;
        CC_SESSION_UNLOCK(s);
        return;
    }

    CC_SESSION_LOCK(s);
    skip = s->torn_down || s->media_bypassed ||
           s->update_b_acked || s->call_b != call_b;
    s->update_b_retry_pending = 0;
    CC_SESSION_UNLOCK(s);

    if (!skip) {
        PJ_LOG(3, (THIS_FILE, "[WORKER] retrying B-leg UPDATE after 491"));
        leg_b_send_update_bypass(call_b, s);
    }

}

/* CC_EV_UPDATE_ACK_WATCHDOG — one-shot delayed timeout (no worker sleep).
 * Armed with post_delayed(CC_UPDATE_ACK_TIMEOUT_MS). Early success clears
 * update_ack_watchdog_started elsewhere; this fire is a no-op if already bypassed.
 *
 * CC_RTPENGINE_UPDATE_TIMEOUT_DELETE (update + rtpengine_update):
 *   0 (default): rtpengine_update — 0 acks stay on RE; partial ack → drop
 *                call (stops peer voice after one-sided leave); update —
 *                local conf bridge fallback
 *   1: hairpin not successful → delete RE (if any) and drop the call
 *      (whitelist and non-whitelist alike)
 */

static void ev_update_ack_watchdog(cc_event_t *ev)
{
    cc_session_t  *s      = ev->session;
    pjsua_call_id  call_a = ev->call_a;
    pjsua_call_id  call_b = ev->call_b;
    int need_bridge = 0;
    int need_re_delete = 0;
    int need_drop = 0;
    int a_acked = 0, b_acked = 0;
    int uses_hairpin = cc_cfg_media_uses_update();
    int re_update = (cc_cfg_media_mode() == CC_MEDIA_MODE_RTPENGINE_UPDATE);
    int aggressive = uses_hairpin && cc_cfg_rtpengine_update_timeout_delete();

    CC_SESSION_LOCK(s);
    if (!s->media_bypassed && !s->torn_down && s->accepted &&
        s->call_a == call_a && s->call_b == call_b)
    {
        a_acked = s->update_a_acked;
        b_acked = s->update_b_acked;
        s->update_a_sent = s->update_b_sent = 0;
        s->update_a_acked = s->update_b_acked = 0;
        s->update_a_pending = s->update_b_pending = 0;
        s->update_a_retry_pending = s->update_b_retry_pending = 0;
        s->reinvite_a_pending = s->reinvite_b_pending = 0;

        if (aggressive) {
            need_drop = 1;
            if (re_update)
                need_re_delete = !s->rtpengine_deleted;
            snprintf(s->final_status, sizeof(s->final_status), "FAILED");
            snprintf(s->final_reason, sizeof(s->final_reason),
                     "MEDIA_BYPASS_FAILED");
            s->torn_down = 1;
            PJ_LOG(2, (THIS_FILE,
                       "[UPDATE-WD] timeout %dms %s TIMEOUT_DELETE=1 — "
                       "hairpin failed (acks a=%d b=%d); dropping call%s",
                       CC_UPDATE_ACK_TIMEOUT_MS,
                       cc_cfg_media_mode_name(),
                       a_acked, b_acked,
                       need_re_delete ? " + deleting RE" : ""));
        } else if (re_update) {
            if (a_acked && b_acked) {
                /* Should have bypassed already — treat as no-op. */
                PJ_LOG(3, (THIS_FILE,
                           "[UPDATE-WD] timeout %dms rtpengine_update "
                           "both acked but not bypassed — deleting RE",
                           CC_UPDATE_ACK_TIMEOUT_MS));
                need_re_delete = !s->rtpengine_deleted;
            } else if (a_acked || b_acked) {
                /*
                 * Partial leave (e.g. B re-INVITE 200, A GRUU 478): peer RTP
                 * already flows. Drop — do not only delete RE and leave voice.
                 */
                need_drop = 1;
                need_re_delete = !s->rtpengine_deleted;
                snprintf(s->final_status, sizeof(s->final_status), "FAILED");
                snprintf(s->final_reason, sizeof(s->final_reason),
                         "MEDIA_BYPASS_FAILED");
                s->torn_down = 1;
                PJ_LOG(2, (THIS_FILE,
                           "[UPDATE-WD] timeout %dms rtpengine_update "
                           "partial ack a=%d b=%d — dropping call (stop peer voice)",
                           CC_UPDATE_ACK_TIMEOUT_MS, a_acked, b_acked));
            } else {
                PJ_LOG(3, (THIS_FILE,
                           "[UPDATE-WD] timeout %dms rtpengine_update "
                           "0 acks — staying on RTPengine (no bridge, no delete)",
                           CC_UPDATE_ACK_TIMEOUT_MS));
            }
        } else {
            need_bridge = 1;
            PJ_LOG(3, (THIS_FILE,
                       "[UPDATE-WD] timeout %dms — fallback to local bridge",
                       CC_UPDATE_ACK_TIMEOUT_MS));
        }
    }
    s->update_ack_watchdog_started = 0;
    CC_SESSION_UNLOCK(s);

    if (need_re_delete) {
        /* delete alone is enough; stop/query after TIMEOUT races cause
         * Unknown call-ID floods when another path already tore RE down. */
        cc_rtpengine_delete(s);
    }
    if (need_drop) {
        if (cc_session_call_is_current(s, call_a, 1) ||
            pjsua_call_is_active(call_a) == PJ_TRUE)
            cc_safe_hangup(call_a, PJSIP_SC_INTERNAL_SERVER_ERROR);
        if (cc_session_call_is_current(s, call_b, 0) ||
            pjsua_call_is_active(call_b) == PJ_TRUE)
            cc_safe_hangup(call_b, PJSIP_SC_INTERNAL_SERVER_ERROR);
        cc_session_mark_end(s, "FAILED", "MEDIA_BYPASS_FAILED");
    } else if (need_re_delete) {
        cc_silence_call(call_a);
        cc_silence_call(call_b);
    }
    if (need_bridge)
        cc_bridge_calls(call_a, call_b);
}

/* CC_EV_BYPASS_RTP_WATCHDOG — non-blocking RTP poll via post_delayed re-post */
#define CC_BYPASS_RTP_WATCHDOG_MS  2500
#define CC_BYPASS_RTP_POLL_MS        50

static void ev_bypass_rtp_watchdog(cc_event_t *ev)
{
    cc_session_t  *s      = ev->session;
    pjsua_call_id  call_a = ev->call_a;
    pjsua_call_id  call_b = ev->call_b;
    int torn;
    unsigned long pkt_a_start = 0, pkt_b_start = 0;

    CC_SESSION_LOCK(s);
    torn = s->torn_down || s->call_a != call_a || s->call_b != call_b;
    CC_SESSION_UNLOCK(s);
    if (torn)
        goto rtp_wd_done;

    {
        pjsua_stream_stat sa, sb;
        if (pjsua_call_get_stream_stat(call_a, 0, &sa) == PJ_SUCCESS &&
            pjsua_call_get_stream_stat(call_b, 0, &sb) == PJ_SUCCESS)
        {
            /* delay_ms encodes elapsed; sip_code encodes whether we snapped */
            if (ev->sip_code == 0) {
                ev->sip_code = 1;
                /* stash start counts in prompt_ms / timeout_sec (unused here) */
                ev->prompt_ms = (int)sa.rtcp.rx.pkt;
                ev->timeout_sec = (int)sb.rtcp.rx.pkt;
            } else {
                pkt_a_start = (unsigned long)ev->prompt_ms;
                pkt_b_start = (unsigned long)ev->timeout_sec;
                if (sa.rtcp.rx.pkt > pkt_a_start + 2 &&
                    sb.rtcp.rx.pkt > pkt_b_start + 2)
                {
                    PJ_LOG(3, (THIS_FILE, "[WORKER] bypass RTP flowing — OK"));
                    goto rtp_wd_done;
                }
            }
        }
    }

    if (ev->delay_ms >= CC_BYPASS_RTP_WATCHDOG_MS) {
        int do_fallback = 0;
        int skip_clear = 0;
        CC_SESSION_LOCK(s);
        /*
         * Leave hairpin success must keep media_bypassed. Clearing it here
         * re-arms UPDATE-WD failure semantics (TIMEOUT_DELETE drop). Peer RTP
         * never increments PJSUA rtcp.rx after silence + phone hairpin.
         */
        if (!s->torn_down && s->accepted && s->media_bypassed &&
            s->call_a == call_a && s->call_b == call_b)
        {
            if (cc_cfg_media_uses_update()) {
                skip_clear = 1;
            } else {
                s->media_bypassed = s->update_a_sent = s->update_b_sent = 0;
                s->update_a_acked = s->update_b_acked = 0;
                do_fallback = 1;
            }
        }
        CC_SESSION_UNLOCK(s);
        if (skip_clear) {
            PJ_LOG(3, (THIS_FILE,
                       "[WORKER] bypass RTP watchdog: no local PJSUA RTP after "
                       "%dms — expected after leave hairpin; keeping bypass "
                       "(no bridge, no UPDATE-WD clear)",
                       CC_BYPASS_RTP_WATCHDOG_MS));
        } else if (do_fallback) {
            PJ_LOG(2, (THIS_FILE,
                       "[WORKER] no direct RTP after %dms — fallback to bridge",
                       CC_BYPASS_RTP_WATCHDOG_MS));
            cc_bridge_calls(call_a, call_b);
        }
        goto rtp_wd_done;
    }

    ev->delay_ms += CC_BYPASS_RTP_POLL_MS;
    if (cc_worker_post_delayed(ev, CC_BYPASS_RTP_POLL_MS) != 0) {
        PJ_LOG(1, (THIS_FILE, "[WORKER] bypass RTP watchdog re-post failed"));
        goto rtp_wd_done;
    }
    return;

rtp_wd_done:
    CC_SESSION_LOCK(s);
    s->bypass_rtp_watchdog_started = 0;
    CC_SESSION_UNLOCK(s);
}

/* CC_EV_RTPENGINE_A_ANSWER — deferred A 200 OK on answer pool (data always NULL
 * for offer-then-answer / local modes). Legacy SDP payload still supported. */
static void ev_rtpengine_a_answer(cc_event_t *ev)
{
    char *sdp = (char *)ev->data;

    ev->data = NULL;
    if (!sdp) {
        cc_complete_a_local_answer(ev->session, ev->call_a);
        return;
    }
    cc_complete_a_rtpengine_answer(ev->session, ev->call_a, sdp);
    free(sdp);
}

/* CC_EV_RTPENGINE_A_OFFER — ng offer then queue A 200 (RE ports in 200). */
static void ev_rtpengine_a_offer(cc_event_t *ev)
{
    char *sdp = (char *)ev->data;

    ev->data = NULL;
    if (sdp) {
        cc_complete_a_rtpengine_offer(ev->session, ev->call_a, sdp);
        free(sdp);
    }
}

/* ── Central dispatcher ──────────────────────────────────────────────────── */

static void process_event(cc_event_t *ev)
{
    /* Serial guard: reject any event whose session has been replaced.
     * This catches call_id slot reuse where a new session was created
     * on the same slot before a stale timer fired. */
    if (ev->session && ev->session_serial != 0) {
        unsigned current_serial;
        CC_SESSION_LOCK(ev->session);
        current_serial = ev->session->session_serial;
        CC_SESSION_UNLOCK(ev->session);
        if (current_serial != ev->session_serial) {
            PJ_LOG(3, (THIS_FILE,
                       "[WORKER] stale event type=%d dropped — serial mismatch "
                       "ev=%u session=%u",
                       ev->type, ev->session_serial, current_serial));
            if ((ev->type == CC_EV_RTPENGINE_A_ANSWER ||
                 ev->type == CC_EV_RTPENGINE_A_OFFER) && ev->data) {
                free(ev->data);
                ev->data = NULL;
            }
            cc_session_release_reason(ev->session, ev->reason);
            return;
        }
    }

    switch (ev->type) {
    case CC_EV_ORIGINATE_B:         ev_originate_b(ev);              break;
    case CC_EV_WAV_HANGUP_A:        ev_wav_hangup_a(ev);             break;
    case CC_EV_HANGUP_A_ONLY:       ev_hangup_a_only(ev);            break;
    case CC_EV_MCA_WAIT:            ev_mca_wait(ev);                 break;
    case CC_EV_MCA_STOP_PROMPT:     ev_mca_stop_prompt(ev);          break;
    case CC_EV_MCA_RESOLVE:         ev_mca_resolve(ev);              break;
    case CC_EV_B_PROMPT_START:      ev_b_prompt_start(ev);           break;
    case CC_EV_B_PROMPT_DONE:       ev_b_prompt_done(ev);            break;
    case CC_EV_ACCEPT_TRANSITION:   ev_accept_transition(ev);        break;
    case CC_EV_ACCEPT_BRIDGE_WAIT:  ev_accept_bridge_wait(ev);       break;
    case CC_EV_ACCEPT_BRIDGE:       ev_accept_bridge(ev);            break;
    case CC_EV_RING_TIMER:          ev_timer(ev, 1);                 break;
    case CC_EV_DTMF_TIMER:          ev_timer(ev, 0);                 break;
    case CC_EV_UPDATE_A_BYPASS:      ev_update_a_bypass(ev);          break;
    case CC_EV_UPDATE_B_BYPASS:      ev_update_b_bypass(ev);          break;
    case CC_EV_REINVITE_A_BYPASS:    ev_reinvite_a_bypass(ev);        break;
    case CC_EV_REINVITE_B_BYPASS:    ev_reinvite_b_bypass(ev);        break;
    case CC_EV_HOLD_PROPAGATE_B:     ev_hold_propagate_b(ev);         break;
    case CC_EV_RESUME_PROPAGATE_B:   ev_resume_propagate_b(ev);       break;
    case CC_EV_HOLD_PROPAGATE_A:     ev_hold_propagate_a(ev);         break;
    case CC_EV_RESUME_PROPAGATE_A:   ev_resume_propagate_a(ev);       break;
    case CC_EV_UPDATE_A_RETRY:      ev_update_a_retry(ev);           break;
    case CC_EV_UPDATE_B_RETRY:      ev_update_b_retry(ev);           break;
    case CC_EV_UPDATE_ACK_WATCHDOG: ev_update_ack_watchdog(ev);      break;
    case CC_EV_BYPASS_RTP_WATCHDOG: ev_bypass_rtp_watchdog(ev);      break;
    case CC_EV_RTPENGINE_A_ANSWER:  ev_rtpengine_a_answer(ev);       break;
    case CC_EV_RTPENGINE_A_OFFER:   ev_rtpengine_a_offer(ev);        break;
    case CC_EV_RTPENGINE_DTMF: {
        int digit = ev->sip_code;
        if (ev->call_b != PJSUA_INVALID_ID)
            leg_b_on_dtmf(ev->call_b, digit, ev->session);
        else if (ev->call_a != PJSUA_INVALID_ID &&
                 !cc_talkxtra_on_a_dtmf(ev->session, ev->call_a, digit))
            leg_a_on_dtmf_mca(ev->call_a, digit, ev->session);
        break;
    }
    case CC_EV_TX_MENU_TIMEOUT:     cc_talkxtra_ev_menu_timeout(ev); break;
    case CC_EV_TX_HOLD_DONE:        cc_talkxtra_ev_hold_done(ev);    break;
    case CC_EV_TX_DIGIT:            cc_talkxtra_ev_digit(ev);        break;
    case CC_EV_VASYNC_CB:
        /* session is NULL — skip session release */
        if (ev->data) {
            vasync_cb_event_t *e = (vasync_cb_event_t *)ev->data;
            e->cb(e->cb_arg, &e->result);
            free(e);
        }
        return;
    case CC_EV_TX_CB:
        /* session is NULL — the callback releases its own ref */
        if (ev->data) {
            cc_tx_cb_event_t *e = (cc_tx_cb_event_t *)ev->data;
            e->cb(e->cb_arg, &e->result);
            free(e);
        }
        return;
    default:
        PJ_LOG(1, (THIS_FILE, "[WORKER] unknown event type=%d", ev->type));
        break;
    }
    /* Clear a_treatment_running before maybe_finalize so the session can be
     * finalized if both legs are gone. Must happen while we still hold the
     * worker's ref (release_reason comes after), so the session is alive. */
    if (ev->session) {
        cc_session_t    *s    = ev->session;
        pthread_mutex_t *lock = s->lock;  /* heap-allocated; outlives pool */

        /* Clear a_treatment_running and run maybe_finalize while the worker
         * ref still keeps s alive — safe to touch s->lock here. */
        /* CC_EV_WAV_HANGUP_A / CC_EV_MCA_RESOLVE must NOT clear
         * a_treatment_running here: they post CC_EV_HANGUP_A_ONLY which is
         * the real terminal event. Clearing here would allow maybe_finalize
         * to destroy the session while HANGUP_A_ONLY is still queued.
         * Only the true terminal treatment event clears the flag. */
        if (ev->type == CC_EV_HANGUP_A_ONLY) {
            pthread_mutex_lock(lock);
            s->a_treatment_running = 0;
            pthread_mutex_unlock(lock);
        }

        cc_session_maybe_finalize(s);

        /* release_reason drops the worker ref.  If ref_count hits 0 it calls
         * cc_session_destroy which calls pthread_mutex_destroy(lock)+free(lock).
         * After this point s and lock must not be touched. */
        cc_session_release_reason(s, ev->reason);
    }
}
