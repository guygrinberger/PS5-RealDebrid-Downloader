#ifndef __PROSPERO__
#define _DEFAULT_SOURCE
#endif
#include "extractor.h"
#include "config.h"
#include "http_client.h"
#include "log.h"
#include "platform.h"
#include "storage.h"
#include "util.h"

#include <archive.h>
#include <archive_entry.h>
#include <curl/curl.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define EXT_MAX_JOBS   64
#define EXT_IO_BUF     (4 * 1024 * 1024)   /* 4 MiB archive read buffer */
#define EXT_WRITE_BUF  (4 * 1024 * 1024)   /* 4 MiB x 2 double-buffered async SSD writes */

static pthread_mutex_t g_ext_mx   = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_ext_cv   = PTHREAD_COND_INITIALIZER;
static extract_job_t   g_jobs[EXT_MAX_JOBS];
static volatile int    g_cancel_flags[EXT_MAX_JOBS];
static int             g_njobs    = 0;
static int             g_next_id  = 1;
static int             g_running  = 0;
static pthread_t       g_worker;

static const char *ext_state_str(ext_state_t s) {
    switch (s) {
        case EXT_QUEUED:     return "queued";
        case EXT_EXTRACTING: return "extracting";
        case EXT_DONE:       return "done";
        case EXT_FAILED:     return "failed";
        case EXT_CANCELLED:  return "cancelled";
        default:             return "unknown";
    }
}

int extractor_entry_path_safe(const char *entry_path) {
    if (!entry_path || !entry_path[0]) return 0;
    if (entry_path[0] == '/' || entry_path[0] == '\\') return 0;
    /* Windows drive letter like C: */
    if (entry_path[1] == ':') return 0;

    const char *p = entry_path;
    while (*p) {
        while (*p == '/' || *p == '\\') p++;
        const char *seg = p;
        while (*p && *p != '/' && *p != '\\') p++;
        size_t len = (size_t)(p - seg);
        if (len == 2 && seg[0] == '.' && seg[1] == '.') return 0;
    }
    return 1;
}

static const char *entry_name_utf8(struct archive_entry *entry) {
    const char *pn = archive_entry_pathname_utf8(entry);
    if (!pn || !pn[0]) pn = archive_entry_pathname(entry);
    return pn;
}

static void pin_archive_format_by_magic(struct archive *a, const uint8_t *magic, ssize_t mn) {
    /* Pin archive format by magic bytes at offset 0!
     * Critical: libarchive's seekable ZIP bidder scans the tail of the file for PK\x05\x06
     * and can outbid RAR4/RAR5/7z/TAR if a stored archive happens to contain a .zip or PS5 PKG
     * with an embedded PlayGo ZIP near EOF. */
    if (mn >= 8 && memcmp(magic, "Rar!\x1a\x07\x01\x00", 8) == 0) {
        archive_read_support_format_rar5(a);
    } else if (mn >= 7 && memcmp(magic, "Rar!\x1a\x07\x00", 7) == 0) {
        archive_read_support_format_rar(a);
    } else if (mn >= 6 && memcmp(magic, "7z\xbc\xaf\x27\x1c", 6) == 0) {
        archive_read_support_format_7zip(a);
    } else if (mn >= 4 && magic[0] == 'P' && magic[1] == 'K' &&
               ((magic[2] == 3 && magic[3] == 4) ||
                (magic[2] == 5 && magic[3] == 6) ||
                (magic[2] == 7 && magic[3] == 8))) {
        archive_read_support_format_zip(a);
    } else if (mn >= 262 && memcmp(magic + 257, "ustar", 5) == 0) {
        archive_read_support_format_tar(a);
    } else {
        archive_read_support_filter_all(a);
        archive_read_support_format_all(a);
    }
    /* Prefer UTF-8 header decoding when supported (helps non-ASCII names under C locale). */
    (void)archive_read_set_option(a, NULL, "hdrcharset", "UTF-8");
}

static void add_passphrases(struct archive *a, const char *password, const app_config_t *cfg) {
    if (password && password[0]) {
        archive_read_add_passphrase(a, password);
    }
    if (cfg) {
        for (int i = 0; i < cfg->num_passwords; i++) {
            if (cfg->passwords[i][0]) {
                archive_read_add_passphrase(a, cfg->passwords[i]);
            }
        }
    }
}

static struct archive *open_archive_reader(const char *path, const char *password,
                                           const app_config_t *cfg) {
    struct archive *a = archive_read_new();
    if (!a) return NULL;

    uint8_t magic[512];
    ssize_t mn = 0;
    int mfd = open(path, O_RDONLY);
    if (mfd >= 0) {
        mn = read(mfd, magic, sizeof(magic));
        close(mfd);
    }
    pin_archive_format_by_magic(a, magic, mn);
    add_passphrases(a, password, cfg);

    if (archive_read_open_filename(a, path, EXT_IO_BUF) != ARCHIVE_OK) {
        archive_read_free(a);
        return NULL;
    }
    return a;
}

