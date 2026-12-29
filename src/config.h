#pragma once

#include <stddef.h>
#include <stdint.h>

#define CFG_MAX_FAVORITES 16
#define CFG_MAX_PASSWORDS 16
#define CFG_PATH_MAX      512

typedef enum {
    COLLISION_RENAME = 0,
    COLLISION_OVERWRITE,
    COLLISION_SKIP
} collision_mode_t;

typedef struct {
    char             rd_api_key[256];
    char             default_path[CFG_PATH_MAX];
    char             doh_url[256];
    char             theme[32];
    int              connections;          /* 0 = Auto (8..64), 1..64 = fixed (default 0) */
    int              max_concurrent;       /* 1..3 simultaneous downloads (default 2) */
    int              speed_limit_kbps;     /* 0 = unlimited */
    int              auto_extract;         /* 1 = automatically extract archives */
    int              delete_after_extract; /* 1 = delete source archive after clean extract */
    int              extract_subfolder;    /* 1 = extract into <archive_name>/ subfolder */
    int              notify_ps5;           /* 1 = send native PS5 toast notifications */
    int              keep_awake;           /* 1 = reset PS5 rest-mode timer while busy */
    collision_mode_t collision_mode;
    int              num_favorites;
    char             favorites[CFG_MAX_FAVORITES][CFG_PATH_MAX];
    int              num_passwords;
    char             passwords[CFG_MAX_PASSWORDS][128];
} app_config_t;

void          config_defaults(app_config_t *cfg, const char *default_root);
int           config_init(const char *data_dir, const char *default_root);
void          config_get(app_config_t *out);
app_config_t *config_dup(void);
int           config_set(const app_config_t *in);
int  config_update_from_json(const char *json_text, char *err_out, size_t err_cap);

/* Serializes config to JSON. If mask_key != 0, masks rd_api_key for UI/logs and adds has_api_key. */
int  config_to_json(const app_config_t *cfg, int mask_key, char **out_json);
