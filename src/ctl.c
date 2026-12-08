/*
 * ctl.c — localhost Unix-socket ops CLI for Collect Call B2BUA.
 *
 * Idle cost: one blocked accept thread (~0% CPU). Commands are on-demand only;
 * status uses cheap counters (no pjsua_dump). calls walks pjsua_enum_calls and
 * dedupes by session_serial.
 */

#include "ctl.h"
#include "runtime_config.h"
#include "rtpengine.h"
#include "session.h"
#include "talkxtra.h"
#include "worker.h"

#include <pjsua-lib/pjsua.h>

#include <pj/log.h>

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/time.h>
#include <unistd.h>

#define THIS_FILE "ctl.c"
#define CC_CTL_MAX_CLIENTS_BURST 32
#define CC_CTL_RESP_MAX (256 * 1024)
#define CC_CTL_LINE_MAX 512
#define CC_CTL_CALLS_CAP 1024

static pthread_t g_ctl_thread;
static int g_ctl_started = 0;
static volatile int g_ctl_running = 0;
static int g_listen_fd = -1;
static char g_sock_path[160];
static long long g_last_cmd_ms = 0;

static long long now_ms(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (long long)tv.tv_sec * 1000LL + tv.tv_usec / 1000LL;
}

static const char *tx_phase_name(int phase)
{
    switch (phase) {
    case CC_TX_NONE: return "NONE";
    case CC_TX_PROFILE: return "PROFILE";
    case CC_TX_MENU: return "MENU";
    case CC_TX_INITIATE: return "INITIATE";
    case CC_TX_DIALING: return "DIALING";
    case CC_TX_CONNECTED: return "CONNECTED";
    case CC_TX_ENDING: return "ENDING";
    default: return "?";
    }
}

static int rate_ok(void)
{
    long long n = now_ms();
    if (g_last_cmd_ms && n - g_last_cmd_ms < 50)
        return 0;
    g_last_cmd_ms = n;
    return 1;
}

static void cmd_help(char *out, size_t out_sz)
{
    snprintf(out, out_sz,
             "collectctl commands:\n"
             "  help                         this text\n"
             "  status                       live/active_calls/queues/rss (cheap)\n"
             "  calls                        active sessions (deduped)\n"
             "  call <serial|sip_call_id>    one session\n"
             "  quit                         close connection\n");
}

static void cmd_status(char *out, size_t out_sz)
{
    int timer_heap = 0, wq = 0, aq = 0;
    unsigned long timer_drops = 0, wq_drops = 0;
    unsigned active_calls = 0;
    int re_map = 0;
    long rss_kib = 0, threads = 0;
    FILE *f;
    char line[128];

    cc_worker_get_queue_stats(&timer_heap, &wq, &aq, &timer_drops, &wq_drops);
    if (pjsua_get_state() >= PJSUA_STATE_INIT)
        active_calls = pjsua_call_get_count();
    re_map = cc_rtpengine_re_map_count();

    f = fopen("/proc/self/status", "r");
    if (f) {
        while (fgets(line, sizeof(line), f)) {
            long v = 0;
            if (sscanf(line, "VmRSS: %ld", &v) == 1)
                rss_kib = v;
            else if (sscanf(line, "Threads: %ld", &v) == 1)
                threads = v;
        }
        fclose(f);
    }

    snprintf(out, out_sz,
             "ok live=%d active_calls=%u re_map=%d "
             "timer_heap=%d wq=%d aq=%d timer_drops=%lu wq_drops=%lu "
             "rss_mib=%ld threads=%ld sip_port=%d sock=%s\n",
             cc_session_live_count(),
             active_calls,
             re_map,
             timer_heap, wq, aq, timer_drops, wq_drops,
             rss_kib / 1024, threads,
             cc_cfg_local_sip_port(),
             g_sock_path[0] ? g_sock_path : "-");
}

typedef struct {
    unsigned      serial;
    cc_session_t *s;
} cc_ctl_sess_ref;

