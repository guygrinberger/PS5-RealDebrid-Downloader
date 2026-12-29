#ifndef __PROSPERO__
#define _DEFAULT_SOURCE
#endif
#include "realdebrid.h"
#include "http_client.h"
#include "log.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static char g_rd_base[256] = "https://api.real-debrid.com/rest/1.0";

void rd_set_base_url(const char *base_url) {
    if (base_url && base_url[0]) {
        str_copy(g_rd_base, sizeof(g_rd_base), base_url);
        size_t n = strlen(g_rd_base);
        while (n > 1 && g_rd_base[n - 1] == '/') g_rd_base[--n] = '\0';
    } else {
        str_copy(g_rd_base, sizeof(g_rd_base), "https://api.real-debrid.com/rest/1.0");
    }
}

const char *rd_get_base_url(void) {
    return g_rd_base;
}

rd_link_kind_t rd_classify_url(const char *url) {
    if (!url) return RD_LINK_INVALID;
    while (*url == ' ' || *url == '\t') url++;
    if (str_istarts_with(url, "magnet:?")) return RD_LINK_MAGNET;
    if (!str_istarts_with(url, "http://") && !str_istarts_with(url, "https://")) return RD_LINK_INVALID;

    const char *h = strstr(url, "://") + 3;
    const char *end = h + strcspn(h, "/:?#");
    char host[256];
    size_t n = (size_t)(end - h);
    if (n == 0 || n >= sizeof(host)) return RD_LINK_INVALID;
    memcpy(host, h, n);
    host[n] = '\0';

    /* Already-unrestricted Real-Debrid direct download CDN hosts */
    if (str_iends_with(host, ".download.real-debrid.com") ||
        str_ieq(host, "download.real-debrid.com") ||
        str_iends_with(host, ".rdeb.io") ||
        str_ieq(host, "rdeb.io")) {
        return RD_LINK_DIRECT_CDN;
    }
    return RD_LINK_UNRESTRICT;
}

static void extract_rd_error(const http_resp_t *resp, char *err, size_t err_cap) {
    if (resp->body && resp->body[0]) {
        json_val_t *j = json_parse(resp->body);
        if (j && j->type == JSON_OBJ) {
            const char *msg = json_as_str(json_obj_get(j, "error"), NULL);
            int64_t code = json_as_i64(json_obj_get(j, "error_code"), -1);
            if (msg) {
                if (code == 8) {
                    snprintf(err, err_cap, "Invalid Real-Debrid API key (code 8: %s)", msg);
                } else if (code == 9) {
                    snprintf(err, err_cap, "Real-Debrid premium account required (code 9: %s)", msg);
                } else if (code == 16) {
                    snprintf(err, err_cap, "Unsupported hoster (code 16: %s)", msg);
                } else if (code == 34) {
                    snprintf(err, err_cap, "Real-Debrid rate limit reached (code 34: %s)", msg);
                } else if (code >= 0) {
                    snprintf(err, err_cap, "Real-Debrid error %lld: %s", (long long)code, msg);
                } else {
                    str_copy(err, err_cap, msg);
                }
                json_free(j);
                return;
            }
        }
        json_free(j);
    }
    snprintf(err, err_cap, "Real-Debrid HTTP %ld", resp->status);
}

static int check_key(const char *api_key, char *err, size_t err_cap) {
    if (!api_key || !api_key[0]) {
        str_copy(err, err_cap, "Real-Debrid API key is not configured");
        return -1;
    }
    return 0;
}

