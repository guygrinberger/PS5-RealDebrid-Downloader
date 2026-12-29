#ifndef __PROSPERO__
#define _DEFAULT_SOURCE
#endif
#include "downloader.h"
#include "config.h"
#include "extractor.h"
#include "http_client.h"
#include "log.h"
#include "platform.h"
#include "realdebrid.h"
#include "storage.h"
#include "util.h"

#include <curl/curl.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define DL_MAX_JOBS         128
#define DL_MAX_HISTORY      120
#define DL_MIN_SEG_BYTES    (1024ULL * 1024ULL)       /* >= 1 MiB eligible for multi-connection */
#define DL_MIN_SPLIT_BYTES  (2ULL * 1024ULL * 1024ULL)/* min 2 MiB half when stealing (>= 4 MiB rem) */
#define DL_SEG_BUF_16       (4 * 1024 * 1024)         /* 4 MiB pwrite batching (<= 16 conns) */
#define DL_SEG_BUF_32       (2 * 1024 * 1024)         /* 2 MiB pwrite batching (17..32 conns) */
#define DL_SEG_BUF_64       (1 * 1024 * 1024)         /* 1 MiB pwrite batching (33..64 conns) */
#define DL_SINGLE_BUF_SZ    (1 * 1024 * 1024)         /* 1 MiB write buffer for single-stream */
#define DL_SEG_MAX_RETRIES  4
#define DL_RD_POLL_MAX_SEC  600
#define DL_AUTO_WINDOW_MS   4000

typedef struct {
    int64_t start;
    int64_t end;        /* inclusive; may only shrink under seg_mx when stolen */
    int64_t done;       /* bytes persisted via pwrite() relative to start */
    int64_t buffered;   /* bytes reserved/buffered in owner's RAM buffer */
    int     owner;      /* worker_idx owning this segment, or -1 if unclaimed */
    int     finished;   /* 1 when start + done > end */
} dl_seg_t;

typedef struct {
    int        in_use;
    int        worker_active;
    int        id;
    dl_state_t state;
    volatile int pause_req;
    volatile int cancel_req;
    int        delete_partial_on_cancel;

    char       input_url[2048];
    char       direct_url[2048];
    char       host[128];
    char       filename[256];
    char       dest_dir[512];
    char       part_path[1088];
    char       meta_path[1088];
    char       final_path[1024];
    char       password[128];
    char       rd_torrent_id[64];

    int        bypass_rd;
    int        req_connections; /* -1 = global config, 0 = Auto, 1..64 = fixed */
    int        auto_extract;
    int        delete_after_extract;
    int        extract_subfolder;
    int        is_archive;
    int        extract_job_id;

    int        num_segments;
    int        active_conns;
    int        target_conns;
    int        auto_mode;
    uint64_t   bytes_done;
    uint64_t   bytes_total;
    double     speed_bps;
    int        eta_sec;

    int64_t    created_at;
    int64_t    started_at;
    int64_t    finished_at;
    char       status_detail[160];
    char       error[256];
} dl_slot_t;

typedef struct {
    int        id;
    char       filename[256];
    char       final_path[1024];
    char       host[128];
    uint64_t   bytes_total;
    int64_t    finished_at;
    int64_t    duration_sec;
    int        extracted;
    char       state[24];
} dl_hist_t;

static pthread_mutex_t g_dl_mx      = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_dl_cv      = PTHREAD_COND_INITIALIZER;
static dl_slot_t       g_slots[DL_MAX_JOBS];
static dl_hist_t       g_hist[DL_MAX_HISTORY];
static int             g_nhist      = 0;
static int             g_next_id    = 1;
static int             g_running    = 0;
static int             g_active_cnt = 0;
static char            g_hist_path[1024];
static pthread_t       g_dispatcher;

static const char *dl_state_str(dl_state_t s) {
    switch (s) {
        case DL_QUEUED:      return "queued";
        case DL_RESOLVING:   return "resolving";
        case DL_DOWNLOADING: return "downloading";
        case DL_PAUSED:      return "paused";
        case DL_EXTRACTING:  return "extracting";
        case DL_DONE:        return "done";
        case DL_FAILED:      return "failed";
        case DL_CANCELLED:   return "cancelled";
        default:             return "unknown";
    }
}

/* ---- History persistence ---- */

static void history_save_locked(void) {
    if (!g_hist_path[0]) return;
    strbuf_t sb;
    sb_init(&sb);
    sb_append_char(&sb, '[');
    for (int i = 0; i < g_nhist; i++) {
        const dl_hist_t *h = &g_hist[i];
        if (i) sb_append_char(&sb, ',');
        sb_appendf(&sb, "{\"id\":%d,\"filename\":", h->id);
        sb_append_json_str(&sb, h->filename);
        sb_append(&sb, ",\"final_path\":");
        sb_append_json_str(&sb, h->final_path);
        sb_append(&sb, ",\"host\":");
        sb_append_json_str(&sb, h->host);
        sb_appendf(&sb, ",\"bytes_total\":%llu,\"finished_at\":%lld,\"duration_sec\":%lld,"
                        "\"extracted\":%s,\"state\":",
                   (unsigned long long)h->bytes_total, (long long)h->finished_at,
                   (long long)h->duration_sec, h->extracted ? "true" : "false");
        sb_append_json_str(&sb, h->state);
        sb_append_char(&sb, '}');
    }
    sb_append_char(&sb, ']');
    if (sb.data) write_file_atomic(g_hist_path, sb.data, sb.len);
    sb_free(&sb);
}

static void history_load_locked(void) {
    g_nhist = 0;
    if (!g_hist_path[0]) return;
    char *buf = NULL;
    if (read_entire_file(g_hist_path, &buf, NULL, 512 * 1024) != 0 || !buf) return;
    json_val_t *arr = json_parse(buf);
    free(buf);
    if (!arr || arr->type != JSON_ARR) { json_free(arr); return; }
    size_t n = json_arr_len(arr);
    for (size_t i = 0; i < n && g_nhist < DL_MAX_HISTORY; i++) {
        const json_val_t *o = json_arr_get(arr, i);
        if (!o || o->type != JSON_OBJ) continue;
        dl_hist_t *h = &g_hist[g_nhist++];
        memset(h, 0, sizeof(*h));
        h->id           = (int)json_as_i64(json_obj_get(o, "id"), 0);
        h->bytes_total  = (uint64_t)json_as_i64(json_obj_get(o, "bytes_total"), 0);
        h->finished_at  = json_as_i64(json_obj_get(o, "finished_at"), 0);
        h->duration_sec = json_as_i64(json_obj_get(o, "duration_sec"), 0);
        h->extracted    = json_as_bool(json_obj_get(o, "extracted"), 0);
        str_copy(h->filename,   sizeof(h->filename),   json_as_str(json_obj_get(o, "filename"), ""));
        str_copy(h->final_path, sizeof(h->final_path), json_as_str(json_obj_get(o, "final_path"), ""));
        str_copy(h->host,       sizeof(h->host),       json_as_str(json_obj_get(o, "host"), ""));
        str_copy(h->state,      sizeof(h->state),      json_as_str(json_obj_get(o, "state"), "done"));
    }
    json_free(arr);
}

static void history_record_locked(const dl_slot_t *s, int extracted) {
    if (g_nhist >= DL_MAX_HISTORY) {
        memmove(&g_hist[1], &g_hist[0], (DL_MAX_HISTORY - 1) * sizeof(dl_hist_t));
    } else {
        memmove(&g_hist[1], &g_hist[0], (size_t)g_nhist * sizeof(dl_hist_t));
        g_nhist++;
    }
    dl_hist_t *h = &g_hist[0];
    memset(h, 0, sizeof(*h));
    h->id           = s->id;
    h->bytes_total  = s->bytes_total ? s->bytes_total : s->bytes_done;
    h->finished_at  = s->finished_at;
    h->duration_sec = (s->started_at > 0 && s->finished_at >= s->started_at)
                      ? (s->finished_at - s->started_at) : 0;
    h->extracted    = extracted;
    str_copy(h->filename,   sizeof(h->filename),   s->filename);
    str_copy(h->final_path, sizeof(h->final_path), s->final_path);
    str_copy(h->host,       sizeof(h->host),       s->host);
    str_copy(h->state,      sizeof(h->state),      dl_state_str(s->state));
    history_save_locked();
}

/* ---- Segment metadata persistence for true pause/resume ---- */

static void save_meta_file(const char *meta_path, uint64_t total, int nsegs, const dl_seg_t *segs) {
    if (!meta_path || !meta_path[0] || nsegs <= 0) return;
    strbuf_t sb;
    sb_init(&sb);
    sb_appendf(&sb, "{\"total\":%llu,\"segs\":[", (unsigned long long)total);
    for (int i = 0; i < nsegs; i++) {
        if (i) sb_append_char(&sb, ',');
        sb_appendf(&sb, "[%lld,%lld,%lld,%d]",
                   (long long)segs[i].start, (long long)segs[i].end,
                   (long long)segs[i].done, segs[i].finished);
    }
    sb_append(&sb, "]}");
    if (sb.data) write_file_atomic(meta_path, sb.data, sb.len);
    sb_free(&sb);
}

static int load_meta_file(const char *meta_path, uint64_t expected_total, int *out_nsegs, dl_seg_t *segs) {
    char *buf = NULL;
    if (read_entire_file(meta_path, &buf, NULL, 128 * 1024) != 0 || !buf) return -1;
    json_val_t *j = json_parse(buf);
    free(buf);
    if (!j || j->type != JSON_OBJ) { json_free(j); return -1; }
    uint64_t tot = (uint64_t)json_as_i64(json_obj_get(j, "total"), 0);
    const json_val_t *arr = json_obj_get(j, "segs");
    if (tot != expected_total || !arr || arr->type != JSON_ARR) { json_free(j); return -1; }
    size_t n = json_arr_len(arr);
    if (n == 0 || n > DL_MAX_SEGMENTS) { json_free(j); return -1; }
    for (size_t i = 0; i < n; i++) {
        const json_val_t *row = json_arr_get(arr, i);
        if (!row || row->type != JSON_ARR || json_arr_len(row) < 4) { json_free(j); return -1; }
        segs[i].start    = json_as_i64(json_arr_get(row, 0), 0);
        segs[i].end      = json_as_i64(json_arr_get(row, 1), 0);
        segs[i].done     = json_as_i64(json_arr_get(row, 2), 0);
        segs[i].buffered = 0;
        segs[i].owner    = -1;
        segs[i].finished = (int)json_as_i64(json_arr_get(row, 3), 0);
        if (segs[i].start < 0 || segs[i].end < segs[i].start ||
            segs[i].done < 0 || segs[i].done > (segs[i].end - segs[i].start + 1)) {
            json_free(j);
            return -1;
        }
        if ((segs[i].start + segs[i].done) > segs[i].end) segs[i].finished = 1;
    }
    json_free(j);
    *out_nsegs = (int)n;
    return 0;
}

/* ---- Collision resolution ---- */

static int choose_final_path(const char *dest_dir, const char *filename,
                             collision_mode_t mode, char *out_path, size_t cap, int *skipped) {
    *skipped = 0;
    snprintf(out_path, cap, "%s/%s", dest_dir, filename);
    struct stat st;
    if (stat(out_path, &st) != 0) return 0;
    if (mode == COLLISION_OVERWRITE) return 0;
    if (mode == COLLISION_SKIP) { *skipped = 1; return 0; }

    char stem[256], ext[64];
    str_copy(stem, sizeof(stem), filename);
    ext[0] = '\0';
    char *dot = strrchr(stem, '.');
    if (dot && dot > stem && strlen(dot) < sizeof(ext)) {
        str_copy(ext, sizeof(ext), dot);
        *dot = '\0';
    }
    for (int i = 1; i < 1000; i++) {
        snprintf(out_path, cap, "%s/%s (%d)%s", dest_dir, stem, i, ext);
        if (stat(out_path, &st) != 0) return 0;
    }
    return -1;
}

