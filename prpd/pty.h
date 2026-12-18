#ifndef PRPD_PTY_H
#define PRPD_PTY_H

#include <sys/types.h>

typedef struct {
    int master;
    pid_t pid;
    int cols;
    int rows;
} prpd_pty;

/* Spawn a PTY-backed shell. The master fd is set non-blocking + CLOEXEC.
 * Returns 0 on success, -1 on failure. */
int prpd_pty_spawn(prpd_pty *p, int cols, int rows, const char *shell_path);
void prpd_pty_resize(prpd_pty *p, int cols, int rows);
void prpd_pty_close(prpd_pty *p);

#endif
