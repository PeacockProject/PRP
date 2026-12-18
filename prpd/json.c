/* Minimal JSON DOM parser + string builder. See json.h. */
#include "json.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* ---- string builder ---- */
static int sb_reserve(sbuf *b, size_t extra) {
    if (b->oom) return -1;
    if (b->len + extra + 1 <= b->cap) return 0;
    size_t cap = b->cap ? b->cap : 128;
    while (cap < b->len + extra + 1) cap *= 2;
    char *p = realloc(b->data, cap);
    if (!p) {
        b->oom = 1;
        return -1;
    }
    b->data = p;
    b->cap = cap;
    return 0;
}

void sb_init(sbuf *b) {
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    b->oom = 0;
}

void sb_free(sbuf *b) {
    free(b->data);
    b->data = NULL;
    b->len = b->cap = 0;
    b->oom = 0;
}

void sb_putc(sbuf *b, char c) {
    if (sb_reserve(b, 1) != 0) return;
    b->data[b->len++] = c;
    b->data[b->len] = '\0';
}

void sb_putn(sbuf *b, const char *s, size_t n) {
    if (!s || n == 0) return;
    if (sb_reserve(b, n) != 0) return;
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

void sb_puts(sbuf *b, const char *s) {
    if (!s) s = "";
    sb_putn(b, s, strlen(s));
}

void sb_printf(sbuf *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    int need = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (need < 0) {
        va_end(ap2);
        return;
    }
    if (sb_reserve(b, (size_t)need) != 0) {
        va_end(ap2);
        return;
    }
    vsnprintf(b->data + b->len, (size_t)need + 1, fmt, ap2);
    va_end(ap2);
    b->len += (size_t)need;
}

void sb_json_str(sbuf *b, const char *s) {
    sb_putc(b, '"');
    if (!s) s = "";
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        switch (*p) {
            case '"':  sb_puts(b, "\\\""); break;
            case '\\': sb_puts(b, "\\\\"); break;
            case '\b': sb_puts(b, "\\b"); break;
            case '\f': sb_puts(b, "\\f"); break;
            case '\n': sb_puts(b, "\\n"); break;
            case '\r': sb_puts(b, "\\r"); break;
            case '\t': sb_puts(b, "\\t"); break;
            default:
                if (*p < 0x20) sb_printf(b, "\\u%04x", (unsigned)*p);
                else sb_putc(b, (char)*p);
                break;
        }
    }
    sb_putc(b, '"');
}

void sb_json_key(sbuf *b, const char *key) {
    sb_json_str(b, key);
    sb_putc(b, ':');
}

/* ---- parser ---- */
typedef struct {
    const char *s;
    size_t pos;
    int depth;
} parser;

static void skip_ws(parser *p) {
    while (p->s[p->pos] == ' ' || p->s[p->pos] == '\t' ||
           p->s[p->pos] == '\n' || p->s[p->pos] == '\r')
        p->pos++;
}

static json_val *new_val(json_type ty) {
    json_val *v = calloc(1, sizeof(*v));
    if (v) v->type = ty;
    return v;
}

static int hex4(const char *s, unsigned *out) {
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
        unsigned char c = (unsigned char)s[i];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= c - '0';
        else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
        else return -1;
    }
    *out = v;
    return 0;
}

