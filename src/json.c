// Minimal JSON reader and writer (see json.h).
#include "json.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { const char *p; int depth; } rd_t;

static void skip_ws(rd_t *r) { while (*r->p == ' ' || *r->p == '\t' || *r->p == '\n' || *r->p == '\r') r->p++; }

static void put_utf8(char **o, unsigned c)
{
    if (c < 0x80) *(*o)++ = (char)c;
    else if (c < 0x800) { *(*o)++ = (char)(0xc0 | c >> 6); *(*o)++ = (char)(0x80 | (c & 0x3f)); }
    else if (c < 0x10000) { *(*o)++ = (char)(0xe0 | c >> 12); *(*o)++ = (char)(0x80 | (c >> 6 & 0x3f)); *(*o)++ = (char)(0x80 | (c & 0x3f)); }
    else { *(*o)++ = (char)(0xf0 | c >> 18); *(*o)++ = (char)(0x80 | (c >> 12 & 0x3f)); *(*o)++ = (char)(0x80 | (c >> 6 & 0x3f)); *(*o)++ = (char)(0x80 | (c & 0x3f)); }
}

static bool hex4(const char *p, unsigned *v)
{
    *v = 0;
    for (int i = 0; i < 4; i++) {
        char c = p[i];
        int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (d < 0) return false;
        *v = *v << 4 | (unsigned)d;
    }
    return true;
}

// A string at r->p (just past the opening quote). The unescaped text is never
// longer than the escaped one, so the source length bounds the allocation.
static char *read_string(rd_t *r)
{
    const char *end = r->p;
    while (*end && *end != '"') { if (*end == '\\' && end[1]) end++; end++; }
    if (*end != '"') return NULL;
    char *s = malloc((size_t)(end - r->p) + 1), *o = s;
    if (!s) return NULL;
    while (r->p < end) {
        char c = *r->p++;
        if (c != '\\') { *o++ = c; continue; }
        c = *r->p++;
        switch (c) {
        case 'n': *o++ = '\n'; break;
        case 't': *o++ = '\t'; break;
        case 'r': *o++ = '\r'; break;
        case 'b': *o++ = '\b'; break;
        case 'f': *o++ = '\f'; break;
        case 'u': {
            unsigned u;
            if (!hex4(r->p, &u)) { free(s); return NULL; }
            r->p += 4;
            if (u >= 0xd800 && u < 0xdc00 && r->p[0] == '\\' && r->p[1] == 'u') {   // surrogate pair
                unsigned lo;
                if (hex4(r->p + 2, &lo) && lo >= 0xdc00 && lo < 0xe000) { u = 0x10000 + ((u - 0xd800) << 10) + (lo - 0xdc00); r->p += 6; }
            }
            put_utf8(&o, u);
            break;
        }
        default: *o++ = c; break;      // \" \\ \/
        }
    }
    *o = 0;
    r->p = end + 1;
    return s;
}

static bool read_value(rd_t *r, json_t *j);

static bool add_kid(json_t *j, int *cap)
{
    if (j->n < *cap) return true;
    int nc = *cap ? *cap * 2 : 4;
    json_t *k = realloc(j->kids, (size_t)nc * sizeof *k);
    if (!k) return false;
    j->kids = k;
    if (j->type == JSON_OBJ) {
        char **keys = realloc(j->keys, (size_t)nc * sizeof *keys);
        if (!keys) return false;
        j->keys = keys;
    }
    *cap = nc;
    return true;
}

static bool read_value(rd_t *r, json_t *j)
{
    memset(j, 0, sizeof *j);
    skip_ws(r);
    if (++r->depth > 64) return false;
    bool ok = true;
    char c = *r->p;
    if (c == '{' || c == '[') {
        j->type = c == '{' ? JSON_OBJ : JSON_ARR;
        char close = c == '{' ? '}' : ']';
        int cap = 0;
        r->p++;
        skip_ws(r);
        if (*r->p == close) r->p++;
        else for (;;) {
            if (!add_kid(j, &cap)) { ok = false; break; }
            if (j->type == JSON_OBJ) {
                skip_ws(r);
                if (*r->p != '"') { ok = false; break; }
                r->p++;
                char *key = read_string(r);
                if (!key) { ok = false; break; }
                skip_ws(r);
                if (*r->p != ':') { free(key); ok = false; break; }
                r->p++;
                j->keys[j->n] = key;
            }
            if (!read_value(r, &j->kids[j->n])) { if (j->type == JSON_OBJ) free(j->keys[j->n]); ok = false; break; }
            j->n++;
            skip_ws(r);
            if (*r->p == ',') { r->p++; continue; }
            if (*r->p == close) { r->p++; break; }
            ok = false;
            break;
        }
    } else if (c == '"') {
        r->p++;
        j->type = JSON_STR;
        ok = (j->str = read_string(r)) != NULL;
    } else if (!strncmp(r->p, "true", 4)) { j->type = JSON_BOOL; j->b = true; r->p += 4; }
    else if (!strncmp(r->p, "false", 5)) { j->type = JSON_BOOL; r->p += 5; }
    else if (!strncmp(r->p, "null", 4)) { j->type = JSON_NULL; r->p += 4; }
    else {
        char *end;
        j->type = JSON_NUM;
        j->num = strtod(r->p, &end);
        ok = end != r->p;
        r->p = end;
    }
    r->depth--;
    return ok;
}