int extractor_list_entries(const char *archive_path, const char *password,
                           archive_entry_info_t **out_entries, size_t *out_count,
                           uint64_t *out_total_bytes, char *err, size_t err_cap) {
    *out_entries = NULL;
    *out_count   = 0;
    if (out_total_bytes) *out_total_bytes = 0;

    char resolved[STORAGE_PATH_MAX];
    if (storage_resolve_existing(archive_path, resolved, sizeof(resolved)) != 0) {
        str_copy(err, err_cap, "archive path does not exist or is outside allowed storage");
        return -1;
    }

    app_config_t *cfg = config_dup();
    struct archive *a = open_archive_reader(resolved, password, cfg);
    free(cfg);
    if (!a) {
        str_copy(err, err_cap, "could not open archive (unsupported format or unreadable)");
        return -1;
    }

    size_t cap = 64, len = 0;
    archive_entry_info_t *list = calloc(cap, sizeof(*list));
    if (!list) {
        archive_read_free(a);
        str_copy(err, err_cap, "out of memory");
        return -1;
    }

    uint64_t total = 0;
    struct archive_entry *entry = NULL;
    int r;
    while ((r = archive_read_next_header(a, &entry)) == ARCHIVE_OK || r == ARCHIVE_WARN) {
        int is_dir  = (archive_entry_filetype(entry) == AE_IFDIR) ? 1 : 0;
        const char *pn = entry_name_utf8(entry);
        int64_t sz  = archive_entry_size(entry);
        uint64_t us = (!is_dir && sz > 0) ? (uint64_t)sz : 0;
        total += us;

        if (!(is_dir && (!pn || !pn[0])) && len < 4096) {
            if (len == cap) {
                cap *= 2;
                if (cap > 4096) cap = 4096;
                archive_entry_info_t *nl = realloc(list, cap * sizeof(*nl));
                if (!nl) { free(list); archive_read_free(a); return -1; }
                list = nl;
            }
            archive_entry_info_t *it = &list[len++];
            memset(it, 0, sizeof(*it));
            if (pn && pn[0]) {
                str_copy(it->pathname, sizeof(it->pathname), pn);
            } else {
                snprintf(it->pathname, sizeof(it->pathname), "entry_%zu", len);
            }
            it->is_dir    = is_dir;
            it->size      = us;
            it->encrypted = archive_entry_is_encrypted(entry) ? 1 : 0;
        }
        int sr = archive_read_data_skip(a);
        if (sr != ARCHIVE_OK && sr != ARCHIVE_WARN) {
            r = sr;
            break;
        }
    }

    if (r != ARCHIVE_EOF) {
        const char *emsg = archive_error_string(a);
        log_warn("extract: preview %s stopped early (r=%d, format=%s): %s",
                 resolved, r, archive_format_name(a) ? archive_format_name(a) : "unknown",
                 emsg ? emsg : "read error");
        if (len == 0) {
            str_copy(err, err_cap, emsg ? emsg : "failed to read archive headers");
            free(list);
            archive_read_free(a);
            return -1;
        }
    }

    archive_read_free(a);
    *out_entries = list;
    *out_count   = len;
    if (out_total_bytes) *out_total_bytes = total;
    return 0;
}

/* ---- Remote HTTP Range archive header peek (lists 200 GB archives using <4 MiB!) ---- */

#define REMOTE_CACHE_SZ    (64 * 1024)
#define REMOTE_MAX_BYTES   (4 * 1024 * 1024)
#define REMOTE_MAX_REQS    64

typedef struct {
    CURL    *curl;
    char     url[2048];
    char     doh_url[256];
    int64_t  file_size;
    int64_t  pos;
    uint8_t  cache[REMOTE_CACHE_SZ];
    int64_t  cache_off;
    size_t   cache_len;
    size_t   total_fetched;
    int      num_reqs;
    int      budget_hit;
    char     err[256];
} remote_arc_ctx_t;

static size_t remote_curl_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    remote_arc_ctx_t *rc = (remote_arc_ctx_t *)userdata;
    size_t n = size * nmemb;
    if (rc->cache_len >= REMOTE_CACHE_SZ) return 0;
    size_t take = n;
    if (rc->cache_len + take > REMOTE_CACHE_SZ) take = REMOTE_CACHE_SZ - rc->cache_len;
    memcpy(rc->cache + rc->cache_len, ptr, take);
    rc->cache_len += take;
    return take;
}

static ssize_t remote_fetch_at(remote_arc_ctx_t *rc, int64_t start, size_t want_len) {
    if (start < 0 || start >= rc->file_size) return 0;
    if (rc->num_reqs >= REMOTE_MAX_REQS || rc->total_fetched >= REMOTE_MAX_BYTES) {
        rc->budget_hit = 1;
        return -1;
    }
    if (want_len > REMOTE_CACHE_SZ) want_len = REMOTE_CACHE_SZ;
    int64_t end = start + (int64_t)want_len - 1;
    if (end >= rc->file_size) end = rc->file_size - 1;

    char rng[96];
    snprintf(rng, sizeof(rng), "%lld-%lld", (long long)start, (long long)end);
    rc->cache_off = start;
    rc->cache_len = 0;

    curl_easy_setopt(rc->curl, CURLOPT_RANGE, rng);
    CURLcode res = curl_easy_perform(rc->curl);
    long code = 0;
    curl_easy_getinfo(rc->curl, CURLINFO_RESPONSE_CODE, &code);
    rc->num_reqs++;
    rc->total_fetched += rc->cache_len;

    if ((res != CURLE_OK && res != CURLE_WRITE_ERROR) ||
        (code != 206 && !(start == 0 && code == 200)) || rc->cache_len == 0) {
        snprintf(rc->err, sizeof(rc->err), "remote range read failed (HTTP %ld, %s)",
                 code, curl_easy_strerror(res));
        return -1;
    }
    return (ssize_t)rc->cache_len;
}

static la_ssize_t remote_read_cb(struct archive *a, void *client_data, const void **buff) {
    (void)a;
    remote_arc_ctx_t *rc = (remote_arc_ctx_t *)client_data;
    if (rc->pos < 0 || rc->pos >= rc->file_size) {
        *buff = NULL;
        return 0;
    }
    if (rc->cache_len > 0 && rc->pos >= rc->cache_off &&
        rc->pos < rc->cache_off + (int64_t)rc->cache_len) {
        size_t idx   = (size_t)(rc->pos - rc->cache_off);
        size_t avail = rc->cache_len - idx;
        *buff = rc->cache + idx;
        rc->pos += (int64_t)avail;
        return (la_ssize_t)avail;
    }
    ssize_t got = remote_fetch_at(rc, rc->pos, REMOTE_CACHE_SZ);
    if (got <= 0) {
        *buff = NULL;
        return got < 0 ? -1 : 0;
    }
    *buff = rc->cache;
    rc->pos += (int64_t)got;
    return (la_ssize_t)got;
}

