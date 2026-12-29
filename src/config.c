#ifndef __PROSPERO__
#define _DEFAULT_SOURCE
#endif
#include "config.h"
#include "log.h"
#include "util.h"
#include "version.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static pthread_mutex_t g_cfg_mx = PTHREAD_MUTEX_INITIALIZER;
static app_config_t    g_cfg;
static char            g_cfg_path[1024];

static const char *collision_to_str(collision_mode_t m) {
    switch (m) {
        case COLLISION_OVERWRITE: return "overwrite";
        case COLLISION_SKIP:      return "skip";
        default:                  return "rename";
    }
}

static collision_mode_t collision_from_str(const char *s) {
    if (!s) return COLLISION_RENAME;
    if (str_ieq(s, "overwrite")) return COLLISION_OVERWRITE;
    if (str_ieq(s, "skip"))      return COLLISION_SKIP;
    return COLLISION_RENAME;
}

static void clamp_config(app_config_t *c) {
    if (c->connections < 0) c->connections = 0;
    if (c->connections > 64) c->connections = 64;
    if (c->max_concurrent < 1) c->max_concurrent = 1;
    if (c->max_concurrent > 3) c->max_concurrent = 3;
    if (c->speed_limit_kbps < 0) c->speed_limit_kbps = 0;
    if (!c->theme[0]) str_copy(c->theme, sizeof(c->theme), "ps5-cobalt");
    if (c->num_favorites < 0) c->num_favorites = 0;
    if (c->num_favorites > CFG_MAX_FAVORITES) c->num_favorites = CFG_MAX_FAVORITES;
    if (c->num_passwords < 0) c->num_passwords = 0;
    if (c->num_passwords > CFG_MAX_PASSWORDS) c->num_passwords = CFG_MAX_PASSWORDS;
    str_trim(c->rd_api_key);
    str_trim(c->default_path);
    str_trim(c->doh_url);
}

void config_defaults(app_config_t *cfg, const char *default_root) {
    memset(cfg, 0, sizeof(*cfg));
    const char *root = (default_root && *default_root) ? default_root : "/data";
    snprintf(cfg->default_path, sizeof(cfg->default_path), "%s/downloads", root);
    str_copy(cfg->doh_url, sizeof(cfg->doh_url), APP_DEFAULT_DOH);
    str_copy(cfg->theme, sizeof(cfg->theme), "ps5-cobalt");
    cfg->connections          = 0; /* 0 = Adaptive Auto-Scale (8..64) */
    cfg->max_concurrent       = 2;
    cfg->speed_limit_kbps     = 0;
    cfg->auto_extract         = 1;
    cfg->delete_after_extract = 0;
    cfg->extract_subfolder    = 1;
    cfg->notify_ps5           = 1;
    cfg->keep_awake           = 1;
    cfg->collision_mode       = COLLISION_RENAME;

    snprintf(cfg->favorites[0], CFG_PATH_MAX, "%s/downloads", root);
    snprintf(cfg->favorites[1], CFG_PATH_MAX, "%s/pkg", root);
    snprintf(cfg->favorites[2], CFG_PATH_MAX, "%s/homebrew", root);
    cfg->num_favorites = 3;
}

