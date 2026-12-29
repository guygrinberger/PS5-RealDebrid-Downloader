#pragma once

#include <stddef.h>
#include <stdint.h>

#define DL_MAX_CONNS    64
#define DL_MAX_SEGMENTS 256

typedef enum {
    DL_QUEUED = 0,
    DL_RESOLVING,      /* Unrestricting Real-Debrid link or waiting for RD cloud torrent */
    DL_DOWNLOADING,
    DL_PAUSED,
    DL_EXTRACTING,     /* Handed off to extractor */
    DL_DONE,
    DL_FAILED,
    DL_CANCELLED
} dl_state_t;

typedef struct {
    int  auto_extract;          /* -1 = use global config, 0 = no, 1 = yes */
    int  delete_after_extract;  /* -1 = use global config, 0 = no, 1 = yes */
    int  extract_subfolder;     /* -1 = use global config, 0 = no, 1 = yes */
    int  bypass_rd;             /* 1 = download directly without calling RD unrestrict */
    int  connections;           /* -1 = use global config, 0 = Auto (8..64), 1..64 = fixed */
    char dest_dir[512];         /* empty = use config.default_path */
    char filename[256];         /* optional custom filename override */
    char password[128];         /* optional link / archive password */
} dl_add_opts_t;

typedef struct {
    int        id;
    dl_state_t state;
    char       input_url[2048];
    char       direct_url[2048];
    char       host[128];
    char       filename[256];
    char       dest_dir[512];
    char       final_path[1024];
    char       rd_torrent_id[64];
    uint64_t   bytes_done;
    uint64_t   bytes_total;
    double     speed_bps;
    int        eta_sec;
    int        active_conns;
    int        target_conns;
    int        auto_mode;
    int        num_segments;
    int        is_archive;
    int        auto_extract;
    int        delete_after_extract;
    int        extract_subfolder;
    int        extract_job_id;
    int64_t    created_at;
    int64_t    started_at;
    int64_t    finished_at;
    char       status_detail[160];
    char       error[256];
} dl_job_snapshot_t;

int  downloader_init(const char *data_dir);
void downloader_shutdown(void);

/* Adds a single link (RD link, hoster link, direct CDN link, or magnet). Returns job ID or -1. */
int  downloader_add_url(const char *url, const dl_add_opts_t *opts, char *err, size_t err_cap);

/* Adds a batch of newline-separated links. Returns number of jobs queued (or -1 if none valid). */
int  downloader_add_batch(const char *multiline_urls, const dl_add_opts_t *opts,
                          int *out_ids, int max_ids, char *err, size_t err_cap);

/* Uploads a .torrent file directly to Real-Debrid and queues its resulting files to PS5 disk. */
int  downloader_add_torrent_file(const void *torrent_bytes, size_t torrent_len,
                                 const char *display_name, const dl_add_opts_t *opts,
                                 char *err, size_t err_cap);

/* Queues an existing Real-Debrid torrent ID (e.g. after selective file picking) to PS5 disk. */
int  downloader_add_existing_torrent(const char *rd_torrent_id, const char *display_name,
                                     const dl_add_opts_t *opts, char *err, size_t err_cap);

int  downloader_pause(int job_id);
int  downloader_resume(int job_id);
int  downloader_cancel(int job_id, int delete_partial);
int  downloader_retry(int job_id);
int  downloader_remove(int job_id);
int  downloader_clear_finished(void);
int  downloader_pause_all(void);
int  downloader_resume_all(void);

int  downloader_is_busy(void);
int  downloader_get_job(int job_id, dl_job_snapshot_t *out);
int  downloader_queue_json(char **out_json);
int  downloader_history_json(char **out_json);
int  downloader_clear_history(void);
