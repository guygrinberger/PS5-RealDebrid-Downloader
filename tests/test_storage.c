#ifndef __PROSPERO__
#define _DEFAULT_SOURCE
#endif
#include "storage.h"
#include "util.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(void) {
    char tmp[] = "/tmp/ps5rd_storage_XXXXXX";
    assert(mkdtemp(tmp) != NULL);

    const char *roots[1] = { tmp };
    storage_set_roots(roots, 1);

    storage_drive_t drives[4];
    int nd = storage_list_drives(drives, 4);
    assert(nd == 1);
    assert(strcmp(drives[0].path, tmp) == 0);
    assert(drives[0].total_bytes > 0);
    assert(drives[0].writable == 1);

    /* Traversal blocking */
    char out[STORAGE_PATH_MAX];
    assert(storage_resolve_target("/etc/passwd", out, sizeof(out)) != 0);
    char bad[1024];
    snprintf(bad, sizeof(bad), "%s/../../etc/passwd", tmp);
    assert(storage_resolve_target(bad, out, sizeof(out)) != 0);

    /* mkdir + rename + delete */
    char sub[512], sub2[512], err[128];
    snprintf(sub, sizeof(sub), "%s/games/sub1", tmp);
    assert(storage_mkdir(sub, err, sizeof(err)) == 0);
    snprintf(sub2, sizeof(sub2), "%s/games/sub2", tmp);
    assert(storage_rename(sub, sub2, err, sizeof(err)) == 0);

    /* Create synthetic PS5 PKG (FIH wrapper -> CNT at 0x100) */
    char pkgpath[1024];
    snprintf(pkgpath, sizeof(pkgpath), "%s/test.pkg", sub2);
    unsigned char buf[0x200];
    memset(buf, 0, sizeof(buf));
    memcpy(buf, "\x7f" "FIH", 4);
    buf[0x58] = 0x00; buf[0x59] = 0x01; /* little-endian 0x100 */
    memcpy(buf + 0x100, "\x7f" "CNT", 4);
    memcpy(buf + 0x140, "UP0001-PPSA12345_00-TESTHOMEBREW0001", 36);
    assert(write_file_atomic(pkgpath, buf, sizeof(buf)) == 0);

    pkg_header_info_t info;
    assert(storage_inspect_pkg(pkgpath, &info) == 0);
    assert(info.valid == 1);
    assert(strcmp(info.format, "PS5 PKG") == 0);
    assert(strcmp(info.title_id, "PPSA12345") == 0);
    assert(strcmp(info.content_id, "UP0001-PPSA12345_00-TESTHOMEBREW0001") == 0);

    /* List dir */
    storage_entry_t *entries = NULL;
    size_t count = 0;
    assert(storage_list_dir(sub2, &entries, &count) == 0);
    assert(count == 1 && entries[0].is_pkg == 1);
    free(entries);

    /* Refuse to delete mount root */
    assert(storage_delete(tmp, err, sizeof(err)) != 0);
    /* Delete child folder recursively */
    char games[1024];
    snprintf(games, sizeof(games), "%s/games", tmp);
    assert(storage_delete(games, err, sizeof(err)) == 0);

    rmdir(tmp);
    printf("test_storage: OK\n");
    return 0;
}
