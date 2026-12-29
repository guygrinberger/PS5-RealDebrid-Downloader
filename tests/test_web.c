#ifndef __PROSPERO__
#define _DEFAULT_SOURCE
#endif
#include "config.h"
#include "downloader.h"
#include "extractor.h"
#include "http_client.h"
#include "log.h"
#include "platform.h"
#include "storage.h"
#include "util.h"
#include "version.h"
#include "web.h"

#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int raw_http(int port, const char *req, char *resp, size_t cap) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    struct sockaddr_in sa = {0};
    sa.sin_family = AF_INET;
    sa.sin_port   = htons((uint16_t)port);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
    size_t slen = strlen(req);
    assert(send(fd, req, slen, 0) == (ssize_t)slen);
    size_t total = 0;
    while (total + 1 < cap) {
        ssize_t n = recv(fd, resp + total, cap - 1 - total, 0);
        if (n <= 0) break;
        total += (size_t)n;
    }
    resp[total] = '\0';
    close(fd);
    return (int)total;
}

int main(void) {
    char tmp[] = "/tmp/ps5rd_web_XXXXXX";
    assert(mkdtemp(tmp) != NULL);

    log_init(tmp);
    platform_init();
    const char *roots[1] = { tmp };
    storage_set_roots(roots, 1);
    config_init(tmp, tmp);
    extractor_init();
    downloader_init(tmp);

    int port = 18190 + (getpid() % 1000);
    assert(web_start(tmp, port) == 0);
    usleep(150000);

    char *resp = malloc(256 * 1024);
    assert(resp != NULL);

    /* 1. Embedded index page */
    assert(raw_http(port, "GET / HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n", resp, 256 * 1024) > 0);
    assert(strstr(resp, "200 OK") != NULL);
    assert(strstr(resp, "PS5 Real-Debrid Downloader") != NULL);

    /* 2. Status JSON */
    assert(raw_http(port, "GET /api/status HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n", resp, 256 * 1024) > 0);
    assert(strstr(resp, "200 OK") != NULL);
    assert(strstr(resp, "\"min_fw\":\"14.42\"") != NULL);
    assert(strstr(resp, "\"drives\":[") != NULL);

    /* 3. CSRF guard rejects POST without X-RD-PS5 */
    const char *body = "{\"rd_api_key\":\"SECRET_WEB_KEY_XYZ\",\"connections\":12}";
    char req[1024];
    snprintf(req, sizeof(req),
             "POST /api/config HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: %zu\r\n\r\n%s",
             strlen(body), body);
    assert(raw_http(port, req, resp, 256 * 1024) > 0);
    assert(strstr(resp, "403 Forbidden") != NULL);

    /* 4. Valid POST /api/config succeeds */
    snprintf(req, sizeof(req),
             "POST /api/config HTTP/1.1\r\nHost: 127.0.0.1\r\nX-RD-PS5: 1\r\nContent-Length: %zu\r\n\r\n%s",
             strlen(body), body);
    assert(raw_http(port, req, resp, 256 * 1024) > 0);
    assert(strstr(resp, "200 OK") != NULL);

    /* 5. GET /api/config masks API key */
    assert(raw_http(port, "GET /api/config HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n", resp, 256 * 1024) > 0);
    assert(strstr(resp, "SECRET_WEB_KEY_XYZ") == NULL);
    assert(strstr(resp, "\"connections\":12") != NULL);

    /* 6. Logs mask secrets */
    log_info("test log Authorization: Bearer SECRET_LOG_TOKEN_42");
    assert(raw_http(port, "GET /api/logs HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n", resp, 256 * 1024) > 0);
    assert(strstr(resp, "200 OK") != NULL);
    assert(strstr(resp, "SECRET_LOG_TOKEN_42") == NULL);

    /* 7. Storage mkdir + read file (inline + secret masking) */
    char mkb[512];
    snprintf(mkb, sizeof(mkb), "{\"path\":\"%s/folder1\"}", tmp);
    snprintf(req, sizeof(req),
             "POST /api/storage/mkdir HTTP/1.1\r\nHost: 127.0.0.1\r\nX-RD-PS5: 1\r\nContent-Length: %zu\r\n\r\n%s",
             strlen(mkb), mkb);
    assert(raw_http(port, req, resp, 256 * 1024) > 0);
    assert(strstr(resp, "200 OK") != NULL);

    char logf[512];
    snprintf(logf, sizeof(logf), "%s/folder1/sample.log", tmp);
    const char *sample_txt = "hello world api_key=SHOULD_HIDE_123\n";
    assert(write_file_atomic(logf, sample_txt, strlen(sample_txt)) == 0);
    snprintf(req, sizeof(req), "GET /api/storage/read?path=%s HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n", logf);
    assert(raw_http(port, req, resp, 256 * 1024) > 0);
    assert(strstr(resp, "200 OK") != NULL);
    assert(strstr(resp, "hello world") != NULL);
    assert(strstr(resp, "SHOULD_HIDE_123") == NULL);

    /* 8. 404 on unknown endpoint */
    assert(raw_http(port, "GET /api/does-not-exist HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n", resp, 256 * 1024) > 0);
    assert(strstr(resp, "404 Not Found") != NULL);

    free(resp);
    web_stop();
    downloader_shutdown();
    extractor_shutdown();
    http_global_cleanup();
    log_close();

    char cmd[600];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", tmp);
    (void)system(cmd);
    printf("test_web: OK\n");
    return 0;
}
