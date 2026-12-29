#ifndef __PROSPERO__
#define _DEFAULT_SOURCE
#endif
#include "storage.h"
#include "util.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#ifdef __PROSPERO__
#include <sys/mount.h>
#include <sys/param.h>
#endif

static const char *const PS5_DEFAULT_ROOTS[] = {
    "/data",
    "/mnt/ext0", "/mnt/ext1",
    "/mnt/usb0", "/mnt/usb1", "/mnt/usb2", "/mnt/usb3",
    "/mnt/usb4", "/mnt/usb5", "/mnt/usb6", "/mnt/usb7"
};

static pthread_mutex_t g_st_mx = PTHREAD_MUTEX_INITIALIZER;
static char            g_roots[STORAGE_MAX_DRIVES][STORAGE_PATH_MAX];
static int             g_nroots = -1;

static void ensure_roots_locked(void) {
    if (g_nroots >= 0) return;
    g_nroots = 0;
    int n = (int)(sizeof(PS5_DEFAULT_ROOTS) / sizeof(PS5_DEFAULT_ROOTS[0]));
    for (int i = 0; i < n && g_nroots < STORAGE_MAX_DRIVES; i++) {
        str_copy(g_roots[g_nroots++], STORAGE_PATH_MAX, PS5_DEFAULT_ROOTS[i]);
    }
}

void storage_set_roots(const char *const *roots, int n) {
    pthread_mutex_lock(&g_st_mx);
    if (!roots || n <= 0) {
        g_nroots = -1;
        ensure_roots_locked();
    } else {
        g_nroots = 0;
        for (int i = 0; i < n && g_nroots < STORAGE_MAX_DRIVES; i++) {
            if (roots[i] && roots[i][0]) {
                str_copy(g_roots[g_nroots], STORAGE_PATH_MAX, roots[i]);
                size_t len = strlen(g_roots[g_nroots]);
                while (len > 1 && g_roots[g_nroots][len - 1] == '/') g_roots[g_nroots][--len] = '\0';
                g_nroots++;
            }
        }
    }
    pthread_mutex_unlock(&g_st_mx);
}

const char *storage_default_root(void) {
    pthread_mutex_lock(&g_st_mx);
    ensure_roots_locked();
    const char *r = g_nroots > 0 ? g_roots[0] : "/data";
    pthread_mutex_unlock(&g_st_mx);
    return r;
}

static int root_is_mounted(const char *root) {
    struct stat st;
    if (stat(root, &st) != 0 || !S_ISDIR(st.st_mode)) return 0;
#ifdef __PROSPERO__
    if (strcmp(root, "/data") != 0) {
        struct statfs sf;
        if (statfs(root, &sf) != 0 || strcmp(sf.f_mntonname, root) != 0) return 0;
    }
#endif
    return 1;
}

static int path_inside(const char *path, const char *root) {
    size_t n = strlen(root);
    if (n == 1 && root[0] == '/') return path[0] == '/';
    if (n > 1 && root[n - 1] == '/') n--;
    return strncmp(path, root, n) == 0 && (path[n] == '\0' || path[n] == '/');
}

static void classify_drive(const char *root, char *label, size_t lcap, char *kind, size_t kcap) {
    if (strcmp(root, "/data") == 0) {
        str_copy(label, lcap, "PS5 Internal SSD (/data)");
        str_copy(kind, kcap, "internal");
    } else if (strncmp(root, "/mnt/ext", 8) == 0) {
        snprintf(label, lcap, "M.2 / Extended Storage (%s)", root);
        str_copy(kind, kcap, "extended");
    } else if (strncmp(root, "/mnt/usb", 8) == 0) {
        snprintf(label, lcap, "USB Drive %s (%s)", root + 8, root);
        str_copy(kind, kcap, "usb");
    } else {
        snprintf(label, lcap, "Storage (%s)", root);
        str_copy(kind, kcap, "host");
    }
}

