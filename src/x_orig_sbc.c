/*
 * X-Orig-SBC: Kamailio stamps the subscriber-side SBC on A INVITE.
 * Propagate that value on every SIP message B2BUA sends toward Kamailio
 * (requests and responses, both legs), including PJSUA-auto ACK/PRACK/
 * CANCEL/100 and mid-dialog BYE/UPDATE.
 */

#include "x_orig_sbc.h"
#include "runtime_config.h"
#include "session.h"

#include <pjsua-lib/pjsua.h>
#include <pjsua-lib/pjsua_internal.h>
#include <pjsip/sip_endpoint.h>
#include <pjsip/sip_msg.h>
#include <pjsip/sip_uri.h>
#include <pjsip/sip_dialog.h>
#include <pjsip/sip_ua_layer.h>
#include <pjsip/sip_transport.h>

#include <pthread.h>
#include <stdio.h>
#include <string.h>

#define THIS_FILE "x_orig_sbc.c"
#define CC_XOS_HDR_NAME "X-Orig-SBC"
#define CC_XOS_MAP 8192

typedef struct {
    char          cid[128];
    char          value[128];
    cc_session_t *s;
    unsigned      serial;
} cc_xos_ent;

static cc_xos_ent g_xos_map[CC_XOS_MAP];
static pthread_mutex_t g_xos_mu = PTHREAD_MUTEX_INITIALIZER;

static unsigned xos_hash(const char *cid)
{
    unsigned h = 5381;
    const unsigned char *p = (const unsigned char *)cid;
    while (*p)
        h = ((h << 5) + h) + *p++;
    return h;
}

static void xos_map_put(const char *cid, const char *value, cc_session_t *s)
{
    unsigned i, start;

    if (!cid || !cid[0] || !value || !value[0])
        return;

    start = xos_hash(cid) % CC_XOS_MAP;
    pthread_mutex_lock(&g_xos_mu);
    for (i = 0; i < CC_XOS_MAP; i++) {
        unsigned idx = (start + i) % CC_XOS_MAP;
        cc_xos_ent *e = &g_xos_map[idx];
        if (e->cid[0] == '\0' || strcmp(e->cid, cid) == 0 ||
            (e->s && e->serial != e->s->session_serial)) {
            snprintf(e->cid, sizeof(e->cid), "%s", cid);
            snprintf(e->value, sizeof(e->value), "%s", value);
            e->s = s;
            e->serial = s ? s->session_serial : 0;
            break;
        }
    }
    pthread_mutex_unlock(&g_xos_mu);
}

static int xos_map_get(const char *cid, char *out, size_t out_sz)
{
    unsigned i, start;
    int found = 0;

    if (!cid || !cid[0] || !out || out_sz == 0)
        return 0;
    out[0] = '\0';

    start = xos_hash(cid) % CC_XOS_MAP;
    pthread_mutex_lock(&g_xos_mu);
    for (i = 0; i < CC_XOS_MAP; i++) {
        unsigned idx = (start + i) % CC_XOS_MAP;
        cc_xos_ent *e = &g_xos_map[idx];
        if (e->cid[0] == '\0')
            break;
        if (strcmp(e->cid, cid) != 0)
            continue;
        if (e->s && e->serial != e->s->session_serial)
            break;
        snprintf(out, out_sz, "%s", e->value);
        found = e->value[0] != '\0';
        break;
    }
    pthread_mutex_unlock(&g_xos_mu);
    return found;
}

void cc_x_orig_sbc_unbind_session(cc_session_t *s)
{
    unsigned i;

    if (!s)
        return;
    pthread_mutex_lock(&g_xos_mu);
    for (i = 0; i < CC_XOS_MAP; i++) {
        if (g_xos_map[i].s == s) {
            g_xos_map[i].cid[0] = '\0';
            g_xos_map[i].value[0] = '\0';
            g_xos_map[i].s = NULL;
            g_xos_map[i].serial = 0;
        }
    }
    pthread_mutex_unlock(&g_xos_mu);
}

