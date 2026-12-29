#ifndef __PROSPERO__
#define _DEFAULT_SOURCE
#endif
#include "web.h"
#include "config.h"
#include "downloader.h"
#include "extractor.h"
#include "http_client.h"
#include "log.h"
#include "platform.h"
#include "realdebrid.h"
#include "storage.h"
#include "util.h"
#include "version.h"
#include "web_index.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#define WEB_HDR_MAX   8192
#define WEB_BODY_MAX  (4 * 1024 * 1024) /* allows .torrent uploads up to 4 MiB */

static volatile int g_web_running = 0;
static int          g_web_port    = APP_DEFAULT_PORT;
static int          g_listen_fd   = -1;
static char         g_data_dir[512];
static pthread_t    g_web_thr;

typedef struct {
    char   method[16];
    char   path[512];
    char   query[1024];
    int    has_csrf_hdr;
    size_t content_length;
    char  *body;
    size_t body_len;
} http_req_t;

static int send_all(int fd, const void *buf, size_t len) {
    const char *p = (const char *)buf;
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, p + off, len - off, 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

static void send_resp_ex(int fd, const char *status, const char *ctype,
                         const char *disposition, const void *body, size_t len) {
    char hdr[768];
    int n;
    if (disposition && disposition[0]) {
        n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 %s\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Disposition: %s\r\n"
                     "Content-Length: %zu\r\n"
                     "Cache-Control: no-store\r\n"
                     "X-Content-Type-Options: nosniff\r\n"
                     "Connection: close\r\n\r\n",
                     status, ctype, disposition, len);
    } else {
        n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 %s\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %zu\r\n"
                     "Cache-Control: no-store\r\n"
                     "X-Content-Type-Options: nosniff\r\n"
                     "Connection: close\r\n\r\n",
                     status, ctype, len);
    }
    if (n > 0) send_all(fd, hdr, (size_t)n);
    if (body && len > 0) send_all(fd, body, len);
}

static void send_resp(int fd, const char *status, const char *ctype, const void *body, size_t len) {
    send_resp_ex(fd, status, ctype, NULL, body, len);
}

static void send_json(int fd, const char *status, const char *json) {
    if (!json) json = "{}";
    send_resp(fd, status, "application/json; charset=utf-8", json, strlen(json));
}

static void send_err(int fd, const char *status, const char *msg) {
    strbuf_t sb;
    sb_init(&sb);
    sb_append(&sb, "{\"ok\":false,\"error\":");
    sb_append_json_str(&sb, msg ? msg : "unknown error");
    sb_append_char(&sb, '}');
    send_json(fd, status, sb.data ? sb.data : "{\"ok\":false}");
    sb_free(&sb);
}

static int query_param(const char *query, const char *key, char *out, size_t cap) {
    if (!query || !key || !out || cap == 0) return 0;
    out[0] = '\0';
    size_t klen = strlen(key);
    const char *p = query;
    while (*p) {
        const char *amp = strchr(p, '&');
        size_t len = amp ? (size_t)(amp - p) : strlen(p);
        if (len > klen && strncmp(p, key, klen) == 0 && p[klen] == '=') {
            char raw[1024];
            size_t vlen = len - klen - 1;
            if (vlen >= sizeof(raw)) vlen = sizeof(raw) - 1;
            memcpy(raw, p + klen + 1, vlen);
            raw[vlen] = '\0';
            url_decode(raw, out, cap);
            return 1;
        }
        if (!amp) break;
        p = amp + 1;
    }
    return 0;
}

static int read_request(int fd, http_req_t *req) {
    memset(req, 0, sizeof(*req));
    char *buf = malloc(WEB_HDR_MAX + 1);
    if (!buf) return -1;
    size_t got = 0;
    char *hdr_end = NULL;

    while (got < WEB_HDR_MAX) {
        ssize_t n = recv(fd, buf + got, WEB_HDR_MAX - got, 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            free(buf);
            return -1;
        }
        got += (size_t)n;
        buf[got] = '\0';
        hdr_end = strstr(buf, "\r\n\r\n");
        if (hdr_end) break;
    }
    if (!hdr_end) { free(buf); return -1; }

    size_t hdr_len = (size_t)(hdr_end - buf) + 4;
    *hdr_end = '\0';

    char *line_end = strstr(buf, "\r\n");
    if (line_end) *line_end = '\0';
    char *target = malloc(1536);
    if (!target) { free(buf); return -1; }
    target[0] = '\0';
    if (sscanf(buf, "%15s %1535s", req->method, target) != 2) {
        free(target);
        free(buf);
        return -1;
    }
    char *q = strchr(target, '?');
    if (q) {
        *q = '\0';
        str_copy(req->query, sizeof(req->query), q + 1);
    }
    str_copy(req->path, sizeof(req->path), target);
    free(target);

    if (line_end) {
        char *h = line_end + 2;
        while (*h) {
            char *next = strstr(h, "\r\n");
            if (next) *next = '\0';
            if (strncasecmp(h, "Content-Length:", 15) == 0) {
                long long cl = strtoll(h + 15, NULL, 10);
                if (cl > 0) req->content_length = (size_t)cl;
            } else if (strncasecmp(h, APP_WEB_HEADER_MARK ":", strlen(APP_WEB_HEADER_MARK) + 1) == 0) {
                req->has_csrf_hdr = 1;
            }
            if (!next) break;
            h = next + 2;
        }
    }

    if (req->content_length > WEB_BODY_MAX) {
        free(buf);
        return -2;
    }

    if (req->content_length > 0) {
        req->body = malloc(req->content_length + 1);
        if (!req->body) { free(buf); return -1; }
        size_t already = got > hdr_len ? (got - hdr_len) : 0;
        if (already > req->content_length) already = req->content_length;
        if (already > 0) memcpy(req->body, buf + hdr_len, already);
        size_t have = already;
        while (have < req->content_length) {
            ssize_t n = recv(fd, req->body + have, req->content_length - have, 0);
            if (n <= 0) {
                if (n < 0 && errno == EINTR) continue;
                free(req->body);
                req->body = NULL;
                free(buf);
                return -1;
            }
            have += (size_t)n;
        }
        req->body[have] = '\0';
        req->body_len   = have;
    } else {
        req->body = strdup("");
        req->body_len = 0;
    }

    free(buf);
    return 0;
}

/* ---- Route handlers (all large structs heap-allocated for PS5 stack safety) ---- */

static void append_drives_json(strbuf_t *sb) {
    storage_drive_t *drives = calloc(STORAGE_MAX_DRIVES, sizeof(*drives));
    if (!drives) { sb_append(sb, "[]"); return; }
    int n = storage_list_drives(drives, STORAGE_MAX_DRIVES);
    sb_append_char(sb, '[');
    for (int i = 0; i < n; i++) {
        if (i) sb_append_char(sb, ',');
        sb_append(sb, "{\"path\":");
        sb_append_json_str(sb, drives[i].path);
        sb_append(sb, ",\"label\":");
        sb_append_json_str(sb, drives[i].label);
        sb_append(sb, ",\"kind\":");
        sb_append_json_str(sb, drives[i].kind);
        sb_appendf(sb, ",\"free_bytes\":%llu,\"total_bytes\":%llu,\"writable\":%s}",
                   (unsigned long long)drives[i].free_bytes,
                   (unsigned long long)drives[i].total_bytes,
                   drives[i].writable ? "true" : "false");
    }
    sb_append_char(sb, ']');
    free(drives);
}