static void put_utf8(sbuf *b, unsigned cp) {
    if (cp < 0x80) {
        sb_putc(b, (char)cp);
    } else if (cp < 0x800) {
        sb_putc(b, (char)(0xC0 | (cp >> 6)));
        sb_putc(b, (char)(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        sb_putc(b, (char)(0xE0 | (cp >> 12)));
        sb_putc(b, (char)(0x80 | ((cp >> 6) & 0x3F)));
        sb_putc(b, (char)(0x80 | (cp & 0x3F)));
    } else {
        sb_putc(b, (char)(0xF0 | (cp >> 18)));
        sb_putc(b, (char)(0x80 | ((cp >> 12) & 0x3F)));
        sb_putc(b, (char)(0x80 | ((cp >> 6) & 0x3F)));
        sb_putc(b, (char)(0x80 | (cp & 0x3F)));
    }
}

static char *parse_string_raw(parser *p) {
    if (p->s[p->pos] != '"') return NULL;
    p->pos++;
    sbuf b;
    sb_init(&b);
    while (p->s[p->pos]) {
        unsigned char c = (unsigned char)p->s[p->pos++];
        if (c == '"') {
            if (b.oom) {
                sb_free(&b);
                return NULL;
            }
            return b.data ? b.data : strdup("");
        }
        if (c < 0x20) {
            sb_free(&b);
            return NULL;
        }
        if (c != '\\') {
            sb_putc(&b, (char)c);
            continue;
        }
        char e = p->s[p->pos++];
        switch (e) {
            case '"':  sb_putc(&b, '"'); break;
            case '\\': sb_putc(&b, '\\'); break;
            case '/':  sb_putc(&b, '/'); break;
            case 'b':  sb_putc(&b, '\b'); break;
            case 'f':  sb_putc(&b, '\f'); break;
            case 'n':  sb_putc(&b, '\n'); break;
            case 'r':  sb_putc(&b, '\r'); break;
            case 't':  sb_putc(&b, '\t'); break;
            case 'u': {
                unsigned cp;
                if (hex4(p->s + p->pos, &cp) != 0) {
                    sb_free(&b);
                    return NULL;
                }
                p->pos += 4;
                if (cp >= 0xD800 && cp <= 0xDBFF && p->s[p->pos] == '\\' &&
                    p->s[p->pos + 1] == 'u') {
                    unsigned lo;
                    if (hex4(p->s + p->pos + 2, &lo) == 0 && lo >= 0xDC00 && lo <= 0xDFFF) {
                        p->pos += 6;
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    }
                }
                put_utf8(&b, cp);
                break;
            }
            default:
                sb_free(&b);
                return NULL;
        }
    }
    sb_free(&b);
    return NULL;
}

static json_val *parse_value(parser *p);

static json_val *parse_array(parser *p) {
    if (++p->depth > 32) return NULL;
    p->pos++; /* [ */
    json_val *v = new_val(JSON_ARR);
    if (!v) return NULL;
    skip_ws(p);
    if (p->s[p->pos] == ']') {
        p->pos++;
        p->depth--;
        return v;
    }
    for (;;) {
        json_val *item = parse_value(p);
        if (!item) {
            json_free(v);
            return NULL;
        }
        json_val **ni = realloc(v->u.arr.items, (v->u.arr.len + 1) * sizeof(*ni));
        if (!ni) {
            json_free(item);
            json_free(v);
            return NULL;
        }
        v->u.arr.items = ni;
        v->u.arr.items[v->u.arr.len++] = item;
        skip_ws(p);
        if (p->s[p->pos] == ',') {
            p->pos++;
            skip_ws(p);
            continue;
        }
        if (p->s[p->pos] == ']') {
            p->pos++;
            p->depth--;
            return v;
        }
        json_free(v);
        return NULL;
    }
}

static json_val *parse_object(parser *p) {
    if (++p->depth > 32) return NULL;
    p->pos++; /* { */
    json_val *v = new_val(JSON_OBJ);
    if (!v) return NULL;
    skip_ws(p);
    if (p->s[p->pos] == '}') {
        p->pos++;
        p->depth--;
        return v;
    }
    for (;;) {
        skip_ws(p);
        char *key = parse_string_raw(p);
        if (!key) {
            json_free(v);
            return NULL;
        }
        skip_ws(p);
        if (p->s[p->pos] != ':') {
            free(key);
            json_free(v);
            return NULL;
        }
        p->pos++;
        json_val *val = parse_value(p);
        if (!val) {
            free(key);
            json_free(v);
            return NULL;
        }
        char **nk = realloc(v->u.obj.keys, (v->u.obj.len + 1) * sizeof(*nk));
        json_val **nv = realloc(v->u.obj.vals, (v->u.obj.len + 1) * sizeof(*nv));
        if (!nk || !nv) {
            /* realloc may have moved one of them; keep the successful pointer. */
            if (nk) v->u.obj.keys = nk;
            if (nv) v->u.obj.vals = nv;
            free(key);
            json_free(val);
            json_free(v);
            return NULL;
        }
        v->u.obj.keys = nk;
        v->u.obj.vals = nv;
        v->u.obj.keys[v->u.obj.len] = key;
        v->u.obj.vals[v->u.obj.len] = val;
        v->u.obj.len++;
        skip_ws(p);
        if (p->s[p->pos] == ',') {
            p->pos++;
            continue;
        }
        if (p->s[p->pos] == '}') {
            p->pos++;
            p->depth--;
            return v;
        }
        json_free(v);
        return NULL;
    }
}

static json_val *parse_value(parser *p) {
    skip_ws(p);
    const char *s = p->s + p->pos;
    if (*s == '{') return parse_object(p);
    if (*s == '[') return parse_array(p);
    if (*s == '"') {
        char *str = parse_string_raw(p);
        if (!str) return NULL;
        json_val *v = new_val(JSON_STR);
        if (!v) {
            free(str);
            return NULL;
        }
        v->u.str = str;
        return v;
    }
    if (strncmp(s, "true", 4) == 0) {
        p->pos += 4;
        json_val *v = new_val(JSON_BOOL);
        if (v) v->u.boolean = 1;
        return v;
    }
    if (strncmp(s, "false", 5) == 0) {
        p->pos += 5;
        json_val *v = new_val(JSON_BOOL);
        if (v) v->u.boolean = 0;
        return v;
    }
    if (strncmp(s, "null", 4) == 0) {
        p->pos += 4;
        return new_val(JSON_NULL);
    }
    if (*s == '-' || (*s >= '0' && *s <= '9')) {
        char *end = NULL;
        double num = strtod(s, &end);
        if (end == s) return NULL;
        p->pos = (size_t)(end - p->s);
        json_val *v = new_val(JSON_NUM);
        if (v) v->u.num = num;
        return v;
    }
    return NULL;
}

json_val *json_parse(const char *text) {
    if (!text) return NULL;
    parser p = { text, 0, 0 };
    json_val *v = parse_value(&p);
    if (!v) return NULL;
    skip_ws(&p);
    if (p.s[p.pos] != '\0') {
        json_free(v);
        return NULL;
    }
    return v;
}

json_val *json_clone(const json_val *v) {
    if (!v) return NULL;
    json_val *n = calloc(1, sizeof(*n));
    if (!n) return NULL;
    n->type = v->type;
    switch (v->type) {
        case JSON_NULL: break;
        case JSON_BOOL: n->u.boolean = v->u.boolean; break;
        case JSON_NUM: n->u.num = v->u.num; break;
        case JSON_STR:
            n->u.str = strdup(v->u.str ? v->u.str : "");
            if (!n->u.str) { free(n); return NULL; }
            break;
        case JSON_ARR:
            if (v->u.arr.len) {
                n->u.arr.items = calloc(v->u.arr.len, sizeof(json_val *));
                if (!n->u.arr.items) { free(n); return NULL; }
                n->u.arr.len = v->u.arr.len;
                for (size_t i = 0; i < v->u.arr.len; i++) {
                    n->u.arr.items[i] = json_clone(v->u.arr.items[i]);
                    if (!n->u.arr.items[i]) { json_free(n); return NULL; }
                }
            }
            break;
        case JSON_OBJ:
            if (v->u.obj.len) {
                n->u.obj.keys = calloc(v->u.obj.len, sizeof(char *));
                n->u.obj.vals = calloc(v->u.obj.len, sizeof(json_val *));
                if (!n->u.obj.keys || !n->u.obj.vals) {
                    free(n->u.obj.keys); free(n->u.obj.vals); free(n);
                    return NULL;
                }
                n->u.obj.len = v->u.obj.len;
                for (size_t i = 0; i < v->u.obj.len; i++) {
                    n->u.obj.keys[i] = strdup(v->u.obj.keys[i]);
                    n->u.obj.vals[i] = json_clone(v->u.obj.vals[i]);
                    if (!n->u.obj.keys[i] || !n->u.obj.vals[i]) { json_free(n); return NULL; }
                }
            }
            break;
    }
    return n;
}

void json_write(sbuf *b, const json_val *v) {
    if (!v) {
        sb_puts(b, "null");
        return;
    }
    switch (v->type) {
        case JSON_NULL:
            sb_puts(b, "null");
            break;
        case JSON_BOOL:
            sb_puts(b, v->u.boolean ? "true" : "false");
            break;
        case JSON_NUM: {
            double d = v->u.num;
            long long i = (long long)d;
            if ((double)i == d) sb_printf(b, "%lld", i);
            else sb_printf(b, "%.15g", d);
            break;
        }
        case JSON_STR:
            sb_json_str(b, v->u.str ? v->u.str : "");
            break;
        case JSON_ARR:
            sb_putc(b, '[');
            for (size_t i = 0; i < v->u.arr.len; i++) {
                if (i) sb_putc(b, ',');
                json_write(b, v->u.arr.items[i]);
            }
            sb_putc(b, ']');
            break;
        case JSON_OBJ:
            sb_putc(b, '{');
            for (size_t i = 0; i < v->u.obj.len; i++) {
                if (i) sb_putc(b, ',');
                sb_json_key(b, v->u.obj.keys[i]);
                json_write(b, v->u.obj.vals[i]);
            }
            sb_putc(b, '}');
            break;
    }
}

void json_free(json_val *v) {
    if (!v) return;
    if (v->type == JSON_STR) {
        free(v->u.str);
    } else if (v->type == JSON_ARR) {
        for (size_t i = 0; i < v->u.arr.len; i++) json_free(v->u.arr.items[i]);
        free(v->u.arr.items);
    } else if (v->type == JSON_OBJ) {
        for (size_t i = 0; i < v->u.obj.len; i++) {
            free(v->u.obj.keys[i]);
            json_free(v->u.obj.vals[i]);
        }
        free(v->u.obj.keys);
        free(v->u.obj.vals);
    }
    free(v);
}

json_val *json_obj_get(const json_val *obj, const char *key) {
    if (!obj || obj->type != JSON_OBJ || !key) return NULL;
    for (size_t i = 0; i < obj->u.obj.len; i++) {
        if (strcmp(obj->u.obj.keys[i], key) == 0) return obj->u.obj.vals[i];
    }
    return NULL;
}

const char *json_obj_str(const json_val *obj, const char *key, const char *def) {
    json_val *v = json_obj_get(obj, key);
    return json_str(v, def);
}

int json_obj_bool(const json_val *obj, const char *key, int def) {
    return json_bool(json_obj_get(obj, key), def);
}

long long json_obj_int(const json_val *obj, const char *key, long long def) {
    return json_int(json_obj_get(obj, key), def);
}

const char *json_str(const json_val *v, const char *def) {
    if (!v || v->type != JSON_STR) return def;
    return v->u.str;
}

long long json_int(const json_val *v, long long def) {
    if (!v || v->type != JSON_NUM) return def;
    return (long long)v->u.num;
}

int json_bool(const json_val *v, int def) {
    if (!v) return def;
    if (v->type == JSON_BOOL) return v->u.boolean;
    if (v->type == JSON_NUM) return v->u.num != 0;
    if (v->type == JSON_STR) {
        const char *s = v->u.str;
        if (!strcasecmp(s, "true") || !strcasecmp(s, "yes") || strcmp(s, "1") == 0) return 1;
        if (!strcasecmp(s, "false") || !strcasecmp(s, "no") || strcmp(s, "0") == 0) return 0;
    }
    return def;
}
