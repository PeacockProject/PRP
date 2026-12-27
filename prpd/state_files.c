/* Device metadata, state/marker files and lock helpers. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "daemon.h"
#include "state.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/utsname.h>
#include <unistd.h>

static void copy_conf(const char *path, const char *key, const char *env_override,
                      char *out, size_t cap) {
    if (env_override && *env_override) {
        snprintf(out, cap, "%s", env_override);
        return;
    }
    if (state_conf_get(path, key, out, cap) == 0 && out[0]) return;
    out[0] = '\0';
}

static void read_first_repo_url(const char *path, char *out, size_t cap) {
    out[0] = '\0';
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[768];
    while (fgets(line, sizeof line, f)) {
        char *p = strstr(line, "url");
        if (!p) continue;
        p = strchr(p, '=');
        if (!p) continue;
        p++;
        while (*p == ' ' || *p == '\t') p++;
        if (*p != '"') continue;
        p++;
        char *e = strchr(p, '"');
        if (!e) continue;
        size_t n = (size_t)(e - p);
        if (n >= cap) n = cap - 1;
        memcpy(out, p, n);
        out[n] = '\0';
        break;
    }
    fclose(f);
}

void daemon_load_device_info(daemon_t *d) {
    const char *conf = getenv("PRPD_DEVICE_CONF");
    if (!conf || !*conf) conf = "/etc/prp/device.conf";

    copy_conf(conf, "DEVICE_CODENAME", getenv("PRPD_CODENAME"), d->codename, sizeof d->codename);
    if (!d->codename[0]) snprintf(d->codename, sizeof d->codename, "%s",
        getenv("PRPD_DEFAULT_CODENAME") ? getenv("PRPD_DEFAULT_CODENAME") : "unknown");

    copy_conf(conf, "DEVICE_NAME", getenv("PRPD_DEVICE_NAME"), d->device_name, sizeof d->device_name);
    if (!d->device_name[0]) snprintf(d->device_name, sizeof d->device_name, "%s", d->codename);

    copy_conf(conf, "PRP_VERSION", getenv("PRPD_PRP_VERSION"), d->prp_version, sizeof d->prp_version);
    if (!d->prp_version[0]) {
        const char *vp = getenv("PRPD_VERSION_FILE");
        if (!vp || !*vp) vp = "/etc/prp/version";
        size_t n = 0;
        char *v = util_read_file(vp, &n);
        if (v) {
            char *nl = strchr(v, '\n');
            if (nl) *nl = '\0';
            util_trim(v);
            if (*v) snprintf(d->prp_version, sizeof d->prp_version, "%s", v);
            free(v);
        }
    }
    if (!d->prp_version[0]) snprintf(d->prp_version, sizeof d->prp_version, "dev");

    copy_conf(conf, "PRP_CHANNEL", getenv("PRPD_CHANNEL"), d->channel, sizeof d->channel);
    if (!d->channel[0]) snprintf(d->channel, sizeof d->channel, "edge");

    snprintf(d->port, sizeof d->port, "%s",
             getenv("PRPD_PORT") && *getenv("PRPD_PORT") ? getenv("PRPD_PORT") : d->codename);

    struct utsname uts;
    if (uname(&uts) == 0) {
        if (!strcmp(uts.machine, "arm64")) snprintf(d->arch, sizeof d->arch, "aarch64");
        else if (!strcmp(uts.machine, "armv7l") || !strcmp(uts.machine, "armv7hl"))
            snprintf(d->arch, sizeof d->arch, "armv7h");
        else snprintf(d->arch, sizeof d->arch, "%.*s", (int)sizeof d->arch - 1, uts.machine);
    } else {
        snprintf(d->arch, sizeof d->arch, "aarch64");
    }

    const char *ru = getenv("PRPD_REPO_URL");
    if (ru && *ru) {
        snprintf(d->repo_url, sizeof d->repo_url, "%s", ru);
    } else {
        const char *cfg = getenv("FTR_CONFIG");
        if (!cfg || !*cfg) cfg = "/etc/feather/feather.conf";
        read_first_repo_url(cfg, d->repo_url, sizeof d->repo_url);
    }
}

void task_snapshot_json(daemon_t *d, sbuf *b, task_t *t) {
    (void)d;
    sb_putc(b, '{');
    sb_json_key(b, "id"); sb_json_str(b, t->id); sb_putc(b, ',');
    sb_json_key(b, "kind"); sb_json_str(b, t->kind); sb_putc(b, ',');
    sb_json_key(b, "state"); sb_json_str(b, t->state); sb_putc(b, ',');
    sb_json_key(b, "step"); sb_printf(b, "%d", t->step); sb_putc(b, ',');
    sb_json_key(b, "stepTotal"); sb_printf(b, "%d", t->step_total); sb_putc(b, ',');
    sb_json_key(b, "title"); sb_json_str(b, t->title); sb_putc(b, ',');
    sb_json_key(b, "percent"); sb_printf(b, "%d", t->percent); sb_putc(b, ',');
    sb_json_key(b, "startedAt"); sb_printf(b, "%lld", t->started_at);
    if (t->finished_at) {
        sb_putc(b, ',');
        sb_json_key(b, "finishedAt"); sb_printf(b, "%lld", t->finished_at);
    }
    if (t->summary[0]) {
        sb_putc(b, ',');
        sb_json_key(b, "summary"); sb_json_str(b, t->summary);
    }
    if (t->error_msg[0] || t->state[0] == 'e' || !strcmp(t->state, "cancelled")) {
        sb_putc(b, ',');
        sb_json_key(b, "error");
        sb_putc(b, '{');
        sb_json_key(b, "code"); sb_json_str(b, t->error_code[0] ? t->error_code : "error"); sb_putc(b, ',');
        sb_json_key(b, "message"); sb_json_str(b, t->error_msg);
        sb_putc(b, '}');
    }
    sb_putc(b, '}');
}

void snapshot_active_task_json(daemon_t *d, sbuf *b) {
    if (d->task.present && d->task.active) task_snapshot_json(d, b, &d->task);
    else sb_puts(b, "null");
}

void snapshot_last_result_json(daemon_t *d, sbuf *b) {
    task_t *t = &d->task;
    if (!t->present || t->active) {
        sb_puts(b, "null");
        return;
    }
    sb_putc(b, '{');
    sb_json_key(b, "taskId"); sb_json_str(b, t->id); sb_putc(b, ',');
    sb_json_key(b, "kind"); sb_json_str(b, t->kind); sb_putc(b, ',');
    sb_json_key(b, "state"); sb_json_str(b, t->state);
    if (t->summary[0]) {
        sb_putc(b, ',');
        sb_json_key(b, "summary"); sb_json_str(b, t->summary);
    }
    if (t->error_msg[0]) {
        sb_putc(b, ',');
        sb_json_key(b, "error");
        sb_putc(b, '{');
        sb_json_key(b, "code"); sb_json_str(b, t->error_code[0] ? t->error_code : "error"); sb_putc(b, ',');
        sb_json_key(b, "message"); sb_json_str(b, t->error_msg);
        sb_putc(b, '}');
    }
    sb_putc(b, '}');
}

void snapshot_device_json(daemon_t *d, sbuf *b) {
    sb_putc(b, '{');
    char *key = util_read_file("/etc/feather/port.pub", NULL);
    if (key) {
        sb_json_key(b, "portKey"); sb_json_str(b, key); sb_putc(b, ',');
        free(key);
    }
    sb_json_key(b, "codename"); sb_json_str(b, d->codename); sb_putc(b, ',');
    sb_json_key(b, "port"); sb_json_str(b, d->port); sb_putc(b, ',');
    sb_json_key(b, "name"); sb_json_str(b, d->device_name); sb_putc(b, ',');
    sb_json_key(b, "prpVersion"); sb_json_str(b, d->prp_version); sb_putc(b, ',');
    sb_json_key(b, "channel"); sb_json_str(b, d->channel);
    sb_putc(b, '}');
}

void daemon_write_state(daemon_t *d) {
    sbuf b;
    sb_init(&b);
    session_t *active = daemon_active_session(d);
    sb_putc(&b, '{');
    sb_json_key(&b, "desktop"); sb_puts(&b, active ? "true" : "false"); sb_putc(&b, ',');
    sb_json_key(&b, "sessionId");
    if (active) sb_json_str(&b, active->id); else sb_puts(&b, "null");
    sb_putc(&b, ',');
    sb_json_key(&b, "updatedAt"); sb_printf(&b, "%lld", util_now_epoch()); sb_putc(&b, ',');
    sb_json_key(&b, "deviceName"); sb_json_str(&b, d->device_name); sb_putc(&b, ',');
    sb_json_key(&b, "codename"); sb_json_str(&b, d->codename); sb_putc(&b, ',');
    sb_json_key(&b, "activeTask"); snapshot_active_task_json(d, &b); sb_putc(&b, ',');
    sb_json_key(&b, "lastResult"); snapshot_last_result_json(d, &b);
    sb_putc(&b, '}');
    state_write_atomic(d->state_path, b.data ? b.data : "{}", b.len);
    sb_free(&b);
}

void daemon_update_marker(daemon_t *d, int connected) {
    if (!connected) {
        unlink(d->marker_path);
        return;
    }
    session_t *active = daemon_active_session(d);
    if (!active) {
        unlink(d->marker_path);
        return;
    }
    char buf[128];
    int n = snprintf(buf, sizeof buf, "%s %lld\n", active->id, util_now_epoch());
    state_write_atomic(d->marker_path, buf, (size_t)n);
}

int daemon_check_install_lock(daemon_t *d) {
    int fd = state_try_lock(d->install_lock_path);
    if (fd < 0) return 0;
    state_unlock(fd);
    return 1;
}

int daemon_hold_task_lock(daemon_t *d) {
    if (d->task_lock_fd >= 0) return 0;
    d->task_lock_fd = state_try_lock(d->task_lock_path);
    return d->task_lock_fd >= 0 ? 0 : -1;
}

void daemon_release_task_lock(daemon_t *d) {
    if (d->task_lock_fd >= 0) {
        state_unlock(d->task_lock_fd);
        d->task_lock_fd = -1;
    }
}
