// Desktop-connected overlay for the PRP GUI (see prp_desktop_overlay.h).

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LV_CONF_INCLUDE_SIMPLE 1
#include "lvgl/lvgl.h"

#include "prp_desktop_overlay.h"
#include "prp_desktop_state.h"
#include "prp_logo.h"
#include "prp_theme.h"

LV_FONT_DECLARE(pk_serif_30);
LV_FONT_DECLARE(pk_serif_44);
LV_FONT_DECLARE(pk_mono_16);
LV_FONT_DECLARE(pk_mono_20);

enum { MODE_NONE = 0, MODE_DESKTOP, MODE_INSTALLING };

static struct {
    prp_desktop_overlay_cfg_t cfg;
    char state_dir[256];
    char device_name[128];
    lv_timer_t *timer;
    lv_obj_t *root;
    lv_obj_t *title, *subtitle, *device, *eyebrow;
    lv_obj_t *task_card, *task_title, *task_step, *task_percent, *bar;
    lv_img_dsc_t *logo;
    int mode;
    // Last rendered values so the timer only touches labels on change.
    char last_title[256];
    char last_step[64];
    char last_task_title[256];
    int last_percent;
    bool last_task_shown;
} D;

static void overlay_event_cb(lv_event_t *e) {
    // Absorb every pointer/gesture event; nothing underneath may react.
    lv_event_stop_bubbling(e);
}