static int collect_live_sessions(cc_ctl_sess_ref *out, int cap)
{
    pjsua_call_id ids[CC_CTL_CALLS_CAP];
    unsigned n = CC_CTL_CALLS_CAP;
    int count = 0;
    unsigned i, j;

    if (pjsua_get_state() < PJSUA_STATE_INIT)
        return 0;
    if (pjsua_enum_calls(ids, &n) != PJ_SUCCESS)
        return 0;

    for (i = 0; i < n && count < cap; i++) {
        cc_session_t *s = (cc_session_t *)pjsua_call_get_user_data(ids[i]);
        unsigned serial;
        int seen = 0;

        if (!s)
            continue;
        CC_SESSION_LOCK(s);
        serial = s->session_serial;
        CC_SESSION_UNLOCK(s);
        if (serial == 0)
            continue;
        for (j = 0; j < (unsigned)count; j++) {
            if (out[j].serial == serial) {
                seen = 1;
                break;
            }
        }
        if (seen)
            continue;
        out[count].serial = serial;
        out[count].s = s;
        count++;
    }
    return count;
}

static void format_session_line(cc_session_t *s, char *line, size_t line_sz)
{
    unsigned serial;
    pjsua_call_id call_a, call_b;
    char call_id[128];
    char prefix[32];
    char re_id[64];
    char a_msisdn[64];
    char b_msisdn[64];
    int fundless, tx_flow, tx_phase, torn, accepted;

    CC_SESSION_LOCK(s);
    serial = s->session_serial;
    call_a = s->call_a;
    call_b = s->call_b;
    snprintf(call_id, sizeof(call_id), "%s", s->call_id);
    snprintf(prefix, sizeof(prefix), "%s", s->matched_prefix);
    snprintf(re_id, sizeof(re_id), "%s",
             s->rtpengine_call_id[0] ? s->rtpengine_call_id : "-");
    snprintf(a_msisdn, sizeof(a_msisdn), "%s",
             s->caller_msisdn[0] ? s->caller_msisdn : "-");
    snprintf(b_msisdn, sizeof(b_msisdn), "%s",
             s->b_number[0] ? s->b_number : "-");
    fundless = s->fundless;
    tx_flow = s->tx_flow;
    tx_phase = s->tx_phase;
    torn = s->torn_down;
    accepted = s->accepted;
    CC_SESSION_UNLOCK(s);

    snprintf(line, line_sz,
             "serial=%u sip_call_id=%s a_slot=%d b_slot=%d re=%s "
             "a=%s b=%s prefix=%s fundless=%d tx_flow=%d tx_phase=%s "
             "accepted=%d torn=%d\n",
             serial,
             call_id[0] ? call_id : "-",
             (int)call_a, (int)call_b,
             re_id,
             a_msisdn, b_msisdn,
             prefix[0] ? prefix : "-",
             fundless, tx_flow, tx_phase_name(tx_phase),
             accepted, torn);
}

static void cmd_calls(char *out, size_t out_sz)
{
    cc_ctl_sess_ref refs[CC_CTL_CALLS_CAP];
    int n, i;
    size_t used = 0;
    int wr;

    n = collect_live_sessions(refs, CC_CTL_CALLS_CAP);
    wr = snprintf(out, out_sz, "ok count=%d\n", n);
    if (wr < 0 || (size_t)wr >= out_sz)
        return;
    used = (size_t)wr;

    for (i = 0; i < n; i++) {
        char line[512];
        size_t len;

        format_session_line(refs[i].s, line, sizeof(line));
        len = strlen(line);
        if (used + len + 1 >= out_sz) {
            snprintf(out + used, out_sz - used, "... truncated\n");
            return;
        }
        memcpy(out + used, line, len);
        used += len;
        out[used] = '\0';
    }
}

static void cmd_call(const char *key, char *out, size_t out_sz)
{
    cc_ctl_sess_ref refs[CC_CTL_CALLS_CAP];
    int n, i;
    unsigned want_serial = 0;
    char *end = NULL;

    if (!key || !key[0]) {
        snprintf(out, out_sz, "err usage: call <serial|sip_call_id>\n");
        return;
    }

    want_serial = (unsigned)strtoul(key, &end, 10);
    if (!end || *end != '\0')
        want_serial = 0;

    n = collect_live_sessions(refs, CC_CTL_CALLS_CAP);
    for (i = 0; i < n; i++) {
        cc_session_t *s = refs[i].s;
        int match = 0;
        char cid[128];

        if (want_serial && refs[i].serial == want_serial)
            match = 1;
        else {
            CC_SESSION_LOCK(s);
            snprintf(cid, sizeof(cid), "%s", s->call_id);
            CC_SESSION_UNLOCK(s);
            if (cid[0] && strcmp(cid, key) == 0)
                match = 1;
        }
        if (!match)
            continue;
        {
            char line[512];
            format_session_line(s, line, sizeof(line));
            snprintf(out, out_sz, "ok\n%s", line);
        }
        return;
    }
    snprintf(out, out_sz, "err not found key=%s live=%d\n", key,
             cc_session_live_count());
}

