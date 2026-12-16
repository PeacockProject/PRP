// PRP flavor manager (see prp_flavor_ui.h). Lists the installed flavors from
// `prp-flavor list --machine`, switches the boot default, removes a flavor, and
// adds one from the signed blueprint index. Destructive work is delegated to
// /usr/bin/prp-flavor; the UI only renders state and runs commands.

#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define LV_CONF_INCLUDE_SIMPLE 1
#include "lvgl/lvgl.h"

#include "blueprint.h"
#include "prp_flavor_ui.h"
#include "prp_theme.h"
#include "prp_ui.h"

LV_FONT_DECLARE(pk_serif_30);
LV_FONT_DECLARE(pk_serif_44);
LV_FONT_DECLARE(pk_mono_16);
LV_FONT_DECLARE(pk_mono_20);

#define MAX_FLAVORS 32
#define MAX_NAME 64

typedef struct {
    char name[MAX_NAME];
    int is_default;
    int configured;
} flavor_entry_t;

enum { VIEW_LIST, VIEW_ADD, VIEW_CONFIRM };

static struct {
    prp_flavor_cfg_t cfg;
    int margin, gap;
    const lv_font_t *f_title, *f_body, *f_small;
    lv_obj_t *root;
    lv_obj_t *list;
    lv_obj_t *add_status;
    int view;
    char error[320];
    flavor_entry_t entries[MAX_FLAVORS];
    int n_entries;
    int demo_loaded; // seed the demo entries once; mutations must survive rebuilds
    char avail[MAX_FLAVORS][MAX_NAME];
    int n_avail;
    pid_t fetch_pid;
    lv_timer_t *fetch_timer;
    char fetch_path[96];
} F;

static lv_timer_t *g_view_timer = NULL;
static int g_next_view = VIEW_LIST;
static char g_pending_name[MAX_NAME];

static int clampi(int v, int lo, int hi) {
    if(v < lo) return lo;
    if(v > hi) return hi;
    return v;
}

static void set_error(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(F.error, sizeof F.error, fmt, ap);
    va_end(ap);
}

static void error_from_output(const char *prefix, const char *out) {
    char line[220];
    const char *p = out ? out : "";
    while(*p == '\n' || *p == '\r' || *p == ' ') p++;
    size_t n = 0;
    while(p[n] && p[n] != '\n' && p[n] != '\r' && n + 1 < sizeof line) {
        line[n] = p[n];
        n++;
    }
    line[n] = '\0';
    if(line[0]) set_error("%s: %s", prefix, line);
    else set_error("%s", prefix);
}

static const char *flavor_bin(void) {
    const char *e = getenv("PRP_FLAVOR_BIN");
    if(e && *e) return e;
    if(access("/usr/bin/prp-flavor", X_OK) == 0) return "/usr/bin/prp-flavor";
    return "prp-flavor";
}

static int run_capture(const char *cmd, char *out, size_t cap) {
    out[0] = '\0';
    FILE *fp = popen(cmd, "r");
    if(!fp) {
        snprintf(out, cap, "could not run command");
        return -1;
    }
    size_t off = 0;
    char line[512];
    while(fgets(line, sizeof line, fp)) {
        size_t n = strlen(line);
        if(off + n + 1 < cap) {
            memcpy(out + off, line, n);
            off += n;
            out[off] = '\0';
        }
    }
    int st = pclose(fp);
    if(WIFEXITED(st)) return WEXITSTATUS(st);
    return -1;
}

static int run_sync(const char *cmd, char *out, size_t cap) {
    int rc = run_capture(cmd, out, cap);
    if(out[0]) prp_ui_log_append(out, strlen(out));
    return rc;
}

// Quote a flavor name for /bin/sh. Names are validated by prp-flavor too, but
// quoting keeps a malformed directory name from becoming shell syntax.
static void shell_quote(char *dst, size_t cap, const char *src) {
    size_t o = 0;
    if(cap < 3) return;
    dst[o++] = '\'';
    for(; src && *src && o + 5 < cap; src++) {
        if(*src == '\'') {
            memcpy(dst + o, "'\\''", 4);
            o += 4;
        } else {
            dst[o++] = *src;
        }
    }
    dst[o++] = '\'';
    dst[o] = '\0';
}

