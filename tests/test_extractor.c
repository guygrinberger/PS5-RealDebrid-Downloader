#ifndef __PROSPERO__
#define _DEFAULT_SOURCE
#endif
#include "config.h"
#include "extractor.h"
#include "http_client.h"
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
#include <sys/stat.h>
#include <unistd.h>

static void make_zip(const char *path, const char *entry_name, const char *content) {
    struct archive *a = archive_write_new();
    assert(a != NULL);
    assert(archive_write_set_format_zip(a) == ARCHIVE_OK);
    assert(archive_write_open_filename(a, path) == ARCHIVE_OK);
    struct archive_entry *e = archive_entry_new();
    archive_entry_set_pathname(e, entry_name);
    archive_entry_set_size(e, (la_int64_t)strlen(content));
    archive_entry_set_filetype(e, AE_IFREG);
    archive_entry_set_perm(e, 0644);
    assert(archive_write_header(a, e) == ARCHIVE_OK);
    assert(archive_write_data(a, content, strlen(content)) == (la_ssize_t)strlen(content));
    archive_entry_free(e);
    archive_write_close(a);
    archive_write_free(a);
}

static void make_targz(const char *path, const char *entry_name, const char *content) {
    struct archive *a = archive_write_new();
    assert(a != NULL);
    assert(archive_write_add_filter_gzip(a) == ARCHIVE_OK);
    assert(archive_write_set_format_pax_restricted(a) == ARCHIVE_OK);
    assert(archive_write_open_filename(a, path) == ARCHIVE_OK);
    struct archive_entry *e = archive_entry_new();
    archive_entry_set_pathname(e, entry_name);
    archive_entry_set_size(e, (la_int64_t)strlen(content));
    archive_entry_set_filetype(e, AE_IFREG);
    archive_entry_set_perm(e, 0644);
    assert(archive_write_header(a, e) == ARCHIVE_OK);
    assert(archive_write_data(a, content, strlen(content)) == (la_ssize_t)strlen(content));
    archive_entry_free(e);
    archive_write_close(a);
    archive_write_free(a);
}

static uint32_t test_crc32(const uint8_t *buf, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= buf[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(crc & 1u));
        }
    }
    return ~crc;
}

static void rar4_append_stored(FILE *f, const char *name, const uint8_t *data, size_t len) {
    size_t nlen = strlen(name);
    uint16_t hsz = (uint16_t)(32 + nlen);
    uint8_t *hdr = calloc(1, hsz);
    assert(hdr != NULL);
    uint32_t fcrc = test_crc32(data, len);
    hdr[2]  = 0x74; /* FILE_HEAD */
    hdr[3]  = 0x00; hdr[4] = 0x80; /* LONG_BLOCK */
    hdr[5]  = (uint8_t)(hsz & 0xFF); hdr[6] = (uint8_t)(hsz >> 8);
    hdr[7]  = (uint8_t)(len & 0xFF); hdr[8] = (uint8_t)((len >> 8) & 0xFF);
    hdr[9]  = (uint8_t)((len >> 16) & 0xFF); hdr[10] = (uint8_t)((len >> 24) & 0xFF);
    memcpy(hdr + 11, hdr + 7, 4); /* UNP_SIZE == PACK_SIZE */
    hdr[15] = 0x03; /* Unix */
    hdr[16] = (uint8_t)(fcrc & 0xFF); hdr[17] = (uint8_t)((fcrc >> 8) & 0xFF);
    hdr[18] = (uint8_t)((fcrc >> 16) & 0xFF); hdr[19] = (uint8_t)((fcrc >> 24) & 0xFF);
    hdr[24] = 20;   /* UNP_VER */
    hdr[25] = 0x30; /* STORE */
    hdr[26] = (uint8_t)(nlen & 0xFF); hdr[27] = (uint8_t)(nlen >> 8);
    hdr[28] = 0xA4; hdr[29] = 0x81; /* 0100644 */
    memcpy(hdr + 32, name, nlen);
    uint32_t hcrc = test_crc32(hdr + 2, (size_t)hsz - 2);
    hdr[0] = (uint8_t)(hcrc & 0xFF);
    hdr[1] = (uint8_t)((hcrc >> 8) & 0xFF);
    assert(fwrite(hdr, 1, hsz, f) == hsz);
    assert(fwrite(data, 1, len, f) == len);
    free(hdr);
}

