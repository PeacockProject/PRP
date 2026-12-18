/* Install preflight prompts, clock/package resource forwarding. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "daemon.h"
#include "state.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>
#include <time.h>
#include <unistd.h>

static const char *valid_flavor_chars(const char *s) {
    if (!s || !*s || strlen(s) > 79) return NULL;
    if (!strcmp(s, ".") || !strcmp(s, "..")) return NULL;
    for (const char *p = s; *p; p++) {
        if (!(isalnum((unsigned char)*p) || *p == '.' || *p == '_' || *p == '-')) return NULL;
    }
    return s;
}

static int get_value_raw(json_val *result, const char *field, char *out, size_t cap, int trim) {
    if (!out || cap == 0) return 0;
    out[0] = '\0';
    json_val *vals = json_obj_get(result, "values");
    if (!vals || vals->type != JSON_OBJ) vals = result;
    json_val *v = json_obj_get(vals, field);
    if (!v) return 0;
    if (v->type == JSON_STR) {
        snprintf(out, cap, "%s", v->u.str ? v->u.str : "");
    } else if (v->type == JSON_BOOL) {
        snprintf(out, cap, "%s", v->u.boolean ? "true" : "false");
    } else if (v->type == JSON_NUM) {
        long long n = (long long)v->u.num;
        if ((double)n == v->u.num) snprintf(out, cap, "%lld", n);
        else snprintf(out, cap, "%g", v->u.num);
    } else {
        return 0;
    }
    if (trim) util_trim(out);
    else {
        size_t n = strlen(out);
        while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r')) out[--n] = '\0';
    }
    return out[0] != '\0';
}

static int valid_proxy_port(const char *s) {
    if (!s || !*s) return 0;
    long v = 0;
    size_t n = 0;
    for (const char *p = s; *p; p++, n++) {
        if (*p < '0' || *p > '9') return 0;
        if (n >= 5) return 0;
        v = v * 10 + (*p - '0');
    }
    return v >= 1 && v <= 65535;
}

/* Desktop internet forwarding exposes a loopback HTTP proxy. Only accept
 * http://<loopback>:<port> so the daemon can never be pointed at an arbitrary
 * host or scheme. */
static int valid_proxy_url(const char *s) {
    if (!s || strncasecmp(s, "http://", 7) != 0) return 0;
    const char *p = s + 7;
    const char *port = NULL;
    if (*p == '[') {
        if (strncmp(p, "[::1]", 5) != 0 || p[5] != ':') return 0;
        port = p + 6;
    } else {
        const char *colon = strchr(p, ':');
        if (!colon) return 0;
        size_t hl = (size_t)(colon - p);
        if (!((hl == 9 && !strncmp(p, "127.0.0.1", 9)) ||
              (hl == 9 && !strncasecmp(p, "localhost", 9)))) return 0;
        port = colon + 1;
    }
    return valid_proxy_port(port);
}

static int proxy_from_params(task_t *t, char *out, size_t cap) {
    if (out && cap) out[0] = '\0';
    if (!t || !t->params || t->params->type != JSON_OBJ) return 0;
    const char *raw = NULL;
    json_val *v = json_obj_get(t->params, "proxy");
    if (v && v->type == JSON_STR) raw = v->u.str;
    if (!raw || !*raw) {
        json_val *opts = json_obj_get(t->params, "options");
        if (opts && opts->type == JSON_OBJ) {
            v = json_obj_get(opts, "proxy");
            if (v && v->type == JSON_STR) raw = v->u.str;
        }
    }
    if (!raw || !*raw) return 0;
    char buf[192];
    snprintf(buf, sizeof buf, "%s", raw);
    util_trim(buf);
    if (!*buf) return 0;
    if (!valid_proxy_url(buf)) return -1;
    if (out && cap) snprintf(out, cap, "%s", buf);
    return 1;
}

static json_val *flavor_options_array(task_t *t) {
    if (!t->params || t->params->type != JSON_OBJ) return NULL;
    json_val *opts = json_obj_get(t->params, "options");
    if (opts && opts->type == JSON_OBJ) {
        json_val *a = json_obj_get(opts, "flavors");
        if (a && a->type == JSON_ARR && a->u.arr.len > 0) return a;
        a = json_obj_get(opts, "flavorOptions");
        if (a && a->type == JSON_ARR && a->u.arr.len > 0) return a;
    }
    json_val *a = json_obj_get(t->params, "flavors");
    if (a && a->type == JSON_ARR && a->u.arr.len > 0) return a;
    return NULL;
}