static la_int64_t remote_skip_cb(struct archive *a, void *client_data, la_int64_t request) {
    (void)a;
    remote_arc_ctx_t *rc = (remote_arc_ctx_t *)client_data;
    if (request <= 0 || rc->pos >= rc->file_size) return 0;
    int64_t max_skip = rc->file_size - rc->pos;
    la_int64_t actual = request > max_skip ? max_skip : request;
    rc->pos += actual;
    return actual;
}

static la_int64_t remote_seek_cb(struct archive *a, void *client_data, la_int64_t offset, int whence) {
    (void)a;
    remote_arc_ctx_t *rc = (remote_arc_ctx_t *)client_data;
    int64_t np;
    switch (whence) {
        case SEEK_SET: np = offset; break;
        case SEEK_CUR: np = rc->pos + offset; break;
        case SEEK_END: np = rc->file_size + offset; break;
        default:       return ARCHIVE_FATAL;
    }
    if (np < 0) return ARCHIVE_FATAL;
    if (np > rc->file_size) np = rc->file_size;
    rc->pos = np;
    return np;
}

int extractor_list_remote_url(const char *url, const char *doh_url, const char *password,
                              archive_entry_info_t **out_entries, size_t *out_count,
                              uint64_t *out_total_bytes, int *out_partial,
                              char *out_format, size_t format_cap,
                              char *err, size_t err_cap) {
    *out_entries = NULL;
    *out_count   = 0;
    if (out_total_bytes) *out_total_bytes = 0;
    if (out_partial) *out_partial = 0;
    if (out_format && format_cap) out_format[0] = '\0';

    http_probe_t *probe = calloc(1, sizeof(*probe));
    remote_arc_ctx_t *rc = calloc(1, sizeof(*rc));
    if (!probe || !rc) {
        free(probe); free(rc);
        str_copy(err, err_cap, "out of memory");
        return -1;
    }

    if (http_probe_url(url, doh_url, probe) != 0 || !probe->accept_ranges || probe->content_length <= 0) {
        str_copy(err, err_cap, "server does not support HTTP Range requests for remote archive preview");
        free(probe); free(rc);
        return -1;
    }

    str_copy(rc->url, sizeof(rc->url), probe->final_url[0] ? probe->final_url : url);
    str_copy(rc->doh_url, sizeof(rc->doh_url), doh_url ? doh_url : "");
    rc->file_size = probe->content_length;
    free(probe);

    rc->curl = curl_easy_init();
    if (!rc->curl) {
        free(rc);
        str_copy(err, err_cap, "curl_easy_init failed");
        return -1;
    }
    http_apply_common(rc->curl, rc->url, rc->doh_url);
    curl_easy_setopt(rc->curl, CURLOPT_TIMEOUT, 15L);
    curl_easy_setopt(rc->curl, CURLOPT_WRITEFUNCTION, remote_curl_write_cb);
    curl_easy_setopt(rc->curl, CURLOPT_WRITEDATA, rc);

    /* Prime cache with first 64 KiB (also gives us magic bytes at offset 0!) */
    ssize_t first = remote_fetch_at(rc, 0, REMOTE_CACHE_SZ);
    if (first < 4) {
        str_copy(err, err_cap, rc->err[0] ? rc->err : "could not read remote archive header");
        curl_easy_cleanup(rc->curl);
        free(rc);
        return -1;
    }

    struct archive *a = archive_read_new();
    if (!a) {
        curl_easy_cleanup(rc->curl);
        free(rc);
        str_copy(err, err_cap, "out of memory");
        return -1;
    }

    pin_archive_format_by_magic(a, rc->cache, first > 512 ? 512 : first);
    app_config_t *cfg = config_dup();
    add_passphrases(a, password, cfg);
    free(cfg);

    archive_read_set_read_callback(a, remote_read_cb);
    archive_read_set_skip_callback(a, remote_skip_cb);
    archive_read_set_seek_callback(a, remote_seek_cb);
    archive_read_set_callback_data(a, rc);

    if (archive_read_open1(a) != ARCHIVE_OK) {
        const char *emsg = archive_error_string(a);
        str_copy(err, err_cap, emsg ? emsg : "unsupported or non-seekable remote archive");
        archive_read_free(a);
        curl_easy_cleanup(rc->curl);
        free(rc);
        return -1;
    }

    size_t cap = 64, len = 0;
    archive_entry_info_t *list = calloc(cap, sizeof(*list));
    if (!list) {
        archive_read_free(a);
        curl_easy_cleanup(rc->curl);
        free(rc);
        str_copy(err, err_cap, "out of memory");
        return -1;
    }

    uint64_t total = 0;
    struct archive_entry *entry = NULL;
    int r;
    while ((r = archive_read_next_header(a, &entry)) == ARCHIVE_OK || r == ARCHIVE_WARN) {
        if (out_format && format_cap && !out_format[0]) {
            const char *fn = archive_format_name(a);
            if (fn) str_copy(out_format, format_cap, fn);
        }
        int is_dir  = (archive_entry_filetype(entry) == AE_IFDIR) ? 1 : 0;
        const char *pn = entry_name_utf8(entry);
        int64_t sz  = archive_entry_size(entry);
        uint64_t us = (!is_dir && sz > 0) ? (uint64_t)sz : 0;
        total += us;

        if (!(is_dir && (!pn || !pn[0])) && len < 1000) {
            if (len == cap) {
                cap *= 2;
                if (cap > 1000) cap = 1000;
                archive_entry_info_t *nl = realloc(list, cap * sizeof(*nl));
                if (!nl) {
                    free(list);
                    archive_read_free(a);
                    curl_easy_cleanup(rc->curl);
                    free(rc);
                    return -1;
                }
                list = nl;
            }
            archive_entry_info_t *it = &list[len++];
            memset(it, 0, sizeof(*it));
            if (pn && pn[0]) str_copy(it->pathname, sizeof(it->pathname), pn);
            else snprintf(it->pathname, sizeof(it->pathname), "entry_%zu", len);
            it->is_dir    = is_dir;
            it->size      = us;
            it->encrypted = archive_entry_is_encrypted(entry) ? 1 : 0;
        }
        int sr = archive_read_data_skip(a);
        if (sr != ARCHIVE_OK && sr != ARCHIVE_WARN) {
            r = sr;
            break;
        }
    }

    if (out_partial && (rc->budget_hit || (r != ARCHIVE_EOF && len > 0))) {
        *out_partial = 1;
    }

    if (r != ARCHIVE_EOF && len == 0) {
        const char *emsg = archive_error_string(a);
        str_copy(err, err_cap, emsg ? emsg : (rc->err[0] ? rc->err : "could not peek remote archive (compressed/solid or unsupported)"));
        free(list);
        archive_read_free(a);
        curl_easy_cleanup(rc->curl);
        free(rc);
        return -1;
    }

    log_info("extract: remote peek ok (%s, %zu entries, %llu bytes, %d Range reqs, %zu KB fetched%s)",
             (out_format && out_format[0]) ? out_format : "archive",
             len, (unsigned long long)total, rc->num_reqs, rc->total_fetched / 1024,
             (out_partial && *out_partial) ? ", partial" : "");

    archive_read_free(a);
    curl_easy_cleanup(rc->curl);
    free(rc);
    *out_entries = list;
    *out_count   = len;
    if (out_total_bytes) *out_total_bytes = total;
    return 0;
}