int rd_get_user(const char *api_key, const char *doh_url, rd_user_t *out, char *err, size_t err_cap) {
    memset(out, 0, sizeof(*out));
    if (check_key(api_key, err, err_cap) != 0) return -1;

    char url[512];
    snprintf(url, sizeof(url), "%s/user", g_rd_base);
    http_resp_t resp;
    if (http_request("GET", url, api_key, NULL, NULL, 0, doh_url, 20, &resp) != 0) {
        str_copy(err, err_cap, resp.error);
        http_resp_free(&resp);
        return -1;
    }
    if (resp.status < 200 || resp.status >= 300) {
        extract_rd_error(&resp, err, err_cap);
        http_resp_free(&resp);
        return -1;
    }
    json_val_t *j = json_parse(resp.body);
    http_resp_free(&resp);
    if (!j || j->type != JSON_OBJ) {
        json_free(j);
        str_copy(err, err_cap, "malformed /user JSON response");
        return -1;
    }
    out->id          = json_as_i64(json_obj_get(j, "id"), 0);
    out->points      = json_as_i64(json_obj_get(j, "points"), 0);
    out->premium_sec = json_as_i64(json_obj_get(j, "premium"), 0);
    str_copy(out->username,   sizeof(out->username),   json_as_str(json_obj_get(j, "username"), ""));
    str_copy(out->email,      sizeof(out->email),      json_as_str(json_obj_get(j, "email"), ""));
    str_copy(out->type,       sizeof(out->type),       json_as_str(json_obj_get(j, "type"), "free"));
    str_copy(out->expiration, sizeof(out->expiration), json_as_str(json_obj_get(j, "expiration"), ""));
    json_free(j);
    return 0;
}

static void parse_download_obj(const json_val_t *obj, rd_download_t *d) {
    memset(d, 0, sizeof(*d));
    str_copy(d->id,            sizeof(d->id),            json_as_str(json_obj_get(obj, "id"), ""));
    str_copy(d->filename,      sizeof(d->filename),      json_as_str(json_obj_get(obj, "filename"), ""));
    str_copy(d->host,          sizeof(d->host),          json_as_str(json_obj_get(obj, "host"), ""));
    str_copy(d->original_link, sizeof(d->original_link), json_as_str(json_obj_get(obj, "link"), ""));
    str_copy(d->download_url,  sizeof(d->download_url),  json_as_str(json_obj_get(obj, "download"), ""));
    str_copy(d->generated,     sizeof(d->generated),     json_as_str(json_obj_get(obj, "generated"), ""));
    int64_t fs = json_as_i64(json_obj_get(obj, "filesize"), 0);
    d->filesize = fs > 0 ? (uint64_t)fs : 0;
    d->chunks   = (int)json_as_i64(json_obj_get(obj, "chunks"), 8);
}

int rd_unrestrict_link(const char *api_key, const char *doh_url,
                       const char *link, const char *password,
                       rd_download_t *out, char *err, size_t err_cap) {
    memset(out, 0, sizeof(*out));
    if (check_key(api_key, err, err_cap) != 0) return -1;
    if (!link || !link[0]) {
        str_copy(err, err_cap, "empty link");
        return -1;
    }

    char *enc_link = malloc(4096);
    if (!enc_link) { str_copy(err, err_cap, "out of memory"); return -1; }
    if (url_encode(link, enc_link, 4096) < 0) {
        free(enc_link);
        str_copy(err, err_cap, "link too long");
        return -1;
    }
    strbuf_t body;
    sb_init(&body);
    sb_appendf(&body, "link=%s", enc_link);
    free(enc_link);
    if (password && password[0]) {
        char enc_pw[512];
        if (url_encode(password, enc_pw, sizeof(enc_pw)) >= 0) {
            sb_appendf(&body, "&password=%s", enc_pw);
        }
    }

    char url[512];
    snprintf(url, sizeof(url), "%s/unrestrict/link", g_rd_base);
    http_resp_t resp;
    int rc = http_request("POST", url, api_key, "application/x-www-form-urlencoded",
                          body.data, body.len, doh_url, 30, &resp);
    sb_free(&body);
    if (rc != 0) {
        str_copy(err, err_cap, resp.error);
        http_resp_free(&resp);
        return -1;
    }
    if (resp.status < 200 || resp.status >= 300) {
        extract_rd_error(&resp, err, err_cap);
        http_resp_free(&resp);
        return -1;
    }
    json_val_t *j = json_parse(resp.body);
    http_resp_free(&resp);
    if (!j || j->type != JSON_OBJ) {
        json_free(j);
        str_copy(err, err_cap, "malformed /unrestrict/link JSON response");
        return -1;
    }
    parse_download_obj(j, out);
    json_free(j);
    if (!out->download_url[0]) {
        str_copy(err, err_cap, "Real-Debrid returned no download URL");
        return -1;
    }
    return 0;
}

