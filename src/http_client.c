#ifndef __PROSPERO__
#define _DEFAULT_SOURCE
#endif
#include "http_client.h"
#include "log.h"
#include "util.h"
#include "version.h"
#include "../assets/cacert_pem.h"

#include <curl/curl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>

static pthread_once_t g_curl_once = PTHREAD_ONCE_INIT;

static void do_curl_init(void) {
    curl_global_init(CURL_GLOBAL_DEFAULT);
}

void http_global_init(void) {
    pthread_once(&g_curl_once, do_curl_init);
}

void http_global_cleanup(void) {
    curl_global_cleanup();
}

void http_apply_common(void *curl_handle, const char *url, const char *doh_url) {
    http_global_init();
    CURL *c = (CURL *)curl_handle;
    static const struct curl_blob roots = {
        (void *)CACERT_PEM, sizeof(CACERT_PEM) - 1, CURL_BLOB_NOCOPY
    };
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_USERAGENT, APP_USER_AGENT);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 8L);
    curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(c, CURLOPT_CAINFO_BLOB, &roots);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 2L);
    /* Bypass nanoDNS for public domains via DNS-over-HTTPS while keeping LAN/loopback direct. */
    if (doh_url && doh_url[0] && !url_is_local(url)) {
        curl_easy_setopt(c, CURLOPT_DOH_URL, doh_url);
    }
}

static volatile int g_rcvbuf_logged = 0;

static int fast_sockopt_cb(void *clientp, curl_socket_t curlfd, curlsocktype purpose) {
    (void)clientp;
    if (purpose != CURLSOCKTYPE_IPCXN) return CURL_SOCKOPT_OK;

    int on = 1;
    setsockopt(curlfd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));

    int before = 0, after = 0;
    socklen_t len = sizeof(before);
    getsockopt(curlfd, SOL_SOCKET, SO_RCVBUF, &before, &len);

    /* Step down gracefully if kernel caps kern.ipc.maxsockbuf below 2 MiB */
    static const int targets[] = { 2 * 1024 * 1024, 1024 * 1024, 512 * 1024, 256 * 1024 };
    for (size_t i = 0; i < sizeof(targets) / sizeof(targets[0]); i++) {
        int want = targets[i];
        if (before >= want) { after = before; break; }
        if (setsockopt(curlfd, SOL_SOCKET, SO_RCVBUF, &want, sizeof(want)) == 0) {
            len = sizeof(after);
            getsockopt(curlfd, SOL_SOCKET, SO_RCVBUF, &after, &len);
            if (after > before) break;
        }
    }
    if (!__atomic_exchange_n(&g_rcvbuf_logged, 1, __ATOMIC_ACQ_REL)) {
        log_info("http: fast TCP enabled (SO_RCVBUF %d KB -> %d KB, TCP_NODELAY=1)",
                 before / 1024, after / 1024);
    }
    return CURL_SOCKOPT_OK;
}

void http_enable_fast_tcp(void *curl_handle) {
    CURL *c = (CURL *)curl_handle;
    curl_easy_setopt(c, CURLOPT_SOCKOPTFUNCTION, fast_sockopt_cb);
    curl_easy_setopt(c, CURLOPT_SOCKOPTDATA, NULL);
    curl_easy_setopt(c, CURLOPT_TCP_NODELAY, 1L);
}

typedef struct {
    strbuf_t sb;
    size_t   max_bytes;
} resp_sink_t;

static size_t write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    resp_sink_t *s = (resp_sink_t *)userdata;
    size_t n = size * nmemb;
    if (s->sb.len + n > s->max_bytes) return 0;
    if (sb_append_len(&s->sb, ptr, n) != 0) return 0;
    return n;
}

int http_request(const char *method,
                 const char *url,
                 const char *bearer_token,
                 const char *content_type,
                 const void *req_body,
                 size_t      req_body_len,
                 const char *doh_url,
                 long        timeout_sec,
                 http_resp_t *out) {
    memset(out, 0, sizeof(*out));
    http_global_init();

    CURL *c = curl_easy_init();
    if (!c) {
        str_copy(out->error, sizeof(out->error), "curl_easy_init failed");
        return -1;
    }

    http_apply_common(c, url, doh_url);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, timeout_sec > 0 ? timeout_sec : 30L);
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");

    struct curl_slist *hdrs = NULL;
    if (bearer_token && bearer_token[0]) {
        char auth[320];
        snprintf(auth, sizeof(auth), "Authorization: Bearer %s", bearer_token);
        hdrs = curl_slist_append(hdrs, auth);
    }
    if (content_type && content_type[0]) {
        char ct[160];
        snprintf(ct, sizeof(ct), "Content-Type: %s", content_type);
        hdrs = curl_slist_append(hdrs, ct);
    }
    if (hdrs) curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdrs);

    if (method && str_ieq(method, "POST")) {
        curl_easy_setopt(c, CURLOPT_POST, 1L);
        curl_easy_setopt(c, CURLOPT_POSTFIELDS, req_body ? req_body : "");
        curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)req_body_len);
    } else if (method && str_ieq(method, "PUT")) {
        curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, "PUT");
        if (req_body && req_body_len > 0) {
            curl_easy_setopt(c, CURLOPT_POSTFIELDS, req_body);
            curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)req_body_len);
        }
    } else if (method && str_ieq(method, "DELETE")) {
        curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, "DELETE");
    }

    resp_sink_t sink;
    sb_init(&sink.sb);
    sink.max_bytes = 8 * 1024 * 1024;
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &sink);

    CURLcode res = curl_easy_perform(c);
    if (res != CURLE_OK) {
        str_copy(out->error, sizeof(out->error), curl_easy_strerror(res));
        sb_free(&sink.sb);
        if (hdrs) curl_slist_free_all(hdrs);
        curl_easy_cleanup(c);
        return -1;
    }

    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &out->status);
    out->body     = sink.sb.data ? sink.sb.data : strdup("");
    out->body_len = sink.sb.len;

    if (hdrs) curl_slist_free_all(hdrs);
    curl_easy_cleanup(c);
    return 0;
}