/* ---- Double-buffered async disk writer (overlaps read/decompress/CRC with SSD pwrite) ---- */

typedef struct {
    pthread_mutex_t mx;
    pthread_cond_t  cv_ready;
    pthread_cond_t  cv_free;
    pthread_t       thr;
    int             started;
    int             fd;
    char            rel[512];
    uint8_t        *buf[2];
    size_t          cap;
    int             pending_idx; /* -1 if empty, else 0 or 1 */
    size_t          pending_len;
    int64_t         pending_off;
    int             slot_busy[2];
    int             stop;
    int             failed;
    char            err[256];
} ext_writer_t;

static int ext_pwrite_all(int fd, const uint8_t *buf, size_t len, int64_t off,
                          const char *rel, char *err_msg, size_t err_cap) {
    const uint8_t *wp = buf;
    size_t rem = len;
    int64_t cur = off;
    while (rem > 0) {
        ssize_t wr = pwrite(fd, wp, rem, (off_t)cur);
        if (wr <= 0) {
            snprintf(err_msg, err_cap, "disk write failed on %s: %s", rel, strerror(errno));
            return -1;
        }
        wp  += wr;
        cur += wr;
        rem -= (size_t)wr;
    }
    return 0;
}

static void *ext_writer_thread(void *arg) {
    ext_writer_t *w = (ext_writer_t *)arg;
    for (;;) {
        pthread_mutex_lock(&w->mx);
        while (w->pending_idx < 0 && !w->stop) {
            pthread_cond_wait(&w->cv_ready, &w->mx);
        }
        if (w->pending_idx < 0 && w->stop) {
            pthread_mutex_unlock(&w->mx);
            break;
        }
        int     bidx = w->pending_idx;
        size_t  blen = w->pending_len;
        int64_t boff = w->pending_off;
        int     fd   = w->fd;
        w->pending_idx = -1;
        pthread_cond_broadcast(&w->cv_free);
        pthread_mutex_unlock(&w->mx);

        char local_err[256] = {0};
        int rc = 0;
        if (fd >= 0 && blen > 0) {
            rc = ext_pwrite_all(fd, w->buf[bidx], blen, boff, w->rel, local_err, sizeof(local_err));
        }

        pthread_mutex_lock(&w->mx);
        if (rc != 0 && !w->failed) {
            w->failed = 1;
            str_copy(w->err, sizeof(w->err), local_err);
        }
        w->slot_busy[bidx] = 0;
        pthread_cond_broadcast(&w->cv_free);
        pthread_mutex_unlock(&w->mx);
    }
    return NULL;
}

static ext_writer_t *ext_writer_create(void) {
    ext_writer_t *w = calloc(1, sizeof(*w));
    if (!w) return NULL;
    w->fd          = -1;
    w->pending_idx = -1;
    pthread_mutex_init(&w->mx, NULL);
    pthread_cond_init(&w->cv_ready, NULL);
    pthread_cond_init(&w->cv_free, NULL);

    static const size_t sizes[] = { EXT_WRITE_BUF, 2 * 1024 * 1024, 1024 * 1024, 256 * 1024 };
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        uint8_t *b0 = malloc(sizes[i]);
        uint8_t *b1 = b0 ? malloc(sizes[i]) : NULL;
        if (b0 && b1) {
            w->buf[0] = b0;
            w->buf[1] = b1;
            w->cap    = sizes[i];
            break;
        }
        free(b0);
        free(b1);
    }
    if (!w->buf[0]) {
        pthread_cond_destroy(&w->cv_free);
        pthread_cond_destroy(&w->cv_ready);
        pthread_mutex_destroy(&w->mx);
        free(w);
        return NULL;
    }

    if (thread_spawn(&w->thr, ext_writer_thread, w) == 0) {
        w->started = 1;
    }
    return w;
}

static void ext_writer_begin_file(ext_writer_t *w, int fd, const char *rel) {
    pthread_mutex_lock(&w->mx);
    w->fd     = fd;
    w->failed = 0;
    w->err[0] = '\0';
    str_copy(w->rel, sizeof(w->rel), rel ? rel : "");
    pthread_mutex_unlock(&w->mx);
}

/* Hands off buf[*cur_idx] (len bytes at file offset off) and swaps *cur_idx to the free alternate buffer. */
static int ext_writer_submit(ext_writer_t *w, int *cur_idx, size_t len, int64_t off,
                             char *err_msg, size_t err_cap) {
    if (len == 0) return 0;
    if (!w->started) {
        return ext_pwrite_all(w->fd, w->buf[*cur_idx], len, off, w->rel, err_msg, err_cap);
    }

    int idx = *cur_idx;
    int next = idx ^ 1;
    pthread_mutex_lock(&w->mx);
    while (w->pending_idx >= 0 && !w->failed) {
        pthread_cond_wait(&w->cv_free, &w->mx);
    }
    if (w->failed) {
        str_copy(err_msg, err_cap, w->err);
        pthread_mutex_unlock(&w->mx);
        return -1;
    }
    w->slot_busy[idx] = 1;
    w->pending_idx    = idx;
    w->pending_len    = len;
    w->pending_off    = off;
    pthread_cond_signal(&w->cv_ready);

    /* Ensure the alternate buffer is free before producer starts filling it */
    while (w->slot_busy[next] && !w->failed) {
        pthread_cond_wait(&w->cv_free, &w->mx);
    }
    int failed = w->failed;
    if (failed) str_copy(err_msg, err_cap, w->err);
    pthread_mutex_unlock(&w->mx);

    *cur_idx = next;
    return failed ? -1 : 0;
}

