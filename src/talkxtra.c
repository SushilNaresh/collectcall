/*
 * talkxtra.c — TalkXtra low-balance bundle purchase (UDP APIs + call flow).
 *
 * Transport: one non-blocking UDP socket per API (PROFILE, INITIATE, END),
 * one epoll thread for replies. Replies are matched by "callId", or by
 * "msisdn" when the reply has no callId (profile); callbacks
 * run on a worker via CC_EV_TX_CB (same pattern as validation_async.c).
 *
 * Call flow: see include/talkxtra.h and docs/COLLECT_CALL_B2BUA_CONTEXT.md.
 */

#include "talkxtra.h"
#include "b2bua.h"
#include "handlers.h"
#include "prompt_mapping.h"
#include "rtpengine.h"
#include "runtime_config.h"
#include "utils.h"
#include "worker.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <pj/log.h>
#include <pj/os.h>

#define THIS_FILE        "talkxtra.c"
#define TX_MAX_PENDING   1024
#define TX_HASH_SIZE     2048     /* power of 2, > TX_MAX_PENDING */
#define TX_REQUEST_BUF   2048
#define TX_RESPONSE_BUF  2048
#define TX_EPOLL_MS      200

/* ── Per-API channel ─────────────────────────────────────────────────────── */

typedef struct {
    int               in_use;
    char              call_id[128];
    char              msisdn[64];     /* fallback match when reply has no callId */
    cc_tx_callback_t  cb;
    void             *cb_arg;
    long long         deadline_ms;
} tx_slot_t;

typedef struct {
    const char         *name;
    int                 sockfd;
    struct sockaddr_in  addr;
    int                 timeout_ms;
    int                 is_profile;   /* reply parser selector */
    pthread_mutex_t     lock;
    tx_slot_t           slots[TX_MAX_PENDING];
    int                 hash[TX_HASH_SIZE];   /* slot index + 1, 0 = empty */
} tx_channel_t;

static tx_channel_t g_profile  = { .name = "PROFILE",  .sockfd = -1,
                                   .is_profile = 1,
                                   .lock = PTHREAD_MUTEX_INITIALIZER };
static tx_channel_t g_initiate = { .name = "INITIATE", .sockfd = -1,
                                   .lock = PTHREAD_MUTEX_INITIALIZER };

static int                g_end_sockfd = -1;
static struct sockaddr_in g_end_addr;

static int       g_epollfd = -1;
static pthread_t g_thread;
static int       g_running = 0;
static int       g_ready   = 0;

/* ── JSON helpers ────────────────────────────────────────────────────────── */

static int json_escape(const char *src, char *dst, size_t dst_len)
{
    size_t used = 0;

    if (!src)
        src = "";
    while (*src) {
        unsigned char c = (unsigned char)*src++;
        const char *esc = NULL;
        char uni[7];

        switch (c) {
        case '"':  esc = "\\\""; break;
        case '\\': esc = "\\\\"; break;
        case '\n': esc = "\\n";  break;
        case '\r': esc = "\\r";  break;
        case '\t': esc = "\\t";  break;
        default:
            if (c < 0x20) {
                snprintf(uni, sizeof(uni), "\\u%04x", c);
                esc = uni;
            }
            break;
        }
        if (esc) {
            size_t el = strlen(esc);
            if (used + el >= dst_len)
                return -1;
            memcpy(dst + used, esc, el);
            used += el;
        } else {
            if (used + 1 >= dst_len)
                return -1;
            dst[used++] = (char)c;
        }
    }
    dst[used] = '\0';
    return 0;
}

/* Position just after `"key"\s*:\s*`, or NULL. */
static const char *json_value_at(const char *json, const char *key)
{
    char pat[96];
    const char *p;

    snprintf(pat, sizeof(pat), "\"%s\"", key);
    p = strstr(json, pat);
    if (!p)
        return NULL;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t')
        p++;
    if (*p++ != ':')
        return NULL;
    while (*p == ' ' || *p == '\t')
        p++;
    return p;
}

/* Copy one JSON string body with \\ escapes (Call-ID may contain '"'). */
static int json_copy_escaped_string(const char **pp, char *value, size_t vlen)
{
    const char *p = *pp;
    size_t used = 0;

    while (*p && *p != '"') {
        char c = *p++;

        if (c == '\\') {
            c = *p++;
            if (c == '\0')
                return 0;
            switch (c) {
            case '"': case '\\': case '/': break;
            case 'b': c = '\b'; break;
            case 'f': c = '\f'; break;
            case 'n': c = '\n'; break;
            case 'r': c = '\r'; break;
            case 't': c = '\t'; break;
            default:
                return 0;
            }
        }
        if (used + 1 >= vlen)
            return 0;
        value[used++] = c;
    }
    if (*p != '"')
        return 0;
    value[used] = '\0';
    *pp = p;
    return 1;
}

static int json_get_string(const char *json, const char *key,
                           char *value, size_t vlen)
{
    const char *p = json_value_at(json, key);

    if (!p || *p++ != '"')
        return 0;
    return json_copy_escaped_string(&p, value, vlen);
}

/* String, bare number, or first element of an array of either. */
static int json_get_scalar(const char *json, const char *key,
                           char *value, size_t vlen)
{
    const char *p = json_value_at(json, key);
    size_t used = 0;

    if (!p)
        return 0;
    if (*p == '[') {
        p++;
        while (*p == ' ' || *p == '\t')
            p++;
    }
    if (*p == '"') {
        p++;
        return json_copy_escaped_string(&p, value, vlen);
    }
    while (*p >= '0' && *p <= '9') {
        if (used + 1 >= vlen)
            return 0;
        value[used++] = *p++;
    }
    if (!used)
        return 0;
    value[used] = '\0';
    return 1;
}

/* 1 true, 0 false, -1 missing. */
static int json_get_bool(const char *json, const char *key)
{
    const char *p = json_value_at(json, key);

    if (!p)
        return -1;
    if (strncmp(p, "true", 4) == 0 || strncmp(p, "\"true\"", 6) == 0)
        return 1;
    return 0;
}

typedef struct {
    char   buf[TX_REQUEST_BUF];
    size_t len;
    int    err;
} jbuf_t;

static void jb_raw(jbuf_t *jb, const char *s)
{
    size_t n = strlen(s);

    if (jb->err || jb->len + n >= sizeof(jb->buf)) {
        jb->err = 1;
        return;
    }
    memcpy(jb->buf + jb->len, s, n);
    jb->len += n;
    jb->buf[jb->len] = '\0';
}

static void jb_key(jbuf_t *jb, const char *key)
{
    jb_raw(jb, jb->len > 1 ? ",\"" : "\"");
    jb_raw(jb, key);
    jb_raw(jb, "\":");
}

static void jb_str(jbuf_t *jb, const char *key, const char *val)
{
    char esc[512];

    if (json_escape(val, esc, sizeof(esc)) != 0) {
        jb->err = 1;
        return;
    }
    jb_key(jb, key);
    jb_raw(jb, "\"");
    jb_raw(jb, esc);
    jb_raw(jb, "\"");
}

static void jb_long(jbuf_t *jb, const char *key, long v)
{
    char num[32];

    snprintf(num, sizeof(num), "%ld", v);
    jb_key(jb, key);
    jb_raw(jb, num);
}

static void jb_begin(jbuf_t *jb, const char *api, const char *call_id)
{
    jb->len = 0;
    jb->err = 0;
    jb->buf[0] = '\0';
    jb_raw(jb, "{");
    jb_str(jb, "api", api);
    jb_str(jb, "callId", call_id);
}