/* ---- Dynamic 64-conn work-stealing + adaptive auto-scaling segmented engine ---- */

typedef struct seg_ctx seg_ctx_t;

typedef struct {
    seg_ctx_t   *ctx;
    int          worker_idx;
    int          seg_idx;
    CURL        *curl;
    uint8_t     *wbuf;
    size_t       wlen;
    size_t       wcap;
    int64_t      req_start;
    int64_t      req_end;
    int          checked_http;
    long         bad_range_http;
    int          hit_shrunk_end;
    volatile int retire;
    volatile int exited;
} seg_worker_arg_t;

struct seg_ctx {
    dl_slot_t        *slot;
    int               fd;
    char              url[2048];
    char              doh_url[256];
    int               speed_limit_kbps;
    int               auto_mode;
    int               init_conns;
    volatile int      target_conns;
    int               num_segs;
    dl_seg_t          segs[DL_MAX_SEGMENTS];
    seg_worker_arg_t  workers[DL_MAX_CONNS];
    pthread_t         threads[DL_MAX_CONNS];
    int               launched[DL_MAX_CONNS];
    pthread_mutex_t   seg_mx;
    pthread_mutex_t   dns_mx;
    pthread_mutex_t   meta_mx;
    CURLSH           *share;
    volatile int      abort_all;
    volatile int      rate_limit_hits;
    char              err[256];
    int64_t           last_meta_ms;
};

static void curl_share_lock_cb(CURL *handle, curl_lock_data data, curl_lock_access access, void *userptr) {
    (void)handle; (void)data; (void)access;
    seg_ctx_t *ctx = (seg_ctx_t *)userptr;
    pthread_mutex_lock(&ctx->dns_mx);
}

static void curl_share_unlock_cb(CURL *handle, curl_lock_data data, void *userptr) {
    (void)handle; (void)data;
    seg_ctx_t *ctx = (seg_ctx_t *)userptr;
    pthread_mutex_unlock(&ctx->dns_mx);
}

/* Claims an unclaimed unfinished segment, or steals the back half of the largest active segment. */
static int claim_or_steal_segment(seg_ctx_t *ctx, int worker_idx, int *out_retiring_busy) {
    if (out_retiring_busy) *out_retiring_busy = 0;
    pthread_mutex_lock(&ctx->seg_mx);

    /* 1. First claim any unclaimed unfinished segment (initial, resumed, or released by retiring worker) */
    for (int i = 0; i < ctx->num_segs; i++) {
        dl_seg_t *g = &ctx->segs[i];
        if (!g->finished && g->owner < 0) {
            if ((g->start + g->done) > g->end) {
                g->finished = 1;
                continue;
            }
            g->owner    = worker_idx;
            g->buffered = 0;
            pthread_mutex_unlock(&ctx->seg_mx);
            return i;
        }
    }

    /* 2. Steal the back half of the active segment with the most remaining bytes */
    int retiring_busy = 0;
    int best_idx = -1;
    int64_t best_rem = 0;
    for (int i = 0; i < ctx->num_segs; i++) {
        dl_seg_t *g = &ctx->segs[i];
        if (g->finished) continue;
        if (g->owner >= 0 && g->owner < DL_MAX_CONNS &&
            __atomic_load_n(&ctx->workers[g->owner].retire, __ATOMIC_ACQUIRE)) {
            retiring_busy = 1;
        }
        int64_t cur_pos = g->start + g->done + g->buffered;
        int64_t rem     = (g->end - cur_pos) + 1;
        if (rem >= (int64_t)(2ULL * DL_MIN_SPLIT_BYTES) && rem > best_rem) {
            best_rem = rem;
            best_idx = i;
        }
    }

    if (best_idx >= 0 && ctx->num_segs < DL_MAX_SEGMENTS) {
        dl_seg_t *v     = &ctx->segs[best_idx];
        int64_t cur_pos = v->start + v->done + v->buffered;
        int64_t half    = best_rem / 2;
        int64_t mid     = (cur_pos + half) & ~((int64_t)65535);
        if (mid < cur_pos + (int64_t)DL_MIN_SPLIT_BYTES) mid = cur_pos + half;
        if (mid > cur_pos && mid <= v->end) {
            int new_idx = ctx->num_segs++;
            dl_seg_t *ns = &ctx->segs[new_idx];
            ns->start    = mid;
            ns->end      = v->end;
            ns->done     = 0;
            ns->buffered = 0;
            ns->owner    = worker_idx;
            ns->finished = 0;
            v->end       = mid - 1;

            int total_segs = ctx->num_segs;
            pthread_mutex_unlock(&ctx->seg_mx);

            pthread_mutex_lock(&g_dl_mx);
            ctx->slot->num_segments = total_segs;
            pthread_mutex_unlock(&g_dl_mx);
            return new_idx;
        }
    }

    pthread_mutex_unlock(&ctx->seg_mx);
    if (out_retiring_busy) *out_retiring_busy = retiring_busy;
    return -1;
}

static int seg_flush_buffer(seg_worker_arg_t *wa, int force_meta) {
    if (wa->wlen == 0) return 0;
    seg_ctx_t *ctx  = wa->ctx;
    dl_slot_t *slot = ctx->slot;
    dl_seg_t  *seg  = &ctx->segs[wa->seg_idx];

    int64_t off = seg->start + seg->done;
    const uint8_t *wp = wa->wbuf;
    size_t rem = wa->wlen;
    while (rem > 0) {
        ssize_t wr = pwrite(ctx->fd, wp, rem, (off_t)off);
        if (wr <= 0) {
            wa->wlen = 0;
            pthread_mutex_lock(&ctx->seg_mx);
            seg->buffered = 0;
            if (!ctx->err[0]) {
                snprintf(ctx->err, sizeof(ctx->err), "disk write failed: %s", strerror(errno));
            }
            ctx->abort_all = 1;
            pthread_mutex_unlock(&ctx->seg_mx);
            return -1;
        }
        wp  += wr;
        off += wr;
        rem -= (size_t)wr;
    }

    size_t flushed = wa->wlen;
    wa->wlen = 0;

    pthread_mutex_lock(&ctx->seg_mx);
    seg->done    += (int64_t)flushed;
    seg->buffered = 0;
    uint64_t total_done = 0;
    int nsegs = ctx->num_segs;
    for (int i = 0; i < nsegs; i++) total_done += (uint64_t)ctx->segs[i].done;
    int64_t now = now_ms();
    int save_now = force_meta || (now - ctx->last_meta_ms >= 2000);
    dl_seg_t *snap = NULL;
    if (save_now) {
        snap = malloc((size_t)nsegs * sizeof(*snap));
        if (snap) {
            memcpy(snap, ctx->segs, (size_t)nsegs * sizeof(*snap));
            ctx->last_meta_ms = now;
        } else {
            save_now = 0;
        }
    }
    pthread_mutex_unlock(&ctx->seg_mx);

    pthread_mutex_lock(&g_dl_mx);
    slot->bytes_done = total_done;
    pthread_mutex_unlock(&g_dl_mx);

    if (save_now && snap) {
        if (force_meta) {
            pthread_mutex_lock(&ctx->meta_mx);
            save_meta_file(slot->meta_path, slot->bytes_total, nsegs, snap);
            pthread_mutex_unlock(&ctx->meta_mx);
        } else if (pthread_mutex_trylock(&ctx->meta_mx) == 0) {
            save_meta_file(slot->meta_path, slot->bytes_total, nsegs, snap);
            pthread_mutex_unlock(&ctx->meta_mx);
        }
    }
    free(snap);
    return 0;
}

static size_t seg_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    seg_worker_arg_t *wa = (seg_worker_arg_t *)userdata;
    seg_ctx_t *ctx = wa->ctx;
    dl_slot_t *slot = ctx->slot;
    size_t n = size * nmemb;

    if (ctx->abort_all || slot->pause_req || slot->cancel_req ||
        __atomic_load_n(&wa->retire, __ATOMIC_ACQUIRE) || !g_running) {
        return 0;
    }
    if (n == 0) return 0;

    /* Guard against proxies/CDNs that silently ignore Range: bytes=X-Y and return HTTP 200 from byte 0 */
    if (!wa->checked_http) {
        long code = 0;
        curl_easy_getinfo(wa->curl, CURLINFO_RESPONSE_CODE, &code);
        wa->checked_http = 1;
        if (wa->req_start > 0 && code != 206) {
            wa->bad_range_http = code;
            return 0;
        }
    }

    dl_seg_t *seg = &ctx->segs[wa->seg_idx];
    size_t off = 0;
    int hit_shrunk = 0;

    while (off < n) {
        size_t space = wa->wcap - wa->wlen;
        if (space == 0) {
            if (seg_flush_buffer(wa, 0) != 0) return 0;
            space = wa->wcap - wa->wlen;
        }

        /* Atomically check seg->end and reserve bytes in seg->buffered so no thief steals them */
        pthread_mutex_lock(&ctx->seg_mx);
        int64_t seg_end = seg->end;
        int64_t cur_pos = seg->start + seg->done + (int64_t)wa->wlen;
        int64_t remain  = (seg_end - cur_pos) + 1;
        if (remain <= 0) {
            wa->hit_shrunk_end = 1;
            pthread_mutex_unlock(&ctx->seg_mx);
            return 0;
        }
        size_t want = n - off;
        if ((int64_t)want > remain) want = (size_t)remain;
        size_t chunk = want < space ? want : space;
        seg->buffered = (int64_t)(wa->wlen + chunk);
        if ((cur_pos + (int64_t)chunk) > seg_end && seg_end < wa->req_end) {
            hit_shrunk = 1;
        }
        pthread_mutex_unlock(&ctx->seg_mx);

        memcpy(wa->wbuf + wa->wlen, ptr + off, chunk);
        wa->wlen += chunk;
        off += chunk;

        if (wa->wlen >= wa->wcap) {
            if (seg_flush_buffer(wa, 0) != 0) return 0;
        }
        if (hit_shrunk) {
            wa->hit_shrunk_end = 1;
            return 0;
        }
    }
    return n;
}

static int seg_xfer_cb(void *clientp, curl_off_t dlt, curl_off_t dln, curl_off_t ult, curl_off_t uln) {
    (void)dlt; (void)dln; (void)ult; (void)uln;
    seg_worker_arg_t *wa = (seg_worker_arg_t *)clientp;
    if (wa->ctx->abort_all || wa->ctx->slot->pause_req || wa->ctx->slot->cancel_req ||
        __atomic_load_n(&wa->retire, __ATOMIC_ACQUIRE) || !g_running) {
        return 1;
    }
    return 0;
}

