// Minimal JSON reader and writer for the external-tool bridge (bridge.c).
// Enough for small command messages: no streaming, numbers as doubles.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum { JSON_NULL, JSON_BOOL, JSON_NUM, JSON_STR, JSON_ARR, JSON_OBJ } json_type_t;

typedef struct json {
    json_type_t type;
    bool b;
    double num;
    char *str;                  // JSON_STR (UTF-8, unescaped)
    int n;                      // JSON_ARR / JSON_OBJ: number of children
    struct json *kids;          // the children
    char **keys;                // JSON_OBJ: a key per child
} json_t;

json_t *json_parse(const char *text);       // NULL on a syntax error
void json_free(json_t *j);
const json_t *json_get(const json_t *obj, const char *key);   // NULL if absent or not an object
const json_t *json_at(const json_t *arr, int i);              // NULL if out of range
// A whole number, also from a string such as "0x7f7a10"; false if there is none.
bool json_int(const json_t *j, int64_t *out);
bool json_truthy(const json_t *j);          // true, or a nonzero number

// Growable output buffer.
typedef struct { char *s; size_t len, cap; } sbuf_t;
void sb_printf(sbuf_t *b, const char *fmt, ...);
void sb_str(sbuf_t *b, const char *s);      // as a quoted, escaped JSON string
void sb_json(sbuf_t *b, const json_t *j);   // a parsed value written back out
void sb_free(sbuf_t *b);