static void jb_end(jbuf_t *jb)
{
    const char *key = cc_cfg_talkxtra_api_key();
    const char *tenant = cc_cfg_talkxtra_tenant_id();

    if (key[0])
        jb_str(jb, "apiKey", key);
    if (tenant[0])
        jb_str(jb, "tenantId", tenant);
    jb_raw(jb, "}");
}

/* apiKey must never reach the log. */
static void log_request(const char *what, const jbuf_t *jb)
{
    char copy[TX_REQUEST_BUF];
    char *k;

    snprintf(copy, sizeof(copy), "%s", jb->buf);
    k = strstr(copy, "\"apiKey\":\"");
    if (k) {
        char *v = k + strlen("\"apiKey\":\"");
        char *e = strchr(v, '"');
        if (e && e > v) {
            memmove(v + 3, e, strlen(e) + 1);
            memcpy(v, "***", 3);
        }
    }
    PJ_LOG(3, (THIS_FILE, "[TALKXTRA] %s → %s", what, copy));
}

/* ── Slots / hash ────────────────────────────────────────────────────────── */

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static unsigned hash_callid(const char *s)
{
    unsigned h = 5381;
    while (*s)
        h = h * 33 ^ (unsigned char)*s++;
    return h & (TX_HASH_SIZE - 1);
}

static void hash_insert(tx_channel_t *ch, int slot)
{
    unsigned h = hash_callid(ch->slots[slot].call_id);
    while (ch->hash[h])
        h = (h + 1) & (TX_HASH_SIZE - 1);
    ch->hash[h] = slot + 1;
}

/* Caller holds ch->lock. Returns slot index or -1. */
static int hash_find_remove(tx_channel_t *ch, const char *call_id)
{
    unsigned h = hash_callid(call_id);

    while (ch->hash[h]) {
        int idx = ch->hash[h] - 1;
        if (strcmp(ch->slots[idx].call_id, call_id) == 0) {
            unsigned j;
            ch->hash[h] = 0;
            j = (h + 1) & (TX_HASH_SIZE - 1);
            while (ch->hash[j]) {
                int ridx = ch->hash[j] - 1;
                ch->hash[j] = 0;
                hash_insert(ch, ridx);
                j = (j + 1) & (TX_HASH_SIZE - 1);
            }
            return idx;
        }
        h = (h + 1) & (TX_HASH_SIZE - 1);
    }
    return -1;
}

/* Caller holds ch->lock. Oldest pending slot for `msisdn`, or -1. */
static int msisdn_find_remove(tx_channel_t *ch, const char *msisdn)
{
    int i, best = -1;

    for (i = 0; i < TX_MAX_PENDING; i++) {
        if (ch->slots[i].in_use && ch->slots[i].msisdn[0] &&
            strcmp(ch->slots[i].msisdn, msisdn) == 0 &&
            (best < 0 || ch->slots[i].deadline_ms < ch->slots[best].deadline_ms))
            best = i;
    }
    if (best >= 0)
        hash_find_remove(ch, ch->slots[best].call_id);
    return best;
}

static int slot_alloc(tx_channel_t *ch, const char *call_id,
                      const char *msisdn, cc_tx_callback_t cb, void *cb_arg)
{
    int i;

    pthread_mutex_lock(&ch->lock);
    for (i = 0; i < TX_MAX_PENDING; i++) {
        if (!ch->slots[i].in_use) {
            ch->slots[i].in_use = 1;
            snprintf(ch->slots[i].call_id, sizeof(ch->slots[i].call_id),
                     "%s", call_id);
            snprintf(ch->slots[i].msisdn, sizeof(ch->slots[i].msisdn),
                     "%s", msisdn ? msisdn : "");
            ch->slots[i].cb = cb;
            ch->slots[i].cb_arg = cb_arg;
            ch->slots[i].deadline_ms = now_ms() + ch->timeout_ms;
            hash_insert(ch, i);
            pthread_mutex_unlock(&ch->lock);
            return i;
        }
    }
    pthread_mutex_unlock(&ch->lock);
    return -1;
}

static void slot_cancel(tx_channel_t *ch, int slot)
{
    pthread_mutex_lock(&ch->lock);
    if (ch->slots[slot].in_use) {
        hash_find_remove(ch, ch->slots[slot].call_id);
        ch->slots[slot].in_use = 0;
    }
    pthread_mutex_unlock(&ch->lock);
}

/* ── Reply → worker ──────────────────────────────────────────────────────── */

static void fire_callback(cc_tx_callback_t cb, void *cb_arg,
                          const cc_tx_result_t *r)
{
    cc_tx_cb_event_t *e = malloc(sizeof(*e));
    cc_event_t ev;

    if (!e) {
        cc_tx_result_t copy = *r;
        cb(cb_arg, &copy);
        return;
    }
    e->cb = cb;
    e->cb_arg = cb_arg;
    e->result = *r;

    memset(&ev, 0, sizeof(ev));
    ev.type = CC_EV_TX_CB;
    ev.session = NULL;
    ev.data = e;
    snprintf(ev.reason, sizeof(ev.reason), "talkxtra-cb");
    if (cc_worker_post(&ev) != 0) {
        cb(cb_arg, &e->result);
        free(e);
    }
}

static void parse_reply(const tx_channel_t *ch, const char *buf,
                        cc_tx_result_t *r)
{
    memset(r, 0, sizeof(*r));
    json_get_string(buf, "status", r->status, sizeof(r->status));
    json_get_string(buf, "statusCode", r->status_code, sizeof(r->status_code));

    if (ch->is_profile) {
        /* Profile service reply: {msisdn, eligible, source, segment,
         * profiledAt}; source=ERROR / segment=404 means MSISDN not found. */
        int eligible = json_get_bool(buf, "eligible");
        char source[32] = "", segment[32] = "";

        json_get_string(buf, "source", source, sizeof(source));
        json_get_scalar(buf, "segment", segment, sizeof(segment));
        r->ok = eligible == 1 ||
                (eligible == -1 &&
                 (strcasecmp(r->status, "ELIGIBLE") == 0 ||
                  strcasecmp(r->status, "SUCCESS") == 0));
        if (!r->status[0])
            snprintf(r->status, sizeof(r->status), "%s",
                     source[0] ? source : (r->ok ? "ELIGIBLE" : "NOT_ELIGIBLE"));
        snprintf(r->status_code, sizeof(r->status_code), "%s", segment);
        return;
    }

    json_get_scalar(buf, "serviceKeys", r->service_key, sizeof(r->service_key));
    if (!r->service_key[0])
        json_get_scalar(buf, "serviceKey", r->service_key,
                        sizeof(r->service_key));
    json_get_scalar(buf, "subscriptionIdLocation", r->location_id,
                    sizeof(r->location_id));
    /* No placeholder fallback: dialling with the collect-call key would
     * charge the wrong product. */
    r->ok = strcasecmp(r->status, "SUCCESS") == 0 && r->service_key[0];
}