int rd_unrestrict_folder(const char *api_key, const char *doh_url,
                         const char *folder_link,
                         char ***out_links, size_t *out_count,
                         char *err, size_t err_cap) {
    *out_links = NULL;
    *out_count = 0;
    if (check_key(api_key, err, err_cap) != 0) return -1;

    char *enc_link = malloc(4096);
    if (!enc_link) { str_copy(err, err_cap, "out of memory"); return -1; }
    if (url_encode(folder_link, enc_link, 4096) < 0) {
        free(enc_link);
        str_copy(err, err_cap, "folder link too long");
        return -1;
    }
    strbuf_t body;
    sb_init(&body);
    sb_appendf(&body, "link=%s", enc_link);
    free(enc_link);

    char url[512];
    snprintf(url, sizeof(url), "%s/unrestrict/folder", g_rd_base);
    http_resp_t resp;
    int rc = http_request("POST", url, api_key, "application/x-www-form-urlencoded",
                          body.data, body.len, doh_url, 30, &resp);
    sb_free(&body);
    if (rc != 0) {
        str_copy(err, err_cap, resp.error);
        http_resp_free(&resp);
        return -1;
    }
    if (resp.status < 200 || resp.status >= 300) {
        extract_rd_error(&resp, err, err_cap);
        http_resp_free(&resp);
        return -1;
    }
    json_val_t *j = json_parse(resp.body);
    http_resp_free(&resp);
    if (!j || j->type != JSON_ARR) {
        json_free(j);
        str_copy(err, err_cap, "malformed /unrestrict/folder response");
        return -1;
    }
    size_t n = json_arr_len(j);
    if (n > 100) n = 100;
    char **arr = calloc(n ? n : 1, sizeof(char *));
    if (!arr) { json_free(j); return -1; }
    size_t count = 0;
    for (size_t i = 0; i < n; i++) {
        const char *s = json_as_str(json_arr_get(j, i), NULL);
        if (s && s[0]) arr[count++] = strdup(s);
    }
    json_free(j);
    *out_links = arr;
    *out_count = count;
    return 0;
}

int rd_list_downloads(const char *api_key, const char *doh_url, int limit,
                      rd_download_t **out_items, size_t *out_count,
                      char *err, size_t err_cap) {
    *out_items = NULL;
    *out_count = 0;
    if (check_key(api_key, err, err_cap) != 0) return -1;
    if (limit <= 0 || limit > 100) limit = 50;

    char url[512];
    snprintf(url, sizeof(url), "%s/downloads?limit=%d", g_rd_base, limit);
    http_resp_t resp;
    if (http_request("GET", url, api_key, NULL, NULL, 0, doh_url, 25, &resp) != 0) {
        str_copy(err, err_cap, resp.error);
        http_resp_free(&resp);
        return -1;
    }
    if (resp.status < 200 || resp.status >= 300) {
        extract_rd_error(&resp, err, err_cap);
        http_resp_free(&resp);
        return -1;
    }
    json_val_t *j = json_parse(resp.body);
    http_resp_free(&resp);
    if (!j || j->type != JSON_ARR) {
        json_free(j);
        str_copy(err, err_cap, "malformed /downloads JSON response");
        return -1;
    }
    size_t n = json_arr_len(j);
    rd_download_t *items = calloc(n ? n : 1, sizeof(*items));
    if (!items) { json_free(j); return -1; }
    size_t count = 0;
    for (size_t i = 0; i < n; i++) {
        const json_val_t *o = json_arr_get(j, i);
        if (o && o->type == JSON_OBJ) parse_download_obj(o, &items[count++]);
    }
    json_free(j);
    *out_items = items;
    *out_count = count;
    return 0;
}

