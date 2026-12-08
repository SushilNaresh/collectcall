#ifndef CC_CTL_H
#define CC_CTL_H

#include <pj/types.h>

/*
 * Local ops control socket (rtpengine-ctl style).
 * Default: /tmp/collect_call_<CC_LOCAL_HOST>_<CC_LOCAL_SIP_PORT>.ctl
 * (host sanitized). Off: CC_CTL_ENABLE=0. Multi: scripts/collectctl_all.sh
 */

pj_status_t cc_ctl_start(void);
void        cc_ctl_stop(void);

#endif /* CC_CTL_H */
