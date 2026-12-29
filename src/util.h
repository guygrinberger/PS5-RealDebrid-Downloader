#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- Dynamic string buffer ---- */

typedef struct {
    char  *data;
    size_t len;
    size_t cap;
} strbuf_t;

void   sb_init(strbuf_t *sb);
void   sb_free(strbuf_t *sb);
void   sb_clear(strbuf_t *sb);
int    sb_reserve(strbuf_t *sb, size_t extra);
int    sb_append_len(strbuf_t *sb, const char *s, size_t n);
int    sb_append(strbuf_t *sb, const char *s);
int    sb_append_char(strbuf_t *sb, char c);
int    sb_appendf(strbuf_t *sb, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
int    sb_append_json_str(strbuf_t *sb, const char *s);

/* ---- Minimal recursive-descent JSON parser ---- */

typedef enum {
    JSON_NULL = 0,
    JSON_BOOL,
    JSON_NUM,
    JSON_STR,
    JSON_ARR,
    JSON_OBJ
} json_type_t;

typedef struct json_val json_val_t;

typedef struct {
    char       *key;
    json_val_t *val;
} json_kv_t;

struct json_val {
    json_type_t type;
    union {
        int    b;
        double num;
        char  *str;
        struct {
            json_val_t **items;
            size_t       len;
            size_t       cap;
        } arr;
        struct {
            json_kv_t *pairs;
            size_t     len;
            size_t     cap;
        } obj;
    } u;
};

json_val_t       *json_parse(const char *text);
void              json_free(json_val_t *v);
const json_val_t *json_obj_get(const json_val_t *obj, const char *key);
size_t            json_arr_len(const json_val_t *arr);
const json_val_t *json_arr_get(const json_val_t *arr, size_t idx);
const char       *json_as_str(const json_val_t *v, const char *def);
int64_t           json_as_i64(const json_val_t *v, int64_t def);
double            json_as_double(const json_val_t *v, double def);
int               json_as_bool(const json_val_t *v, int def);

/* ---- String, URL, path, time, and crypto helpers ---- */

void     str_copy(char *dst, size_t cap, const char *src);
void     str_trim(char *s);
int      str_ieq(const char *a, const char *b);
int      str_istarts_with(const char *s, const char *prefix);
int      str_iends_with(const char *s, const char *suffix);

int      url_encode(const char *in, char *out, size_t cap);
int      url_decode(const char *in, char *out, size_t cap);
int      url_is_local(const char *url);
int      url_extract_filename(const char *url, char *out, size_t cap);

void     sanitize_filename(const char *in, char *out, size_t cap);
int      is_archive_filename(const char *name);
int      is_split_archive_secondary(const char *name);
void     archive_strip_ext(const char *filename, char *out, size_t cap);

void     format_bytes(uint64_t bytes, char *out, size_t cap);
int64_t  now_ms(void);
int64_t  now_sec(void);

/* Masks API keys, Bearer tokens, passwords, and URL credentials. Returns masked length. */
size_t   mask_secrets(const char *in, char *out, size_t cap);

/* Pure C SHA-256 (FIPS 180-4) — portable across PS5 and Linux host. */
void     sha256_bytes(const void *data, size_t len, char hex_out[65]);
int      sha256_file(const char *path, char hex_out[65], volatile int *cancel_flag);
int      read_entire_file(const char *path, char **out_buf, size_t *out_len, size_t max_bytes);
int      write_file_atomic(const char *path, const void *data, size_t len);
int      mkdir_p(const char *dir);

/* Spawns a pthread with an explicit 1 MiB stack (essential on PS5 where default stack is tiny). */
#include <pthread.h>
#define APP_THREAD_STACK_BYTES (1024 * 1024)
int      thread_spawn(pthread_t *out, void *(*fn)(void *), void *arg);
int      thread_spawn_detached(void *(*fn)(void *), void *arg);
