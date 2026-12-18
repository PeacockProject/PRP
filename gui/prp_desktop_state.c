// prpd state-file reader/parser (see prp_desktop_state.h).

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "prp_desktop_state.h"

#define DESKTOP_MARKER_MAX_AGE_SEC 30

const char *prp_desktop_state_dir(const char *override_dir) {
    if(override_dir && *override_dir) return override_dir;
    const char *env = getenv("PRP_STATE_DIR");
    if(env && *env) return env;
    return "/run/prpd";
}

static char *read_whole_file(const char *path, size_t *len_out) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if(fd < 0) return NULL;
    struct stat st;
    if(fstat(fd, &st) != 0 || st.st_size < 0 || st.st_size > 256 * 1024) {
        close(fd);
        return NULL;
    }
    size_t cap = (size_t)st.st_size + 1;
    char *buf = (char *)malloc(cap);
    if(!buf) {
        close(fd);
        return NULL;
    }
    size_t len = 0;
    for(;;) {
        if(len + 1 >= cap) {
            size_t ncap = cap * 2;
            char *nb = (char *)realloc(buf, ncap);
            if(!nb) {
                free(buf);
                close(fd);
                return NULL;
            }
            buf = nb;
            cap = ncap;
        }
        ssize_t n = read(fd, buf + len, cap - len - 1);
        if(n > 0) {
            len += (size_t)n;
            continue;
        }
        if(n < 0 && errno == EINTR) continue;
        break;
    }
    close(fd);
    buf[len] = '\0';
    if(len_out) *len_out = len;
    return buf;
}