static void option_value_label(json_val *item, char *val, size_t val_cap,
                               char *label, size_t label_cap) {
    val[0] = label[0] = '\0';
    if (item && item->type == JSON_STR) {
        snprintf(val, val_cap, "%s", item->u.str ? item->u.str : "");
        snprintf(label, label_cap, "%s", val);
        return;
    }
    if (!item || item->type != JSON_OBJ) return;
    const char *v = json_obj_str(item, "value", NULL);
    if (!v || !*v) v = json_obj_str(item, "id", NULL);
    if (!v || !*v) v = json_obj_str(item, "name", NULL);
    if (!v || !*v) v = json_obj_str(item, "slug", "");
    const char *l = json_obj_str(item, "label", NULL);
    if (!l || !*l) l = json_obj_str(item, "name", NULL);
    if (!l || !*l) l = json_obj_str(item, "title", NULL);
    if (!l || !*l) l = v;
    snprintf(val, val_cap, "%s", v ? v : "");
    snprintf(label, label_cap, "%s", l ? l : "");
}

static int flavor_allowed(task_t *t, const char *flavor) {
    json_val *arr = flavor_options_array(t);
    if (!arr) return 1;
    for (size_t i = 0; i < arr->u.arr.len; i++) {
        char v[128], l[192];
        option_value_label(arr->u.arr.items[i], v, sizeof v, l, sizeof l);
        if (!strcasecmp(flavor, v) || !strcasecmp(flavor, l)) return 1;
    }
    return 0;
}

static void append_prompt_fields_strings(sbuf *fields, const char *id, const char *type,
                                         const char *label, int required, const char *help) {
    sb_putc(fields, '{');
    sb_json_key(fields, "id"); sb_json_str(fields, id); sb_putc(fields, ',');
    sb_json_key(fields, "type"); sb_json_str(fields, type); sb_putc(fields, ',');
    sb_json_key(fields, "label"); sb_json_str(fields, label); sb_putc(fields, ',');
    sb_json_key(fields, "required"); sb_puts(fields, required ? "true" : "false");
    if (help && *help) {
        sb_putc(fields, ',');
        sb_json_key(fields, "help"); sb_json_str(fields, help);
    }
}

static void cb_preflight_clock(daemon_t *d, pending_t *p, int ok, json_val *result,
                               const char *code, const char *msg);
static void cb_ask_clock(daemon_t *d, pending_t *p, int ok, json_val *result,
                         const char *code, const char *msg);
static void cb_ask_packages(daemon_t *d, pending_t *p, int ok, json_val *result,
                            const char *code, const char *msg);

static task_t *task_for_pending(daemon_t *d, pending_t *p) {
    task_t *t = &d->task;
    if (!t->present || !t->active) return NULL;
    if (!p || strcmp(t->id, p->task_id) != 0) return NULL;
    return t;
}

static void prompt_wrapper_cb(daemon_t *d, pending_t *p, int ok, json_val *result,
                              const char *code, const char *msg);

static void send_prompt_request(daemon_t *d, task_t *t, int stage, const char *kind,
                                const char *title, const char *message,
                                const char *fields_json, int destructive) {
    d->prompt_counter++;
    char prompt_id[32];
    snprintf(prompt_id, sizeof prompt_id, "p%lu", d->prompt_counter);
    sbuf params;
    sb_init(&params);
    sb_putc(&params, '{');
    sb_json_key(&params, "promptId"); sb_json_str(&params, prompt_id); sb_putc(&params, ',');
    sb_json_key(&params, "kind"); sb_json_str(&params, kind); sb_putc(&params, ',');
    sb_json_key(&params, "title"); sb_json_str(&params, title); sb_putc(&params, ',');
    sb_json_key(&params, "message"); sb_json_str(&params, message); sb_putc(&params, ',');
    sb_json_key(&params, "fields"); sb_puts(&params, fields_json);
    if (destructive) {
        sb_putc(&params, ',');
        sb_json_key(&params, "destructive"); sb_puts(&params, "true");
    }
    sb_putc(&params, '}');
    pending_request(d, "prompt", params.data, t->id, PRPD_PROMPT_TIMEOUT_MS,
                    prompt_wrapper_cb, (void *)(intptr_t)stage);
    sb_free(&params);
}

