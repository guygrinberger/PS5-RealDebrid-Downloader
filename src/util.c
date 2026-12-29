#ifndef __PROSPERO__
#define _DEFAULT_SOURCE
#endif
#include "util.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* ================= Dynamic string buffer ================= */

void sb_init(strbuf_t *sb) {
    sb->data = NULL;
    sb->len  = 0;
    sb->cap  = 0;
}

void sb_free(strbuf_t *sb) {
    free(sb->data);
    sb->data = NULL;
    sb->len  = 0;
    sb->cap  = 0;
}

void sb_clear(strbuf_t *sb) {
    sb->len = 0;
    if (sb->data) sb->data[0] = '\0';
}

int sb_reserve(strbuf_t *sb, size_t extra) {
    size_t need = sb->len + extra + 1;
    if (need <= sb->cap) return 0;
    size_t ncap = sb->cap ? sb->cap : 256;
    while (ncap < need) {
        if (ncap > (size_t)1 << 28) return -1;
        ncap *= 2;
    }
    char *p = realloc(sb->data, ncap);
    if (!p) return -1;
    sb->data = p;
    sb->cap  = ncap;
    return 0;
}

int sb_append_len(strbuf_t *sb, const char *s, size_t n) {
    if (sb_reserve(sb, n) != 0) return -1;
    if (n > 0) memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
    return 0;
}

int sb_append(strbuf_t *sb, const char *s) {
    return sb_append_len(sb, s ? s : "", s ? strlen(s) : 0);
}

int sb_append_char(strbuf_t *sb, char c) {
    return sb_append_len(sb, &c, 1);
}

int sb_appendf(strbuf_t *sb, const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) {
        va_end(ap2);
        return -1;
    }
    if (sb_reserve(sb, (size_t)n) != 0) {
        va_end(ap2);
        return -1;
    }
    vsnprintf(sb->data + sb->len, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    sb->len += (size_t)n;
    return 0;
}

int sb_append_json_str(strbuf_t *sb, const char *s) {
    if (sb_append_char(sb, '"') != 0) return -1;
    if (s) {
        for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
            unsigned char c = *p;
            if (c == '"')       { if (sb_append_len(sb, "\\\"", 2) != 0) return -1; }
            else if (c == '\\') { if (sb_append_len(sb, "\\\\", 2) != 0) return -1; }
            else if (c == '\b') { if (sb_append_len(sb, "\\b", 2) != 0) return -1; }
            else if (c == '\f') { if (sb_append_len(sb, "\\f", 2) != 0) return -1; }
            else if (c == '\n') { if (sb_append_len(sb, "\\n", 2) != 0) return -1; }
            else if (c == '\r') { if (sb_append_len(sb, "\\r", 2) != 0) return -1; }
            else if (c == '\t') { if (sb_append_len(sb, "\\t", 2) != 0) return -1; }
            else if (c < 0x20)  { if (sb_appendf(sb, "\\u%04x", (unsigned)c) != 0) return -1; }
            else                { if (sb_append_char(sb, (char)c) != 0) return -1; }
        }
    }
    return sb_append_char(sb, '"');
}

/* ================= JSON parser ================= */

typedef struct {
    const char *p;
    int         depth;
} jparse_t;

static void jskip(jparse_t *jp) {
    while (*jp->p == ' ' || *jp->p == '\t' || *jp->p == '\r' || *jp->p == '\n') jp->p++;
}

static json_val_t *jparse_value(jparse_t *jp);

static int jhex4(const char *p, unsigned *out) {
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
        char c = p[i];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (unsigned)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (unsigned)(c - 'A' + 10);
        else return -1;
    }
    *out = v;
    return 0;
}

