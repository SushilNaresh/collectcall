#ifndef CC_TALKXTRA_H
#define CC_TALKXTRA_H

/*
 * talkxtra.h — TalkXtra: a CC_FUNDLESS_PREFIXES caller buys a bundle with
 * DTMF 1/2 and is connected straight to B (no collect prompt).
 *
 * CC_NEGATIVE_PREFIXES never enter TalkXtra — straight NEGATIVE_BALANCE
 * initiate even when ENABLE=1. If a prefix is in both lists, negative wins.
 *
 * Flow (CC_TALKXTRA_ENABLE=1 and matched_prefix in CC_FUNDLESS_PREFIXES,
 * and not in CC_NEGATIVE_PREFIXES):
 *   A CONFIRMED → PROFILE (UDP) → not eligible / timeout → normal fundless
 *   flow (0.1.wav + initiate source=LOW_BALANCE).
 *   Eligible → MENU (TX_MENU, A DTMF) → 1/2 → INITIATE (UDP) → SUCCESS →
 *   B dialled with the returned service key, TX_HOLD once then dial tone on
 *   A → B 200 → direct bridge. TALKXTRA_END replaces the normal end UDP.
 *
 * All three APIs are UDP with a per-API host/port. Profile sends the bare
 * MSISDN (not JSON) and its JSON reply is matched by msisdn; initiate / end
 * are JSON and carry
 * "api":"TALKXTRA_INITIATE" | "TALKXTRA_END" and "callId" (the A-leg SIP
 * Call-ID), and initiate replies are matched by callId.
 */

#include "session.h"
#include "worker.h"
#include <pjsua-lib/pjsua.h>

typedef enum {
    CC_TX_NONE = 0,     /* not a candidate, or fell back to normal fundless */
    CC_TX_PROFILE,      /* candidate; profile check not answered yet */
    CC_TX_MENU,         /* menu prompts / waiting for A digit */
    CC_TX_INITIATE,     /* initiate request in flight */
    CC_TX_DIALING,      /* B being dialled; TX_HOLD once, then dial tone */
    CC_TX_CONNECTED,
    CC_TX_ENDING
} cc_tx_phase_t;

typedef struct {
    int  ok;                /* profile: eligible; initiate: SUCCESS + key */
    int  timed_out;
    char status[32];
    char status_code[64];
    char service_key[64];
    char location_id[64];
} cc_tx_result_t;

typedef void (*cc_tx_callback_t)(void *cb_arg, cc_tx_result_t *result);

/* Payload of CC_EV_TX_CB (session is NULL on that event). */
typedef struct {
    cc_tx_callback_t cb;
    void            *cb_arg;
    cc_tx_result_t   result;
} cc_tx_cb_event_t;

int  cc_talkxtra_init(void);
void cc_talkxtra_destroy(void);

void cc_talkxtra_map_end(const char *internal_reason,
                         const char **api_status,
                         const char **api_reason);

void cc_talkxtra_session_init(cc_session_t *s);
int  cc_talkxtra_is_flow(cc_session_t *s);
int  cc_talkxtra_owns_a_prompt(cc_session_t *s);

int  cc_talkxtra_start_profile(cc_session_t *s);
int  cc_talkxtra_on_a_dtmf(cc_session_t *s, pjsua_call_id call_a, int digit);
void cc_talkxtra_on_a_media_ready(cc_session_t *s, pjsua_call_id call_a);

int  cc_talkxtra_initiate_async(cc_session_t *s,
                                const char *called_msisdn,
                                cc_tx_callback_t cb,
                                void *cb_arg);
void cc_talkxtra_on_initiate_ok(cc_session_t *s, const cc_tx_result_t *r);
void cc_talkxtra_on_initiate_failed(cc_session_t *s, const cc_tx_result_t *r);

void cc_talkxtra_send_end(cc_session_t *s);

void cc_talkxtra_play_connecting(cc_session_t *s, pjsua_call_id call_a);

int  cc_talkxtra_on_b_confirmed(cc_session_t *s, pjsua_call_id call_b);
int  cc_talkxtra_on_b_failed(cc_session_t *s, int sip_status);

void cc_talkxtra_ev_menu_timeout(cc_event_t *ev);
void cc_talkxtra_ev_hold_done(cc_event_t *ev);
void cc_talkxtra_ev_digit(cc_event_t *ev);

#endif /* CC_TALKXTRA_H */
