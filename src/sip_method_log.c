/*
 * Compact SIP signalling summaries at log level 3.
 * Full message dumps stay at PJSUA msg_logging (level 4).
 *
 * Module priority is before UA so every RX/TX is seen, but then
 * pjsip_rdata_get_dlg() is usually NULL. B-leg also uses a different
 * wire Call-ID. Enrich via: (1) tdata/rdata dlg when present, (2) UA
 * dialog lookup by From/To tags, (3) Call-ID → session map learned from
 * prior lines / cleared on session destroy — so grepping A's sip_call_id
 * shows INVITE/100/180/200/ACK/BYE/CANCEL on both legs.
 */

#include "sip_method_log.h"
#include "runtime_config.h"
#include "session.h"

#include <pjsua-lib/pjsua.h>
#include <pjsua-lib/pjsua_internal.h>
#include <pjsip/sip_msg.h>
#include <pjsip/sip_endpoint.h>
#include <pjsip/sip_transport.h>
#include <pjsip/sip_ua_layer.h>
#include <pjsip/sip_dialog.h>

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#define THIS_FILE "sip_method_log.c"

#define CC_SIP_CID_MAP 8192
/* First N summary entries always emit a level-1 canary (even if gated). */
#define CC_SIP_CANARY_MAX 32

typedef struct {
    char          cid[128];
    cc_session_t *s;
    unsigned      serial;
} cc_sip_cid_ent;

static cc_sip_cid_ent g_cid_map[CC_SIP_CID_MAP];
static pthread_mutex_t g_cid_mu = PTHREAD_MUTEX_INITIALIZER;
static _Atomic unsigned g_sip_summary_calls = 0;
static _Atomic unsigned g_sip_summary_emitted = 0;
static _Atomic unsigned g_sip_summary_gated = 0;

static unsigned cid_hash(const char *cid)
{
    unsigned h = 5381;
    const unsigned char *p = (const unsigned char *)cid;
    while (*p)
        h = ((h << 5) + h) + *p++;
    return h;
}

static void cid_map_put(const char *cid, cc_session_t *s)
{
    unsigned i, start;

    if (!cid || !cid[0] || !s || !s->call_id[0])
        return;

    start = cid_hash(cid) % CC_SIP_CID_MAP;
    pthread_mutex_lock(&g_cid_mu);
    for (i = 0; i < CC_SIP_CID_MAP; i++) {
        unsigned idx = (start + i) % CC_SIP_CID_MAP;
        cc_sip_cid_ent *e = &g_cid_map[idx];
        if (e->cid[0] == '\0' || strcmp(e->cid, cid) == 0 ||
            (e->s && e->serial != e->s->session_serial)) {
            snprintf(e->cid, sizeof(e->cid), "%s", cid);
            e->s = s;
            e->serial = s->session_serial;
            break;
        }
    }
    pthread_mutex_unlock(&g_cid_mu);
}

static cc_session_t *cid_map_get(const char *cid)
{
    unsigned i, start;
    cc_session_t *s = NULL;

    if (!cid || !cid[0] || strcmp(cid, "-") == 0)
        return NULL;

    start = cid_hash(cid) % CC_SIP_CID_MAP;
    pthread_mutex_lock(&g_cid_mu);
    for (i = 0; i < CC_SIP_CID_MAP; i++) {
        unsigned idx = (start + i) % CC_SIP_CID_MAP;
        cc_sip_cid_ent *e = &g_cid_map[idx];
        if (e->cid[0] == '\0')
            break;
        if (strcmp(e->cid, cid) != 0)
            continue;
        if (e->s && e->serial == e->s->session_serial && e->s->call_id[0])
            s = e->s;
        break;
    }
    pthread_mutex_unlock(&g_cid_mu);
    return s;
}