static void handle_line(const char *line, char *out, size_t out_sz)
{
    char cmd[64];
    char arg[256];
    const char *p = line;

    out[0] = '\0';
    while (*p == ' ' || *p == '\t')
        p++;
    if (*p == '\0') {
        snprintf(out, out_sz, "err empty\n");
        return;
    }

    cmd[0] = arg[0] = '\0';
    if (sscanf(p, "%63s %255s", cmd, arg) < 1) {
        snprintf(out, out_sz, "err parse\n");
        return;
    }

    if (strcmp(cmd, "help") == 0 || strcmp(cmd, "?") == 0) {
        cmd_help(out, out_sz);
        return;
    }
    if (strcmp(cmd, "status") == 0) {
        cmd_status(out, out_sz);
        return;
    }
    if (strcmp(cmd, "calls") == 0) {
        cmd_calls(out, out_sz);
        return;
    }
    if (strcmp(cmd, "call") == 0) {
        cmd_call(arg, out, out_sz);
        return;
    }
    if (strcmp(cmd, "quit") == 0 || strcmp(cmd, "exit") == 0) {
        snprintf(out, out_sz, "ok bye\n");
        return;
    }
    snprintf(out, out_sz, "err unknown cmd=%s (try help)\n", cmd);
}

static int ctl_write_all(int fd, const char *buf, size_t len)
{
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            return -1;
        off += (size_t)n;
    }
    return 0;
}

static void serve_client(int cfd)
{
    char req[CC_CTL_LINE_MAX];
    char *resp;
    ssize_t n;
    size_t used = 0;

    resp = (char *)malloc(CC_CTL_RESP_MAX);
    if (!resp) {
        const char *oom = "err oom\n";
        (void)ctl_write_all(cfd, oom, strlen(oom));
        return;
    }

    while (g_ctl_running) {
        char ch;
        n = read(cfd, &ch, 1);
        if (n <= 0)
            break;
        if (ch == '\r')
            continue;
        if (ch == '\n') {
            req[used] = '\0';
            if (!rate_ok()) {
                const char *busy = "err rate-limited\n";
                if (ctl_write_all(cfd, busy, strlen(busy)) != 0)
                    break;
            } else {
                handle_line(req, resp, CC_CTL_RESP_MAX);
                if (ctl_write_all(cfd, resp, strlen(resp)) != 0)
                    break;
            }
            if (strncmp(req, "quit", 4) == 0 || strncmp(req, "exit", 4) == 0)
                break;
            used = 0;
            continue;
        }
        if (used + 1 < sizeof(req))
            req[used++] = ch;
    }
    free(resp);
}

static void *ctl_thread_main(void *arg)
{
    pj_thread_desc desc;
    pj_thread_t *pj_thr = NULL;

    (void)arg;
    /* Must register before PJ_LOG / pjsua_* (assert in pj_thread_this). */
    memset(desc, 0, sizeof(desc));
    if (pj_thread_register("cc_ctl", desc, &pj_thr) != PJ_SUCCESS) {
        fprintf(stderr, "[CTL] pj_thread_register failed\n");
        return NULL;
    }

    PJ_LOG(3, (THIS_FILE, "[CTL] listening on unix:%s", g_sock_path));

    while (g_ctl_running) {
        int cfd;
        struct sockaddr_un peer;
        socklen_t plen = sizeof(peer);

        cfd = accept(g_listen_fd, (struct sockaddr *)&peer, &plen);
        if (cfd < 0) {
            if (!g_ctl_running)
                break;
            if (errno == EINTR)
                continue;
            PJ_LOG(2, (THIS_FILE, "[CTL] accept: %s", strerror(errno)));
            continue;
        }
        serve_client(cfd);
        close(cfd);
    }
    return NULL;
}

