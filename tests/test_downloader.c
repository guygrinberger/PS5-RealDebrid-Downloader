#ifndef __PROSPERO__
#define _DEFAULT_SOURCE
#endif
#include "config.h"
#include "downloader.h"
#include "extractor.h"
#include "http_client.h"
#include "realdebrid.h"
#include "storage.h"
#include "util.h"
#include <archive.h>
#include <archive_entry.h>
#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static volatile int g_stop = 0;
static int g_srv_fd = -1;
static int g_port = 0;
static unsigned char *g_big_data = NULL;
static size_t g_big_len = 2 * 1024 * 1024 + 1337; /* > 2 MiB to trigger 8-conn segmented download */
static unsigned char *g_steal_data = NULL;
static size_t g_steal_len = 12 * 1024 * 1024 + 777; /* 12 MiB to test dynamic work-stealing + resume split */
static unsigned char *g_zip_data = NULL;
static size_t g_zip_len = 0;
static int g_tor_selected = 0;

static void send_all_buf(int fd, const void *buf, size_t len) {
    const char *p = (const char *)buf;
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, p + off, len - off, 0);
        if (n <= 0) break;
        off += (size_t)n;
    }
}

static void *conn_handler(void *arg) {
    int c = (int)(intptr_t)arg;
    char req[4096];
    ssize_t n = recv(c, req, sizeof(req) - 1, 0);
    if (n <= 0) { close(c); return NULL; }
    req[n] = '\0';

    char hdr[1024];
    if (strstr(req, "POST /rest/1.0/unrestrict/link ")) {
        char body[512];
        snprintf(body, sizeof(body),
                 "{\"id\":\"RD1\",\"filename\":\"game_pack.zip\",\"filesize\":%zu,\"host\":\"real-debrid.com\","
                 "\"chunks\":8,\"download\":\"http://127.0.0.1:%d/files/game_pack.zip\"}",
                 g_zip_len, g_port);
        int hn = snprintf(hdr, sizeof(hdr),
                          "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
                          strlen(body));
        send_all_buf(c, hdr, (size_t)hn);
        send_all_buf(c, body, strlen(body));
    } else if (strstr(req, "POST /rest/1.0/torrents/addMagnet ")) {
        const char *body = "{\"id\":\"TMAG1\"}";
        int hn = snprintf(hdr, sizeof(hdr), "HTTP/1.1 201 Created\r\nContent-Type: application/json\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n", strlen(body));
        send_all_buf(c, hdr, (size_t)hn);
        send_all_buf(c, body, strlen(body));
    } else if (strstr(req, "POST /rest/1.0/torrents/selectFiles/TMAG1 ")) {
        g_tor_selected = 1;
        const char *resp = "HTTP/1.1 204 No Content\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        send_all_buf(c, resp, strlen(resp));
    } else if (strstr(req, "GET /rest/1.0/torrents/info/TMAG1 ")) {
        char body[512];
        if (!g_tor_selected) {
            snprintf(body, sizeof(body), "{\"id\":\"TMAG1\",\"filename\":\"mag.zip\",\"status\":\"waiting_files_selection\",\"progress\":0,\"links\":[]}");
        } else {
            snprintf(body, sizeof(body), "{\"id\":\"TMAG1\",\"filename\":\"mag.zip\",\"status\":\"downloaded\",\"progress\":100,\"links\":[\"https://real-debrid.com/d/MAGLINK\"]}");
        }
        int hn = snprintf(hdr, sizeof(hdr), "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n", strlen(body));
        send_all_buf(c, hdr, (size_t)hn);
        send_all_buf(c, body, strlen(body));
    } else if (strstr(req, "GET /files/big.bin ")) {
        /* Supports HTTP Range for multi-connection segmented transfer */
        const char *rng = strstr(req, "Range: bytes=");
        if (!rng) rng = strstr(req, "range: bytes=");
        if (rng) {
            long long s = 0, e = (long long)g_big_len - 1;
            rng += 13;
            if (sscanf(rng, "%lld-%lld", &s, &e) < 1) { s = 0; e = (long long)g_big_len - 1; }
            if (e >= (long long)g_big_len) e = (long long)g_big_len - 1;
            size_t len = (size_t)(e - s + 1);
            int hn = snprintf(hdr, sizeof(hdr),
                              "HTTP/1.1 206 Partial Content\r\nAccept-Ranges: bytes\r\n"
                              "Content-Range: bytes %lld-%lld/%zu\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
                              s, e, g_big_len, len);
            send_all_buf(c, hdr, (size_t)hn);
            send_all_buf(c, g_big_data + s, len);
        } else {
            int hn = snprintf(hdr, sizeof(hdr),
                              "HTTP/1.1 200 OK\r\nAccept-Ranges: bytes\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
                              g_big_len);
            send_all_buf(c, hdr, (size_t)hn);
            send_all_buf(c, g_big_data, g_big_len);
        }
    } else if (strstr(req, "GET /files/steal.bin ") || strstr(req, "GET /files/resume_fast.bin ")) {
        int slow_first = (strstr(req, "GET /files/steal.bin ") != NULL);
        const char *rng = strstr(req, "Range: bytes=");
        if (!rng) rng = strstr(req, "range: bytes=");
        if (rng) {
            long long s = 0, e = (long long)g_steal_len - 1;
            rng += 13;
            if (sscanf(rng, "%lld-%lld", &s, &e) < 1) { s = 0; e = (long long)g_steal_len - 1; }
            if (e >= (long long)g_steal_len) e = (long long)g_steal_len - 1;
            size_t len = (size_t)(e - s + 1);
            int hn = snprintf(hdr, sizeof(hdr),
                              "HTTP/1.1 206 Partial Content\r\nAccept-Ranges: bytes\r\n"
                              "Content-Range: bytes %lld-%lld/%zu\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
                              s, e, g_steal_len, len);
            send_all_buf(c, hdr, (size_t)hn);
            if (slow_first && s == 0 && len > 1024) {
                /* Throttle the first worker so faster workers deterministically steal its back half */
                size_t off = 0;
                while (off < len) {
                    size_t chunk = (len - off) > 32768 ? 32768 : (len - off);
                    ssize_t wr = send(c, g_steal_data + s + off, chunk, MSG_NOSIGNAL);
                    if (wr <= 0) break;
                    off += (size_t)wr;
                    usleep(1500);
                }
            } else {
                send_all_buf(c, g_steal_data + s, len);
            }
        } else {
            int hn = snprintf(hdr, sizeof(hdr),
                              "HTTP/1.1 200 OK\r\nAccept-Ranges: bytes\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
                              g_steal_len);
            send_all_buf(c, hdr, (size_t)hn);
            send_all_buf(c, g_steal_data, g_steal_len);
        }
    } else if (strstr(req, "GET /files/game_pack.zip ")) {
        /* No Accept-Ranges: exercises single-stream fallback + auto-extract */
        int hn = snprintf(hdr, sizeof(hdr),
                          "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
                          g_zip_len);
        send_all_buf(c, hdr, (size_t)hn);
        send_all_buf(c, g_zip_data, g_zip_len);
    } else {
        const char *resp = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        send_all_buf(c, resp, strlen(resp));
    }
    close(c);
    return NULL;
}