static void handle_status(int fd) {
    platform_info_t pi;
    platform_get_info(&pi);
    app_config_t *cfg = config_dup();
    if (!cfg) { send_err(fd, "500 Internal Server Error", "out of memory"); return; }

    char *cfg_json = NULL, *q_json = NULL, *e_json = NULL;
    config_to_json(cfg, 1, &cfg_json);
    free(cfg);
    downloader_queue_json(&q_json);
    extractor_jobs_json(&e_json);

    strbuf_t sb;
    sb_init(&sb);
    sb_append(&sb, "{\"ok\":true,\"app\":{\"name\":");
    sb_append_json_str(&sb, APP_NAME);
    sb_append(&sb, ",\"version\":");
    sb_append_json_str(&sb, APP_VERSION);
    sb_append(&sb, ",\"min_fw\":");
    sb_append_json_str(&sb, APP_MIN_FW_STR);
    sb_append(&sb, ",\"repo\":");
    sb_append_json_str(&sb, APP_GITHUB_REPO);
    sb_appendf(&sb, ",\"port\":%d},\"system\":{\"platform\":", g_web_port);
    sb_append_json_str(&sb, pi.platform);
    sb_append(&sb, ",\"model\":");
    sb_append_json_str(&sb, pi.model);
    sb_append(&sb, ",\"firmware\":");
    sb_append_json_str(&sb, pi.firmware);
    sb_appendf(&sb, ",\"fw_supported\":%s,\"lan_ip\":", pi.fw_supported ? "true" : "false");
    sb_append_json_str(&sb, pi.lan_ip);
    sb_appendf(&sb, ",\"uptime_sec\":%lld},\"config\":%s,\"drives\":",
               (long long)pi.uptime_sec, cfg_json ? cfg_json : "{}");
    append_drives_json(&sb);
    sb_appendf(&sb, ",\"downloads\":%s,\"extractions\":%s}",
               q_json ? q_json : "[]", e_json ? e_json : "[]");

    send_json(fd, "200 OK", sb.data);
    sb_free(&sb);
    free(cfg_json);
    free(q_json);
    free(e_json);
}

static void handle_rd_verify(int fd, const char *body) {
    app_config_t *cfg = config_dup();
    if (!cfg) { send_err(fd, "500 Internal Server Error", "out of memory"); return; }
    char key[256];
    str_copy(key, sizeof(key), cfg->rd_api_key);
    int save = 0;

    json_val_t *j = json_parse(body);
    if (j && j->type == JSON_OBJ) {
        const char *supplied = json_as_str(json_obj_get(j, "api_key"), NULL);
        if (supplied && supplied[0] && strcmp(supplied, "__KEEP__") != 0) {
            str_copy(key, sizeof(key), supplied);
            str_trim(key);
        }
        save = json_as_bool(json_obj_get(j, "save"), 0);
    }
    json_free(j);

    rd_user_t u;
    char err[256] = {0};
    if (rd_get_user(key, cfg->doh_url, &u, err, sizeof(err)) != 0) {
        free(cfg);
        send_err(fd, "400 Bad Request", err);
        return;
    }
    if (save && key[0]) {
        str_copy(cfg->rd_api_key, sizeof(cfg->rd_api_key), key);
        config_set(cfg);
        log_info("rd: verified and saved API key for user '%s' (%s)", u.username, u.type);
    }
    free(cfg);

    strbuf_t sb;
    sb_init(&sb);
    sb_appendf(&sb, "{\"ok\":true,\"user\":{\"id\":%lld,\"username\":", (long long)u.id);
    sb_append_json_str(&sb, u.username);
    sb_append(&sb, ",\"email\":");
    sb_append_json_str(&sb, u.email);
    sb_append(&sb, ",\"type\":");
    sb_append_json_str(&sb, u.type);
    sb_appendf(&sb, ",\"premium_sec\":%lld,\"points\":%lld,\"expiration\":",
               (long long)u.premium_sec, (long long)u.points);
    sb_append_json_str(&sb, u.expiration);
    sb_append(&sb, "}}");
    send_json(fd, "200 OK", sb.data);
    sb_free(&sb);
}

static void handle_rd_downloads(int fd) {
    app_config_t *cfg = config_dup();
    if (!cfg) { send_err(fd, "500 Internal Server Error", "out of memory"); return; }
    rd_download_t *items = NULL;
    size_t count = 0;
    char err[256] = {0};
    int rc = rd_list_downloads(cfg->rd_api_key, cfg->doh_url, 50, &items, &count, err, sizeof(err));
    free(cfg);
    if (rc != 0) { send_err(fd, "400 Bad Request", err); return; }

    strbuf_t sb;
    sb_init(&sb);
    sb_append(&sb, "{\"ok\":true,\"items\":[");
    for (size_t i = 0; i < count; i++) {
        if (i) sb_append_char(&sb, ',');
        sb_append(&sb, "{\"id\":");
        sb_append_json_str(&sb, items[i].id);
        sb_append(&sb, ",\"filename\":");
        sb_append_json_str(&sb, items[i].filename);
        sb_appendf(&sb, ",\"filesize\":%llu,\"host\":", (unsigned long long)items[i].filesize);
        sb_append_json_str(&sb, items[i].host);
        sb_append(&sb, ",\"download\":");
        sb_append_json_str(&sb, items[i].download_url);
        sb_append(&sb, ",\"link\":");
        sb_append_json_str(&sb, items[i].original_link);
        sb_append(&sb, ",\"generated\":");
        sb_append_json_str(&sb, items[i].generated);
        sb_appendf(&sb, ",\"is_archive\":%s}", is_archive_filename(items[i].filename) ? "true" : "false");
    }
    sb_append(&sb, "]}");
    free(items);
    send_json(fd, "200 OK", sb.data);
    sb_free(&sb);
}

static void handle_rd_torrents(int fd) {
    app_config_t *cfg = config_dup();
    if (!cfg) { send_err(fd, "500 Internal Server Error", "out of memory"); return; }
    rd_torrent_t *items = NULL;
    size_t count = 0;
    char err[256] = {0};
    int rc = rd_list_torrents(cfg->rd_api_key, cfg->doh_url, 50, &items, &count, err, sizeof(err));
    free(cfg);
    if (rc != 0) { send_err(fd, "400 Bad Request", err); return; }

    strbuf_t sb;
    sb_init(&sb);
    sb_append(&sb, "{\"ok\":true,\"items\":[");
    for (size_t i = 0; i < count; i++) {
        if (i) sb_append_char(&sb, ',');
        sb_append(&sb, "{\"id\":");
        sb_append_json_str(&sb, items[i].id);
        sb_append(&sb, ",\"filename\":");
        sb_append_json_str(&sb, items[i].filename);
        sb_append(&sb, ",\"status\":");
        sb_append_json_str(&sb, items[i].status);
        sb_appendf(&sb, ",\"bytes\":%llu,\"progress\":%.1f,\"added\":",
                   (unsigned long long)items[i].bytes, items[i].progress);
        sb_append_json_str(&sb, items[i].added);
        sb_append(&sb, ",\"links\":[");
        for (int k = 0; k < items[i].num_links; k++) {
            if (k) sb_append_char(&sb, ',');
            sb_append_json_str(&sb, items[i].links[k]);
        }
        sb_append(&sb, "]}");
    }
    sb_append(&sb, "]}");
    free(items);
    send_json(fd, "200 OK", sb.data);
    sb_free(&sb);
}

static void parse_add_opts_json(const json_val_t *j, dl_add_opts_t *opts) {
    memset(opts, 0, sizeof(*opts));
    opts->auto_extract         = -1;
    opts->delete_after_extract = -1;
    opts->extract_subfolder    = -1;
    opts->connections          = -1;
    if (!j || j->type != JSON_OBJ) return;

    const json_val_t *v;
    if ((v = json_obj_get(j, "dest_dir")))             str_copy(opts->dest_dir, sizeof(opts->dest_dir), json_as_str(v, ""));
    if ((v = json_obj_get(j, "filename")))             str_copy(opts->filename, sizeof(opts->filename), json_as_str(v, ""));
    if ((v = json_obj_get(j, "password")))             str_copy(opts->password, sizeof(opts->password), json_as_str(v, ""));
    if ((v = json_obj_get(j, "auto_extract")))         opts->auto_extract = json_as_bool(v, 1);
    if ((v = json_obj_get(j, "delete_after_extract"))) opts->delete_after_extract = json_as_bool(v, 0);
    if ((v = json_obj_get(j, "extract_subfolder")))    opts->extract_subfolder = json_as_bool(v, 1);
    if ((v = json_obj_get(j, "bypass_rd")))            opts->bypass_rd = json_as_bool(v, 0);
    if ((v = json_obj_get(j, "connections")))          opts->connections = (int)json_as_i64(v, -1);
}