static const char *skip_ws(const char *p) {
    while(*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    return p;
}

// Find `"key"` followed by ':' and return the pointer to the value start.
// Only matches at object-key positions (preceded by '{' or ',') so string
// values that happen to contain the key text are not confused with fields.
static const char *json_find_key(const char *json, const char *key) {
    if(!json || !key) return NULL;
    size_t klen = strlen(key);
    const char *p = json;
    int in_str = 0;
    int esc = 0;
    int depth = 0;
    for(; *p; p++) {
        char c = *p;
        if(in_str) {
            if(esc) { esc = 0; continue; }
            if(c == '\\') { esc = 1; continue; }
            if(c == '"') in_str = 0;
            continue;
        }
        if(c == '"') {
            // Candidate key if we're at object depth and next chars match "key".
            if(depth == 1 && strncmp(p + 1, key, klen) == 0 && p[1 + klen] == '"') {
                const char *q = skip_ws(p + 2 + klen);
                if(*q == ':') return skip_ws(q + 1);
            }
            in_str = 1;
            continue;
        }
        if(c == '{' || c == '[') depth++;
        else if(c == '}' || c == ']') {
            if(depth > 0) depth--;
            if(depth == 0) return NULL; // left the outer object without finding it
        }
    }
    return NULL;
}

static int hex_val(char c) {
    if(c >= '0' && c <= '9') return c - '0';
    if(c >= 'a' && c <= 'f') return c - 'a' + 10;
    if(c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Parse a JSON string at src (which must point at '"'). Copies decoded UTF-8
// (including \uXXXX -> UTF-8) into out, truncated to cap-1. Returns pointer
// just past the closing quote, or NULL on malformed input.
static const char *json_read_string(const char *src, char *out, size_t cap) {
    if(!src || *src != '"') return NULL;
    const char *p = src + 1;
    size_t o = 0;
    while(*p) {
        unsigned char c = (unsigned char)*p++;
        if(c == '"') {
            if(cap) out[o < cap ? o : cap - 1] = '\0';
            return p;
        }
        if(c < 0x20) return NULL;
        if(c != '\\') {
            if(cap && o + 1 < cap) out[o] = (char)c;
            if(o + 1 < cap) o++;
            else if(cap) o = cap - 1;
            continue;
        }
        if(!*p) return NULL;
        char e = *p++;
        char outc = 0;
        if(e == '"' || e == '\\' || e == '/') outc = e;
        else if(e == 'b') outc = '\b';
        else if(e == 'f') outc = '\f';
        else if(e == 'n') outc = '\n';
        else if(e == 'r') outc = '\r';
        else if(e == 't') outc = '\t';
        else if(e == 'u') {
            unsigned cp = 0;
            for(int i = 0; i < 4; i++) {
                int hv = hex_val(p[i]);
                if(hv < 0) return NULL;
                cp = (cp << 4) | (unsigned)hv;
            }
            p += 4;
            // Handle a UTF-16 surrogate pair.
            if(cp >= 0xD800 && cp <= 0xDBFF && p[0] == '\\' && p[1] == 'u') {
                unsigned lo = 0;
                int ok = 1;
                for(int i = 0; i < 4; i++) {
                    int hv = hex_val(p[2 + i]);
                    if(hv < 0) { ok = 0; break; }
                    lo = (lo << 4) | (unsigned)hv;
                }
                if(ok && lo >= 0xDC00 && lo <= 0xDFFF) {
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    p += 6;
                }
            }
            if(cp < 0x80) {
                outc = (char)cp;
            } else {
                char utf8[4];
                size_t ulen = 0;
                if(cp < 0x800) {
                    utf8[0] = (char)(0xC0 | (cp >> 6));
                    utf8[1] = (char)(0x80 | (cp & 0x3F));
                    ulen = 2;
                } else if(cp < 0x10000) {
                    utf8[0] = (char)(0xE0 | (cp >> 12));
                    utf8[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
                    utf8[2] = (char)(0x80 | (cp & 0x3F));
                    ulen = 3;
                } else {
                    utf8[0] = (char)(0xF0 | (cp >> 18));
                    utf8[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
                    utf8[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
                    utf8[3] = (char)(0x80 | (cp & 0x3F));
                    ulen = 4;
                }
                for(size_t i = 0; i < ulen; i++) {
                    if(cap && o + 1 < cap) out[o++] = utf8[i];
                }
                continue;
            }
        } else {
            return NULL;
        }
        if(cap && o + 1 < cap) out[o++] = outc;
        if(cap && o + 1 > cap) o = cap - 1;
    }
    return NULL;
}

static void json_read_string_field(const char *json, const char *key, char *out, size_t cap) {
    if(!out || cap == 0) return;
    const char *v = json_find_key(json, key);
    if(!v || *v != '"') return;
    json_read_string(v, out, cap);
}

static int json_read_int_field(const char *json, const char *key, int fallback) {
    const char *v = json_find_key(json, key);
    if(!v) return fallback;
    if(*v != '-' && (*v < '0' || *v > '9')) return fallback;
    char *end = NULL;
    long n = strtol(v, &end, 10);
    if(end == v) return fallback;
    return (int)n;
}

static bool json_read_bool_field(const char *json, const char *key, bool fallback) {
    const char *v = json_find_key(json, key);
    if(!v) return fallback;
    if(strncmp(v, "true", 4) == 0) return true;
    if(strncmp(v, "false", 5) == 0) return false;
    return fallback;
}

// Extract the balanced JSON object/array at `start` into out.
static void extract_json_container(const char *start, char *out, size_t cap) {
    if(!start || !out || cap == 0 || (*start != '{' && *start != '[')) return;
    int depth = 0;
    int in_str = 0;
    int esc = 0;
    size_t o = 0;
    for(const char *p = start; *p; p++) {
        char c = *p;
        if(o + 1 < cap) out[o++] = c;
        if(in_str) {
            if(esc) esc = 0;
            else if(c == '\\') esc = 1;
            else if(c == '"') in_str = 0;
            continue;
        }
        if(c == '"') {
            in_str = 1;
            continue;
        }
        if(c == '{' || c == '[') depth++;
        else if(c == '}' || c == ']') {
            depth--;
            if(depth == 0) break;
        }
    }
    out[o] = '\0';
}

void prp_desktop_parse_state_json(const char *json, prp_desktop_snapshot_t *out) {
    if(!out) return;
    memset(out, 0, sizeof(*out));
    if(!json || !*json) return;

    bool desktop_flag = json_read_bool_field(json, "desktop", false);
    json_read_string_field(json, "deviceName", out->device_name, sizeof(out->device_name));
    json_read_string_field(json, "codename", out->codename, sizeof(out->codename));
    json_read_string_field(json, "sessionId", out->session_id, sizeof(out->session_id));

    const char *at = json_find_key(json, "activeTask");
    if(at && *at == '{') {
        char obj[8192];
        extract_json_container(at, obj, sizeof(obj));
        out->task_active = true;
        json_read_string_field(obj, "id", out->task_id, sizeof(out->task_id));
        json_read_string_field(obj, "kind", out->task_kind, sizeof(out->task_kind));
        json_read_string_field(obj, "state", out->task_state, sizeof(out->task_state));
        json_read_string_field(obj, "title", out->task_title, sizeof(out->task_title));
        out->task_step = json_read_int_field(obj, "step", 0);
        out->task_step_total = json_read_int_field(obj, "stepTotal", 0);
        out->task_percent = json_read_int_field(obj, "percent", 0);
        if(out->task_percent < 0) out->task_percent = 0;
        if(out->task_percent > 100) out->task_percent = 100;
    }
    // Desktop connectivity is keyed off the marker file by prp_desktop_read_state;
    // remember the JSON flag in task_state? No: leave desktop_connected for caller.
    (void)desktop_flag;
}

int prp_desktop_read_state(const char *dir, prp_desktop_snapshot_t *out) {
    if(!out) return 0;
    memset(out, 0, sizeof(*out));
    if(!dir || !*dir) dir = prp_desktop_state_dir(NULL);

    char path[512];
    snprintf(path, sizeof(path), "%s/state", dir);
    char *json = read_whole_file(path, NULL);
    if(json) {
        prp_desktop_parse_state_json(json, out);
        free(json);
    }

    snprintf(path, sizeof(path), "%s/desktop", dir);
    struct stat st;
    int connected = 0;
    if(stat(path, &st) == 0) {
        time_t now = time(NULL);
        long age = (long)(now - st.st_mtime);
        // Marker mtime is refreshed by prpd on every heartbeat (5s) and prpd
        // unlinks it on lease timeout; allow ample slack for clock jitter.
        if(age <= DESKTOP_MARKER_MAX_AGE_SEC && age >= -DESKTOP_MARKER_MAX_AGE_SEC) connected = 1;
    }
    out->desktop_connected = connected != 0;
    return connected;
}

bool prp_desktop_task_lock_held(const char *dir) {
    if(!dir || !*dir) dir = prp_desktop_state_dir(NULL);
    char path[512];
    snprintf(path, sizeof(path), "%s/task.lock", dir);
    int fd = open(path, O_RDWR | O_CLOEXEC);
    if(fd < 0) fd = open(path, O_RDONLY | O_CLOEXEC);
    if(fd < 0) return false;
    bool held = false;
    if(flock(fd, LOCK_EX | LOCK_NB) != 0) {
        if(errno == EWOULDBLOCK || errno == EAGAIN) held = true;
    } else {
        (void)flock(fd, LOCK_UN);
    }
    close(fd);
    return held;
}