int rd_delete_download(const char *api_key, const char *doh_url,
                       const char *id, char *err, size_t err_cap) {
    if (check_key(api_key, err, err_cap) != 0) return -1;
    char url[512];
    snprintf(url, sizeof(url), "%s/downloads/delete/%s", g_rd_base, id);
    http_resp_t resp;
    if (http_request("DELETE", url, api_key, NULL, NULL, 0, doh_url, 20, &resp) != 0) {
        str_copy(err, err_cap, resp.error);
        http_resp_free(&resp);
        return -1;
    }
    if (resp.status < 200 || resp.status >= 300) {
        extract_rd_error(&resp, err, err_cap);
        http_resp_free(&resp);
        return -1;
    }
    http_resp_free(&resp);
    return 0;
}

static void parse_torrent_obj(const json_val_t *obj, rd_torrent_t *t) {
    memset(t, 0, sizeof(*t));
    str_copy(t->id,       sizeof(t->id),       json_as_str(json_obj_get(obj, "id"), ""));
    str_copy(t->filename, sizeof(t->filename), json_as_str(json_obj_get(obj, "filename"), ""));
    str_copy(t->hash,     sizeof(t->hash),     json_as_str(json_obj_get(obj, "hash"), ""));
    str_copy(t->status,   sizeof(t->status),   json_as_str(json_obj_get(obj, "status"), ""));
    str_copy(t->added,    sizeof(t->added),    json_as_str(json_obj_get(obj, "added"), ""));
    int64_t b = json_as_i64(json_obj_get(obj, "bytes"), 0);
    if (b <= 0) b = json_as_i64(json_obj_get(obj, "original_bytes"), 0);
    t->bytes    = b > 0 ? (uint64_t)b : 0;
    t->progress = json_as_double(json_obj_get(obj, "progress"), 0.0);

    const json_val_t *links = json_obj_get(obj, "links");
    if (links && links->type == JSON_ARR) {
        size_t n = json_arr_len(links);
        for (size_t i = 0; i < n && t->num_links < RD_MAX_TORRENT_LINKS; i++) {
            const char *s = json_as_str(json_arr_get(links, i), NULL);
            if (s && s[0]) str_copy(t->links[t->num_links++], 1024, s);
        }
    }
}

int rd_list_torrents(const char *api_key, const char *doh_url, int limit,
                     rd_torrent_t **out_items, size_t *out_count,
                     char *err, size_t err_cap) {
    *out_items = NULL;
    *out_count = 0;
    if (check_key(api_key, err, err_cap) != 0) return -1;
    if (limit <= 0 || limit > 100) limit = 50;

    char url[512];
    snprintf(url, sizeof(url), "%s/torrents?limit=%d", g_rd_base, limit);
    http_resp_t resp;
    if (http_request("GET", url, api_key, NULL, NULL, 0, doh_url, 25, &resp) != 0) {
        str_copy(err, err_cap, resp.error);
        http_resp_free(&resp);
        return -1;
    }
    if (resp.status < 200 || resp.status >= 300) {
        extract_rd_error(&resp, err, err_cap);
        http_resp_free(&resp);
        return -1;
    }
    json_val_t *j = json_parse(resp.body);
    http_resp_free(&resp);
    if (!j || j->type != JSON_ARR) {
        json_free(j);
        str_copy(err, err_cap, "malformed /torrents JSON response");
        return -1;
    }
    size_t n = json_arr_len(j);
    rd_torrent_t *items = calloc(n ? n : 1, sizeof(*items));
    if (!items) { json_free(j); return -1; }
    size_t count = 0;
    for (size_t i = 0; i < n; i++) {
        const json_val_t *o = json_arr_get(j, i);
        if (o && o->type == JSON_OBJ) parse_torrent_obj(o, &items[count++]);
    }
    json_free(j);
    *out_items = items;
    *out_count = count;
    return 0;
}

