#ifndef CC_SIP_METHOD_LOG_H
#define CC_SIP_METHOD_LOG_H

#include <pj/types.h>

struct cc_session;

/**
 * Compact SIP method + Call-ID lines at CC_LOG_LEVEL>=3 (not full dumps).
 * Same sip_call_id= key as progressive ctx so one grep finds INVITE/200/BYE
 * with the rest of the call spine. Full RX/TX bodies remain PJSUA level 4.
 *
 * Toggle: CC_SIP_METHOD_LOG (default 1). Set 0 under heavy CPS if needed.
 */
pj_status_t cc_sip_method_log_install(void);

/** Drop Call-ID → session map entries (call from session destroy). */
void cc_sip_method_log_unbind_session(struct cc_session *s);

#endif /* CC_SIP_METHOD_LOG_H */