static void *seg_worker_thread(void *arg) {
    seg_worker_arg_t *wa = (seg_worker_arg_t *)arg;
    seg_ctx_t *ctx = wa->ctx;
    dl_slot_t *slot = ctx->slot;

    /* Memory-capped write batching: <= 80 MiB even at full 64 parallel connections */
    if (ctx->auto_mode) {
        wa->wcap = (wa->worker_idx < 16) ? DL_SEG_BUF_32 : DL_SEG_BUF_64;
    } else if (ctx->init_conns <= 16) {
        wa->wcap = DL_SEG_BUF_16;
    } else if (ctx->init_conns <= 32) {
        wa->wcap = DL_SEG_BUF_32;
    } else {
        wa->wcap = DL_SEG_BUF_64;
    }
    wa->wbuf = malloc(wa->wcap);
    wa->wlen = 0;
    if (!wa->wbuf) {
        wa->wcap = 256 * 1024;
        wa->wbuf = malloc(wa->wcap);
    }
    if (!wa->wbuf) {
        pthread_mutex_lock(&ctx->seg_mx);
        if (!ctx->err[0]) str_copy(ctx->err, sizeof(ctx->err), "out of memory allocating write buffer");
        ctx->abort_all = 1;
        pthread_mutex_unlock(&ctx->seg_mx);
        __atomic_store_n(&wa->exited, 1, __ATOMIC_RELEASE);
        return NULL;
    }

    CURL *c = curl_easy_init();
    if (!c) {
        free(wa->wbuf);
        wa->wbuf = NULL;
        pthread_mutex_lock(&ctx->seg_mx);
        if (!ctx->err[0]) str_copy(ctx->err, sizeof(ctx->err), "curl_easy_init failed");
        ctx->abort_all = 1;
        pthread_mutex_unlock(&ctx->seg_mx);
        __atomic_store_n(&wa->exited, 1, __ATOMIC_RELEASE);
        return NULL;
    }
    wa->curl = c;

    /* Persistent handle per worker: keeps TLS/TCP alive across stolen segments */
    http_apply_common(c, ctx->url, ctx->doh_url);
    http_enable_fast_tcp(c);
    if (ctx->share) curl_easy_setopt(c, CURLOPT_SHARE, ctx->share);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, seg_write_cb);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, wa);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, seg_xfer_cb);
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, wa);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 30L);
    curl_easy_setopt(c, CURLOPT_BUFFERSIZE, 524288L);

    pthread_mutex_lock(&g_dl_mx);
    slot->active_conns++;
    pthread_mutex_unlock(&g_dl_mx);

    while (!ctx->abort_all && !slot->pause_req && !slot->cancel_req &&
           !__atomic_load_n(&wa->retire, __ATOMIC_ACQUIRE) && g_running) {
        int retiring_busy = 0;
        int sidx = claim_or_steal_segment(ctx, wa->worker_idx, &retiring_busy);
        if (sidx < 0) {
            if (retiring_busy) {
                usleep(50000);
                continue;
            }
            break;
        }
        wa->seg_idx = sidx;
        dl_seg_t *seg = &ctx->segs[sidx];

        for (int attempt = 0; attempt <= DL_SEG_MAX_RETRIES; attempt++) {
            if (ctx->abort_all || slot->pause_req || slot->cancel_req ||
                __atomic_load_n(&wa->retire, __ATOMIC_ACQUIRE) || !g_running) {
                break;
            }

            pthread_mutex_lock(&ctx->seg_mx);
            int64_t cur_start = seg->start + seg->done;
            int64_t cur_end   = seg->end;
            seg->buffered     = 0;
            pthread_mutex_unlock(&ctx->seg_mx);

            if (cur_start > cur_end) {
                pthread_mutex_lock(&ctx->seg_mx);
                seg->finished = 1;
                pthread_mutex_unlock(&ctx->seg_mx);
                break;
            }

            wa->wlen           = 0;
            wa->req_start      = cur_start;
            wa->req_end        = cur_end;
            wa->checked_http   = 0;
            wa->bad_range_http = 0;
            wa->hit_shrunk_end = 0;

            char range_hdr[96];
            snprintf(range_hdr, sizeof(range_hdr), "%lld-%lld", (long long)cur_start, (long long)cur_end);
            curl_easy_setopt(c, CURLOPT_RANGE, range_hdr);
            if (ctx->speed_limit_kbps > 0) {
                int denom = __atomic_load_n(&ctx->target_conns, __ATOMIC_RELAXED);
                if (denom < 1) denom = 1;
                curl_off_t per_conn = (curl_off_t)(((int64_t)ctx->speed_limit_kbps * 1024LL) / denom);
                if (per_conn < 4096) per_conn = 4096;
                curl_easy_setopt(c, CURLOPT_MAX_RECV_SPEED_LARGE, per_conn);
            }

            CURLcode res = curl_easy_perform(c);
            long http_code = 0;
            curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &http_code);

            if (wa->wlen > 0) {
                if (seg_flush_buffer(wa, 0) != 0) break;
            }

            if (slot->pause_req || slot->cancel_req || !g_running) break;

            pthread_mutex_lock(&ctx->seg_mx);
            int seg_complete = ((seg->start + seg->done) > seg->end);
            if (seg_complete) seg->finished = 1;
            pthread_mutex_unlock(&ctx->seg_mx);

            if (seg_complete) break;
            if (__atomic_load_n(&wa->retire, __ATOMIC_ACQUIRE) || ctx->abort_all) break;

            if (wa->bad_range_http > 0) http_code = wa->bad_range_http;

            if (http_code == 429 || http_code == 503 || http_code == 509 ||
                res == CURLE_COULDNT_CONNECT || res == CURLE_GOT_NOTHING) {
                __atomic_add_fetch(&ctx->rate_limit_hits, 1, __ATOMIC_RELAXED);
            }

            if (attempt < DL_SEG_MAX_RETRIES && !ctx->abort_all &&
                !__atomic_load_n(&wa->retire, __ATOMIC_ACQUIRE)) {
                int backoff_ms = (http_code == 429 || http_code == 503)
                                 ? (1000 * (1 << attempt))
                                 : (500 * (1 << attempt));
                log_warn("dl #%d w%d seg %d retry %d/%d (curl=%d http=%ld)",
                         slot->id, wa->worker_idx, sidx, attempt + 1, DL_SEG_MAX_RETRIES, (int)res, http_code);
                for (int slp = 0; slp < backoff_ms && !ctx->abort_all && !slot->pause_req &&
                                  !slot->cancel_req && !__atomic_load_n(&wa->retire, __ATOMIC_ACQUIRE) &&
                                  g_running; slp += 100) {
                    usleep(100000);
                }
            } else if (!ctx->abort_all && !__atomic_load_n(&wa->retire, __ATOMIC_ACQUIRE)) {
                pthread_mutex_lock(&ctx->seg_mx);
                if (!ctx->err[0]) {
                    snprintf(ctx->err, sizeof(ctx->err), "segment %d failed (HTTP %ld, %s)",
                             sidx, http_code, curl_easy_strerror(res));
                }
                ctx->abort_all = 1;
                pthread_mutex_unlock(&ctx->seg_mx);
            }
        }

        pthread_mutex_lock(&ctx->seg_mx);
        if (seg->owner == wa->worker_idx) {
            seg->owner    = -1;
            seg->buffered = 0;
            if ((seg->start + seg->done) > seg->end) seg->finished = 1;
        }
        pthread_mutex_unlock(&ctx->seg_mx);
        wa->seg_idx = -1;
    }

    curl_easy_cleanup(c);
    wa->curl = NULL;
    free(wa->wbuf);
    wa->wbuf = NULL;
    pthread_mutex_lock(&g_dl_mx);
    slot->active_conns--;
    pthread_mutex_unlock(&g_dl_mx);
    __atomic_store_n(&wa->exited, 1, __ATOMIC_RELEASE);
    return NULL;
}

static int spawn_seg_worker(seg_ctx_t *ctx, int idx) {
    if (idx < 0 || idx >= DL_MAX_CONNS || ctx->launched[idx]) return 0;
    memset(&ctx->workers[idx], 0, sizeof(ctx->workers[idx]));
    ctx->workers[idx].ctx        = ctx;
    ctx->workers[idx].worker_idx = idx;
    ctx->workers[idx].seg_idx    = -1;
    if (thread_spawn(&ctx->threads[idx], seg_worker_thread, &ctx->workers[idx]) == 0) {
        ctx->launched[idx] = 1;
        return 0;
    }
    return -1;
}

/* ---- Single-stream fallback transfer (with 1 MiB write buffering + fast TCP) ---- */

typedef struct {
    dl_slot_t *slot;
    int        fd;
    uint8_t   *wbuf;
    size_t     wlen;
    size_t     wcap;
    uint64_t   written;
    char       err[256];
} single_ctx_t;

static int single_flush(single_ctx_t *sc) {
    if (sc->wlen == 0) return 0;
    const uint8_t *wp = sc->wbuf;
    size_t rem = sc->wlen;
    while (rem > 0) {
        ssize_t wr = write(sc->fd, wp, rem);
        if (wr <= 0) {
            snprintf(sc->err, sizeof(sc->err), "disk write failed: %s", strerror(errno));
            sc->wlen = 0;
            return -1;
        }
        wp  += wr;
        rem -= (size_t)wr;
    }
    sc->written += sc->wlen;
    sc->wlen = 0;
    pthread_mutex_lock(&g_dl_mx);
    sc->slot->bytes_done = sc->written;
    pthread_mutex_unlock(&g_dl_mx);
    return 0;
}

static size_t single_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    single_ctx_t *sc = (single_ctx_t *)userdata;
    if (sc->slot->pause_req || sc->slot->cancel_req || !g_running) return 0;
    size_t n = size * nmemb;
    if (!sc->wbuf) {
        const uint8_t *wp = (const uint8_t *)ptr;
        size_t rem = n;
        while (rem > 0) {
            ssize_t wr = write(sc->fd, wp, rem);
            if (wr <= 0) {
                snprintf(sc->err, sizeof(sc->err), "disk write failed: %s", strerror(errno));
                return 0;
            }
            wp  += wr;
            rem -= (size_t)wr;
        }
        sc->written += n;
        pthread_mutex_lock(&g_dl_mx);
        sc->slot->bytes_done = sc->written;
        pthread_mutex_unlock(&g_dl_mx);
        return n;
    }
    size_t off = 0;
    while (off < n) {
        size_t space = sc->wcap - sc->wlen;
        size_t chunk = (n - off) < space ? (n - off) : space;
        memcpy(sc->wbuf + sc->wlen, ptr + off, chunk);
        sc->wlen += chunk;
        off += chunk;
        if (sc->wlen >= sc->wcap) {
            if (single_flush(sc) != 0) return 0;
        }
    }
    return n;
}

static int single_xfer_cb(void *clientp, curl_off_t dlt, curl_off_t dln, curl_off_t ult, curl_off_t uln) {
    (void)dln; (void)ult; (void)uln;
    single_ctx_t *sc = (single_ctx_t *)clientp;
    if (dlt > 0 && sc->slot->bytes_total == 0) {
        pthread_mutex_lock(&g_dl_mx);
        sc->slot->bytes_total = (uint64_t)dlt;
        pthread_mutex_unlock(&g_dl_mx);
    }
    return (sc->slot->pause_req || sc->slot->cancel_req || !g_running) ? 1 : 0;
}

/* ---- Background speed / keep-awake sampler while job runs ---- */

typedef struct {
    dl_slot_t   *slot;
    volatile int done;
    int          keep_awake;
} monitor_arg_t;

static void *monitor_thread(void *arg) {
    monitor_arg_t *m = (monitor_arg_t *)arg;
    uint64_t prev_bytes = m->slot->bytes_done;
    int64_t  prev_ms    = now_ms();
    int64_t  last_awake = prev_ms;
    double   ema_bps    = 0.0;

    while (!m->done && g_running) {
        usleep(500000);
        if (m->done) break;
        int64_t cur_ms = now_ms();
        int64_t dt = cur_ms - prev_ms;
        if (dt <= 0) continue;

        pthread_mutex_lock(&g_dl_mx);
        uint64_t cur_bytes = m->slot->bytes_done;
        uint64_t total     = m->slot->bytes_total;
        double inst_bps = (cur_bytes >= prev_bytes)
                          ? ((double)(cur_bytes - prev_bytes) * 1000.0 / (double)dt)
                          : 0.0;
        ema_bps = (ema_bps <= 1.0) ? inst_bps : (0.35 * inst_bps + 0.65 * ema_bps);
        m->slot->speed_bps = ema_bps;
        if (total > cur_bytes && ema_bps > 100.0) {
            m->slot->eta_sec = (int)((double)(total - cur_bytes) / ema_bps);
        } else {
            m->slot->eta_sec = 0;
        }
        pthread_mutex_unlock(&g_dl_mx);

        prev_bytes = cur_bytes;
        prev_ms    = cur_ms;

        if (m->keep_awake && cur_ms - last_awake >= 20000) {
            platform_keep_awake();
            last_awake = cur_ms;
        }
    }
    return NULL;
}