int rd_torrent_info_full(const char *api_key, const char *doh_url,
                         const char *id, rd_torrent_t *out,
                         rd_torrent_file_t **out_files, size_t *out_num_files,
                         char *err, size_t err_cap) {
    memset(out, 0, sizeof(*out));
    if (out_files) *out_files = NULL;
    if (out_num_files) *out_num_files = 0;
    if (check_key(api_key, err, err_cap) != 0) return -1;

    char url[512];
    snprintf(url, sizeof(url), "%s/torrents/info/%s", g_rd_base, id);
    http_resp_t resp;
    if (http_request("GET", url, api_key, NULL, NULL, 0, doh_url, 25, &resp) != 0) {
        str_copy(err, err_cap, resp.error);
        http_resp_free(&resp);
        return -1;
    }
    if (resp.status < 200 || resp.status >= 300) {
        extract_rd_error(&resp, err, err_cap);
        http_resp_free(&resp);
        return -1;
    }
    json_val_t *j = json_parse(resp.body);
    http_resp_free(&resp);
    if (!j || j->type != JSON_OBJ) {
        json_free(j);
        str_copy(err, err_cap, "malformed /torrents/info response");
        return -1;
    }
    parse_torrent_obj(j, out);

    if (out_files && out_num_files) {
        const json_val_t *files = json_obj_get(j, "files");
        if (files && files->type == JSON_ARR) {
            size_t n = json_arr_len(files);
            if (n > 2048) n = 2048;
            if (n > 0) {
                rd_torrent_file_t *arr = calloc(n, sizeof(*arr));
                if (arr) {
                    size_t cnt = 0;
                    for (size_t i = 0; i < n; i++) {
                        const json_val_t *fo = json_arr_get(files, i);
                        if (!fo || fo->type != JSON_OBJ) continue;
                        rd_torrent_file_t *f = &arr[cnt++];
                        f->id       = (int)json_as_i64(json_obj_get(fo, "id"), 0);
                        int64_t fb  = json_as_i64(json_obj_get(fo, "bytes"), 0);
                        f->bytes    = fb > 0 ? (uint64_t)fb : 0;
                        f->selected = (int)json_as_i64(json_obj_get(fo, "selected"), 0);
                        str_copy(f->path, sizeof(f->path), json_as_str(json_obj_get(fo, "path"), ""));
                    }
                    *out_files     = arr;
                    *out_num_files = cnt;
                }
            }
        }
    }

    json_free(j);
    return 0;
}

int rd_torrent_info(const char *api_key, const char *doh_url,
                    const char *id, rd_torrent_t *out,
                    char *err, size_t err_cap) {
    return rd_torrent_info_full(api_key, doh_url, id, out, NULL, NULL, err, err_cap);
}

int rd_add_magnet(const char *api_key, const char *doh_url,
                  const char *magnet, char *out_id, size_t id_cap,
                  char *err, size_t err_cap) {
    if (check_key(api_key, err, err_cap) != 0) return -1;
    char *enc = malloc(8192);
    if (!enc) { str_copy(err, err_cap, "out of memory"); return -1; }
    if (url_encode(magnet, enc, 8192) < 0) {
        free(enc);
        str_copy(err, err_cap, "magnet URI too long");
        return -1;
    }
    strbuf_t body;
    sb_init(&body);
    sb_appendf(&body, "magnet=%s", enc);
    free(enc);

    char url[512];
    snprintf(url, sizeof(url), "%s/torrents/addMagnet", g_rd_base);
    http_resp_t resp;
    int rc = http_request("POST", url, api_key, "application/x-www-form-urlencoded",
                          body.data, body.len, doh_url, 30, &resp);
    sb_free(&body);
    if (rc != 0) {
        str_copy(err, err_cap, resp.error);
        http_resp_free(&resp);
        return -1;
    }
    if (resp.status < 200 || resp.status >= 300) {
        extract_rd_error(&resp, err, err_cap);
        http_resp_free(&resp);
        return -1;
    }
    json_val_t *j = json_parse(resp.body);
    http_resp_free(&resp);
    const char *id = j ? json_as_str(json_obj_get(j, "id"), NULL) : NULL;
    if (!id || !id[0]) {
        json_free(j);
        str_copy(err, err_cap, "Real-Debrid returned no torrent id");
        return -1;
    }
    str_copy(out_id, id_cap, id);
    json_free(j);
    return 0;
}

