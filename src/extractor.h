#pragma once

#include <stddef.h>
#include <stdint.h>

typedef enum {
    EXT_QUEUED = 0,
    EXT_EXTRACTING,
    EXT_DONE,
    EXT_FAILED,
    EXT_CANCELLED
} ext_state_t;

typedef struct {
    char     pathname[512];
    uint64_t size;
    int      is_dir;
    int      encrypted;
} archive_entry_info_t;

typedef struct {
    int         id;
    ext_state_t state;
    char        archive_path[1024];
    char        dest_dir[1024];
    char        password[128];
    int         delete_source;
    int         create_subfolder;
    char        current_file[512];
    uint64_t    bytes_done;
    uint64_t    bytes_total;
    int         files_done;
    int         files_total;
    double      speed_bps;
    int64_t     started_at;
    int64_t     finished_at;
    char        error[256];
} extract_job_t;

int  extractor_init(void);
void extractor_shutdown(void);

/* Validates an archive entry path against Zip-Slip / absolute path traversal. */
int  extractor_entry_path_safe(const char *entry_path);

/* Preview archive entries (returns 0 on success; caller frees *out_entries). */
int  extractor_list_entries(const char *archive_path, const char *password,
                            archive_entry_info_t **out_entries, size_t *out_count,
                            uint64_t *out_total_bytes, char *err, size_t err_cap);

/* Remote-peek archive entries over HTTP Range requests (downloads only headers, <4 MiB). */
int  extractor_list_remote_url(const char *url, const char *doh_url, const char *password,
                               archive_entry_info_t **out_entries, size_t *out_count,
                               uint64_t *out_total_bytes, int *out_partial,
                               char *out_format, size_t format_cap,
                               char *err, size_t err_cap);

/* Enqueues a background extraction job. Returns job ID (> 0) or -1 on error. */
int  extractor_enqueue(const char *archive_path, const char *dest_dir,
                       const char *password, int create_subfolder, int delete_source,
                       char *err, size_t err_cap);

int  extractor_cancel(int job_id);
int  extractor_clear_finished(void);
int  extractor_is_busy(void);
int  extractor_get_job(int job_id, extract_job_t *out);
int  extractor_jobs_json(char **out_json);