static void send_flavor_prompt(daemon_t *d, task_t *t, const char *message) {
    json_val *arr = flavor_options_array(t);
    sbuf fields;
    sb_init(&fields);
    sb_putc(&fields, '[');
    int have_opts = arr && arr->u.arr.len > 0;
    append_prompt_fields_strings(&fields, "flavor", have_opts ? "select" : "text",
                                 "Flavor", 1,
                                 have_opts ? "Choose the PeacockOS flavor to install."
                                           : "Enter the PeacockOS flavor to install (for example arch).");
    if (have_opts) {
        sb_putc(&fields, ','); sb_json_key(&fields, "options"); sb_putc(&fields, '[');
        for (size_t i = 0; i < arr->u.arr.len; i++) {
            char v[128], l[192];
            option_value_label(arr->u.arr.items[i], v, sizeof v, l, sizeof l);
            if (i) sb_putc(&fields, ',');
            sb_putc(&fields, '{');
            sb_json_key(&fields, "value"); sb_json_str(&fields, v); sb_putc(&fields, ',');
            sb_json_key(&fields, "label"); sb_json_str(&fields, l);
            sb_putc(&fields, '}');
        }
        sb_putc(&fields, ']');
    } else {
        sb_putc(&fields, ','); sb_json_key(&fields, "placeholder"); sb_json_str(&fields, "arch");
    }
    sb_putc(&fields, '}');
    sb_putc(&fields, ']');
    send_prompt_request(d, t, PRE_FLAVOR, "choose", "Choose a flavor",
                        message ? message : "Which PeacockOS flavor should be installed?",
                        fields.data, 0);
    sb_free(&fields);
}

static void send_disk_prompt(daemon_t *d, task_t *t, const char *message) {
    prpd_target_t targets[24];
    int n = query_targets(d, targets, 24);
    if (n <= 0) {
        task_fail(d, t, "no_targets", "No installable target partitions were found on the device.");
        return;
    }
    sbuf fields;
    sb_init(&fields);
    sb_putc(&fields, '[');
    append_prompt_fields_strings(&fields, "disk", "select", "Install target", 1,
                                 "Everything on this partition will be erased.");
    sb_putc(&fields, ','); sb_json_key(&fields, "options"); sb_putc(&fields, '[');
    for (int i = 0; i < n; i++) {
        if (i) sb_putc(&fields, ',');
        sb_putc(&fields, '{');
        sb_json_key(&fields, "value"); sb_json_str(&fields, targets[i].id); sb_putc(&fields, ',');
        sb_json_key(&fields, "label"); sb_json_str(&fields, targets[i].label);
        sb_putc(&fields, '}');
    }
    sb_putc(&fields, ']');
    sb_putc(&fields, ','); sb_json_key(&fields, "default"); sb_json_str(&fields, targets[0].id);
    sb_putc(&fields, '}');
    sb_putc(&fields, ']');
    send_prompt_request(d, t, PRE_DISK, "choose", "Select install target",
                        message ? message : "Select the partition where PeacockOS will be installed.",
                        fields.data, 1);
    sb_free(&fields);
}