static void load_entries(void) {
    if(F.cfg.demo) {
        if(F.demo_loaded) return; // keep local add/remove/default changes
        snprintf(F.entries[0].name, MAX_NAME, "arch");
        F.entries[0].is_default = 1;
        F.entries[0].configured = 1;
        snprintf(F.entries[1].name, MAX_NAME, "debian");
        F.entries[1].is_default = 0;
        F.entries[1].configured = 0;
        F.n_entries = 2;
        F.demo_loaded = 1;
        return;
    }
    F.n_entries = 0;

    char cmd[512], out[4096];
    snprintf(cmd, sizeof cmd, "PATH=/usr/bin:/bin:/usr/sbin:/sbin %s list --machine 2>&1",
             flavor_bin());
    int rc = run_capture(cmd, out, sizeof out);
    char *p = out;
    while(*p && F.n_entries < MAX_FLAVORS) {
        char *nl = strchr(p, '\n');
        if(nl) *nl = '\0';
        char *t1 = strchr(p, '\t');
        if(t1) {
            char *t2 = strchr(t1 + 1, '\t');
            if(t2) {
                *t1 = '\0';
                *t2 = '\0';
                flavor_entry_t *e = &F.entries[F.n_entries];
                snprintf(e->name, sizeof e->name, "%s", p);
                e->is_default = strcmp(t1 + 1, "default") == 0;
                e->configured = strcmp(t2 + 1, "configured") == 0;
                if(e->name[0]) F.n_entries++;
            }
        }
        if(!nl) break;
        p = nl + 1;
    }
    if(F.n_entries == 0 && rc != 0) {
        error_from_output("could not read installed flavors", out);
    }
}