static void drain_channel(tx_channel_t *ch)
{
    char buf[TX_RESPONSE_BUF];
    ssize_t n;

    while ((n = recvfrom(ch->sockfd, buf, sizeof(buf) - 1, 0, NULL, NULL)) > 0) {
        char call_id[128] = "";
        char msisdn[64] = "";
        int idx = -1;
        cc_tx_callback_t cb = NULL;
        void *cb_arg = NULL;

        buf[n] = '\0';
        PJ_LOG(3, (THIS_FILE, "[TALKXTRA] %s reply: %s", ch->name, buf));
        json_get_string(buf, "callId", call_id, sizeof(call_id));
        json_get_scalar(buf, "msisdn", msisdn, sizeof(msisdn));

        pthread_mutex_lock(&ch->lock);
        if (call_id[0])
            idx = hash_find_remove(ch, call_id);
        if (idx < 0 && msisdn[0])
            idx = msisdn_find_remove(ch, msisdn);
        if (idx >= 0) {
            snprintf(call_id, sizeof(call_id), "%s", ch->slots[idx].call_id);
            cb = ch->slots[idx].cb;
            cb_arg = ch->slots[idx].cb_arg;
            ch->slots[idx].in_use = 0;
        }
        pthread_mutex_unlock(&ch->lock);

        if (idx < 0) {
            PJ_LOG(2, (THIS_FILE,
                       "[TALKXTRA] %s unmatched/late reply callId='%s' msisdn='%s'",
                       ch->name, call_id, msisdn));
            continue;
        }
        PJ_LOG(4, (THIS_FILE, "[TALKXTRA] %s reply matched callId=%s",
                   ch->name, call_id));
        {
            cc_tx_result_t r;
            parse_reply(ch, buf, &r);
            fire_callback(cb, cb_arg, &r);
        }
    }
}

static void drain_end_acks(void)
{
    char buf[TX_RESPONSE_BUF];
    ssize_t n;

    while ((n = recvfrom(g_end_sockfd, buf, sizeof(buf) - 1, 0, NULL, NULL)) > 0) {
        buf[n] = '\0';
        PJ_LOG(3, (THIS_FILE, "[TALKXTRA] END ack: %s", buf));
    }
}

static void sweep_timeouts(tx_channel_t *ch)
{
    long long now = now_ms();
    int i;

    pthread_mutex_lock(&ch->lock);
    for (i = 0; i < TX_MAX_PENDING; i++) {
        cc_tx_callback_t cb;
        void *cb_arg;
        cc_tx_result_t r;

        if (!ch->slots[i].in_use || now < ch->slots[i].deadline_ms)
            continue;
        cb = ch->slots[i].cb;
        cb_arg = ch->slots[i].cb_arg;
        PJ_LOG(2, (THIS_FILE, "[TALKXTRA] %s timeout callId=%s",
                   ch->name, ch->slots[i].call_id));
        hash_find_remove(ch, ch->slots[i].call_id);
        ch->slots[i].in_use = 0;
        pthread_mutex_unlock(&ch->lock);

        memset(&r, 0, sizeof(r));
        r.timed_out = 1;
        snprintf(r.status, sizeof(r.status), "TIMEOUT");
        fire_callback(cb, cb_arg, &r);

        pthread_mutex_lock(&ch->lock);
    }
    pthread_mutex_unlock(&ch->lock);
}

static void *dispatcher_thread(void *arg)
{
    pj_thread_desc td;
    pj_thread_t *pj_thread;
    struct epoll_event events[8];

    (void)arg;
    pj_bzero(td, sizeof(td));
    pj_thread_register("talkxtra-disp", td, &pj_thread);

    while (g_running) {
        int n = epoll_wait(g_epollfd, events, 8, TX_EPOLL_MS);
        int i;

        if (n < 0) {
            if (errno == EINTR)
                continue;
            PJ_LOG(1, (THIS_FILE, "[TALKXTRA] epoll_wait: %s", strerror(errno)));
            break;
        }
        for (i = 0; i < n; i++) {
            int fd = events[i].data.fd;
            if (fd == g_profile.sockfd)
                drain_channel(&g_profile);
            else if (fd == g_initiate.sockfd)
                drain_channel(&g_initiate);
            else if (fd == g_end_sockfd)
                drain_end_acks();
        }
        sweep_timeouts(&g_profile);
        sweep_timeouts(&g_initiate);
    }
    return NULL;
}

/* ── Init ────────────────────────────────────────────────────────────────── */

static int open_socket(const char *name, const char *host, int port,
                       int *fd_out, struct sockaddr_in *addr)
{
    int fd;
    int flags;
    int rcvbuf = 1024 * 1024;
    struct epoll_event ev;

    memset(addr, 0, sizeof(*addr));
    addr->sin_family = AF_INET;
    addr->sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &addr->sin_addr) <= 0) {
        PJ_LOG(1, (THIS_FILE, "[TALKXTRA] %s invalid host: %s", name, host));
        return -1;
    }

    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        PJ_LOG(1, (THIS_FILE, "[TALKXTRA] %s socket(): %s", name, strerror(errno)));
        return -1;
    }
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.fd = fd;
    if (epoll_ctl(g_epollfd, EPOLL_CTL_ADD, fd, &ev) < 0) {
        PJ_LOG(1, (THIS_FILE, "[TALKXTRA] %s epoll_ctl: %s", name, strerror(errno)));
        close(fd);
        return -1;
    }

    *fd_out = fd;
    PJ_LOG(3, (THIS_FILE, "[TALKXTRA] %s socket ready → %s:%d", name, host, port));
    return 0;
}

static void close_all(void)
{
    if (g_profile.sockfd >= 0)  { close(g_profile.sockfd);  g_profile.sockfd = -1; }
    if (g_initiate.sockfd >= 0) { close(g_initiate.sockfd); g_initiate.sockfd = -1; }
    if (g_end_sockfd >= 0)      { close(g_end_sockfd);      g_end_sockfd = -1; }
    if (g_epollfd >= 0)         { close(g_epollfd);         g_epollfd = -1; }
}

int cc_talkxtra_init(void)
{
    if (!cc_cfg_talkxtra_enabled()) {
        PJ_LOG(3, (THIS_FILE, "[TALKXTRA] disabled (CC_TALKXTRA_ENABLE)"));
        return 0;
    }

    memset(g_profile.slots, 0, sizeof(g_profile.slots));
    memset(g_profile.hash, 0, sizeof(g_profile.hash));
    memset(g_initiate.slots, 0, sizeof(g_initiate.slots));
    memset(g_initiate.hash, 0, sizeof(g_initiate.hash));
    g_profile.timeout_ms = cc_cfg_talkxtra_profile_timeout_ms();
    g_initiate.timeout_ms = cc_cfg_talkxtra_initiate_timeout_ms();

    g_epollfd = epoll_create1(0);
    if (g_epollfd < 0) {
        PJ_LOG(1, (THIS_FILE, "[TALKXTRA] epoll_create1: %s", strerror(errno)));
        return -1;
    }

    if (open_socket("PROFILE", cc_cfg_talkxtra_profile_host(),
                    cc_cfg_talkxtra_profile_port(),
                    &g_profile.sockfd, &g_profile.addr) != 0 ||
        open_socket("INITIATE", cc_cfg_talkxtra_initiate_host(),
                    cc_cfg_talkxtra_initiate_port(),
                    &g_initiate.sockfd, &g_initiate.addr) != 0 ||
        open_socket("END", cc_cfg_talkxtra_end_host(),
                    cc_cfg_talkxtra_end_port(),
                    &g_end_sockfd, &g_end_addr) != 0)
    {
        close_all();
        return -1;
    }

    g_running = 1;
    if (pthread_create(&g_thread, NULL, dispatcher_thread, NULL) != 0) {
        PJ_LOG(1, (THIS_FILE, "[TALKXTRA] pthread_create failed"));
        g_running = 0;
        close_all();
        return -1;
    }

    g_ready = 1;
    PJ_LOG(3, (THIS_FILE,
               "[TALKXTRA] ready profile_timeout=%dms initiate_timeout=%dms",
               g_profile.timeout_ms, g_initiate.timeout_ms));
    return 0;
}

