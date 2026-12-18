/* Task lifecycle, installer protocol translation, log ring, cancellation. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "daemon.h"
#include "state.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

long long clock_floor_epoch(void) {
    const char *e = getenv("PRPD_CLOCK_FLOOR");
    if (!e || !*e) e = getenv("PRP_CLOCK_FLOOR");
    if (e && *e) {
        long long v = strtoll(e, NULL, 10);
        if (v > 0) return v;
    }
    return 1704067200LL; /* 2024-01-01 UTC, same default as prp-ntp */
}

int apply_clock_epoch(long long epoch) {
    if (epoch <= 0) return -1;
    const char *datebin = getenv("PRPD_DATE_BIN");
    if (datebin && *datebin) {
        char val[64];
        snprintf(val, sizeof val, "@%lld", epoch);
        char *argv[] = { (char *)datebin, "-u", "-s", val, NULL };
        cmd_result_t res;
        int rc = util_run_cmd(argv, 5000, &res);
        util_cmd_result_free(&res);
        return rc == 0 ? 0 : -1;
    }
    struct timespec ts;
    ts.tv_sec = (time_t)epoch;
    ts.tv_nsec = 0;
    if (clock_settime(CLOCK_REALTIME, &ts) == 0) return 0;
    char val[64];
    snprintf(val, sizeof val, "@%lld", epoch);
    char *argv[] = { "date", "-u", "-s", val, NULL };
    cmd_result_t res;
    int rc = util_run_cmd(argv, 5000, &res);
    util_cmd_result_free(&res);
    return rc == 0 ? 0 : -1;
}

void task_init_logs(daemon_t *d) {
    if (!d->logs) {
        d->logs = calloc(PRPD_LOG_RING, sizeof(log_line_t));
        if (!d->logs) return;
    }
    d->log_head = 0;
    d->log_count = 0;
    if (d->next_seq <= 0) d->next_seq = 1;
}

void task_close_child_fds(task_t *t) {
    if (!t) return;
    if (t->out_fd >= 0) { close(t->out_fd); t->out_fd = -1; }
    if (t->err_fd >= 0) { close(t->err_fd); t->err_fd = -1; }
    if (t->ask_wr >= 0) { close(t->ask_wr); t->ask_wr = -1; }
}

void task_slot_clear(daemon_t *d) {
    task_t *t = &d->task;
    task_close_child_fds(t);
    if (t->log_fd >= 0) { close(t->log_fd); t->log_fd = -1; }
    if (t->params) { json_free(t->params); t->params = NULL; }
    sb_free(&t->outbuf);
    sb_free(&t->errbuf);
    memset(t, 0, sizeof(*t));
    t->out_fd = t->err_fd = t->ask_wr = t->log_fd = -1;
    t->pre.ntp = -1;
}

void task_free_globals(daemon_t *d) {
    if (!d) return;
    task_close_child_fds(&d->task);
    if (d->task.log_fd >= 0) { close(d->task.log_fd); d->task.log_fd = -1; }
    if (d->task.params) { json_free(d->task.params); d->task.params = NULL; }
    sb_free(&d->task.outbuf);
    sb_free(&d->task.errbuf);
    free(d->logs);
    d->logs = NULL;
    d->log_head = d->log_count = 0;
}

void task_emit_event(daemon_t *d, task_t *t, const char *event, const char *extra_fields) {
    sbuf data;
    sb_init(&data);
    sb_putc(&data, '{');
    sb_json_key(&data, "taskId"); sb_json_str(&data, t ? t->id : ""); sb_putc(&data, ',');
    sb_json_key(&data, "seq"); sb_printf(&data, "%lld", d->next_seq++); sb_putc(&data, ',');
    sb_json_key(&data, "ts"); sb_printf(&data, "%lld", util_now_epoch());
    if (extra_fields && *extra_fields) {
        sb_putc(&data, ',');
        sb_puts(&data, extra_fields);
    }
    sb_putc(&data, '}');
    session_emit_sbuf(d, event, &data);
    sb_free(&data);
}

void task_notify_state_changed(daemon_t *d, const char *what) {
    daemon_write_state(d);
    sbuf data;
    sb_init(&data);
    sb_putc(&data, '{');
    sb_json_key(&data, "changed");
    sb_putc(&data, '[');
    sb_json_str(&data, what ? what : "task");
    sb_putc(&data, ']');
    sb_putc(&data, '}');
    session_emit_sbuf(d, "state.changed", &data);
    sb_free(&data);
}