static void handle_downloads_add(int fd, const char *body) {
    json_val_t *j = json_parse(body);
    if (!j || j->type != JSON_OBJ) {
        json_free(j);
        send_err(fd, "400 Bad Request", "invalid JSON payload");
        return;
    }
    const char *links = json_as_str(json_obj_get(j, "links"), NULL);
    if (!links) links = json_as_str(json_obj_get(j, "url"), NULL);
    if (!links || !links[0]) {
        json_free(j);
        send_err(fd, "400 Bad Request", "missing 'links' field");
        return;
    }
    dl_add_opts_t *opts = calloc(1, sizeof(*opts));
    if (!opts) { json_free(j); send_err(fd, "500 Internal Server Error", "out of memory"); return; }
    parse_add_opts_json(j, opts);
    char *links_copy = strdup(links);
    json_free(j);
    if (!links_copy) { free(opts); send_err(fd, "500 Internal Server Error", "out of memory"); return; }

    int ids[64];
    char err[256] = {0};
    int count = downloader_add_batch(links_copy, opts, ids, 64, err, sizeof(err));
    free(links_copy);
    free(opts);
    if (count <= 0) {
        send_err(fd, "400 Bad Request", err);
        return;
    }
    strbuf_t sb;
    sb_init(&sb);
    sb_appendf(&sb, "{\"ok\":true,\"added\":%d,\"ids\":[", count);
    for (int i = 0; i < count && i < 64; i++) {
        if (i) sb_append_char(&sb, ',');
        sb_appendf(&sb, "%d", ids[i]);
    }
    sb_append(&sb, "]}");
    send_json(fd, "200 OK", sb.data);
    sb_free(&sb);
}

static void handle_downloads_torrent(int fd, const http_req_t *req) {
    if (!req->body || req->body_len == 0) {
        send_err(fd, "400 Bad Request", "empty .torrent upload");
        return;
    }
    dl_add_opts_t *opts = calloc(1, sizeof(*opts));
    if (!opts) { send_err(fd, "500 Internal Server Error", "out of memory"); return; }
    opts->auto_extract         = -1;
    opts->delete_after_extract = -1;
    opts->extract_subfolder    = -1;
    opts->connections          = -1;
    char val[512];
    if (query_param(req->query, "dest_dir", val, sizeof(val))) str_copy(opts->dest_dir, sizeof(opts->dest_dir), val);
    if (query_param(req->query, "auto_extract", val, sizeof(val))) opts->auto_extract = atoi(val) ? 1 : 0;
    if (query_param(req->query, "delete_after_extract", val, sizeof(val))) opts->delete_after_extract = atoi(val) ? 1 : 0;
    if (query_param(req->query, "extract_subfolder", val, sizeof(val))) opts->extract_subfolder = atoi(val) ? 1 : 0;
    char name[256] = "upload.torrent";
    if (query_param(req->query, "name", val, sizeof(val)) && val[0]) str_copy(name, sizeof(name), val);

    char err[256] = {0};
    int id = downloader_add_torrent_file(req->body, req->body_len, name, opts, err, sizeof(err));
    free(opts);
    if (id < 0) {
        send_err(fd, "400 Bad Request", err);
        return;
    }
    char resp[64];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"id\":%d}", id);
    send_json(fd, "200 OK", resp);
}

static void handle_downloads_action(int fd, const char *body) {
    json_val_t *j = json_parse(body);
    if (!j || j->type != JSON_OBJ) {
        json_free(j);
        send_err(fd, "400 Bad Request", "invalid JSON");
        return;
    }
    const char *act = json_as_str(json_obj_get(j, "action"), "");
    int id = (int)json_as_i64(json_obj_get(j, "id"), 0);
    int del_part = json_as_bool(json_obj_get(j, "delete_partial"), 1);

    int rc = -1;
    if (strcmp(act, "pause") == 0)               rc = downloader_pause(id);
    else if (strcmp(act, "resume") == 0)         rc = downloader_resume(id);
    else if (strcmp(act, "cancel") == 0)         rc = downloader_cancel(id, del_part);
    else if (strcmp(act, "retry") == 0)          rc = downloader_retry(id);
    else if (strcmp(act, "remove") == 0)         rc = downloader_remove(id);
    else if (strcmp(act, "pause_all") == 0)      rc = downloader_pause_all();
    else if (strcmp(act, "resume_all") == 0)     rc = downloader_resume_all();
    else if (strcmp(act, "clear_finished") == 0) rc = downloader_clear_finished();
    json_free(j);

    if (rc != 0) send_err(fd, "400 Bad Request", "action failed or job not found");
    else send_json(fd, "200 OK", "{\"ok\":true}");
}

static void handle_storage_list(int fd, const char *query) {
    char *path     = malloc(STORAGE_PATH_MAX);
    char *resolved = malloc(STORAGE_PATH_MAX);
    if (!path || !resolved) { free(path); free(resolved); send_err(fd, "500 Internal Server Error", "out of memory"); return; }

    if (!query_param(query, "path", path, STORAGE_PATH_MAX) || !path[0]) {
        str_copy(path, STORAGE_PATH_MAX, storage_default_root());
    }
    if (storage_resolve_existing(path, resolved, STORAGE_PATH_MAX) != 0) {
        free(path); free(resolved);
        send_err(fd, "404 Not Found", "directory does not exist or is outside Sony storage");
        return;
    }
    free(path);

    storage_entry_t *entries = NULL;
    size_t count = 0;
    if (storage_list_dir(resolved, &entries, &count) != 0) {
        free(resolved);
        send_err(fd, "500 Internal Server Error", "failed to read directory");
        return;
    }
    uint64_t free_b = 0, total_b = 0;
    storage_free_space(resolved, &free_b, &total_b);

    strbuf_t sb;
    sb_init(&sb);
    sb_append(&sb, "{\"ok\":true,\"path\":");
    sb_append_json_str(&sb, resolved);
    sb_appendf(&sb, ",\"free_bytes\":%llu,\"total_bytes\":%llu,\"entries\":[",
               (unsigned long long)free_b, (unsigned long long)total_b);
    for (size_t i = 0; i < count; i++) {
        if (i) sb_append_char(&sb, ',');
        sb_append(&sb, "{\"name\":");
        sb_append_json_str(&sb, entries[i].name);
        sb_append(&sb, ",\"path\":");
        sb_append_json_str(&sb, entries[i].path);
        sb_appendf(&sb, ",\"is_dir\":%s,\"is_archive\":%s,\"is_pkg\":%s,\"size\":%llu,\"mtime\":%lld}",
                   entries[i].is_dir ? "true" : "false",
                   entries[i].is_archive ? "true" : "false",
                   entries[i].is_pkg ? "true" : "false",
                   (unsigned long long)entries[i].size,
                   (long long)entries[i].mtime);
    }
    sb_append(&sb, "]}");
    free(entries);
    free(resolved);
    send_json(fd, "200 OK", sb.data);
    sb_free(&sb);
}