static int jappend_utf8(strbuf_t *sb, unsigned cp) {
    char buf[4];
    if (cp <= 0x7F) {
        buf[0] = (char)cp;
        return sb_append_len(sb, buf, 1);
    } else if (cp <= 0x7FF) {
        buf[0] = (char)(0xC0 | (cp >> 6));
        buf[1] = (char)(0x80 | (cp & 0x3F));
        return sb_append_len(sb, buf, 2);
    } else if (cp <= 0xFFFF) {
        buf[0] = (char)(0xE0 | (cp >> 12));
        buf[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        buf[2] = (char)(0x80 | (cp & 0x3F));
        return sb_append_len(sb, buf, 3);
    } else if (cp <= 0x10FFFF) {
        buf[0] = (char)(0xF0 | (cp >> 18));
        buf[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        buf[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        buf[3] = (char)(0x80 | (cp & 0x3F));
        return sb_append_len(sb, buf, 4);
    }
    return 0;
}

static char *jparse_raw_string(jparse_t *jp) {
    if (*jp->p != '"') return NULL;
    jp->p++;
    strbuf_t sb;
    sb_init(&sb);
    sb_reserve(&sb, 32);
    while (*jp->p && *jp->p != '"') {
        if (*jp->p == '\\') {
            jp->p++;
            char c = *jp->p++;
            switch (c) {
                case '"':  sb_append_char(&sb, '"'); break;
                case '\\': sb_append_char(&sb, '\\'); break;
                case '/':  sb_append_char(&sb, '/'); break;
                case 'b':  sb_append_char(&sb, '\b'); break;
                case 'f':  sb_append_char(&sb, '\f'); break;
                case 'n':  sb_append_char(&sb, '\n'); break;
                case 'r':  sb_append_char(&sb, '\r'); break;
                case 't':  sb_append_char(&sb, '\t'); break;
                case 'u': {
                    unsigned cp = 0;
                    if (jhex4(jp->p, &cp) != 0) { sb_free(&sb); return NULL; }
                    jp->p += 4;
                    if (cp >= 0xD800 && cp <= 0xDBFF && jp->p[0] == '\\' && jp->p[1] == 'u') {
                        unsigned lo = 0;
                        if (jhex4(jp->p + 2, &lo) == 0 && lo >= 0xDC00 && lo <= 0xDFFF) {
                            jp->p += 6;
                            cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
                        }
                    }
                    jappend_utf8(&sb, cp);
                    break;
                }
                default:
                    sb_free(&sb);
                    return NULL;
            }
        } else {
            if ((unsigned char)*jp->p < 0x20) { sb_free(&sb); return NULL; }
            sb_append_char(&sb, *jp->p++);
        }
    }
    if (*jp->p != '"') { sb_free(&sb); return NULL; }
    jp->p++;
    if (!sb.data) {
        sb.data = strdup("");
    }
    return sb.data;
}

static json_val_t *jnew(json_type_t t) {
    json_val_t *v = calloc(1, sizeof(*v));
    if (v) v->type = t;
    return v;
}

static json_val_t *jparse_array(jparse_t *jp) {
    jp->p++; /* '[' */
    json_val_t *v = jnew(JSON_ARR);
    if (!v) return NULL;
    jskip(jp);
    if (*jp->p == ']') { jp->p++; return v; }
    for (;;) {
        jskip(jp);
        json_val_t *item = jparse_value(jp);
        if (!item) { json_free(v); return NULL; }
        if (v->u.arr.len == v->u.arr.cap) {
            size_t ncap = v->u.arr.cap ? v->u.arr.cap * 2 : 8;
            json_val_t **ni = realloc(v->u.arr.items, ncap * sizeof(*ni));
            if (!ni) { json_free(item); json_free(v); return NULL; }
            v->u.arr.items = ni;
            v->u.arr.cap   = ncap;
        }
        v->u.arr.items[v->u.arr.len++] = item;
        jskip(jp);
        if (*jp->p == ',') { jp->p++; continue; }
        if (*jp->p == ']') { jp->p++; return v; }
        json_free(v);
        return NULL;
    }
}

static json_val_t *jparse_object(jparse_t *jp) {
    jp->p++; /* '{' */
    json_val_t *v = jnew(JSON_OBJ);
    if (!v) return NULL;
    jskip(jp);
    if (*jp->p == '}') { jp->p++; return v; }
    for (;;) {
        jskip(jp);
        char *key = jparse_raw_string(jp);
        if (!key) { json_free(v); return NULL; }
        jskip(jp);
        if (*jp->p != ':') { free(key); json_free(v); return NULL; }
        jp->p++;
        jskip(jp);
        json_val_t *val = jparse_value(jp);
        if (!val) { free(key); json_free(v); return NULL; }
        if (v->u.obj.len == v->u.obj.cap) {
            size_t ncap = v->u.obj.cap ? v->u.obj.cap * 2 : 8;
            json_kv_t *np = realloc(v->u.obj.pairs, ncap * sizeof(*np));
            if (!np) { free(key); json_free(val); json_free(v); return NULL; }
            v->u.obj.pairs = np;
            v->u.obj.cap   = ncap;
        }
        v->u.obj.pairs[v->u.obj.len].key = key;
        v->u.obj.pairs[v->u.obj.len].val = val;
        v->u.obj.len++;
        jskip(jp);
        if (*jp->p == ',') { jp->p++; continue; }
        if (*jp->p == '}') { jp->p++; return v; }
        json_free(v);
        return NULL;
    }
}

static json_val_t *jparse_value(jparse_t *jp) {
    if (jp->depth > 64) return NULL;
    jskip(jp);
    char c = *jp->p;
    if (c == '{') {
        jp->depth++;
        json_val_t *v = jparse_object(jp);
        jp->depth--;
        return v;
    }
    if (c == '[') {
        jp->depth++;
        json_val_t *v = jparse_array(jp);
        jp->depth--;
        return v;
    }
    if (c == '"') {
        char *s = jparse_raw_string(jp);
        if (!s) return NULL;
        json_val_t *v = jnew(JSON_STR);
        if (!v) { free(s); return NULL; }
        v->u.str = s;
        return v;
    }
    if (strncmp(jp->p, "true", 4) == 0) {
        jp->p += 4;
        json_val_t *v = jnew(JSON_BOOL);
        if (v) v->u.b = 1;
        return v;
    }
    if (strncmp(jp->p, "false", 5) == 0) {
        jp->p += 5;
        json_val_t *v = jnew(JSON_BOOL);
        if (v) v->u.b = 0;
        return v;
    }
    if (strncmp(jp->p, "null", 4) == 0) {
        jp->p += 4;
        return jnew(JSON_NULL);
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
        char *end = NULL;
        double d = strtod(jp->p, &end);
        if (end == jp->p) return NULL;
        jp->p = end;
        json_val_t *v = jnew(JSON_NUM);
        if (v) v->u.num = d;
        return v;
    }
    return NULL;
}

json_val_t *json_parse(const char *text) {
    if (!text) return NULL;
    jparse_t jp = { .p = text, .depth = 0 };
    json_val_t *v = jparse_value(&jp);
    if (!v) return NULL;
    jskip(&jp);
    if (*jp.p != '\0') {
        json_free(v);
        return NULL;
    }
    return v;
}

void json_free(json_val_t *v) {
    if (!v) return;
    if (v->type == JSON_STR) {
        free(v->u.str);
    } else if (v->type == JSON_ARR) {
        for (size_t i = 0; i < v->u.arr.len; i++) json_free(v->u.arr.items[i]);
        free(v->u.arr.items);
    } else if (v->type == JSON_OBJ) {
        for (size_t i = 0; i < v->u.obj.len; i++) {
            free(v->u.obj.pairs[i].key);
            json_free(v->u.obj.pairs[i].val);
        }
        free(v->u.obj.pairs);
    }
    free(v);
}

const json_val_t *json_obj_get(const json_val_t *obj, const char *key) {
    if (!obj || obj->type != JSON_OBJ || !key) return NULL;
    for (size_t i = 0; i < obj->u.obj.len; i++) {
        if (strcmp(obj->u.obj.pairs[i].key, key) == 0) return obj->u.obj.pairs[i].val;
    }
    return NULL;
}

size_t json_arr_len(const json_val_t *arr) {
    return (arr && arr->type == JSON_ARR) ? arr->u.arr.len : 0;
}

const json_val_t *json_arr_get(const json_val_t *arr, size_t idx) {
    if (!arr || arr->type != JSON_ARR || idx >= arr->u.arr.len) return NULL;
    return arr->u.arr.items[idx];
}

const char *json_as_str(const json_val_t *v, const char *def) {
    return (v && v->type == JSON_STR && v->u.str) ? v->u.str : def;
}

int64_t json_as_i64(const json_val_t *v, int64_t def) {
    if (!v) return def;
    if (v->type == JSON_NUM) return (int64_t)v->u.num;
    if (v->type == JSON_STR && v->u.str && v->u.str[0]) return strtoll(v->u.str, NULL, 10);
    return def;
}

double json_as_double(const json_val_t *v, double def) {
    if (!v) return def;
    if (v->type == JSON_NUM) return v->u.num;
    if (v->type == JSON_STR && v->u.str && v->u.str[0]) return strtod(v->u.str, NULL);
    return def;
}

int json_as_bool(const json_val_t *v, int def) {
    if (!v) return def;
    if (v->type == JSON_BOOL) return v->u.b;
    if (v->type == JSON_NUM) return v->u.num != 0;
    return def;
}

/* ================= String / URL / Path helpers ================= */

void str_copy(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

void str_trim(char *s) {
    if (!s) return;
    char *p = s;
    while (*p && isspace((unsigned char)*p)) p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1])) s[--n] = '\0';
}

int str_ieq(const char *a, const char *b) {
    return a && b && strcasecmp(a, b) == 0;
}

int str_istarts_with(const char *s, const char *prefix) {
    if (!s || !prefix) return 0;
    return strncasecmp(s, prefix, strlen(prefix)) == 0;
}

int str_iends_with(const char *s, const char *suffix) {
    if (!s || !suffix) return 0;
    size_t sl = strlen(s), xl = strlen(suffix);
    return sl >= xl && strcasecmp(s + sl - xl, suffix) == 0;
}

int url_encode(const char *in, char *out, size_t cap) {
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    if (!in || !out || cap == 0) return -1;
    for (const unsigned char *p = (const unsigned char *)in; *p; p++) {
        unsigned char c = *p;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            if (o + 1 >= cap) return -1;
            out[o++] = (char)c;
        } else {
            if (o + 3 >= cap) return -1;
            out[o++] = '%';
            out[o++] = hex[c >> 4];
            out[o++] = hex[c & 0xF];
        }
    }
    out[o] = '\0';
    return (int)o;
}

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int url_decode(const char *in, char *out, size_t cap) {
    size_t o = 0;
    if (!in || !out || cap == 0) return -1;
    for (const char *p = in; *p && o + 1 < cap; p++) {
        if (*p == '%' && p[1] && p[2]) {
            int hi = hexval(p[1]), lo = hexval(p[2]);
            if (hi >= 0 && lo >= 0) {
                out[o++] = (char)((hi << 4) | lo);
                p += 2;
                continue;
            }
        } else if (*p == '+') {
            out[o++] = ' ';
            continue;
        }
        out[o++] = *p;
    }
    out[o] = '\0';
    return (int)o;
}

