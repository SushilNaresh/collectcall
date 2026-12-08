#include "app_logger.h"
#include "config.h"
#include "runtime_config.h"

#include <pj/log.h>

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

/* Kept without PJ_LOG_HAS_TIME — writer prepends calendar date+time so a
 * pj_log_set_decor(0) race in pjsua log_call_dump cannot blank timestamps. */
#define CC_LOG_DECOR_BASE (PJ_LOG_HAS_SENDER | PJ_LOG_HAS_NEWLINE | \
                           PJ_LOG_HAS_SPACE | PJ_LOG_HAS_THREAD_SWC | \
                           PJ_LOG_HAS_INDENT)

#define CC_LOG_PATH_MAX 1024

static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;
static FILE *g_log_file = NULL;
static char g_log_dir[CC_LOG_PATH_MAX] = "";
static char g_log_path[CC_LOG_PATH_MAX] = "console-only";
static long long g_log_bytes_written = 0;

static int ensure_one_directory(const char *path)
{
    struct stat st;

    if (stat(path, &st) == 0) {
        if (S_ISDIR(st.st_mode))
            return 0;
        errno = ENOTDIR;
        return -1;
    }

    if (errno != ENOENT)
        return -1;

    if (mkdir(path, 0750) == 0)
        return 0;

    if (errno == EEXIST &&
        stat(path, &st) == 0 &&
        S_ISDIR(st.st_mode))
    {
        return 0;
    }

    return -1;
}

static int ensure_directory_tree(const char *directory)
{
    char path[CC_LOG_PATH_MAX];
    char *p;
    size_t len;

    if (!directory || directory[0] == '\0') {
        errno = EINVAL;
        return -1;
    }

    len = strlen(directory);
    if (len >= sizeof(path)) {
        errno = ENAMETOOLONG;
        return -1;
    }

    memcpy(path, directory, len + 1);
    while (len > 1 && path[len - 1] == '/')
        path[--len] = '\0';

    for (p = path + 1; *p != '\0'; ++p) {
        if (*p != '/' || p[-1] == '/')
            continue;

        *p = '\0';
        if (ensure_one_directory(path) != 0)
            return -1;
        *p = '/';
    }

    return ensure_one_directory(path);
}

/* Opens a new log file with a fresh timestamp; called with g_log_lock held. */
static int open_new_log_file(void)
{
    char timestamp[32];
    struct tm local_tm;
    time_t now;
    int path_len, fd;
    FILE *file;
    char new_path[CC_LOG_PATH_MAX];

    now = time(NULL);
    if (localtime_r(&now, &local_tm) == NULL ||
        strftime(timestamp, sizeof(timestamp), "%Y%m%d_%H%M%S", &local_tm) == 0)
        return -1;

    path_len = snprintf(new_path, sizeof(new_path), "%s/%s_%s_%ld.log",
                        g_log_dir, CC_APP_LOG_PREFIX, timestamp, (long)getpid());
    if (path_len < 0 || (size_t)path_len >= sizeof(new_path))
        return -1;

    fd = open(new_path, O_WRONLY | O_CREAT | O_APPEND, CC_APP_LOG_FILE_MODE);
    if (fd < 0)
        return -1;

    file = fdopen(fd, "a");
    if (!file) { close(fd); return -1; }

    setvbuf(file, NULL, _IOLBF, 0);

    if (g_log_file) {
        fflush(g_log_file);
        fclose(g_log_file);
    }
    g_log_file = file;
    g_log_bytes_written = 0;
    snprintf(g_log_path, sizeof(g_log_path), "%s", new_path);

    /* Banner so rotated files still show calendar start even before first PJ line. */
    {
        char banner[320];
        int n = snprintf(banner, sizeof(banner),
                         "---------- log open %04d-%02d-%02d %02d:%02d:%02d "
                         "pid=%ld path=%s ----------\n",
                         local_tm.tm_year + 1900, local_tm.tm_mon + 1,
                         local_tm.tm_mday, local_tm.tm_hour, local_tm.tm_min,
                         local_tm.tm_sec, (long)getpid(), new_path);
        if (n > 0 && (size_t)n < sizeof(banner))
            g_log_bytes_written += (long long)fwrite(banner, 1, (size_t)n,
                                                     g_log_file);
    }
    return 0;
}

/* Format "YYYY-MM-DD HH:MM:SS.mmm " into out; returns length or 0 on failure. */
static int format_log_timestamp(char *out, size_t out_len)
{
    struct timeval tv;
    struct tm local_tm;
    time_t sec;
    int n;

    if (gettimeofday(&tv, NULL) != 0)
        return 0;
    sec = tv.tv_sec;
    if (localtime_r(&sec, &local_tm) == NULL)
        return 0;
    n = snprintf(out, out_len, "%04d-%02d-%02d %02d:%02d:%02d.%03ld ",
                 local_tm.tm_year + 1900, local_tm.tm_mon + 1, local_tm.tm_mday,
                 local_tm.tm_hour, local_tm.tm_min, local_tm.tm_sec,
                 (long)(tv.tv_usec / 1000));
    if (n < 0 || (size_t)n >= out_len)
        return 0;
    return n;
}