void cc_talkxtra_destroy(void)
{
    if (!g_ready)
        return;
    g_ready = 0;
    g_running = 0;
    pthread_join(g_thread, NULL);
    close_all();
}

/* ── Requests ────────────────────────────────────────────────────────────── */

static int send_request(tx_channel_t *ch, const char *call_id,
                        const char *msisdn, const jbuf_t *jb,
                        cc_tx_callback_t cb, void *cb_arg)
{
    int slot;
    ssize_t sent;

    if (!g_ready || ch->sockfd < 0 || jb->err) {
        PJ_LOG(1, (THIS_FILE, "[TALKXTRA] %s not sent (ready=%d err=%d)",
                   ch->name, g_ready, jb->err));
        return -1;
    }

    slot = slot_alloc(ch, call_id, msisdn, cb, cb_arg);
    if (slot < 0) {
        PJ_LOG(1, (THIS_FILE, "[TALKXTRA] %s no free slot (max=%d)",
                   ch->name, TX_MAX_PENDING));
        return -1;
    }

    sent = sendto(ch->sockfd, jb->buf, jb->len, 0,
                  (struct sockaddr *)&ch->addr, sizeof(ch->addr));
    if (sent != (ssize_t)jb->len) {
        slot_cancel(ch, slot);
        PJ_LOG(1, (THIS_FILE, "[TALKXTRA] %s sendto failed: %s",
                   ch->name, sent < 0 ? strerror(errno) : "partial"));
        return -1;
    }
    return 0;
}

static void api_timestamp(char *out, size_t len)
{
    if (cc_format_nigeria_time(time(NULL), out, len) != PJ_SUCCESS)
        out[0] = '\0';
}

static void digits_only(const char *in, char *out, size_t len)
{
    size_t n = 0;

    for (; in && *in && n + 1 < len; in++) {
        if (*in >= '0' && *in <= '9')
            out[n++] = *in;
    }
    out[n] = '\0';
}

/* Remove the longest CC_TALKXTRA_PROFILE_STRIP_PREFIXES entry from the
 * caller, either as dialled ("08084" + 234...) or after normalization
 * (CC + "8084" + 234...). Leaves out = normalized when nothing matches. */
static void profile_msisdn(const char *raw, const char *normalized,
                           char *out, size_t out_len)
{
    const char *list = cc_cfg_talkxtra_profile_strip_prefixes();
    char d[128], cc[16], best[128] = "";
    size_t best_plen = 0, cc_len;

    snprintf(out, out_len, "%s", normalized);
    if (list[0] == '\0')
        return;

    digits_only(raw && raw[0] ? raw : normalized, d, sizeof(d));
    digits_only(cc_cfg_default_country_code(), cc, sizeof(cc));
    cc_len = strlen(cc);

    while (*list) {
        const char *comma = strchr(list, ',');
        size_t seg = comma ? (size_t)(comma - list) : strlen(list);
        char p[32], seg_buf[32];
        const char *p_nz;
        size_t plen, nzlen;

        snprintf(seg_buf, sizeof(seg_buf), "%.*s", (int)seg, list);
        digits_only(seg_buf, p, sizeof(p));
        plen = strlen(p);
        p_nz = p;
        while (*p_nz == '0')
            p_nz++;
        nzlen = strlen(p_nz);

        if (plen > best_plen && strlen(d) > plen &&
            strncmp(d, p, plen) == 0) {
            snprintf(best, sizeof(best), "%s", d + plen);
            best_plen = plen;
        } else if (nzlen > 0 && plen > best_plen && cc_len > 0 &&
                   strlen(d) > cc_len + nzlen &&
                   strncmp(d, cc, cc_len) == 0 &&
                   strncmp(d + cc_len, p_nz, nzlen) == 0) {
            snprintf(best, sizeof(best), "%s", d + cc_len + nzlen);
            best_plen = plen;
        }

        list += seg;
        if (*list == ',')
            list++;
    }

    if (best[0] != '\0' &&
        cc_normalize_msisdn(best, out, (pj_size_t)out_len) != PJ_SUCCESS)
        snprintf(out, out_len, "%s", normalized);
}

static int profile_async(cc_session_t *s, cc_tx_callback_t cb, void *cb_arg)
{
    char call_id[128], raw[128], normalized[64], caller[64];
    jbuf_t jb;

    CC_SESSION_LOCK(s);
    snprintf(call_id, sizeof(call_id), "%s", s->call_id);
    snprintf(raw, sizeof(raw), "%s", s->caller_msisdn_raw);
    snprintf(normalized, sizeof(normalized), "%s", s->caller_msisdn);
    CC_SESSION_UNLOCK(s);

    profile_msisdn(raw, normalized, caller, sizeof(caller));
    if (strcmp(caller, normalized) != 0)
        PJ_LOG(3, (THIS_FILE, "[TALKXTRA] PROFILE msisdn %s → %s (strip prefix)",
                   normalized, caller));

    /* Eligibility API takes the bare MSISDN as the whole datagram and
     * replies JSON {msisdn, eligible, source, segment, profiledAt} without
     * callId, so replies are matched by msisdn. */
    jb.err = 0;
    jb.len = (size_t)snprintf(jb.buf, sizeof(jb.buf), "%s", caller);

    PJ_LOG(3, (THIS_FILE, "[TALKXTRA] PROFILE → %s (callId=%s)",
               jb.buf, call_id));
    return send_request(&g_profile, call_id, caller, &jb, cb, cb_arg);
}

int cc_talkxtra_initiate_async(cc_session_t *s,
                               const char *called_msisdn,
                               cc_tx_callback_t cb,
                               void *cb_arg)
{
    char call_id[128], caller[64], ts[64], dtmf[2];
    jbuf_t jb;

    CC_SESSION_LOCK(s);
    snprintf(call_id, sizeof(call_id), "%s", s->call_id);
    snprintf(caller, sizeof(caller), "%s", s->caller_msisdn);
    dtmf[0] = s->tx_digit;
    dtmf[1] = '\0';
    CC_SESSION_UNLOCK(s);
    api_timestamp(ts, sizeof(ts));

    jb_begin(&jb, "TALKXTRA_INITIATE", call_id);
    jb_str(&jb, "callerMsisdn", caller);
    jb_str(&jb, "calledMsisdn", called_msisdn ? called_msisdn : "");
    jb_str(&jb, "dtmf", dtmf);
    jb_str(&jb, "source", cc_cfg_talkxtra_source());
    jb_str(&jb, "timestamp", ts);
    jb_end(&jb);

    log_request("INITIATE", &jb);
    return send_request(&g_initiate, call_id, caller, &jb, cb, cb_arg);
}

void cc_talkxtra_map_end(const char *internal_reason,
                         const char **api_status,
                         const char **api_reason)
{
    const char *status = "FAILED";
    const char *reason = "SYSTEM_ERROR";
    const char *r = internal_reason ? internal_reason : "";

    if (strcmp(r, "NORMAL_CLEARING") == 0) {
        status = "COMPLETED";
        reason = "NORMAL_CLEARING";
    } else if (strcmp(r, "USER_ABANDONED") == 0 ||
               strcmp(r, "REJECTED_BY_SPONSOR") == 0) {
        status = "CANCELLED";
        reason = "USER_ABANDONED";
    } else if (strcmp(r, "NO_ANSWER") == 0 ||
               strcmp(r, "NO_TALKXTRA_DTMF") == 0 ||
               strcmp(r, "NO_CALLTYPE_DTMF") == 0 ||
               strcmp(r, "WRONG_INPUT") == 0 ||
               strcmp(r, "CALLED_UNREACHABLE") == 0) {
        reason = r;
    } else if (strncmp(r, "SPONSOR_UNREACHABLE", 19) == 0) {
        reason = "CALLED_UNREACHABLE";
    }

    if (api_status)
        *api_status = status;
    if (api_reason)
        *api_reason = reason;
}

