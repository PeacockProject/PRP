/* prpd - PRP recovery on-device agent.
 *
 *   prpd --daemon [--state-dir DIR] [--socket PATH]
 *   prpd session [--state-dir DIR] [--socket PATH]
 *   prpd receive-packages <requestId>
 *   prpd --version
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "daemon.h"
#include "state.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static void usage(FILE *f) {
    fprintf(f,
        "usage: prpd --daemon [--state-dir DIR] [--socket PATH]\n"
        "       prpd session [--state-dir DIR] [--socket PATH]\n"
        "       prpd receive-packages <requestId>\n"
        "       prpd --version\n");
}

static int set_sockaddr(struct sockaddr_un *addr, const char *path) {
    memset(addr, 0, sizeof(*addr));
    addr->sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr->sun_path)) return -1;
    snprintf(addr->sun_path, sizeof(addr->sun_path), "%s", path);
    return 0;
}

/* ---- session stdio <-> unix socket bridge -------------------------------- */

static void sbuf_compact(sbuf *b, size_t *off) {
    if (*off >= b->len) {
        b->len = 0;
        *off = 0;
        if (b->data) b->data[0] = '\0';
    } else if (*off > 65536) {
        memmove(b->data, b->data + *off, b->len - *off);
        b->len -= *off;
        b->data[b->len] = '\0';
        *off = 0;
    }
}

static int session_write_fd(int fd, const char *data, size_t len, size_t *off) {
    while (*off < len) {
        ssize_t n = write(fd, data + *off, len - *off);
        if (n > 0) {
            *off += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
        return -1;
    }
    return 1;
}

static int run_session_cli(const char *sock_path) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        perror("prpd: socket");
        return 1;
    }
    struct sockaddr_un addr;
    if (set_sockaddr(&addr, sock_path) != 0) {
        fprintf(stderr, "prpd: socket path too long\n");
        close(fd);
        return 1;
    }
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        fprintf(stderr, "prpd: cannot connect to daemon at %s: %s\n", sock_path, strerror(errno));
        close(fd);
        return 1;
    }
    util_set_nonblock(fd);
    util_set_nonblock(STDIN_FILENO);
    util_set_nonblock(STDOUT_FILENO);
    signal(SIGPIPE, SIG_IGN);

    sbuf to_sock, to_out;
    sb_init(&to_sock);
    sb_init(&to_out);
    size_t sock_off = 0, out_off = 0;
    int stdin_open = 1, sock_open = 1, half_closed = 0;
    int exit_code = 0;

    for (;;) {
        if (out_off < to_out.len) {
            if (session_write_fd(STDOUT_FILENO, to_out.data, to_out.len, &out_off) < 0) {
                exit_code = 1;
                break;
            }
            sbuf_compact(&to_out, &out_off);
        }
        if (!sock_open) break;

        if (sock_off < to_sock.len) {
            int w = session_write_fd(fd, to_sock.data, to_sock.len, &sock_off);
            sbuf_compact(&to_sock, &sock_off);
            if (w < 0) {
                sock_open = 0;
                break;
            }
        }
        if (!stdin_open && !half_closed && sock_off >= to_sock.len) {
            shutdown(fd, SHUT_WR);
            half_closed = 1;
        }

        struct pollfd pfds[3];
        int roles[3];
        int nf = 0;
        int have_out = out_off < to_out.len;
        int want_in = stdin_open && (to_sock.len - sock_off) < 1024 * 1024;
        if (want_in) {
            pfds[nf].fd = STDIN_FILENO;
            pfds[nf].events = POLLIN;
            pfds[nf].revents = 0;
            roles[nf] = 0;
            nf++;
        }
        pfds[nf].fd = fd;
        pfds[nf].events = POLLIN;
        if (sock_off < to_sock.len) pfds[nf].events |= POLLOUT;
        pfds[nf].revents = 0;
        roles[nf] = 1;
        nf++;
        if (have_out) {
            pfds[nf].fd = STDOUT_FILENO;
            pfds[nf].events = POLLOUT;
            pfds[nf].revents = 0;
            roles[nf] = 2;
            nf++;
        }
        int pr = poll(pfds, (nfds_t)nf, -1);
        if (pr < 0) {
            if (errno == EINTR) continue;
            exit_code = 1;
            break;
        }
        for (int i = 0; i < nf; i++) {
            short rev = pfds[i].revents;
            if (!rev) continue;
            if (roles[i] == 0) {
                char buf[8192];
                ssize_t n = read(STDIN_FILENO, buf, sizeof buf);
                if (n > 0) {
                    sb_putn(&to_sock, buf, (size_t)n);
                } else if (n == 0) {
                    stdin_open = 0;
                } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                    stdin_open = 0;
                }
            } else if (roles[i] == 1) {
                if (rev & POLLOUT) {
                    int w = session_write_fd(fd, to_sock.data, to_sock.len, &sock_off);
                    sbuf_compact(&to_sock, &sock_off);
                    if (w < 0) sock_open = 0;
                }
                if (sock_open && (rev & (POLLIN | POLLHUP | POLLERR))) {
                    char buf[16384];
                    for (;;) {
                        ssize_t n = read(fd, buf, sizeof buf);
                        if (n > 0) {
                            sb_putn(&to_out, buf, (size_t)n);
                            if (to_out.len - out_off > 4 * 1024 * 1024) break;
                            continue;
                        }
                        if (n == 0) sock_open = 0;
                        else if (errno == EINTR) continue;
                        else if (errno != EAGAIN && errno != EWOULDBLOCK) sock_open = 0;
                        break;
                    }
                }
            }
        }
    }

    /* Flush any remaining daemon output before exiting. */
    if (exit_code == 0 && out_off < to_out.len) {
        while (out_off < to_out.len) {
            ssize_t n = write(STDOUT_FILENO, to_out.data + out_off, to_out.len - out_off);
            if (n > 0) out_off += (size_t)n;
            else if (n < 0 && errno == EINTR) continue;
            else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                struct pollfd pfd = { STDOUT_FILENO, POLLOUT, 0 };
                if (poll(&pfd, 1, 1000) <= 0) { exit_code = 1; break; }
            } else {
                exit_code = 1;
                break;
            }
        }
    }
    close(fd);
    sb_free(&to_sock);
    sb_free(&to_out);
    return exit_code;
}