int url_is_local(const char *url) {
    if (!url) return 0;
    const char *h = strstr(url, "://");
    if (!h) return 0;
    h += 3;
    const char *end = h + strcspn(h, "/:?#");
    const char *at = memchr(h, '@', (size_t)(end - h));
    if (at) h = at + 1;
    char host[256];
    size_t n = (size_t)(end - h);
    if (n == 0 || n >= sizeof(host)) return 0;
    memcpy(host, h, n);
    host[n] = '\0';
    if (str_ieq(host, "localhost") || str_iends_with(host, ".local") || str_iends_with(host, ".lan")) return 1;
    if (strcmp(host, "[::1]") == 0 || strcmp(host, "::1") == 0) return 1;
    unsigned a = 0, b = 0, c = 0, d = 0;
    if (sscanf(host, "%u.%u.%u.%u", &a, &b, &c, &d) == 4) {
        if (a == 127 || a == 10 || (a == 192 && b == 168) || (a == 172 && b >= 16 && b <= 31) || (a == 169 && b == 254))
            return 1;
    }
    return 0;
}

int url_extract_filename(const char *url, char *out, size_t cap) {
    if (!url || !out || cap == 0) return -1;
    const char *p = strstr(url, "://");
    p = p ? p + 3 : url;
    const char *path = strchr(p, '/');
    if (!path) { str_copy(out, cap, "download.bin"); return 0; }
    size_t plen = strcspn(path, "?#");
    while (plen > 1 && path[plen - 1] == '/') plen--;
    const char *last = path + plen;
    while (last > path && last[-1] != '/') last--;
    size_t flen = (size_t)((path + plen) - last);
    if (flen == 0 || flen >= 512) { str_copy(out, cap, "download.bin"); return 0; }
    char raw[512], dec[512];
    memcpy(raw, last, flen);
    raw[flen] = '\0';
    url_decode(raw, dec, sizeof(dec));
    sanitize_filename(dec, out, cap);
    if (!out[0]) str_copy(out, cap, "download.bin");
    return 0;
}