void cc_talkxtra_send_end(cc_session_t *s)
{
    char call_id[128], caller[64], called[64], icid[128];
    char final_reason[64];
    char start_date[40], end_date[40], connected_date[40];
    time_t start_ts, connected_ts, end_ts;
    const char *api_status, *api_reason;
    long duration = 0;
    int attempts = cc_cfg_talkxtra_end_retries();
    int attempt;
    jbuf_t jb;

    if (!s)
        return;

    CC_SESSION_LOCK(s);
    snprintf(call_id, sizeof(call_id), "%s", s->call_id);
    snprintf(caller, sizeof(caller), "%s", s->caller_msisdn);
    snprintf(called, sizeof(called), "%s", s->b_number);
    snprintf(icid, sizeof(icid), "%s", s->icid);
    snprintf(final_reason, sizeof(final_reason), "%s", s->final_reason);
    start_ts = s->call_start_ts;
    connected_ts = s->call_connected_ts;
    end_ts = s->call_end_ts;
    CC_SESSION_UNLOCK(s);

    cc_talkxtra_map_end(final_reason, &api_status, &api_reason);
    if (connected_ts > 0 && end_ts >= connected_ts)
        duration = (long)(end_ts - connected_ts);

    start_date[0] = end_date[0] = connected_date[0] = '\0';
    cc_format_nigeria_time(start_ts, start_date, sizeof(start_date));
    cc_format_nigeria_time(end_ts, end_date, sizeof(end_date));
    if (strcmp(api_status, "COMPLETED") == 0 && connected_ts > 0)
        cc_format_nigeria_time(connected_ts, connected_date,
                               sizeof(connected_date));
    else
        duration = 0;

    jb_begin(&jb, "TALKXTRA_END", call_id);
    jb_str(&jb, "callerMsisdn", caller);
    jb_str(&jb, "calledMsisdn", called);
    jb_str(&jb, "source", cc_cfg_talkxtra_source());
    jb_long(&jb, "callDuration", duration);
    jb_str(&jb, "status", api_status);
    jb_str(&jb, "reason", api_reason);
    jb_str(&jb, "ICID", icid);
    jb_str(&jb, "startDate", start_date);
    jb_str(&jb, "endDate", end_date);
    jb_str(&jb, "connectedDate", connected_date);
    jb_end(&jb);

    PJ_LOG(3, (THIS_FILE,
               "[TALKXTRA] END map internal_reason=%s → status=%s reason=%s",
               final_reason, api_status, api_reason));
    log_request("END", &jb);

    if (!g_ready || g_end_sockfd < 0 || jb.err) {
        PJ_LOG(1, (THIS_FILE, "[TALKXTRA] END not sent (ready=%d err=%d)",
                   g_ready, jb.err));
        return;
    }

    for (attempt = 1; attempt <= attempts; attempt++) {
        ssize_t sent = sendto(g_end_sockfd, jb.buf, jb.len, 0,
                              (struct sockaddr *)&g_end_addr,
                              sizeof(g_end_addr));
        if (sent == (ssize_t)jb.len) {
            PJ_LOG(3, (THIS_FILE, "[TALKXTRA] END sent attempt=%d", attempt));
            return;
        }
        PJ_LOG(1, (THIS_FILE, "[TALKXTRA] END send failed attempt=%d: %s",
                   attempt, sent < 0 ? strerror(errno) : "partial"));
        if (attempt < attempts) {
            struct timespec pause = {0, 200000000L};
            nanosleep(&pause, NULL);
        }
    }
}

/* ── Call flow ───────────────────────────────────────────────────────────── */

void cc_talkxtra_session_init(cc_session_t *s)
{
    char prefix[32];

    if (!s || !g_ready)
        return;

    CC_SESSION_LOCK(s);
    snprintf(prefix, sizeof(prefix), "%s", s->matched_prefix);
    CC_SESSION_UNLOCK(s);

    /* CC_NEGATIVE_PREFIXES: straight NEGATIVE_BALANCE — never TalkXtra. */
    if (cc_cfg_is_negative_prefix(prefix)) {
        PJ_LOG(3, (THIS_FILE,
                   "[TALKXTRA] skip PROFILE — CC_NEGATIVE_PREFIXES prefix=%s",
                   prefix[0] ? prefix : "-"));
        return;
    }

    /* TalkXtra entry = CC_FUNDLESS_PREFIXES (as before) + ENABLE/ready. */
    if (!cc_cfg_is_fundless_prefix(prefix))
        return;

    CC_SESSION_LOCK(s);
    s->tx_phase = CC_TX_PROFILE;
    /* Menu needs A's RFC2833: answer sendrecv so no re-INVITE is needed. */
    s->a_prompt_dir = 2;
    CC_SESSION_UNLOCK(s);
    PJ_LOG(3, (THIS_FILE,
               "[TALKXTRA] fundless candidate prefix=%s — PROFILE after A CONFIRMED",
               prefix[0] ? prefix : "-"));
}

int cc_talkxtra_is_flow(cc_session_t *s)
{
    int flow;

    if (!s)
        return 0;
    CC_SESSION_LOCK(s);
    flow = s->tx_flow;
    CC_SESSION_UNLOCK(s);
    return flow;
}

int cc_talkxtra_owns_a_prompt(cc_session_t *s)
{
    int owns;

    if (!s)
        return 0;
    CC_SESSION_LOCK(s);
    owns = s->tx_phase != CC_TX_NONE;
    CC_SESSION_UNLOCK(s);
    return owns;
}

static void tx_detach_sink(cc_session_t *s, const char *why)
{
    int was;

    CC_SESSION_LOCK(s);
    was = s->tx_sink_attached;
    s->tx_sink_attached = 0;
    CC_SESSION_UNLOCK(s);
    if (was && cc_rtpengine_enabled())
        cc_rtpengine_dtmf_sink_detach(s, 1, why);
}

/* Stop the menu, store the CDR outcome, play `tag` once and hang up A. */
static void tx_end_with_prompt(cc_session_t *s, cc_prompt_tag_t tag,
                               const char *status, const char *reason)
{
    pjsua_call_id call_a;
    int armed;

    CC_SESSION_LOCK(s);
    if (s->end_reported || s->call_a == PJSUA_INVALID_ID) {
        CC_SESSION_UNLOCK(s);
        return;
    }
    s->tx_phase = CC_TX_ENDING;
    s->tx_menu_seq++;
    s->tx_hold_seq++;
    s->torn_down = 1;
    snprintf(s->final_status, sizeof(s->final_status), "%s", status);
    snprintf(s->final_reason, sizeof(s->final_reason), "%s", reason);
    call_a = s->call_a;
    CC_SESSION_UNLOCK(s);

    PJ_LOG(3, (THIS_FILE, "[TALKXTRA] end status=%s reason=%s prompt=%s",
               status, reason, cc_prompt_tag_name(tag)));

    tx_detach_sink(s, "talkxtra-end");
    leg_a_play_prompt_now_then_hangup(s, tag, PJSIP_SC_OK);

    CC_SESSION_LOCK(s);
    armed = s->a_treatment_running;
    CC_SESSION_UNLOCK(s);
    if (!armed) {
        if (cc_session_call_is_current(s, call_a, 1))
            cc_safe_hangup(call_a, PJSIP_SC_OK);
        cc_session_mark_end(s, status, reason);
    }
}