static void apply_json_to_config(const json_val_t *root, app_config_t *cfg) {
    if (!root || root->type != JSON_OBJ) return;
    const json_val_t *v;

    if ((v = json_obj_get(root, "rd_api_key")) && v->type == JSON_STR) {
        /* Ignore masked placeholder returned from UI if unchanged */
        if (strcmp(v->u.str, "__KEEP__") != 0) {
            str_copy(cfg->rd_api_key, sizeof(cfg->rd_api_key), v->u.str);
        }
    }
    if ((v = json_obj_get(root, "default_path")) && v->type == JSON_STR && v->u.str[0]) {
        str_copy(cfg->default_path, sizeof(cfg->default_path), v->u.str);
    }
    if ((v = json_obj_get(root, "doh_url")) && v->type == JSON_STR) {
        str_copy(cfg->doh_url, sizeof(cfg->doh_url), v->u.str);
    }
    if ((v = json_obj_get(root, "theme")) && v->type == JSON_STR && v->u.str[0]) {
        str_copy(cfg->theme, sizeof(cfg->theme), v->u.str);
    }
    if ((v = json_obj_get(root, "connections")))          cfg->connections          = (int)json_as_i64(v, cfg->connections);
    if ((v = json_obj_get(root, "max_concurrent")))       cfg->max_concurrent       = (int)json_as_i64(v, cfg->max_concurrent);
    if ((v = json_obj_get(root, "speed_limit_kbps")))     cfg->speed_limit_kbps     = (int)json_as_i64(v, cfg->speed_limit_kbps);
    if ((v = json_obj_get(root, "auto_extract")))         cfg->auto_extract         = json_as_bool(v, cfg->auto_extract);
    if ((v = json_obj_get(root, "delete_after_extract"))) cfg->delete_after_extract = json_as_bool(v, cfg->delete_after_extract);
    if ((v = json_obj_get(root, "extract_subfolder")))    cfg->extract_subfolder    = json_as_bool(v, cfg->extract_subfolder);
    if ((v = json_obj_get(root, "notify_ps5")))           cfg->notify_ps5           = json_as_bool(v, cfg->notify_ps5);
    if ((v = json_obj_get(root, "keep_awake")))           cfg->keep_awake           = json_as_bool(v, cfg->keep_awake);
    if ((v = json_obj_get(root, "collision_mode")) && v->type == JSON_STR) {
        cfg->collision_mode = collision_from_str(v->u.str);
    }
    if ((v = json_obj_get(root, "favorites")) && v->type == JSON_ARR) {
        cfg->num_favorites = 0;
        size_t n = json_arr_len(v);
        for (size_t i = 0; i < n && cfg->num_favorites < CFG_MAX_FAVORITES; i++) {
            const char *s = json_as_str(json_arr_get(v, i), NULL);
            if (s && *s) {
                str_copy(cfg->favorites[cfg->num_favorites], CFG_PATH_MAX, s);
                str_trim(cfg->favorites[cfg->num_favorites]);
                if (cfg->favorites[cfg->num_favorites][0]) cfg->num_favorites++;
            }
        }
    }
    if ((v = json_obj_get(root, "passwords")) && v->type == JSON_ARR) {
        cfg->num_passwords = 0;
        size_t n = json_arr_len(v);
        for (size_t i = 0; i < n && cfg->num_passwords < CFG_MAX_PASSWORDS; i++) {
            const char *s = json_as_str(json_arr_get(v, i), NULL);
            if (s && *s) {
                str_copy(cfg->passwords[cfg->num_passwords++], 128, s);
            }
        }
    }
    clamp_config(cfg);
}

int config_to_json(const app_config_t *cfg, int mask_key, char **out_json) {
    strbuf_t sb;
    sb_init(&sb);
    sb_append(&sb, "{");

    sb_append(&sb, "\"has_api_key\":");
    sb_append(&sb, cfg->rd_api_key[0] ? "true" : "false");

    sb_append(&sb, ",\"rd_api_key\":");
    if (mask_key) {
        if (cfg->rd_api_key[0]) {
            char masked[64];
            size_t len = strlen(cfg->rd_api_key);
            if (len > 8) {
                snprintf(masked, sizeof(masked), "%.4s••••••••%s",
                         cfg->rd_api_key, cfg->rd_api_key + len - 4);
            } else {
                str_copy(masked, sizeof(masked), "••••••••");
            }
            sb_append_json_str(&sb, masked);
        } else {
            sb_append(&sb, "\"\"");
        }
    } else {
        sb_append_json_str(&sb, cfg->rd_api_key);
    }

    sb_append(&sb, ",\"default_path\":");
    sb_append_json_str(&sb, cfg->default_path);
    sb_append(&sb, ",\"doh_url\":");
    sb_append_json_str(&sb, cfg->doh_url);
    sb_append(&sb, ",\"theme\":");
    sb_append_json_str(&sb, cfg->theme);
    sb_appendf(&sb, ",\"connections\":%d,\"max_concurrent\":%d,\"speed_limit_kbps\":%d",
               cfg->connections, cfg->max_concurrent, cfg->speed_limit_kbps);
    sb_appendf(&sb, ",\"auto_extract\":%s,\"delete_after_extract\":%s,\"extract_subfolder\":%s",
               cfg->auto_extract ? "true" : "false",
               cfg->delete_after_extract ? "true" : "false",
               cfg->extract_subfolder ? "true" : "false");
    sb_appendf(&sb, ",\"notify_ps5\":%s,\"keep_awake\":%s",
               cfg->notify_ps5 ? "true" : "false",
               cfg->keep_awake ? "true" : "false");
    sb_append(&sb, ",\"collision_mode\":");
    sb_append_json_str(&sb, collision_to_str(cfg->collision_mode));

    sb_append(&sb, ",\"favorites\":[");
    for (int i = 0; i < cfg->num_favorites; i++) {
        if (i) sb_append_char(&sb, ',');
        sb_append_json_str(&sb, cfg->favorites[i]);
    }
    sb_append(&sb, "],\"passwords\":[");
    for (int i = 0; i < cfg->num_passwords; i++) {
        if (i) sb_append_char(&sb, ',');
        sb_append_json_str(&sb, cfg->passwords[i]);
    }
    sb_append(&sb, "]}");

    *out_json = sb.data;
    return sb.data ? 0 : -1;
}

