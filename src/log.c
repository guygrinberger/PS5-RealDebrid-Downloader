#ifndef __PROSPERO__
#define _DEFAULT_SOURCE
#endif
#include "log.h"
#include "util.h"

#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define LOG_RING_LINES 400
#define LOG_LINE_MAX   512
#define LOG_FILE_MAX   (2 * 1024 * 1024)

static pthread_mutex_t g_log_mx = PTHREAD_MUTEX_INITIALIZER;
static char            g_ring[LOG_RING_LINES][LOG_LINE_MAX];
static int             g_ring_head = 0;
static int             g_ring_count = 0;
static char            g_log_path[1024];
static FILE           *g_log_fp = NULL;
static volatile int    g_crash_fd = -1;

/* Async-signal-safe crash recorder: appends fatal signal notice straight to app.log */
static void crash_signal_handler(int sig) {
    int fd = g_crash_fd;
    if (fd >= 0) {
        const char *msg = "\n[CRASH] Fatal signal caught (";
        (void)write(fd, msg, strlen(msg));
        const char *name = "UNKNOWN";
        switch (sig) {
            case SIGSEGV: name = "SIGSEGV"; break;
            case SIGBUS:  name = "SIGBUS";  break;
            case SIGABRT: name = "SIGABRT"; break;
            case SIGILL:  name = "SIGILL";  break;
            case SIGFPE:  name = "SIGFPE";  break;
            default: break;
        }
        (void)write(fd, name, strlen(name));
        const char *tail = ") — process terminated.\n";
        (void)write(fd, tail, strlen(tail));
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

void log_install_crash_handler(void) {
    signal(SIGSEGV, crash_signal_handler);
    signal(SIGBUS,  crash_signal_handler);
    signal(SIGABRT, crash_signal_handler);
    signal(SIGILL,  crash_signal_handler);
    signal(SIGFPE,  crash_signal_handler);
}

void log_init(const char *data_dir) {
    pthread_mutex_lock(&g_log_mx);
    if (g_log_fp) {
        fclose(g_log_fp);
        g_log_fp = NULL;
        g_crash_fd = -1;
    }
    if (data_dir && *data_dir) {
        char ldir[1024];
        snprintf(ldir, sizeof(ldir), "%s/logs", data_dir);
        mkdir_p(ldir);
        snprintf(g_log_path, sizeof(g_log_path), "%s/logs/app.log", data_dir);
        g_log_fp = fopen(g_log_path, "a");
        if (g_log_fp) g_crash_fd = fileno(g_log_fp);
    }
    pthread_mutex_unlock(&g_log_mx);
}

void log_close(void) {
    pthread_mutex_lock(&g_log_mx);
    if (g_log_fp) {
        fclose(g_log_fp);
        g_log_fp = NULL;
        g_crash_fd = -1;
    }
    pthread_mutex_unlock(&g_log_mx);
}

static void log_write(const char *level, const char *fmt, va_list ap) {
    char raw[LOG_LINE_MAX];
    char masked[LOG_LINE_MAX];
    char final_line[LOG_LINE_MAX];

    vsnprintf(raw, sizeof(raw), fmt, ap);
    mask_secrets(raw, masked, sizeof(masked));

    time_t t = time(NULL);
    struct tm tm_buf;
    localtime_r(&t, &tm_buf);
    char ts[32];
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm_buf);
    snprintf(final_line, sizeof(final_line), "[%s] [%s] %s", ts, level, masked);

    pthread_mutex_lock(&g_log_mx);
    str_copy(g_ring[g_ring_head], LOG_LINE_MAX, final_line);
    g_ring_head = (g_ring_head + 1) % LOG_RING_LINES;
    if (g_ring_count < LOG_RING_LINES) g_ring_count++;

    if (g_log_fp) {
        long pos = ftell(g_log_fp);
        if (pos > LOG_FILE_MAX) {
            fclose(g_log_fp);
            char bak[1040];
            snprintf(bak, sizeof(bak), "%s.1", g_log_path);
            rename(g_log_path, bak);
            g_log_fp = fopen(g_log_path, "w");
            g_crash_fd = g_log_fp ? fileno(g_log_fp) : -1;
        }
        if (g_log_fp) {
            fprintf(g_log_fp, "%s\n", final_line);
            fflush(g_log_fp);
        }
    }
#ifndef __PROSPERO__
    fprintf(stderr, "%s\n", final_line);
#endif
    pthread_mutex_unlock(&g_log_mx);
}

void log_info(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    log_write("INFO", fmt, ap);
    va_end(ap);
}

void log_warn(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    log_write("WARN", fmt, ap);
    va_end(ap);
}

void log_err(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    log_write("ERROR", fmt, ap);
    va_end(ap);
}

size_t log_snapshot(char *dst, size_t cap) {
    if (!dst || cap == 0) return 0;
    pthread_mutex_lock(&g_log_mx);

    /* Prefer reading persistent app.log from disk (tail up to cap-1) so crash traces
     * and previous runs are always visible in the Web UI after restarting! */
    if (g_log_path[0]) {
        if (g_log_fp) fflush(g_log_fp);
        FILE *f = fopen(g_log_path, "rb");
        if (f) {
            struct stat st;
            if (fstat(fileno(f), &st) == 0 && st.st_size > 0) {
                size_t want = cap - 1;
                if ((size_t)st.st_size > want) {
                    fseeko(f, (off_t)((size_t)st.st_size - want), SEEK_SET);
                    /* Skip partial leading line */
                    int ch;
                    while ((ch = fgetc(f)) != EOF && ch != '\n') {}
                }
                char *raw = malloc(want + 1);
                if (raw) {
                    size_t n = fread(raw, 1, want, f);
                    raw[n] = '\0';
                    fclose(f);
                    pthread_mutex_unlock(&g_log_mx);
                    size_t mlen = mask_secrets(raw, dst, cap);
                    free(raw);
                    return mlen;
                }
            }
            fclose(f);
        }
    }

    size_t o = 0;
    int start = (g_ring_head - g_ring_count + LOG_RING_LINES) % LOG_RING_LINES;
    for (int i = 0; i < g_ring_count; i++) {
        const char *line = g_ring[(start + i) % LOG_RING_LINES];
        size_t n = strlen(line);
        if (o + n + 2 >= cap) break;
        memcpy(dst + o, line, n);
        o += n;
        dst[o++] = '\n';
    }
    dst[o] = '\0';
    pthread_mutex_unlock(&g_log_mx);
    return o;
}

void log_clear(void) {
    pthread_mutex_lock(&g_log_mx);
    g_ring_head = 0;
    g_ring_count = 0;
    if (g_log_fp && g_log_path[0]) {
        fclose(g_log_fp);
        g_log_fp = fopen(g_log_path, "w");
        g_crash_fd = g_log_fp ? fileno(g_log_fp) : -1;
    }
    pthread_mutex_unlock(&g_log_mx);
}