static void send_wifi_prompt(daemon_t *d, task_t *t) {
    sbuf scan_arr;
    sb_init(&scan_arr);
    int nscan = 0;
    query_scan_json(d, &scan_arr, &nscan);

    sbuf fields;
    sb_init(&fields);
    sb_putc(&fields, '[');
    append_prompt_fields_strings(&fields, "ssid", nscan > 0 ? "select" : "text",
                                 "Wi-Fi network", 1,
                                 nscan > 0 ? "Select the wireless network to join."
                                           : "Enter the wireless network name (SSID).");
    if (nscan > 0) {
        json_val *arr = json_parse(scan_arr.data);
        sb_putc(&fields, ','); sb_json_key(&fields, "options"); sb_putc(&fields, '[');
        int first = 1;
        if (arr && arr->type == JSON_ARR) {
            for (size_t i = 0; i < arr->u.arr.len; i++) {
                const char *ssid = json_obj_str(arr->u.arr.items[i], "ssid", "");
                if (!*ssid) continue;
                int dup = 0;
                if (!first) {
                    /* De-duplicate simple repeated SSIDs by checking the emitted
                     * JSON is not worth a parser here; scan results are already
                     * unique per SSID from prp-net. */
                }
                (void)dup;
                if (!first) sb_putc(&fields, ',');
                first = 0;
                sb_putc(&fields, '{');
                sb_json_key(&fields, "value"); sb_json_str(&fields, ssid); sb_putc(&fields, ',');
                sb_json_key(&fields, "label"); sb_json_str(&fields, ssid);
                sb_putc(&fields, '}');
            }
        }
        json_free(arr);
        sb_putc(&fields, ']');
    } else {
        sb_putc(&fields, ','); sb_json_key(&fields, "placeholder"); sb_json_str(&fields, "Network name");
    }
    sb_putc(&fields, '}');
    sb_putc(&fields, ',');

    append_prompt_fields_strings(&fields, "password", "password", "Password", 0, NULL);
    sb_putc(&fields, '}');
    sb_putc(&fields, ',');

    const char *wifi_help = "Only needed for 5 GHz networks (for example US).";
    append_prompt_fields_strings(&fields, "country", "text", "Country code", 0, wifi_help);
    sb_putc(&fields, ','); sb_json_key(&fields, "placeholder"); sb_json_str(&fields, "US");
    if (t->pre.wifi_country[0]) {
        sb_putc(&fields, ',');
        sb_json_key(&fields, "default"); sb_json_str(&fields, t->pre.wifi_country);
    }
    sb_putc(&fields, '}');
    sb_putc(&fields, ']');

    const char *msg = t->pre.pre_wifi_attempted > 0
        ? "Could not connect to Wi-Fi. Check the password; a 5 GHz network may need a country code."
        : "The device is not connected to Wi-Fi. Connect it to download packages.";
    send_prompt_request(d, t, PRE_WIFI, "wifi", "Connect to Wi-Fi", msg, fields.data, 0);
    sb_free(&fields);
    sb_free(&scan_arr);
}

static void request_clock_from_desktop(daemon_t *d, task_t *t) {
    t->pre.pre_clock_asked = 1;
    d->prompt_counter++;
    char req_id[32];
    snprintf(req_id, sizeof req_id, "cr%lu", d->prompt_counter);
    sbuf params;
    sb_init(&params);
    sb_putc(&params, '{');
    sb_json_key(&params, "requestId"); sb_json_str(&params, req_id); sb_putc(&params, ',');
    sb_json_key(&params, "taskId"); sb_json_str(&params, t->id); sb_putc(&params, ',');
    sb_json_key(&params, "currentEpoch"); sb_printf(&params, "%lld", (long long)time(NULL)); sb_putc(&params, ',');
    sb_json_key(&params, "reason");
    sb_json_str(&params, "Device clock is not set; installation needs a valid time for HTTPS downloads.");
    sb_putc(&params, '}');
    task_log(d, t, "warn", "Device clock is invalid; requesting time from desktop.");
    pending_request(d, "clock.request", params.data, t->id, PRPD_PROMPT_TIMEOUT_MS,
                    cb_preflight_clock, NULL);
    sb_free(&params);
}

static void preflight_spawn_install(daemon_t *d, task_t *t) {
    const char *bin = prpd_tool("PRPD_PRP_INSTALL", "PRP_INSTALL_BIN", "prp-install");
    char *argv[12];
    int argc = 0;
    argv[argc++] = (char *)bin;
    argv[argc++] = "--flavor";
    argv[argc++] = t->pre.flavor;
    argv[argc++] = "--disk";
    argv[argc++] = t->pre.disk;
    if (t->pre.ntp == 1) argv[argc++] = "--ntp";
    else if (t->pre.ntp == 0) argv[argc++] = "--no-ntp";
    if (t->pre.dry_run) argv[argc++] = "--dry-run";
    argv[argc] = NULL;
    task_log(d, t, "info", "starting installer: %s --flavor %s --disk %s",
             bin, t->pre.flavor, t->pre.disk);
    if (t->pre.proxy[0]) {
        task_log(d, t, "info", "using desktop internet forwarding for downloads");
    }
    if (task_spawn_process(d, t, argv, 1) != 0) {
        task_fail(d, t, "spawn_failed", "could not start prp-install");
        return;
    }
    snprintf(t->state, sizeof t->state, "running");
    daemon_write_state(d);
    task_notify_state_changed(d, "task");
}

