/* PTY terminal slots multiplexed over protocol events. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "daemon.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

terminal_t *terminal_find(daemon_t *d, const char *id) {
    if (!d || !id || !*id) return NULL;
    for (int i = 0; i < PRPD_MAX_TERMINALS; i++) {
        if (d->terminals[i].used && !strcmp(d->terminals[i].id, id))
            return &d->terminals[i];
    }
    return NULL;
}

void terminals_close_all(daemon_t *d, session_t *s) {
    (void)s;
    for (int i = 0; i < PRPD_MAX_TERMINALS; i++) {
        terminal_t *t = &d->terminals[i];
        if (!t->used) continue;
        if (t->pty.master >= 0) {
            close(t->pty.master);
            t->pty.master = -1;
        }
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
    }
}

static void emit_terminal_exit(daemon_t *d, terminal_t *t, int code) {
    if (t->exit_emitted) return;
    t->exit_emitted = 1;
    char data[160];
    snprintf(data, sizeof data, "{\"terminalId\":\"%s\",\"code\":%d}", t->id, code);
    session_emit(d, "terminal.exit", data);
}

static void emit_terminal_data(daemon_t *d, terminal_t *t, const char *buf, size_t len) {
    size_t b64len = 0;
    char *b64 = util_base64_encode(buf, len, &b64len);
    if (!b64) return;
    sbuf data;
    sb_init(&data);
    sb_putc(&data, '{');
    sb_json_key(&data, "terminalId"); sb_json_str(&data, t->id); sb_putc(&data, ',');
    sb_json_key(&data, "dataBase64"); sb_json_str(&data, b64);
    sb_putc(&data, '}');
    session_emit_sbuf(d, "terminal.data", &data);
    sb_free(&data);
    free(b64);
}

void terminals_poll(daemon_t *d) {
    for (int i = 0; i < PRPD_MAX_TERMINALS; i++) {
        terminal_t *t = &d->terminals[i];
        if (!t->used) continue;

        int status = 0;
        if (t->pty.pid > 0) {
            pid_t w = waitpid(t->pty.pid, &status, WNOHANG);
            if (w == t->pty.pid) {
                int code = 0;
                if (WIFEXITED(status)) code = WEXITSTATUS(status);
                else if (WIFSIGNALED(status)) code = 128 + WTERMSIG(status);
                t->pty.pid = -1;
                t->exit_code = code;
                if (t->pty.master >= 0) {
                    /* Drain any final output before closing. */
                    char buf[2048];
                    for (;;) {
                        ssize_t n = read(t->pty.master, buf, sizeof buf);
                        if (n > 0) emit_terminal_data(d, t, buf, (size_t)n);
                        else break;
                    }
                    close(t->pty.master);
                    t->pty.master = -1;
                }
                emit_terminal_exit(d, t, code);
                memset(t, 0, sizeof(*t));
                t->pty.master = -1;
                t->pty.pid = -1;
                continue;
            }
        }

        if (t->pty.master < 0) continue;
        char buf[2048];
        for (int chunks = 0; chunks < 16; chunks++) {
            ssize_t n = read(t->pty.master, buf, sizeof buf);
            if (n > 0) {
                emit_terminal_data(d, t, buf, (size_t)n);
                continue;
            }
            if (n == 0) {
                /* EOF: slave closed; child exit will be reaped next tick or now. */
                if (t->pty.pid > 0) {
                    int st = 0;
                    pid_t w = waitpid(t->pty.pid, &st, WNOHANG);
                    int code = 0;
                    if (w == t->pty.pid) {
                        if (WIFEXITED(st)) code = WEXITSTATUS(st);
                        else if (WIFSIGNALED(st)) code = 128 + WTERMSIG(st);
                        t->pty.pid = -1;
                    }
                    close(t->pty.master);
                    t->pty.master = -1;
                    emit_terminal_exit(d, t, code);
                    memset(t, 0, sizeof(*t));
                    t->pty.master = -1;
                    t->pty.pid = -1;
                }
                break;
            }
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            /* EIO on PTY master means the slave side closed. */
            if (t->pty.pid > 0) {
                int st = 0;
                pid_t w = waitpid(t->pty.pid, &st, WNOHANG);
                int code = 0;
                if (w == t->pty.pid) {
                    if (WIFEXITED(st)) code = WEXITSTATUS(st);
                    else if (WIFSIGNALED(st)) code = 128 + WTERMSIG(st);
                    t->pty.pid = -1;
                }
                close(t->pty.master);
                t->pty.master = -1;
                emit_terminal_exit(d, t, code);
                memset(t, 0, sizeof(*t));
                t->pty.master = -1;
                t->pty.pid = -1;
            }
            break;
        }
    }
}
