#ifndef PRPD_STATE_H
#define PRPD_STATE_H

#include <stddef.h>

/* State directory + small file helpers shared by the daemon and the CLI. */

const char *state_default_dir(void);
int state_prepare_dir(const char *dir);
int state_write_atomic(const char *path, const char *data, size_t len);
int state_write_text(const char *path, const char *text);
char *state_read_file(const char *path, size_t *len_out);

/* Parse a simple KEY=VALUE / KEY="VALUE" line file (device.conf style). */
int state_conf_get(const char *path, const char *key, char *out, size_t cap);

/* Acquire a non-blocking exclusive flock. Returns fd >= 0 on success, -1 if
 * held or unavailable. */
int state_try_lock(const char *path);
void state_unlock(int fd);

#endif
