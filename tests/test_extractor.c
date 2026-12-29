#ifndef __PROSPERO__
#define _DEFAULT_SOURCE
#endif
#include "config.h"
#include "extractor.h"
#include "storage.h"
#include "util.h"
#include <archive.h>
#include <archive_entry.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

    extractor_shutdown();
    char cmd[600];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", tmp);
    (void)system(cmd);
    printf("test_extractor: OK\n");
    return 0;
}