static void open_task_log(daemon_t *d, task_t *t) {
    (void)d;
    const char *dir = getenv("PRPD_LOG_DIR");
    if (!dir || !*dir) dir = "/tmp/prpd";
    util_mkdir_p(dir);
    char path[640];
    if (snprintf(path, sizeof path, "%s/task-%s.log", dir, t->id) >= (int)sizeof path) return;
    t->log_fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
}

void task_begin(daemon_t *d, const char *kind, json_val *params, const char *state) {
    task_slot_clear(d);
    task_t *t = &d->task;
    d->task_counter++;
    snprintf(t->id, sizeof t->id, "t%lu", d->task_counter);
    snprintf(t->kind, sizeof t->kind, "%s", kind ? kind : "task");
    snprintf(t->state, sizeof t->state, "%s", state ? state : "preparing");
    t->present = 1;
    t->active = 1;
    t->started_at = util_now_epoch();
    t->pre.ntp = -1;
    t->params = params ? json_clone(params) : NULL;
    sb_init(&t->outbuf);
    sb_init(&t->errbuf);
    open_task_log(d, t);
    daemon_hold_task_lock(d);

    sbuf extra;
    sb_init(&extra);
    sb_json_key(&extra, "kind"); sb_json_str(&extra, t->kind); sb_putc(&extra, ',');
    sb_json_key(&extra, "state"); sb_json_str(&extra, t->state); sb_putc(&extra, ',');
    sb_json_key(&extra, "params");
    json_write(&extra, t->params);
    task_emit_event(d, t, "task.started", extra.data);
    sb_free(&extra);
    daemon_write_state(d);
    task_notify_state_changed(d, "task");
}

void task_log(daemon_t *d, task_t *t, const char *level, const char *fmt, ...) {
    char text[PRPD_LOG_TEXT];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt ? fmt : "", ap);
    va_end(ap);
    size_t len = strlen(text);
    while (len > 0 && (text[len - 1] == '\n' || text[len - 1] == '\r')) text[--len] = '\0';

    const char *lvl = "info";
    if (level && !strncasecmp(level, "warn", 4)) lvl = "warn";
    else if (level && !strncasecmp(level, "err", 3)) lvl = "error";

    if (!d->logs) task_init_logs(d);
    if (!d->logs) return;
    size_t idx;
    if (d->log_count < PRPD_LOG_RING) {
        idx = (d->log_head + d->log_count) % PRPD_LOG_RING;
        d->log_count++;
    } else {
        idx = d->log_head;
        d->log_head = (d->log_head + 1) % PRPD_LOG_RING;
    }
    log_line_t *l = &d->logs[idx];
    l->seq = d->next_seq++;
    l->ts = util_now_epoch();
    snprintf(l->level, sizeof l->level, "%s", lvl);
    snprintf(l->task_id, sizeof l->task_id, "%s", t ? t->id : "");
    snprintf(l->text, sizeof l->text, "%s", text);

    if (t && t->log_fd >= 0) {
        char line[PRPD_LOG_TEXT + 32];
        int n = snprintf(line, sizeof line, "[%s] %s\n", lvl, text);
        if (n > 0) {
            ssize_t ignored = write(t->log_fd, line, (size_t)n);
            (void)ignored;
        }
    }

    sbuf data;
    sb_init(&data);
    sb_putc(&data, '{');
    sb_json_key(&data, "taskId"); sb_json_str(&data, l->task_id); sb_putc(&data, ',');
    sb_json_key(&data, "seq"); sb_printf(&data, "%lld", l->seq); sb_putc(&data, ',');
    sb_json_key(&data, "ts"); sb_printf(&data, "%lld", l->ts); sb_putc(&data, ',');
    sb_json_key(&data, "level"); sb_json_str(&data, l->level); sb_putc(&data, ',');
    sb_json_key(&data, "text"); sb_json_str(&data, l->text);
    sb_putc(&data, '}');
    session_emit_sbuf(d, "task.log", &data);
    sb_free(&data);
}