void cc_x_orig_sbc_remember(const char *call_id,
                            const char *value,
                            cc_session_t *s)
{
    if (!value || !value[0])
        return;
    if (s)
        snprintf(s->x_orig_sbc, sizeof(s->x_orig_sbc), "%s", value);
    xos_map_put(call_id, value, s);
}

static void copy_hdr_value(const pjsip_generic_string_hdr *hdr,
                           char *out, size_t out_sz)
{
    pj_size_t n;

    if (!hdr || !out || out_sz == 0)
        return;
    n = (pj_size_t)hdr->hvalue.slen;
    if (n >= out_sz)
        n = out_sz - 1;
    memcpy(out, hdr->hvalue.ptr, n);
    out[n] = '\0';
}

static cc_session_t *session_from_dlg(pjsip_dialog *dlg)
{
    pjsua_call *call;

    if (!dlg || pjsua_var.mod.id < 0)
        return NULL;
    call = (pjsua_call *)dlg->mod_data[pjsua_var.mod.id];
    if (!call)
        return NULL;
    return (cc_session_t *)call->user_data;
}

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

    if (to->tag.slen > 0 && from->tag.slen > 0)
        dlg = pjsip_ua_find_dialog(&cid->id, &to->tag, &from->tag, PJ_FALSE);
    if (!dlg && from->tag.slen > 0)
        dlg = pjsip_ua_find_dialog(&cid->id, &from->tag, &to->tag, PJ_FALSE);
    return dlg;
}

static int host_port_is_sbc(const char *host, int port,
                            const char *sbc_host, int sbc_port)
{
    if (host && host[0] && sbc_host && sbc_host[0] &&
        strcmp(host, sbc_host) == 0)
        return 1;
    if (sbc_port > 0 && port == sbc_port)
        return 1;
    return 0;
}

static int route_points_at_sbc(const pjsip_msg *msg,
                               const char *sbc_host, int sbc_port)
{
    const pjsip_routing_hdr *route;
    const pjsip_sip_uri *sip_uri;
    char host[128];
    int port;
    pj_size_t n;

    if (!msg)
        return 0;
    route = (const pjsip_routing_hdr *)
        pjsip_msg_find_hdr(msg, PJSIP_H_ROUTE, NULL);
    if (!route)
        return 0;

    /* First Route is the next hop for loose-routing (Kamailio). */
    sip_uri = (const pjsip_sip_uri *)
        pjsip_uri_get_uri((pjsip_uri *)route->name_addr.uri);
    if (!sip_uri || !PJSIP_URI_SCHEME_IS_SIP((pjsip_uri *)sip_uri))
        return 0;
    n = (pj_size_t)sip_uri->host.slen;
    if (n == 0 || n >= sizeof(host))
        return 0;
    memcpy(host, sip_uri->host.ptr, n);
    host[n] = '\0';
    port = sip_uri->port;
    return host_port_is_sbc(host, port, sbc_host, sbc_port);
}

static int dest_is_kamailio(const pjsip_tx_data *tdata)
{
    const char *sbc_host = cc_cfg_sbc_host();
    int sbc_port = cc_cfg_sbc_port();
    pjsip_dialog *dlg;

    if (!tdata)
        return 0;

    /* Prefer resolved transport dest filled during on_tx_*. */
    if (tdata->tp_info.dst_name[0]) {
        if (host_port_is_sbc(tdata->tp_info.dst_name,
                             tdata->tp_info.dst_port,
                             sbc_host, sbc_port))
            return 1;
    }

    if (tdata->dest_info.name.slen > 0 && sbc_host && sbc_host[0] &&
        pj_strcmp2(&tdata->dest_info.name, sbc_host) == 0)
        return 1;

    /*
     * Mid-dialog UAC ACK/UPDATE often carry peer Request-URI while the
     * first Route is Kamailio. tp_info may still show the peer here — do not
     * skip inject for those.
     */
    if (tdata->msg && route_points_at_sbc(tdata->msg, sbc_host, sbc_port))
        return 1;

    /* Every PJSUA call leg in this B2BUA only signals via Kamailio. */
    dlg = pjsip_tdata_get_dlg((pjsip_tx_data *)tdata);
    if (!dlg && tdata->msg)
        dlg = dlg_from_msg(tdata->msg);
    if (session_from_dlg(dlg))
        return 1;

    /* Dest not filled yet — allow; call legs only peer Kamailio. */
    if (!tdata->tp_info.dst_name[0] && tdata->dest_info.name.slen <= 0)
        return 1;

    return 0;
}