void sanitize_filename(const char *in, char *out, size_t cap) {
    if (!out || cap == 0) return;
    if (!in) { out[0] = '\0'; return; }
    /* Strip any directory components first */
    const char *base = in;
    for (const char *p = in; *p; p++) {
        if (*p == '/' || *p == '\\') base = p + 1;
    }
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)base; *p && o + 1 < cap; p++) {
        unsigned char c = *p;
        if (c < 0x20 || c == 0x7F || c == '/' || c == '\\' || c == ':' ||
            c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
            out[o++] = '_';
        } else {
            out[o++] = (char)c;
        }
    }
    out[o] = '\0';
    str_trim(out);
    /* Prevent leading dots or ".." */
    while (out[0] == '.') memmove(out, out + 1, strlen(out));
    if (!out[0] || strcmp(out, ".") == 0 || strcmp(out, "..") == 0) {
        str_copy(out, cap, "download.bin");
    }
}

int is_archive_filename(const char *name) {
    if (!name || !*name) return 0;
    static const char *const exts[] = {
        ".tar.gz", ".tar.bz2", ".tar.xz", ".tar.zst",
        ".tgz", ".tbz2", ".txz", ".tzst",
        ".zip", ".rar", ".7z", ".tar",
        ".zip.001", ".7z.001", ".rar.001",
        NULL
    };
    for (int i = 0; exts[i]; i++) {
        if (str_iends_with(name, exts[i])) return 1;
    }
    return 0;
}