/* ---- Main per-job execution (strictly heap-allocated state to stay tiny on PS5 stack) ---- */

static void set_job_status(dl_slot_t *s, dl_state_t st, const char *detail) {
    pthread_mutex_lock(&g_dl_mx);
    s->state = st;
    if (detail) str_copy(s->status_detail, sizeof(s->status_detail), detail);
    pthread_mutex_unlock(&g_dl_mx);
}

static void fail_job(dl_slot_t *s, const char *msg, const app_config_t *cfg) {
    pthread_mutex_lock(&g_dl_mx);
    s->state        = DL_FAILED;
    s->speed_bps    = 0;
    s->eta_sec      = 0;
    s->active_conns = 0;
    s->finished_at  = now_sec();
    str_copy(s->error, sizeof(s->error), msg);
    str_copy(s->status_detail, sizeof(s->status_detail), "failed");
    history_record_locked(s, 0);
    pthread_mutex_unlock(&g_dl_mx);
    log_err("dl #%d failed (%s): %s", s->id, s->filename[0] ? s->filename : s->input_url, msg);
    if (cfg && cfg->notify_ps5) platform_notify("Download Failed", msg);
}

static int resolve_magnet_or_torrent(dl_slot_t *s, const app_config_t *cfg, char *err, size_t err_cap) {
    char tid[64];
    if (s->rd_torrent_id[0]) {
        str_copy(tid, sizeof(tid), s->rd_torrent_id);
    } else {
        set_job_status(s, DL_RESOLVING, "Adding magnet to Real-Debrid...");
        log_info("dl #%d adding magnet to Real-Debrid", s->id);
        if (rd_add_magnet(cfg->rd_api_key, cfg->doh_url, s->input_url, tid, sizeof(tid), err, err_cap) != 0) {
            return -1;
        }
        pthread_mutex_lock(&g_dl_mx);
        str_copy(s->rd_torrent_id, sizeof(s->rd_torrent_id), tid);
        pthread_mutex_unlock(&g_dl_mx);
    }

    rd_torrent_t *info = calloc(1, sizeof(*info));
    if (!info) { str_copy(err, err_cap, "out of memory"); return -1; }

    int selected = 0;
    int64_t deadline = now_sec() + DL_RD_POLL_MAX_SEC;
    int rc = -1;

    while (now_sec() < deadline) {
        if (s->cancel_req || s->pause_req || !g_running) { rc = -2; break; }
        if (rd_torrent_info(cfg->rd_api_key, cfg->doh_url, tid, info, err, err_cap) != 0) {
            rc = -1;
            break;
        }
        pthread_mutex_lock(&g_dl_mx);
        if (info->filename[0] && !s->filename[0]) {
            sanitize_filename(info->filename, s->filename, sizeof(s->filename));
        }
        pthread_mutex_unlock(&g_dl_mx);

        if (strcmp(info->status, "waiting_files_selection") == 0 && !selected) {
            set_job_status(s, DL_RESOLVING, "Selecting torrent files in Real-Debrid...");
            if (rd_select_files(cfg->rd_api_key, cfg->doh_url, tid, "all", err, err_cap) != 0) {
                rc = -1;
                break;
            }
            selected = 1;
            usleep(600000);
            continue;
        }
        if (strcmp(info->status, "downloaded") == 0 && info->num_links > 0) {
            pthread_mutex_lock(&g_dl_mx);
            str_copy(s->input_url, sizeof(s->input_url), info->links[0]);
            s->rd_torrent_id[0] = '\0';
            pthread_mutex_unlock(&g_dl_mx);

            if (info->num_links > 1) {
                dl_add_opts_t *sub = calloc(1, sizeof(*sub));
                if (sub) {
                    sub->auto_extract         = s->auto_extract;
                    sub->delete_after_extract = s->delete_after_extract;
                    sub->extract_subfolder    = s->extract_subfolder;
                    sub->connections          = s->req_connections;
                    str_copy(sub->dest_dir, sizeof(sub->dest_dir), s->dest_dir);
                    str_copy(sub->password, sizeof(sub->password), s->password);
                    for (int i = 1; i < info->num_links; i++) {
                        char sub_err[128];
                        downloader_add_url(info->links[i], sub, sub_err, sizeof(sub_err));
                    }
                    free(sub);
                }
            }
            rc = 0;
            break;
        }
        if (strcmp(info->status, "magnet_error") == 0 ||
            strcmp(info->status, "error") == 0 ||
            strcmp(info->status, "virus") == 0 ||
            strcmp(info->status, "dead") == 0) {
            snprintf(err, err_cap, "Real-Debrid torrent status: %s", info->status);
            rc = -1;
            break;
        }
        char detail[128];
        snprintf(detail, sizeof(detail), "Real-Debrid cloud: %s (%.0f%%)", info->status, info->progress);
        set_job_status(s, DL_RESOLVING, detail);
        sleep(2);
    }

    if (rc == -1 && !err[0]) {
        str_copy(err, err_cap, "timed out waiting for Real-Debrid cloud torrent");
    }
    free(info);
    return rc;
}

typedef struct {
    app_config_t  cfg;
    rd_download_t rd;
    http_probe_t  probe;
    char          valid_dir[STORAGE_PATH_MAX];
    char          final_path[1024];
    char          first_link[2048];
    char          err[256];
} job_work_t;

