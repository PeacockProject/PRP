#ifndef PRP_DESKTOP_STATE_H
#define PRP_DESKTOP_STATE_H

// Pure-C reader/parser for the state files prpd publishes under /run/prpd
// (state JSON + desktop lease marker + task.lock). No LVGL dependency so the
// host regression tests can compile this file directly.

#include <stdbool.h>
#include <stddef.h>

typedef struct {
    bool desktop_connected;   // desktop marker present and fresh
    bool task_active;         // state JSON has a non-null activeTask
    char task_id[48];
    char task_kind[48];
    char task_state[24];
    char task_title[256];
    int task_step;
    int task_step_total;
    int task_percent;
    char device_name[128];
    char codename[128];
    char session_id[64];
} prp_desktop_snapshot_t;

// State directory resolution: explicit override if non-empty, else
// $PRP_STATE_DIR, else /run/prpd.
const char *prp_desktop_state_dir(const char *override_dir);

// Parse the state JSON payload. Exposed for tests. out is zeroed first.
void prp_desktop_parse_state_json(const char *json, prp_desktop_snapshot_t *out);

// Read <dir>/state plus <dir>/desktop (fresh within max_age_sec) into out.
// Returns 1 when the desktop lease marker is present and fresh, else 0.
int prp_desktop_read_state(const char *dir, prp_desktop_snapshot_t *out);

// True when <dir>/task.lock is currently flock()ed by someone (prpd holds it
// while a task is running). Non-destructive probe.
bool prp_desktop_task_lock_held(const char *dir);

#endif // PRP_DESKTOP_STATE_H