void task_emit_started(daemon_t *d, task_t *t) {
    sbuf extra;
    sb_init(&extra);
    sb_json_key(&extra, "kind"); sb_json_str(&extra, t->kind); sb_putc(&extra, ',');
    sb_json_key(&extra, "params"); json_write(&extra, t->params);
    task_emit_event(d, t, "task.started", extra.data);
    sb_free(&extra);
}

void task_emit_step(daemon_t *d, task_t *t) {
    sbuf extra;
    sb_init(&extra);
    sb_json_key(&extra, "index"); sb_printf(&extra, "%d", t->step); sb_putc(&extra, ',');
    sb_json_key(&extra, "total"); sb_printf(&extra, "%d", t->step_total); sb_putc(&extra, ',');
    sb_json_key(&extra, "title"); sb_json_str(&extra, t->title);
    task_emit_event(d, t, "task.step", extra.data);
    sb_free(&extra);
}

void task_emit_progress(daemon_t *d, task_t *t) {
    char extra[64];
    snprintf(extra, sizeof extra, "\"percent\":%d", t->percent);
    task_emit_event(d, t, "task.progress", extra);
}

void task_emit_done(daemon_t *d, task_t *t) {
    sbuf extra;
    sb_init(&extra);
    sb_json_key(&extra, "summary"); sb_json_str(&extra, t->summary);
    task_emit_event(d, t, "task.done", extra.data);
    sb_free(&extra);
}

void task_emit_error(daemon_t *d, task_t *t) {
    sbuf extra;
    sb_init(&extra);
    sb_json_key(&extra, "code"); sb_json_str(&extra, t->error_code[0] ? t->error_code : "error"); sb_putc(&extra, ',');
    sb_json_key(&extra, "message"); sb_json_str(&extra, t->error_msg);
    task_emit_event(d, t, "task.error", extra.data);
    sb_free(&extra);
}

void task_fail(daemon_t *d, task_t *t, const char *code, const char *msg) {
    if (!t || !t->active) return;
    if (t->pid > 0) {
        kill(-t->pid, SIGTERM);
        kill(t->pid, SIGTERM);
        int st = 0;
        for (int i = 0; i < 20; i++) {
            pid_t w = waitpid(t->pid, &st, WNOHANG);
            if (w == t->pid || w < 0) break;
            struct timespec ts = { 0, 10 * 1000 * 1000 };
            nanosleep(&ts, NULL);
        }
        if (waitpid(t->pid, &st, WNOHANG) == 0) {
            kill(-t->pid, SIGKILL);
            kill(t->pid, SIGKILL);
            waitpid(t->pid, &st, 0);
        }
        t->pid = 0;
    }
    task_close_child_fds(t);
    snprintf(t->state, sizeof t->state, "error");
    snprintf(t->error_code, sizeof t->error_code, "%s", code ? code : "error");
    snprintf(t->error_msg, sizeof t->error_msg, "%s", msg ? msg : "task failed");
    t->finished_at = util_now_epoch();
    t->active = 0;
    daemon_release_task_lock(d);
    task_log(d, t, "error", "%s", t->error_msg);
    if (t->log_fd >= 0) { close(t->log_fd); t->log_fd = -1; }
    pending_cancel_task(d, t->id, "cancelled", "task failed");
    task_emit_error(d, t);
    daemon_write_state(d);
    task_notify_state_changed(d, "task");
}

int task_expects_done(const task_t *t) {
    return t && !strcmp(t->kind, "install");
}