static void *job_worker_thread(void *arg) {
    dl_slot_t *s = (dl_slot_t *)arg;
    job_work_t *w = calloc(1, sizeof(*w));
    if (!w) {
        fail_job(s, "out of memory", NULL);
        pthread_mutex_lock(&g_dl_mx);
        s->worker_active = 0;
        g_active_cnt--;
        pthread_cond_broadcast(&g_dl_cv);
        pthread_mutex_unlock(&g_dl_mx);
        return NULL;
    }
    config_get(&w->cfg);

    pthread_mutex_lock(&g_dl_mx);
    if (s->started_at == 0) s->started_at = now_sec();
    s->error[0] = '\0';
    pthread_mutex_unlock(&g_dl_mx);

    log_info("dl #%d worker started (dest=%s, bypass_rd=%d)", s->id, s->dest_dir, s->bypass_rd);

    /* Step 1: Resolve magnet / torrent / Real-Debrid link */
    if (!s->direct_url[0]) {
        rd_link_kind_t kind = rd_classify_url(s->input_url);
        if (s->rd_torrent_id[0] || kind == RD_LINK_MAGNET) {
            int r = resolve_magnet_or_torrent(s, &w->cfg, w->err, sizeof(w->err));
            if (r == -2) goto handle_pause_or_cancel;
            if (r != 0) { fail_job(s, w->err, &w->cfg); goto finish_worker; }
            kind = rd_classify_url(s->input_url);
        }

        if (kind == RD_LINK_DIRECT_CDN || s->bypass_rd) {
            pthread_mutex_lock(&g_dl_mx);
            str_copy(s->direct_url, sizeof(s->direct_url), s->input_url);
            str_copy(s->host, sizeof(s->host), kind == RD_LINK_DIRECT_CDN ? "real-debrid.com" : "direct");
            pthread_mutex_unlock(&g_dl_mx);
        } else {
            set_job_status(s, DL_RESOLVING, "Unrestricting link via Real-Debrid...");
            log_info("dl #%d calling Real-Debrid /unrestrict/link", s->id);
            if (rd_unrestrict_link(w->cfg.rd_api_key, w->cfg.doh_url, s->input_url, s->password,
                                   &w->rd, w->err, sizeof(w->err)) != 0) {
                if (!strstr(w->err, "code 8") && !strstr(w->err, "code 9") && !strstr(w->err, "not configured")) {
                    char **flinks = NULL;
                    size_t fcnt = 0;
                    char ferr[128] = {0};
                    if (rd_unrestrict_folder(w->cfg.rd_api_key, w->cfg.doh_url, s->input_url,
                                             &flinks, &fcnt, ferr, sizeof(ferr)) == 0 && fcnt > 0) {
                        dl_add_opts_t *sub = calloc(1, sizeof(*sub));
                        if (sub) {
                            sub->auto_extract         = s->auto_extract;
                            sub->delete_after_extract = s->delete_after_extract;
                            sub->extract_subfolder    = s->extract_subfolder;
                            sub->connections          = s->req_connections;
                            str_copy(sub->dest_dir, sizeof(sub->dest_dir), s->dest_dir);
                            str_copy(sub->password, sizeof(sub->password), s->password);
                            for (size_t i = 1; i < fcnt; i++) {
                                char se[128];
                                downloader_add_url(flinks[i], sub, se, sizeof(se));
                            }
                            free(sub);
                        }
                        str_copy(w->first_link, sizeof(w->first_link), flinks[0]);
                        for (size_t i = 0; i < fcnt; i++) free(flinks[i]);
                        free(flinks);
                        if (rd_unrestrict_link(w->cfg.rd_api_key, w->cfg.doh_url, w->first_link,
                                               s->password, &w->rd, w->err, sizeof(w->err)) != 0) {
                            fail_job(s, w->err, &w->cfg);
                            goto finish_worker;
                        }
                    } else {
                        for (size_t i = 0; i < fcnt; i++) free(flinks[i]);
                        free(flinks);
                        fail_job(s, w->err, &w->cfg);
                        goto finish_worker;
                    }
                } else {
                    fail_job(s, w->err, &w->cfg);
                    goto finish_worker;
                }
            }
            pthread_mutex_lock(&g_dl_mx);
            str_copy(s->direct_url, sizeof(s->direct_url), w->rd.download_url);
            str_copy(s->host, sizeof(s->host), w->rd.host[0] ? w->rd.host : "real-debrid.com");
            if (!s->filename[0] && w->rd.filename[0]) {
                sanitize_filename(w->rd.filename, s->filename, sizeof(s->filename));
            }
            if (w->rd.filesize > 0) s->bytes_total = w->rd.filesize;
            pthread_mutex_unlock(&g_dl_mx);
            log_info("dl #%d unrestricted: %s (%llu bytes, host=%s)",
                     s->id, s->filename, (unsigned long long)s->bytes_total, s->host);
        }
    }

    if (s->pause_req || s->cancel_req || !g_running) goto handle_pause_or_cancel;

    /* Step 2: Probe direct URL for size, Range capability, and filename */
    set_job_status(s, DL_RESOLVING, "Probing download server...");
    int probe_ok = (http_probe_url(s->direct_url, w->cfg.doh_url, &w->probe) == 0);
    if (!probe_ok && w->probe.status >= 400) {
        snprintf(w->err, sizeof(w->err), "Download server returned HTTP %ld", w->probe.status);
        fail_job(s, w->err, &w->cfg);
        goto finish_worker;
    }

    pthread_mutex_lock(&g_dl_mx);
    if (probe_ok && w->probe.content_length > 0) {
        s->bytes_total = (uint64_t)w->probe.content_length;
    }
    if (!s->filename[0]) {
        if (probe_ok && w->probe.filename[0]) {
            sanitize_filename(w->probe.filename, s->filename, sizeof(s->filename));
        } else {
            url_extract_filename(s->direct_url, s->filename, sizeof(s->filename));
        }
    }
    s->is_archive = is_archive_filename(s->filename);
    pthread_mutex_unlock(&g_dl_mx);

    if (storage_resolve_target(s->dest_dir, w->valid_dir, sizeof(w->valid_dir)) != 0 ||
        mkdir_p(w->valid_dir) != 0) {
        fail_job(s, "destination path is invalid or not writable", &w->cfg);
        goto finish_worker;
    }

    uint64_t free_b = 0;
    if (s->bytes_total > 0 && storage_free_space(w->valid_dir, &free_b, NULL) == 0) {
        if (free_b < s->bytes_total + (16ULL * 1024 * 1024)) {
            char need_s[32], free_s[32];
            format_bytes(s->bytes_total, need_s, sizeof(need_s));
            format_bytes(free_b, free_s, sizeof(free_s));
            snprintf(w->err, sizeof(w->err), "not enough disk space on %s (need %s, free %s)",
                     w->valid_dir, need_s, free_s);
            fail_job(s, w->err, &w->cfg);
            goto finish_worker;
        }
    }

    int skipped = 0;
    if (!s->final_path[0]) {
        if (choose_final_path(w->valid_dir, s->filename, w->cfg.collision_mode,
                              w->final_path, sizeof(w->final_path), &skipped) != 0) {
            fail_job(s, "too many filename collisions in destination folder", &w->cfg);
            goto finish_worker;
        }
        pthread_mutex_lock(&g_dl_mx);
        str_copy(s->final_path, sizeof(s->final_path), w->final_path);
        snprintf(s->part_path, sizeof(s->part_path), "%s.rdpart", w->final_path);
        snprintf(s->meta_path, sizeof(s->meta_path), "%s.rdmeta", w->final_path);
        pthread_mutex_unlock(&g_dl_mx);
    }

    if (skipped) {
        pthread_mutex_lock(&g_dl_mx);
        s->state        = DL_DONE;
        s->bytes_done   = s->bytes_total;
        s->finished_at  = now_sec();
        str_copy(s->status_detail, sizeof(s->status_detail), "skipped (file already exists)");
        history_record_locked(s, 0);
        pthread_mutex_unlock(&g_dl_mx);
        goto finish_worker;
    }

    /* Step 3: Start transfer (multi-connection segmented + auto-scaling vs single-stream) */
    int req_conns = (s->req_connections >= 0) ? s->req_connections : w->cfg.connections;
    if (req_conns < 0) req_conns = 0;
    if (req_conns > DL_MAX_CONNS) req_conns = DL_MAX_CONNS;

    int size_cap = (s->bytes_total > 0) ? (int)(s->bytes_total / (256ULL * 1024ULL)) : 1;
    if (size_cap < 1) size_cap = 1;
    if (size_cap > DL_MAX_CONNS) size_cap = DL_MAX_CONNS;

    int auto_mode  = (req_conns == 0 && size_cap > 8);
    int init_conns = auto_mode ? 8 : (req_conns == 0 ? size_cap : (req_conns > size_cap ? size_cap : req_conns));
    int max_conns  = auto_mode ? size_cap : init_conns;

    int use_segmented = (probe_ok && w->probe.accept_ranges &&
                         s->bytes_total >= DL_MIN_SEG_BYTES && (auto_mode || init_conns > 1));

    pthread_mutex_lock(&g_dl_mx);
    s->auto_mode    = use_segmented ? auto_mode : 0;
    s->target_conns = use_segmented ? init_conns : 1;
    pthread_mutex_unlock(&g_dl_mx);

    set_job_status(s, DL_DOWNLOADING,
                   use_segmented ? (auto_mode ? "Downloading (Auto-Scaling)..." : "Downloading (multi-connection)...")
                                 : "Downloading...");
    log_info("dl #%d starting %s (%llu bytes, %s, conns=%d%s) -> %s",
             s->id, s->filename, (unsigned long long)s->bytes_total,
             use_segmented ? "segmented" : "single",
             use_segmented ? init_conns : 1,
             (use_segmented && auto_mode) ? " auto->64" : "",
             s->final_path);

    monitor_arg_t mon = { .slot = s, .done = 0, .keep_awake = w->cfg.keep_awake };
    pthread_t mon_thr;
    int mon_started = (thread_spawn(&mon_thr, monitor_thread, &mon) == 0);

    int dl_rc = 0;

    if (use_segmented) {
        seg_ctx_t *ctx = calloc(1, sizeof(*ctx));
        if (!ctx) {
            dl_rc = -1;
            str_copy(w->err, sizeof(w->err), "out of memory");
        } else {
            ctx->slot             = s;
            ctx->auto_mode        = auto_mode;
            ctx->init_conns       = init_conns;
            ctx->target_conns     = init_conns;
            ctx->speed_limit_kbps = w->cfg.speed_limit_kbps;
            str_copy(ctx->url, sizeof(ctx->url), w->probe.final_url[0] ? w->probe.final_url : s->direct_url);
            str_copy(ctx->doh_url, sizeof(ctx->doh_url), w->cfg.doh_url);
            pthread_mutex_init(&ctx->seg_mx, NULL);
            pthread_mutex_init(&ctx->dns_mx, NULL);
            pthread_mutex_init(&ctx->meta_mx, NULL);
            ctx->last_meta_ms = now_ms();

            ctx->share = curl_share_init();
            if (ctx->share) {
                curl_share_setopt(ctx->share, CURLSHOPT_LOCKFUNC, curl_share_lock_cb);
                curl_share_setopt(ctx->share, CURLSHOPT_UNLOCKFUNC, curl_share_unlock_cb);
                curl_share_setopt(ctx->share, CURLSHOPT_USERDATA, ctx);
                curl_share_setopt(ctx->share, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS);
            }

            struct stat pst;
            int resumed = 0;
            if (stat(s->part_path, &pst) == 0 && pst.st_size > 0 &&
                load_meta_file(s->meta_path, s->bytes_total, &ctx->num_segs, ctx->segs) == 0) {
                resumed = 1;
                uint64_t done_sum = 0;
                for (int i = 0; i < ctx->num_segs; i++) done_sum += (uint64_t)ctx->segs[i].done;
                pthread_mutex_lock(&g_dl_mx);
                s->bytes_done   = done_sum;
                s->num_segments = ctx->num_segs;
                pthread_mutex_unlock(&g_dl_mx);
                log_info("dl #%d resuming segmented download (%llu / %llu bytes, %d segs -> %d%s conns)",
                         s->id, (unsigned long long)done_sum, (unsigned long long)s->bytes_total,
                         ctx->num_segs, init_conns, auto_mode ? " auto" : "");
            }

            ctx->fd = open(s->part_path, O_RDWR | O_CREAT, 0666);
            if (ctx->fd < 0) {
                snprintf(w->err, sizeof(w->err), "cannot open %s: %s", s->part_path, strerror(errno));
                dl_rc = -1;
            } else {
                if (!resumed) {
                    /* Avoid pre-zeroing massive files on exFAT USB drives (/mnt/usb*) */
                    if (strncmp(w->valid_dir, "/mnt/usb", 8) != 0) {
                        if (ftruncate(ctx->fd, (off_t)s->bytes_total) != 0) {
                            log_warn("dl #%d ftruncate skipped (%s); writing directly", s->id, strerror(errno));
                        }
                    }
                    ctx->num_segs = init_conns;
                    int64_t chunk = (int64_t)(s->bytes_total / (uint64_t)init_conns);
                    for (int i = 0; i < init_conns; i++) {
                        ctx->segs[i].start    = (int64_t)i * chunk;
                        ctx->segs[i].end      = (i == init_conns - 1)
                                                ? (int64_t)s->bytes_total - 1
                                                : ((int64_t)(i + 1) * chunk - 1);
                        ctx->segs[i].done     = 0;
                        ctx->segs[i].buffered = 0;
                        ctx->segs[i].owner    = -1;
                        ctx->segs[i].finished = 0;
                    }
                    pthread_mutex_lock(&g_dl_mx);
                    s->num_segments = init_conns;
                    pthread_mutex_unlock(&g_dl_mx);
                    save_meta_file(s->meta_path, s->bytes_total, ctx->num_segs, ctx->segs);
                }

                /* Spawn initial workers */
                int cur_target = init_conns;
                int high_water = 0;
                for (int i = 0; i < cur_target; i++) {
                    if (spawn_seg_worker(ctx, i) == 0) {
                        if (i + 1 > high_water) high_water = i + 1;
                    } else if (i == 0) {
                        ctx->abort_all = 1;
                        str_copy(ctx->err, sizeof(ctx->err), "failed to spawn download thread");
                        break;
                    } else {
                        cur_target = i;
                        break;
                    }
                }
                __atomic_store_n(&ctx->target_conns, cur_target, __ATOMIC_RELAXED);
                pthread_mutex_lock(&g_dl_mx);
                s->target_conns = cur_target;
                pthread_mutex_unlock(&g_dl_mx);

                /* Adaptive auto-scaler coordinator loop (steps 8 -> 16 -> 24 -> 32 -> 48 -> 64) */
                static const int k_steps[] = { 8, 16, 24, 32, 48, 64 };
                const int k_nsteps = (int)(sizeof(k_steps) / sizeof(k_steps[0]));
                int step_idx   = 0;
                int best_conns = cur_target;
                double best_bps = 0.0;
                int locked     = (!auto_mode || ctx->speed_limit_kbps > 0 || max_conns <= cur_target);
                int64_t win_ms = now_ms();
                uint64_t win_bytes = s->bytes_done;
                int win_rl     = 0;

                for (;;) {
                    usleep(50000);

                    int alive = 0;
                    for (int i = 0; i < high_water; i++) {
                        if (ctx->launched[i] && !__atomic_load_n(&ctx->workers[i].exited, __ATOMIC_ACQUIRE)) {
                            alive++;
                        }
                    }
                    if (alive == 0) break;

                    if (locked || ctx->abort_all || s->pause_req || s->cancel_req || !g_running) {
                        continue;
                    }

                    int64_t cur_ms = now_ms();
                    int64_t dt_ms  = cur_ms - win_ms;
                    if (dt_ms < DL_AUTO_WINDOW_MS) continue;

                    pthread_mutex_lock(&g_dl_mx);
                    uint64_t cur_bytes = s->bytes_done;
                    pthread_mutex_unlock(&g_dl_mx);
                    int cur_rl = __atomic_load_n(&ctx->rate_limit_hits, __ATOMIC_RELAXED);

                    double window_bps = (cur_bytes >= win_bytes)
                                        ? ((double)(cur_bytes - win_bytes) * 1000.0 / (double)dt_ms)
                                        : 0.0;
                    uint64_t rem_bytes = (s->bytes_total > cur_bytes) ? (s->bytes_total - cur_bytes) : 0;

                    win_ms    = cur_ms;
                    win_bytes = cur_bytes;

                    if (cur_rl > win_rl) {
                        /* Server pushed back (429/503/refused): revert to best clean step and lock */
                        int safe_conns = best_conns;
                        if (safe_conns >= cur_target && safe_conns > 4) safe_conns = safe_conns / 2;
                        for (int i = safe_conns; i < high_water; i++) {
                            __atomic_store_n(&ctx->workers[i].retire, 1, __ATOMIC_RELEASE);
                        }
                        cur_target = safe_conns;
                        locked = 1;
                        __atomic_store_n(&ctx->target_conns, cur_target, __ATOMIC_RELAXED);
                        pthread_mutex_lock(&g_dl_mx);
                        s->target_conns = cur_target;
                        pthread_mutex_unlock(&g_dl_mx);
                        log_info("dl #%d auto-scale: server pushback (%d hits) -> locking at %d conns",
                                 s->id, cur_rl - win_rl, cur_target);
                        win_rl = cur_rl;
                        continue;
                    }
                    win_rl = cur_rl;

                    if (best_bps <= 1.0) {
                        /* First baseline window complete at 8 conns */
                        best_bps   = window_bps;
                        best_conns = cur_target;
                        if (step_idx + 1 < k_nsteps && cur_target < max_conns && rem_bytes >= (16ULL * 1024 * 1024)) {
                            step_idx++;
                            int next_target = k_steps[step_idx];
                            if (next_target > max_conns) next_target = max_conns;
                            int spawned = cur_target;
                            for (int i = cur_target; i < next_target; i++) {
                                if (spawn_seg_worker(ctx, i) == 0) {
                                    spawned = i + 1;
                                    if (i + 1 > high_water) high_water = i + 1;
                                } else {
                                    locked = 1;
                                    break;
                                }
                            }
                            cur_target = spawned;
                            __atomic_store_n(&ctx->target_conns, cur_target, __ATOMIC_RELAXED);
                            pthread_mutex_lock(&g_dl_mx);
                            s->target_conns = cur_target;
                            pthread_mutex_unlock(&g_dl_mx);
                            log_info("dl #%d auto-scale: baseline %.1f MB/s @ %d conns -> probing %d conns",
                                     s->id, best_bps / 1048576.0, best_conns, cur_target);
                        } else {
                            locked = 1;
                        }
                    } else if (window_bps >= best_bps * 1.06) {
                        /* Meaningful speedup (>= +6%): accept and try next step */
                        best_bps   = window_bps;
                        best_conns = cur_target;
                        if (step_idx + 1 < k_nsteps && cur_target < max_conns && rem_bytes >= (16ULL * 1024 * 1024)) {
                            step_idx++;
                            int next_target = k_steps[step_idx];
                            if (next_target > max_conns) next_target = max_conns;
                            int spawned = cur_target;
                            for (int i = cur_target; i < next_target; i++) {
                                if (spawn_seg_worker(ctx, i) == 0) {
                                    spawned = i + 1;
                                    if (i + 1 > high_water) high_water = i + 1;
                                } else {
                                    locked = 1;
                                    break;
                                }
                            }
                            cur_target = spawned;
                            __atomic_store_n(&ctx->target_conns, cur_target, __ATOMIC_RELAXED);
                            pthread_mutex_lock(&g_dl_mx);
                            s->target_conns = cur_target;
                            pthread_mutex_unlock(&g_dl_mx);
                            log_info("dl #%d auto-scale: gained %.1f MB/s @ %d conns -> probing %d conns",
                                     s->id, best_bps / 1048576.0, best_conns, cur_target);
                        } else {
                            locked = 1;
                            log_info("dl #%d auto-scale: locked at %d conns (%.1f MB/s)",
                                     s->id, best_conns, best_bps / 1048576.0);
                        }
                    } else {
                        /* Throughput plateaued (< +6% gain) or dropped: revert to optimal best_conns & lock */
                        for (int i = best_conns; i < high_water; i++) {
                            __atomic_store_n(&ctx->workers[i].retire, 1, __ATOMIC_RELEASE);
                        }
                        cur_target = best_conns;
                        locked = 1;
                        __atomic_store_n(&ctx->target_conns, cur_target, __ATOMIC_RELAXED);
                        pthread_mutex_lock(&g_dl_mx);
                        s->target_conns = cur_target;
                        pthread_mutex_unlock(&g_dl_mx);
                        log_info("dl #%d auto-scale: %.1f vs %.1f MB/s -> locking at optimal %d conns",
                                 s->id, window_bps / 1048576.0, best_bps / 1048576.0, best_conns);
                    }
                }

                for (int i = 0; i < high_water; i++) {
                    if (ctx->launched[i]) {
                        pthread_join(ctx->threads[i], NULL);
                        ctx->launched[i] = 0;
                    }
                }

                /* Safety sweep: if a retiring worker released a segment right as active workers exited */
                if (!ctx->abort_all && !s->pause_req && !s->cancel_req && g_running) {
                    int unfin = 0;
                    for (int i = 0; i < ctx->num_segs; i++) {
                        if (!ctx->segs[i].finished) {
                            ctx->segs[i].owner = -1;
                            unfin++;
                        }
                    }
                    if (unfin > 0) {
                        int clean_n = unfin < best_conns ? unfin : best_conns;
                        if (clean_n < 1) clean_n = 1;
                        for (int i = 0; i < clean_n; i++) spawn_seg_worker(ctx, i);
                        for (int i = 0; i < clean_n; i++) {
                            if (ctx->launched[i]) {
                                pthread_join(ctx->threads[i], NULL);
                                ctx->launched[i] = 0;
                            }
                        }
                    }
                }

                save_meta_file(s->meta_path, s->bytes_total, ctx->num_segs, ctx->segs);

                int all_done = 1;
                for (int i = 0; i < ctx->num_segs; i++) {
                    if (!ctx->segs[i].finished) { all_done = 0; break; }
                }
                if (!all_done && !s->pause_req && !s->cancel_req && g_running) {
                    dl_rc = -1;
                    str_copy(w->err, sizeof(w->err), ctx->err[0] ? ctx->err : "download incomplete");
                }
                close(ctx->fd);
            }
            if (ctx->share) curl_share_cleanup(ctx->share);
            pthread_mutex_destroy(&ctx->meta_mx);
            pthread_mutex_destroy(&ctx->dns_mx);
            pthread_mutex_destroy(&ctx->seg_mx);
            free(ctx);
        }
    } else {
        struct stat pst;
        uint64_t resume_from = 0;
        int open_flags = O_WRONLY | O_CREAT | O_TRUNC;
        if (probe_ok && w->probe.accept_ranges && stat(s->part_path, &pst) == 0 && pst.st_size > 0 &&
            (s->bytes_total == 0 || (uint64_t)pst.st_size < s->bytes_total)) {
            resume_from = (uint64_t)pst.st_size;
            open_flags  = O_WRONLY | O_CREAT | O_APPEND;
        }
        int fd = open(s->part_path, open_flags, 0666);
        if (fd < 0) {
            snprintf(w->err, sizeof(w->err), "cannot open %s: %s", s->part_path, strerror(errno));
            dl_rc = -1;
        } else {
            single_ctx_t sc;
            memset(&sc, 0, sizeof(sc));
            sc.slot    = s;
            sc.fd      = fd;
            sc.written = resume_from;
            sc.wcap    = DL_SINGLE_BUF_SZ;
            sc.wbuf    = malloc(sc.wcap);

            pthread_mutex_lock(&g_dl_mx);
            s->active_conns = 1;
            s->target_conns = 1;
            s->auto_mode    = 0;
            s->num_segments = 1;
            s->bytes_done   = resume_from;
            pthread_mutex_unlock(&g_dl_mx);

            CURL *c = curl_easy_init();
            if (!c) {
                str_copy(w->err, sizeof(w->err), "curl_easy_init failed");
                dl_rc = -1;
            } else {
                const char *dl_url = (probe_ok && w->probe.final_url[0]) ? w->probe.final_url : s->direct_url;
                http_apply_common(c, dl_url, w->cfg.doh_url);
                http_enable_fast_tcp(c);
                if (resume_from > 0) curl_easy_setopt(c, CURLOPT_RESUME_FROM_LARGE, (curl_off_t)resume_from);
                curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, single_write_cb);
                curl_easy_setopt(c, CURLOPT_WRITEDATA, &sc);
                curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, single_xfer_cb);
                curl_easy_setopt(c, CURLOPT_XFERINFODATA, &sc);
                curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
                curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1024L);
                curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 30L);
                curl_easy_setopt(c, CURLOPT_BUFFERSIZE, 524288L);
                if (w->cfg.speed_limit_kbps > 0) {
                    curl_easy_setopt(c, CURLOPT_MAX_RECV_SPEED_LARGE,
                                     (curl_off_t)((int64_t)w->cfg.speed_limit_kbps * 1024LL));
                }

                CURLcode res = curl_easy_perform(c);
                long http_code = 0;
                curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &http_code);
                curl_easy_cleanup(c);

                if (sc.wlen > 0 && single_flush(&sc) != 0) {
                    dl_rc = -1;
                    str_copy(w->err, sizeof(w->err), sc.err);
                } else if (!s->pause_req && !s->cancel_req && g_running) {
                    if (res != CURLE_OK || http_code < 200 || http_code >= 300) {
                        dl_rc = -1;
                        if (sc.err[0]) str_copy(w->err, sizeof(w->err), sc.err);
                        else snprintf(w->err, sizeof(w->err), "download failed (HTTP %ld, %s)",
                                      http_code, curl_easy_strerror(res));
                    }
                }
            }
            free(sc.wbuf);
            close(fd);
            pthread_mutex_lock(&g_dl_mx);
            s->active_conns = 0;
            pthread_mutex_unlock(&g_dl_mx);
        }
    }

    mon.done = 1;
    if (mon_started) pthread_join(mon_thr, NULL);

    if (s->pause_req || s->cancel_req || !g_running) goto handle_pause_or_cancel;

    if (dl_rc != 0) {
        fail_job(s, w->err, &w->cfg);
        goto finish_worker;
    }

    if (rename(s->part_path, s->final_path) != 0) {
        snprintf(w->err, sizeof(w->err), "failed to finalize file: %s", strerror(errno));
        fail_job(s, w->err, &w->cfg);
        goto finish_worker;
    }
    unlink(s->meta_path);

    int ext_id = 0;
    if (s->auto_extract && s->is_archive && !is_split_archive_secondary(s->filename)) {
        char ext_err[256] = {0};
        ext_id = extractor_enqueue(s->final_path, w->valid_dir, s->password,
                                   s->extract_subfolder, s->delete_after_extract,
                                   ext_err, sizeof(ext_err));
        if (ext_id < 0) {
            log_warn("dl #%d auto-extract enqueue failed: %s", s->id, ext_err);
            ext_id = 0;
        }
    }

    pthread_mutex_lock(&g_dl_mx);
    s->state          = DL_DONE;
    s->speed_bps      = 0;
    s->eta_sec        = 0;
    s->active_conns   = 0;
    s->extract_job_id = ext_id;
    s->finished_at    = now_sec();
    if (s->bytes_total == 0) s->bytes_total = s->bytes_done;
    str_copy(s->status_detail, sizeof(s->status_detail),
             ext_id > 0 ? "downloaded (extracting archive...)" : "completed");
    history_record_locked(s, ext_id > 0 ? 1 : 0);
    pthread_mutex_unlock(&g_dl_mx);

    log_info("dl #%d completed: %s (%llu bytes)%s",
             s->id, s->final_path, (unsigned long long)s->bytes_done,
             ext_id > 0 ? " [auto-extract queued]" : "");

    if (w->cfg.notify_ps5) {
        char body[256];
        snprintf(body, sizeof(body), "%s%s", s->filename, ext_id > 0 ? " — extracting..." : " saved to PS5");
        platform_notify("Download Complete", body);
    }
    goto finish_worker;