static void tx_end_now(cc_session_t *s, const char *status, const char *reason)
{
    pjsua_call_id call_a;
    pjsua_player_id pid;

    CC_SESSION_LOCK(s);
    if (s->end_reported || s->call_a == PJSUA_INVALID_ID) {
        CC_SESSION_UNLOCK(s);
        return;
    }
    s->tx_phase = CC_TX_ENDING;
    s->tx_menu_seq++;
    s->tx_hold_seq++;
    s->torn_down = 1;
    call_a = s->call_a;
    pid = s->player_a;
    s->player_a = PJSUA_INVALID_ID;
    CC_SESSION_UNLOCK(s);

    PJ_LOG(3, (THIS_FILE, "[TALKXTRA] end now status=%s reason=%s",
               status, reason));
    tx_detach_sink(s, "talkxtra-end");
    if (pid != PJSUA_INVALID_ID)
        cc_stop_wav(pid, PJSUA_INVALID_ID);
    cc_session_mark_end(s, status, reason);
    if (cc_session_call_is_current(s, call_a, 1))
        cc_safe_hangup(call_a, PJSIP_SC_OK);
}

/* Same readiness rule as the normal waiting prompt in leg_a_on_media_state. */
static int tx_a_media_ready(cc_session_t *s, pjsua_call_id call_a)
{
    pjsua_call_info ci;
    int ready = 1;

    if (call_a == PJSUA_INVALID_ID ||
        pjsua_call_get_info(call_a, &ci) != PJ_SUCCESS)
        return 0;
    if (ci.state != PJSIP_INV_STATE_CONFIRMED || ci.media_cnt == 0 ||
        ci.media[0].status != PJSUA_CALL_MEDIA_ACTIVE)
        return 0;
    if (cc_rtpengine_enabled()) {
        CC_SESSION_LOCK(s);
        ready = s->rtpengine_a_advertised || s->rtpengine_a_reinvite_done;
        CC_SESSION_UNLOCK(s);
    }
    return ready;
}

static void tx_play_menu_prompt(cc_session_t *s, cc_prompt_tag_t tag)
{
    pjsua_call_id call_a;
    pjsua_player_id old_pid, pid;
    unsigned seq;
    int wav_ms = 0;
    int keep = 0;
    cc_event_t ev;
    const char *path = cc_prompt_get_path(tag);

    CC_SESSION_LOCK(s);
    if (s->tx_phase != CC_TX_MENU || s->torn_down ||
        s->call_a == PJSUA_INVALID_ID)
    {
        CC_SESSION_UNLOCK(s);
        return;
    }
    old_pid = s->player_a;
    s->player_a = PJSUA_INVALID_ID;
    seq = ++s->tx_menu_seq;
    call_a = s->call_a;
    CC_SESSION_UNLOCK(s);

    if (old_pid != PJSUA_INVALID_ID)
        cc_stop_wav(old_pid, PJSUA_INVALID_ID);

    pid = cc_start_wav(call_a, path, PJ_FALSE);
    if (pid != PJSUA_INVALID_ID) {
        wav_ms = cc_wav_player_duration_ms(pid);
        CC_SESSION_LOCK(s);
        if (s->tx_phase == CC_TX_MENU && s->tx_menu_seq == seq &&
            s->call_a == call_a && s->player_a == PJSUA_INVALID_ID)
        {
            s->player_a = pid;
            keep = 1;
        }
        CC_SESSION_UNLOCK(s);
        if (!keep) {
            cc_stop_wav(pid, PJSUA_INVALID_ID);
            return;
        }
    } else {
        PJ_LOG(1, (THIS_FILE, "[TALKXTRA] prompt %s failed to start: %s",
                   cc_prompt_tag_name(tag), path));
    }

    if (wav_ms < 0)
        wav_ms = 0;
    PJ_LOG(3, (THIS_FILE,
               "[TALKXTRA] menu prompt=%s path=%s duration=%dms wait=%dms seq=%u",
               cc_prompt_tag_name(tag), path, wav_ms,
               cc_cfg_talkxtra_dtmf_wait_ms(), seq));

    memset(&ev, 0, sizeof(ev));
    ev.type = CC_EV_TX_MENU_TIMEOUT;
    ev.session = s;
    ev.call_a = call_a;
    ev.call_b = PJSUA_INVALID_ID;
    ev.tx_seq = seq;
    snprintf(ev.reason, sizeof(ev.reason), "talkxtra-menu-timer");
    if (cc_worker_post_delayed(&ev, wav_ms + cc_cfg_talkxtra_dtmf_wait_ms()) != 0) {
        PJ_LOG(1, (THIS_FILE, "[TALKXTRA] menu timer not armed — end call"));
        tx_end_now(s, "FAILED", "SYSTEM_ERROR");
    }
}

static void tx_menu_begin(cc_session_t *s)
{
    pjsua_call_id call_a;
    int need_dir = 0;

    CC_SESSION_LOCK(s);
    call_a = s->call_a;
    if (s->tx_phase != CC_TX_MENU || s->tx_menu_seq != 0 || s->torn_down) {
        CC_SESSION_UNLOCK(s);
        return;
    }
    CC_SESSION_UNLOCK(s);

    if (!tx_a_media_ready(s, call_a)) {
        CC_SESSION_LOCK(s);
        s->tx_menu_deferred = 1;
        CC_SESSION_UNLOCK(s);
        PJ_LOG(3, (THIS_FILE, "[TALKXTRA] menu deferred until A media ready"));
        return;
    }

    CC_SESSION_LOCK(s);
    if (s->tx_phase != CC_TX_MENU || s->tx_menu_seq != 0 || s->torn_down) {
        CC_SESSION_UNLOCK(s);
        return;
    }
    s->tx_menu_deferred = 0;
    s->tx_attempts = 0;
    need_dir = cc_rtpengine_enabled() && s->a_prompt_dir != 2;
    s->tx_sink_attached = cc_rtpengine_enabled();
    CC_SESSION_UNLOCK(s);

    PJ_LOG(3, (THIS_FILE, "[TALKXTRA] menu start call_a=%d", call_a));
    if (need_dir)
        leg_a_renegotiate_prompt_direction(s, 2);
    if (cc_rtpengine_enabled())
        cc_rtpengine_dtmf_sink_attach(s, 1, "talkxtra-menu");
    tx_play_menu_prompt(s, CC_PROMPT_TX_MENU);
}

void cc_talkxtra_on_a_media_ready(cc_session_t *s, pjsua_call_id call_a)
{
    int go;

    (void)call_a;
    CC_SESSION_LOCK(s);
    go = s->tx_phase == CC_TX_MENU && s->tx_menu_deferred &&
         s->tx_menu_seq == 0;
    CC_SESSION_UNLOCK(s);
    if (go)
        tx_menu_begin(s);
}