static void sanitize_host(const char *in, char *out, size_t out_sz)
{
    size_t i, o = 0;

    if (!in || !in[0])
        in = "unknown";
    for (i = 0; in[i] && o + 1 < out_sz; i++) {
        char c = in[i];
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
            (c >= 'A' && c <= 'Z') || c == '-' || c == '_')
            out[o++] = c;
        else
            out[o++] = '_';
    }
    out[o] = '\0';
    if (o == 0)
        snprintf(out, out_sz, "unknown");
}

static void resolve_sock_path(char *buf, size_t buflen)
{
    const char *env = getenv("CC_CTL_SOCK");
    char host_safe[80];

    if (env && env[0]) {
        snprintf(buf, buflen, "%s", env);
        return;
    }
    /* Include host so multi-instance same SIP port (different CC_LOCAL_HOST)
     * does not collide on one /tmp sock. */
    sanitize_host(cc_cfg_local_host(), host_safe, sizeof(host_safe));
    snprintf(buf, buflen, "/tmp/collect_call_%s_%d.ctl",
             host_safe, cc_cfg_local_sip_port());
}

pj_status_t cc_ctl_start(void)
{
    const char *en;
    struct sockaddr_un addr;
    int fd;
    int on = 1;

    en = getenv("CC_CTL_ENABLE");
    if (en && (en[0] == '0') && en[1] == '\0') {
        PJ_LOG(3, (THIS_FILE, "[CTL] disabled (CC_CTL_ENABLE=0)"));
        return PJ_SUCCESS;
    }
    if (g_ctl_started)
        return PJ_SUCCESS;

    resolve_sock_path(g_sock_path, sizeof(g_sock_path));
    unlink(g_sock_path);

    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        PJ_LOG(1, (THIS_FILE, "[CTL] socket: %s", strerror(errno)));
        return PJ_EUNKNOWN;
    }
#ifdef SO_REUSEADDR
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
#endif

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(g_sock_path) >= sizeof(addr.sun_path)) {
        PJ_LOG(1, (THIS_FILE, "[CTL] path too long: %s", g_sock_path));
        close(fd);
        return PJ_EINVAL;
    }
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", g_sock_path);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        PJ_LOG(1, (THIS_FILE, "[CTL] bind %s: %s", g_sock_path, strerror(errno)));
        close(fd);
        return PJ_EUNKNOWN;
    }
    (void)chmod(g_sock_path, 0600);
    if (listen(fd, CC_CTL_MAX_CLIENTS_BURST) != 0) {
        PJ_LOG(1, (THIS_FILE, "[CTL] listen: %s", strerror(errno)));
        close(fd);
        unlink(g_sock_path);
        return PJ_EUNKNOWN;
    }

    g_listen_fd = fd;
    g_ctl_running = 1;
    if (pthread_create(&g_ctl_thread, NULL, ctl_thread_main, NULL) != 0) {
        PJ_LOG(1, (THIS_FILE, "[CTL] pthread_create failed"));
        g_ctl_running = 0;
        close(fd);
        g_listen_fd = -1;
        unlink(g_sock_path);
        return PJ_EUNKNOWN;
    }
    g_ctl_started = 1;
    PJ_LOG(3, (THIS_FILE,
               "[CTL] started sock=%s (collectctl / scripts/collectctl)",
               g_sock_path));
    return PJ_SUCCESS;
}

void cc_ctl_stop(void)
{
    int wake;

    if (!g_ctl_started)
        return;

    g_ctl_running = 0;

    /* Unblock accept() */
    wake = socket(AF_UNIX, SOCK_STREAM, 0);
    if (wake >= 0 && g_sock_path[0]) {
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", g_sock_path);
        (void)connect(wake, (struct sockaddr *)&addr, sizeof(addr));
        close(wake);
    }

    if (g_listen_fd >= 0) {
        close(g_listen_fd);
        g_listen_fd = -1;
    }
    pthread_join(g_ctl_thread, NULL);
    unlink(g_sock_path);
    g_ctl_started = 0;
    PJ_LOG(3, (THIS_FILE, "[CTL] stopped"));
}