static void heal_pj_log_decor(void)
{
    unsigned d = pj_log_get_decor();
    /* log_call_dump races can leave decor at 0; restore sender/newline flags.
     * TIME stays off — we prepend date+time ourselves. */
    if ((d & PJ_LOG_HAS_SENDER) == 0)
        pj_log_set_decor(CC_LOG_DECOR_BASE);
}

static int set_effective_directory(void)
{
    const char *configured = cc_cfg_log_dir();
    size_t len;

    if (!configured || configured[0] == '\0')
        configured = "logs";

    len = strlen(configured);
    if (len >= sizeof(g_log_dir)) {
        errno = ENAMETOOLONG;
        return -1;
    }

    memcpy(g_log_dir, configured, len + 1);
    while (len > 1 && g_log_dir[len - 1] == '/')
        g_log_dir[--len] = '\0';

    return 0;
}

int cc_app_logger_init(void)
{
#if CC_APP_LOG_ENABLE
    if (set_effective_directory() != 0) {
        fprintf(stderr, "[LOGGER] invalid log directory: %s\n", strerror(errno));
        return -1;
    }

    if (ensure_directory_tree(g_log_dir) != 0) {
        fprintf(stderr,
                "[LOGGER] cannot create/use log directory '%s': %s; "
                "continuing with console logging\n",
                g_log_dir, strerror(errno));
        return -1;
    }

    if (open_new_log_file() != 0) {
        fprintf(stderr,
                "[LOGGER] cannot open initial log file; "
                "continuing with console logging\n");
        snprintf(g_log_path, sizeof(g_log_path), "%s", "console-only");
        return -1;
    }
#else
    if (set_effective_directory() != 0)
        snprintf(g_log_dir, sizeof(g_log_dir), "%s", "logs");
#endif

    return 0;
}

void cc_app_logger_writer(int level, const char *data, int len)
{
    char ts[40];
    int ts_len;
    int needs_nl;

    (void)level;

    if (!data || len <= 0)
        return;

    needs_nl = (data[len - 1] != '\n');
    heal_pj_log_decor();
    ts_len = format_log_timestamp(ts, sizeof(ts));

    /* Single lock: rotate check + timestamp + payload (+ newline). */
    pthread_mutex_lock(&g_log_lock);

#if CC_APP_LOG_ENABLE
    if (g_log_file) {
#if CC_APP_LOG_MAX_SIZE_MB > 0
        long long max_bytes = (long long)(CC_APP_LOG_MAX_SIZE_MB) * 1024 * 1024;
        long long need = (long long)len + (ts_len > 0 ? ts_len : 0) +
                         (needs_nl ? 1 : 0);
        if (g_log_bytes_written + need > max_bytes)
            open_new_log_file();
#endif
        if (ts_len > 0) {
            char buf[4096];
            size_t total = (size_t)ts_len + (size_t)len + (needs_nl ? 1u : 0u);
            if (total < sizeof(buf)) {
                memcpy(buf, ts, (size_t)ts_len);
                memcpy(buf + ts_len, data, (size_t)len);
                if (needs_nl)
                    buf[ts_len + len] = '\n';
                g_log_bytes_written += (long long)fwrite(buf, 1, total,
                                                         g_log_file);
            } else {
                g_log_bytes_written += (long long)fwrite(ts, 1, (size_t)ts_len,
                                                         g_log_file);
                g_log_bytes_written += (long long)fwrite(data, 1, (size_t)len,
                                                         g_log_file);
                if (needs_nl) {
                    fputc('\n', g_log_file);
                    g_log_bytes_written++;
                }
            }
        } else if (needs_nl) {
            char buf[4096];
            if ((size_t)len + 1 < sizeof(buf)) {
                memcpy(buf, data, (size_t)len);
                buf[len] = '\n';
                g_log_bytes_written += (long long)fwrite(buf, 1,
                                           (size_t)(len + 1), g_log_file);
            } else {
                g_log_bytes_written += (long long)fwrite(data, 1,
                                           (size_t)len, g_log_file);
                fputc('\n', g_log_file);
                g_log_bytes_written++;
            }
        } else {
            g_log_bytes_written += (long long)fwrite(data, 1,
                                       (size_t)len, g_log_file);
        }
#if CC_APP_LOG_FLUSH_ALWAYS
        fflush(g_log_file);
#endif
    }
#endif

#if CC_APP_LOG_TO_CONSOLE
    if (ts_len > 0)
        fwrite(ts, 1, (size_t)ts_len, stdout);
    fwrite(data, 1, (size_t)len, stdout);
    if (needs_nl) fputc('\n', stdout);
#if CC_APP_LOG_FLUSH_ALWAYS
    fflush(stdout);
#endif
#endif

    pthread_mutex_unlock(&g_log_lock);
}

void cc_app_logger_install_pj_writer(void)
{
    pj_log_set_log_func(&cc_app_logger_writer);
}

void cc_app_logger_close(void)
{
    pthread_mutex_lock(&g_log_lock);
    if (g_log_file) {
        fflush(g_log_file);
        fclose(g_log_file);
        g_log_file = NULL;
    }
    pthread_mutex_unlock(&g_log_lock);
}

const char *cc_app_logger_path(void)
{
    return g_log_path;
}

const char *cc_app_logger_dir(void)
{
    return g_log_dir[0] ? g_log_dir : "logs";
}