void cc_sip_method_log_unbind_session(cc_session_t *s)
{
    unsigned i;

    if (!s)
        return;
    pthread_mutex_lock(&g_cid_mu);
    for (i = 0; i < CC_SIP_CID_MAP; i++) {
        if (g_cid_map[i].s == s) {
            g_cid_map[i].cid[0] = '\0';
            g_cid_map[i].s = NULL;
            g_cid_map[i].serial = 0;
        }
    }
    pthread_mutex_unlock(&g_cid_mu);
}

static int method_is_noise(const pj_str_t *name)
{
    if (!name || !name->ptr || name->slen <= 0)
        return 1;
    if (name->slen == 7 && pj_stricmp2(name, "OPTIONS") == 0)
        return 1;
    if (name->slen == 8 && pj_stricmp2(name, "REGISTER") == 0)
        return 1;
    return 0;
}

static cc_session_t *session_from_dlg(pjsip_dialog *dlg, pjsua_call_id *out_cid)
{
    pjsua_call *call;

    if (out_cid)
        *out_cid = PJSUA_INVALID_ID;
    if (!dlg || pjsua_var.mod.id < 0)
        return NULL;

    call = (pjsua_call *)dlg->mod_data[pjsua_var.mod.id];
    if (!call)
        return NULL;
    if (out_cid)
        *out_cid = (pjsua_call_id)call->index;
    return (cc_session_t *)call->user_data;
}

/* Module runs before UA, so rdata dlg is often unset — resolve by tags. */
static pjsip_dialog *dlg_from_msg(pjsip_msg *msg)
{
    pjsip_cid_hdr *cid;
    pjsip_from_hdr *from;
    pjsip_to_hdr *to;
    pjsip_dialog *dlg = NULL;

    if (!msg)
        return NULL;
    cid = (pjsip_cid_hdr *)pjsip_msg_find_hdr(msg, PJSIP_H_CALL_ID, NULL);
    from = (pjsip_from_hdr *)pjsip_msg_find_hdr(msg, PJSIP_H_FROM, NULL);
    to = (pjsip_to_hdr *)pjsip_msg_find_hdr(msg, PJSIP_H_TO, NULL);
    if (!cid || !from || !to)
        return NULL;

    /* UAS view: local=To tag, remote=From tag */
    if (to->tag.slen > 0 && from->tag.slen > 0)
        dlg = pjsip_ua_find_dialog(&cid->id, &to->tag, &from->tag, PJ_FALSE);
    /* UAC view: local=From tag, remote=To tag */
    if (!dlg && from->tag.slen > 0)
        dlg = pjsip_ua_find_dialog(&cid->id, &from->tag, &to->tag, PJ_FALSE);
    return dlg;
}

static char leg_for_session(const cc_session_t *s, pjsua_call_id cid)
{
    if (!s || cid == PJSUA_INVALID_ID)
        return '-';
    if (cid == s->call_a || cid == s->call_a_last)
        return 'A';
    if (cid == s->call_b || cid == s->call_b_last)
        return 'B';
    return '?';
}

static char leg_guess_no_cid(const cc_session_t *s, const char *wire_cid)
{
    if (!s || !wire_cid || !wire_cid[0])
        return '-';
    if (s->call_id[0] && strcmp(s->call_id, wire_cid) == 0)
        return 'A';
    if (s->call_id[0] && strcmp(s->call_id, wire_cid) != 0)
        return 'B'; /* mapped session but different wire Call-ID */
    return '-';
}