static void handle_storage_read(int fd, const char *query) {
    char *path     = malloc(STORAGE_PATH_MAX);
    char *resolved = malloc(STORAGE_PATH_MAX);
    if (!path || !resolved) { free(path); free(resolved); send_err(fd, "500 Internal Server Error", "out of memory"); return; }

    if (!query_param(query, "path", path, STORAGE_PATH_MAX) || !path[0] ||
        storage_resolve_existing(path, resolved, STORAGE_PATH_MAX) != 0) {
        free(path); free(resolved);
        send_err(fd, "404 Not Found", "file not found or outside Sony storage");
        return;
    }
    free(path);

    char dl_flag[16] = {0};
    int download = (query_param(query, "download", dl_flag, sizeof(dl_flag)) && strcmp(dl_flag, "1") == 0);

    struct stat st;
    if (stat(resolved, &st) != 0 || S_ISDIR(st.st_mode)) {
        free(resolved);
        send_err(fd, "400 Bad Request", "target is a directory or unreadable");
        return;
    }

    const char *base = strrchr(resolved, '/');
    base = base ? base + 1 : resolved;
    int sensitive = (strstr(resolved, "ps5-rd-downloader") != NULL ||
                     str_iends_with(base, ".log") ||
                     str_ieq(base, "config.json"));

    if (!download) {
        /* Inline text viewer: cap at 512 KiB (tail for large log files), mask secrets */
        const size_t max_view = 512 * 1024;
        FILE *f = fopen(resolved, "rb");
        if (!f) { free(resolved); send_err(fd, "500 Internal Server Error", "could not open file"); return; }
        size_t fsz = (size_t)st.st_size;
        if (fsz > max_view) {
            fseeko(f, (off_t)(fsz - max_view), SEEK_SET);
            fsz = max_view;
        }
        char *buf = malloc(fsz + 1);
        if (!buf) { fclose(f); free(resolved); send_err(fd, "500 Internal Server Error", "out of memory"); return; }
        size_t rd = fsz > 0 ? fread(buf, 1, fsz, f) : 0;
        buf[rd] = '\0';
        fclose(f);
        free(resolved);

        if (sensitive) {
            char *masked = malloc(rd + 4096);
            if (masked) {
                size_t mlen = mask_secrets(buf, masked, rd + 4096);
                send_resp(fd, "200 OK", "text/plain; charset=utf-8", masked, mlen);
                free(masked);
                free(buf);
                return;
            }
        }
        send_resp(fd, "200 OK", "text/plain; charset=utf-8", buf, rd);
        free(buf);
        return;
    }

    /* File download mode */
    if (sensitive) {
        /* Never expose raw unmasked config.json over LAN */
        char *buf = NULL;
        size_t len = 0;
        if (read_entire_file(resolved, &buf, &len, 4 * 1024 * 1024) != 0 || !buf) {
            free(resolved);
            send_err(fd, "500 Internal Server Error", "could not read file");
            return;
        }
        char *masked = malloc(len + 4096);
        char disp[320];
        snprintf(disp, sizeof(disp), "attachment; filename=\"%s\"", base);
        if (masked) {
            size_t mlen = mask_secrets(buf, masked, len + 4096);
            send_resp_ex(fd, "200 OK", "text/plain; charset=utf-8", disp, masked, mlen);
            free(masked);
        }
        free(buf);
        free(resolved);
        return;
    }

    FILE *f = fopen(resolved, "rb");
    if (!f) { free(resolved); send_err(fd, "500 Internal Server Error", "could not open file"); return; }
    char hdr[768];
    int hn = snprintf(hdr, sizeof(hdr),
                      "HTTP/1.1 200 OK\r\n"
                      "Content-Type: application/octet-stream\r\n"
                      "Content-Disposition: attachment; filename=\"%s\"\r\n"
                      "Content-Length: %llu\r\n"
                      "Cache-Control: no-store\r\n"
                      "Connection: close\r\n\r\n",
                      base, (unsigned long long)st.st_size);
    if (hn > 0 && send_all(fd, hdr, (size_t)hn) == 0) {
        char *chunk = malloc(65536);
        if (chunk) {
            size_t n;
            while ((n = fread(chunk, 1, 65536, f)) > 0) {
                if (send_all(fd, chunk, n) != 0) break;
            }
            free(chunk);
        }
    }
    fclose(f);
    free(resolved);
}

static void handle_extract_preview(int fd, const char *body) {
    json_val_t *j = json_parse(body);
    if (!j || j->type != JSON_OBJ) { json_free(j); send_err(fd, "400 Bad Request", "invalid JSON"); return; }
    const char *path = json_as_str(json_obj_get(j, "path"), "");
    const char *pass = json_as_str(json_obj_get(j, "password"), "");

    archive_entry_info_t *entries = NULL;
    size_t count = 0;
    uint64_t total = 0;
    char err[256] = {0};
    int rc = extractor_list_entries(path, pass, &entries, &count, &total, err, sizeof(err));
    json_free(j);
    if (rc != 0) { send_err(fd, "400 Bad Request", err); return; }

    strbuf_t sb;
    sb_init(&sb);
    sb_appendf(&sb, "{\"ok\":true,\"count\":%zu,\"total_bytes\":%llu,\"entries\":[",
               count, (unsigned long long)total);
    for (size_t i = 0; i < count && i < 500; i++) {
        if (i) sb_append_char(&sb, ',');
        sb_append(&sb, "{\"pathname\":");
        sb_append_json_str(&sb, entries[i].pathname);
        sb_appendf(&sb, ",\"size\":%llu,\"is_dir\":%s,\"encrypted\":%s}",
                   (unsigned long long)entries[i].size,
                   entries[i].is_dir ? "true" : "false",
                   entries[i].encrypted ? "true" : "false");
    }
    sb_append(&sb, "]}");
    free(entries);
    send_json(fd, "200 OK", sb.data);
    sb_free(&sb);
}

static void handle_extract_start(int fd, const char *body) {
    json_val_t *j = json_parse(body);
    if (!j || j->type != JSON_OBJ) { json_free(j); send_err(fd, "400 Bad Request", "invalid JSON"); return; }
    const char *src  = json_as_str(json_obj_get(j, "archive_path"), "");
    const char *dst  = json_as_str(json_obj_get(j, "dest_dir"), "");
    const char *pass = json_as_str(json_obj_get(j, "password"), "");
    app_config_t *cfg = config_dup();
    int def_sub = cfg ? cfg->extract_subfolder : 1;
    int def_del = cfg ? cfg->delete_after_extract : 0;
    free(cfg);
    int sub = json_as_bool(json_obj_get(j, "create_subfolder"), def_sub);
    int del = json_as_bool(json_obj_get(j, "delete_source"), def_del);

    char err[256] = {0};
    int id = extractor_enqueue(src, dst, pass, sub, del, err, sizeof(err));
    json_free(j);
    if (id < 0) { send_err(fd, "400 Bad Request", err); return; }
    char resp[64];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"id\":%d}", id);
    send_json(fd, "200 OK", resp);
}

static void handle_update_check(int fd) {
    app_config_t *cfg = config_dup();
    if (!cfg) { send_err(fd, "500 Internal Server Error", "out of memory"); return; }
    char url[256];
    snprintf(url, sizeof(url), "https://api.github.com/repos/%s/releases/latest", APP_GITHUB_REPO);
    http_resp_t resp;
    int rc = http_request("GET", url, NULL, NULL, NULL, 0, cfg->doh_url, 15, &resp);
    free(cfg);
    if (rc != 0) {
        send_err(fd, "502 Bad Gateway", resp.error);
        http_resp_free(&resp);
        return;
    }
    if (resp.status != 200) {
        http_resp_free(&resp);
        send_err(fd, "502 Bad Gateway", "no published GitHub release found yet");
        return;
    }
    json_val_t *j = json_parse(resp.body);
    http_resp_free(&resp);
    if (!j || j->type != JSON_OBJ) {
        json_free(j);
        send_err(fd, "502 Bad Gateway", "invalid GitHub API response");
        return;
    }
    const char *tag  = json_as_str(json_obj_get(j, "tag_name"), "");
    const char *html = json_as_str(json_obj_get(j, "html_url"), "");
    const char *ver  = (tag[0] == 'v' || tag[0] == 'V') ? tag + 1 : tag;
    int newer = (ver[0] && strcmp(ver, APP_VERSION) != 0);

    strbuf_t sb;
    sb_init(&sb);
    sb_append(&sb, "{\"ok\":true,\"current\":");
    sb_append_json_str(&sb, APP_VERSION);
    sb_append(&sb, ",\"latest\":");
    sb_append_json_str(&sb, ver);
    sb_appendf(&sb, ",\"update_available\":%s,\"url\":", newer ? "true" : "false");
    sb_append_json_str(&sb, html);
    sb_append_char(&sb, '}');
    json_free(j);
    send_json(fd, "200 OK", sb.data);
    sb_free(&sb);
}

static void sync_pldmgr_elf(const void *elf_data, size_t elf_len) {
#ifdef __PROSPERO__
    const char *dir = "/data/pldmgr/payloads/local/ps5-realdebrid-downloader";
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (str_iends_with(ent->d_name, ".elf")) {
            char dst[640];
            snprintf(dst, sizeof(dst), "%s/%s", dir, ent->d_name);
            if (write_file_atomic(dst, elf_data, elf_len) == 0) {
                log_info("update: updated Payload Manager binary %s", dst);
            }
        }
    }
    closedir(d);
#else
    (void)elf_data; (void)elf_len;
#endif
}