void task_finish(daemon_t *d, task_t *t, int exit_code) {
    if (!t || !t->active) return;
    task_close_child_fds(t);
    t->exit_code = exit_code;
    t->active = 0;
    t->finished_at = util_now_epoch();

    int success = 0;
    if (t->cancel_requested) {
        snprintf(t->state, sizeof t->state, "cancelled");
        snprintf(t->error_code, sizeof t->error_code, "cancelled");
        snprintf(t->error_msg, sizeof t->error_msg, "Cancelled by user");
    } else if (t->error_seen || exit_code != 0) {
        snprintf(t->state, sizeof t->state, "error");
        if (!t->error_code[0]) snprintf(t->error_code, sizeof t->error_code, "task_failed");
        if (!t->error_msg[0]) {
            if (t->last_err[0]) snprintf(t->error_msg, sizeof t->error_msg, "%s", t->last_err);
            else if (t->last_out[0]) snprintf(t->error_msg, sizeof t->error_msg, "%s", t->last_out);
            else snprintf(t->error_msg, sizeof t->error_msg, "%s exited with status %d",
                          t->kind, exit_code);
        }
    } else if (task_expects_done(t) && !t->done_seen) {
        snprintf(t->state, sizeof t->state, "error");
        snprintf(t->error_code, sizeof t->error_code, "protocol_error");
        snprintf(t->error_msg, sizeof t->error_msg,
                 "installer exited without reporting DONE");
    } else {
        success = 1;
        snprintf(t->state, sizeof t->state, "done");
        if (!strcmp(t->kind, "install")) snprintf(t->summary, sizeof t->summary, "Installation complete.");
        else if (!strcmp(t->kind, "flavor.add")) snprintf(t->summary, sizeof t->summary, "Flavor added.");
        else if (!strcmp(t->kind, "flavor.remove")) snprintf(t->summary, sizeof t->summary, "Flavor removed.");
        else snprintf(t->summary, sizeof t->summary, "Task complete.");
    }

    daemon_release_task_lock(d);
    if (success) {
        task_log(d, t, "info", "%s", t->summary);
    } else {
        task_log(d, t, "error", "%s", t->error_msg);
    }
    if (t->log_fd >= 0) { close(t->log_fd); t->log_fd = -1; }
    pending_cancel_task(d, t->id, "cancelled", "task finished");
    if (success) task_emit_done(d, t);
    else task_emit_error(d, t);
    daemon_write_state(d);
    task_notify_state_changed(d, "task");
}

void task_write_reply(task_t *t, int ok, const char *value) {
    if (!t || t->ask_wr < 0) return;
    char buf[1024];
    int n;
    if (ok) {
        if (value && *value) n = snprintf(buf, sizeof buf, "OK %s\n", value);
        else n = snprintf(buf, sizeof buf, "OK\n");
    } else {
        n = snprintf(buf, sizeof buf, "NO\n");
    }
    if (n > 0) util_write_all(t->ask_wr, buf, (size_t)n);
}

int task_spawn_process(daemon_t *d, task_t *t, char *const argv[], int with_ask) {
    (void)d;
    int op[2] = { -1, -1 }, ep[2] = { -1, -1 }, ap[2] = { -1, -1 };
    if (pipe(op) != 0) return -1;
    if (pipe(ep) != 0) { close(op[0]); close(op[1]); return -1; }
    if (with_ask && pipe(ap) != 0) {
        close(op[0]); close(op[1]); close(ep[0]); close(ep[1]);
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(op[0]); close(op[1]); close(ep[0]); close(ep[1]);
        if (with_ask) { close(ap[0]); close(ap[1]); }
        return -1;
    }
    if (pid == 0) {
        setsid();
        int dn = open("/dev/null", O_RDONLY);
        if (dn >= 0) {
            dup2(dn, STDIN_FILENO);
            if (dn > 3) close(dn);
        }
        dup2(op[1], STDOUT_FILENO);
        dup2(ep[1], STDERR_FILENO);
        if (with_ask) {
            dup2(ap[0], 3);
            setenv("PRP_INSTALL_ASK", "1", 1);
        }
        if (t->pre.proxy[0]) {
            const char *proxy = t->pre.proxy;
            const char *no_proxy = "localhost,127.0.0.1,::1";
            setenv("http_proxy", proxy, 1);
            setenv("https_proxy", proxy, 1);
            setenv("HTTP_PROXY", proxy, 1);
            setenv("HTTPS_PROXY", proxy, 1);
            setenv("no_proxy", no_proxy, 1);
            setenv("NO_PROXY", no_proxy, 1);
        }
        int fds[] = { op[0], op[1], ep[0], ep[1], ap[0], ap[1] };
        for (size_t i = 0; i < sizeof(fds) / sizeof(fds[0]); i++) {
            int fd = fds[i];
            if (fd < 0) continue;
            if (fd <= 2) continue;
            if (fd == 3 && with_ask) continue;
            close(fd);
        }
        execvp(argv[0], argv);
        _exit(127);
    }
    close(op[1]);
    close(ep[1]);
    if (with_ask) close(ap[0]);
    t->pid = pid;
    t->out_fd = op[0];
    t->err_fd = ep[0];
    t->ask_wr = with_ask ? ap[1] : -1;
    util_set_nonblock(t->out_fd);
    util_set_nonblock(t->err_fd);
    util_set_cloexec(t->out_fd);
    util_set_cloexec(t->err_fd);
    if (t->ask_wr >= 0) util_set_cloexec(t->ask_wr);
    return 0;
}

