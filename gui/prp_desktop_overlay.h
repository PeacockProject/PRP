#ifndef PRP_DESKTOP_OVERLAY_H
#define PRP_DESKTOP_OVERLAY_H

// Full-screen "Desktop connected" / "Installation running" overlay driven by
// the state files prpd writes under /run/prpd (override: PRP_STATE_DIR env or
// cfg.state_dir). Blocks all touch input while a desktop session owns the
// device, and keeps showing install progress if the desktop disconnects while
// a task is still running.

#include <stdbool.h>
#include "lvgl/lvgl.h"

typedef struct {
    int screen_w;
    int screen_h;
    int scale_pct;
    const char *device_name;       // fallback if state JSON has no deviceName
    const char *state_dir;         // optional; NULL -> $PRP_STATE_DIR -> /run/prpd
    const char *const *logo_paths; // optional NULL-terminated PNG paths (copied)
} prp_desktop_overlay_cfg_t;

// Initialize state polling (250ms lv_timer) and evaluate the state once.
void prp_desktop_overlay_init(const prp_desktop_overlay_cfg_t *cfg);

// True when the overlay is currently covering the screen.
bool prp_desktop_overlay_active(void);

// True when the desktop owns the device (fresh lease marker) or prpd holds
// task.lock; the on-device wizard must refuse to start / advance.
bool prp_desktop_overlay_wizard_blocked(void);

// Force a poll now (the internal timer also calls this).
void prp_desktop_overlay_poll(void);

// Tear down the overlay and timer.
void prp_desktop_overlay_shutdown(void);

#endif // PRP_DESKTOP_OVERLAY_H