static int ext_writer_drain(ext_writer_t *w, char *err_msg, size_t err_cap) {
    if (!w->started) return 0;
    pthread_mutex_lock(&w->mx);
    while (w->pending_idx >= 0 || w->slot_busy[0] || w->slot_busy[1]) {
        pthread_cond_wait(&w->cv_free, &w->mx);
    }
    int failed = w->failed;
    if (failed) str_copy(err_msg, err_cap, w->err);
    w->fd = -1;
    pthread_mutex_unlock(&w->mx);
    return failed ? -1 : 0;
}

static void ext_writer_destroy(ext_writer_t *w) {
    if (!w) return;
    if (w->started) {
        pthread_mutex_lock(&w->mx);
        w->stop = 1;
        pthread_cond_broadcast(&w->cv_ready);
        pthread_mutex_unlock(&w->mx);
        pthread_join(w->thr, NULL);
    }
    free(w->buf[0]);
    free(w->buf[1]);
    pthread_cond_destroy(&w->cv_free);
    pthread_cond_destroy(&w->cv_ready);
    pthread_mutex_destroy(&w->mx);
    free(w);
}

static void run_extraction_job(int idx) {
    extract_job_t *local = malloc(sizeof(*local));
    app_config_t *cfg = config_dup();
    if (!local || !cfg) { free(local); free(cfg); return; }

    pthread_mutex_lock(&g_ext_mx);
    *local = g_jobs[idx];
    g_jobs[idx].state      = EXT_EXTRACTING;
    g_jobs[idx].started_at = now_sec();
    g_jobs[idx].error[0]   = '\0';
    pthread_mutex_unlock(&g_ext_mx);

    /* Step 1: Pre-scan total uncompressed size & entry count + free space check */
    uint64_t total_bytes = 0;
    int total_files = 0;
    struct archive *scan = open_archive_reader(local->archive_path, local->password, cfg);
    if (!scan) {
        pthread_mutex_lock(&g_ext_mx);
        g_jobs[idx].state       = EXT_FAILED;
        g_jobs[idx].finished_at = now_sec();
        str_copy(g_jobs[idx].error, sizeof(g_jobs[idx].error), "failed to open archive");
        pthread_mutex_unlock(&g_ext_mx);
        log_err("extract: job #%d failed to open %s", local->id, local->archive_path);
        free(local); free(cfg);
        return;
    }
    struct archive_entry *entry = NULL;
    int sr;
    while ((sr = archive_read_next_header(scan, &entry)) == ARCHIVE_OK || sr == ARCHIVE_WARN) {
        if (archive_entry_filetype(entry) != AE_IFDIR) {
            total_files++;
            int64_t sz = archive_entry_size(entry);
            if (sz > 0) total_bytes += (uint64_t)sz;
        }
        if (archive_read_data_skip(scan) < ARCHIVE_WARN) break;
    }
    const char *fmt_name = archive_format_name(scan);
    char fmt_copy[64];
    str_copy(fmt_copy, sizeof(fmt_copy), fmt_name ? fmt_name : "archive");
    archive_read_free(scan);

    /* Compute final destination directory */
    char *final_dest = malloc(STORAGE_PATH_MAX);
    char *validated_dest = malloc(STORAGE_PATH_MAX);
    if (!final_dest || !validated_dest) {
        free(final_dest); free(validated_dest); free(local); free(cfg);
        return;
    }
    if (local->create_subfolder) {
        const char *base = strrchr(local->archive_path, '/');
        base = base ? base + 1 : local->archive_path;
        char folder[256];
        archive_strip_ext(base, folder, sizeof(folder));
        sanitize_filename(folder, folder, sizeof(folder));
        snprintf(final_dest, STORAGE_PATH_MAX, "%s/%s", local->dest_dir, folder);
    } else {
        str_copy(final_dest, STORAGE_PATH_MAX, local->dest_dir);
    }

    if (storage_resolve_target(final_dest, validated_dest, STORAGE_PATH_MAX) != 0 ||
        mkdir_p(validated_dest) != 0) {
        pthread_mutex_lock(&g_ext_mx);
        g_jobs[idx].state       = EXT_FAILED;
        g_jobs[idx].finished_at = now_sec();
        str_copy(g_jobs[idx].error, sizeof(g_jobs[idx].error), "could not create extraction destination folder");
        pthread_mutex_unlock(&g_ext_mx);
        free(final_dest); free(validated_dest); free(local); free(cfg);
        return;
    }
    free(final_dest);

    /* Check free disk space if total uncompressed size is known */
    uint64_t free_b = 0;
    if (total_bytes > 0 && storage_free_space(validated_dest, &free_b, NULL) == 0) {
        if (free_b < total_bytes + (32ULL * 1024 * 1024)) {
            char need_s[32], have_s[32];
            format_bytes(total_bytes, need_s, sizeof(need_s));
            format_bytes(free_b, have_s, sizeof(have_s));
            pthread_mutex_lock(&g_ext_mx);
            g_jobs[idx].state       = EXT_FAILED;
            g_jobs[idx].finished_at = now_sec();
            snprintf(g_jobs[idx].error, sizeof(g_jobs[idx].error),
                     "insufficient disk space (need %s, free %s)", need_s, have_s);
            pthread_mutex_unlock(&g_ext_mx);
            log_err("extract: job #%d insufficient space (%s needed, %s free)", local->id, need_s, have_s);
            free(validated_dest); free(local); free(cfg);
            return;
        }
    }

    pthread_mutex_lock(&g_ext_mx);
    str_copy(g_jobs[idx].dest_dir, sizeof(g_jobs[idx].dest_dir), validated_dest);
    g_jobs[idx].bytes_total = total_bytes;
    g_jobs[idx].files_total = total_files;
    pthread_mutex_unlock(&g_ext_mx);

    log_info("extract: starting job #%d (%s): %s -> %s (%d files, %llu bytes)",
             local->id, fmt_copy, local->archive_path, validated_dest,
             total_files, (unsigned long long)total_bytes);

    /* Step 2: Actual extraction with Zip-Slip protection & live progress */
    struct archive *a = open_archive_reader(local->archive_path, local->password, cfg);
    if (!a) {
        pthread_mutex_lock(&g_ext_mx);
        g_jobs[idx].state       = EXT_FAILED;
        g_jobs[idx].finished_at = now_sec();
        str_copy(g_jobs[idx].error, sizeof(g_jobs[idx].error), "failed to reopen archive for extraction");
        pthread_mutex_unlock(&g_ext_mx);
        free(validated_dest); free(local); free(cfg);
        return;
    }

    uint64_t done_bytes = 0;
    uint64_t prev_speed_bytes = 0;
    int done_files = 0;
    int64_t t_start = now_ms();
    int64_t last_awake = t_start;
    int64_t last_prog_ms = t_start;
    double  ema_bps = 0.0;
    int failed = 0, cancelled = 0;
    char err_msg[256] = {0};
    char *out_path = malloc(STORAGE_PATH_MAX);
    char *parent   = malloc(STORAGE_PATH_MAX);
    ext_writer_t *writer = ext_writer_create();
    if (!out_path || !parent || !writer) {
        archive_read_free(a);
        ext_writer_destroy(writer);
        free(out_path); free(parent); free(validated_dest); free(local); free(cfg);
        return;
    }

    int r;
    int unnamed_seq = 0;
    while ((r = archive_read_next_header(a, &entry)) == ARCHIVE_OK || r == ARCHIVE_WARN) {
        if (g_cancel_flags[idx] || !g_running) {
            cancelled = 1;
            break;
        }
        mode_t ftype = archive_entry_filetype(entry);
        const char *pn = entry_name_utf8(entry);
        char rel[512];
        if (!pn || !pn[0]) {
            /* Skip empty/non-ASCII-fallback directory headers cleanly instead of aborting! */
            if (ftype == AE_IFDIR) {
                continue;
            }
            if (ftype != AE_IFREG) {
                archive_read_data_skip(a);
                continue;
            }
            snprintf(rel, sizeof(rel), "unnamed_file_%d.bin", ++unnamed_seq);
        } else {
            if (!extractor_entry_path_safe(pn)) {
                snprintf(err_msg, sizeof(err_msg), "blocked unsafe path traversal entry: %s", pn);
                failed = 1;
                break;
            }
            /* Normalize backslashes to forward slashes */
            str_copy(rel, sizeof(rel), pn);
            for (char *q = rel; *q; q++) if (*q == '\\') *q = '/';
        }

        int n = snprintf(out_path, STORAGE_PATH_MAX, "%s/%s", validated_dest, rel);
        if (n < 0 || (size_t)n >= STORAGE_PATH_MAX) {
            str_copy(err_msg, sizeof(err_msg), "extracted path exceeds maximum length");
            failed = 1;
            break;
        }

        if (ftype == AE_IFDIR) {
            mkdir_p(out_path);
            continue;
        }
        if (ftype != AE_IFREG) {
            /* Skip symlinks/FIFOs/devices for security */
            archive_read_data_skip(a);
            continue;
        }

        /* Ensure parent directory exists */
        str_copy(parent, STORAGE_PATH_MAX, out_path);
        char *slash = strrchr(parent, '/');
        if (slash && slash > parent) {
            *slash = '\0';
            mkdir_p(parent);
        }

        pthread_mutex_lock(&g_ext_mx);
        str_copy(g_jobs[idx].current_file, sizeof(g_jobs[idx].current_file), rel);
        pthread_mutex_unlock(&g_ext_mx);

        int fd = open(out_path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd < 0) {
            snprintf(err_msg, sizeof(err_msg), "cannot create %s: %s", rel, strerror(errno));
            failed = 1;
            break;
        }

        ext_writer_begin_file(writer, fd, rel);

        const void *buff = NULL;
        size_t size = 0;
        la_int64_t offset = 0;
        la_int64_t file_pos = 0;
        la_int64_t buf_off  = 0;
        int        cur_buf  = 0;
        size_t     wlen     = 0;
        int dr;
        while ((dr = archive_read_data_block(a, &buff, &size, &offset)) == ARCHIVE_OK || dr == ARCHIVE_WARN) {
            if (g_cancel_flags[idx] || !g_running) {
                cancelled = 1;
                break;
            }
            if (offset != file_pos) {
                if (wlen > 0) {
                    if (ext_writer_submit(writer, &cur_buf, wlen, buf_off, err_msg, sizeof(err_msg)) != 0) {
                        failed = 1;
                        break;
                    }
                    wlen = 0;
                }
                file_pos = offset;
                buf_off  = offset;
            }
            if (size > 0) {
                const uint8_t *sp = (const uint8_t *)buff;
                size_t rem = size;
                while (rem > 0) {
                    size_t space = writer->cap - wlen;
                    size_t chunk = rem < space ? rem : space;
                    memcpy(writer->buf[cur_buf] + wlen, sp, chunk);
                    wlen     += chunk;
                    sp       += chunk;
                    rem      -= chunk;
                    file_pos += (la_int64_t)chunk;
                    if (wlen >= writer->cap) {
                        if (ext_writer_submit(writer, &cur_buf, wlen, buf_off, err_msg, sizeof(err_msg)) != 0) {
                            failed = 1;
                            break;
                        }
                        wlen    = 0;
                        buf_off = file_pos;
                    }
                }
                if (failed) break;
                done_bytes += size;

                int64_t now = now_ms();
                int64_t dt  = now - last_prog_ms;
                if (dt >= 400) {
                    double inst_bps = (done_bytes >= prev_speed_bytes)
                                      ? ((double)(done_bytes - prev_speed_bytes) * 1000.0 / (double)dt)
                                      : 0.0;
                    ema_bps = (ema_bps <= 1.0) ? inst_bps : (0.35 * inst_bps + 0.65 * ema_bps);
                    last_prog_ms     = now;
                    prev_speed_bytes = done_bytes;
                    pthread_mutex_lock(&g_ext_mx);
                    g_jobs[idx].bytes_done = done_bytes;
                    g_jobs[idx].speed_bps  = ema_bps;
                    pthread_mutex_unlock(&g_ext_mx);
                }

                if (cfg->keep_awake && now - last_awake > 20000) {
                    platform_keep_awake();
                    last_awake = now;
                }
            }
        }
        if (!cancelled && !failed && wlen > 0) {
            if (ext_writer_submit(writer, &cur_buf, wlen, buf_off, err_msg, sizeof(err_msg)) != 0) {
                failed = 1;
            }
        }
        if (ext_writer_drain(writer, err_msg, sizeof(err_msg)) != 0 && !cancelled) {
            failed = 1;
        }
        close(fd);

        if (cancelled) {
            unlink(out_path);
            break;
        }
        if (failed) {
            unlink(out_path);
            break;
        }
        if (dr != ARCHIVE_EOF) {
            const char *emsg = archive_error_string(a);
            snprintf(err_msg, sizeof(err_msg), "decompression error (%s): %s",
                     rel, emsg ? emsg : "wrong password or corrupt archive");
            unlink(out_path);
            failed = 1;
            break;
        }

        done_files++;
        pthread_mutex_lock(&g_ext_mx);
        g_jobs[idx].bytes_done = done_bytes;
        g_jobs[idx].files_done = done_files;
        pthread_mutex_unlock(&g_ext_mx);
    }

    if (!cancelled && !failed && r != ARCHIVE_EOF) {
        const char *emsg = archive_error_string(a);
        str_copy(err_msg, sizeof(err_msg), emsg ? emsg : "archive read failed");
        failed = 1;
    }

    archive_read_free(a);

    if (!cancelled && !failed && local->delete_source) {
        if (unlink(local->archive_path) == 0) {
            log_info("extract: deleted source archive %s after successful extraction", local->archive_path);
        }
    }

    pthread_mutex_lock(&g_ext_mx);
    g_jobs[idx].finished_at = now_sec();
    g_jobs[idx].current_file[0] = '\0';
    if (cancelled) {
        g_jobs[idx].state = EXT_CANCELLED;
        str_copy(g_jobs[idx].error, sizeof(g_jobs[idx].error), "cancelled by user");
    } else if (failed) {
        g_jobs[idx].state = EXT_FAILED;
        str_copy(g_jobs[idx].error, sizeof(g_jobs[idx].error), err_msg);
    } else {
        g_jobs[idx].state = EXT_DONE;
        if (g_jobs[idx].bytes_total < done_bytes) g_jobs[idx].bytes_total = done_bytes;
    }
    pthread_mutex_unlock(&g_ext_mx);

    if (cancelled) {
        log_warn("extract: job #%d cancelled", local->id);
    } else if (failed) {
        log_err("extract: job #%d failed: %s", local->id, err_msg);
        if (cfg->notify_ps5) platform_notify("Extraction Failed", err_msg);
    } else {
        log_info("extract: job #%d completed (%d files, %llu bytes) -> %s",
                 local->id, done_files, (unsigned long long)done_bytes, validated_dest);
        if (cfg->notify_ps5) {
            char msg[256];
            snprintf(msg, sizeof(msg), "Extracted %d file(s) to %s", done_files, validated_dest);
            platform_notify("Archive Extracted", msg);
        }
    }
    ext_writer_destroy(writer);
    free(out_path);
    free(parent);
    free(validated_dest);
    free(local);
    free(cfg);
}

