/* Query wrappers around PRP tools and client request dispatch. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "daemon.h"
#include "state.h"

#include <ctype.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static const char *bin_targets(void) { return prpd_tool("PRPD_PRP_TARGETS", "PRP_TARGETS_BIN", "prp-targets"); }
static const char *bin_flavor(void)  { return prpd_tool("PRPD_PRP_FLAVOR", "PRP_FLAVOR_BIN", "prp-flavor"); }
static const char *bin_net(void)     { return prpd_tool("PRPD_PRP_NET", "PRP_NET_BIN", "prp-net"); }
static const char *bin_ntp(void)     { return prpd_tool("PRPD_PRP_NTP", "PRP_NTP_BIN", "prp-ntp"); }

static void trim_in_place(char *s) {
    if (s) util_trim(s);
}

int query_targets(daemon_t *d, prpd_target_t *out, int max) {
    (void)d;
    cmd_result_t res;
    char *argv[] = { (char *)bin_targets(), NULL };
    int rc = util_run_cmd(argv, 8000, &res);
    if (rc != 0 && res.out_len == 0) {
        util_cmd_result_free(&res);
        return -1;
    }
    int n = 0;
    char *copy = strdup(res.out ? res.out : "");
    char *save = NULL;
    for (char *line = strtok_r(copy, "\n", &save); line && n < max; line = strtok_r(NULL, "\n", &save)) {
        util_trim(line);
        if (!*line) continue;
        char *sp = line;
        while (*sp && *sp != ' ' && *sp != '\t') sp++;
        char *label = sp;
        if (*sp) {
            *sp++ = '\0';
            while (*sp == ' ' || *sp == '\t') sp++;
            label = sp;
        } else {
            label = line;
        }
        size_t ll = strlen(label);
        while (ll > 0 && (label[ll - 1] == '\r' || label[ll - 1] == '\n' || label[ll - 1] == ' ')) label[--ll] = '\0';
        if (ll >= 2 && label[0] == '(' && label[ll - 1] == ')') {
            label[ll - 1] = '\0';
            label++;
        }
        snprintf(out[n].id, sizeof out[n].id, "%s", line);
        snprintf(out[n].label, sizeof out[n].label, "%s", label[0] ? label : line);
        n++;
    }
    free(copy);
    util_cmd_result_free(&res);
    return n;
}

void methods_targets_list_json(daemon_t *d, sbuf *b) {
    prpd_target_t t[32];
    int n = query_targets(d, t, 32);
    sb_putc(b, '[');
    for (int i = 0; i < n; i++) {
        if (i) sb_putc(b, ',');
        sb_putc(b, '{');
        sb_json_key(b, "id"); sb_json_str(b, t[i].id); sb_putc(b, ',');
        sb_json_key(b, "label"); sb_json_str(b, t[i].label);
        sb_putc(b, '}');
    }
    sb_putc(b, ']');
}

int query_network_status(daemon_t *d, char *ssid, size_t ssid_cap, char *ip, size_t ip_cap) {
    (void)d;
    if (ssid && ssid_cap) ssid[0] = '\0';
    if (ip && ip_cap) ip[0] = '\0';
    cmd_result_t res;
    char *argv[] = { (char *)bin_net(), "status", NULL };
    int rc = util_run_cmd(argv, 6000, &res);
    if (rc != 0) {
        util_cmd_result_free(&res);
        return -1;
    }
    char *out = res.out ? res.out : "";
    util_trim(out);
    int connected = 0;
    if (*out && strcmp(out, "disconnected") != 0) {
        char *last = strrchr(out, ' ');
        if (last && last[1]) {
            if (ip && ip_cap) snprintf(ip, ip_cap, "%s", last + 1);
            *last = '\0';
            util_trim(out);
            if (ssid && ssid_cap) snprintf(ssid, ssid_cap, "%s", out);
            connected = out[0] != '\0';
        } else {
            if (ssid && ssid_cap) snprintf(ssid, ssid_cap, "%s", out);
            connected = out[0] != '\0';
        }
    }
    util_cmd_result_free(&res);
    return connected;
}

static void build_network_status_json(daemon_t *d, sbuf *b) {
    char ssid[160] = {0}, ip[64] = {0};
    int st = query_network_status(d, ssid, sizeof ssid, ip, sizeof ip);
    sb_putc(b, '{');
    sb_json_key(b, "connected"); sb_puts(b, st > 0 ? "true" : "false"); sb_putc(b, ',');
    sb_json_key(b, "ssid"); sb_json_str(b, ssid); sb_putc(b, ',');
    sb_json_key(b, "ip"); sb_json_str(b, ip);
    sb_putc(b, '}');
}

void methods_network_status_json(daemon_t *d, sbuf *b) {
    build_network_status_json(d, b);
}

int query_scan_json(daemon_t *d, sbuf *arr, int *count) {
    (void)d;
    if (count) *count = 0;
    sb_putc(arr, '[');
    cmd_result_t res;
    char *argv[] = { (char *)bin_net(), "scan", NULL };
    int rc = util_run_cmd(argv, 40000, &res);
    char *copy = strdup(res.out ? res.out : "");
    char *save = NULL;
    int n = 0;
    for (char *line = strtok_r(copy, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == '\n')) line[--len] = '\0';
        if (!len) continue;
        char *t1 = strchr(line, '\t');
        int signal = 0;
        char security[32] = "";
        char *ssid = line;
        if (t1) {
            *t1 = '\0';
            signal = atoi(line);
            char *t2 = strchr(t1 + 1, '\t');
            if (t2) {
                *t2 = '\0';
                snprintf(security, sizeof security, "%s", t1 + 1);
                ssid = t2 + 1;
            } else {
                snprintf(security, sizeof security, "%s", t1 + 1);
                ssid = "";
            }
        }
        if (!*ssid) continue;
        if (n) sb_putc(arr, ',');
        sb_putc(arr, '{');
        sb_json_key(arr, "ssid"); sb_json_str(arr, ssid); sb_putc(arr, ',');
        sb_json_key(arr, "signal"); sb_printf(arr, "%d", signal); sb_putc(arr, ',');
        sb_json_key(arr, "security"); sb_json_str(arr, security);
        sb_putc(arr, '}');
        n++;
    }
    free(copy);
    util_cmd_result_free(&res);
    sb_putc(arr, ']');
    if (count) *count = n;
    if (rc != 0 && n == 0) return -1;
    return 0;
}

static void read_net_status_file(char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    const char *p = getenv("PRP_NET_STATUS_OUT");
    if (!p || !*p) p = "/tmp/prp-net-status";
    size_t n = 0;
    char *buf = state_read_file(p, &n);
    if (!buf) return;
    util_trim(buf);
    if (!strncmp(buf, "fail ", 5)) {
        const char *reason = buf + 5;
        if (!strcmp(reason, "need-country")) snprintf(out, cap, "This 5 GHz network needs a country code before it can connect.");
        else if (!strcmp(reason, "auth")) snprintf(out, cap, "Wi-Fi authentication failed (check the password).");
        else if (!strcmp(reason, "dhcp")) snprintf(out, cap, "Wi-Fi connected but DHCP failed (no IP address).");
        else if (!strcmp(reason, "no-interface")) snprintf(out, cap, "No Wi-Fi interface was found on the device.");
        else if (!strcmp(reason, "wpa-init")) snprintf(out, cap, "The wireless supplicant could not be started.");
        else snprintf(out, cap, "Wi-Fi connection failed: %s", reason);
    } else if (!strncmp(buf, "ok ", 3)) {
        snprintf(out, cap, "ok");
    }
    free(buf);
}

int query_network_connect(daemon_t *d, const char *ssid, const char *psk, const char *country,
                          char *errmsg, size_t errmsg_cap) {
    (void)d;
    if (errmsg && errmsg_cap) errmsg[0] = '\0';
    const char *bin = bin_net();
    if (country && *country) {
        setenv("PRP_WIFI_COUNTRY", country, 1);
        cmd_result_t sc;
        char *sa[] = { (char *)bin, "set-country", (char *)country, NULL };
        int src = util_run_cmd(sa, 5000, &sc);
        const char *scerr = sc.err && *sc.err ? sc.err : "";
        if (src != 0 && errmsg && errmsg_cap && *scerr)
            snprintf(errmsg, errmsg_cap, "invalid country code '%s'", country);
        util_cmd_result_free(&sc);
        if (src != 0) return -1;
    }
    cmd_result_t res;
    char *argv[6];
    int argc = 0;
    argv[argc++] = (char *)bin;
    argv[argc++] = "connect";
    argv[argc++] = (char *)ssid;
    if (psk && *psk) argv[argc++] = (char *)psk;
    argv[argc] = NULL;
    int rc = util_run_cmd(argv, 60000, &res);
    if (rc == 0) {
        util_cmd_result_free(&res);
        return 0;
    }
    if (errmsg && errmsg_cap && !errmsg[0]) {
        read_net_status_file(errmsg, errmsg_cap);
        if (!errmsg[0]) {
            util_trim(res.err ? res.err : NULL);
            if (res.err && *res.err) snprintf(errmsg, errmsg_cap, "%s", res.err);
            else if (res.timed_out) snprintf(errmsg, errmsg_cap, "Wi-Fi connection timed out.");
            else snprintf(errmsg, errmsg_cap, "Wi-Fi connection failed (status %d).", rc);
        }
    }
    util_cmd_result_free(&res);
    if (rc == 2 && errmsg && strstr(errmsg, "country")) return 2;
    return -1;
}

int query_clock_status(daemon_t *d, sbuf *b) {
    (void)d;
    int ntp_enabled = 1;
    int have_state = 0, have_clock = 0, clock_valid = 0;
    cmd_result_t res;
    char *argv[] = { (char *)bin_ntp(), "status", NULL };
    int rc = util_run_cmd(argv, 8000, &res);
    if (rc == 0 && res.out) {
        char *copy = strdup(res.out);
        char *save = NULL;
        for (char *line = strtok_r(copy, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            util_trim(line);
            if (!strncmp(line, "state=", 6)) {
                have_state = 1;
                ntp_enabled = strcmp(line + 6, "disabled") != 0;
            } else if (!strncmp(line, "clock=", 6)) {
                have_clock = 1;
                clock_valid = !strcmp(line + 6, "valid");
            }
        }
        free(copy);
    }
    util_cmd_result_free(&res);
    long long epoch = (long long)time(NULL);
    if (!have_clock) clock_valid = epoch >= clock_floor_epoch();
    if (!have_state) ntp_enabled = 1;
    sb_putc(b, '{');
    sb_json_key(b, "epoch"); sb_printf(b, "%lld", epoch); sb_putc(b, ',');
    sb_json_key(b, "valid"); sb_puts(b, clock_valid ? "true" : "false"); sb_putc(b, ',');
    sb_json_key(b, "ntpEnabled"); sb_puts(b, ntp_enabled ? "true" : "false");
    sb_putc(b, '}');
    return clock_valid ? 1 : 0;
}

void methods_clock_status_json(daemon_t *d, sbuf *b) {
    query_clock_status(d, b);
}

int query_ntp_sync(daemon_t *d, int ntp_override, char *out, size_t out_cap) {
    (void)d;
    if (out && out_cap) out[0] = '\0';
    char *argv[5];
    int argc = 0;
    const char *bin = bin_ntp();
    argv[argc++] = (char *)bin;
    argv[argc++] = "sync";
    if (ntp_override == 1) argv[argc++] = "--ntp";
    else if (ntp_override == 0) argv[argc++] = "--no-ntp";
    argv[argc] = NULL;
    cmd_result_t res;
    int rc = util_run_cmd(argv, 90000, &res);
    if (out && out_cap) {
        snprintf(out, out_cap, "%s", res.out ? res.out : "");
        util_trim(out);
    }
    util_cmd_result_free(&res);
    return rc;
}

int query_flavors_list_json(daemon_t *d, sbuf *b) {
    (void)d;
    cmd_result_t res;
    char *argv[] = { (char *)bin_flavor(), "list", "--machine", NULL };
    int rc = util_run_cmd(argv, 8000, &res);
    sbuf items;
    sb_init(&items);
    sb_putc(&items, '[');
    char default_flavor[128] = "";
    int first = 1;
    if (rc == 0 && res.out) {
        char *copy = strdup(res.out);
        char *save = NULL;
        for (char *line = strtok_r(copy, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            util_trim(line);
            if (!*line) continue;
            char *name = line;
            char *c1 = strchr(name, '\t');
            if (!c1) continue;
            *c1++ = '\0';
            char *c2 = strchr(c1, '\t');
            const char *oobe = "pending";
            if (c2) {
                *c2++ = '\0';
                oobe = c2;
            }
            int is_default = !strcmp(c1, "default");
            if (is_default) snprintf(default_flavor, sizeof default_flavor, "%s", name);
            if (!first) sb_putc(&items, ',');
            first = 0;
            sb_putc(&items, '{');
            sb_json_key(&items, "name"); sb_json_str(&items, name); sb_putc(&items, ',');
            sb_json_key(&items, "default"); sb_puts(&items, is_default ? "true" : "false"); sb_putc(&items, ',');
            sb_json_key(&items, "status"); sb_json_str(&items, is_default ? "default" : "inactive"); sb_putc(&items, ',');
            sb_json_key(&items, "configured"); sb_puts(&items, !strcmp(oobe, "configured") ? "true" : "false"); sb_putc(&items, ',');
            sb_json_key(&items, "oobe"); sb_json_str(&items, oobe);
            sb_putc(&items, '}');
        }
        free(copy);
    }
    util_cmd_result_free(&res);
    sb_putc(&items, ']');

    char current[128] = "";
    cmd_result_t cres;
    char *cargv[] = { (char *)bin_flavor(), "current", NULL };
    if (util_run_cmd(cargv, 5000, &cres) == 0 && cres.out) {
        util_trim(cres.out);
        if (cres.out[0] && strncmp(cres.out, "prp-flavor:", 11) != 0)
            snprintf(current, sizeof current, "%s", cres.out);
    }
    util_cmd_result_free(&cres);
    if (!current[0]) snprintf(current, sizeof current, "%s", default_flavor);

    sb_putc(b, '{');
    sb_json_key(b, "flavors"); sb_puts(b, items.data ? items.data : "");
    sb_putc(b, ',');
    sb_json_key(b, "current"); sb_json_str(b, current); sb_putc(b, ',');
    sb_json_key(b, "default"); sb_json_str(b, default_flavor);
    sb_putc(b, '}');
    sb_free(&items);
    return 0;
}

void methods_flavors_list_json(daemon_t *d, sbuf *b) {
    query_flavors_list_json(d, b);
}

void methods_full_state_json(daemon_t *d, sbuf *b) {
    sbuf targets, flavors, network, clock, active, last;
    sb_init(&targets); sb_init(&flavors); sb_init(&network); sb_init(&clock);
    sb_init(&active); sb_init(&last);
    methods_targets_list_json(d, &targets);
    query_flavors_list_json(d, &flavors);
    build_network_status_json(d, &network);
    query_clock_status(d, &clock);
    snapshot_active_task_json(d, &active);
    snapshot_last_result_json(d, &last);

    sb_putc(b, '{');
    sb_json_key(b, "device"); snapshot_device_json(d, b); sb_putc(b, ',');
    sb_json_key(b, "targets"); sb_puts(b, targets.data ? targets.data : "[]"); sb_putc(b, ',');
    sb_json_key(b, "flavors"); sb_puts(b, flavors.data ? flavors.data : "{}"); sb_putc(b, ',');
    sb_json_key(b, "network"); sb_puts(b, network.data ? network.data : "{}"); sb_putc(b, ',');
    sb_json_key(b, "clock"); sb_puts(b, clock.data ? clock.data : "{}"); sb_putc(b, ',');
    sb_json_key(b, "activeTask"); sb_puts(b, active.data ? active.data : "null"); sb_putc(b, ',');
    sb_json_key(b, "lastResult"); sb_puts(b, last.data ? last.data : "null");
    sb_putc(b, '}');
    sb_free(&targets); sb_free(&flavors); sb_free(&network); sb_free(&clock);
    sb_free(&active); sb_free(&last);
}

void methods_hello_result(daemon_t *d, session_t *s, sbuf *b) {
    sb_putc(b, '{');
    sb_json_key(b, "proto"); sb_printf(b, "%d", PRPD_PROTO); sb_putc(b, ',');
    sb_json_key(b, "sessionId"); sb_json_str(b, s && s->id[0] ? s->id : ""); sb_putc(b, ',');
    sb_json_key(b, "device"); snapshot_device_json(d, b); sb_putc(b, ',');
    sb_json_key(b, "capabilities");
    sb_puts(b, "{\"install\":true,\"flavors\":true,\"terminal\":true,\"prompts\":true,\"packages\":true,\"clock\":true}");
    sb_putc(b, ',');
    sb_json_key(b, "activeTask"); snapshot_active_task_json(d, b);
    sb_putc(b, ',');
    sb_json_key(b, "lastResult"); snapshot_last_result_json(d, b);
    sb_putc(b, '}');
}

/* ---- clock.sync async completion --------------------------------------- */