/* ---- receive-packages (SSH exec side) ------------------------------------ */

static int valid_request_id(const char *id) {
    if (!id || !*id || strlen(id) > 96) return 0;
    if (!strcmp(id, ".") || !strcmp(id, "..")) return 0;
    for (const char *p = id; *p; p++) {
        if (!(isalnum((unsigned char)*p) || *p == '.' || *p == '_' || *p == '-')) return 0;
    }
    return 1;
}

static int run_receive_packages(const char *req_id) {
    if (!valid_request_id(req_id)) {
        fprintf(stderr, "prpd: invalid request id\n");
        return 2;
    }
    const char *pkg_dir = getenv("PRPD_PKG_DIR");
    if (!pkg_dir || !*pkg_dir) pkg_dir = "/tmp/prpd/pkgs";
    if (util_mkdir_p(pkg_dir) != 0) {
        fprintf(stderr, "prpd: cannot create %s: %s\n", pkg_dir, strerror(errno));
        return 1;
    }
    char dest[900], tmp[900];
    snprintf(dest, sizeof dest, "%s/%s", pkg_dir, req_id);
    snprintf(tmp, sizeof tmp, "%s/.tmp-%s-%ld", pkg_dir, req_id, (long)getpid());
    util_remove_tree(tmp);
    if (util_mkdir_p(tmp) != 0) {
        fprintf(stderr, "prpd: cannot create temporary directory\n");
        return 1;
    }
    const char *tar = prpd_tool("PRPD_TAR_BIN", "TAR_BIN", "tar");
    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "prpd: fork: %s\n", strerror(errno));
        util_remove_tree(tmp);
        return 1;
    }
    if (pid == 0) {
        char *argv[] = { (char *)tar, "-xf", "-", "-C", tmp, NULL };
        execvp(tar, argv);
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) { status = 1 << 8; break; }
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "prpd: package archive extraction failed\n");
        util_remove_tree(tmp);
        return 1;
    }
    util_remove_tree(dest);
    if (rename(tmp, dest) != 0) {
        fprintf(stderr, "prpd: cannot move package directory into place: %s\n", strerror(errno));
        util_remove_tree(tmp);
        return 1;
    }
    printf("%s\n", dest);
    fflush(stdout);
    return 0;
}

/* ---- daemon loop helpers ------------------------------------------------- */

static void conn_close_or_disconnect(daemon_t *d, session_t *s, const char *reason) {
    if (!s || s->fd < 0) return;
    if (s->active) session_disconnect(d, s, reason);
    else session_close_conn(d, s, reason);
}