static void handle_update_install(int fd) {
    app_config_t *cfg = config_dup();
    if (!cfg) { send_err(fd, "500 Internal Server Error", "out of memory"); return; }

    char api_url[256];
    snprintf(api_url, sizeof(api_url), "https://api.github.com/repos/%s/releases/latest", APP_GITHUB_REPO);
    http_resp_t resp;
    if (http_request("GET", api_url, NULL, NULL, NULL, 0, cfg->doh_url, 20, &resp) != 0 || resp.status != 200) {
        free(cfg);
        send_err(fd, "502 Bad Gateway", resp.error[0] ? resp.error : "failed to fetch latest release");
        http_resp_free(&resp);
        return;
    }

    json_val_t *j = json_parse(resp.body);
    http_resp_free(&resp);
    if (!j || j->type != JSON_OBJ) {
        json_free(j); free(cfg);
        send_err(fd, "502 Bad Gateway", "invalid GitHub release metadata");
        return;
    }

    char elf_url[1024] = {0}, sum_url[1024] = {0}, tag[64] = {0};
    str_copy(tag, sizeof(tag), json_as_str(json_obj_get(j, "tag_name"), ""));
    const json_val_t *assets = json_obj_get(j, "assets");
    size_t n = json_arr_len(assets);
    for (size_t i = 0; i < n; i++) {
        const json_val_t *a = json_arr_get(assets, i);
        const char *name = json_as_str(json_obj_get(a, "name"), "");
        const char *dl   = json_as_str(json_obj_get(a, "browser_download_url"), "");
        if (strcmp(name, "ps5-realdebrid-downloader.elf") == 0) str_copy(elf_url, sizeof(elf_url), dl);
        else if (strcmp(name, "SHA256SUMS.txt") == 0) str_copy(sum_url, sizeof(sum_url), dl);
    }
    json_free(j);

    if (!elf_url[0]) {
        free(cfg);
        send_err(fd, "502 Bad Gateway", "no ps5-realdebrid-downloader.elf asset in latest release");
        return;
    }

    log_info("update: downloading %s (%s)", tag, elf_url);
    http_resp_t elf_resp;
    if (http_request("GET", elf_url, NULL, NULL, NULL, 0, cfg->doh_url, 120, &elf_resp) != 0 ||
        elf_resp.status != 200 || elf_resp.body_len < 64 || memcmp(elf_resp.body, "\x7f" "ELF", 4) != 0) {
        free(cfg);
        send_err(fd, "502 Bad Gateway", "failed to download valid ELF binary");
        http_resp_free(&elf_resp);
        return;
    }

    char actual_sha[65];
    sha256_bytes(elf_resp.body, elf_resp.body_len, actual_sha);

    if (sum_url[0]) {
        http_resp_t sum_resp;
        if (http_request("GET", sum_url, NULL, NULL, NULL, 0, cfg->doh_url, 20, &sum_resp) == 0 &&
            sum_resp.status == 200 && sum_resp.body) {
            if (!strstr(sum_resp.body, actual_sha)) {
                log_err("update: SHA-256 mismatch (got %s)", actual_sha);
                http_resp_free(&sum_resp);
                http_resp_free(&elf_resp);
                free(cfg);
                send_err(fd, "502 Bad Gateway", "SHA-256 verification failed");
                return;
            }
            log_info("update: SHA-256 verified (%s)", actual_sha);
        }
        http_resp_free(&sum_resp);
    }
    free(cfg);

    char udir[640], upath[700];
    snprintf(udir, sizeof(udir), "%s/update", g_data_dir);
    mkdir_p(udir);
    snprintf(upath, sizeof(upath), "%s/ps5-realdebrid-downloader.elf", udir);
    if (write_file_atomic(upath, elf_resp.body, elf_resp.body_len) != 0) {
        http_resp_free(&elf_resp);
        send_err(fd, "500 Internal Server Error", "failed to save update ELF");
        return;
    }
    sync_pldmgr_elf(elf_resp.body, elf_resp.body_len);
    http_resp_free(&elf_resp);

    char err[256] = {0};
    if (platform_handover_elf(upath, err, sizeof(err)) != 0) {
        send_err(fd, "500 Internal Server Error", err);
        return;
    }

    strbuf_t sb;
    sb_init(&sb);
    sb_append(&sb, "{\"ok\":true,\"tag\":");
    sb_append_json_str(&sb, tag);
    sb_append(&sb, ",\"sha256\":");
    sb_append_json_str(&sb, actual_sha);
    sb_append_char(&sb, '}');
    send_json(fd, "200 OK", sb.data);
    sb_free(&sb);
}

static void send_torrent_info_json(int fd, const rd_torrent_t *t,
                                   const rd_torrent_file_t *files, size_t num_files) {
    strbuf_t sb;
    sb_init(&sb);
    sb_append(&sb, "{\"ok\":true,\"kind\":\"torrent\",\"id\":");
    sb_append_json_str(&sb, t->id);
    sb_append(&sb, ",\"filename\":");
    sb_append_json_str(&sb, t->filename);
    sb_append(&sb, ",\"status\":");
    sb_append_json_str(&sb, t->status);
    sb_appendf(&sb, ",\"bytes\":%llu,\"progress\":%.1f,\"files\":[",
               (unsigned long long)t->bytes, t->progress);
    for (size_t i = 0; i < num_files; i++) {
        if (i) sb_append_char(&sb, ',');
        sb_appendf(&sb, "{\"id\":%d,\"path\":", files[i].id);
        sb_append_json_str(&sb, files[i].path);
        sb_appendf(&sb, ",\"bytes\":%llu,\"selected\":%s}",
                   (unsigned long long)files[i].bytes, files[i].selected ? "true" : "false");
    }
    sb_append(&sb, "],\"links\":[");
    for (int i = 0; i < t->num_links; i++) {
        if (i) sb_append_char(&sb, ',');
        sb_append_json_str(&sb, t->links[i]);
    }
    sb_append(&sb, "]}");
    send_json(fd, "200 OK", sb.data);
    sb_free(&sb);
}

static int wait_torrent_files(const app_config_t *cfg, const char *tid,
                              rd_torrent_t *out, rd_torrent_file_t **out_files, size_t *out_nfiles,
                              char *err, size_t err_cap) {
    for (int i = 0; i < 16; i++) {
        if (*out_files) { free(*out_files); *out_files = NULL; *out_nfiles = 0; }
        if (rd_torrent_info_full(cfg->rd_api_key, cfg->doh_url, tid, out, out_files, out_nfiles, err, err_cap) != 0) {
            return -1;
        }
        if (*out_nfiles > 0 || strcmp(out->status, "magnet_conversion") != 0) {
            return 0;
        }
        usleep(500000);
    }
    return 0;
}

static void handle_rd_torrent_info(int fd, const char *query) {
    char tid[64] = {0};
    if (!query_param(query, "id", tid, sizeof(tid)) || !tid[0]) {
        send_err(fd, "400 Bad Request", "missing torrent id");
        return;
    }
    app_config_t *cfg = config_dup();
    rd_torrent_t *t   = calloc(1, sizeof(*t));
    if (!cfg || !t) { free(cfg); free(t); send_err(fd, "500 Internal Server Error", "out of memory"); return; }

    rd_torrent_file_t *files = NULL;
    size_t nfiles = 0;
    char err[256] = {0};
    int rc = rd_torrent_info_full(cfg->rd_api_key, cfg->doh_url, tid, t, &files, &nfiles, err, sizeof(err));
    free(cfg);
    if (rc != 0) {
        free(t); free(files);
        send_err(fd, "400 Bad Request", err);
        return;
    }
    send_torrent_info_json(fd, t, files, nfiles);
    free(t);
    free(files);
}

static void handle_rd_torrent_select(int fd, const char *body) {
    json_val_t *j = json_parse(body);
    if (!j || j->type != JSON_OBJ) {
        json_free(j);
        send_err(fd, "400 Bad Request", "invalid JSON");
        return;
    }
    const char *tid       = json_as_str(json_obj_get(j, "id"), "");
    const char *files_csv = json_as_str(json_obj_get(j, "files"), "all");
    const char *name      = json_as_str(json_obj_get(j, "filename"), "");
    int queue             = json_as_bool(json_obj_get(j, "queue"), 1);
    if (!tid[0]) {
        json_free(j);
        send_err(fd, "400 Bad Request", "missing torrent id");
        return;
    }

    app_config_t *cfg = config_dup();
    dl_add_opts_t *opts = calloc(1, sizeof(*opts));
    if (!cfg || !opts) { free(cfg); free(opts); json_free(j); send_err(fd, "500 Internal Server Error", "out of memory"); return; }
    parse_add_opts_json(j, opts);

    char tid_copy[64], name_copy[256];
    str_copy(tid_copy, sizeof(tid_copy), tid);
    str_copy(name_copy, sizeof(name_copy), name);
    char *csv_copy = strdup(files_csv && files_csv[0] ? files_csv : "all");
    json_free(j);
    if (!csv_copy) { free(cfg); free(opts); send_err(fd, "500 Internal Server Error", "out of memory"); return; }

    char err[256] = {0};
    int rc = rd_select_files(cfg->rd_api_key, cfg->doh_url, tid_copy, csv_copy, err, sizeof(err));
    free(csv_copy);
    free(cfg);
    if (rc != 0) {
        free(opts);
        send_err(fd, "400 Bad Request", err);
        return;
    }

    int dl_id = 0;
    if (queue) {
        dl_id = downloader_add_existing_torrent(tid_copy, name_copy, opts, err, sizeof(err));
        if (dl_id < 0) {
            free(opts);
            send_err(fd, "400 Bad Request", err);
            return;
        }
    }
    free(opts);

    char resp[96];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"dl_id\":%d}", dl_id);
    send_json(fd, "200 OK", resp);
}

