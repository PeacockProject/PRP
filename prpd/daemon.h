#ifndef PRPD_DAEMON_H
#define PRPD_DAEMON_H

#include <poll.h>
#include <stddef.h>
#include <sys/types.h>

#include "json.h"
#include "pty.h"
#include "util.h"

#define PRPD_PROTO 1
#define PRPD_MAX_CONNS 6
#define PRPD_MAX_TERMINALS 4
#define PRPD_LOG_RING 4000
#define PRPD_LOG_TEXT 600
#define PRPD_LEASE_TIMEOUT_MS 15000
#define PRPD_PROMPT_TIMEOUT_MS 300000
#define PRPD_PACKAGES_TIMEOUT_MS 900000

typedef struct daemon daemon_t;
typedef struct session session_t;
typedef struct pending pending_t;
typedef struct task task_t;

struct session {
    int fd;
    int hello_done;
    int active;
    int close_after_flush;
    char id[32];
    long long last_hb_ms;
    sbuf in;
    sbuf out;
    size_t out_off;
};

typedef struct {
    long long seq;
    long long ts;
    char level[8];
    char task_id[32];
    char text[PRPD_LOG_TEXT];
} log_line_t;

typedef struct {
    int used;
    char id[24];
    prpd_pty pty;
    int exit_code;
    int exit_emitted;
} terminal_t;

enum {
    PRE_NONE = 0,
    PRE_FLAVOR,
    PRE_DISK,
    PRE_NETWORK,
    PRE_WIFI,
    PRE_CLOCK,
    PRE_CLOCK_WARN,
    PRE_RUNNING
};

typedef struct {
    char flavor[80];
    char disk[192];
    int ntp;                /* -1 unspecified, 0 no, 1 yes */
    int pre_stage;
    int pre_clock_asked;
    int pre_clock_forced;
    int pre_wifi_attempted;
    int dry_run;
    char proxy[192];        /* loopback http:// proxy from desktop forwarding */
    char wifi_ssid[160];
    char wifi_psk[160];
    char wifi_country[8];
} preflight_t;

struct task {
    int present;            /* slot holds a task (may be completed) */
    int active;             /* preparing or running */
    char id[32];
    char kind[32];
    char state[24];         /* preparing | running | done | error | cancelled */
    int step;
    int step_total;
    int percent;
    char title[200];
    long long started_at;
    long long finished_at;
    char summary[300];
    char error_code[64];
    char error_msg[600];
    json_val *params;       /* owned copy of start params */
    preflight_t pre;

    /* child process */
    pid_t pid;
    int out_fd;
    int err_fd;
    int ask_wr;
    sbuf outbuf;
    sbuf errbuf;
    char last_err[400];
    char last_out[400];
    int done_seen;
    int error_seen;
    int cancel_requested;
    long long cancel_deadline_ms;
    int exited;
    int exit_code;
    int log_fd;
};

typedef void (*pending_cb)(daemon_t *d, pending_t *p, int ok, json_val *result,
                           const char *code, const char *msg);

struct pending {
    char id[16];
    char method[32];
    char task_id[32];
    long long deadline_ms;
    pending_cb cb;
    void *ctx;
    pending_t *next;
};

struct daemon {
    const char *state_dir;
    char sock_path[600];
    char state_path[600];
    char marker_path[600];
    char task_lock_path[600];
    char install_lock_path[600];
    char pkg_dir[512];

    char codename[96];
    char port[96];
    char device_name[160];
    char prp_version[64];
    char channel[64];
    char arch[32];
    char repo_url[512];

    int listen_fd;
    int task_lock_fd;

    session_t conns[PRPD_MAX_CONNS];
    task_t task;
    pending_t *pending;
    log_line_t *logs;
    size_t log_head;
    size_t log_count;
    terminal_t terminals[PRPD_MAX_TERMINALS];

    long long next_seq;
    unsigned long req_counter;
    unsigned long prompt_counter;
    unsigned long task_counter;
    unsigned long term_counter;
    unsigned long session_counter;
    unsigned long rand_state;
};

/* session.c */
session_t *daemon_active_session(daemon_t *d);
int session_send_raw(session_t *s, const char *data, size_t len);
int session_send_json(session_t *s, const sbuf *b);
void session_respond_raw(session_t *s, const char *id, const char *result_json);
void session_respond_sbuf(session_t *s, const char *id, sbuf *result);
void session_respond_error(session_t *s, const char *id, const char *code, const char *msg);
void session_emit(daemon_t *d, const char *event, const char *data_json);
void session_emit_sbuf(daemon_t *d, const char *event, sbuf *data);
void session_close_conn(daemon_t *d, session_t *s, const char *reason);
void session_disconnect(daemon_t *d, session_t *s, const char *reason);
void session_handle_line(daemon_t *d, session_t *s, const char *line);
void session_handle_hello(daemon_t *d, session_t *s, const char *id, json_val *params);
void session_dispatch_request(daemon_t *d, session_t *s, const char *id, const char *method, json_val *params);