int storage_free_space(const char *path, uint64_t *free_bytes, uint64_t *total_bytes) {
    if (free_bytes)  *free_bytes  = 0;
    if (total_bytes) *total_bytes = 0;
    if (!path || !*path) return -1;

    char probe[STORAGE_PATH_MAX];
    str_copy(probe, sizeof(probe), path);
    struct stat st;
    while (stat(probe, &st) != 0) {
        char *slash = strrchr(probe, '/');
        if (!slash || slash == probe) {
            str_copy(probe, sizeof(probe), "/");
            break;
        }
        *slash = '\0';
    }
    struct statvfs sv;
    if (statvfs(probe, &sv) != 0) return -1;
    uint64_t bsize = sv.f_frsize ? (uint64_t)sv.f_frsize : (uint64_t)sv.f_bsize;
    if (free_bytes)  *free_bytes  = (uint64_t)sv.f_bavail * bsize;
    if (total_bytes) *total_bytes = (uint64_t)sv.f_blocks * bsize;
    return 0;
}

int storage_list_drives(storage_drive_t *out, int max_drives) {
    if (!out || max_drives <= 0) return 0;
    pthread_mutex_lock(&g_st_mx);
    ensure_roots_locked();
    int count = 0;
    for (int i = 0; i < g_nroots && count < max_drives; i++) {
        if (!root_is_mounted(g_roots[i])) continue;
        storage_drive_t *d = &out[count];
        memset(d, 0, sizeof(*d));
        str_copy(d->path, sizeof(d->path), g_roots[i]);
        classify_drive(g_roots[i], d->label, sizeof(d->label), d->kind, sizeof(d->kind));
        storage_free_space(g_roots[i], &d->free_bytes, &d->total_bytes);
        d->writable = (access(g_roots[i], W_OK) == 0) ? 1 : 0;
        count++;
    }
    pthread_mutex_unlock(&g_st_mx);
    return count;
}

static int is_within_any_root_locked(const char *resolved) {
    ensure_roots_locked();
    char *rbuf = malloc(PATH_MAX);
    if (!rbuf) return 0;
    int found = 0;
    for (int i = 0; i < g_nroots; i++) {
        if (!root_is_mounted(g_roots[i])) continue;
        if (!realpath(g_roots[i], rbuf)) continue;
        if (path_inside(resolved, rbuf)) { found = 1; break; }
    }
    free(rbuf);
    return found;
}

int storage_resolve_existing(const char *path, char *resolved_out, size_t cap) {
    if (!path || !*path || !resolved_out || cap == 0) return -1;
    char *real = malloc(PATH_MAX);
    if (!real) return -1;
    if (!realpath(path, real)) { free(real); return -1; }
    pthread_mutex_lock(&g_st_mx);
    int ok = is_within_any_root_locked(real);
    pthread_mutex_unlock(&g_st_mx);
    if (!ok) { free(real); return -1; }
    str_copy(resolved_out, cap, real);
    free(real);
    return 0;
}

/* Rejects any path segment that is ".." and ensures the deepest existing ancestor is inside an allowed root. */
int storage_resolve_target(const char *path, char *resolved_out, size_t cap) {
    if (!path || path[0] != '/' || !resolved_out || cap == 0) return -1;
    if (strlen(path) >= STORAGE_PATH_MAX) return -1;

    /* Walk components to reject ".." traversal segments */
    const char *p = path;
    while (*p) {
        while (*p == '/') p++;
        const char *seg = p;
        while (*p && *p != '/') p++;
        size_t slen = (size_t)(p - seg);
        if (slen == 2 && seg[0] == '.' && seg[1] == '.') return -1;
    }

    /* Fast path: already exists */
    if (storage_resolve_existing(path, resolved_out, cap) == 0) return 0;

    /* Walk upward until we find an existing ancestor */
    char ancestor[STORAGE_PATH_MAX];
    char tail[STORAGE_PATH_MAX];
    str_copy(ancestor, sizeof(ancestor), path);
    size_t alen = strlen(ancestor);
    while (alen > 1 && ancestor[alen - 1] == '/') ancestor[--alen] = '\0';

    tail[0] = '\0';
    struct stat st;
    while (stat(ancestor, &st) != 0) {
        char *slash = strrchr(ancestor, '/');
        if (!slash || slash == ancestor) return -1;
        char new_tail[STORAGE_PATH_MAX];
        if (tail[0]) snprintf(new_tail, sizeof(new_tail), "%s/%s", slash + 1, tail);
        else str_copy(new_tail, sizeof(new_tail), slash + 1);
        str_copy(tail, sizeof(tail), new_tail);
        *slash = '\0';
    }

    char anc_real[PATH_MAX];
    if (storage_resolve_existing(ancestor, anc_real, sizeof(anc_real)) != 0) return -1;
    if (tail[0]) {
        if (strcmp(anc_real, "/") == 0) snprintf(resolved_out, cap, "/%s", tail);
        else snprintf(resolved_out, cap, "%s/%s", anc_real, tail);
    } else {
        str_copy(resolved_out, cap, anc_real);
    }
    return 0;
}