static int msg_has_x_orig_sbc(pjsip_msg *msg)
{
    pj_str_t name = pj_str((char *)CC_XOS_HDR_NAME);
    return pjsip_msg_find_hdr_by_name(msg, &name, NULL) != NULL;
}

static void resolve_x_orig_sbc(pjsip_msg *msg, pjsip_dialog *dlg,
                               char *out, size_t out_sz)
{
    cc_session_t *s;
    pjsip_cid_hdr *cid;
    char cid_buf[128];

    out[0] = '\0';
    if (!msg || out_sz == 0)
        return;

    if (!dlg)
        dlg = dlg_from_msg(msg);
    s = session_from_dlg(dlg);
    if (s && s->x_orig_sbc[0]) {
        snprintf(out, out_sz, "%s", s->x_orig_sbc);
        return;
    }

    cid = (pjsip_cid_hdr *)pjsip_msg_find_hdr(msg, PJSIP_H_CALL_ID, NULL);
    if (!cid || cid->id.slen <= 0)
        return;
    if ((pj_size_t)cid->id.slen >= sizeof(cid_buf))
        return;
    memcpy(cid_buf, cid->id.ptr, (size_t)cid->id.slen);
    cid_buf[cid->id.slen] = '\0';
    (void)xos_map_get(cid_buf, out, out_sz);

    /* Bind stash → session once available. */
    if (out[0] && s && !s->x_orig_sbc[0]) {
        snprintf(s->x_orig_sbc, sizeof(s->x_orig_sbc), "%s", out);
        xos_map_put(cid_buf, out, s);
    }
}

static void stash_x_orig_sbc_for_msg(pjsip_msg *msg, pjsip_dialog *dlg,
                                     const char *value)
{
    pjsip_cid_hdr *cid;
    cc_session_t *s;
    char cid_buf[128];

    if (!msg || !value || !value[0])
        return;

    s = session_from_dlg(dlg ? dlg : dlg_from_msg(msg));
    cid = (pjsip_cid_hdr *)pjsip_msg_find_hdr(msg, PJSIP_H_CALL_ID, NULL);
    if (!cid || cid->id.slen <= 0 ||
        (pj_size_t)cid->id.slen >= sizeof(cid_buf))
        return;

    memcpy(cid_buf, cid->id.ptr, (size_t)cid->id.slen);
    cid_buf[cid->id.slen] = '\0';

    /* Always bind wire Call-ID (A or B) so mid-dialog TX can resolve. */
    xos_map_put(cid_buf, value, s);
    if (s && !s->x_orig_sbc[0])
        snprintf(s->x_orig_sbc, sizeof(s->x_orig_sbc), "%s", value);
}

static void inject_x_orig_sbc(pjsip_tx_data *tdata)
{
    char value[128];
    pj_str_t hname;
    pj_str_t hvalue;
    pjsip_generic_string_hdr *hdr;
    pjsip_dialog *dlg;
    int already;

    if (!tdata || !tdata->msg)
        return;
    if (!dest_is_kamailio(tdata))
        return;

    dlg = pjsip_tdata_get_dlg(tdata);
    already = msg_has_x_orig_sbc(tdata->msg);

    /*
     * B INVITE often already carries X-Orig-SBC via CC_FWD_HEADERS/msg_data.
     * Previously we returned before stashing the B Call-ID, so B ACK/UPDATE
     * could not resolve the value (full_trace_3.pcap).
     */
    if (already) {
        pj_str_t hname_find = pj_str((char *)CC_XOS_HDR_NAME);
        pjsip_generic_string_hdr *existing =
            (pjsip_generic_string_hdr *)
            pjsip_msg_find_hdr_by_name(tdata->msg, &hname_find, NULL);
        if (existing && existing->hvalue.slen > 0)
            copy_hdr_value(existing, value, sizeof(value));
        else
            value[0] = '\0';
        if (value[0])
            stash_x_orig_sbc_for_msg(tdata->msg, dlg, value);
        return;
    }

    resolve_x_orig_sbc(tdata->msg, dlg, value, sizeof(value));
    if (!value[0])
        return;

    stash_x_orig_sbc_for_msg(tdata->msg, dlg, value);

    hname = pj_str((char *)CC_XOS_HDR_NAME);
    hvalue = pj_str(value);
    hdr = pjsip_generic_string_hdr_create(tdata->pool, &hname, &hvalue);
    if (!hdr)
        return;
    pjsip_msg_add_hdr(tdata->msg, (pjsip_hdr *)hdr);
    pjsip_tx_data_invalidate_msg(tdata);
}