int rd_add_torrent(const char *api_key, const char *doh_url,
                   const void *torrent_bytes, size_t torrent_len,
                   char *out_id, size_t id_cap,
                   char *err, size_t err_cap) {
    if (check_key(api_key, err, err_cap) != 0) return -1;
    if (!torrent_bytes || torrent_len == 0) {
        str_copy(err, err_cap, "empty torrent payload");
        return -1;
    }
    char url[512];
    snprintf(url, sizeof(url), "%s/torrents/addTorrent", g_rd_base);
    http_resp_t resp;
    if (http_request("PUT", url, api_key, "application/x-bittorrent",
                     torrent_bytes, torrent_len, doh_url, 30, &resp) != 0) {
        str_copy(err, err_cap, resp.error);
        http_resp_free(&resp);
        return -1;
    }
    if (resp.status < 200 || resp.status >= 300) {
        extract_rd_error(&resp, err, err_cap);
        http_resp_free(&resp);
        return -1;
    }
    json_val_t *j = json_parse(resp.body);
    http_resp_free(&resp);
    const char *id = j ? json_as_str(json_obj_get(j, "id"), NULL) : NULL;
    if (!id || !id[0]) {
        json_free(j);
        str_copy(err, err_cap, "Real-Debrid returned no torrent id");
        return -1;
    }
    str_copy(out_id, id_cap, id);
    json_free(j);
    return 0;
}

int rd_select_files(const char *api_key, const char *doh_url,
                    const char *id, const char *files_csv,
                    char *err, size_t err_cap) {
    if (check_key(api_key, err, err_cap) != 0) return -1;
    char url[512];
    snprintf(url, sizeof(url), "%s/torrents/selectFiles/%s", g_rd_base, id);
    strbuf_t body;
    sb_init(&body);
    sb_append(&body, "files=");
    sb_append(&body, (files_csv && files_csv[0]) ? files_csv : "all");
    http_resp_t resp;
    int rc = http_request("POST", url, api_key, "application/x-www-form-urlencoded",
                          body.data, body.len, doh_url, 25, &resp);
    sb_free(&body);
    if (rc != 0) {
        str_copy(err, err_cap, resp.error);
        http_resp_free(&resp);
        return -1;
    }
    if (resp.status < 200 || resp.status >= 300) {
        extract_rd_error(&resp, err, err_cap);
        http_resp_free(&resp);
        return -1;
    }
    http_resp_free(&resp);
    return 0;
}

int rd_delete_torrent(const char *api_key, const char *doh_url,
                      const char *id, char *err, size_t err_cap) {
    if (check_key(api_key, err, err_cap) != 0) return -1;
    char url[512];
    snprintf(url, sizeof(url), "%s/torrents/delete/%s", g_rd_base, id);
    http_resp_t resp;
    if (http_request("DELETE", url, api_key, NULL, NULL, 0, doh_url, 20, &resp) != 0) {
        str_copy(err, err_cap, resp.error);
        http_resp_free(&resp);
        return -1;
    }
    if (resp.status < 200 || resp.status >= 300) {
        extract_rd_error(&resp, err, err_cap);
        http_resp_free(&resp);
        return -1;
    }
    http_resp_free(&resp);
    return 0;
}