handle_pause_or_cancel:
    pthread_mutex_lock(&g_dl_mx);
    s->speed_bps    = 0;
    s->eta_sec      = 0;
    s->active_conns = 0;
    if (s->cancel_req) {
        s->state       = DL_CANCELLED;
        s->finished_at = now_sec();
        str_copy(s->status_detail, sizeof(s->status_detail), "cancelled");
        if (s->delete_partial_on_cancel) {
            if (s->part_path[0]) unlink(s->part_path);
            if (s->meta_path[0]) unlink(s->meta_path);
        }
    } else {
        s->state = DL_PAUSED;
        str_copy(s->status_detail, sizeof(s->status_detail), "paused");
    }
    pthread_mutex_unlock(&g_dl_mx);
    log_info("dl #%d %s", s->id, s->cancel_req ? "cancelled" : "paused");

finish_worker:
    free(w);
    pthread_mutex_lock(&g_dl_mx);
    s->worker_active = 0;
    g_active_cnt--;
    pthread_cond_broadcast(&g_dl_cv);
    pthread_mutex_unlock(&g_dl_mx);
    return NULL;
}

/* ---- Queue dispatcher ---- */

static void *dispatcher_thread(void *arg) {
    (void)arg;
    app_config_t *cfg = malloc(sizeof(*cfg));
    if (!cfg) return NULL;

    for (;;) {
        pthread_mutex_lock(&g_dl_mx);
        while (g_running) {
            pthread_mutex_unlock(&g_dl_mx);
            config_get(cfg);
            pthread_mutex_lock(&g_dl_mx);

            int started_any = 0;
            while (g_running && g_active_cnt < cfg->max_concurrent) {
                dl_slot_t *pick = NULL;
                for (int i = 0; i < DL_MAX_JOBS; i++) {
                    if (g_slots[i].in_use && !g_slots[i].worker_active && g_slots[i].state == DL_QUEUED) {
                        if (!pick || g_slots[i].id < pick->id) pick = &g_slots[i];
                    }
                }
                if (!pick) break;
                pick->worker_active = 1;
                pick->pause_req     = 0;
                pick->cancel_req    = 0;
                pick->state         = DL_RESOLVING;
                g_active_cnt++;
                if (thread_spawn_detached(job_worker_thread, pick) == 0) {
                    started_any = 1;
                } else {
                    pick->worker_active = 0;
                    pick->state         = DL_FAILED;
                    str_copy(pick->error, sizeof(pick->error), "thread creation failed");
                    g_active_cnt--;
                }
            }
            if (!started_any) {
                pthread_cond_wait(&g_dl_cv, &g_dl_mx);
            }
        }
        int running = g_running;
        pthread_mutex_unlock(&g_dl_mx);
        if (!running) break;
    }
    free(cfg);
    return NULL;
}