static void log_sip_summary(const char *dir,
                            pjsip_msg *msg,
                            pjsip_dialog *dlg)
{
    pjsip_cid_hdr *cid_hdr;
    pjsip_cseq_hdr *cseq;
    char call_id_buf[256];
    char method_buf[32];
    int status = -1;
    int cseq_num = -1;
    pj_str_t method = {0};
    cc_session_t *s;
    pjsua_call_id pjsua_cid = PJSUA_INVALID_ID;
    char leg;
    int wire_diff;
    char status_buf[16];

    {
        unsigned ncall = atomic_fetch_add_explicit(&g_sip_summary_calls, 1,
                                                   memory_order_relaxed) + 1;
        int lvl = cc_cfg_log_level();
        int en = cc_cfg_sip_method_log();

        if (!msg) {
            if (ncall <= CC_SIP_CANARY_MAX)
                PJ_LOG(1, (THIS_FILE,
                           "[SIP-CANARY] #%u dir=%s skip=null_msg "
                           "log_level=%d sip_method_log=%d",
                           ncall, dir ? dir : "-", lvl, en));
            return;
        }
        if (lvl < 3 || !en) {
            unsigned ng = atomic_fetch_add_explicit(&g_sip_summary_gated, 1,
                                                    memory_order_relaxed) + 1;
            if (ncall <= CC_SIP_CANARY_MAX)
                PJ_LOG(1, (THIS_FILE,
                           "[SIP-CANARY] #%u dir=%s skip=gated "
                           "log_level=%d sip_method_log=%d gated_total=%u "
                           "(need level>=3 and CC_SIP_METHOD_LOG on)",
                           ncall, dir ? dir : "-", lvl, en, ng));
            return;
        }
    }

    cid_hdr = (pjsip_cid_hdr *)pjsip_msg_find_hdr(msg, PJSIP_H_CALL_ID, NULL);
    cseq = (pjsip_cseq_hdr *)pjsip_msg_find_hdr(msg, PJSIP_H_CSEQ, NULL);

    if (msg->type == PJSIP_REQUEST_MSG) {
        method = msg->line.req.method.name;
    } else {
        status = msg->line.status.code;
        if (cseq)
            method = cseq->method.name;
    }

    if (method_is_noise(&method))
        return;

    if (cseq)
        cseq_num = (int)cseq->cseq;

    if (cid_hdr && cid_hdr->id.ptr && cid_hdr->id.slen > 0) {
        int n = (int)cid_hdr->id.slen;
        if (n >= (int)sizeof(call_id_buf))
            n = (int)sizeof(call_id_buf) - 1;
        memcpy(call_id_buf, cid_hdr->id.ptr, (size_t)n);
        call_id_buf[n] = '\0';
    } else {
        snprintf(call_id_buf, sizeof(call_id_buf), "-");
    }

    if (method.ptr && method.slen > 0) {
        int n = (int)method.slen;
        if (n >= (int)sizeof(method_buf))
            n = (int)sizeof(method_buf) - 1;
        memcpy(method_buf, method.ptr, (size_t)n);
        method_buf[n] = '\0';
    } else {
        snprintf(method_buf, sizeof(method_buf), "-");
    }

    if (!dlg)
        dlg = dlg_from_msg(msg);

    s = session_from_dlg(dlg, &pjsua_cid);
    if (!s)
        s = cid_map_get(call_id_buf);

    leg = leg_for_session(s, pjsua_cid);
    if (leg == '-' && s)
        leg = leg_guess_no_cid(s, call_id_buf);

    wire_diff = 0;
    if (s && s->call_id[0] && strcmp(s->call_id, call_id_buf) != 0)
        wire_diff = 1;

    /* Learn A + B wire Call-IDs while session is alive. */
    if (s && s->call_id[0]) {
        cid_map_put(s->call_id, s);
        if (wire_diff)
            cid_map_put(call_id_buf, s);
    }

    if (status < 0)
        snprintf(status_buf, sizeof(status_buf), "-");
    else
        snprintf(status_buf, sizeof(status_buf), "%d", status);

    {
        unsigned nem = atomic_fetch_add_explicit(&g_sip_summary_emitted, 1,
                                                 memory_order_relaxed) + 1;
        if (nem <= CC_SIP_CANARY_MAX)
            PJ_LOG(1, (THIS_FILE,
                       "[SIP-CANARY] #%u emit dir=%s leg=%c method=%s "
                       "status=%s cseq=%d calls=%u emitted=%u",
                       nem, dir ? dir : "-", leg, method_buf, status_buf,
                       cseq_num,
                       atomic_load_explicit(&g_sip_summary_calls,
                                            memory_order_relaxed),
                       nem));
    }

    if (s) {
        if (wire_diff) {
            CC_SLOG(3, s,
                    "[SIP] dir=%s leg=%c method=%s status=%s cseq=%d wire_cid=%s",
                    dir, leg, method_buf, status_buf, cseq_num, call_id_buf);
        } else {
            CC_SLOG(3, s,
                    "[SIP] dir=%s leg=%c method=%s status=%s cseq=%d",
                    dir, leg, method_buf, status_buf, cseq_num);
        }
    } else {
        PJ_LOG(3, (THIS_FILE,
                   "sip_call_id=%s serial=- a_slot=- b_slot=- "
                   "re_call_id=- a_msisdn=- b_msisdn=- "
                   "[SIP] dir=%s leg=%c method=%s status=%s cseq=%d",
                   call_id_buf, dir, leg, method_buf, status_buf,
                   cseq_num));
    }
}