typedef struct {
    session_t *s;
    char id[32];
} clock_sync_ctx_t;

static void cb_clock_sync(daemon_t *d, pending_t *p, int ok, json_val *result,
                          const char *code, const char *msg) {
    clock_sync_ctx_t *ctx = p ? (clock_sync_ctx_t *)p->ctx : NULL;
    if (!ctx) return;
    session_t *s = ctx->s;
    int alive = s && s->fd >= 0 && s->active;
    long long epoch = 0;
    if (ok && result) {
        json_val *ev = json_obj_get(result, "epoch");
        if (!ev) ev = result;
        epoch = json_int(ev, 0);
    }
    if (alive) {
        if (ok && epoch > 0) {
            int applied = apply_clock_epoch(epoch);
            sbuf rb;
            sb_init(&rb);
            sb_putc(&rb, '{');
            sb_json_key(&rb, "epoch"); sb_printf(&rb, "%lld", epoch); sb_putc(&rb, ',');
            sb_json_key(&rb, "state"); sb_json_str(&rb, "synced"); sb_putc(&rb, ',');
            sb_json_key(&rb, "source"); sb_json_str(&rb, "desktop"); sb_putc(&rb, ',');
            sb_json_key(&rb, "applied"); sb_puts(&rb, applied == 0 ? "true" : "false");
            sb_putc(&rb, '}');
            session_respond_sbuf(s, ctx->id, &rb);
            sb_free(&rb);
        } else {
            session_respond_error(s, ctx->id, code && *code ? code : "clock_failed",
                                  msg && *msg ? msg : "desktop did not supply a clock");
        }
    }
    (void)d;
    free(ctx);
}

