#pragma once

#include <stddef.h>
#include <stdint.h>

#define STORAGE_PATH_MAX   1024
#define STORAGE_MAX_DRIVES 16

typedef struct {
    char     path[STORAGE_PATH_MAX];
    char     label[64];
    char     kind[16];     /* "internal", "extended", "usb", "host" */
    uint64_t total_bytes;
    uint64_t free_bytes;
    int      writable;
} storage_drive_t;

typedef struct {
    char     name[256];
    char     path[STORAGE_PATH_MAX];
    int      is_dir;
    int      is_archive;
    int      is_pkg;
    uint64_t size;
    int64_t  mtime;
} storage_entry_t;

typedef struct {
    int      valid;
    char     format[16];     /* "PS5 PKG" or "PS4 PKG" */
    char     content_id[64]; /* e.g. UP0001-PPSA01234_00-GAME000000000000 */
    char     title_id[16];   /* e.g. PPSA01234 or CUSA01234 */
    uint64_t file_size;
} pkg_header_info_t;

/* Configure custom allowed roots (used by host mode & unit tests). Pass n=0 to restore PS5 defaults. */
void storage_set_roots(const char *const *roots, int n);
const char *storage_default_root(void);

/* Lists currently mounted Sony PS5 drives (/data, /mnt/ext0..1, /mnt/usb0..7) or configured host roots. */
int  storage_list_drives(storage_drive_t *out, int max_drives);

/* Validates that `path` is inside an allowed mounted root (blocking traversal). */
int  storage_resolve_existing(const char *path, char *resolved_out, size_t cap);
/* Validates a target path whose leaf (or intermediate dirs) may not yet exist. */
int  storage_resolve_target(const char *path, char *resolved_out, size_t cap);

int  storage_free_space(const char *path, uint64_t *free_bytes, uint64_t *total_bytes);
int  storage_list_dir(const char *dir_path, storage_entry_t **out_entries, size_t *out_count);
int  storage_mkdir(const char *dir_path, char *err_out, size_t err_cap);
int  storage_rename(const char *from_path, const char *to_path, char *err_out, size_t err_cap);
int  storage_delete(const char *path, char *err_out, size_t err_cap);

/* Inspects a .pkg file header (PS4 CNT / PS5 FIH/LIH wrapper). */
int  storage_inspect_pkg(const char *pkg_path, pkg_header_info_t *out);