static pj_bool_t on_rx_request(pjsip_rx_data *rdata)
{
    if (rdata && rdata->msg_info.msg)
        log_sip_summary("RX", rdata->msg_info.msg, pjsip_rdata_get_dlg(rdata));
    return PJ_FALSE;
}

static pj_bool_t on_rx_response(pjsip_rx_data *rdata)
{
    if (rdata && rdata->msg_info.msg)
        log_sip_summary("RX", rdata->msg_info.msg, pjsip_rdata_get_dlg(rdata));
    return PJ_FALSE;
}

static pj_status_t on_tx_request(pjsip_tx_data *tdata)
{
    if (tdata && tdata->msg)
        log_sip_summary("TX", tdata->msg, pjsip_tdata_get_dlg(tdata));
    return PJ_SUCCESS;
}

static pj_status_t on_tx_response(pjsip_tx_data *tdata)
{
    if (tdata && tdata->msg)
        log_sip_summary("TX", tdata->msg, pjsip_tdata_get_dlg(tdata));
    return PJ_SUCCESS;
}

static pjsip_module cc_sip_method_log_mod = {
    NULL, NULL,
    { "mod-cc-sip-method-log", 21 },
    -1,
    /* Before UA so we still see consumed INVITEs; enrich via tags/map. */
    PJSIP_MOD_PRIORITY_TRANSPORT_LAYER + 1,
    NULL, NULL, NULL, NULL,
    &on_rx_request,
    &on_rx_response,
    &on_tx_request,
    &on_tx_response,
    NULL
};

pj_status_t cc_sip_method_log_install(void)
{
    pj_status_t st;
    pjsip_endpoint *endpt;

    /* Level 1 so this always appears even if CC_LOG_LEVEL is misread at boot. */
    PJ_LOG(1, (THIS_FILE,
               "[SIP-CANARY] install enter sip_method_log=%d log_level=%d",
               cc_cfg_sip_method_log(), cc_cfg_log_level()));

    if (!cc_cfg_sip_method_log()) {
        PJ_LOG(1, (THIS_FILE,
                   "[CONFIG] SIP method log disabled (CC_SIP_METHOD_LOG=0)"));
        return PJ_SUCCESS;
    }

    endpt = pjsua_get_pjsip_endpt();
    if (!endpt) {
        PJ_LOG(1, (THIS_FILE,
                   "[SIP-CANARY] install FAIL — pjsua_get_pjsip_endpt()=NULL"));
        return PJ_EINVALIDOP;
    }

    st = pjsip_endpt_register_module(endpt, &cc_sip_method_log_mod);
    PJ_LOG(1, (THIS_FILE,
               "[SIP-CANARY] install register_module status=%d (%s) "
               "mod=%s priority=%d",
               (int)st, st == PJ_SUCCESS ? "OK" : "FAIL",
               cc_sip_method_log_mod.name.ptr,
               (int)cc_sip_method_log_mod.priority));
    return st;
}