static void spawn_delayed_exec(char *const argv[]) {
    pid_t p = fork();
    if (p != 0) {
        if (p > 0) {
            int st;
            waitpid(p, &st, 0);
        }
        return;
    }
    setsid();
    pid_t g = fork();
    if (g != 0) _exit(0);
    sleep(1);
    execvp(argv[0], argv);
    fprintf(stderr, "prpd: exec %s: %s\n", argv[0], strerror(errno));
    _exit(127);
}

static void send_ok( session_t *s, const char *id) {
    session_respond_raw(s, id, "{\"ok\":true}");
}

static int require_str(json_val *params, const char *key, char *out, size_t cap) {
    const char *v = json_obj_str(params, key, NULL);
    if (!v || !*v) return 0;
    if (strlen(v) >= cap) return 0;
    snprintf(out, cap, "%s", v);
    util_trim(out);
    return out[0] != '\0';
}

void methods_handle(daemon_t *d, session_t *s, const char *id, const char *method, json_val *params) {
    if (!params || params->type != JSON_OBJ) params = NULL;

    if (!strcmp(method, "state.get")) {
        sbuf r;
        sb_init(&r);
        methods_full_state_json(d, &r);
        session_respond_sbuf(s, id, &r);
        sb_free(&r);
        return;
    }
    if (!strcmp(method, "session.heartbeat")) {
        s->last_hb_ms = util_now_ms();
        daemon_update_marker(d, 1);
        send_ok(s, id);
        return;
    }
    if (!strcmp(method, "targets.list")) {
        sbuf r;
        sb_init(&r);
        methods_targets_list_json(d, &r);
        session_respond_sbuf(s, id, &r);
        sb_free(&r);
        return;
    }
    if (!strcmp(method, "flavors.list")) {
        sbuf r;
        sb_init(&r);
        methods_flavors_list_json(d, &r);
        session_respond_sbuf(s, id, &r);
        sb_free(&r);
        return;
    }
    if (!strcmp(method, "flavors.setDefault")) {
        char name[128];
        if (!require_str(params, "name", name, sizeof name)) {
            session_respond_error(s, id, "bad_params", "name is required");
            return;
        }
        if (d->task.present && d->task.active) {
            session_respond_error(s, id, "busy", "another task is active");
            return;
        }
        if (!daemon_check_install_lock(d)) {
            session_respond_error(s, id, "busy", "an installer is already running");
            return;
        }
        cmd_result_t res;
        char *argv[] = { (char *)bin_flavor(), "default", name, NULL };
        int rc = util_run_cmd(argv, 20000, &res);
        if (rc == 0) {
            sbuf r;
            sb_init(&r);
            sb_putc(&r, '{');
            sb_json_key(&r, "ok"); sb_puts(&r, "true"); sb_putc(&r, ',');
            sb_json_key(&r, "default"); sb_json_str(&r, name);
            sb_putc(&r, '}');
            session_respond_sbuf(s, id, &r);
            sb_free(&r);
            task_notify_state_changed(d, "flavors");
        } else {
            char msg[500];
            if (res.err && *res.err) trim_in_place(res.err);
            snprintf(msg, sizeof msg, "%s", res.err && *res.err ? res.err : "could not set default flavor");
            session_respond_error(s, id, "flavor_failed", msg);
        }
        util_cmd_result_free(&res);
        return;
    }
    if (!strcmp(method, "flavors.add") || !strcmp(method, "flavors.remove")) {
        int is_remove = !strcmp(method, "flavors.remove");
        char name[128], newdef[128] = "";
        if (!require_str(params, "name", name, sizeof name)) {
            session_respond_error(s, id, "bad_params", "name is required");
            return;
        }
        if (is_remove) {
            const char *nd = json_obj_str(params, "newDefault", "");
            if (nd && *nd) {
                snprintf(newdef, sizeof newdef, "%s", nd);
                util_trim(newdef);
            }
        }
        char task_id[32] = "", ecode[64] = "", emsg[300] = "";
        int rc = task_start_flavor_task(d, is_remove ? "flavor.remove" : "flavor.add",
                                        name, newdef[0] ? newdef : NULL, params,
                                        task_id, sizeof task_id, ecode, sizeof ecode,
                                        emsg, sizeof emsg);
        if (rc != 0) {
            session_respond_error(s, id, ecode[0] ? ecode : "error", emsg);
            return;
        }
        sbuf r;
        sb_init(&r);
        sb_putc(&r, '{');
        sb_json_key(&r, "taskId"); sb_json_str(&r, task_id);
        sb_putc(&r, '}');
        session_respond_sbuf(s, id, &r);
        sb_free(&r);
        return;
    }
    if (!strcmp(method, "network.status")) {
        sbuf r;
        sb_init(&r);
        methods_network_status_json(d, &r);
        session_respond_sbuf(s, id, &r);
        sb_free(&r);
        return;
    }
    if (!strcmp(method, "network.scan")) {
        const char *country = json_obj_str(params, "country", "");
        if (country && *country) setenv("PRP_WIFI_COUNTRY", country, 1);
        sbuf arr;
        sb_init(&arr);
        int count = 0;
        int rc = query_scan_json(d, &arr, &count);
        if (rc != 0) {
            sb_free(&arr);
            session_respond_error(s, id, "scan_failed", "Wi-Fi scan failed");
            return;
        }
        sbuf r;
        sb_init(&r);
        sb_putc(&r, '{');
        sb_json_key(&r, "networks"); sb_puts(&r, arr.data ? arr.data : "[]"); sb_putc(&r, ',');
        sb_json_key(&r, "count"); sb_printf(&r, "%d", count);
        sb_putc(&r, '}');
        session_respond_sbuf(s, id, &r);
        sb_free(&r);
        sb_free(&arr);
        return;
    }
    if (!strcmp(method, "network.connect")) {
        char ssid[160] = "", psk[160] = "", country[16] = "";
        if (!require_str(params, "ssid", ssid, sizeof ssid)) {
            session_respond_error(s, id, "bad_params", "ssid is required");
            return;
        }
        const char *p = json_obj_str(params, "psk", NULL);
        if (!p) p = json_obj_str(params, "password", "");
        if (p) snprintf(psk, sizeof psk, "%s", p);
        const char *c = json_obj_str(params, "country", "");
        if (c && *c) {
            snprintf(country, sizeof country, "%s", c);
            util_trim(country);
        }
        char errmsg[300] = "";
        int rc = query_network_connect(d, ssid, psk, country, errmsg, sizeof errmsg);
        if (rc == 0) {
            char ip[64] = "";
            query_network_status(d, NULL, 0, ip, sizeof ip);
            sbuf r;
            sb_init(&r);
            sb_putc(&r, '{');
            sb_json_key(&r, "ok"); sb_puts(&r, "true"); sb_putc(&r, ',');
            sb_json_key(&r, "ssid"); sb_json_str(&r, ssid); sb_putc(&r, ',');
            sb_json_key(&r, "ip"); sb_json_str(&r, ip);
            sb_putc(&r, '}');
            session_respond_sbuf(s, id, &r);
            sb_free(&r);
            task_notify_state_changed(d, "network");
        } else if (rc == 2) {
            session_respond_error(s, id, "need_country",
                                  errmsg[0] ? errmsg : "This network needs a country code");
        } else {
            session_respond_error(s, id, "connect_failed",
                                  errmsg[0] ? errmsg : "Wi-Fi connection failed");
        }
        return;
    }
    if (!strcmp(method, "clock.status")) {
        sbuf r;
        sb_init(&r);
        methods_clock_status_json(d, &r);
        session_respond_sbuf(s, id, &r);
        sb_free(&r);
        return;
    }
    if (!strcmp(method, "clock.sync")) {
        int override = -1;
        json_val *nv = json_obj_get(params, "ntp");
        if (nv && nv->type != JSON_NULL) {
            int b = json_bool(nv, -1);
            if (b == 0 || b == 1) override = b;
        }
        char out[128] = "";
        int rc = query_ntp_sync(d, override, out, sizeof out);
        int failed = (rc != 0) || !strcmp(out, "failed") || !*out;
        if (!failed) {
            long long epoch = (long long)time(NULL);
            if (!strncmp(out, "synced ", 7)) epoch = strtoll(out + 7, NULL, 10);
            else if (!strncmp(out, "valid ", 6)) epoch = strtoll(out + 6, NULL, 10);
            sbuf r;
            sb_init(&r);
            sb_putc(&r, '{');
            sb_json_key(&r, "ok"); sb_puts(&r, "true"); sb_putc(&r, ',');
            sb_json_key(&r, "state");
            if (!strncmp(out, "synced", 6)) sb_json_str(&r, "synced");
            else if (!strncmp(out, "valid", 5)) sb_json_str(&r, "valid");
            else if (!strcmp(out, "disabled")) sb_json_str(&r, "disabled");
            else sb_json_str(&r, out);
            sb_putc(&r, ',');
            sb_json_key(&r, "epoch"); sb_printf(&r, "%lld", epoch);
            sb_putc(&r, '}');
            session_respond_sbuf(s, id, &r);
            sb_free(&r);
            task_notify_state_changed(d, "clock");
            return;
        }
        clock_sync_ctx_t *ctx = calloc(1, sizeof(*ctx));
        if (!ctx) {
            session_respond_error(s, id, "internal", "out of memory");
            return;
        }
        ctx->s = s;
        snprintf(ctx->id, sizeof ctx->id, "%s", id ? id : "");
        d->prompt_counter++;
        char req_id[32];
        snprintf(req_id, sizeof req_id, "cr%lu", d->prompt_counter);
        sbuf cp;
        sb_init(&cp);
        sb_putc(&cp, '{');
        sb_json_key(&cp, "requestId"); sb_json_str(&cp, req_id); sb_putc(&cp, ',');
        sb_json_key(&cp, "currentEpoch"); sb_printf(&cp, "%lld", (long long)time(NULL)); sb_putc(&cp, ',');
        sb_json_key(&cp, "reason"); sb_json_str(&cp, "NTP clock sync failed");
        sb_putc(&cp, '}');
        pending_request(d, "clock.request", cp.data, NULL, PRPD_PROMPT_TIMEOUT_MS,
                        cb_clock_sync, ctx);
        sb_free(&cp);
        return;
    }
    if (!strcmp(method, "install.start")) {
        if (d->task.present && d->task.active) {
            session_respond_error(s, id, "busy", "another task is active");
            return;
        }
        if (!daemon_check_install_lock(d)) {
            session_respond_error(s, id, "busy", "an installer is already running");
            return;
        }
        task_begin(d, "install", params, "preparing");
        char tid[32];
        snprintf(tid, sizeof tid, "%s", d->task.id);
        sbuf r;
        sb_init(&r);
        sb_putc(&r, '{');
        sb_json_key(&r, "taskId"); sb_json_str(&r, tid);
        sb_putc(&r, '}');
        session_respond_sbuf(s, id, &r);
        sb_free(&r);
        task_start_install(d, &d->task);
        return;
    }
    if (!strcmp(method, "install.confirm")) {
        const char *tid = json_obj_str(params, "taskId", "");
        if (!d->task.present || !d->task.active || strcmp(d->task.id, tid) != 0) {
            session_respond_error(s, id, "not_found", "no matching active install task");
            return;
        }
        send_ok(s, id);
        return;
    }
    if (!strcmp(method, "install.cancel")) {
        const char *tid = json_obj_str(params, "taskId", "");
        if (!d->task.present || !d->task.active) {
            session_respond_error(s, id, "no_task", "no active task");
            return;
        }
        if (tid && *tid && strcmp(d->task.id, tid) != 0) {
            session_respond_error(s, id, "not_found", "task id does not match the active task");
            return;
        }
        int too_late = 0;
        task_cancel_active(d, &too_late);
        if (too_late) {
            session_respond_error(s, id, "too_late",
                                  "the installer has already started modifying the target partition");
            return;
        }
        sbuf r;
        sb_init(&r);
        sb_putc(&r, '{');
        sb_json_key(&r, "ok"); sb_puts(&r, "true"); sb_putc(&r, ',');
        sb_json_key(&r, "cancelled"); sb_puts(&r, "true");
        sb_putc(&r, '}');
        session_respond_sbuf(s, id, &r);
        sb_free(&r);
        return;
    }
    if (!strcmp(method, "task.get")) {
        sbuf r;
        sb_init(&r);
        snapshot_active_task_json(d, &r);
        session_respond_sbuf(s, id, &r);
        sb_free(&r);
        return;
    }
    if (!strcmp(method, "task.logs")) {
        const char *tid = json_obj_str(params, "taskId", "");
        char owner[32] = "";
        if (tid && *tid) snprintf(owner, sizeof owner, "%s", tid);
        else if (d->task.present) snprintf(owner, sizeof owner, "%s", d->task.id);
        long long since = json_obj_int(params, "sinceSeq", 0);
        sbuf r;
        sb_init(&r);
        long long next = 0;
        task_logs_json(d, owner, since, &r, &next);
        session_respond_sbuf(s, id, &r);
        sb_free(&r);
        return;
    }
    if (!strcmp(method, "terminal.open")) {
        int cols = (int)json_obj_int(params, "cols", 80);
        int rows = (int)json_obj_int(params, "rows", 24);
        const char *shell = json_obj_str(params, "shell", NULL);
        if (!shell || !*shell)
            shell = prpd_tool("PRPD_PRP_LOGIN_SH", "PRP_LOGIN_SH", "/usr/bin/prp-login-sh");
        terminal_t *slot = NULL;
        for (int i = 0; i < PRPD_MAX_TERMINALS; i++) {
            if (!d->terminals[i].used) { slot = &d->terminals[i]; break; }
        }
        if (!slot) {
            session_respond_error(s, id, "too_many_terminals", "terminal limit reached");
            return;
        }
        memset(slot, 0, sizeof(*slot));
        slot->pty.master = -1;
        slot->pty.pid = -1;
        if (prpd_pty_spawn(&slot->pty, cols, rows, shell) != 0) {
            session_respond_error(s, id, "pty_failed", "could not spawn terminal");
            return;
        }
        slot->used = 1;
        d->term_counter++;
        snprintf(slot->id, sizeof slot->id, "term-%lu", d->term_counter);
        sbuf r;
        sb_init(&r);
        sb_putc(&r, '{');
        sb_json_key(&r, "terminalId"); sb_json_str(&r, slot->id); sb_putc(&r, ',');
        sb_json_key(&r, "cols"); sb_printf(&r, "%d", slot->pty.cols); sb_putc(&r, ',');
        sb_json_key(&r, "rows"); sb_printf(&r, "%d", slot->pty.rows);
        sb_putc(&r, '}');
        session_respond_sbuf(s, id, &r);
        sb_free(&r);
        return;
    }
    if (!strcmp(method, "terminal.write")) {
        const char *tid = json_obj_str(params, "terminalId", "");
        const char *b64 = json_obj_str(params, "dataBase64", "");
        terminal_t *t = terminal_find(d, tid);
        if (!t) {
            session_respond_error(s, id, "not_found", "unknown terminal");
            return;
        }
        size_t len = 0;
        char *data = util_base64_decode(b64, &len);
        if (!data) {
            session_respond_error(s, id, "bad_params", "invalid base64 data");
            return;
        }
        size_t off = 0;
        int ok = 1;
        long long deadline = util_now_ms() + 2000;
        while (off < len) {
            ssize_t n = write(t->pty.master, data + off, len - off);
            if (n > 0) { off += (size_t)n; continue; }
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                long long left = deadline - util_now_ms();
                if (left <= 0) { ok = 0; break; }
                struct pollfd pfd = { t->pty.master, POLLOUT, 0 };
                int pr = poll(&pfd, 1, (int)left);
                if (pr <= 0) { ok = 0; break; }
                continue;
            }
            ok = 0;
            break;
        }
        free(data);
        if (!ok) session_respond_error(s, id, "pty_write_failed", "could not write to terminal");
        else send_ok(s, id);
        return;
    }
    if (!strcmp(method, "terminal.resize")) {
        const char *tid = json_obj_str(params, "terminalId", "");
        terminal_t *t = terminal_find(d, tid);
        if (!t) {
            session_respond_error(s, id, "not_found", "unknown terminal");
            return;
        }
        int cols = (int)json_obj_int(params, "cols", t->pty.cols);
        int rows = (int)json_obj_int(params, "rows", t->pty.rows);
        prpd_pty_resize(&t->pty, cols, rows);
        send_ok(s, id);
        return;
    }
    if (!strcmp(method, "terminal.close")) {
        const char *tid = json_obj_str(params, "terminalId", "");
        terminal_t *t = terminal_find(d, tid);
        if (!t) {
            session_respond_error(s, id, "not_found", "unknown terminal");
            return;
        }
        if (t->pty.master >= 0) { close(t->pty.master); t->pty.master = -1; }
        if (t->pty.pid > 0) {
            kill(-t->pty.pid, SIGHUP);
            kill(-t->pty.pid, SIGTERM);
            int st;
            if (waitpid(t->pty.pid, &st, WNOHANG) == 0) {
                kill(-t->pty.pid, SIGKILL);
                kill(t->pty.pid, SIGKILL);
                waitpid(t->pty.pid, &st, 0);
            }
            t->pty.pid = -1;
        }
        memset(t, 0, sizeof(*t));
        t->pty.master = -1;
        t->pty.pid = -1;
        send_ok(s, id);
        return;
    }
    if (!strcmp(method, "system.reboot") || !strcmp(method, "system.poweroff")) {
        if (d->task.present && d->task.active) {
            session_respond_error(s, id, "busy", "a task is currently running");
            return;
        }
        if (!daemon_check_install_lock(d)) {
            session_respond_error(s, id, "busy", "an installer is already running");
            return;
        }
        int is_reboot = !strcmp(method, "system.reboot");
        char *argv[4];
        int argc = 0;
        if (is_reboot) {
            const char *target = json_obj_str(params, "target", "system");
            const char *bin = prpd_tool("PRPD_REBOOT_BIN", "REBOOT_BIN", "reboot");
            argv[argc++] = (char *)bin;
            argv[argc++] = (char *)"-f";
            if (target && *target && strcmp(target, "system") != 0) {
                if (strcmp(target, "recovery") != 0 && strcmp(target, "bootloader") != 0) {
                    session_respond_error(s, id, "bad_params",
                                          "target must be system, recovery or bootloader");
                    return;
                }
                argv[argc++] = (char *)target;
            }
        } else {
            const char *bin = prpd_tool("PRPD_POWEROFF_BIN", "POWEROFF_BIN", "poweroff");
            argv[argc++] = (char *)bin;
            argv[argc++] = (char *)"-f";
        }
        argv[argc] = NULL;
        spawn_delayed_exec(argv);
        sbuf r;
        sb_init(&r);
        sb_putc(&r, '{');
        sb_json_key(&r, "ok"); sb_puts(&r, "true");
        if (is_reboot) {
            sb_putc(&r, ',');
            sb_json_key(&r, "target"); sb_json_str(&r, json_obj_str(params, "target", "system"));
        }
        sb_putc(&r, '}');
        session_respond_sbuf(s, id, &r);
        sb_free(&r);
        return;
    }

    session_respond_error(s, id, "unsupported_method", "unknown method");
}