int downloader_init(const char *data_dir) {
    pthread_mutex_lock(&g_dl_mx);
    if (g_running) {
        pthread_mutex_unlock(&g_dl_mx);
        return 0;
    }
    memset(g_slots, 0, sizeof(g_slots));
    g_active_cnt = 0;
    g_running    = 1;
    if (data_dir && data_dir[0]) {
        snprintf(g_hist_path, sizeof(g_hist_path), "%s/history.json", data_dir);
        history_load_locked();
    } else {
        g_hist_path[0] = '\0';
    }
    pthread_mutex_unlock(&g_dl_mx);

    if (thread_spawn(&g_dispatcher, dispatcher_thread, NULL) != 0) {
        pthread_mutex_lock(&g_dl_mx);
        g_running = 0;
        pthread_mutex_unlock(&g_dl_mx);
        return -1;
    }
    return 0;
}

void downloader_shutdown(void) {
    pthread_mutex_lock(&g_dl_mx);
    if (!g_running) {
        pthread_mutex_unlock(&g_dl_mx);
        return;
    }
    g_running = 0;
    for (int i = 0; i < DL_MAX_JOBS; i++) {
        if (g_slots[i].in_use) g_slots[i].pause_req = 1;
    }
    pthread_cond_broadcast(&g_dl_cv);
    int wait_loops = 0;
    while (g_active_cnt > 0 && wait_loops++ < 100) {
        pthread_mutex_unlock(&g_dl_mx);
        usleep(50000);
        pthread_mutex_lock(&g_dl_mx);
    }
    pthread_mutex_unlock(&g_dl_mx);
    pthread_join(g_dispatcher, NULL);
}

static dl_slot_t *alloc_slot_locked(void) {
    for (int i = 0; i < DL_MAX_JOBS; i++) {
        if (!g_slots[i].in_use) return &g_slots[i];
    }
    dl_slot_t *oldest = NULL;
    for (int i = 0; i < DL_MAX_JOBS; i++) {
        if (!g_slots[i].worker_active &&
            (g_slots[i].state == DL_DONE || g_slots[i].state == DL_FAILED || g_slots[i].state == DL_CANCELLED)) {
            if (!oldest || g_slots[i].id < oldest->id) oldest = &g_slots[i];
        }
    }
    return oldest;
}

static void init_slot_opts(dl_slot_t *s, const dl_add_opts_t *opts, const app_config_t *cfg) {
    const char *dest = (opts && opts->dest_dir[0]) ? opts->dest_dir : cfg->default_path;
    str_copy(s->dest_dir, sizeof(s->dest_dir), dest);
    s->auto_extract         = (opts && opts->auto_extract >= 0) ? opts->auto_extract : cfg->auto_extract;
    s->delete_after_extract = (opts && opts->delete_after_extract >= 0) ? opts->delete_after_extract : cfg->delete_after_extract;
    s->extract_subfolder    = (opts && opts->extract_subfolder >= 0) ? opts->extract_subfolder : cfg->extract_subfolder;
    s->bypass_rd            = (opts && opts->bypass_rd) ? 1 : 0;
    if (opts && opts->connections >= 0) {
        s->req_connections = opts->connections > DL_MAX_CONNS ? DL_MAX_CONNS : opts->connections;
    } else {
        s->req_connections = -1; /* follow global config (re-read on resume!) */
    }
    if (opts && opts->filename[0]) sanitize_filename(opts->filename, s->filename, sizeof(s->filename));
    if (opts && opts->password[0]) str_copy(s->password, sizeof(s->password), opts->password);
}

int downloader_add_url(const char *url, const dl_add_opts_t *opts, char *err, size_t err_cap) {
    if (!url) { str_copy(err, err_cap, "missing URL"); return -1; }
    char *clean = malloc(2048);
    if (!clean) { str_copy(err, err_cap, "out of memory"); return -1; }
    str_copy(clean, 2048, url);
    str_trim(clean);
    if (rd_classify_url(clean) == RD_LINK_INVALID) {
        free(clean);
        str_copy(err, err_cap, "invalid link (expected http://, https://, or magnet:?)");
        return -1;
    }

    app_config_t *cfg = config_dup();
    if (!cfg) { free(clean); str_copy(err, err_cap, "out of memory"); return -1; }
    const char *dest = (opts && opts->dest_dir[0]) ? opts->dest_dir : cfg->default_path;
    char validated[STORAGE_PATH_MAX];
    if (storage_resolve_target(dest, validated, sizeof(validated)) != 0) {
        free(cfg);
        free(clean);
        str_copy(err, err_cap, "selected Sony disk path is outside allowed mounted storage");
        return -1;
    }

    pthread_mutex_lock(&g_dl_mx);
    dl_slot_t *s = alloc_slot_locked();
    if (!s) {
        pthread_mutex_unlock(&g_dl_mx);
        free(cfg);
        free(clean);
        str_copy(err, err_cap, "download queue is full (128 active items)");
        return -1;
    }
    memset(s, 0, sizeof(*s));
    s->in_use     = 1;
    s->id         = g_next_id++;
    s->state      = DL_QUEUED;
    s->created_at = now_sec();
    str_copy(s->input_url, sizeof(s->input_url), clean);
    str_copy(s->status_detail, sizeof(s->status_detail), "queued");
    init_slot_opts(s, opts, cfg);
    str_copy(s->dest_dir, sizeof(s->dest_dir), validated);
    int id = s->id;
    pthread_cond_broadcast(&g_dl_cv);
    pthread_mutex_unlock(&g_dl_mx);

    free(cfg);
    free(clean);
    log_info("dl #%d queued -> %s", id, validated);
    return id;
}