/* ---- child output parsing ------------------------------------------------ */

static void process_outbuf(daemon_t *d, task_t *t, int is_err) {
    sbuf *b = is_err ? &t->errbuf : &t->outbuf;
    if (!b->data) return;
    for (;;) {
        char *nl = memchr(b->data, '\n', b->len);
        if (!nl) {
            if (b->len > 65536) {
                char line[4096];
                size_t n = b->len < sizeof line - 1 ? b->len : sizeof line - 1;
                memcpy(line, b->data, n);
                line[n] = '\0';
                memmove(b->data, b->data + n, b->len - n);
                b->len -= n;
                b->data[b->len] = '\0';
                task_handle_line(d, t, is_err, line);
                continue;
            }
            break;
        }
        size_t n = (size_t)(nl - b->data);
        char line[4096];
        size_t copy = n < sizeof line - 1 ? n : sizeof line - 1;
        memcpy(line, b->data, copy);
        line[copy] = '\0';
        while (copy > 0 && line[copy - 1] == '\r') line[--copy] = '\0';
        size_t consumed = n + 1;
        memmove(b->data, b->data + consumed, b->len - consumed);
        b->len -= consumed;
        b->data[b->len] = '\0';
        task_handle_line(d, t, is_err, line);
    }
}

void task_read_fd(daemon_t *d, task_t *t, int is_err) {
    int *fdp = is_err ? &t->err_fd : &t->out_fd;
    if (*fdp < 0) return;
    char buf[4096];
    for (;;) {
        ssize_t n = read(*fdp, buf, sizeof buf);
        if (n > 0) {
            sbuf *b = is_err ? &t->errbuf : &t->outbuf;
            sb_putn(b, buf, (size_t)n);
            process_outbuf(d, t, is_err);
            continue;
        }
        if (n == 0) {
            sbuf *b = is_err ? &t->errbuf : &t->outbuf;
            if (b->data && b->len > 0) {
                char line[4096];
                size_t copy = b->len < sizeof line - 1 ? b->len : sizeof line - 1;
                memcpy(line, b->data, copy);
                line[copy] = '\0';
                while (copy > 0 && line[copy - 1] == '\r') line[--copy] = '\0';
                b->len = 0;
                b->data[0] = '\0';
                task_handle_line(d, t, is_err, line);
            }
            close(*fdp);
            *fdp = -1;
            break;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        close(*fdp);
        *fdp = -1;
        break;
    }
}

static void drain_fds(daemon_t *d, task_t *t) {
    for (int i = 0; i < 20; i++) {
        int before = t->out_fd | t->err_fd;
        if (t->out_fd >= 0) task_read_fd(d, t, 0);
        if (t->err_fd >= 0) task_read_fd(d, t, 1);
        if (t->out_fd < 0 && t->err_fd < 0) return;
        if ((t->out_fd | t->err_fd) == before) {
            struct timespec ts = { 0, 10 * 1000 * 1000 };
            nanosleep(&ts, NULL);
        }
    }
}

static void handle_proto_step(daemon_t *d, task_t *t, char *line, int allow_done_error) {
    if (!strncmp(line, "STEP ", 5)) {
        int idx = 0, total = 0, off = 0;
        if (sscanf(line + 5, "%d %d %n", &idx, &total, &off) >= 2) {
            const char *title = line + 5 + off;
            while (*title == ' ' || *title == '\t') title++;
            t->step = idx;
            t->step_total = total;
            snprintf(t->title, sizeof t->title, "%s", title);
            snprintf(t->state, sizeof t->state, "running");
            task_emit_step(d, t);
            daemon_write_state(d);
        }
        return;
    }
    if (!strncmp(line, "PROGRESS ", 9)) {
        int p = atoi(line + 9);
        if (p < 0) p = 0;
        if (p > 100) p = 100;
        t->percent = p;
        snprintf(t->state, sizeof t->state, "running");
        task_emit_progress(d, t);
        daemon_write_state(d);
        return;
    }
    if (!strncmp(line, "LOG ", 4)) {
        char *text = line + 4;
        const char *lvl = "info";
        if (!strncasecmp(text, "WARN", 4)) lvl = "warn";
        else if (!strncasecmp(text, "ERROR", 5) || !strncasecmp(text, "FAIL", 4)) lvl = "error";
        task_log(d, t, lvl, "%s", text);
        return;
    }
    if (!strncmp(line, "LOG\t", 4)) {
        task_log(d, t, "info", "%s", line + 4);
        return;
    }
    if (allow_done_error) {
        if (!strcmp(line, "DONE") || !strncmp(line, "DONE ", 5)) {
            t->done_seen = 1;
            return;
        }
        if (!strncmp(line, "ERROR ", 6) || !strcmp(line, "ERROR")) {
            const char *msg = strlen(line) > 6 ? line + 6 : "installer reported an error";
            t->error_seen = 1;
            if (!t->error_code[0]) snprintf(t->error_code, sizeof t->error_code, "install_failed");
            snprintf(t->error_msg, sizeof t->error_msg, "%s", msg);
            task_log(d, t, "error", "%s", msg);
            return;
        }
        if (!strncmp(line, "ASK ", 4)) {
            char *cmd = line + 4;
            while (*cmd == ' ' || *cmd == '\t') cmd++;
            if (!strcmp(cmd, "clock")) {
                task_handle_ask_clock(d, t);
            } else if (!strncmp(cmd, "packages", 8) && (cmd[8] == '\0' || cmd[8] == ' ' || cmd[8] == '\t')) {
                char *list = cmd + 8;
                while (*list == ' ' || *list == '\t') list++;
                task_handle_ask_packages(d, t, list);
            } else {
                task_log(d, t, "warn", "installer sent unknown request: %s", cmd);
                task_write_reply(t, 0, NULL);
            }
            return;
        }
    }
    /* Non-protocol line: keep it visible in the task log. */
    if (*line) snprintf(t->last_out, sizeof t->last_out, "%s", line);
    if (!strcmp(line, "DONE") || !strncmp(line, "ERROR ", 6)) {
        task_log(d, t, !strncmp(line, "ERROR", 5) ? "error" : "info", "%s", line);
    } else {
        task_log(d, t, "info", "%s", line);
    }
}

void task_handle_line(daemon_t *d, task_t *t, int is_err, char *line) {
    if (!t || !line) return;
    if (is_err) {
        if (*line) snprintf(t->last_err, sizeof t->last_err, "%s", line);
        task_log(d, t, "warn", "%s", line);
        return;
    }
    int install = !strcmp(t->kind, "install");
    handle_proto_step(d, t, line, install);
}

void task_poll(daemon_t *d) {
    task_t *t = &d->task;
    if (!t->present || !t->active) return;
    if (t->pid <= 0) return;
    long long now = util_now_ms();
    if (t->cancel_requested && t->cancel_deadline_ms > 0 && now >= t->cancel_deadline_ms) {
        kill(-t->pid, SIGKILL);
        kill(t->pid, SIGKILL);
        t->cancel_deadline_ms = now + 5000;
    }
    int status = 0;
    pid_t w = waitpid(t->pid, &status, WNOHANG);
    if (w == 0) return;
    if (w < 0 && errno != ECHILD) return;
    int code = 1;
    if (w == t->pid) {
        if (WIFEXITED(status)) code = WEXITSTATUS(status);
        else if (WIFSIGNALED(status)) code = 128 + WTERMSIG(status);
    }
    drain_fds(d, t);
    if (t->ask_wr >= 0) { close(t->ask_wr); t->ask_wr = -1; }
    t->pid = 0;
    t->exited = 1;
    task_finish(d, t, code);
}

void task_cancel_active(daemon_t *d, int *too_late) {
    if (too_late) *too_late = 0;
    task_t *t = &d->task;
    if (!t->present || !t->active) return;
    if (!strcmp(t->kind, "install") && t->step >= 3) {
        if (too_late) *too_late = 1;
        return;
    }
    if (t->cancel_requested) return;
    t->cancel_requested = 1;
    task_log(d, t, "warn", "Cancellation requested.");
    if (t->pid > 0) {
        pending_cancel_task(d, t->id, "cancelled", "task cancelled");
        kill(-t->pid, SIGTERM);
        kill(t->pid, SIGTERM);
        t->cancel_deadline_ms = util_now_ms() + 2000;
    } else {
        pending_cancel_task(d, t->id, "cancelled", "task cancelled");
        task_finish(d, t, 0);
    }
}

void task_logs_json(daemon_t *d, const char *task_id, long long since_seq, sbuf *b, long long *next_seq) {
    sb_putc(b, '{');
    sb_json_key(b, "lines");
    sb_putc(b, '[');
    int first = 1;
    if (d->logs) {
        for (size_t i = 0; i < d->log_count; i++) {
            size_t idx = (d->log_head + i) % PRPD_LOG_RING;
            log_line_t *l = &d->logs[idx];
            if (task_id && *task_id && strcmp(l->task_id, task_id) != 0) continue;
            if (since_seq > 0 && l->seq <= since_seq) continue;
            if (!first) sb_putc(b, ',');
            first = 0;
            sb_putc(b, '{');
            sb_json_key(b, "seq"); sb_printf(b, "%lld", l->seq); sb_putc(b, ',');
            sb_json_key(b, "ts"); sb_printf(b, "%lld", l->ts); sb_putc(b, ',');
            sb_json_key(b, "level"); sb_json_str(b, l->level); sb_putc(b, ',');
            sb_json_key(b, "text"); sb_json_str(b, l->text);
            sb_putc(b, '}');
        }
    }
    sb_putc(b, ']');
    sb_putc(b, ',');
    sb_json_key(b, "nextSeq");
    sb_printf(b, "%lld", d->next_seq > 0 ? d->next_seq : 1);
    sb_putc(b, '}');
    if (next_seq) *next_seq = d->next_seq;
}

static int valid_flavor_name(const char *s) {
    if (!s || !*s || strlen(s) > 79) return 0;
    if (!strcmp(s, ".") || !strcmp(s, "..")) return 0;
    for (const char *p = s; *p; p++) {
        if (!(isalnum((unsigned char)*p) || *p == '.' || *p == '_' || *p == '-')) return 0;
    }
    return 1;
}

int task_start_flavor_task(daemon_t *d, const char *kind, const char *name, const char *new_default,
                           json_val *params, char *task_id_out, size_t task_id_cap,
                           char *err_code, size_t err_code_cap, char *err_msg, size_t err_msg_cap) {
    if (!valid_flavor_name(name)) {
        snprintf(err_code, err_code_cap, "bad_params");
        snprintf(err_msg, err_msg_cap, "invalid flavor name");
        return -1;
    }
    if (new_default && *new_default && !valid_flavor_name(new_default)) {
        snprintf(err_code, err_code_cap, "bad_params");
        snprintf(err_msg, err_msg_cap, "invalid newDefault flavor name");
        return -1;
    }
    if (d->task.present && d->task.active) {
        snprintf(err_code, err_code_cap, "busy");
        snprintf(err_msg, err_msg_cap, "another task is active");
        return -1;
    }
    if (!daemon_check_install_lock(d)) {
        snprintf(err_code, err_code_cap, "busy");
        snprintf(err_msg, err_msg_cap, "an installer is already running");
        return -1;
    }
    task_begin(d, kind, params, "running");
    task_t *t = &d->task;
    const char *bin = prpd_tool("PRPD_PRP_FLAVOR", "PRP_FLAVOR_BIN", "prp-flavor");
    const char *cmd = !strcmp(kind, "flavor.remove") ? "remove" : "add";
    char *argv[8];
    int argc = 0;
    argv[argc++] = (char *)bin;
    argv[argc++] = (char *)cmd;
    argv[argc++] = (char *)name;
    if (new_default && *new_default) {
        argv[argc++] = "--new-default";
        argv[argc++] = (char *)new_default;
    }
    argv[argc] = NULL;
    task_log(d, t, "info", "running %s %s", bin, cmd);
    if (task_spawn_process(d, t, argv, 0) != 0) {
        task_fail(d, t, "spawn_failed", "could not start prp-flavor");
        if (task_id_out) snprintf(task_id_out, task_id_cap, "%s", t->id);
        return 0;
    }
    if (task_id_out) snprintf(task_id_out, task_id_cap, "%s", t->id);
    daemon_write_state(d);
    return 0;
}