static pj_bool_t on_rx_request(pjsip_rx_data *rdata)
{
    pjsip_msg *msg;
    pjsip_cid_hdr *cid;
    pj_str_t hname;
    pjsip_generic_string_hdr *hdr;
    char cid_buf[128];
    char value[128];
    cc_session_t *s;

    if (!rdata || !rdata->msg_info.msg)
        return PJ_FALSE;
    msg = rdata->msg_info.msg;
    if (msg->type != PJSIP_REQUEST_MSG ||
        pjsip_method_cmp(&msg->line.req.method, &pjsip_invite_method) != 0)
        return PJ_FALSE;

    hname = pj_str((char *)CC_XOS_HDR_NAME);
    hdr = (pjsip_generic_string_hdr *)
        pjsip_msg_find_hdr_by_name(msg, &hname, NULL);
    if (!hdr || hdr->hvalue.slen <= 0)
        return PJ_FALSE;

    cid = (pjsip_cid_hdr *)pjsip_msg_find_hdr(msg, PJSIP_H_CALL_ID, NULL);
    if (!cid || cid->id.slen <= 0 ||
        (pj_size_t)cid->id.slen >= sizeof(cid_buf))
        return PJ_FALSE;

    memcpy(cid_buf, cid->id.ptr, (size_t)cid->id.slen);
    cid_buf[cid->id.slen] = '\0';
    copy_hdr_value(hdr, value, sizeof(value));
    if (!value[0])
        return PJ_FALSE;

    s = session_from_dlg(pjsip_rdata_get_dlg(rdata));
    if (!s)
        s = session_from_dlg(dlg_from_msg(msg));
    if (s && !s->x_orig_sbc[0])
        snprintf(s->x_orig_sbc, sizeof(s->x_orig_sbc), "%s", value);

    xos_map_put(cid_buf, value, s);
    return PJ_FALSE;
}

static pj_status_t on_tx_request(pjsip_tx_data *tdata)
{
    inject_x_orig_sbc(tdata);
    return PJ_SUCCESS;
}

static pj_status_t on_tx_response(pjsip_tx_data *tdata)
{
    inject_x_orig_sbc(tdata);
    return PJ_SUCCESS;
}

static pjsip_module cc_x_orig_sbc_mod = {
    NULL, NULL,
    { "mod-cc-x-orig-sbc", 17 },
    -1,
    /* Before UA so auto-100 / ACK / CANCEL are still seen. */
    PJSIP_MOD_PRIORITY_TRANSPORT_LAYER + 1,
    NULL, NULL, NULL, NULL,
    &on_rx_request,
    NULL,
    &on_tx_request,
    &on_tx_response,
    NULL
};

pj_status_t cc_x_orig_sbc_install(void)
{
    pjsip_endpoint *endpt = pjsua_get_pjsip_endpt();
    pj_status_t st;

    if (!endpt)
        return PJ_EINVALIDOP;

    st = pjsip_endpt_register_module(endpt, &cc_x_orig_sbc_mod);
    if (st == PJ_SUCCESS)
        PJ_LOG(3, (THIS_FILE,
                   "[CONFIG] X-Orig-SBC TX injector on "
                   "(all B2BUA→Kamailio SIP; stash+session)"));
    else
        PJ_LOG(1, (THIS_FILE,
                   "[CONFIG] X-Orig-SBC TX injector register failed: %d",
                   (int)st));
    return st;
}