int is_split_archive_secondary(const char *name) {
    if (!name) return 0;
    /* Match .part2.rar, .part02.rar, .part002.rar, etc. (part != 1) */
    const char *p = strrchr(name, '.');
    if (p && str_ieq(p, ".rar")) {
        const char *q = p;
        while (q > name && q[-1] != '.') q--;
        if (q > name && str_istarts_with(q, "part")) {
            const char *digits = q + 4;
            if (isdigit((unsigned char)*digits)) {
                int num = atoi(digits);
                if (num > 1) return 1;
            }
        }
    }
    /* Match .r00 .. .r99 */
    if (p && strlen(p) == 4 && (p[1] == 'r' || p[1] == 'R') &&
        isdigit((unsigned char)p[2]) && isdigit((unsigned char)p[3])) {
        return 1;
    }
    /* Match .002 .. .999 */
    if (p && strlen(p) == 4 && isdigit((unsigned char)p[1]) &&
        isdigit((unsigned char)p[2]) && isdigit((unsigned char)p[3])) {
        if (atoi(p + 1) > 1) return 1;
    }
    return 0;
}

void archive_strip_ext(const char *filename, char *out, size_t cap) {
    str_copy(out, cap, filename ? filename : "extracted");
    static const char *const multi[] = {
        ".tar.gz", ".tar.bz2", ".tar.xz", ".tar.zst",
        ".zip.001", ".7z.001", ".rar.001",
        NULL
    };
    for (int i = 0; multi[i]; i++) {
        if (str_iends_with(out, multi[i])) {
            out[strlen(out) - strlen(multi[i])] = '\0';
            goto trim_part;
        }
    }
    char *dot = strrchr(out, '.');
    if (dot && dot > out) *dot = '\0';
trim_part:;
    /* Also strip trailing .part1 / .part01 */
    char *pdot = strrchr(out, '.');
    if (pdot && str_istarts_with(pdot, ".part") && isdigit((unsigned char)pdot[5])) {
        *pdot = '\0';
    }
    if (!out[0]) str_copy(out, cap, "extracted");
}

void format_bytes(uint64_t bytes, char *out, size_t cap) {
    static const char *const units[] = { "B", "KB", "MB", "GB", "TB" };
    double v = (double)bytes;
    int u = 0;
    while (v >= 1024.0 && u < 4) { v /= 1024.0; u++; }
    if (u == 0) snprintf(out, cap, "%llu B", (unsigned long long)bytes);
    else snprintf(out, cap, "%.2f %s", v, units[u]);
}

int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

int64_t now_sec(void) {
    return (int64_t)time(NULL);
}