static int cmp_entries(const void *a, const void *b) {
    const storage_entry_t *ea = (const storage_entry_t *)a;
    const storage_entry_t *eb = (const storage_entry_t *)b;
    if (ea->is_dir != eb->is_dir) return eb->is_dir - ea->is_dir;
    return strcasecmp(ea->name, eb->name);
}

int storage_list_dir(const char *dir_path, storage_entry_t **out_entries, size_t *out_count) {
    *out_entries = NULL;
    *out_count   = 0;

    char resolved[STORAGE_PATH_MAX];
    if (storage_resolve_existing(dir_path, resolved, sizeof(resolved)) != 0) return -1;

    DIR *d = opendir(resolved);
    if (!d) return -1;

    size_t cap = 64, len = 0;
    storage_entry_t *arr = calloc(cap, sizeof(*arr));
    if (!arr) { closedir(d); return -1; }

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        if (len == cap) {
            if (cap >= 4096) break;
            cap *= 2;
            storage_entry_t *na = realloc(arr, cap * sizeof(*na));
            if (!na) { free(arr); closedir(d); return -1; }
            arr = na;
        }
        storage_entry_t *e = &arr[len];
        memset(e, 0, sizeof(*e));
        str_copy(e->name, sizeof(e->name), ent->d_name);
        if (strcmp(resolved, "/") == 0) snprintf(e->path, sizeof(e->path), "/%s", ent->d_name);
        else snprintf(e->path, sizeof(e->path), "%s/%s", resolved, ent->d_name);

        struct stat st;
        if (stat(e->path, &st) == 0) {
            e->is_dir = S_ISDIR(st.st_mode) ? 1 : 0;
            e->size   = e->is_dir ? 0 : (uint64_t)st.st_size;
            e->mtime  = (int64_t)st.st_mtime;
        }
        if (!e->is_dir) {
            e->is_archive = is_archive_filename(e->name);
            e->is_pkg     = str_iends_with(e->name, ".pkg");
        }
        len++;
    }
    closedir(d);
    if (len > 1) qsort(arr, len, sizeof(*arr), cmp_entries);
    *out_entries = arr;
    *out_count   = len;
    return 0;
}

int storage_mkdir(const char *dir_path, char *err_out, size_t err_cap) {
    char target[STORAGE_PATH_MAX];
    if (storage_resolve_target(dir_path, target, sizeof(target)) != 0) {
        str_copy(err_out, err_cap, "path is outside allowed Sony PS5 storage roots");
        return -1;
    }
    if (mkdir_p(target) != 0) {
        snprintf(err_out, err_cap, "mkdir failed: %s", strerror(errno));
        return -1;
    }
    return 0;
}

int storage_rename(const char *from_path, const char *to_path, char *err_out, size_t err_cap) {
    char src[STORAGE_PATH_MAX], dst[STORAGE_PATH_MAX];
    if (storage_resolve_existing(from_path, src, sizeof(src)) != 0) {
        str_copy(err_out, err_cap, "source path does not exist or is outside allowed storage");
        return -1;
    }
    if (storage_resolve_target(to_path, dst, sizeof(dst)) != 0) {
        str_copy(err_out, err_cap, "destination path is outside allowed storage");
        return -1;
    }
    if (rename(src, dst) != 0) {
        snprintf(err_out, err_cap, "rename failed: %s", strerror(errno));
        return -1;
    }
    return 0;
}