static void handle_rd_torrent_preview_upload(int fd, const http_req_t *req) {
    if (!req->body || req->body_len == 0) {
        send_err(fd, "400 Bad Request", "empty .torrent upload");
        return;
    }
    app_config_t *cfg = config_dup();
    rd_torrent_t *t   = calloc(1, sizeof(*t));
    if (!cfg || !t) { free(cfg); free(t); send_err(fd, "500 Internal Server Error", "out of memory"); return; }

    char tid[64] = {0}, err[256] = {0};
    if (rd_add_torrent(cfg->rd_api_key, cfg->doh_url, req->body, req->body_len,
                       tid, sizeof(tid), err, sizeof(err)) != 0) {
        free(cfg); free(t);
        send_err(fd, "400 Bad Request", err);
        return;
    }

    rd_torrent_file_t *files = NULL;
    size_t nfiles = 0;
    if (wait_torrent_files(cfg, tid, t, &files, &nfiles, err, sizeof(err)) != 0) {
        free(cfg); free(t); free(files);
        send_err(fd, "400 Bad Request", err);
        return;
    }
    free(cfg);
    send_torrent_info_json(fd, t, files, nfiles);
    free(t);
    free(files);
}

static void handle_rd_peek(int fd, const char *body) {
    json_val_t *j = json_parse(body);
    const char *link_in = j ? json_as_str(json_obj_get(j, "link"), "") : "";
    const char *pass_in = j ? json_as_str(json_obj_get(j, "password"), "") : "";
    int bypass_rd       = j ? json_as_bool(json_obj_get(j, "bypass_rd"), 0) : 0;

    char *link = malloc(2048);
    char pass[128];
    if (!link) { json_free(j); send_err(fd, "500 Internal Server Error", "out of memory"); return; }
    str_copy(link, 2048, link_in);
    str_trim(link);
    str_copy(pass, sizeof(pass), pass_in);
    json_free(j);

    rd_link_kind_t kind = rd_classify_url(link);
    if (kind == RD_LINK_INVALID) {
        free(link);
        send_err(fd, "400 Bad Request", "invalid link (expected http://, https://, or magnet:?)");
        return;
    }

    app_config_t *cfg = config_dup();
    if (!cfg) { free(link); send_err(fd, "500 Internal Server Error", "out of memory"); return; }

    /* 1. Magnet link: add to Real-Debrid & return full torrent file tree for selective picking! */
    if (kind == RD_LINK_MAGNET) {
        rd_torrent_t *t = calloc(1, sizeof(*t));
        if (!t) { free(cfg); free(link); send_err(fd, "500 Internal Server Error", "out of memory"); return; }
        char tid[64] = {0}, err[256] = {0};
        if (rd_add_magnet(cfg->rd_api_key, cfg->doh_url, link, tid, sizeof(tid), err, sizeof(err)) != 0) {
            free(cfg); free(link); free(t);
            send_err(fd, "400 Bad Request", err);
            return;
        }
        rd_torrent_file_t *files = NULL;
        size_t nfiles = 0;
        if (wait_torrent_files(cfg, tid, t, &files, &nfiles, err, sizeof(err)) != 0) {
            free(cfg); free(link); free(t); free(files);
            send_err(fd, "400 Bad Request", err);
            return;
        }
        free(cfg); free(link);
        send_torrent_info_json(fd, t, files, nfiles);
        free(t); free(files);
        return;
    }

    /* 2. Direct CDN / RD link / Hoster link: resolve direct URL then peek remote archive via HTTP Range */
    rd_download_t *rd = calloc(1, sizeof(*rd));
    if (!rd) { free(cfg); free(link); send_err(fd, "500 Internal Server Error", "out of memory"); return; }
    char err[256] = {0};

    if (kind == RD_LINK_DIRECT_CDN || bypass_rd) {
        http_probe_t *pr = calloc(1, sizeof(*pr));
        if (!pr) { free(cfg); free(link); free(rd); send_err(fd, "500 Internal Server Error", "out of memory"); return; }
        int pok = (http_probe_url(link, cfg->doh_url, pr) == 0);
        str_copy(rd->download_url, sizeof(rd->download_url), (pok && pr->final_url[0]) ? pr->final_url : link);
        if (pok && pr->filename[0]) str_copy(rd->filename, sizeof(rd->filename), pr->filename);
        else url_extract_filename(rd->download_url, rd->filename, sizeof(rd->filename));
        rd->filesize = (pok && pr->content_length > 0) ? (uint64_t)pr->content_length : 0;
        str_copy(rd->host, sizeof(rd->host), kind == RD_LINK_DIRECT_CDN ? "real-debrid.com" : "direct");
        free(pr);
    } else {
        if (rd_unrestrict_link(cfg->rd_api_key, cfg->doh_url, link, pass, rd, err, sizeof(err)) != 0) {
            /* Try hoster folder expansion before failing */
            if (!strstr(err, "code 8") && !strstr(err, "code 9") && !strstr(err, "not configured")) {
                char **flinks = NULL;
                size_t fcnt = 0;
                char ferr[128] = {0};
                if (rd_unrestrict_folder(cfg->rd_api_key, cfg->doh_url, link, &flinks, &fcnt, ferr, sizeof(ferr)) == 0 && fcnt > 0) {
                    strbuf_t sb;
                    sb_init(&sb);
                    sb_appendf(&sb, "{\"ok\":true,\"kind\":\"folder\",\"count\":%zu,\"links\":[", fcnt);
                    for (size_t i = 0; i < fcnt; i++) {
                        if (i) sb_append_char(&sb, ',');
                        sb_append_json_str(&sb, flinks[i]);
                        free(flinks[i]);
                    }
                    free(flinks);
                    sb_append(&sb, "]}");
                    free(cfg); free(link); free(rd);
                    send_json(fd, "200 OK", sb.data);
                    sb_free(&sb);
                    return;
                }
                for (size_t i = 0; i < fcnt; i++) free(flinks[i]);
                free(flinks);
            }
            free(cfg); free(link); free(rd);
            send_err(fd, "400 Bad Request", err);
            return;
        }
    }
    free(link);

    int is_arc = is_archive_filename(rd->filename);
    archive_entry_info_t *entries = NULL;
    size_t ecount = 0;
    uint64_t etotal = 0;
    int partial = 0;
    char fmt[64] = {0};
    char peek_err[256] = {0};
    int peek_ok = 0;

    if (is_arc && rd->download_url[0]) {
        if (extractor_list_remote_url(rd->download_url, cfg->doh_url, pass,
                                      &entries, &ecount, &etotal, &partial,
                                      fmt, sizeof(fmt), peek_err, sizeof(peek_err)) == 0) {
            peek_ok = 1;
        }
    }
    free(cfg);

    strbuf_t sb;
    sb_init(&sb);
    sb_append(&sb, "{\"ok\":true,\"kind\":\"file\",\"filename\":");
    sb_append_json_str(&sb, rd->filename);
    sb_appendf(&sb, ",\"filesize\":%llu,\"host\":", (unsigned long long)rd->filesize);
    sb_append_json_str(&sb, rd->host);
    sb_append(&sb, ",\"download\":");
    sb_append_json_str(&sb, rd->download_url);
    sb_appendf(&sb, ",\"is_archive\":%s,\"peek_ok\":%s,\"partial\":%s,\"format\":",
               is_arc ? "true" : "false", peek_ok ? "true" : "false", partial ? "true" : "false");
    sb_append_json_str(&sb, fmt);
    sb_append(&sb, ",\"peek_error\":");
    sb_append_json_str(&sb, peek_err);
    sb_appendf(&sb, ",\"count\":%zu,\"total_bytes\":%llu,\"entries\":[",
               ecount, (unsigned long long)etotal);
    for (size_t i = 0; i < ecount && i < 500; i++) {
        if (i) sb_append_char(&sb, ',');
        sb_append(&sb, "{\"pathname\":");
        sb_append_json_str(&sb, entries[i].pathname);
        sb_appendf(&sb, ",\"size\":%llu,\"is_dir\":%s,\"encrypted\":%s}",
                   (unsigned long long)entries[i].size,
                   entries[i].is_dir ? "true" : "false",
                   entries[i].encrypted ? "true" : "false");
    }
    sb_append(&sb, "]}");
    free(entries);
    free(rd);
    send_json(fd, "200 OK", sb.data);
    sb_free(&sb);
}

