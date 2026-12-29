#pragma once

#include <stddef.h>
#include <stdint.h>

typedef enum {
    RD_LINK_INVALID = 0,
    RD_LINK_DIRECT_CDN,   /* Already unrestricted Real-Debrid CDN link (*.download.real-debrid.com / *.rdeb.io) */
    RD_LINK_MAGNET,       /* magnet:?xt=... */
    RD_LINK_UNRESTRICT,   /* real-debrid.com/d/... or supported hoster link */
    RD_LINK_DIRECT_HTTP   /* Plain HTTP/HTTPS link (used when bypass_rd is requested) */
} rd_link_kind_t;

typedef struct {
    int64_t id;
    char    username[128];
    char    email[160];
    char    type[32];       /* "premium" or "free" */
    int64_t premium_sec;    /* seconds remaining */
    int64_t points;
    char    expiration[64];
} rd_user_t;

typedef struct {
    char     id[64];
    char     filename[512];
    uint64_t filesize;
    char     host[128];
    int      chunks;
    char     original_link[2048];
    char     download_url[2048];
    char     generated[64];
} rd_download_t;

#define RD_MAX_TORRENT_LINKS 64

typedef struct {
    int      id;
    char     path[512];
    uint64_t bytes;
    int      selected;
} rd_torrent_file_t;

typedef struct {
    char     id[64];
    char     filename[512];
    char     hash[64];
    uint64_t bytes;
    double   progress;
    char     status[48];
    char     added[64];
    int      num_links;
    char     links[RD_MAX_TORRENT_LINKS][1024];
} rd_torrent_t;

/* Override API base URL (default: https://api.real-debrid.com/rest/1.0). Useful for tests. */
void           rd_set_base_url(const char *base_url);
const char    *rd_get_base_url(void);

rd_link_kind_t rd_classify_url(const char *url);

int rd_get_user(const char *api_key, const char *doh_url, rd_user_t *out, char *err, size_t err_cap);

int rd_unrestrict_link(const char *api_key, const char *doh_url,
                       const char *link, const char *password,
                       rd_download_t *out, char *err, size_t err_cap);

int rd_unrestrict_folder(const char *api_key, const char *doh_url,
                         const char *folder_link,
                         char ***out_links, size_t *out_count,
                         char *err, size_t err_cap);

int rd_list_downloads(const char *api_key, const char *doh_url, int limit,
                      rd_download_t **out_items, size_t *out_count,
                      char *err, size_t err_cap);

int rd_delete_download(const char *api_key, const char *doh_url,
                       const char *id, char *err, size_t err_cap);

int rd_list_torrents(const char *api_key, const char *doh_url, int limit,
                     rd_torrent_t **out_items, size_t *out_count,
                     char *err, size_t err_cap);

int rd_torrent_info(const char *api_key, const char *doh_url,
                    const char *id, rd_torrent_t *out,
                    char *err, size_t err_cap);

int rd_torrent_info_full(const char *api_key, const char *doh_url,
                         const char *id, rd_torrent_t *out,
                         rd_torrent_file_t **out_files, size_t *out_num_files,
                         char *err, size_t err_cap);

int rd_add_magnet(const char *api_key, const char *doh_url,
                  const char *magnet, char *out_id, size_t id_cap,
                  char *err, size_t err_cap);

int rd_add_torrent(const char *api_key, const char *doh_url,
                   const void *torrent_bytes, size_t torrent_len,
                   char *out_id, size_t id_cap,
                   char *err, size_t err_cap);

int rd_select_files(const char *api_key, const char *doh_url,
                    const char *id, const char *files_csv,
                    char *err, size_t err_cap);

int rd_delete_torrent(const char *api_key, const char *doh_url,
                      const char *id, char *err, size_t err_cap);