static int save_locked(void) {
    if (!g_cfg_path[0]) return 0;
    char *json = NULL;
    if (config_to_json(&g_cfg, 0, &json) != 0) return -1;
    int rc = write_file_atomic(g_cfg_path, json, strlen(json));
    free(json);
    return rc;
}

int config_init(const char *data_dir, const char *default_root) {
    pthread_mutex_lock(&g_cfg_mx);
    config_defaults(&g_cfg, default_root);
    if (data_dir && *data_dir) {
        mkdir_p(data_dir);
        snprintf(g_cfg_path, sizeof(g_cfg_path), "%s/config.json", data_dir);
        char *buf = NULL;
        if (read_entire_file(g_cfg_path, &buf, NULL, 256 * 1024) == 0 && buf) {
            json_val_t *v = json_parse(buf);
            if (v) {
                apply_json_to_config(v, &g_cfg);
                json_free(v);
                log_info("config: loaded %s (api_key=%s, path=%s, conn=%d, doh=%s)",
                         g_cfg_path, g_cfg.rd_api_key[0] ? "configured" : "not set",
                         g_cfg.default_path, g_cfg.connections,
                         g_cfg.doh_url[0] ? g_cfg.doh_url : "system");
            } else {
                log_warn("config: corrupt JSON in %s; using defaults", g_cfg_path);
            }
            free(buf);
        } else {
            save_locked();
        }
    }
    pthread_mutex_unlock(&g_cfg_mx);
    return 0;
}

void config_get(app_config_t *out) {
    pthread_mutex_lock(&g_cfg_mx);
    *out = g_cfg;
    pthread_mutex_unlock(&g_cfg_mx);
}

app_config_t *config_dup(void) {
    app_config_t *c = malloc(sizeof(*c));
    if (!c) return NULL;
    config_get(c);
    return c;
}

int config_set(const app_config_t *in) {
    pthread_mutex_lock(&g_cfg_mx);
    g_cfg = *in;
    clamp_config(&g_cfg);
    int rc = save_locked();
    pthread_mutex_unlock(&g_cfg_mx);
    return rc;
}

int config_update_from_json(const char *json_text, char *err_out, size_t err_cap) {
    json_val_t *v = json_parse(json_text);
    if (!v || v->type != JSON_OBJ) {
        json_free(v);
        str_copy(err_out, err_cap, "invalid JSON object");
        return -1;
    }
    pthread_mutex_lock(&g_cfg_mx);
    apply_json_to_config(v, &g_cfg);
    int rc = save_locked();
    pthread_mutex_unlock(&g_cfg_mx);
    json_free(v);
    if (rc != 0) {
        str_copy(err_out, err_cap, "failed to write config.json");
        return -1;
    }
    return 0;
}