static void handle_rd_unrestrict(int fd, const char *body) {
    json_val_t *j = json_parse(body);
    const char *link = j ? json_as_str(json_obj_get(j, "link"), "") : "";
    const char *pass = j ? json_as_str(json_obj_get(j, "password"), "") : "";
    app_config_t *cfg = config_dup();
    rd_download_t *rd = calloc(1, sizeof(*rd));
    if (!cfg || !rd) { free(cfg); free(rd); json_free(j); send_err(fd, "500 Internal Server Error", "out of memory"); return; }

    char err[256] = {0};
    int rc = rd_unrestrict_link(cfg->rd_api_key, cfg->doh_url, link, pass, rd, err, sizeof(err));
    free(cfg);
    json_free(j);
    if (rc != 0) {
        free(rd);
        send_err(fd, "400 Bad Request", err);
        return;
    }
    strbuf_t sb;
    sb_init(&sb);
    sb_append(&sb, "{\"ok\":true,\"filename\":");
    sb_append_json_str(&sb, rd->filename);
    sb_appendf(&sb, ",\"filesize\":%llu,\"host\":", (unsigned long long)rd->filesize);
    sb_append_json_str(&sb, rd->host);
    sb_append(&sb, ",\"download\":");
    sb_append_json_str(&sb, rd->download_url);
    sb_appendf(&sb, ",\"is_archive\":%s}", is_archive_filename(rd->filename) ? "true" : "false");
    free(rd);
    send_json(fd, "200 OK", sb.data);
    sb_free(&sb);
}

static void dispatch_request(int fd, const http_req_t *req) {
    int is_get  = (strcmp(req->method, "GET") == 0);
    int is_post = (strcmp(req->method, "POST") == 0);

    if (is_post && !req->has_csrf_hdr) {
        send_err(fd, "403 Forbidden", "missing X-RD-PS5 header");
        return;
    }

    if (is_get && (strcmp(req->path, "/") == 0 || strcmp(req->path, "/index.html") == 0)) {
        send_resp(fd, "200 OK", "text/html; charset=utf-8", g_web_index, g_web_index_len);
        return;
    }
    if (is_get && strcmp(req->path, "/api/status") == 0) {
        handle_status(fd);
        return;
    }
    if (is_get && strcmp(req->path, "/api/config") == 0) {
        app_config_t *cfg = config_dup();
        if (!cfg) { send_err(fd, "500 Internal Server Error", "out of memory"); return; }
        char *j = NULL;
        config_to_json(cfg, 1, &j);
        free(cfg);
        send_json(fd, "200 OK", j ? j : "{}");
        free(j);
        return;
    }
    if (is_post && strcmp(req->path, "/api/config") == 0) {
        char err[256] = {0};
        if (config_update_from_json(req->body, err, sizeof(err)) != 0) {
            send_err(fd, "400 Bad Request", err);
            return;
        }
        send_json(fd, "200 OK", "{\"ok\":true}");
        return;
    }
    if (is_post && strcmp(req->path, "/api/rd/verify") == 0) {
        handle_rd_verify(fd, req->body);
        return;
    }
    if (is_get && strcmp(req->path, "/api/rd/downloads") == 0) {
        handle_rd_downloads(fd);
        return;
    }
    if (is_post && strcmp(req->path, "/api/rd/downloads/delete") == 0) {
        json_val_t *j = json_parse(req->body);
        const char *id = j ? json_as_str(json_obj_get(j, "id"), "") : "";
        app_config_t *cfg = config_dup();
        char err[256] = {0};
        int rc = (cfg && id[0]) ? rd_delete_download(cfg->rd_api_key, cfg->doh_url, id, err, sizeof(err)) : -1;
        free(cfg);
        json_free(j);
        if (rc != 0) send_err(fd, "400 Bad Request", err[0] ? err : "missing id");
        else send_json(fd, "200 OK", "{\"ok\":true}");
        return;
    }
    if (is_get && strcmp(req->path, "/api/rd/torrents") == 0) {
        handle_rd_torrents(fd);
        return;
    }
    if (is_get && strcmp(req->path, "/api/rd/torrents/info") == 0) {
        handle_rd_torrent_info(fd, req->query);
        return;
    }
    if (is_post && strcmp(req->path, "/api/rd/torrents/select") == 0) {
        handle_rd_torrent_select(fd, req->body);
        return;
    }
    if (is_post && strcmp(req->path, "/api/rd/torrents/preview_upload") == 0) {
        handle_rd_torrent_preview_upload(fd, req);
        return;
    }
    if (is_post && strcmp(req->path, "/api/rd/torrents/delete") == 0) {
        json_val_t *j = json_parse(req->body);
        const char *id = j ? json_as_str(json_obj_get(j, "id"), "") : "";
        app_config_t *cfg = config_dup();
        char err[256] = {0};
        int rc = (cfg && id[0]) ? rd_delete_torrent(cfg->rd_api_key, cfg->doh_url, id, err, sizeof(err)) : -1;
        free(cfg);
        json_free(j);
        if (rc != 0) send_err(fd, "400 Bad Request", err[0] ? err : "missing id");
        else send_json(fd, "200 OK", "{\"ok\":true}");
        return;
    }
    if (is_post && strcmp(req->path, "/api/rd/peek") == 0) {
        handle_rd_peek(fd, req->body);
        return;
    }
    if (is_post && strcmp(req->path, "/api/rd/unrestrict") == 0) {
        handle_rd_unrestrict(fd, req->body);
        return;
    }
    if (is_post && strcmp(req->path, "/api/downloads/add") == 0) {
        handle_downloads_add(fd, req->body);
        return;
    }
    if (is_post && strcmp(req->path, "/api/downloads/torrent") == 0) {
        handle_downloads_torrent(fd, req);
        return;
    }
    if (is_post && strcmp(req->path, "/api/downloads/action") == 0) {
        handle_downloads_action(fd, req->body);
        return;
    }
    if (is_get && strcmp(req->path, "/api/history") == 0) {
        char *h = NULL;
        downloader_history_json(&h);
        strbuf_t sb;
        sb_init(&sb);
        sb_appendf(&sb, "{\"ok\":true,\"items\":%s}", h ? h : "[]");
        send_json(fd, "200 OK", sb.data);
        sb_free(&sb);
        free(h);
        return;
    }
    if (is_post && strcmp(req->path, "/api/history/clear") == 0) {
        downloader_clear_history();
        send_json(fd, "200 OK", "{\"ok\":true}");
        return;
    }
    if (is_get && strcmp(req->path, "/api/storage/drives") == 0) {
        strbuf_t sb;
        sb_init(&sb);
        sb_append(&sb, "{\"ok\":true,\"drives\":");
        append_drives_json(&sb);
        sb_append_char(&sb, '}');
        send_json(fd, "200 OK", sb.data);
        sb_free(&sb);
        return;
    }
    if (is_get && strcmp(req->path, "/api/storage/list") == 0) {
        handle_storage_list(fd, req->query);
        return;
    }
    if (is_get && strcmp(req->path, "/api/storage/read") == 0) {
        handle_storage_read(fd, req->query);
        return;
    }
    if (is_post && strcmp(req->path, "/api/storage/mkdir") == 0) {
        json_val_t *j = json_parse(req->body);
        const char *p = j ? json_as_str(json_obj_get(j, "path"), "") : "";
        char err[256] = {0};
        int rc = storage_mkdir(p, err, sizeof(err));
        json_free(j);
        if (rc != 0) send_err(fd, "400 Bad Request", err);
        else send_json(fd, "200 OK", "{\"ok\":true}");
        return;
    }
    if (is_post && strcmp(req->path, "/api/storage/rename") == 0) {
        json_val_t *j = json_parse(req->body);
        const char *from = j ? json_as_str(json_obj_get(j, "from"), "") : "";
        const char *to   = j ? json_as_str(json_obj_get(j, "to"), "") : "";
        char err[256] = {0};
        int rc = storage_rename(from, to, err, sizeof(err));
        json_free(j);
        if (rc != 0) send_err(fd, "400 Bad Request", err);
        else send_json(fd, "200 OK", "{\"ok\":true}");
        return;
    }
    if (is_post && strcmp(req->path, "/api/storage/delete") == 0) {
        json_val_t *j = json_parse(req->body);
        const char *p = j ? json_as_str(json_obj_get(j, "path"), "") : "";
        char err[256] = {0};
        int rc = storage_delete(p, err, sizeof(err));
        json_free(j);
        if (rc != 0) send_err(fd, "400 Bad Request", err);
        else send_json(fd, "200 OK", "{\"ok\":true}");
        return;
    }
    if (is_post && strcmp(req->path, "/api/storage/sha256") == 0) {
        json_val_t *j = json_parse(req->body);
        const char *p = j ? json_as_str(json_obj_get(j, "path"), "") : "";
        char *resolved = malloc(STORAGE_PATH_MAX);
        char hex[65];
        int ok = (resolved && p[0] &&
                  storage_resolve_existing(p, resolved, STORAGE_PATH_MAX) == 0 &&
                  sha256_file(resolved, hex, NULL) == 0);
        free(resolved);
        json_free(j);
        if (!ok) { send_err(fd, "400 Bad Request", "could not hash file"); return; }
        char resp[128];
        snprintf(resp, sizeof(resp), "{\"ok\":true,\"sha256\":\"%s\"}", hex);
        send_json(fd, "200 OK", resp);
        return;
    }
    if (is_post && strcmp(req->path, "/api/storage/pkg_inspect") == 0) {
        json_val_t *j = json_parse(req->body);
        const char *p = j ? json_as_str(json_obj_get(j, "path"), "") : "";
        pkg_header_info_t info;
        int rc = storage_inspect_pkg(p, &info);
        json_free(j);
        if (rc != 0) { send_err(fd, "400 Bad Request", "not a valid PS4/PS5 PKG header"); return; }
        strbuf_t sb;
        sb_init(&sb);
        sb_append(&sb, "{\"ok\":true,\"format\":");
        sb_append_json_str(&sb, info.format);
        sb_append(&sb, ",\"content_id\":");
        sb_append_json_str(&sb, info.content_id);
        sb_append(&sb, ",\"title_id\":");
        sb_append_json_str(&sb, info.title_id);
        sb_appendf(&sb, ",\"file_size\":%llu}", (unsigned long long)info.file_size);
        send_json(fd, "200 OK", sb.data);
        sb_free(&sb);
        return;
    }
    if (is_post && strcmp(req->path, "/api/storage/pkg_install") == 0) {
        json_val_t *j = json_parse(req->body);
        const char *p = j ? json_as_str(json_obj_get(j, "path"), "") : "";
        char *resolved = malloc(STORAGE_PATH_MAX);
        char err[256] = {0};
        if (!resolved || !p[0] || storage_resolve_existing(p, resolved, STORAGE_PATH_MAX) != 0) {
            free(resolved);
            json_free(j);
            send_err(fd, "400 Bad Request", "invalid package path");
            return;
        }
        int rc = platform_install_pkg(resolved, err, sizeof(err));
        free(resolved);
        json_free(j);
        if (rc != 0) send_err(fd, "400 Bad Request", err);
        else send_json(fd, "200 OK", "{\"ok\":true}");
        return;
    }
    if (is_post && strcmp(req->path, "/api/extract/preview") == 0) {
        handle_extract_preview(fd, req->body);
        return;
    }
    if (is_post && strcmp(req->path, "/api/extract/start") == 0) {
        handle_extract_start(fd, req->body);
        return;
    }
    if (is_post && strcmp(req->path, "/api/extract/action") == 0) {
        json_val_t *j = json_parse(req->body);
        const char *act = j ? json_as_str(json_obj_get(j, "action"), "") : "";
        int id = j ? (int)json_as_i64(json_obj_get(j, "id"), 0) : 0;
        int rc = -1;
        if (strcmp(act, "cancel") == 0)               rc = extractor_cancel(id);
        else if (strcmp(act, "clear_finished") == 0) rc = extractor_clear_finished();
        json_free(j);
        if (rc != 0) send_err(fd, "400 Bad Request", "extraction action failed");
        else send_json(fd, "200 OK", "{\"ok\":true}");
        return;
    }
    if (is_get && strcmp(req->path, "/api/logs") == 0) {
        char *buf = malloc(256 * 1024);
        if (!buf) { send_err(fd, "500 Internal Server Error", "out of memory"); return; }
        size_t len = log_snapshot(buf, 256 * 1024);
        char dl_flag[16] = {0};
        int download = (query_param(req->query, "download", dl_flag, sizeof(dl_flag)) && strcmp(dl_flag, "1") == 0);
        send_resp_ex(fd, "200 OK", "text/plain; charset=utf-8",
                     download ? "attachment; filename=\"ps5-rd-app.log\"" : NULL,
                     buf, len);
        free(buf);
        return;
    }
    if (is_post && strcmp(req->path, "/api/logs/clear") == 0) {
        log_clear();
        send_json(fd, "200 OK", "{\"ok\":true}");
        return;
    }
    if (is_get && strcmp(req->path, "/api/update/check") == 0) {
        handle_update_check(fd);
        return;
    }
    if (is_post && strcmp(req->path, "/api/update/install") == 0) {
        handle_update_install(fd);
        return;
    }

    send_err(fd, "404 Not Found", "endpoint not found");
}

