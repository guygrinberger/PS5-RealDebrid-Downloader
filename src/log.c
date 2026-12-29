#ifndef __PROSPERO__
#define _DEFAULT_SOURCE
#endif
#include "log.h"
#include "util.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define LOG_RING_LINES 400
#define LOG_LINE_MAX   512
#define LOG_FILE_MAX   (2 * 1024 * 1024)

static pthread_mutex_t g_log_mx = PTHREAD_MUTEX_INITIALIZER;
static char            g_ring[LOG_RING_LINES][LOG_LINE_MAX];
static int             g_ring_head = 0;
static int             g_ring_count = 0;
static char            g_log_path[1024];
static FILE           *g_log_fp = NULL;

void log_init(const char *data_dir) {
    pthread_mutex_lock(&g_log_mx);
    if (g_log_fp) {
        fclose(g_log_fp);
        g_log_fp = NULL;
    }
    if (data_dir && *data_dir) {
        char ldir[1024];
        snprintf(ldir, sizeof(ldir), "%s/logs", data_dir);
        mkdir_p(ldir);
        snprintf(g_log_path, sizeof(g_log_path), "%s/logs/app.log", data_dir);
        g_log_fp = fopen(g_log_path, "a");
    }
    pthread_mutex_unlock(&g_log_mx);
}

void log_close(void) {
    pthread_mutex_lock(&g_log_mx);
    if (g_log_fp) {
        fclose(g_log_fp);
        g_log_fp = NULL;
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
    }
    pthread_mutex_unlock(&g_log_mx);
}