void preflight_run(daemon_t *d, task_t *t) {
    if (!t || !t->active) return;
    switch (t->pre.pre_stage) {
        case PRE_FLAVOR:
            send_flavor_prompt(d, t, NULL);
            break;
        case PRE_DISK:
            send_disk_prompt(d, t, NULL);
            break;
        case PRE_NETWORK: {
            if (t->pre.proxy[0]) {
                t->pre.pre_stage = PRE_CLOCK;
                preflight_run(d, t);
                break;
            }
            char ssid[160] = {0}, ip[64] = {0};
            int st = query_network_status(d, ssid, sizeof ssid, ip, sizeof ip);
            if (st > 0) {
                t->pre.pre_stage = PRE_CLOCK;
                preflight_run(d, t);
            } else {
                t->pre.pre_stage = PRE_WIFI;
                preflight_run(d, t);
            }
            break;
        }
        case PRE_WIFI:
            if (t->pre.proxy[0]) {
                t->pre.pre_stage = PRE_CLOCK;
                preflight_run(d, t);
            } else {
                send_wifi_prompt(d, t);
            }
            break;
        case PRE_CLOCK: {
            int need_clock = 1;
            /* prp-ntp sync can block the daemon for a long time on an
             * unreachable time server. Ask the connected desktop first while
             * the device clock is invalid so heartbeats keep being serviced. */
            if (t->pre.ntp != 0 &&
                (long long)time(NULL) < clock_floor_epoch() &&
                daemon_active_session(d) != NULL) {
                if (!t->pre.pre_clock_asked) {
                    request_clock_from_desktop(d, t);
                } else {
                    t->pre.pre_stage = PRE_CLOCK_WARN;
                    preflight_run(d, t);
                }
                return;
            }
            if (t->pre.ntp != 0) {
                char out[128] = {0};
                query_ntp_sync(d, t->pre.ntp, out, sizeof out);
                util_trim(out);
                if (!strncmp(out, "synced ", 7) || !strncmp(out, "valid ", 6)) {
                    const char *num = !strncmp(out, "synced ", 7) ? out + 7 : out + 6;
                    long long epoch = strtoll(num, NULL, 10);
                    if (epoch >= clock_floor_epoch()) need_clock = 0;
                } else if (!strcmp(out, "disabled")) {
                    if ((long long)time(NULL) >= clock_floor_epoch()) need_clock = 0;
                }
            } else {
                if ((long long)time(NULL) >= clock_floor_epoch()) need_clock = 0;
            }
            if (!need_clock) {
                t->pre.pre_stage = PRE_RUNNING;
                preflight_run(d, t);
                return;
            }
            if (!t->pre.pre_clock_asked) {
                request_clock_from_desktop(d, t);
            } else {
                t->pre.pre_stage = PRE_CLOCK_WARN;
                preflight_run(d, t);
            }
            break;
        }
        case PRE_CLOCK_WARN: {
            sbuf fields;
            sb_init(&fields);
            sb_putc(&fields, '[');
            append_prompt_fields_strings(&fields, "confirm", "confirm",
                                         "Continue installation anyway?", 1,
                                         "HTTPS downloads may fail while the clock is wrong.");
            sb_putc(&fields, ','); sb_json_key(&fields, "default"); sb_puts(&fields, "true");
            sb_putc(&fields, '}');
            sb_putc(&fields, ']');
            send_prompt_request(d, t, PRE_CLOCK_WARN, "confirm", "Clock not set",
                                "The device clock could not be synchronized. Installation may fail when downloading packages. Continue anyway?",
                                fields.data, 1);
            sb_free(&fields);
            break;
        }
        case PRE_RUNNING:
            if (t->pid <= 0) preflight_spawn_install(d, t);
            break;
        default:
            t->pre.pre_stage = PRE_NETWORK;
            preflight_run(d, t);
            break;
    }
}