static void *conn_thread(void *arg) {
    int fd = (int)(intptr_t)arg;
    struct timeval tv = { .tv_sec = 30, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    http_req_t *req = calloc(1, sizeof(*req));
    if (req) {
        int rc = read_request(fd, req);
        if (rc == 0) {
            dispatch_request(fd, req);
            free(req->body);
        } else if (rc == -2) {
            send_err(fd, "413 Payload Too Large", "request body exceeds 4 MiB limit");
        }
        free(req);
    }
    close(fd);
    return NULL;
}

static int open_listener(int port) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
    int on = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family      = AF_INET;
    sa.sin_port        = htons((uint16_t)port);
    sa.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s, (struct sockaddr *)&sa, sizeof(sa)) != 0 || listen(s, 16) != 0) {
        close(s);
        return -1;
    }
    return s;
}

static void *accept_thread(void *arg) {
    (void)arg;
    while (g_web_running) {
        int s = open_listener(g_web_port);
        if (s < 0) {
            usleep(500000);
            continue;
        }
        g_listen_fd = s;
        uint32_t ip = platform_own_ipv4();
        int64_t last_ip_check = now_ms();

        while (g_web_running) {
            struct pollfd pfd = { .fd = s, .events = POLLIN, .revents = 0 };
            int r = poll(&pfd, 1, 500);
            if (r > 0 && (pfd.revents & POLLIN)) {
                int c = accept(s, NULL, NULL);
                if (c >= 0) {
                    if (thread_spawn_detached(conn_thread, (void *)(intptr_t)c) != 0) {
                        close(c);
                    }
                }
            } else if (r < 0 && errno != EINTR) {
                break;
            }
            int64_t now = now_ms();
            if (now - last_ip_check >= 5000) {
                last_ip_check = now;
                uint32_t cur_ip = platform_own_ipv4();
                if (cur_ip != ip) {
                    log_info("web: network address changed; re-binding HTTP port %d", g_web_port);
                    break;
                }
            }
        }
        g_listen_fd = -1;
        close(s);
    }
    return NULL;
}

int web_start(const char *data_dir, int port) {
    if (g_web_running) return 0;
    str_copy(g_data_dir, sizeof(g_data_dir), data_dir ? data_dir : "");
    g_web_port    = port > 0 ? port : APP_DEFAULT_PORT;
    g_web_running = 1;
    if (thread_spawn(&g_web_thr, accept_thread, NULL) != 0) {
        g_web_running = 0;
        return -1;
    }
    return 0;
}

void web_stop(void) {
    if (!g_web_running) return;
    g_web_running = 0;
    if (g_listen_fd >= 0) shutdown(g_listen_fd, SHUT_RDWR);
    pthread_join(g_web_thr, NULL);
}

int web_port(void) {
    return g_web_port;
}