size_t mask_secrets(const char *in, char *out, size_t cap) {
    static const char *const keys[] = {
        "authorization: bearer", "authorization", "bearer",
        "rd_api_key", "api_key", "apikey", "password",
        "access_token", "refresh_token", "token", NULL
    };
    if (!in || !out || cap == 0) return 0;
    size_t o = 0;
#define PUT(ch) do { if (o + 1 < cap) out[o++] = (ch); } while (0)
#define PUTS(s) do { for (const char *q_ = (s); *q_; q_++) PUT(*q_); } while (0)
    for (const char *p = in; *p;) {
        if (strncmp(p, "://", 3) == 0) {
            const char *a = p + 3;
            const char *end = a + strcspn(a, "/?# \t\r\n\"'<>");
            const char *at = NULL;
            for (const char *q = a; q < end; q++) if (*q == '@') at = q;
            PUTS("://");
            if (at) { PUTS("***"); p = at; }
            else { p = a; }
            continue;
        }
        int matched = -1;
        if (p == in || !isalnum((unsigned char)p[-1])) {
            for (int i = 0; keys[i]; i++) {
                size_t kl = strlen(keys[i]);
                if (strncasecmp(p, keys[i], kl) == 0) {
                    char next = p[kl];
                    if (next == '=' || next == ':' || next == '"' || next == ' ') {
                        matched = i;
                        break;
                    }
                }
            }
        }
        if (matched < 0) { PUT(*p); p++; continue; }
        for (size_t i = strlen(keys[matched]); i > 0; i--, p++) PUT(*p);
        while (*p == ':' || *p == '=' || *p == ' ' || *p == '"') { PUT(*p); p++; }
        size_t vlen = strcspn(p, "&# \t\r\n\"',;}");
        if (vlen > 0) { PUTS("***"); p += vlen; }
    }
#undef PUT
#undef PUTS
    out[o < cap ? o : cap - 1] = '\0';
    return o;
}

/* ================= Pure C FIPS 180-4 SHA-256 ================= */

typedef struct {
    uint32_t state[8];
    uint64_t bitlen;
    uint8_t  data[64];
    size_t   datalen;
} sha256_ctx_t;

static const uint32_t K256[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
};

static inline uint32_t rotr32(uint32_t x, uint32_t n) { return (x >> n) | (x << (32 - n)); }

static void sha256_transform(sha256_ctx_t *ctx, const uint8_t d[64]) {
    uint32_t m[64];
    for (int i = 0; i < 16; i++) {
        m[i] = ((uint32_t)d[i*4] << 24) | ((uint32_t)d[i*4+1] << 16) |
               ((uint32_t)d[i*4+2] << 8) | (uint32_t)d[i*4+3];
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rotr32(m[i-15], 7) ^ rotr32(m[i-15], 18) ^ (m[i-15] >> 3);
        uint32_t s1 = rotr32(m[i-2], 17) ^ rotr32(m[i-2], 19) ^ (m[i-2] >> 10);
        m[i] = m[i-16] + s0 + m[i-7] + s1;
    }
    uint32_t a = ctx->state[0], b = ctx->state[1], c = ctx->state[2], dd = ctx->state[3];
    uint32_t e = ctx->state[4], f = ctx->state[5], g = ctx->state[6], h = ctx->state[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + K256[i] + m[i];
        uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = dd + t1;
        dd = c; c = b; b = a; a = t1 + t2;
    }
    ctx->state[0] += a; ctx->state[1] += b; ctx->state[2] += c; ctx->state[3] += dd;
    ctx->state[4] += e; ctx->state[5] += f; ctx->state[6] += g; ctx->state[7] += h;
}

static void sha256_init(sha256_ctx_t *ctx) {
    ctx->datalen = 0;
    ctx->bitlen  = 0;
    ctx->state[0] = 0x6a09e667; ctx->state[1] = 0xbb67ae85;
    ctx->state[2] = 0x3c6ef372; ctx->state[3] = 0xa54ff53a;
    ctx->state[4] = 0x510e527f; ctx->state[5] = 0x9b05688c;
    ctx->state[6] = 0x1f83d9ab; ctx->state[7] = 0x5be0cd19;
}

static void sha256_update(sha256_ctx_t *ctx, const uint8_t *data, size_t len) {
    for (size_t i = 0; i < len; i++) {
        ctx->data[ctx->datalen++] = data[i];
        if (ctx->datalen == 64) {
            sha256_transform(ctx, ctx->data);
            ctx->bitlen += 512;
            ctx->datalen = 0;
        }
    }
}