void task_start_install(daemon_t *d, task_t *t) {
    t->pre.ntp = -1;
    t->pre.pre_stage = PRE_FLAVOR;
    if (t->params && t->params->type == JSON_OBJ) {
        const char *flavor = json_obj_str(t->params, "flavor", "");
        const char *disk = json_obj_str(t->params, "disk", "");
        if (flavor && *flavor && valid_flavor_chars(flavor)) {
            snprintf(t->pre.flavor, sizeof t->pre.flavor, "%s", flavor);
        }
        if (disk && *disk) {
            char diskbuf[192];
            snprintf(diskbuf, sizeof diskbuf, "%s", disk);
            util_trim(diskbuf);
            if (*diskbuf) snprintf(t->pre.disk, sizeof t->pre.disk, "%s", diskbuf);
        }
        json_val *nv = json_obj_get(t->params, "ntp");
        if (nv && nv->type != JSON_NULL) {
            int b = json_bool(nv, -1);
            if (b == 0 || b == 1) t->pre.ntp = b;
        }
        json_val *opts = json_obj_get(t->params, "options");
        if (opts && opts->type == JSON_OBJ) {
            json_val *dry = json_obj_get(opts, "dryRun");
            if (dry) t->pre.dry_run = json_bool(dry, 0);
        }
        json_val *dry = json_obj_get(t->params, "dryRun");
        if (dry) t->pre.dry_run = json_bool(dry, 0);
    }
    int prc = proxy_from_params(t, t->pre.proxy, sizeof t->pre.proxy);
    if (prc < 0) {
        task_fail(d, t, "invalid_proxy",
                  "desktop forwarding proxy must be a loopback http:// address");
        return;
    }
    if (t->pre.flavor[0] && !flavor_allowed(t, t->pre.flavor)) {
        t->pre.flavor[0] = '\0';
    }
    int after_network = t->pre.proxy[0] ? PRE_CLOCK : PRE_NETWORK;
    if (t->pre.flavor[0]) {
        t->pre.pre_stage = PRE_DISK;
        if (t->pre.disk[0]) t->pre.pre_stage = after_network;
    }
    preflight_run(d, t);
}

static void prompt_wrapper_cb(daemon_t *d, pending_t *p, int ok, json_val *result,
                              const char *code, const char *msg) {
    task_t *t = task_for_pending(d, p);
    if (!t || t->cancel_requested) return;
    int stage = (int)(intptr_t)(p ? p->ctx : NULL);
    preflight_prompt_result(d, t, stage, ok, result, code, msg);
}

void preflight_prompt_result(daemon_t *d, task_t *t, int stage, int ok, json_val *result,
                             const char *code, const char *msg) {
    if (!t || !t->active || t->cancel_requested) return;
    if (!ok) {
        task_fail(d, t, code && *code ? code : "cancelled",
                  msg && *msg ? msg : "prompt cancelled");
        return;
    }
    char val[256];
    switch (stage) {
        case PRE_FLAVOR: {
            if (!get_value_raw(result, "flavor", val, sizeof val, 1) ||
                !valid_flavor_chars(val) || !flavor_allowed(t, val)) {
                send_flavor_prompt(d, t, "Please choose a supported flavor.");
                return;
            }
            snprintf(t->pre.flavor, sizeof t->pre.flavor, "%s", val);
            t->pre.pre_stage = PRE_DISK;
            preflight_run(d, t);
            break;
        }
        case PRE_DISK: {
            if (!get_value_raw(result, "disk", val, sizeof val, 1) ||
                strchr(val, '\n') || strchr(val, '\r') ||
                strlen(val) >= sizeof t->pre.disk) {
                send_disk_prompt(d, t, "Please select an install target.");
                return;
            }
            snprintf(t->pre.disk, sizeof t->pre.disk, "%s", val);
            t->pre.pre_stage = t->pre.proxy[0] ? PRE_CLOCK : PRE_NETWORK;
            preflight_run(d, t);
            break;
        }
        case PRE_WIFI: {
            char ssid[160] = {0}, psk[160] = {0}, country[16] = {0};
            if (!get_value_raw(result, "ssid", ssid, sizeof ssid, 1) ||
                strchr(ssid, '\n') || strchr(ssid, '\r')) {
                send_wifi_prompt(d, t);
                return;
            }
            if (!get_value_raw(result, "password", psk, sizeof psk, 0))
                get_value_raw(result, "psk", psk, sizeof psk, 0);
            get_value_raw(result, "country", country, sizeof country, 1);
            snprintf(t->pre.wifi_ssid, sizeof t->pre.wifi_ssid, "%s", ssid);
            snprintf(t->pre.wifi_psk, sizeof t->pre.wifi_psk, "%s", psk);
            snprintf(t->pre.wifi_country, sizeof t->pre.wifi_country, "%s", country);
            t->pre.pre_wifi_attempted++;
            char errmsg[300] = {0};
            int rc = query_network_connect(d, ssid, psk, country, errmsg, sizeof errmsg);
            if (rc == 0) {
                task_log(d, t, "info", "connected to Wi-Fi network '%s'", ssid);
                task_notify_state_changed(d, "network");
                t->pre.pre_stage = PRE_CLOCK;
                preflight_run(d, t);
                return;
            }
            if (rc == 2 && t->pre.pre_wifi_attempted < 2) {
                task_log(d, t, "warn", "5 GHz network needs a country code; asking again.");
                send_wifi_prompt(d, t);
                return;
            }
            task_fail(d, t, "wifi_failed",
                      errmsg[0] ? errmsg : "could not connect to the selected Wi-Fi network");
            break;
        }
        case PRE_CLOCK_WARN: {
            if (!get_value_raw(result, "confirm", val, sizeof val, 1)) val[0] = '\0';
            int yes = !strcasecmp(val, "true") || !strcasecmp(val, "yes") ||
                      !strcmp(val, "1") || !strcasecmp(val, "on") ||
                      !strcasecmp(val, "ok");
            if (!yes) {
                task_fail(d, t, "cancelled", "Installation cancelled: clock is not set.");
                return;
            }
            t->pre.pre_stage = PRE_RUNNING;
            preflight_run(d, t);
            break;
        }
        default:
            break;
    }
}