static void *srv_thread(void *arg) {
    (void)arg;
    while (!g_stop) {
        int c = accept(g_srv_fd, NULL, NULL);
        if (c < 0) break;
        pthread_t t;
        if (pthread_create(&t, NULL, conn_handler, (void *)(intptr_t)c) == 0) pthread_detach(t);
        else close(c);
    }
    return NULL;
}

static dl_job_snapshot_t wait_dl(int id) {
    dl_job_snapshot_t s;
    for (int i = 0; i < 400; i++) {
        assert(downloader_get_job(id, &s) == 0);
        if (s.state == DL_DONE || s.state == DL_FAILED || s.state == DL_CANCELLED) return s;
        usleep(25000);
    }
    assert(0 && "download timed out");
    return s;
}

int main(void) {
    /* Generate deterministic 2+ MiB and 12+ MiB binary files */
    g_big_data = malloc(g_big_len);
    assert(g_big_data != NULL);
    for (size_t i = 0; i < g_big_len; i++) g_big_data[i] = (unsigned char)((i * 31 + 7) & 0xFF);
    char expected_sha[65];
    sha256_bytes(g_big_data, g_big_len, expected_sha);

    g_steal_data = malloc(g_steal_len);
    assert(g_steal_data != NULL);
    for (size_t i = 0; i < g_steal_len; i++) g_steal_data[i] = (unsigned char)((i * 131 + 19) & 0xFF);
    char expected_steal_sha[65];
    sha256_bytes(g_steal_data, g_steal_len, expected_steal_sha);

    char tmp[] = "/tmp/ps5rd_dl_XXXXXX";
    assert(mkdtemp(tmp) != NULL);

    /* Create real zip file in memory */
    char tmp_zip[512];
    snprintf(tmp_zip, sizeof(tmp_zip), "%s/src.zip", tmp);
    struct archive *a = archive_write_new();
    archive_write_set_format_zip(a);
    archive_write_open_filename(a, tmp_zip);
    struct archive_entry *e = archive_entry_new();
    const char *ztxt = "EXTRACTED_FROM_REAL_DEBRID_ARCHIVE_OK";
    archive_entry_set_pathname(e, "inner/payload.txt");
    archive_entry_set_size(e, (la_int64_t)strlen(ztxt));
    archive_entry_set_filetype(e, AE_IFREG);
    archive_entry_set_perm(e, 0644);
    archive_write_header(a, e);
    archive_write_data(a, ztxt, strlen(ztxt));
    archive_entry_free(e);
    archive_write_close(a);
    archive_write_free(a);
    char *zbuf = NULL;
    assert(read_entire_file(tmp_zip, &zbuf, &g_zip_len, 1024 * 1024) == 0);
    g_zip_data = (unsigned char *)zbuf;
    unlink(tmp_zip);

    /* Start mock server */
    g_srv_fd = socket(AF_INET, SOCK_STREAM, 0);
    int on = 1;
    setsockopt(g_srv_fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    struct sockaddr_in sa = {0};
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(g_srv_fd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
    assert(listen(g_srv_fd, 32) == 0);
    socklen_t sl = sizeof(sa);
    assert(getsockname(g_srv_fd, (struct sockaddr *)&sa, &sl) == 0);
    g_port = ntohs(sa.sin_port);
    pthread_t sthr;
    assert(pthread_create(&sthr, NULL, srv_thread, NULL) == 0);

    /* Initialize app engines */
    const char *roots[1] = { tmp };
    storage_set_roots(roots, 1);
    config_init(tmp, tmp);
    char err[256];
    assert(config_update_from_json("{\"rd_api_key\":\"TESTKEY\",\"connections\":8,\"auto_extract\":true,\"notify_ps5\":false}", err, sizeof(err)) == 0);

    char rd_base[128];
    snprintf(rd_base, sizeof(rd_base), "http://127.0.0.1:%d/rest/1.0", g_port);
    rd_set_base_url(rd_base);

    assert(extractor_init() == 0);
    assert(downloader_init(tmp) == 0);

    /* Test 1: 8-connection segmented download + exact SHA-256 verification */
    char big_url[256];
    snprintf(big_url, sizeof(big_url), "http://127.0.0.1:%d/files/big.bin", g_port);
    dl_add_opts_t opts = { .auto_extract = 0, .delete_after_extract = 0, .extract_subfolder = 1, .bypass_rd = 1, .connections = 8 };
    str_copy(opts.dest_dir, sizeof(opts.dest_dir), tmp);
    int id1 = downloader_add_url(big_url, &opts, err, sizeof(err));
    assert(id1 > 0);
    dl_job_snapshot_t s1 = wait_dl(id1);
    assert(s1.state == DL_DONE);
    assert(s1.num_segments == 8);
    assert(s1.bytes_done == g_big_len);

    char actual_sha[65];
    assert(sha256_file(s1.final_path, actual_sha, NULL) == 0);
    assert(strcmp(actual_sha, expected_sha) == 0);

    /* Test 2: Real-Debrid link -> unrestrict -> download -> auto-extract ZIP -> verify inner file */
    dl_add_opts_t opts2 = { .auto_extract = 1, .delete_after_extract = 0, .extract_subfolder = 1, .bypass_rd = 0, .connections = 4 };
    str_copy(opts2.dest_dir, sizeof(opts2.dest_dir), tmp);
    int id2 = downloader_add_url("https://real-debrid.com/d/TESTZIP", &opts2, err, sizeof(err));
    assert(id2 > 0);
    dl_job_snapshot_t s2 = wait_dl(id2);
    assert(s2.state == DL_DONE && s2.extract_job_id > 0);

    extract_job_t ej;
    for (int i = 0; i < 200; i++) {
        assert(extractor_get_job(s2.extract_job_id, &ej) == 0);
        if (ej.state == EXT_DONE || ej.state == EXT_FAILED) break;
        usleep(20000);
    }
    assert(ej.state == EXT_DONE);
    char ext_file[512], *ebuf = NULL;
    snprintf(ext_file, sizeof(ext_file), "%s/game_pack/inner/payload.txt", tmp);
    assert(read_entire_file(ext_file, &ebuf, NULL, 4096) == 0);
    assert(strcmp(ebuf, ztxt) == 0);
    free(ebuf);

    /* Test 3: Magnet link -> RD cloud selection -> download -> auto-extract */
    int id3 = downloader_add_url("magnet:?xt=urn:btih:1234567890abcdef", &opts2, err, sizeof(err));
    assert(id3 > 0);
    dl_job_snapshot_t s3 = wait_dl(id3);
    assert(s3.state == DL_DONE);

    /* Test 4: Dynamic segment work-stealing (slow straggler stolen mid-flight -> exact SHA-256) */
    char steal_url[256];
    snprintf(steal_url, sizeof(steal_url), "http://127.0.0.1:%d/files/steal.bin", g_port);
    dl_add_opts_t opts4 = { .auto_extract = 0, .delete_after_extract = 0, .extract_subfolder = 1, .bypass_rd = 1, .connections = 2 };
    str_copy(opts4.dest_dir, sizeof(opts4.dest_dir), tmp);
    int id4 = downloader_add_url(steal_url, &opts4, err, sizeof(err));
    assert(id4 > 0);
    dl_job_snapshot_t s4 = wait_dl(id4);
    assert(s4.state == DL_DONE);
    assert(s4.num_segments >= 3); /* worker 1 stole half of slow worker 0's segment! */
    assert(s4.bytes_done == g_steal_len);
    char steal_sha[65];
    assert(sha256_file(s4.final_path, steal_sha, NULL) == 0);
    assert(strcmp(steal_sha, expected_steal_sha) == 0);

    /* Test 5: Resume re-splitting (1-segment partial .rdmeta resumed in Auto mode -> scales up!) */
    char part5[512], meta5[512], meta_json[256];
    snprintf(part5, sizeof(part5), "%s/resume_test.bin.rdpart", tmp);
    snprintf(meta5, sizeof(meta5), "%s/resume_test.bin.rdmeta", tmp);
    size_t pre_done = 1024 * 1024;
    FILE *pf = fopen(part5, "wb");
    assert(pf != NULL);
    assert(fwrite(g_steal_data, 1, pre_done, pf) == pre_done);
    assert(fseeko(pf, (off_t)(g_steal_len - 1), SEEK_SET) == 0);
    assert(fputc(0, pf) != EOF);
    fclose(pf);
    snprintf(meta_json, sizeof(meta_json), "{\"total\":%zu,\"segs\":[[0,%zu,%zu,0]]}",
             g_steal_len, g_steal_len - 1, pre_done);
    assert(write_file_atomic(meta5, meta_json, strlen(meta_json)) == 0);

    char resume_url[256];
    snprintf(resume_url, sizeof(resume_url), "http://127.0.0.1:%d/files/resume_fast.bin", g_port);
    dl_add_opts_t opts5 = { .auto_extract = 0, .delete_after_extract = 0, .extract_subfolder = 1, .bypass_rd = 1, .connections = 0 };
    str_copy(opts5.dest_dir, sizeof(opts5.dest_dir), tmp);
    str_copy(opts5.filename, sizeof(opts5.filename), "resume_test.bin");
    int id5 = downloader_add_url(resume_url, &opts5, err, sizeof(err));
    assert(id5 > 0);
    dl_job_snapshot_t s5 = wait_dl(id5);
    assert(s5.state == DL_DONE);
    assert(s5.auto_mode == 1);
    assert(s5.num_segments >= 2); /* 1-segment resume automatically split across Auto workers */
    assert(s5.bytes_done == g_steal_len);
    char resume_sha[65];
    assert(sha256_file(s5.final_path, resume_sha, NULL) == 0);
    assert(strcmp(resume_sha, expected_steal_sha) == 0);

    downloader_shutdown();
    extractor_shutdown();
    g_stop = 1;
    shutdown(g_srv_fd, SHUT_RDWR);
    close(g_srv_fd);
    pthread_join(sthr, NULL);
    http_global_cleanup();
    free(g_big_data);
    free(g_steal_data);
    free(g_zip_data);

    char cmd[600];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", tmp);
    (void)system(cmd);
    printf("test_downloader: OK\n");
    return 0;
}