static void conn_flush(daemon_t *d, session_t *s) {
    if (!s || s->fd < 0) return;
    if (s->out.len > 16 * 1024 * 1024) {
        conn_close_or_disconnect(d, s, "output queue overflow");
        return;
    }
    while (s->out_off < s->out.len) {
        ssize_t n = write(s->fd, s->out.data + s->out_off, s->out.len - s->out_off);
        if (n > 0) {
            s->out_off += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        conn_close_or_disconnect(d, s, "write failed");
        return;
    }
    if (s->out_off >= s->out.len) {
        s->out_off = 0;
        s->out.len = 0;
        if (s->out.data) s->out.data[0] = '\0';
        if (s->close_after_flush) conn_close_or_disconnect(d, s, "closing");
    }
}

static void process_conn_lines(daemon_t *d, session_t *s) {
    for (;;) {
        if (s->fd < 0) return;
        if (!s->in.data || s->in.len == 0) return;
        char *nl = memchr(s->in.data, '\n', s->in.len);
        if (!nl) {
            if (s->in.len > 512 * 1024) {
                session_respond_error(s, "", "bad_json", "request line too long");
                s->close_after_flush = 1;
                s->in.len = 0;
                if (s->in.data) s->in.data[0] = '\0';
            }
            return;
        }
        size_t n = (size_t)(nl - s->in.data);
        char *line = malloc(n + 1);
        if (!line) return;
        memcpy(line, s->in.data, n);
        line[n] = '\0';
        while (n > 0 && line[n - 1] == '\r') line[--n] = '\0';
        size_t consumed = (size_t)(nl - s->in.data) + 1;
        memmove(s->in.data, s->in.data + consumed, s->in.len - consumed);
        s->in.len -= consumed;
        s->in.data[s->in.len] = '\0';
        session_handle_line(d, s, line);
        free(line);
    }
}

static void conn_read(daemon_t *d, session_t *s) {
    if (!s || s->fd < 0) return;
    char buf[8192];
    for (;;) {
        ssize_t n = read(s->fd, buf, sizeof buf);
        if (n > 0) {
            sb_putn(&s->in, buf, (size_t)n);
            process_conn_lines(d, s);
            if (s->fd < 0 || s->close_after_flush) return;
            continue;
        }
        if (n == 0) {
            conn_close_or_disconnect(d, s, "client disconnected");
            return;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return;
        conn_close_or_disconnect(d, s, "read failed");
        return;
    }
}

static void daemon_accept(daemon_t *d) {
    for (;;) {
        int cfd = accept4(d->listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        int slot = -1;
        for (int i = 0; i < PRPD_MAX_CONNS; i++) {
            if (d->conns[i].fd < 0) { slot = i; break; }
        }
        if (slot < 0) {
            const char *busy = "{\"type\":\"res\",\"id\":\"\",\"ok\":false,\"error\":{\"code\":\"busy\",\"message\":\"too many connections\"}}\n";
            (void)util_write_all(cfd, busy, strlen(busy));
            close(cfd);
            continue;
        }
        session_t *s = &d->conns[slot];
        memset(s, 0, sizeof(*s));
        sb_init(&s->in);
        sb_init(&s->out);
        s->fd = cfd;
        s->last_hb_ms = util_now_ms();
    }
}

static int run_daemon(daemon_t *d) {
    d->listen_fd = -1;
    d->task_lock_fd = -1;
    d->task.out_fd = d->task.err_fd = d->task.ask_wr = d->task.log_fd = -1;
    d->task.pre.ntp = -1;
    for (int i = 0; i < PRPD_MAX_CONNS; i++) d->conns[i].fd = -1;
    for (int i = 0; i < PRPD_MAX_TERMINALS; i++) {
        d->terminals[i].pty.master = -1;
        d->terminals[i].pty.pid = -1;
    }

    if (state_prepare_dir(d->state_dir) != 0) {
        fprintf(stderr, "prpd: cannot create state dir %s: %s\n", d->state_dir, strerror(errno));
        return 1;
    }
    daemon_load_device_info(d);
    task_init_logs(d);

    struct sockaddr_un addr;
    if (set_sockaddr(&addr, d->sock_path) != 0) {
        fprintf(stderr, "prpd: socket path too long\n");
        return 1;
    }
    int probe = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (probe >= 0) {
        if (connect(probe, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
            close(probe);
            fprintf(stderr, "prpd: another daemon is already listening on %s\n", d->sock_path);
            return 1;
        }
        close(probe);
    }
    unlink(d->sock_path);

    int lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (lfd < 0) {
        perror("prpd: socket");
        return 1;
    }
    if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        fprintf(stderr, "prpd: bind %s: %s\n", d->sock_path, strerror(errno));
        close(lfd);
        return 1;
    }
    chmod(d->sock_path, 0660);
    if (listen(lfd, 8) != 0) {
        fprintf(stderr, "prpd: listen: %s\n", strerror(errno));
        close(lfd);
        unlink(d->sock_path);
        return 1;
    }
    d->listen_fd = lfd;

    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    unlink(d->marker_path);
    daemon_write_state(d);

    while (!g_stop) {
        struct pollfd pfds[PRPD_MAX_CONNS + 4];
        int kind[PRPD_MAX_CONNS + 4];
        int idx[PRPD_MAX_CONNS + 4];
        int nf = 0;
        pfds[nf].fd = d->listen_fd;
        pfds[nf].events = POLLIN;
        pfds[nf].revents = 0;
        kind[nf] = 0; idx[nf] = -1; nf++;
        for (int i = 0; i < PRPD_MAX_CONNS; i++) {
            session_t *s = &d->conns[i];
            if (s->fd < 0) continue;
            pfds[nf].fd = s->fd;
            pfds[nf].events = POLLIN;
            if (s->out_off < s->out.len) pfds[nf].events |= POLLOUT;
            pfds[nf].revents = 0;
            kind[nf] = 1; idx[nf] = i; nf++;
        }
        if (d->task.active && d->task.out_fd >= 0) {
            pfds[nf].fd = d->task.out_fd;
            pfds[nf].events = POLLIN;
            pfds[nf].revents = 0;
            kind[nf] = 2; idx[nf] = 0; nf++;
        }
        if (d->task.active && d->task.err_fd >= 0) {
            pfds[nf].fd = d->task.err_fd;
            pfds[nf].events = POLLIN;
            pfds[nf].revents = 0;
            kind[nf] = 3; idx[nf] = 0; nf++;
        }
        int pr = poll(pfds, (nfds_t)nf, 25);
        if (pr < 0 && errno != EINTR) break;
        if (pr > 0) {
            for (int p = 0; p < nf; p++) {
                short rev = pfds[p].revents;
                if (!rev) continue;
                if (kind[p] == 0) {
                    daemon_accept(d);
                } else if (kind[p] == 1) {
                    session_t *s = &d->conns[idx[p]];
                    if (s->fd < 0) continue;
                    if (rev & POLLIN) conn_read(d, s);
                    if (s->fd >= 0 && (rev & POLLOUT)) conn_flush(d, s);
                    if (s->fd >= 0 && (rev & (POLLERR | POLLNVAL)))
                        conn_close_or_disconnect(d, s, "socket error");
                    else if (s->fd >= 0 && (rev & POLLHUP) && !(rev & POLLIN))
                        conn_close_or_disconnect(d, s, "hangup");
                } else if (kind[p] == 2) {
                    if (d->task.active && d->task.out_fd == pfds[p].fd)
                        task_read_fd(d, &d->task, 0);
                } else if (kind[p] == 3) {
                    if (d->task.active && d->task.err_fd == pfds[p].fd)
                        task_read_fd(d, &d->task, 1);
                }
            }
        }
        task_poll(d);
        terminals_poll(d);
        pending_check_timeouts(d);

        long long now = util_now_ms();
        for (int i = 0; i < PRPD_MAX_CONNS; i++) {
            session_t *s = &d->conns[i];
            if (s->fd < 0) continue;
            if (s->active && now - s->last_hb_ms > prpd_lease_timeout_ms()) {
                session_disconnect(d, s, "heartbeat timeout");
            } else if (!s->hello_done && now - s->last_hb_ms > 30000) {
                session_close_conn(d, s, "hello timeout");
            }
        }
        for (int i = 0; i < PRPD_MAX_CONNS; i++) {
            session_t *s = &d->conns[i];
            if (s->fd >= 0) conn_flush(d, s);
        }
    }

    /* Clean shutdown. */
    for (int i = 0; i < PRPD_MAX_CONNS; i++) {
        session_t *s = &d->conns[i];
        if (s->fd >= 0) {
            s->active = 0;
            session_close_conn(d, s, "shutdown");
        }
    }
    terminals_close_all(d, NULL);
    if (d->task.active) {
        if (d->task.pid > 0) {
            kill(-d->task.pid, SIGKILL);
            kill(d->task.pid, SIGKILL);
            int st;
            waitpid(d->task.pid, &st, 0);
            d->task.pid = 0;
        }
        task_close_child_fds(&d->task);
        d->task.active = 0;
        snprintf(d->task.state, sizeof d->task.state, "error");
        snprintf(d->task.error_code, sizeof d->task.error_code, "daemon_stopped");
        snprintf(d->task.error_msg, sizeof d->task.error_msg, "prpd stopped");
        d->task.finished_at = util_now_epoch();
        if (d->task.log_fd >= 0) { close(d->task.log_fd); d->task.log_fd = -1; }
    }
    daemon_release_task_lock(d);
    unlink(d->marker_path);
    daemon_write_state(d);
    if (d->listen_fd >= 0) close(d->listen_fd);
    unlink(d->sock_path);
    task_free_globals(d);
    return 0;
}

int main(int argc, char **argv) {
    const char *state_dir = NULL;
    const char *sock_arg = NULL;
    const char *cmd = NULL;
    const char *pkg_req = NULL;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--version") || !strcmp(argv[i], "-V")) {
            printf("prpd 0.1.0 (proto %d)\n", PRPD_PROTO);
            return 0;
        } else if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            usage(stdout);
            return 0;
        } else if (!strcmp(argv[i], "--daemon")) {
            cmd = "daemon";
        } else if (!strcmp(argv[i], "session") || !strcmp(argv[i], "--session")) {
            cmd = "session";
        } else if (!strcmp(argv[i], "receive-packages")) {
            cmd = "receive-packages";
        } else if (!strcmp(argv[i], "--state-dir") && i + 1 < argc) {
            state_dir = argv[++i];
        } else if (!strncmp(argv[i], "--state-dir=", 12)) {
            state_dir = argv[i] + 12;
        } else if (!strcmp(argv[i], "--socket") && i + 1 < argc) {
            sock_arg = argv[++i];
        } else if (!strncmp(argv[i], "--socket=", 9)) {
            sock_arg = argv[i] + 9;
        } else if (!cmd && argv[i][0] != '-') {
            cmd = argv[i];
        } else if (cmd && !strcmp(cmd, "receive-packages") && !pkg_req) {
            pkg_req = argv[i];
        } else {
            fprintf(stderr, "prpd: unknown argument '%s'\n", argv[i]);
            usage(stderr);
            return 2;
        }
    }
    if (!state_dir || !*state_dir) state_dir = state_default_dir();
    if (!sock_arg || !*sock_arg) {
        const char *e = getenv("PRPD_SOCKET");
        sock_arg = (e && *e) ? e : NULL;
    }

    char sock_path[600];
    if (sock_arg) snprintf(sock_path, sizeof sock_path, "%s", sock_arg);
    else snprintf(sock_path, sizeof sock_path, "%s/prpd.sock", state_dir);

    if (!cmd || !strcmp(cmd, "session")) {
        return run_session_cli(sock_path);
    }
    if (!strcmp(cmd, "receive-packages")) {
        if (!pkg_req) {
            fprintf(stderr, "prpd: receive-packages needs a request id\n");
            return 2;
        }
        return run_receive_packages(pkg_req);
    }
    if (!strcmp(cmd, "daemon")) {
        daemon_t d;
        memset(&d, 0, sizeof d);
        d.state_dir = state_dir;
        snprintf(d.sock_path, sizeof d.sock_path, "%s", sock_path);
        snprintf(d.state_path, sizeof d.state_path, "%s/state", state_dir);
        snprintf(d.marker_path, sizeof d.marker_path, "%s/desktop", state_dir);
        snprintf(d.task_lock_path, sizeof d.task_lock_path, "%s/task.lock", state_dir);
        const char *il = getenv("PRPD_INSTALL_LOCK");
        if (!il || !*il) il = "/run/prp-install.lock";
        snprintf(d.install_lock_path, sizeof d.install_lock_path, "%s", il);
        const char *pd = getenv("PRPD_PKG_DIR");
        if (!pd || !*pd) pd = "/tmp/prpd/pkgs";
        snprintf(d.pkg_dir, sizeof d.pkg_dir, "%s", pd);
        return run_daemon(&d);
    }
    fprintf(stderr, "prpd: unknown command '%s'\n", cmd);
    usage(stderr);
    return 2;
}