/* Not eligible / profile failed: resume the normal fundless flow. */
static void tx_fallback(cc_session_t *s, const char *why)
{
    pjsua_call_id call_a;

    CC_SESSION_LOCK(s);
    s->tx_phase = CC_TX_NONE;
    /* WAITING (0.1) starts now; B-leg timing counts from here. */
    s->a_confirmed_ms = cc_monotonic_ms();
    if (s->a_confirmed_ts == 0)
        s->a_confirmed_ts = time(NULL);
    call_a = s->call_a;
    CC_SESSION_UNLOCK(s);

    PJ_LOG(3, (THIS_FILE, "[TALKXTRA] fallback to normal low-balance flow: %s",
               why));
    if (call_a != PJSUA_INVALID_ID)
        leg_a_on_media_state(call_a, s);
}

static void tx_profile_cb(void *cb_arg, cc_tx_result_t *r)
{
    cc_session_t *s = (cc_session_t *)cb_arg;
    int alive;

    CC_SESSION_LOCK(s);
    alive = s->tx_phase == CC_TX_PROFILE && !s->torn_down &&
            s->call_a != PJSUA_INVALID_ID;
    CC_SESSION_UNLOCK(s);

    if (!alive) {
        PJ_LOG(3, (THIS_FILE, "[TALKXTRA] profile reply ignored — call gone"));
    } else if (r->ok) {
        PJ_LOG(3, (THIS_FILE, "[TALKXTRA] profile ELIGIBLE status=%s",
                   r->status));
        CC_SESSION_LOCK(s);
        s->tx_phase = CC_TX_MENU;
        s->tx_flow = 1;
        CC_SESSION_UNLOCK(s);
        tx_menu_begin(s);
    } else {
        if (!r->timed_out)
            PJ_LOG(3, (THIS_FILE,
                       "[TALKXTRA] profile NOT eligible source=%s segment=%s",
                       r->status, r->status_code[0] ? r->status_code : "-"));
        tx_fallback(s, r->timed_out ? "profile timeout" : "profile not eligible");
        cc_start_b_leg_after_a_confirmed(s);
    }

    cc_session_release_reason(s, "tx-profile");
}

int cc_talkxtra_start_profile(cc_session_t *s)
{
    int phase, sent;

    if (!s)
        return 0;

    CC_SESSION_LOCK(s);
    phase = s->tx_phase;
    sent = s->tx_profile_sent;
    if (phase == CC_TX_PROFILE && !sent && !s->torn_down)
        s->tx_profile_sent = 1;
    CC_SESSION_UNLOCK(s);

    if (phase == CC_TX_NONE || phase == CC_TX_INITIATE)
        return 0;
    if (phase != CC_TX_PROFILE || sent)
        return 1;

    if (!cc_session_acquire_reason(s, "tx-profile"))
        return 1;
    if (profile_async(s, tx_profile_cb, s) != 0) {
        cc_session_release_reason(s, "tx-profile");
        tx_fallback(s, "profile send failed");
        return 0;
    }
    return 1;
}

int cc_talkxtra_on_a_dtmf(cc_session_t *s, pjsua_call_id call_a, int digit)
{
    int in_menu;
    cc_event_t ev;

    if (!s)
        return 0;
    CC_SESSION_LOCK(s);
    in_menu = s->tx_phase == CC_TX_MENU;
    CC_SESSION_UNLOCK(s);
    if (!in_menu)
        return 0;

    memset(&ev, 0, sizeof(ev));
    ev.type = CC_EV_TX_DIGIT;
    ev.session = s;
    ev.call_a = call_a;
    ev.call_b = PJSUA_INVALID_ID;
    ev.sip_code = digit;
    snprintf(ev.reason, sizeof(ev.reason), "talkxtra-digit");
    if (cc_worker_post(&ev) != 0)
        PJ_LOG(1, (THIS_FILE, "[TALKXTRA] digit post failed digit=%c",
                   (char)digit));
    return 1;
}

void cc_talkxtra_ev_digit(cc_event_t *ev)
{
    cc_session_t *s = ev->session;
    char digit = (char)ev->sip_code;
    int attempts;
    pjsua_player_id pid;

    CC_SESSION_LOCK(s);
    if (s->tx_phase != CC_TX_MENU || s->torn_down || s->call_a != ev->call_a) {
        CC_SESSION_UNLOCK(s);
        PJ_LOG(3, (THIS_FILE, "[TALKXTRA] digit=%c ignored (not in menu)",
                   digit));
        return;
    }

    if (digit == '1' || digit == '2') {
        s->tx_phase = CC_TX_INITIATE;
        s->tx_digit = digit;
        s->tx_menu_seq++;
        pid = s->player_a;
        s->player_a = PJSUA_INVALID_ID;
        CC_SESSION_UNLOCK(s);

        PJ_LOG(3, (THIS_FILE, "[TALKXTRA] digit=%c — initiate", digit));
        if (pid != PJSUA_INVALID_ID)
            cc_stop_wav(pid, PJSUA_INVALID_ID);
        tx_detach_sink(s, "talkxtra-digit");
        cc_start_b_leg_after_a_confirmed(s);
        return;
    }

    if (digit == '0') {
        CC_SESSION_UNLOCK(s);
        PJ_LOG(3, (THIS_FILE, "[TALKXTRA] digit=0 — caller cancelled"));
        tx_end_now(s, "CANCELLED", "USER_ABANDONED");
        return;
    }

    attempts = ++s->tx_attempts;
    CC_SESSION_UNLOCK(s);

    PJ_LOG(3, (THIS_FILE, "[TALKXTRA] invalid digit=%c attempt=%d/%d",
               digit, attempts, cc_cfg_talkxtra_max_attempts()));
    if (attempts >= cc_cfg_talkxtra_max_attempts())
        tx_end_with_prompt(s, CC_PROMPT_TX_UNABLE, "FAILED", "WRONG_INPUT");
    else
        tx_play_menu_prompt(s, CC_PROMPT_TX_INVALID);
}

void cc_talkxtra_ev_menu_timeout(cc_event_t *ev)
{
    cc_session_t *s = ev->session;
    int attempts;

    CC_SESSION_LOCK(s);
    if (s->tx_phase != CC_TX_MENU || s->tx_menu_seq != ev->tx_seq ||
        s->torn_down || s->call_a != ev->call_a)
    {
        CC_SESSION_UNLOCK(s);
        return;
    }
    attempts = ++s->tx_attempts;
    CC_SESSION_UNLOCK(s);

    PJ_LOG(3, (THIS_FILE, "[TALKXTRA] no entry attempt=%d/%d",
               attempts, cc_cfg_talkxtra_max_attempts()));
    if (attempts >= cc_cfg_talkxtra_max_attempts())
        tx_end_with_prompt(s, CC_PROMPT_TX_UNABLE, "FAILED", "NO_TALKXTRA_DTMF");
    else
        tx_play_menu_prompt(s, CC_PROMPT_TX_REMINDER);
}