static void *extractor_thread(void *arg) {
    (void)arg;
    for (;;) {
        int next_idx = -1;
        pthread_mutex_lock(&g_ext_mx);
        while (g_running) {
            for (int i = 0; i < g_njobs; i++) {
                if (g_jobs[i].state == EXT_QUEUED) { next_idx = i; break; }
            }
            if (next_idx >= 0) break;
            pthread_cond_wait(&g_ext_cv, &g_ext_mx);
        }
        int running = g_running;
        pthread_mutex_unlock(&g_ext_mx);
        if (!running) break;
        if (next_idx >= 0) run_extraction_job(next_idx);
    }
    return NULL;
}

int extractor_init(void) {
    pthread_mutex_lock(&g_ext_mx);
    if (g_running) {
        pthread_mutex_unlock(&g_ext_mx);
        return 0;
    }
    g_njobs   = 0;
    g_running = 1;
    memset(g_jobs, 0, sizeof(g_jobs));
    memset((void *)g_cancel_flags, 0, sizeof(g_cancel_flags));
    pthread_mutex_unlock(&g_ext_mx);

    if (thread_spawn(&g_worker, extractor_thread, NULL) != 0) {
        pthread_mutex_lock(&g_ext_mx);
        g_running = 0;
        pthread_mutex_unlock(&g_ext_mx);
        return -1;
    }
    return 0;
}