static void sha256_final_hex(sha256_ctx_t *ctx, char hex_out[65]) {
    size_t i = ctx->datalen;
    ctx->bitlen += (uint64_t)ctx->datalen * 8ULL;
    ctx->data[i++] = 0x80;
    if (i > 56) {
        while (i < 64) ctx->data[i++] = 0;
        sha256_transform(ctx, ctx->data);
        i = 0;
    }
    while (i < 56) ctx->data[i++] = 0;
    for (int j = 7; j >= 0; j--) {
        ctx->data[56 + (7 - j)] = (uint8_t)((ctx->bitlen >> (j * 8)) & 0xFF);
    }
    sha256_transform(ctx, ctx->data);
    static const char hx[] = "0123456789abcdef";
    for (int k = 0; k < 8; k++) {
        for (int b = 3; b >= 0; b--) {
            uint8_t v = (uint8_t)((ctx->state[k] >> (b * 8)) & 0xFF);
            hex_out[k * 8 + (3 - b) * 2]     = hx[v >> 4];
            hex_out[k * 8 + (3 - b) * 2 + 1] = hx[v & 0xF];
        }
    }
    hex_out[64] = '\0';
}

void sha256_bytes(const void *data, size_t len, char hex_out[65]) {
    sha256_ctx_t ctx;
    sha256_init(&ctx);
    if (data && len > 0) sha256_update(&ctx, (const uint8_t *)data, len);
    sha256_final_hex(&ctx, hex_out);
}

int sha256_file(const char *path, char hex_out[65], volatile int *cancel_flag) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    uint8_t *buf = malloc(262144);
    if (!buf) { fclose(f); return -1; }
    sha256_ctx_t ctx;
    sha256_init(&ctx);
    size_t n;
    int cancelled = 0;
    while ((n = fread(buf, 1, 262144, f)) > 0) {
        if (cancel_flag && *cancel_flag) { cancelled = 1; break; }
        sha256_update(&ctx, buf, n);
    }
    int err = ferror(f);
    free(buf);
    fclose(f);
    if (err || cancelled) return -1;
    sha256_final_hex(&ctx, hex_out);
    return 0;
}

int read_entire_file(const char *path, char **out_buf, size_t *out_len, size_t max_bytes) {
    *out_buf = NULL;
    if (out_len) *out_len = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return -1; }
    long sz = ftell(f);
    if (sz < 0 || (size_t)sz > max_bytes) { fclose(f); return -1; }
    if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); return -1; }
    char *buf = malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return -1; }
    size_t rd = sz > 0 ? fread(buf, 1, (size_t)sz, f) : 0;
    fclose(f);
    buf[rd] = '\0';
    *out_buf = buf;
    if (out_len) *out_len = rd;
    return 0;
}

int write_file_atomic(const char *path, const void *data, size_t len) {
    char tmp[1088];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return -1;
    if (len > 0 && fwrite(data, 1, len, f) != len) {
        fclose(f);
        unlink(tmp);
        return -1;
    }
    fflush(f);
    if (fclose(f) != 0) {
        unlink(tmp);
        return -1;
    }
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

int mkdir_p(const char *dir) {
    if (!dir || !*dir) return -1;
    char tmp[1024];
    str_copy(tmp, sizeof(tmp), dir);
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') tmp[--len] = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0777) != 0 && errno != EEXIST) return -1;
            *p = '/';
        }
    }
    if (mkdir(tmp, 0777) != 0 && errno != EEXIST) return -1;
    return 0;
}

int thread_spawn(pthread_t *out, void *(*fn)(void *), void *arg) {
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) return -1;
    pthread_attr_setstacksize(&attr, APP_THREAD_STACK_BYTES);
    int rc = pthread_create(out, &attr, fn, arg);
    pthread_attr_destroy(&attr);
    return rc == 0 ? 0 : -1;
}

int thread_spawn_detached(void *(*fn)(void *), void *arg) {
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) return -1;
    pthread_attr_setstacksize(&attr, APP_THREAD_STACK_BYTES);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t t;
    int rc = pthread_create(&t, &attr, fn, arg);
    pthread_attr_destroy(&attr);
    return rc == 0 ? 0 : -1;
}