void cc_talkxtra_play_connecting(cc_session_t *s, pjsua_call_id call_a)
{
    unsigned seq;
    pjsua_player_id pid = PJSUA_INVALID_ID;
    int wav_ms = 0;
    int keep = 0;
    const char *path;
    cc_event_t ev;

    CC_SESSION_LOCK(s);
    if (!s->tx_flow || s->tx_phase != CC_TX_DIALING || s->torn_down ||
        s->accepted || s->call_a != call_a)
    {
        CC_SESSION_UNLOCK(s);
        return;
    }
    seq = ++s->tx_hold_seq;
    CC_SESSION_UNLOCK(s);

    path = cc_prompt_get_path(CC_PROMPT_TX_HOLD);
    pid = cc_start_wav(call_a, path, PJ_FALSE);
    if (pid != PJSUA_INVALID_ID) {
        wav_ms = cc_wav_player_duration_ms(pid);
        CC_SESSION_LOCK(s);
        if (s->tx_flow && s->tx_phase == CC_TX_DIALING &&
            s->tx_hold_seq == seq && s->call_a == call_a &&
            !s->accepted && !s->torn_down &&
            s->player_a == PJSUA_INVALID_ID)
        {
            s->player_a = pid;
            keep = 1;
        }
        CC_SESSION_UNLOCK(s);
        if (!keep) {
            cc_stop_wav(pid, PJSUA_INVALID_ID);
            return;
        }
        PJ_LOG(3, (THIS_FILE,
                   "[TALKXTRA] hold once path=%s duration=%dms seq=%u",
                   path, wav_ms, seq));
    } else {
        PJ_LOG(1, (THIS_FILE,
                   "[TALKXTRA] hold prompt failed: %s — dial tone now",
                   path));
        wav_ms = 0;
    }
    if (wav_ms < 0)
        wav_ms = 0;

    memset(&ev, 0, sizeof(ev));
    ev.type = CC_EV_TX_HOLD_DONE;
    ev.session = s;
    ev.call_a = call_a;
    ev.call_b = PJSUA_INVALID_ID;
    ev.tx_seq = seq;
    snprintf(ev.reason, sizeof(ev.reason), "talkxtra-hold-done");
    if (cc_worker_post_delayed(&ev, wav_ms) != 0)
        PJ_LOG(1, (THIS_FILE, "[TALKXTRA] hold-done timer not armed"));
}

void cc_talkxtra_ev_hold_done(cc_event_t *ev)
{
    cc_session_t *s = ev->session;
    pjsua_call_id call_a = ev->call_a;
    pjsua_player_id old = PJSUA_INVALID_ID;
    pjsua_player_id pid;
    int keep = 0;
    const char *path;

    CC_SESSION_LOCK(s);
    if (!s->tx_flow || s->tx_phase != CC_TX_DIALING ||
        s->tx_hold_seq != ev->tx_seq || s->accepted || s->torn_down ||
        s->call_a != call_a)
    {
        CC_SESSION_UNLOCK(s);
        return;
    }
    old = s->player_a;
    s->player_a = PJSUA_INVALID_ID;
    CC_SESSION_UNLOCK(s);

    if (old != PJSUA_INVALID_ID)
        cc_stop_wav(old, PJSUA_INVALID_ID);

    path = cc_prompt_get_path(CC_PROMPT_DIAL_TONE);
    pid = cc_start_wav(call_a, path, PJ_TRUE);
    if (pid == PJSUA_INVALID_ID) {
        PJ_LOG(1, (THIS_FILE, "[TALKXTRA] dial tone failed: %s", path));
        return;
    }

    CC_SESSION_LOCK(s);
    if (s->tx_flow && s->tx_phase == CC_TX_DIALING &&
        s->tx_hold_seq == ev->tx_seq && s->call_a == call_a &&
        !s->accepted && !s->torn_down &&
        s->player_a == PJSUA_INVALID_ID)
    {
        s->player_a = pid;
        keep = 1;
    }
    CC_SESSION_UNLOCK(s);
    if (!keep)
        cc_stop_wav(pid, PJSUA_INVALID_ID);
    else
        PJ_LOG(3, (THIS_FILE, "[TALKXTRA] dial tone on A path=%s", path));
}

void cc_talkxtra_on_initiate_ok(cc_session_t *s, const cc_tx_result_t *r)
{
    char digit;
    char location[64];

    CC_SESSION_LOCK(s);
    s->tx_phase = CC_TX_DIALING;
    digit = s->tx_digit;
    snprintf(location, sizeof(location), "%s",
             r->location_id[0] ? r->location_id
                               : cc_cfg_talkxtra_location_id(digit));
    snprintf(s->tx_location_id, sizeof(s->tx_location_id), "%s", location);
    CC_SESSION_UNLOCK(s);

    PJ_LOG(3, (THIS_FILE,
               "[TALKXTRA] initiate SUCCESS digit=%c serviceKey=%s location=%s (%s)",
               digit, r->service_key, location[0] ? location : "<none>",
               r->location_id[0] ? "api" : "config"));
}

void cc_talkxtra_on_initiate_failed(cc_session_t *s, const cc_tx_result_t *r)
{
    PJ_LOG(2, (THIS_FILE,
               "[TALKXTRA] initiate failed status=%s statusCode=%s timeout=%d",
               r->status, r->status_code, r->timed_out));
    tx_end_with_prompt(s, CC_PROMPT_TX_NOT_CHARGED, "FAILED", "SYSTEM_ERROR");
}

int cc_talkxtra_on_b_confirmed(cc_session_t *s, pjsua_call_id call_b)
{
    pjsua_call_id call_a;
    cc_event_t ev;

    CC_SESSION_LOCK(s);
    if (!s->tx_flow) {
        CC_SESSION_UNLOCK(s);
        return 0;
    }
    if (s->tx_phase != CC_TX_DIALING || s->accepted || s->torn_down ||
        s->call_b != call_b)
    {
        CC_SESSION_UNLOCK(s);
        return 1;
    }
    s->tx_phase = CC_TX_CONNECTED;
    s->tx_hold_seq++;
    s->accepted = 1;
    s->decision_completed = 1;
    s->decision_digit = '1';
    s->b_collect_done = 1;
    s->accept_transition_pending = 1;
    /* ev_accept_bridge uses this as call_connected_ts. */
    s->b_prompt_start_ts = time(NULL);
    call_a = s->call_a;
    CC_SESSION_UNLOCK(s);

    PJ_LOG(3, (THIS_FILE, "[TALKXTRA] B answered — connect directly (call_b=%d)",
               call_b));

    memset(&ev, 0, sizeof(ev));
    ev.type = CC_EV_ACCEPT_BRIDGE;
    ev.session = s;
    ev.call_a = call_a;
    ev.call_b = call_b;
    snprintf(ev.reason, sizeof(ev.reason), "accept-transition-worker");
    if (cc_worker_post(&ev) != 0) {
        PJ_LOG(1, (THIS_FILE, "[TALKXTRA] bridge post failed — drop call"));
        CC_SESSION_LOCK(s);
        s->accept_transition_pending = 0;
        s->torn_down = 1;
        CC_SESSION_UNLOCK(s);
        cc_session_mark_end(s, "FAILED", "SYSTEM_ERROR");
        if (cc_session_call_is_current(s, call_b, 0))
            cc_safe_hangup(call_b, PJSIP_SC_OK);
        if (cc_session_call_is_current(s, call_a, 1))
            cc_safe_hangup(call_a, PJSIP_SC_OK);
    }
    return 1;
}

int cc_talkxtra_on_b_failed(cc_session_t *s, int sip_status)
{
    const char *status = "FAILED";
    const char *reason = "CALLED_UNREACHABLE";

    if (!cc_talkxtra_is_flow(s))
        return 0;

    switch (sip_status) {
    case PJSIP_SC_DECLINE:
        status = "CANCELLED";
        reason = "USER_ABANDONED";
        break;
    case PJSIP_SC_REQUEST_TIMEOUT:
    case PJSIP_SC_REQUEST_TERMINATED:
        reason = "NO_ANSWER";
        break;
    default:
        break;
    }

    PJ_LOG(3, (THIS_FILE, "[TALKXTRA] B failed before answer sip=%d → %s/%s",
               sip_status, status, reason));
    tx_end_with_prompt(s, CC_PROMPT_TX_B_NOT_CHARGED, status, reason);
    return 1;
}
