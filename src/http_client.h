#pragma once

#include <stddef.h>
#include <stdint.h>

typedef struct {
    long   status;
    char  *body;
    size_t body_len;
    char   error[256];
} http_resp_t;

typedef struct {
    long     status;
    int64_t  content_length;   /* -1 if unknown */
    int      accept_ranges;    /* 1 if server advertises bytes range support */
    char     filename[256];    /* from Content-Disposition or final URL */
    char     final_url[2048];
    char     error[256];
} http_probe_t;

void http_global_init(void);
void http_global_cleanup(void);

/* Applies embedded Mozilla CA roots + nanoDNS DoH bypass (for non-local URLs) to a CURL handle. */
void http_apply_common(void *curl_handle, const char *url, const char *doh_url);
/* Enables high-throughput TCP tuning (SO_RCVBUF up to 2 MiB + TCP_NODELAY) before connect(). */
void http_enable_fast_tcp(void *curl_handle);

int  http_request(const char *method,
                  const char *url,
                  const char *bearer_token,
                  const char *content_type,
                  const void *req_body,
                  size_t      req_body_len,
                  const char *doh_url,
                  long        timeout_sec,
                  http_resp_t *out);

void http_resp_free(http_resp_t *r);

int  http_probe_url(const char *url, const char *doh_url, http_probe_t *out);