/* pending daemon -> client requests */
pending_t *pending_request(daemon_t *d, const char *method, const char *params_json,
                           const char *task_id, long long timeout_ms,
                           pending_cb cb, void *ctx);
void pending_complete(daemon_t *d, pending_t *p, int ok, json_val *result,
                      const char *code, const char *msg);
void pending_cancel_task(daemon_t *d, const char *task_id, const char *code, const char *msg);
void pending_cancel_all(daemon_t *d, const char *code, const char *msg);
void pending_check_timeouts(daemon_t *d);

/* state_files.c */
void daemon_load_device_info(daemon_t *d);
void daemon_write_state(daemon_t *d);
void daemon_update_marker(daemon_t *d, int connected);
int daemon_check_install_lock(daemon_t *d);
int daemon_hold_task_lock(daemon_t *d);
void daemon_release_task_lock(daemon_t *d);
void task_snapshot_json(daemon_t *d, sbuf *b, task_t *t);
void snapshot_device_json(daemon_t *d, sbuf *b);
void snapshot_active_task_json(daemon_t *d, sbuf *b);
void snapshot_last_result_json(daemon_t *d, sbuf *b);

/* tasks.c */
void task_init_logs(daemon_t *d);
void task_free_globals(daemon_t *d);
void task_slot_clear(daemon_t *d);
void task_begin(daemon_t *d, const char *kind, json_val *params, const char *state);
void task_log(daemon_t *d, task_t *t, const char *level, const char *fmt, ...);
void task_emit_event(daemon_t *d, task_t *t, const char *event, const char *extra_fields);
void task_emit_started(daemon_t *d, task_t *t);
void task_emit_step(daemon_t *d, task_t *t);
void task_emit_progress(daemon_t *d, task_t *t);
void task_emit_done(daemon_t *d, task_t *t);
void task_emit_error(daemon_t *d, task_t *t);
void task_fail(daemon_t *d, task_t *t, const char *code, const char *msg);
void task_finish(daemon_t *d, task_t *t, int exit_code);
int task_expects_done(const task_t *t);
void task_poll(daemon_t *d);
void task_read_fd(daemon_t *d, task_t *t, int is_err);
void task_handle_line(daemon_t *d, task_t *t, int is_err, char *line);
void task_write_reply(task_t *t, int ok, const char *value);

/* preflight.c */
void task_start_install(daemon_t *d, task_t *t);
void preflight_run(daemon_t *d, task_t *t);
void preflight_prompt_result(daemon_t *d, task_t *t, int stage, int ok, json_val *result,
                             const char *code, const char *msg);
void preflight_clock_result(daemon_t *d, task_t *t, int ok, json_val *result,
                            const char *code, const char *msg);
void task_handle_ask_clock(daemon_t *d, task_t *t);
void task_handle_ask_packages(daemon_t *d, task_t *t, const char *list);
int task_start_flavor_task(daemon_t *d, const char *kind, const char *name, const char *new_default,
                           json_val *params, char *task_id_out, size_t task_id_cap,
                           char *err_code, size_t err_code_cap, char *err_msg, size_t err_msg_cap);
int task_spawn_process(daemon_t *d, task_t *t, char *const argv[], int with_ask);
void task_close_child_fds(task_t *t);
int apply_clock_epoch(long long epoch);
long long clock_floor_epoch(void);
void task_cancel_active(daemon_t *d, int *too_late);
void task_logs_json(daemon_t *d, const char *task_id, long long since_seq, sbuf *b, long long *next_seq);
void task_notify_state_changed(daemon_t *d, const char *what);

/* methods.c query helpers + dispatch */
typedef struct {
    char id[160];
    char label[200];
} prpd_target_t;

int query_targets(daemon_t *d, prpd_target_t *out, int max);
int query_network_status(daemon_t *d, char *ssid, size_t ssid_cap, char *ip, size_t ip_cap);
int query_network_connect(daemon_t *d, const char *ssid, const char *psk, const char *country,
                          char *errmsg, size_t errmsg_cap);
int query_scan_json(daemon_t *d, sbuf *arr, int *count);
int query_clock_status(daemon_t *d, sbuf *b);
int query_flavors_list_json(daemon_t *d, sbuf *b);
int query_ntp_sync(daemon_t *d, int ntp_override, char *out, size_t out_cap);
void methods_handle(daemon_t *d, session_t *s, const char *id, const char *method, json_val *params);
void methods_targets_list_json(daemon_t *d, sbuf *b);
void methods_flavors_list_json(daemon_t *d, sbuf *b);
void methods_network_status_json(daemon_t *d, sbuf *b);
void methods_clock_status_json(daemon_t *d, sbuf *b);
void methods_full_state_json(daemon_t *d, sbuf *b);
void methods_hello_result(daemon_t *d, session_t *s, sbuf *b);

/* terminals.c */
void terminals_close_all(daemon_t *d, session_t *s);
void terminals_poll(daemon_t *d);
terminal_t *terminal_find(daemon_t *d, const char *id);

#endif