static void free_inner(json_t *j)
{
    for (int i = 0; i < j->n; i++) {
        free_inner(&j->kids[i]);
        if (j->keys) free(j->keys[i]);
    }
    free(j->kids);
    free(j->keys);
    free(j->str);
}

json_t *json_parse(const char *text)
{
    json_t *j = malloc(sizeof *j);
    if (!j) return NULL;
    rd_t r = { text, 0 };
    bool ok = read_value(&r, j);
    skip_ws(&r);
    if (!ok || *r.p) { free_inner(j); free(j); return NULL; }
    return j;
}

void json_free(json_t *j)
{
    if (!j) return;
    free_inner(j);
    free(j);
}

const json_t *json_get(const json_t *obj, const char *key)
{
    if (!obj || obj->type != JSON_OBJ) return NULL;
    for (int i = 0; i < obj->n; i++)
        if (!strcmp(obj->keys[i], key)) return obj->kids[i].type == JSON_NULL ? NULL : &obj->kids[i];
    return NULL;
}

const json_t *json_at(const json_t *arr, int i)
{
    if (!arr || (arr->type != JSON_ARR && arr->type != JSON_OBJ) || i < 0 || i >= arr->n) return NULL;
    return &arr->kids[i];
}

bool json_int(const json_t *j, int64_t *out)
{
    if (!j) return false;
    if (j->type == JSON_NUM) {
        if (j->num != (double)(int64_t)j->num) return false;
        *out = (int64_t)j->num;
        return true;
    }
    if (j->type == JSON_STR && *j->str) {
        char *end;
        long long v = strtoll(j->str, &end, 0);     // decimal, or 0x... hex
        if (*end) return false;
        *out = v;
        return true;
    }
    return false;
}

bool json_truthy(const json_t *j)
{
    return j && ((j->type == JSON_BOOL && j->b) || (j->type == JSON_NUM && j->num != 0));
}

/* ---------------------------------------------------------------- */

static bool sb_reserve(sbuf_t *b, size_t more)
{
    if (b->len + more + 1 <= b->cap) return true;
    size_t nc = b->cap ? b->cap : 256;
    while (nc < b->len + more + 1) nc *= 2;
    char *s = realloc(b->s, nc);
    if (!s) return false;
    b->s = s;
    b->cap = nc;
    return true;
}

void sb_printf(sbuf_t *b, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0 || !sb_reserve(b, (size_t)n)) return;
    va_start(ap, fmt);
    vsnprintf(b->s + b->len, (size_t)n + 1, fmt, ap);
    va_end(ap);
    b->len += (size_t)n;
}

void sb_str(sbuf_t *b, const char *s)
{
    sb_printf(b, "\"");
    for (; s && *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') sb_printf(b, "\\%c", c);
        else if (c == '\n') sb_printf(b, "\\n");
        else if (c < 0x20) sb_printf(b, "\\u%04x", c);
        else sb_printf(b, "%c", c);
    }
    sb_printf(b, "\"");
}

void sb_json(sbuf_t *b, const json_t *j)
{
    if (!j) { sb_printf(b, "null"); return; }
    switch (j->type) {
    case JSON_NULL: sb_printf(b, "null"); break;
    case JSON_BOOL: sb_printf(b, j->b ? "true" : "false"); break;
    case JSON_NUM:
        if (j->num == (double)(int64_t)j->num) sb_printf(b, "%lld", (long long)j->num);
        else sb_printf(b, "%.17g", j->num);
        break;
    case JSON_STR: sb_str(b, j->str); break;
    case JSON_ARR: case JSON_OBJ:
        sb_printf(b, j->type == JSON_ARR ? "[" : "{");
        for (int i = 0; i < j->n; i++) {
            if (i) sb_printf(b, ",");
            if (j->type == JSON_OBJ) { sb_str(b, j->keys[i]); sb_printf(b, ":"); }
            sb_json(b, &j->kids[i]);
        }
        sb_printf(b, j->type == JSON_ARR ? "]" : "}");
        break;
    }
}

void sb_free(sbuf_t *b)
{
    free(b->s);
    memset(b, 0, sizeof *b);
}
