#ifndef PRPD_UTIL_H
#define PRPD_UTIL_H

#include <stddef.h>

long long util_now_ms(void);
long long util_now_epoch(void);

int util_set_nonblock(int fd);
int util_set_cloexec(int fd);
int util_write_all(int fd, const char *buf, size_t len);
int util_mkdir_p(const char *path);
int util_remove_tree(const char *path);
char *util_read_file(const char *path, size_t *len_out);
char *util_base64_encode(const void *data, size_t len, size_t *out_len);
char *util_base64_decode(const char *s, size_t *len_out);

typedef struct {
    int exit_code;      /* -1 spawn error, -2 timeout, else wait status code */
    int timed_out;
    char *out;
    size_t out_len;
    char *err;
    size_t err_len;
} cmd_result_t;

int util_run_cmd(char *const argv[], long long timeout_ms, cmd_result_t *res);
void util_cmd_result_free(cmd_result_t *res);
void util_trim(char *s);
const char *util_basename(const char *path);
const char *prpd_tool(const char *env1, const char *env2, const char *def);
long long prpd_lease_timeout_ms(void);

#endif
