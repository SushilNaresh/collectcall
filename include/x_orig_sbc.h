#ifndef CC_X_ORIG_SBC_H
#define CC_X_ORIG_SBC_H

#include <pj/types.h>

struct cc_session;

/**
 * Install the TX injector that copies X-Orig-SBC onto every SIP message
 * B2BUA sends toward Kamailio (A and B legs: INVITE/PRACK/ACK/BYE/CANCEL/
 * UPDATE/responses). Captures the header from inbound A INVITE into a
 * Call-ID stash so auto-100 Trying (before on_incoming_call) can still
 * carry it.
 */
pj_status_t cc_x_orig_sbc_install(void);

/** Drop stash entries that point at this session (call from destroy). */
void cc_x_orig_sbc_unbind_session(struct cc_session *s);

/**
 * Remember X-Orig-SBC for a Call-ID and optionally bind it onto the session
 * (used when A INVITE headers are captured in on_incoming_call).
 */
void cc_x_orig_sbc_remember(const char *call_id,
                            const char *value,
                            struct cc_session *s);

#endif /* CC_X_ORIG_SBC_H */
