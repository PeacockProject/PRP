/* Small shared helpers for prpd. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "util.h"
#include "json.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

long long util_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

long long util_now_epoch(void) {
    return (long long)time(NULL);
}

int util_set_nonblock(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0) return -1;
    return fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

int util_set_cloexec(int fd) {
    int fl = fcntl(fd, F_GETFD, 0);
    if (fl < 0) return -1;
    return fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
}

int util_write_all(int fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        off += (size_t)n;
    }
    return 0;
}

int util_mkdir_p(const char *path) {
    if (!path || !*path) return -1;
    char tmp[1024];
    if (snprintf(tmp, sizeof tmp, "%s", path) >= (int)sizeof tmp) return -1;
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') tmp[--len] = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
        *p = '/';
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
    return 0;
}

int util_remove_tree(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return errno == ENOENT ? 0 : -1;
    if (!S_ISDIR(st.st_mode)) return unlink(path);
    DIR *d = opendir(path);
    if (!d) return -1;
    struct dirent *de;
    int rc = 0;
    while ((de = readdir(d)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char child[1024];
        if (snprintf(child, sizeof child, "%s/%s", path, de->d_name) >= (int)sizeof child) {
            rc = -1;
            continue;
        }
        if (util_remove_tree(child) != 0) rc = -1;
    }
    closedir(d);
    if (rmdir(path) != 0) rc = -1;
    return rc;
}

char *util_read_file(const char *path, size_t *len_out) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    sbuf b;
    sb_init(&b);
    char buf[4096];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof buf);
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            sb_free(&b);
            return NULL;
        }
        if (n == 0) break;
        sb_putn(&b, buf, (size_t)n);
        if (b.len > 4 * 1024 * 1024) {
            close(fd);
            sb_free(&b);
            return NULL;
        }
    }
    close(fd);
    if (!b.data) return strdup("");
    if (len_out) *len_out = b.len;
    return b.data;
}

static const char b64tab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

char *util_base64_encode(const void *data, size_t len, size_t *out_len) {
    const unsigned char *p = data;
    size_t n = ((len + 2) / 3) * 4;
    char *out = malloc(n + 1);
    if (!out) return NULL;
    size_t o = 0;
    for (size_t i = 0; i < len; i += 3) {
        unsigned v = (unsigned)p[i] << 16;
        if (i + 1 < len) v |= (unsigned)p[i + 1] << 8;
        if (i + 2 < len) v |= (unsigned)p[i + 2];
        out[o++] = b64tab[(v >> 18) & 63];
        out[o++] = b64tab[(v >> 12) & 63];
        out[o++] = (i + 1 < len) ? b64tab[(v >> 6) & 63] : '=';
        out[o++] = (i + 2 < len) ? b64tab[v & 63] : '=';
    }
    out[o] = '\0';
    if (out_len) *out_len = o;
    return out;
}

static int b64val(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

char *util_base64_decode(const char *s, size_t *out_len) {
    if (!s) return NULL;
    size_t slen = strlen(s);
    if (slen % 4 != 0) return NULL;
    size_t cap = (slen / 4) * 3;
    char *out = malloc(cap + 1);
    if (!out) return NULL;
    size_t o = 0;
    for (size_t i = 0; i < slen; i += 4) {
        int a = b64val((unsigned char)s[i]);
        int b = b64val((unsigned char)s[i + 1]);
        int c = s[i + 2] == '=' ? -2 : b64val((unsigned char)s[i + 2]);
        int d = s[i + 3] == '=' ? -2 : b64val((unsigned char)s[i + 3]);
        if (a < 0 || b < 0 || c == -1 || d == -1) {
            free(out);
            return NULL;
        }
        if (c == -2 && d != -2) {
            free(out);
            return NULL;
        }
        unsigned v = ((unsigned)a << 18) | ((unsigned)b << 12);
        if (c >= 0) v |= (unsigned)c << 6;
        if (d >= 0) v |= (unsigned)d;
        out[o++] = (char)((v >> 16) & 0xFF);
        if (c >= 0) out[o++] = (char)((v >> 8) & 0xFF);
        if (d >= 0) out[o++] = (char)(v & 0xFF);
    }
    out[o] = '\0';
    if (out_len) *out_len = o;
    return out;
}

static void append_limited(sbuf *b, const char *data, size_t n) {
    const size_t cap = 4 * 1024 * 1024;
    if (b->len >= cap) return;
    if (b->len + n > cap) n = cap - b->len;
    sb_putn(b, data, n);
}

int util_run_cmd(char *const argv[], long long timeout_ms, cmd_result_t *res) {
    memset(res, 0, sizeof(*res));
    res->exit_code = -1;
    if (!argv || !argv[0]) return -1;

    int op[2], ep[2];
    if (pipe(op) != 0) return -1;
    if (pipe(ep) != 0) {
        close(op[0]); close(op[1]);
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(op[0]); close(op[1]); close(ep[0]); close(ep[1]);
        return -1;
    }
    if (pid == 0) {
        dup2(op[1], STDOUT_FILENO);
        dup2(ep[1], STDERR_FILENO);
        close(op[0]); close(op[1]); close(ep[0]); close(ep[1]);
        execvp(argv[0], argv);
        _exit(127);
    }
    close(op[1]);
    close(ep[1]);
    util_set_nonblock(op[0]);
    util_set_nonblock(ep[0]);
    util_set_cloexec(op[0]);
    util_set_cloexec(ep[0]);
    sbuf out, err;
    sb_init(&out);
    sb_init(&err);
    int out_open = 1, err_open = 1;
    long long deadline = timeout_ms > 0 ? util_now_ms() + timeout_ms : 0;
    int status = 0, reaped = 0;
    int rc = 0;

    while (!reaped) {
        struct pollfd pfds[2];
        int nf = 0;
        if (out_open) {
            pfds[nf].fd = op[0]; pfds[nf].events = POLLIN; pfds[nf].revents = 0; nf++;
        }
        if (err_open) {
            pfds[nf].fd = ep[0]; pfds[nf].events = POLLIN; pfds[nf].revents = 0; nf++;
        }
        long long wait = 50;
        if (deadline) {
            long long left = deadline - util_now_ms();
            if (left <= 0) {
                kill(pid, SIGKILL);
                waitpid(pid, &status, 0);
                reaped = 1;
                res->timed_out = 1;
                res->exit_code = -2;
                rc = -2;
                break;
            }
            if (left < wait) wait = left;
        }
        if (nf > 0) {
            int pr = poll(pfds, (nfds_t)nf, (int)wait);
            if (pr > 0) {
                for (int i = 0; i < nf; i++) {
                    if (!(pfds[i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
                    int is_out = (out_open && pfds[i].fd == op[0]);
                    char buf[4096];
                    for (;;) {
                        ssize_t n = read(pfds[i].fd, buf, sizeof buf);
                        if (n > 0) {
                            append_limited(is_out ? &out : &err, buf, (size_t)n);
                            continue;
                        }
                        if (n == 0) {
                            if (is_out) out_open = 0; else err_open = 0;
                            break;
                        }
                        if (errno == EINTR) continue;
                        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                        if (is_out) out_open = 0; else err_open = 0;
                        break;
                    }
                }
            }
        } else {
            struct timespec ts = { 0, 25 * 1000 * 1000 };
            nanosleep(&ts, NULL);
        }
        if (!reaped) {
            pid_t w = waitpid(pid, &status, WNOHANG);
            if (w == pid) reaped = 1;
        }
    }

    if (out_open) close(op[0]);
    if (out_open == 0 && op[0] >= 0) close(op[0]);
    if (err_open) close(ep[0]);
    if (err_open == 0 && ep[0] >= 0) close(ep[0]);

    if (!res->timed_out && reaped) {
        if (WIFEXITED(status)) res->exit_code = WEXITSTATUS(status);
        else if (WIFSIGNALED(status)) res->exit_code = 128 + WTERMSIG(status);
        else res->exit_code = 1;
        rc = res->exit_code;
    }
    res->out = out.data ? out.data : strdup("");
    res->out_len = out.data ? out.len : 0;
    res->err = err.data ? err.data : strdup("");
    res->err_len = err.data ? err.len : 0;
    if (!out.data) sb_free(&out);
    if (!err.data) sb_free(&err);
    return rc;
}

void util_cmd_result_free(cmd_result_t *res) {
    if (!res) return;
    free(res->out);
    free(res->err);
    memset(res, 0, sizeof(*res));
}

void util_trim(char *s) {
    if (!s) return;
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '\t')) s[--n] = '\0';
    size_t start = 0;
    while (s[start] == ' ' || s[start] == '\t' || s[start] == '\r' || s[start] == '\n') start++;
    if (start > 0) memmove(s, s + start, strlen(s + start) + 1);
}

const char *util_basename(const char *path) {
    if (!path) return "";
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}

const char *prpd_tool(const char *env1, const char *env2, const char *def) {
    if (env1) {
        const char *v = getenv(env1);
        if (v && *v) return v;
    }
    if (env2) {
        const char *v = getenv(env2);
        if (v && *v) return v;
    }
    return def;
}

long long prpd_lease_timeout_ms(void) {
    const char *e = getenv("PRPD_LEASE_TIMEOUT_MS");
    if (e && *e) {
        long long v = strtoll(e, NULL, 10);
        if (v > 0) return v;
    }
    return 15000;
}