void extractor_shutdown(void) {
    pthread_mutex_lock(&g_ext_mx);
    if (!g_running) {
        pthread_mutex_unlock(&g_ext_mx);
        return;
    }
    g_running = 0;
    for (int i = 0; i < EXT_MAX_JOBS; i++) g_cancel_flags[i] = 1;
    pthread_cond_broadcast(&g_ext_cv);
    pthread_mutex_unlock(&g_ext_mx);
    pthread_join(g_worker, NULL);
}

int extractor_enqueue(const char *archive_path, const char *dest_dir,
                      const char *password, int create_subfolder, int delete_source,
                      char *err, size_t err_cap) {
    char src_real[STORAGE_PATH_MAX];
    if (storage_resolve_existing(archive_path, src_real, sizeof(src_real)) != 0) {
        str_copy(err, err_cap, "archive does not exist or is outside Sony storage");
        return -1;
    }

    char dst_base[STORAGE_PATH_MAX];
    if (dest_dir && dest_dir[0]) {
        if (storage_resolve_target(dest_dir, dst_base, sizeof(dst_base)) != 0) {
            str_copy(err, err_cap, "destination path is outside Sony storage");
            return -1;
        }
    } else {
        str_copy(dst_base, sizeof(dst_base), src_real);
        char *slash = strrchr(dst_base, '/');
        if (slash && slash > dst_base) *slash = '\0';
    }

    pthread_mutex_lock(&g_ext_mx);
    if (g_njobs >= EXT_MAX_JOBS) {
        /* Evict oldest finished job */
        int evict = -1;
        for (int i = 0; i < g_njobs; i++) {
            if (g_jobs[i].state == EXT_DONE || g_jobs[i].state == EXT_FAILED || g_jobs[i].state == EXT_CANCELLED) {
                evict = i;
                break;
            }
        }
        if (evict < 0) {
            pthread_mutex_unlock(&g_ext_mx);
            str_copy(err, err_cap, "extraction queue is full");
            return -1;
        }
        memmove(&g_jobs[evict], &g_jobs[evict + 1], (size_t)(g_njobs - evict - 1) * sizeof(extract_job_t));
        memmove((void *)&g_cancel_flags[evict], (void *)&g_cancel_flags[evict + 1], (size_t)(g_njobs - evict - 1) * sizeof(int));
        g_njobs--;
    }

    int idx = g_njobs++;
    extract_job_t *j = &g_jobs[idx];
    memset(j, 0, sizeof(*j));
    g_cancel_flags[idx] = 0;
    j->id               = g_next_id++;
    j->state            = EXT_QUEUED;
    j->create_subfolder = create_subfolder ? 1 : 0;
    j->delete_source    = delete_source ? 1 : 0;
    str_copy(j->archive_path, sizeof(j->archive_path), src_real);
    str_copy(j->dest_dir,     sizeof(j->dest_dir),     dst_base);
    if (password && password[0]) str_copy(j->password, sizeof(j->password), password);
    int id = j->id;
    pthread_cond_signal(&g_ext_cv);
    pthread_mutex_unlock(&g_ext_mx);

    log_info("extract: queued job #%d (%s)", id, src_real);
    return id;
}