void preflight_clock_result(daemon_t *d, task_t *t, int ok, json_val *result,
                            const char *code, const char *msg) {
    (void)code; (void)msg;
    if (!t || !t->active || t->cancel_requested) return;
    long long epoch = 0;
    if (ok && result) {
        json_val *ev = json_obj_get(result, "epoch");
        if (!ev) ev = result;
        epoch = json_int(ev, 0);
    }
    if (ok && epoch > 0) {
        if (apply_clock_epoch(epoch) == 0)
            task_log(d, t, "info", "clock set from desktop to %lld", epoch);
        else
            task_log(d, t, "warn", "desktop supplied clock %lld but applying it failed", epoch);
        t->pre.pre_clock_forced = 1;
        t->pre.pre_stage = PRE_RUNNING;
        preflight_run(d, t);
    } else {
        task_log(d, t, "warn", "desktop did not supply a clock");
        t->pre.pre_stage = PRE_CLOCK_WARN;
        preflight_run(d, t);
    }
}

static void cb_preflight_clock(daemon_t *d, pending_t *p, int ok, json_val *result,
                               const char *code, const char *msg) {
    task_t *t = task_for_pending(d, p);
    if (!t || t->cancel_requested) return;
    preflight_clock_result(d, t, ok, result, code, msg);
}

/* ---- mid-install ASK channel --------------------------------------------- */

static void cb_ask_clock(daemon_t *d, pending_t *p, int ok, json_val *result,
                         const char *code, const char *msg) {
    (void)code; (void)msg;
    task_t *t = task_for_pending(d, p);
    if (!t || t->cancel_requested) return;
    long long epoch = 0;
    if (ok && result) {
        json_val *ev = json_obj_get(result, "epoch");
        if (!ev) ev = result;
        epoch = json_int(ev, 0);
    }
    if (ok && epoch > 0) {
        int applied = apply_clock_epoch(epoch);
        char buf[32];
        snprintf(buf, sizeof buf, "%lld", epoch);
        task_write_reply(t, 1, buf);
        if (applied == 0) task_log(d, t, "info", "clock set from desktop to %lld", epoch);
        else task_log(d, t, "warn", "desktop supplied clock %lld but applying it failed", epoch);
    } else {
        task_write_reply(t, 0, NULL);
        task_log(d, t, "warn", "desktop refused clock request");
    }
}

void task_handle_ask_clock(daemon_t *d, task_t *t) {
    if (!t || !t->active) return;
    d->prompt_counter++;
    char req_id[32];
    snprintf(req_id, sizeof req_id, "cr%lu", d->prompt_counter);
    sbuf params;
    sb_init(&params);
    sb_putc(&params, '{');
    sb_json_key(&params, "requestId"); sb_json_str(&params, req_id); sb_putc(&params, ',');
    sb_json_key(&params, "taskId"); sb_json_str(&params, t->id); sb_putc(&params, ',');
    sb_json_key(&params, "currentEpoch"); sb_printf(&params, "%lld", (long long)time(NULL)); sb_putc(&params, ',');
    sb_json_key(&params, "reason"); sb_json_str(&params, "installer requested clock sync");
    sb_putc(&params, '}');
    task_log(d, t, "info", "installer requested clock sync from desktop");
    pending_request(d, "clock.request", params.data, t->id, PRPD_PROMPT_TIMEOUT_MS,
                    cb_ask_clock, NULL);
    sb_free(&params);
}