static lv_obj_t *new_root(void) {
    lv_obj_t *root = lv_obj_create(lv_scr_act());
    lv_obj_set_size(root, F.cfg.screen_w, F.cfg.screen_h);
    lv_obj_center(root);
    lv_obj_set_style_bg_color(root, lv_color_hex(PK_BG), 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(root, 0, 0);
    lv_obj_set_style_radius(root, 0, 0);
    lv_obj_set_style_pad_all(root, F.margin, 0);
    lv_obj_set_style_pad_row(root, F.gap, 0);
    lv_obj_set_flex_flow(root, LV_FLEX_FLOW_COLUMN);
    lv_obj_clear_flag(root, LV_OBJ_FLAG_SCROLLABLE);
    F.root = root;
    return root;
}

/* Flat list row: a bottom rule, no card or nested border. Matches the wizard's
 * summary rows and the recovery action list. */
static lv_obj_t *flat_row(lv_obj_t *parent) {
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_set_width(row, lv_pct(100));
    lv_obj_set_height(row, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_color(row, lv_color_hex(PK_LINE), 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_radius(row, 0, 0);
    lv_obj_set_style_pad_hor(row, 0, 0);
    lv_obj_set_style_pad_ver(row, clampi(F.gap, 8, 14), 0);
    lv_obj_set_style_pad_column(row, 10, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    return row;
}

static lv_obj_t *make_label(lv_obj_t *parent, const char *text, const lv_font_t *font,
                            uint32_t color, bool wrap) {
    lv_obj_t *l = lv_label_create(parent);
    lv_label_set_text(l, text);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    if(wrap) {
        lv_obj_set_width(l, lv_pct(100));
        lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    }
    return l;
}

static lv_obj_t *make_btn(lv_obj_t *parent, const char *text, bool primary,
                          lv_event_cb_t cb, void *ud, bool small) {
    lv_obj_t *btn = lv_btn_create(parent);
    lv_obj_set_height(btn, small ? clampi(F.cfg.screen_h / 20, 36, 64)
                                 : clampi(F.cfg.screen_h / 14, 52, 110));
    lv_obj_set_width(btn, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(btn, lv_color_hex(primary ? PK_TEALDK : PK_PANEL2), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(btn, lv_color_hex(primary ? PK_TEAL : PK_LINE), 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_radius(btn, 10, 0);
    lv_obj_set_style_pad_hor(btn, clampi(F.gap, 10, 18), 0);
    lv_obj_set_style_pad_ver(btn, 4, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(PK_TEALDK), LV_STATE_PRESSED);
    if(cb) lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, ud);
    lv_obj_t *l = lv_label_create(btn);
    lv_label_set_text(l, text);
    lv_obj_set_style_text_font(l, small ? F.f_small : F.f_body, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(PK_CREAM), 0);
    lv_obj_center(l);
    return btn;
}

static void disable_btn(lv_obj_t *btn) {
    lv_obj_add_state(btn, LV_STATE_DISABLED);
    lv_obj_set_style_bg_opa(btn, LV_OPA_40, LV_STATE_DISABLED);
    lv_obj_set_style_border_color(btn, lv_color_hex(PK_LINE), LV_STATE_DISABLED);
}

static void build_list(void);
static void build_add(void);
static void build_confirm(const char *name);

static void fetch_timer_drop(void) {
    if(F.fetch_timer) { lv_timer_del(F.fetch_timer); F.fetch_timer = NULL; }
}

static void fetch_cleanup(void) {
    fetch_timer_drop();
    F.fetch_pid = 0;
    if(F.fetch_path[0]) {
        unlink(F.fetch_path);
        F.fetch_path[0] = '\0';
    }
}

static void fetch_cancel(void) {
    fetch_timer_drop();
    if(F.fetch_pid > 0) {
        int st;
        kill(F.fetch_pid, SIGTERM);
        waitpid(F.fetch_pid, &st, 0);
        F.fetch_pid = 0;
    }
    if(F.fetch_path[0]) {
        unlink(F.fetch_path);
        F.fetch_path[0] = '\0';
    }
}

static void close_root(void) {
    fetch_cancel();
    if(F.root) {
        lv_obj_del(F.root);
        F.root = NULL;
    }
    F.list = NULL;
    F.add_status = NULL;
}

static void view_timer_cb(lv_timer_t *t) {
    lv_timer_del(t);
    g_view_timer = NULL;
    close_root();
    if(g_next_view == VIEW_ADD) build_add();
    else if(g_next_view == VIEW_CONFIRM) build_confirm(g_pending_name);
    else build_list();
}

static void schedule_view(int view, const char *name) {
    g_next_view = view;
    if(name) snprintf(g_pending_name, sizeof g_pending_name, "%s", name);
    else g_pending_name[0] = '\0';
    if(g_view_timer) return;
    g_view_timer = lv_timer_create(view_timer_cb, 30, NULL);
}

static void back_cb(lv_event_t *e) {
    (void)e;
    fetch_cancel();
    if(F.root) {
        lv_obj_del_async(F.root);
        F.root = NULL;
    }
    F.list = NULL;
    F.add_status = NULL;
}

static void demo_set_default(const char *name) {
    for(int i = 0; i < F.n_entries; i++)
        F.entries[i].is_default = strcmp(F.entries[i].name, name) == 0;
}

static void demo_remove(const char *name) {
    int out = 0;
    for(int i = 0; i < F.n_entries; i++) {
        if(strcmp(F.entries[i].name, name) == 0) continue;
        if(out != i) F.entries[out] = F.entries[i];
        out++;
    }
    F.n_entries = out;
}

static void set_default_cb(lv_event_t *e) {
    const char *name = (const char *)lv_event_get_user_data(e);
    if(F.cfg.demo) {
        demo_set_default(name);
        F.error[0] = '\0';
        schedule_view(VIEW_LIST, NULL);
        return;
    }
    char q[MAX_NAME * 2], cmd[512], out[2048];
    shell_quote(q, sizeof q, name);
    snprintf(cmd, sizeof cmd, "PATH=/usr/bin:/bin:/usr/sbin:/sbin %s default %s 2>&1",
             flavor_bin(), q);
    if(run_sync(cmd, out, sizeof out) != 0) error_from_output("could not set the default flavor", out);
    else F.error[0] = '\0';
    schedule_view(VIEW_LIST, NULL);
}

static void remove_flavor_cb(lv_event_t *e) {
    const char *name = (const char *)lv_event_get_user_data(e);
    if(F.cfg.demo) {
        demo_remove(name);
        F.error[0] = '\0';
        schedule_view(VIEW_LIST, NULL);
        return;
    }
    char q[MAX_NAME * 2], cmd[512], out[2048];
    shell_quote(q, sizeof q, name);
    snprintf(cmd, sizeof cmd, "PATH=/usr/bin:/bin:/usr/sbin:/sbin %s remove %s 2>&1",
             flavor_bin(), q);
    if(run_sync(cmd, out, sizeof out) != 0) error_from_output("could not remove the flavor", out);
    else F.error[0] = '\0';
    schedule_view(VIEW_LIST, NULL);
}

static void remove_cb(lv_event_t *e) {
    const char *name = (const char *)lv_event_get_user_data(e);
    F.error[0] = '\0';
    schedule_view(VIEW_CONFIRM, name);
}

static void add_picker_cb(lv_event_t *e) {
    (void)e;
    F.error[0] = '\0';
    schedule_view(VIEW_ADD, NULL);
}

static void cancel_confirm_cb(lv_event_t *e) {
    (void)e;
    F.error[0] = '\0';
    schedule_view(VIEW_LIST, NULL);
}

static void add_flavor_cb(lv_event_t *e) {
    const char *name = (const char *)lv_event_get_user_data(e);
    if(F.cfg.demo) {
        if(F.n_entries < MAX_FLAVORS) {
            flavor_entry_t *en = &F.entries[F.n_entries++];
            snprintf(en->name, sizeof en->name, "%s", name);
            en->is_default = 0;
            en->configured = 0;
        }
        F.error[0] = '\0';
        prp_ui_log_appendf("\n[demo] added flavor '%s'\n", name);
        schedule_view(VIEW_LIST, NULL);
        return;
    }
    char q[MAX_NAME * 2], cmd[512];
    shell_quote(q, sizeof q, name);
    snprintf(cmd, sizeof cmd, "PATH=/usr/bin:/bin:/usr/sbin:/sbin %s add %s 2>&1",
             flavor_bin(), q);
    fetch_cancel();
    if(F.root) {
        lv_obj_del_async(F.root);
        F.root = NULL;
    }
    F.list = NULL;
    F.add_status = NULL;
    prp_ui_log_appendf("\n$ %s\n", cmd);
    if(F.cfg.run_cmd) F.cfg.run_cmd(cmd);
    prp_ui_show_log();
}

static void add_status_set(const char *msg, uint32_t color) {
    if(!F.add_status) return;
    if(!msg || !*msg) {
        lv_label_set_text(F.add_status, "");
        lv_obj_add_flag(F.add_status, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_label_set_text(F.add_status, msg);
    lv_obj_set_style_text_color(F.add_status, lv_color_hex(color), 0);
    lv_obj_clear_flag(F.add_status, LV_OBJ_FLAG_HIDDEN);
}

static void seed_fallback_avail(void) {
    static const char *fallback[] = {"arch", "debian", "alpine"};
    F.n_avail = 0;
    for(size_t i = 0; i < sizeof(fallback) / sizeof(fallback[0]); i++) {
        int installed = 0;
        for(int j = 0; j < F.n_entries; j++)
            if(!strcmp(F.entries[j].name, fallback[i])) { installed = 1; break; }
        if(!installed && F.n_avail < MAX_FLAVORS)
            snprintf(F.avail[F.n_avail++], MAX_NAME, "%s", fallback[i]);
    }
}

static void parse_available(char *list) {
    F.n_avail = 0;
    char *p = list;
    while(*p && F.n_avail < MAX_FLAVORS) {
        char *nl = strchr(p, '\n');
        if(nl) *nl = '\0';
        int installed = 0;
        for(int j = 0; j < F.n_entries; j++)
            if(!strcmp(F.entries[j].name, p)) { installed = 1; break; }
        if(*p && !installed) snprintf(F.avail[F.n_avail++], MAX_NAME, "%s", p);
        if(!nl) break;
        p = nl + 1;
    }
}

static void populate_add_list(void) {
    if(!F.list) return;
    lv_obj_clean(F.list);
    if(F.n_avail == 0) {
        make_label(F.list, "Every available flavor is already installed.",
                   F.f_body, PK_DIM, true);
        return;
    }
    for(int i = 0; i < F.n_avail; i++) {
        lv_obj_t *row = flat_row(F.list);
        lv_obj_t *nm = make_label(row, F.avail[i], &pk_serif_30, PK_CREAM, false);
        lv_obj_set_flex_grow(nm, 1);
        make_btn(row, "Add", false, add_flavor_cb, F.avail[i], true);
    }
}

static void flavor_fetch_poll(lv_timer_t *t) {
    (void)t;
    if(F.fetch_pid <= 0) { fetch_cleanup(); return; }
    int st = 0;
    pid_t r = waitpid(F.fetch_pid, &st, WNOHANG);
    if(r == 0) return;
    if(r < 0) {
        fetch_cleanup();
        if(F.view == VIEW_ADD)
            add_status_set("Couldn't load the live flavor list. Showing the built-in list.",
                           PK_ERROR);
        return;
    }
    F.fetch_pid = 0;
    char list[1024], err[256];
    list[0] = '\0';
    err[0] = '\0';
    int n = bp_fetch_flavors_read(F.fetch_path, list, sizeof list, err, sizeof err);
    int ok = WIFEXITED(st) && WEXITSTATUS(st) == 0 && n > 0;
    fetch_cleanup();
    if(!ok) {
        if(F.view == VIEW_ADD) {
            char msg[480];
            snprintf(msg, sizeof msg,
                     "Couldn't load the live flavor list (%s). Showing the built-in list.",
                     err[0] ? err : "fetch failed");
            add_status_set(msg, PK_ERROR);
        }
        return;
    }
    if(F.view != VIEW_ADD) return;
    parse_available(list);
    add_status_set("", PK_DIM);
    populate_add_list();
}

static lv_obj_t *make_footer(lv_obj_t *root) {
    lv_obj_t *footer = lv_obj_create(root);
    lv_obj_set_width(footer, lv_pct(100));
    lv_obj_set_height(footer, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(footer, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(footer, 0, 0);
    lv_obj_set_style_pad_all(footer, 0, 0);
    lv_obj_set_style_pad_column(footer, F.gap, 0);
    lv_obj_set_flex_flow(footer, LV_FLEX_FLOW_ROW);
    lv_obj_clear_flag(footer, LV_OBJ_FLAG_SCROLLABLE);
    return footer;
}

static void add_back_footer(lv_obj_t *root) {
    lv_obj_t *footer = make_footer(root);
    lv_obj_t *back = make_btn(footer, "Back", false, back_cb, NULL, false);
    lv_obj_set_flex_grow(back, 1);
}

static void build_list(void) {
    load_entries();
    F.view = VIEW_LIST;
    new_root();
    make_label(F.root, "Flavors", F.f_title, PK_CREAM, false);
    make_label(F.root,
               "Choose which system boots by default. Adding a flavor keeps the current default.",
               F.f_small, PK_DIM, true);
    if(F.error[0]) make_label(F.root, F.error, F.f_small, PK_ERROR, true);

    F.list = lv_obj_create(F.root);
    lv_obj_set_width(F.list, lv_pct(100));
    lv_obj_set_height(F.list, 1);
    lv_obj_set_flex_grow(F.list, 1);
    lv_obj_set_style_bg_opa(F.list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(F.list, 0, 0);
    lv_obj_set_style_pad_all(F.list, 0, 0);
    lv_obj_set_style_pad_row(F.list, clampi(F.gap, 10, 18), 0);
    lv_obj_set_flex_flow(F.list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(F.list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(F.list, LV_SCROLLBAR_MODE_AUTO);

    if(F.n_entries == 0) {
        make_label(F.list,
                   "No flavors installed yet. Use Add flavor below to fetch one from the mirror.",
                   F.f_body, PK_DIM, true);
    }

    for(int i = 0; i < F.n_entries; i++) {
        flavor_entry_t *e = &F.entries[i];
        lv_obj_t *row = flat_row(F.list);

        lv_obj_t *txt = lv_obj_create(row);
        lv_obj_set_height(txt, LV_SIZE_CONTENT);
        lv_obj_set_flex_grow(txt, 1);
        lv_obj_set_style_bg_opa(txt, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(txt, 0, 0);
        lv_obj_set_style_pad_all(txt, 0, 0);
        lv_obj_set_style_pad_row(txt, 3, 0);
        lv_obj_set_flex_flow(txt, LV_FLEX_FLOW_COLUMN);
        lv_obj_clear_flag(txt, LV_OBJ_FLAG_SCROLLABLE);
        make_label(txt, e->name, &pk_serif_30, PK_CREAM, false);
        char status[192];
        snprintf(status, sizeof status, "%s, %s",
                 e->is_default ? "Default" : "Installed",
                 e->configured ? "set up" : "first-boot setup pending");
        make_label(txt, status, F.f_small, e->is_default ? PK_TEAL : PK_DIM, true);

        lv_obj_t *btns = lv_obj_create(row);
        lv_obj_set_width(btns, LV_SIZE_CONTENT);
        lv_obj_set_height(btns, LV_SIZE_CONTENT);
        lv_obj_set_style_bg_opa(btns, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(btns, 0, 0);
        lv_obj_set_style_pad_all(btns, 0, 0);
        lv_obj_set_style_pad_row(btns, 6, 0);
        lv_obj_set_flex_flow(btns, LV_FLEX_FLOW_COLUMN);
        lv_obj_clear_flag(btns, LV_OBJ_FLAG_SCROLLABLE);

        if(!e->is_default)
            make_btn(btns, "Set default", false, set_default_cb, e->name, true);
        lv_obj_t *rm = make_btn(btns, "Remove", false, remove_cb, e->name, true);
        if(e->is_default) disable_btn(rm);
    }

    lv_obj_t *footer = make_footer(F.root);
    lv_obj_t *add = make_btn(footer, "Add flavor", true, add_picker_cb, NULL, false);
    lv_obj_set_flex_grow(add, 1);
    lv_obj_t *back = make_btn(footer, "Back", false, back_cb, NULL, false);
    lv_obj_set_flex_grow(back, 1);
}

static void build_add(void) {
    load_entries();
    F.view = VIEW_ADD;
    new_root();
    make_label(F.root, "Add a flavor", F.f_title, PK_CREAM, false);
    make_label(F.root,
               "Fetches the signed flavor list from the mirror. The current default is kept.",
               F.f_small, PK_DIM, true);
    F.add_status = make_label(F.root, "", F.f_small, PK_DIM, true);
    lv_obj_add_flag(F.add_status, LV_OBJ_FLAG_HIDDEN);

    F.list = lv_obj_create(F.root);
    lv_obj_set_width(F.list, lv_pct(100));
    lv_obj_set_height(F.list, 1);
    lv_obj_set_flex_grow(F.list, 1);
    lv_obj_set_style_bg_opa(F.list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(F.list, 0, 0);
    lv_obj_set_style_pad_all(F.list, 0, 0);
    lv_obj_set_style_pad_row(F.list, clampi(F.gap, 10, 18), 0);
    lv_obj_set_flex_flow(F.list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(F.list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(F.list, LV_SCROLLBAR_MODE_AUTO);
    add_back_footer(F.root);

    seed_fallback_avail();
    populate_add_list();

    if(F.cfg.demo) return;
    if(!F.cfg.blueprint_base_url || !*F.cfg.blueprint_base_url ||
       !F.cfg.blueprint_pubkey || !*F.cfg.blueprint_pubkey) {
        add_status_set("No blueprint source configured; connect to Wi-Fi and retry. "
                       "Showing the built-in list.", PK_ERROR);
        return;
    }
    snprintf(F.fetch_path, sizeof F.fetch_path, "/tmp/prp-bp-flavors-%d.out", (int)getpid());
    F.fetch_pid = bp_fetch_flavors_async(F.cfg.blueprint_base_url,
                                         F.cfg.blueprint_pubkey, F.fetch_path);
    if(F.fetch_pid <= 0) {
        F.fetch_path[0] = '\0';
        add_status_set("Couldn't start the live flavor fetch. Showing the built-in list.",
                       PK_ERROR);
        return;
    }
    add_status_set("Fetching the latest flavor list...", PK_DIM);
    if(!F.fetch_timer) F.fetch_timer = lv_timer_create(flavor_fetch_poll, 200, NULL);
}

static void build_confirm(const char *name) {
    F.view = VIEW_CONFIRM;
    new_root();
    make_label(F.root, "Remove flavor", F.f_title, PK_CREAM, false);
    char body[512];
    snprintf(body, sizeof body,
             "Remove '%s'? Its rootfs and first-boot setup state will be deleted.",
             name ? name : "");
    make_label(F.root, body, F.f_body, PK_DIM, true);

    lv_obj_t *footer = make_footer(F.root);
    lv_obj_t *cancel = make_btn(footer, "Cancel", false, cancel_confirm_cb, NULL, false);
    lv_obj_set_flex_grow(cancel, 1);
    lv_obj_t *remove = make_btn(footer, "Remove", false, remove_flavor_cb, (void *)name, false);
    lv_obj_set_flex_grow(remove, 1);
    lv_obj_set_style_border_color(remove, lv_color_hex(PK_ERROR), 0);
}

void prp_flavor_show(const prp_flavor_cfg_t *cfg) {
    if(F.root || !cfg) return;
    F.cfg = *cfg;
    F.margin = clampi((F.cfg.screen_h / 36) * clampi(F.cfg.scale_pct, 50, 200) / 100, 12, 64);
    F.gap = clampi((F.cfg.screen_h / 64) * clampi(F.cfg.scale_pct, 50, 200) / 100, 8, 32);
    int large = (F.cfg.screen_h >= 1400 || F.cfg.screen_w >= 800 || F.cfg.scale_pct >= 125);
    F.f_title = large ? &pk_serif_44 : &pk_serif_30;
    F.f_body = large ? &pk_mono_20 : &pk_mono_16;
    F.f_small = &pk_mono_16;
    F.error[0] = '\0';
    F.view = VIEW_LIST;
    F.list = NULL;
    F.add_status = NULL;
    F.fetch_pid = 0;
    F.fetch_timer = NULL;
    F.fetch_path[0] = '\0';
    build_list();
}
