/* PTY spawn/resize/close for prpd terminal sessions. See pty.h. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "pty.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

extern char **environ;

int prpd_pty_spawn(prpd_pty *p, int cols, int rows, const char *shell_path) {
    memset(p, 0, sizeof(*p));
    p->master = -1;
    p->pid = -1;
    if (cols < 20 || cols > 500) cols = 80;
    if (rows < 5 || rows > 300) rows = 24;
    if (!shell_path || !*shell_path) shell_path = "/bin/sh";

    int master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (master < 0) return -1;
    if (grantpt(master) != 0 || unlockpt(master) != 0) {
        close(master);
        return -1;
    }
    char slave_name[128];
    if (ptsname_r(master, slave_name, sizeof slave_name) != 0) {
        close(master);
        return -1;
    }

    struct winsize ws;
    memset(&ws, 0, sizeof ws);
    ws.ws_col = (unsigned short)cols;
    ws.ws_row = (unsigned short)rows;
    (void)ioctl(master, TIOCSWINSZ, &ws);

    pid_t pid = fork();
    if (pid < 0) {
        close(master);
        return -1;
    }
    if (pid == 0) {
        (void)setsid();
        int slave = open(slave_name, O_RDWR | O_NOCTTY);
        if (slave < 0) _exit(127);
        (void)ioctl(slave, TIOCSCTTY, 0);
        (void)dup2(slave, STDIN_FILENO);
        (void)dup2(slave, STDOUT_FILENO);
        (void)dup2(slave, STDERR_FILENO);
        if (slave > STDERR_FILENO) close(slave);
        close(master);
        setenv("TERM", "xterm-256color", 1);
        setenv("HOME", "/root", 1);
        setenv("PATH", "/usr/bin:/bin:/usr/sbin:/sbin", 1);
        execl(shell_path, "-prp", (char *)NULL);
        execl("/bin/sh", "-prp", (char *)NULL);
        _exit(127);
    }

    int flags = fcntl(master, F_GETFL, 0);
    if (flags >= 0) (void)fcntl(master, F_SETFL, flags | O_NONBLOCK);
    (void)fcntl(master, F_SETFD, FD_CLOEXEC);
    p->master = master;
    p->pid = pid;
    p->cols = cols;
    p->rows = rows;
    return 0;
}

void prpd_pty_resize(prpd_pty *p, int cols, int rows) {
    if (!p || p->master < 0) return;
    if (cols < 20 || cols > 500) cols = 80;
    if (rows < 5 || rows > 300) rows = 24;
    struct winsize ws;
    memset(&ws, 0, sizeof ws);
    ws.ws_col = (unsigned short)cols;
    ws.ws_row = (unsigned short)rows;
    (void)ioctl(p->master, TIOCSWINSZ, &ws);
    p->cols = cols;
    p->rows = rows;
}

void prpd_pty_close(prpd_pty *p) {
    if (!p) return;
    if (p->master >= 0) close(p->master);
    p->master = -1;
    if (p->pid > 0) {
        int st;
        kill(p->pid, SIGHUP);
        kill(p->pid, SIGTERM);
        (void)waitpid(p->pid, &st, WNOHANG);
        p->pid = -1;
    }
}