static int rm_recursive(const char *path, int depth) {
    if (depth > 32) return -1;
    struct stat st;
    if (lstat(path, &st) != 0) return -1;
    if (!S_ISDIR(st.st_mode)) return unlink(path);

    DIR *d = opendir(path);
    if (!d) return -1;
    struct dirent *ent;
    int rc = 0;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char child[STORAGE_PATH_MAX];
        snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
        if (rm_recursive(child, depth + 1) != 0) rc = -1;
    }
    closedir(d);
    if (rc == 0) rc = rmdir(path);
    return rc;
}

int storage_delete(const char *path, char *err_out, size_t err_cap) {
    char resolved[STORAGE_PATH_MAX];
    if (storage_resolve_existing(path, resolved, sizeof(resolved)) != 0) {
        str_copy(err_out, err_cap, "path does not exist or is outside allowed storage");
        return -1;
    }
    /* Never allow deleting a drive mount root itself */
    pthread_mutex_lock(&g_st_mx);
    ensure_roots_locked();
    for (int i = 0; i < g_nroots; i++) {
        char rbuf[PATH_MAX];
        if (realpath(g_roots[i], rbuf) && strcmp(resolved, rbuf) == 0) {
            pthread_mutex_unlock(&g_st_mx);
            str_copy(err_out, err_cap, "refusing to delete storage mount root");
            return -1;
        }
    }
    pthread_mutex_unlock(&g_st_mx);

    if (rm_recursive(resolved, 0) != 0) {
        snprintf(err_out, err_cap, "delete failed: %s", strerror(errno));
        return -1;
    }
    return 0;
}

static uint64_t read_le64(const unsigned char *p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = (v << 8) | p[i];
    return v;
}

int storage_inspect_pkg(const char *pkg_path, pkg_header_info_t *out) {
    memset(out, 0, sizeof(*out));
    char resolved[STORAGE_PATH_MAX];
    if (storage_resolve_existing(pkg_path, resolved, sizeof(resolved)) != 0) return -1;

    struct stat st;
    if (stat(resolved, &st) != 0 || S_ISDIR(st.st_mode)) return -1;
    out->file_size = (uint64_t)st.st_size;

    FILE *f = fopen(resolved, "rb");
    if (!f) return -1;

    unsigned char hdr[0x100];
    if (fread(hdr, 1, sizeof(hdr), f) < 0x80) {
        fclose(f);
        return -1;
    }

    uint64_t cnt_off = 0;
    int is_ps5 = 0;
    if (memcmp(hdr, "\x7f" "CNT", 4) == 0) {
        cnt_off = 0;
    } else if (memcmp(hdr, "\x7f" "FIH", 4) == 0) {
        cnt_off = read_le64(hdr + 0x58);
        is_ps5 = 1;
    } else if (memcmp(hdr, "\x7f" "LIH", 4) == 0) {
        cnt_off = read_le64(hdr + 0x30);
        is_ps5 = 1;
    } else {
        fclose(f);
        return -1;
    }

    unsigned char cnt[0x80];
    if (fseeko(f, (off_t)cnt_off, SEEK_SET) != 0 || fread(cnt, 1, sizeof(cnt), f) < 0x64) {
        fclose(f);
        return -1;
    }
    fclose(f);

    if (memcmp(cnt, "\x7f" "CNT", 4) != 0) return -1;

    out->valid = 1;
    str_copy(out->format, sizeof(out->format), is_ps5 ? "PS5 PKG" : "PS4 PKG");

    /* Content ID sits at offset 0x40 (36 ASCII chars: e.g. UP0001-PPSA01234_00-...) */
    char cid[40];
    memcpy(cid, cnt + 0x40, 36);
    cid[36] = '\0';
    for (int i = 0; i < 36; i++) {
        if ((unsigned char)cid[i] < 0x20 || (unsigned char)cid[i] > 0x7E) { cid[i] = '\0'; break; }
    }
    str_copy(out->content_id, sizeof(out->content_id), cid);

    const char *dash = strchr(cid, '-');
    if (dash && strlen(dash + 1) >= 9) {
        snprintf(out->title_id, sizeof(out->title_id), "%.9s", dash + 1);
    }
    return 0;
}
