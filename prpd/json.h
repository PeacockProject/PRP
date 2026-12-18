#ifndef PRPD_JSON_H
#define PRPD_JSON_H

#include <stddef.h>

/* Small JSON DOM parser + string builder for the line-delimited prpd protocol.
 * It is intentionally minimal: enough for protocol params, results and events. */

typedef enum {
    JSON_NULL,
    JSON_BOOL,
    JSON_NUM,
    JSON_STR,
    JSON_ARR,
    JSON_OBJ
} json_type;

typedef struct json_val json_val;
struct json_val {
    json_type type;
    union {
        int boolean;
        double num;
        char *str;
        struct { json_val **items; size_t len; } arr;
        struct { char **keys; json_val **vals; size_t len; } obj;
    } u;
};

json_val *json_parse(const char *text);
json_val *json_clone(const json_val *v);
void json_free(json_val *v);

json_val *json_obj_get(const json_val *obj, const char *key);
const char *json_obj_str(const json_val *obj, const char *key, const char *def);
int json_obj_bool(const json_val *obj, const char *key, int def);
long long json_obj_int(const json_val *obj, const char *key, long long def);
const char *json_str(const json_val *v, const char *def);
long long json_int(const json_val *v, long long def);
int json_bool(const json_val *v, int def);

/* String builder ----------------------------------------------------------- */
typedef struct {
    char *data;
    size_t len;
    size_t cap;
    int oom;
} sbuf;

void sb_init(sbuf *b);
void sb_free(sbuf *b);
void sb_putc(sbuf *b, char c);
void sb_putn(sbuf *b, const char *s, size_t n);
void sb_puts(sbuf *b, const char *s);
void sb_printf(sbuf *b, const char *fmt, ...);
void sb_json_str(sbuf *b, const char *s);   /* emits a quoted JSON string */
void sb_json_key(sbuf *b, const char *key); /* emits "key": */
void json_write(sbuf *b, const json_val *v);

#endif