static void cb_ask_packages(daemon_t *d, pending_t *p, int ok, json_val *result,
                            const char *code, const char *msg) {
    (void)code; (void)msg;
    char *dest = p ? (char *)p->ctx : NULL;
    task_t *t = task_for_pending(d, p);
    if (!t || t->cancel_requested) {
        free(dest);
        return;
    }
    if (ok && result) {
        int rok = json_obj_bool(result, "ok", 1);
        const char *path = json_obj_str(result, "path", "");
        const char *source = json_obj_str(result, "source", "");
        if (rok) {
            if (!path || !*path) {
                if (!strcmp(source, "mirror")) path = "mirror";
                else path = dest ? dest : "";
            }
            task_write_reply(t, 1, path);
            task_log(d, t, "info", "desktop supplied packages (%s) at %s",
                     source[0] ? source : "local", path);
            free(dest);
            return;
        }
        task_log(d, t, "warn", "desktop could not supply requested packages");
    } else {
        task_log(d, t, "warn", "desktop package request failed");
    }
    task_write_reply(t, 0, NULL);
    free(dest);
}

void task_handle_ask_packages(daemon_t *d, task_t *t, const char *list) {
    if (!t || !t->active) return;
    sbuf pkgs;
    sb_init(&pkgs);
    sb_putc(&pkgs, '[');
    char *copy = strdup(list ? list : "");
    int count = 0;
    char *save = NULL;
    for (char *tok = strtok_r(copy, " \t", &save); tok; tok = strtok_r(NULL, " \t", &save)) {
        char *ver = NULL;
        char *sep = strchr(tok, '=');
        if (!sep) {
            sep = strchr(tok, '@');
            if (sep == tok) sep = NULL;
        }
        if (sep) { *sep = '\0'; ver = sep + 1; }
        if (!*tok) continue;
        if (count) sb_putc(&pkgs, ',');
        count++;
        sb_putc(&pkgs, '{');
        sb_json_key(&pkgs, "name"); sb_json_str(&pkgs, tok);
        if (ver && *ver) {
            sb_putc(&pkgs, ',');
            sb_json_key(&pkgs, "version"); sb_json_str(&pkgs, ver);
        }
        sb_putc(&pkgs, '}');
    }
    sb_putc(&pkgs, ']');
    free(copy);
    if (count == 0) {
        sb_free(&pkgs);
        task_write_reply(t, 0, NULL);
        return;
    }

    d->prompt_counter++;
    char req_id[64];
    snprintf(req_id, sizeof req_id, "pkg-%s-%lu", t->id, d->prompt_counter);
    char dest[700];
    snprintf(dest, sizeof dest, "%s/%s", d->pkg_dir, req_id);
    util_mkdir_p(d->pkg_dir);
    util_mkdir_p(dest);

    sbuf params;
    sb_init(&params);
    sb_putc(&params, '{');
    sb_json_key(&params, "requestId"); sb_json_str(&params, req_id); sb_putc(&params, ',');
    sb_json_key(&params, "taskId"); sb_json_str(&params, t->id); sb_putc(&params, ',');
    sb_json_key(&params, "packages"); sb_puts(&params, pkgs.data); sb_putc(&params, ',');
    sb_json_key(&params, "arch"); sb_json_str(&params, d->arch); sb_putc(&params, ',');
    sb_json_key(&params, "repoUrl"); sb_json_str(&params, d->repo_url); sb_putc(&params, ',');
    sb_json_key(&params, "destDir"); sb_json_str(&params, dest);
    sb_putc(&params, '}');
    task_log(d, t, "info", "requesting %d package(s) from desktop: %s", count, list ? list : "");
    pending_request(d, "packages.request", params.data, t->id, PRPD_PACKAGES_TIMEOUT_MS,
                    cb_ask_packages, strdup(dest));
    sb_free(&params);
    sb_free(&pkgs);
}