void http_resp_free(http_resp_t *r) {
    if (!r) return;
    free(r->body);
    r->body = NULL;
    r->body_len = 0;
}

typedef struct {
    http_probe_t *probe;
    int64_t       range_total;
} probe_hdr_t;

static void parse_content_disposition(const char *val, char *out, size_t cap) {
    /* Look for filename*=UTF-8''... first, then filename="..." */
    const char *p = strstr(val, "filename*=");
    if (p) {
        p += 10;
        const char *q = strstr(p, "''");
        if (q) p = q + 2;
        char raw[256], dec[256];
        size_t n = strcspn(p, ";\r\n");
        if (n >= sizeof(raw)) n = sizeof(raw) - 1;
        memcpy(raw, p, n);
        raw[n] = '\0';
        str_trim(raw);
        url_decode(raw, dec, sizeof(dec));
        sanitize_filename(dec, out, cap);
        return;
    }
    p = strstr(val, "filename=");
    if (p) {
        p += 9;
        while (*p == ' ' || *p == '"') p++;
        char raw[256], dec[256];
        size_t n = strcspn(p, "\";\r\n");
        if (n >= sizeof(raw)) n = sizeof(raw) - 1;
        memcpy(raw, p, n);
        raw[n] = '\0';
        url_decode(raw, dec, sizeof(dec));
        sanitize_filename(dec, out, cap);
    }
}

static size_t probe_header_cb(char *buf, size_t size, size_t nitems, void *userdata) {
    size_t total = size * nitems;
    probe_hdr_t *ph = (probe_hdr_t *)userdata;
    char line[1024];
    size_t copy = total < sizeof(line) - 1 ? total : sizeof(line) - 1;
    memcpy(line, buf, copy);
    line[copy] = '\0';

    if (strncasecmp(line, "Accept-Ranges:", 14) == 0) {
        if (strstr(line + 14, "bytes") || strstr(line + 14, "BYTES")) {
            ph->probe->accept_ranges = 1;
        }
    } else if (strncasecmp(line, "Content-Range:", 14) == 0) {
        const char *slash = strchr(line + 14, '/');
        if (slash && slash[1] != '*') {
            int64_t v = strtoll(slash + 1, NULL, 10);
            if (v > 0) {
                ph->range_total = v;
                ph->probe->accept_ranges = 1;
            }
        }
    } else if (strncasecmp(line, "Content-Disposition:", 20) == 0) {
        parse_content_disposition(line + 20, ph->probe->filename, sizeof(ph->probe->filename));
    }
    return total;
}

static size_t discard_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    (void)ptr; (void)userdata;
    return size * nmemb;
}

int http_probe_url(const char *url, const char *doh_url, http_probe_t *out) {
    memset(out, 0, sizeof(*out));
    out->content_length = -1;
    http_global_init();

    /* Use a 1-byte Range GET (Range: bytes=0-0): works even on CDNs that reject HEAD,
     * and simultaneously proves Range support via HTTP 206 + Content-Range! */
    CURL *c = curl_easy_init();
    if (!c) {
        str_copy(out->error, sizeof(out->error), "curl_easy_init failed");
        return -1;
    }

    probe_hdr_t ph = { .probe = out, .range_total = -1 };
    http_apply_common(c, url, doh_url);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(c, CURLOPT_RANGE, "0-0");
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, probe_header_cb);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, &ph);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, discard_cb);

    CURLcode res = curl_easy_perform(c);
    if (res == CURLE_OK || res == CURLE_RANGE_ERROR) {
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &out->status);
        const char *eff = NULL;
        curl_easy_getinfo(c, CURLINFO_EFFECTIVE_URL, &eff);
        str_copy(out->final_url, sizeof(out->final_url), eff ? eff : url);

        if (out->status == 206 && ph.range_total > 0) {
            out->content_length = ph.range_total;
            out->accept_ranges  = 1;
        } else {
            curl_off_t cl = -1;
            curl_easy_getinfo(c, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &cl);
            if (cl > 0) out->content_length = (int64_t)cl;
        }
        if (!out->filename[0]) {
            url_extract_filename(out->final_url, out->filename, sizeof(out->filename));
        }
        curl_easy_cleanup(c);
        return (out->status >= 200 && out->status < 400) ? 0 : -1;
    }

    /* Fallback: plain HEAD */
    curl_easy_reset(c);
    http_apply_common(c, url, doh_url);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(c, CURLOPT_NOBODY, 1L);
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, probe_header_cb);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, &ph);
    res = curl_easy_perform(c);
    if (res != CURLE_OK) {
        str_copy(out->error, sizeof(out->error), curl_easy_strerror(res));
        curl_easy_cleanup(c);
        return -1;
    }
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &out->status);
    const char *eff = NULL;
    curl_easy_getinfo(c, CURLINFO_EFFECTIVE_URL, &eff);
    str_copy(out->final_url, sizeof(out->final_url), eff ? eff : url);
    curl_off_t cl = -1;
    curl_easy_getinfo(c, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &cl);
    if (cl > 0) out->content_length = (int64_t)cl;
    if (!out->filename[0]) {
        url_extract_filename(out->final_url, out->filename, sizeof(out->filename));
    }
    curl_easy_cleanup(c);
    return (out->status >= 200 && out->status < 400) ? 0 : -1;
}