int downloader_add_batch(const char *multiline_urls, const dl_add_opts_t *opts,
                         int *out_ids, int max_ids, char *err, size_t err_cap) {
    if (!multiline_urls || !multiline_urls[0]) {
        str_copy(err, err_cap, "no links provided");
        return -1;
    }
    char *line = malloc(2048);
    if (!line) { str_copy(err, err_cap, "out of memory"); return -1; }
    int added = 0;
    const char *p = multiline_urls;
    char last_err[256] = "no valid links found";
    while (*p) {
        const char *nl = strpbrk(p, "\r\n");
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (len > 0 && len < 2048) {
            memcpy(line, p, len);
            line[len] = '\0';
            str_trim(line);
            if (line[0] && line[0] != '#') {
                int id = downloader_add_url(line, opts, last_err, sizeof(last_err));
                if (id > 0) {
                    if (out_ids && added < max_ids) out_ids[added] = id;
                    added++;
                }
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    free(line);
    if (added == 0) {
        str_copy(err, err_cap, last_err);
        return -1;
    }
    return added;
}

int downloader_add_existing_torrent(const char *rd_torrent_id, const char *display_name,
                                    const dl_add_opts_t *opts, char *err, size_t err_cap) {
    if (!rd_torrent_id || !rd_torrent_id[0]) {
        str_copy(err, err_cap, "missing Real-Debrid torrent ID");
        return -1;
    }
    app_config_t *cfg = config_dup();
    if (!cfg) { str_copy(err, err_cap, "out of memory"); return -1; }
    const char *dest = (opts && opts->dest_dir[0]) ? opts->dest_dir : cfg->default_path;
    char validated[STORAGE_PATH_MAX];
    if (storage_resolve_target(dest, validated, sizeof(validated)) != 0) {
        free(cfg);
        str_copy(err, err_cap, "selected Sony disk path is outside allowed storage");
        return -1;
    }

    pthread_mutex_lock(&g_dl_mx);
    dl_slot_t *s = alloc_slot_locked();
    if (!s) {
        pthread_mutex_unlock(&g_dl_mx);
        free(cfg);
        str_copy(err, err_cap, "download queue is full");
        return -1;
    }
    memset(s, 0, sizeof(*s));
    s->in_use     = 1;
    s->id         = g_next_id++;
    s->state      = DL_QUEUED;
    s->created_at = now_sec();
    str_copy(s->rd_torrent_id, sizeof(s->rd_torrent_id), rd_torrent_id);
    snprintf(s->input_url, sizeof(s->input_url), "rd-torrent://%s", rd_torrent_id);
    if (display_name && display_name[0]) sanitize_filename(display_name, s->filename, sizeof(s->filename));
    str_copy(s->host, sizeof(s->host), "real-debrid.com");
    str_copy(s->status_detail, sizeof(s->status_detail), "waiting for Real-Debrid cloud");
    init_slot_opts(s, opts, cfg);
    str_copy(s->dest_dir, sizeof(s->dest_dir), validated);
    int id = s->id;
    pthread_cond_broadcast(&g_dl_cv);
    pthread_mutex_unlock(&g_dl_mx);

    free(cfg);
    log_info("dl #%d queued existing RD torrent %s -> %s", id, rd_torrent_id, validated);
    return id;
}

int downloader_add_torrent_file(const void *torrent_bytes, size_t torrent_len,
                                const char *display_name, const dl_add_opts_t *opts,
                                char *err, size_t err_cap) {
    app_config_t *cfg = config_dup();
    if (!cfg) { str_copy(err, err_cap, "out of memory"); return -1; }
    char tid[64];
    if (rd_add_torrent(cfg->rd_api_key, cfg->doh_url, torrent_bytes, torrent_len,
                       tid, sizeof(tid), err, err_cap) != 0) {
        free(cfg);
        return -1;
    }
    free(cfg);
    return downloader_add_existing_torrent(tid, display_name, opts, err, err_cap);
}

static dl_slot_t *find_slot_locked(int id) {
    for (int i = 0; i < DL_MAX_JOBS; i++) {
        if (g_slots[i].in_use && g_slots[i].id == id) return &g_slots[i];
    }
    return NULL;
}

int downloader_pause(int job_id) {
    pthread_mutex_lock(&g_dl_mx);
    dl_slot_t *s = find_slot_locked(job_id);
    if (!s) { pthread_mutex_unlock(&g_dl_mx); return -1; }
    s->pause_req = 1;
    if (s->state == DL_QUEUED) {
        s->state = DL_PAUSED;
        str_copy(s->status_detail, sizeof(s->status_detail), "paused");
    }
    pthread_mutex_unlock(&g_dl_mx);
    return 0;
}

int downloader_resume(int job_id) {
    pthread_mutex_lock(&g_dl_mx);
    dl_slot_t *s = find_slot_locked(job_id);
    if (!s) { pthread_mutex_unlock(&g_dl_mx); return -1; }
    if (s->state == DL_PAUSED || s->state == DL_FAILED || s->state == DL_CANCELLED) {
        s->pause_req  = 0;
        s->cancel_req = 0;
        s->state      = DL_QUEUED;
        s->error[0]   = '\0';
        str_copy(s->status_detail, sizeof(s->status_detail), "queued (resuming)");
        pthread_cond_broadcast(&g_dl_cv);
    }
    pthread_mutex_unlock(&g_dl_mx);
    return 0;
}

int downloader_cancel(int job_id, int delete_partial) {
    pthread_mutex_lock(&g_dl_mx);
    dl_slot_t *s = find_slot_locked(job_id);
    if (!s) { pthread_mutex_unlock(&g_dl_mx); return -1; }
    s->delete_partial_on_cancel = delete_partial ? 1 : 0;
    s->cancel_req = 1;
    if (!s->worker_active) {
        s->state       = DL_CANCELLED;
        s->finished_at = now_sec();
        str_copy(s->status_detail, sizeof(s->status_detail), "cancelled");
        if (delete_partial) {
            if (s->part_path[0]) unlink(s->part_path);
            if (s->meta_path[0]) unlink(s->meta_path);
        }
    }
    pthread_mutex_unlock(&g_dl_mx);
    return 0;
}

int downloader_retry(int job_id) {
    pthread_mutex_lock(&g_dl_mx);
    dl_slot_t *s = find_slot_locked(job_id);
    if (!s || s->worker_active) { pthread_mutex_unlock(&g_dl_mx); return -1; }
    s->direct_url[0] = '\0';
    s->pause_req     = 0;
    s->cancel_req    = 0;
    s->error[0]      = '\0';
    s->state         = DL_QUEUED;
    str_copy(s->status_detail, sizeof(s->status_detail), "retrying...");
    pthread_cond_broadcast(&g_dl_cv);
    pthread_mutex_unlock(&g_dl_mx);
    return 0;
}

int downloader_remove(int job_id) {
    pthread_mutex_lock(&g_dl_mx);
    dl_slot_t *s = find_slot_locked(job_id);
    if (!s || s->worker_active) { pthread_mutex_unlock(&g_dl_mx); return -1; }
    s->in_use = 0;
    pthread_mutex_unlock(&g_dl_mx);
    return 0;
}

int downloader_clear_finished(void) {
    pthread_mutex_lock(&g_dl_mx);
    for (int i = 0; i < DL_MAX_JOBS; i++) {
        if (g_slots[i].in_use && !g_slots[i].worker_active &&
            (g_slots[i].state == DL_DONE || g_slots[i].state == DL_FAILED || g_slots[i].state == DL_CANCELLED)) {
            g_slots[i].in_use = 0;
        }
    }
    pthread_mutex_unlock(&g_dl_mx);
    return 0;
}

int downloader_pause_all(void) {
    pthread_mutex_lock(&g_dl_mx);
    for (int i = 0; i < DL_MAX_JOBS; i++) {
        if (!g_slots[i].in_use) continue;
        if (g_slots[i].state == DL_QUEUED || g_slots[i].state == DL_RESOLVING || g_slots[i].state == DL_DOWNLOADING) {
            g_slots[i].pause_req = 1;
            if (g_slots[i].state == DL_QUEUED) {
                g_slots[i].state = DL_PAUSED;
                str_copy(g_slots[i].status_detail, sizeof(g_slots[i].status_detail), "paused");
            }
        }
    }
    pthread_mutex_unlock(&g_dl_mx);
    return 0;
}

int downloader_resume_all(void) {
    pthread_mutex_lock(&g_dl_mx);
    for (int i = 0; i < DL_MAX_JOBS; i++) {
        if (g_slots[i].in_use && g_slots[i].state == DL_PAUSED) {
            g_slots[i].pause_req = 0;
            g_slots[i].state     = DL_QUEUED;
            str_copy(g_slots[i].status_detail, sizeof(g_slots[i].status_detail), "queued");
        }
    }
    pthread_cond_broadcast(&g_dl_cv);
    pthread_mutex_unlock(&g_dl_mx);
    return 0;
}

int downloader_is_busy(void) {
    pthread_mutex_lock(&g_dl_mx);
    int busy = (g_active_cnt > 0);
    if (!busy) {
        for (int i = 0; i < DL_MAX_JOBS; i++) {
            if (g_slots[i].in_use && g_slots[i].state == DL_QUEUED) { busy = 1; break; }
        }
    }
    pthread_mutex_unlock(&g_dl_mx);
    return busy;
}

static void fill_snapshot(const dl_slot_t *s, dl_job_snapshot_t *out) {
    memset(out, 0, sizeof(*out));
    out->id                   = s->id;
    out->state                = s->state;
    out->bytes_done           = s->bytes_done;
    out->bytes_total          = s->bytes_total;
    out->speed_bps            = s->speed_bps;
    out->eta_sec              = s->eta_sec;
    out->active_conns         = s->active_conns;
    out->target_conns         = s->target_conns;
    out->auto_mode            = s->auto_mode;
    out->num_segments         = s->num_segments;
    out->is_archive           = s->is_archive;
    out->auto_extract         = s->auto_extract;
    out->delete_after_extract = s->delete_after_extract;
    out->extract_subfolder    = s->extract_subfolder;
    out->extract_job_id       = s->extract_job_id;
    out->created_at           = s->created_at;
    out->started_at           = s->started_at;
    out->finished_at          = s->finished_at;
    str_copy(out->input_url,     sizeof(out->input_url),     s->input_url);
    str_copy(out->direct_url,    sizeof(out->direct_url),    s->direct_url);
    str_copy(out->host,          sizeof(out->host),          s->host);
    str_copy(out->filename,      sizeof(out->filename),      s->filename);
    str_copy(out->dest_dir,      sizeof(out->dest_dir),      s->dest_dir);
    str_copy(out->final_path,    sizeof(out->final_path),    s->final_path);
    str_copy(out->rd_torrent_id, sizeof(out->rd_torrent_id), s->rd_torrent_id);
    str_copy(out->status_detail, sizeof(out->status_detail), s->status_detail);
    str_copy(out->error,         sizeof(out->error),         s->error);
}

int downloader_get_job(int job_id, dl_job_snapshot_t *out) {
    pthread_mutex_lock(&g_dl_mx);
    dl_slot_t *s = find_slot_locked(job_id);
    if (!s) { pthread_mutex_unlock(&g_dl_mx); return -1; }
    fill_snapshot(s, out);
    pthread_mutex_unlock(&g_dl_mx);
    return 0;
}

int downloader_queue_json(char **out_json) {
    strbuf_t sb;
    sb_init(&sb);
    sb_append_char(&sb, '[');

    pthread_mutex_lock(&g_dl_mx);
    dl_slot_t *list[DL_MAX_JOBS];
    int n = 0;
    for (int i = 0; i < DL_MAX_JOBS; i++) {
        if (g_slots[i].in_use) list[n++] = &g_slots[i];
    }
    for (int i = 0; i < n; i++) {
        for (int j = i + 1; j < n; j++) {
            if (list[j]->id > list[i]->id) {
                dl_slot_t *tmp = list[i]; list[i] = list[j]; list[j] = tmp;
            }
        }
    }

    for (int i = 0; i < n; i++) {
        const dl_slot_t *s = list[i];
        if (i) sb_append_char(&sb, ',');
        sb_appendf(&sb, "{\"id\":%d,\"state\":\"%s\",\"filename\":", s->id, dl_state_str(s->state));
        sb_append_json_str(&sb, s->filename[0] ? s->filename : s->input_url);
        sb_append(&sb, ",\"host\":");
        sb_append_json_str(&sb, s->host);
        sb_append(&sb, ",\"dest_dir\":");
        sb_append_json_str(&sb, s->dest_dir);
        sb_append(&sb, ",\"final_path\":");
        sb_append_json_str(&sb, s->final_path);
        sb_appendf(&sb, ",\"bytes_done\":%llu,\"bytes_total\":%llu,\"speed_bps\":%.0f,"
                        "\"eta_sec\":%d,\"active_conns\":%d,\"target_conns\":%d,\"auto_mode\":%s,\"num_segments\":%d,"
                        "\"is_archive\":%s,\"auto_extract\":%s,\"extract_job_id\":%d,"
                        "\"created_at\":%lld,\"finished_at\":%lld,\"status_detail\":",
                   (unsigned long long)s->bytes_done, (unsigned long long)s->bytes_total,
                   s->speed_bps, s->eta_sec, s->active_conns, s->target_conns,
                   s->auto_mode ? "true" : "false", s->num_segments,
                   s->is_archive ? "true" : "false", s->auto_extract ? "true" : "false",
                   s->extract_job_id, (long long)s->created_at, (long long)s->finished_at);
        sb_append_json_str(&sb, s->status_detail);
        sb_append(&sb, ",\"error\":");
        sb_append_json_str(&sb, s->error);
        sb_append_char(&sb, '}');
    }
    pthread_mutex_unlock(&g_dl_mx);

    sb_append_char(&sb, ']');
    *out_json = sb.data;
    return sb.data ? 0 : -1;
}

int downloader_history_json(char **out_json) {
    strbuf_t sb;
    sb_init(&sb);
    sb_append_char(&sb, '[');
    pthread_mutex_lock(&g_dl_mx);
    for (int i = 0; i < g_nhist; i++) {
        const dl_hist_t *h = &g_hist[i];
        if (i) sb_append_char(&sb, ',');
        sb_appendf(&sb, "{\"id\":%d,\"filename\":", h->id);
        sb_append_json_str(&sb, h->filename);
        sb_append(&sb, ",\"final_path\":");
        sb_append_json_str(&sb, h->final_path);
        sb_append(&sb, ",\"host\":");
        sb_append_json_str(&sb, h->host);
        sb_appendf(&sb, ",\"bytes_total\":%llu,\"finished_at\":%lld,\"duration_sec\":%lld,"
                        "\"extracted\":%s,\"state\":",
                   (unsigned long long)h->bytes_total, (long long)h->finished_at,
                   (long long)h->duration_sec, h->extracted ? "true" : "false");
        sb_append_json_str(&sb, h->state);
        sb_append_char(&sb, '}');
    }
    pthread_mutex_unlock(&g_dl_mx);
    sb_append_char(&sb, ']');
    *out_json = sb.data;
    return sb.data ? 0 : -1;
}

int downloader_clear_history(void) {
    pthread_mutex_lock(&g_dl_mx);
    g_nhist = 0;
    history_save_locked();
    pthread_mutex_unlock(&g_dl_mx);
    return 0;
}