static void style_plain(lv_obj_t *o) {
    lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(o, 0, 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
}

static lv_obj_t *make_label(lv_obj_t *parent, const lv_font_t *font, uint32_t color, const char *text) {
    lv_obj_t *l = lv_label_create(parent);
    lv_label_set_text(l, text ? text : "");
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    return l;
}

static int clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

static void overlay_destroy(void) {
    if(D.root) {
        lv_obj_del(D.root);
        D.root = NULL;
    }
    D.title = D.subtitle = D.device = D.eyebrow = NULL;
    D.task_card = D.task_title = D.task_step = D.task_percent = NULL;
    D.bar = NULL;
    D.mode = MODE_NONE;
    D.last_title[0] = '\0';
    D.last_step[0] = '\0';
    D.last_task_title[0] = '\0';
    D.last_percent = -1;
    D.last_task_shown = false;
}

static void overlay_create(int mode) {
    overlay_destroy();
    const int w = D.cfg.screen_w > 0 ? D.cfg.screen_w : (int)lv_display_get_horizontal_resolution(NULL);
    const int h = D.cfg.screen_h > 0 ? D.cfg.screen_h : (int)lv_display_get_vertical_resolution(NULL);
    const int scale = clampi(D.cfg.scale_pct > 0 ? D.cfg.scale_pct : 100, 50, 200);
    const bool large = (h >= 1400 || w >= 800 || scale >= 125);
    const lv_font_t *f_title = large ? &pk_serif_44 : &pk_serif_30;
    const lv_font_t *f_body = large ? &pk_mono_20 : &pk_mono_16;
    const lv_font_t *f_small = &pk_mono_16;
    const int margin = clampi((h / 18) * scale / 100, 16, 96);
    const int gap = clampi((h / 48) * scale / 100, 10, 32);

    lv_obj_t *root = lv_obj_create(lv_layer_top());
    D.root = root;
    lv_obj_set_size(root, w, h);
    lv_obj_set_pos(root, 0, 0);
    lv_obj_set_style_bg_color(root, lv_color_hex(PK_BG), 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(root, 0, 0);
    lv_obj_set_style_radius(root, 0, 0);
    lv_obj_set_style_pad_all(root, 0, 0);
    lv_obj_remove_flag(root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(root, LV_OBJ_FLAG_CLICKABLE);
    // Click-absorbing background: full-screen + clickable + swallow every event.
    lv_obj_add_event_cb(root, overlay_event_cb, LV_EVENT_ALL, NULL);

    lv_obj_t *box = lv_obj_create(root);
    style_plain(box);
    lv_obj_set_size(box, lv_pct(100), lv_pct(100));
    lv_obj_set_style_pad_hor(box, margin, 0);
    lv_obj_set_style_pad_ver(box, margin, 0);
    lv_obj_set_style_pad_row(box, gap, 0);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(box, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    if(D.logo) {
        lv_obj_t *img = lv_img_create(box);
        lv_img_set_src(img, D.logo);
        lv_obj_set_style_pad_bottom(img, gap / 2, 0);
    } else {
        const int mark = clampi(w / 5, 64, 128);
        lv_obj_t *badge = lv_obj_create(box);
        lv_obj_set_size(badge, mark, mark);
        lv_obj_set_style_radius(badge, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(badge, lv_color_hex(PK_PANEL), 0);
        lv_obj_set_style_bg_opa(badge, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(badge, lv_color_hex(PK_TEAL), 0);
        lv_obj_set_style_border_width(badge, 2, 0);
        lv_obj_set_style_pad_all(badge, 0, 0);
        lv_obj_remove_flag(badge, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(badge, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_t *pl = make_label(badge, large ? &pk_serif_44 : &pk_serif_30, PK_TEAL, "P");
        lv_obj_center(pl);
    }

    D.eyebrow = make_label(box, f_small, PK_TEAL, "PRP RECOVERY");
    D.title = make_label(box, f_title, PK_CREAM, mode == MODE_INSTALLING ? "Installation running" : "Desktop connected");
    lv_obj_set_width(D.title, lv_pct(100));
    lv_obj_set_style_text_align(D.title, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(D.title, LV_LABEL_LONG_WRAP);

    D.device = make_label(box, f_body, PK_CREAM, "");
    lv_obj_set_width(D.device, lv_pct(100));
    lv_obj_set_style_text_align(D.device, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(D.device, LV_LABEL_LONG_WRAP);

    D.subtitle = make_label(box, f_body, PK_DIM,
        mode == MODE_INSTALLING
            ? "The install continues safely. Reconnect from your computer to follow along."
            : "Manage PeacockOS from your computer");
    lv_obj_set_width(D.subtitle, lv_pct(100));
    lv_obj_set_style_text_align(D.subtitle, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(D.subtitle, LV_LABEL_LONG_WRAP);

    // Install progress card (shown only while a prpd task is active).
    D.task_card = lv_obj_create(box);
    lv_obj_set_width(D.task_card, lv_pct(100));
    lv_obj_set_height(D.task_card, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(D.task_card, lv_color_hex(PK_PANEL), 0);
    lv_obj_set_style_bg_opa(D.task_card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(D.task_card, lv_color_hex(PK_LINE), 0);
    lv_obj_set_style_border_width(D.task_card, 1, 0);
    lv_obj_set_style_radius(D.task_card, 12, 0);
    lv_obj_set_style_pad_all(D.task_card, gap, 0);
    lv_obj_set_style_pad_row(D.task_card, gap / 2, 0);
    lv_obj_set_flex_flow(D.task_card, LV_FLEX_FLOW_COLUMN);
    lv_obj_remove_flag(D.task_card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(D.task_card, LV_OBJ_FLAG_CLICKABLE);

    D.task_step = make_label(D.task_card, f_small, PK_TEAL, "");
    D.task_title = make_label(D.task_card, f_body, PK_CREAM, "");
    lv_obj_set_width(D.task_title, lv_pct(100));
    lv_label_set_long_mode(D.task_title, LV_LABEL_LONG_WRAP);

    lv_obj_t *row = lv_obj_create(D.task_card);
    style_plain(row);
    lv_obj_set_width(row, lv_pct(100));
    lv_obj_set_height(row, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, gap / 2, 0);

    D.bar = lv_bar_create(row);
    lv_obj_set_flex_grow(D.bar, 1);
    lv_obj_set_height(D.bar, large ? 18 : 14);
    lv_bar_set_range(D.bar, 0, 100);
    lv_bar_set_value(D.bar, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(D.bar, lv_color_hex(PK_PANEL2), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(D.bar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(D.bar, lv_color_hex(PK_TEAL), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(D.bar, LV_OPA_COVER, LV_PART_INDICATOR);

    D.task_percent = make_label(row, f_small, PK_CREAM, "0%");

    D.mode = mode;
    D.last_percent = -1;
    D.last_task_shown = false;
    lv_obj_add_flag(D.task_card, LV_OBJ_FLAG_HIDDEN);
}

static void overlay_render_task(const prp_desktop_snapshot_t *snap) {
    if(!D.root) return;
    if(!snap->task_active) {
        if(D.last_task_shown) {
            lv_obj_add_flag(D.task_card, LV_OBJ_FLAG_HIDDEN);
            D.last_task_shown = false;
        }
        return;
    }
    if(!D.last_task_shown) {
        lv_obj_remove_flag(D.task_card, LV_OBJ_FLAG_HIDDEN);
        D.last_task_shown = true;
    }

    const char *title = snap->task_title[0] ? snap->task_title : "Working...";
    if(strcmp(D.last_task_title, title) != 0) {
        snprintf(D.last_task_title, sizeof(D.last_task_title), "%s", title);
        lv_label_set_text(D.task_title, title);
    }
    char step[64];
    if(snap->task_step_total > 0) {
        snprintf(step, sizeof(step), "STEP %d / %d", snap->task_step, snap->task_step_total);
    } else if(snap->task_kind[0]) {
        snprintf(step, sizeof(step), "%s", snap->task_kind);
    } else {
        snprintf(step, sizeof(step), "%s", "IN PROGRESS");
    }
    if(strcmp(D.last_step, step) != 0) {
        snprintf(D.last_step, sizeof(D.last_step), "%s", step);
        lv_label_set_text(D.task_step, step);
    }
    if(D.last_percent != snap->task_percent) {
        D.last_percent = snap->task_percent;
        lv_bar_set_value(D.bar, snap->task_percent, LV_ANIM_OFF);
        char pct[16];
        snprintf(pct, sizeof(pct), "%d%%", snap->task_percent);
        lv_label_set_text(D.task_percent, pct);
    }
}

static void overlay_update_device(const prp_desktop_snapshot_t *snap) {
    const char *name = snap->device_name[0] ? snap->device_name
                      : (D.device_name[0] ? D.device_name : "this device");
    if(strcmp(D.last_title, name) != 0) {
        snprintf(D.last_title, sizeof(D.last_title), "%s", name);
        lv_label_set_text(D.device, name);
    }
}

static void overlay_poll_cb(lv_timer_t *t) {
    (void)t;
    prp_desktop_overlay_poll();
}

void prp_desktop_overlay_poll(void) {
    prp_desktop_snapshot_t snap;
    int connected = prp_desktop_read_state(D.state_dir, &snap);
    int mode = MODE_NONE;
    if(connected) mode = MODE_DESKTOP;
    else if(snap.task_active) mode = MODE_INSTALLING;

    if(mode == MODE_NONE) {
        if(D.root) overlay_destroy();
        return;
    }
    if(!D.root || D.mode != mode) {
        overlay_create(mode);
    }
    overlay_update_device(&snap);
    overlay_render_task(&snap);
}

void prp_desktop_overlay_init(const prp_desktop_overlay_cfg_t *cfg) {
    prp_desktop_overlay_shutdown();
    memset(&D, 0, sizeof(D));
    if(cfg) D.cfg = *cfg;
    snprintf(D.state_dir, sizeof(D.state_dir), "%s", prp_desktop_state_dir(D.cfg.state_dir));
    if(D.cfg.device_name) snprintf(D.device_name, sizeof(D.device_name), "%s", D.cfg.device_name);
    if(D.cfg.logo_paths) D.logo = prp_logo_try_load(D.cfg.logo_paths);
    prp_desktop_overlay_poll();
    D.timer = lv_timer_create(overlay_poll_cb, 250, NULL);
}

bool prp_desktop_overlay_active(void) {
    return D.root != NULL;
}

bool prp_desktop_overlay_wizard_blocked(void) {
    const char *dir = D.state_dir[0] ? D.state_dir : prp_desktop_state_dir(D.cfg.state_dir);
    prp_desktop_snapshot_t snap;
    if(prp_desktop_read_state(dir, &snap)) return true;
    if(snap.task_active) return true;
    if(prp_desktop_task_lock_held(dir)) return true;
    return false;
}

void prp_desktop_overlay_shutdown(void) {
    if(D.timer) {
        lv_timer_del(D.timer);
        D.timer = NULL;
    }
    overlay_destroy();
    if(D.logo) {
        prp_logo_free(D.logo);
        D.logo = NULL;
    }
    memset(&D, 0, sizeof(D));
}