static void rar4_append_empty_dir(FILE *f) {
    uint8_t hdr[32];
    memset(hdr, 0, sizeof(hdr));
    hdr[2]  = 0x74; /* FILE_HEAD */
    hdr[3]  = 0xE0; hdr[4] = 0x80; /* LHD_DIRECTORY (0xE0) | LONG_BLOCK */
    hdr[5]  = 32;   hdr[6] = 0;    /* HEAD_SIZE = 32 (name_len = 0) */
    hdr[15] = 0x03; /* Unix */
    hdr[24] = 20;
    hdr[25] = 0x30;
    hdr[28] = 0xED; hdr[29] = 0x41; /* 040755 dir */
    uint32_t hcrc = test_crc32(hdr + 2, 30);
    hdr[0] = (uint8_t)(hcrc & 0xFF);
    hdr[1] = (uint8_t)((hcrc >> 8) & 0xFF);
    assert(fwrite(hdr, 1, sizeof(hdr), f) == sizeof(hdr));
}

static void make_rar4_with_inner_zip(const char *rar_path, const char *inner_zip_path) {
    char *zbuf = NULL;
    size_t zlen = 0;
    assert(read_entire_file(inner_zip_path, &zbuf, &zlen, 1024 * 1024) == 0);
    FILE *f = fopen(rar_path, "wb");
    assert(f != NULL);
    const uint8_t mark[7]    = { 0x52, 0x61, 0x72, 0x21, 0x1A, 0x07, 0x00 };
    const uint8_t main_h[13] = { 0xCF, 0x90, 0x73, 0x00, 0x00, 0x0D, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
    const uint8_t end_h[7]   = { 0xC4, 0x3D, 0x7B, 0x00, 0x40, 0x07, 0x00 };
    assert(fwrite(mark, 1, sizeof(mark), f) == sizeof(mark));
    assert(fwrite(main_h, 1, sizeof(main_h), f) == sizeof(main_h));
    const char *pkg_data = "OUTER_RAR4_GAME_PAYLOAD_OK";
    rar4_append_stored(f, "GameFolder/outer_game.pkg", (const uint8_t *)pkg_data, strlen(pkg_data));
    rar4_append_stored(f, "Backports/nested_patch.zip", (const uint8_t *)zbuf, zlen);
    rar4_append_empty_dir(f); /* trailing empty directory header must be skipped cleanly */
    assert(fwrite(end_h, 1, sizeof(end_h), f) == sizeof(end_h));
    fclose(f);
    free(zbuf);
}

typedef struct {
    int            fd;
    volatile int   stop;
    const uint8_t *data;
    size_t         len;
} range_srv_t;

static void *range_srv_thread(void *arg) {
    range_srv_t *s = (range_srv_t *)arg;
    while (!s->stop) {
        int c = accept(s->fd, NULL, NULL);
        if (c < 0) break;
        char req[4096];
        ssize_t n = recv(c, req, sizeof(req) - 1, 0);
        if (n > 0) {
            req[n] = '\0';
            long long start = 0, end = (long long)s->len - 1;
            const char *rng = strstr(req, "Range: bytes=");
            if (!rng) rng = strstr(req, "range: bytes=");
            if (rng) {
                rng += 13;
                if (sscanf(rng, "%lld-%lld", &start, &end) < 1) { start = 0; end = (long long)s->len - 1; }
                if (end >= (long long)s->len) end = (long long)s->len - 1;
                size_t clen = (size_t)(end - start + 1);
                char hdr[512];
                int hn = snprintf(hdr, sizeof(hdr),
                                  "HTTP/1.1 206 Partial Content\r\nAccept-Ranges: bytes\r\n"
                                  "Content-Range: bytes %lld-%lld/%zu\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
                                  start, end, s->len, clen);
                (void)send(c, hdr, (size_t)hn, 0);
                (void)send(c, s->data + start, clen, 0);
            } else {
                char hdr[512];
                int hn = snprintf(hdr, sizeof(hdr),
                                  "HTTP/1.1 200 OK\r\nAccept-Ranges: bytes\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
                                  s->len);
                (void)send(c, hdr, (size_t)hn, 0);
                (void)send(c, s->data, s->len, 0);
            }
        }
        close(c);
    }
    return NULL;
}

static extract_job_t wait_job(int id) {
    extract_job_t j;
    for (int i = 0; i < 200; i++) {
        assert(extractor_get_job(id, &j) == 0);
        if (j.state == EXT_DONE || j.state == EXT_FAILED || j.state == EXT_CANCELLED) return j;
        usleep(20000);
    }
    assert(0 && "extraction timed out");
    return j;
}

int main(void) {
    /* Zip-Slip path checks */
    assert(extractor_entry_path_safe("folder/file.txt") == 1);
    assert(extractor_entry_path_safe("../escape.txt") == 0);
    assert(extractor_entry_path_safe("a/../../escape.txt") == 0);
    assert(extractor_entry_path_safe("/etc/passwd") == 0);
    assert(extractor_entry_path_safe("C:\\Windows\\evil.dll") == 0);

    char tmp[] = "/tmp/ps5rd_ext_XXXXXX";
    assert(mkdtemp(tmp) != NULL);
    const char *roots[1] = { tmp };
    storage_set_roots(roots, 1);
    config_init(tmp, tmp);
    assert(extractor_init() == 0);

    /* 1. ZIP preview + extraction into subfolder + delete_source */
    char zip_path[512];
    snprintf(zip_path, sizeof(zip_path), "%s/my_pack.zip", tmp);
    const char *payload = "Hello PlayStation 5 Real-Debrid Extractor!";
    make_zip(zip_path, "sub/hello.txt", payload);

    archive_entry_info_t *entries = NULL;
    size_t cnt = 0;
    uint64_t total = 0;
    char err[256];
    assert(extractor_list_entries(zip_path, "", &entries, &cnt, &total, err, sizeof(err)) == 0);
    assert(cnt == 1 && strcmp(entries[0].pathname, "sub/hello.txt") == 0 && total == strlen(payload));
    free(entries);

    int id1 = extractor_enqueue(zip_path, tmp, "", 1, 1, err, sizeof(err));
    assert(id1 > 0);
    extract_job_t j1 = wait_job(id1);
    assert(j1.state == EXT_DONE && j1.files_done == 1);

    char out_file[512], *read_buf = NULL;
    snprintf(out_file, sizeof(out_file), "%s/my_pack/sub/hello.txt", tmp);
    assert(read_entire_file(out_file, &read_buf, NULL, 4096) == 0);
    assert(strcmp(read_buf, payload) == 0);
    free(read_buf);
    struct stat st;
    assert(stat(zip_path, &st) != 0); /* delete_source worked */

    /* 2. TAR.GZ extraction */
    char tgz_path[512];
    snprintf(tgz_path, sizeof(tgz_path), "%s/data.tar.gz", tmp);
    make_targz(tgz_path, "readme.md", "TARGZ_OK");
    int id2 = extractor_enqueue(tgz_path, tmp, "", 1, 0, err, sizeof(err));
    assert(id2 > 0);
    extract_job_t j2 = wait_job(id2);
    assert(j2.state == EXT_DONE);
    snprintf(out_file, sizeof(out_file), "%s/data/readme.md", tmp);
    assert(read_entire_file(out_file, &read_buf, NULL, 4096) == 0);
    assert(strcmp(read_buf, "TARGZ_OK") == 0);
    free(read_buf);

    /* 3. Zip-Slip attack archive must FAIL safely */
    char evil_path[512];
    snprintf(evil_path, sizeof(evil_path), "%s/evil.zip", tmp);
    make_zip(evil_path, "../../escaped_file.txt", "BAD");
    int id3 = extractor_enqueue(evil_path, tmp, "", 1, 0, err, sizeof(err));
    assert(id3 > 0);
    extract_job_t j3 = wait_job(id3);
    assert(j3.state == EXT_FAILED && strstr(j3.error, "path traversal") != NULL);

    /* 4. Regression: Stored RAR4 containing an inner ZIP near EOF MUST open as RAR4, NOT ZIP! */
    char inner_zip[512], trap_rar[512];
    snprintf(inner_zip, sizeof(inner_zip), "%s/inner_src.zip", tmp);
    snprintf(trap_rar, sizeof(trap_rar), "%s/game_pack.rar", tmp);
    make_zip(inner_zip, "common/etc/inner_zip_trap.dat", "SHOULD_NOT_HIJACK_RAR4");
    make_rar4_with_inner_zip(trap_rar, inner_zip);

    entries = NULL; cnt = 0; total = 0;
    assert(extractor_list_entries(trap_rar, "", &entries, &cnt, &total, err, sizeof(err)) == 0);
    assert(cnt == 2);
    assert(strcmp(entries[0].pathname, "GameFolder/outer_game.pkg") == 0);
    assert(strcmp(entries[1].pathname, "Backports/nested_patch.zip") == 0);
    free(entries);

    int id4 = extractor_enqueue(trap_rar, tmp, "", 1, 0, err, sizeof(err));
    assert(id4 > 0);
    extract_job_t j4 = wait_job(id4);
    assert(j4.state == EXT_DONE && j4.files_done == 2);
    snprintf(out_file, sizeof(out_file), "%s/game_pack/GameFolder/outer_game.pkg", tmp);
    assert(read_entire_file(out_file, &read_buf, NULL, 4096) == 0);
    assert(strcmp(read_buf, "OUTER_RAR4_GAME_PAYLOAD_OK") == 0);
    free(read_buf);

    /* 5. Remote HTTP Range archive peek (RAR4 with inner ZIP -> sees real RAR4 entries!) */
    char *rar_bytes = NULL;
    size_t rar_len = 0;
    assert(read_entire_file(trap_rar, &rar_bytes, &rar_len, 1024 * 1024) == 0);

    range_srv_t rsrv = { .fd = socket(AF_INET, SOCK_STREAM, 0), .stop = 0, .data = (const uint8_t *)rar_bytes, .len = rar_len };
    int on = 1;
    setsockopt(rsrv.fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    struct sockaddr_in sa = {0};
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(rsrv.fd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
    assert(listen(rsrv.fd, 8) == 0);
    socklen_t sl = sizeof(sa);
    assert(getsockname(rsrv.fd, (struct sockaddr *)&sa, &sl) == 0);
    pthread_t rthr;
    assert(pthread_create(&rthr, NULL, range_srv_thread, &rsrv) == 0);

    char rurl[128], rfmt[64] = {0};
    snprintf(rurl, sizeof(rurl), "http://127.0.0.1:%d/game_pack.rar", ntohs(sa.sin_port));
    int rpartial = 0;
    entries = NULL; cnt = 0; total = 0;
    assert(extractor_list_remote_url(rurl, "", "", &entries, &cnt, &total, &rpartial, rfmt, sizeof(rfmt), err, sizeof(err)) == 0);
    assert(cnt == 2 && rpartial == 0);
    assert(strcmp(entries[0].pathname, "GameFolder/outer_game.pkg") == 0);
    assert(strcmp(entries[1].pathname, "Backports/nested_patch.zip") == 0);
    free(entries);

    rsrv.stop = 1;
    shutdown(rsrv.fd, SHUT_RDWR);
    close(rsrv.fd);
    pthread_join(rthr, NULL);
    free(rar_bytes);
    http_global_cleanup();

    /* 6. Multi-buffer (> 9 MiB) async double-buffered writer SHA-256 integrity test */
    size_t big_sz = 9 * 1024 * 1024 + 1234;
    uint8_t *big_buf = malloc(big_sz);
    assert(big_buf != NULL);
    for (size_t i = 0; i < big_sz; i++) big_buf[i] = (uint8_t)((i * 73 + 11) & 0xFF);
    char want_big_sha[65];
    sha256_bytes(big_buf, big_sz, want_big_sha);

    char big_zip[512];
    snprintf(big_zip, sizeof(big_zip), "%s/big_async.zip", tmp);
    struct archive *ba = archive_write_new();
    assert(ba != NULL);
    assert(archive_write_set_format_zip(ba) == ARCHIVE_OK);
    assert(archive_write_set_format_option(ba, "zip", "compression", "store") == ARCHIVE_OK);
    assert(archive_write_open_filename(ba, big_zip) == ARCHIVE_OK);
    struct archive_entry *be = archive_entry_new();
    archive_entry_set_pathname(be, "payload/big.bin");
    archive_entry_set_size(be, (la_int64_t)big_sz);
    archive_entry_set_filetype(be, AE_IFREG);
    archive_entry_set_perm(be, 0644);
    assert(archive_write_header(ba, be) == ARCHIVE_OK);
    assert(archive_write_data(ba, big_buf, big_sz) == (la_ssize_t)big_sz);
    archive_entry_free(be);
    archive_write_close(ba);
    archive_write_free(ba);
    free(big_buf);

    int id6 = extractor_enqueue(big_zip, tmp, "", 1, 0, err, sizeof(err));
    assert(id6 > 0);
    extract_job_t j6 = wait_job(id6);
    assert(j6.state == EXT_DONE && j6.files_done == 1 && j6.bytes_done == big_sz);
    snprintf(out_file, sizeof(out_file), "%s/big_async/payload/big.bin", tmp);
    char got_big_sha[65];
    assert(sha256_file(out_file, got_big_sha, NULL) == 0);
    assert(strcmp(got_big_sha, want_big_sha) == 0);

    extractor_shutdown();
    char cmd[600];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", tmp);
    (void)system(cmd);
    printf("test_extractor: OK\n");
    return 0;
}