int extractor_cancel(int job_id) {
    pthread_mutex_lock(&g_ext_mx);
    int found = 0;
    for (int i = 0; i < g_njobs; i++) {
        if (g_jobs[i].id == job_id) {
            found = 1;
            g_cancel_flags[i] = 1;
            if (g_jobs[i].state == EXT_QUEUED) {
                g_jobs[i].state       = EXT_CANCELLED;
                g_jobs[i].finished_at = now_sec();
                str_copy(g_jobs[i].error, sizeof(g_jobs[i].error), "cancelled");
            }
            break;
        }
    }
    pthread_mutex_unlock(&g_ext_mx);
    return found ? 0 : -1;
}

int extractor_clear_finished(void) {
    pthread_mutex_lock(&g_ext_mx);
    int dst = 0;
    for (int i = 0; i < g_njobs; i++) {
        if (g_jobs[i].state == EXT_QUEUED || g_jobs[i].state == EXT_EXTRACTING) {
            if (dst != i) {
                g_jobs[dst]         = g_jobs[i];
                g_cancel_flags[dst] = g_cancel_flags[i];
            }
            dst++;
        }
    }
    g_njobs = dst;
    pthread_mutex_unlock(&g_ext_mx);
    return 0;
}

int extractor_is_busy(void) {
    pthread_mutex_lock(&g_ext_mx);
    int busy = 0;
    for (int i = 0; i < g_njobs; i++) {
        if (g_jobs[i].state == EXT_QUEUED || g_jobs[i].state == EXT_EXTRACTING) {
            busy = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_ext_mx);
    return busy;
}

int extractor_get_job(int job_id, extract_job_t *out) {
    pthread_mutex_lock(&g_ext_mx);
    int found = 0;
    for (int i = 0; i < g_njobs; i++) {
        if (g_jobs[i].id == job_id) {
            *out = g_jobs[i];
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_ext_mx);
    return found ? 0 : -1;
}

int extractor_jobs_json(char **out_json) {
    strbuf_t sb;
    sb_init(&sb);
    sb_append_char(&sb, '[');
    pthread_mutex_lock(&g_ext_mx);
    for (int i = 0; i < g_njobs; i++) {
        const extract_job_t *j = &g_jobs[i];
        if (i) sb_append_char(&sb, ',');
        sb_appendf(&sb, "{\"id\":%d,\"state\":\"%s\",\"archive_path\":", j->id, ext_state_str(j->state));
        sb_append_json_str(&sb, j->archive_path);
        sb_append(&sb, ",\"dest_dir\":");
        sb_append_json_str(&sb, j->dest_dir);
        sb_append(&sb, ",\"current_file\":");
        sb_append_json_str(&sb, j->current_file);
        sb_appendf(&sb, ",\"bytes_done\":%llu,\"bytes_total\":%llu,\"files_done\":%d,\"files_total\":%d,"
                        "\"speed_bps\":%.0f,\"delete_source\":%s,\"started_at\":%lld,\"finished_at\":%lld,\"error\":",
                   (unsigned long long)j->bytes_done, (unsigned long long)j->bytes_total,
                   j->files_done, j->files_total, j->speed_bps,
                   j->delete_source ? "true" : "false",
                   (long long)j->started_at, (long long)j->finished_at);
        sb_append_json_str(&sb, j->error);
        sb_append_char(&sb, '}');
    }
    pthread_mutex_unlock(&g_ext_mx);
    sb_append_char(&sb, ']');
    *out_json = sb.data;
    return sb.data ? 0 : -1;
}
