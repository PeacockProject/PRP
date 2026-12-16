// prp_net_ui.c - standalone Wi-Fi connect overlay (see prp_net_ui.h).
//
// On device this forks `prp-net scan` / `prp-net connect <ssid> <psk>` and polls
// their result files (/tmp/prp-net-{scan,status}) from an lv_timer, so the GUI
// never blocks. With no prp-net binary (the SDL sim) it falls back to the mock
// SSID list and a simulated connect, so the flow stays exercisable.

#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define LV_CONF_INCLUDE_SIMPLE 1
#include "lvgl/lvgl.h"

#include "prp_theme.h"
#include "prp_net_ui.h"

LV_FONT_DECLARE(pk_serif_30);
LV_FONT_DECLARE(pk_serif_44);
LV_FONT_DECLARE(pk_mono_16);
LV_FONT_DECLARE(pk_mono_20);

#define SCAN_FILE   "/tmp/prp-net-scan"
#define STATUS_FILE "/tmp/prp-net-status"
#define MAX_NETS    16
#define NET_SSID_LEN 64
#define NET_MAX_ROWS 4

enum { STATUS_DIM, STATUS_OK, STATUS_WARN, STATUS_ERR };
enum { NET_SEC_UNKNOWN, NET_SEC_OPEN, NET_SEC_WEP, NET_SEC_WPA, NET_SEC_WPA2, NET_SEC_WPA3 };

typedef struct {
    char ssid[NET_SSID_LEN];
    int signal;
    int security;
} net_entry;

static struct {
    lv_obj_t *overlay, *scan_btn, *scan_btn_lbl, *net_list;
    lv_obj_t *row[MAX_NETS], *row_name[MAX_NETS], *row_note[MAX_NETS];
    lv_obj_t *psk_wrap, *psk_ta, *eye_btn, *eye_lbl;
    lv_obj_t *cc_wrap, *cc_dd;
    lv_obj_t *conn_btn, *conn_lbl;
    lv_obj_t *status_lbl, *back_btn, *back_lbl, *kb;
    int w, h, scale, row_h;
    const char *mock_ssids;
    const lv_font_t *f_title, *f_body, *f_small, *f_symbol;

    pid_t scan_pid, connect_pid;
    lv_timer_t *scan_timer, *connect_timer;
    int scan_ticks, connect_ticks;

    int connected;
    char connected_ssid[NET_SSID_LEN];
    char connected_ip[64];
    int connecting;
    int connecting_open;
    char connecting_ssid[NET_SSID_LEN];
    int pass_hidden;
    int status_kind;
    int form_open;
    int sel;
    int net_count;
    char ssids[MAX_NETS][NET_SSID_LEN];
    int signals[MAX_NETS];
    int security[MAX_NETS];
    char status[160];
} N;

/* Region selector options for the 5GHz/DFS country prompt. Index 0 is the
 * "not picked" sentinel; every other entry begins with its ISO-3166 alpha-2
 * code (first two chars), which is what we hand to `prp-net set-country`. */
static const char COUNTRY_OPTS[] =
    "Select your region\n"
    "AR - Argentina\nAU - Australia\nAT - Austria\nBE - Belgium\nBR - Brazil\n"
    "BG - Bulgaria\nCA - Canada\nCL - Chile\nCN - China\nCO - Colombia\n"
    "HR - Croatia\nCZ - Czechia\nDK - Denmark\nEG - Egypt\nFI - Finland\n"
    "FR - France\nDE - Germany\nGR - Greece\nHK - Hong Kong\nHU - Hungary\n"
    "IN - India\nID - Indonesia\nIE - Ireland\nIL - Israel\nIT - Italy\n"
    "JP - Japan\nKE - Kenya\nKR - Korea (South)\nMY - Malaysia\nMX - Mexico\n"
    "MA - Morocco\nNL - Netherlands\nNZ - New Zealand\nNG - Nigeria\nNO - Norway\n"
    "PK - Pakistan\nPE - Peru\nPH - Philippines\nPL - Poland\nPT - Portugal\n"
    "QA - Qatar\nRO - Romania\nRU - Russia\nSA - Saudi Arabia\nRS - Serbia\n"
    "SG - Singapore\nSK - Slovakia\nSI - Slovenia\nZA - South Africa\nES - Spain\n"
    "SE - Sweden\nCH - Switzerland\nTW - Taiwan\nTH - Thailand\nTR - Turkiye\n"
    "UA - Ukraine\nAE - United Arab Emirates\nGB - United Kingdom\n"
    "US - United States\nVN - Vietnam";

static int clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

static int parse_signal(const char *s, size_t len, int *out) {
    size_t i = 0;
    int neg = 0, v = 0;
    if(i < len && s[i] == '-') { neg = 1; i++; }
    if(i == len) return 0;
    for(; i < len; i++) {
        if(s[i] < '0' || s[i] > '9') return 0;
        v = v * 10 + (s[i] - '0');
        if(v > 200) return 0;
    }
    *out = neg ? -v : v;
    return 1;
}

static int parse_security(const char *s, size_t len) {
    if(len == 4 && memcmp(s, "open", 4) == 0) return NET_SEC_OPEN;
    if(len == 3 && memcmp(s, "wep", 3) == 0) return NET_SEC_WEP;
    if(len == 3 && memcmp(s, "wpa", 3) == 0) return NET_SEC_WPA;
    if(len == 4 && memcmp(s, "wpa2", 4) == 0) return NET_SEC_WPA2;
    if(len == 4 && memcmp(s, "wpa3", 4) == 0) return NET_SEC_WPA3;
    return NET_SEC_UNKNOWN;
}

/* Accept "<signal>\t<security>\t<ssid>" metadata, or a plain SSID line. */
static int parse_scan_line(const char *line, size_t len, net_entry *out) {
    memset(out, 0, sizeof *out);
    const char *t1 = memchr(line, '\t', len);
    const char *t2 = t1 ? memchr(t1 + 1, '\t', len - (size_t)(t1 + 1 - line)) : NULL;
    if(t1 && t2) {
        int signal = 0;
        int security = parse_security(t1 + 1, (size_t)(t2 - t1 - 1));
        if(parse_signal(line, (size_t)(t1 - line), &signal) && security != NET_SEC_UNKNOWN) {
            const char *ssid = t2 + 1;
            size_t ssid_len = len - (size_t)(ssid - line);
            if(ssid_len >= NET_SSID_LEN) ssid_len = NET_SSID_LEN - 1;
            memcpy(out->ssid, ssid, ssid_len);
            out->ssid[ssid_len] = '\0';
            out->signal = signal;
            out->security = security;
            return out->ssid[0] != '\0';
        }
    }
    if(len >= NET_SSID_LEN) len = NET_SSID_LEN - 1;
    memcpy(out->ssid, line, len);
    out->ssid[len] = '\0';
    return out->ssid[0] != '\0';
}

static const char *signal_text(int dbm) {
    if(dbm >= -50) return "Strong";
    if(dbm >= -60) return "Good";
    if(dbm >= -70) return "Fair";
    return "Weak";
}

static uint32_t signal_color(int dbm) {
    if(dbm >= -60) return PK_TEAL;
    if(dbm >= -70) return PK_CREAM;
    return PK_WARN;
}

static const char *security_text(int security) {
    switch(security) {
        case NET_SEC_OPEN: return "Open";
        case NET_SEC_WEP:  return "WEP";
        case NET_SEC_WPA:  return "WPA";
        case NET_SEC_WPA2: return "WPA2";
        case NET_SEC_WPA3: return "WPA3";
        default:           return "";
    }
}

static void set_status(int kind, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(N.status, sizeof(N.status), fmt, ap);
    va_end(ap);
    N.status_kind = kind;
    if(N.status_lbl) {
        uint32_t col = kind == STATUS_OK ? PK_TEAL :
                       kind == STATUS_WARN ? PK_WARN :
                       kind == STATUS_ERR ? PK_ERROR : PK_DIM;
        lv_label_set_text(N.status_lbl, N.status);
        lv_obj_set_style_text_color(N.status_lbl, lv_color_hex(col), 0);
    }
}

static void status_base(void) {
    if(N.connected) {
        if(N.connected_ssid[0] && N.connected_ip[0])
            set_status(STATUS_OK, "Connected to %s (%s)", N.connected_ssid, N.connected_ip);
        else if(N.connected_ssid[0])
            set_status(STATUS_OK, "Connected to %s", N.connected_ssid);
        else
            set_status(STATUS_OK, "Connected");
    } else {
        set_status(STATUS_DIM, "Not connected");
    }
}

int prp_net_ui_connected(void) { return N.connected; }
const char *prp_net_ui_status(void) { return N.status[0] ? N.status : "Not connected"; }

/* Locate the prp-net helper; absent in the sim -> mock mode. */
static int prp_net_present(void) {
    static const char *paths[] = { "/usr/bin/prp-net", "/sbin/prp-net", "/bin/prp-net" };
    for(size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        if(access(paths[i], X_OK) == 0) return 1;
    }
    return 0;
}

/* fork+exec prp-net with up to 3 args (NULL-terminated by caller via empties). */
static pid_t spawn_prpnet(const char *a1, const char *a2, const char *a3) {
    pid_t p = fork();
    if(p < 0) return -1;
    if(p == 0) {
        if(a3 && *a3)      execlp("prp-net", "prp-net", a1, a2, a3, (char *)NULL);
        else if(a2 && *a2) execlp("prp-net", "prp-net", a1, a2, (char *)NULL);
        else               execlp("prp-net", "prp-net", a1, (char *)NULL);
        _exit(127);
    }
    return p;
}

static int read_file_small(const char *path, char *buf, size_t cap) {
    int fd = open(path, O_RDONLY);
    if(fd < 0) return -1;
    ssize_t n = read(fd, buf, cap - 1);
    close(fd);
    if(n < 0) n = 0;
    buf[n] = '\0';
    return (int)n;
}

/* ---- small style helpers ---- */
static lv_obj_t *mk_label(lv_obj_t *p, const char *t, const lv_font_t *f, uint32_t c) {
    lv_obj_t *l = lv_label_create(p);
    lv_label_set_text(l, t);
    lv_obj_set_style_text_font(l, f, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(c), 0);
    return l;
}

static void style_btn(lv_obj_t *b, lv_obj_t *lbl, int primary) {
    lv_obj_set_style_bg_color(b, lv_color_hex(primary ? PK_PANEL : PK_PANEL2), 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(b, lv_color_hex(primary ? PK_TEAL : PK_LINE), 0);
    lv_obj_set_style_border_width(b, primary ? 2 : 1, 0);
    lv_obj_set_style_radius(b, 12, 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(PK_TEALDK), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(b, LV_OPA_40, LV_STATE_DISABLED);
    lv_obj_set_style_border_color(b, lv_color_hex(PK_LINE), LV_STATE_DISABLED);
    if(lbl) {
        lv_obj_set_style_text_color(lbl, lv_color_hex(primary ? PK_CREAM : PK_DIM), 0);
        lv_obj_set_style_text_color(lbl, lv_color_hex(PK_DIM), LV_STATE_DISABLED);
    }
}

/* Transparent field group: visible label above its control. */
static lv_obj_t *field_box(lv_obj_t *parent, const char *label) {
    lv_obj_t *box = lv_obj_create(parent);
    lv_obj_set_width(box, lv_pct(100));
    lv_obj_set_height(box, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(box, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(box, 0, 0);
    lv_obj_set_style_radius(box, 0, 0);
    lv_obj_set_style_pad_all(box, 0, 0);
    lv_obj_set_style_pad_row(box, 6, 0);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
    lv_obj_clear_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    mk_label(box, label, N.f_small, PK_DIM);
    return box;
}

/* ---- on-screen keyboard ---- */
static void kb_show_for(lv_obj_t *ta) {
    lv_keyboard_set_textarea(N.kb, ta);
    lv_obj_clear_flag(N.kb, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(N.kb);
}
static void ta_event_cb(lv_event_t *e) {
    lv_event_code_t code = lv_event_get_code(e);
    lv_obj_t *ta = lv_event_get_target(e);
    if(code == LV_EVENT_FOCUSED || code == LV_EVENT_CLICKED) {
        /* Clicked reopens the keyboard after its own hide button: LVGL only sends FOCUSED when the
         * tapped object changes, and the same textarea is still the last one pressed. */
        kb_show_for(ta);
    } else if(code == LV_EVENT_DEFOCUSED) {
        lv_obj_add_flag(N.kb, LV_OBJ_FLAG_HIDDEN);
        lv_keyboard_set_textarea(N.kb, NULL);
    } else if(code == LV_EVENT_VALUE_CHANGED) {
        if(N.status_kind == STATUS_ERR) status_base();
    }
}
static void kb_event_cb(lv_event_t *e) {
    lv_event_code_t code = lv_event_get_code(e);
    if(code == LV_EVENT_READY || code == LV_EVENT_CANCEL) {
        lv_obj_add_flag(N.kb, LV_OBJ_FLAG_HIDDEN);
    }
}
static void eye_cb(lv_event_t *e) {
    (void)e;
    if(!N.psk_ta) return;
    N.pass_hidden = !N.pass_hidden;
    lv_textarea_set_password_mode(N.psk_ta, N.pass_hidden);
    lv_label_set_text(N.eye_lbl, N.pass_hidden ? "Show" : "Hide");
}
static void cc_event_cb(lv_event_t *e) {
    (void)e;
    if(N.status_kind == STATUS_WARN && lv_dropdown_get_selected(N.cc_dd) > 0) status_base();
}

/* ---- network list and form state ---- */
static void connect_start(const char *ssid, const char *psk, int is_open);

static void update_actions(void) {
    if(!N.back_btn) return;
    bool done = N.connected && !N.form_open;
    lv_label_set_text(N.back_lbl, N.connected ? "Done" : "Back");
    style_btn(N.back_btn, N.back_lbl, done);
}

static void show_form(int show) {
    int open = (N.sel >= 0 && N.sel < N.net_count && N.security[N.sel] == NET_SEC_OPEN);
    N.form_open = show ? 1 : 0;
    if(N.psk_wrap) {
        if(show && !open) lv_obj_clear_flag(N.psk_wrap, LV_OBJ_FLAG_HIDDEN);
        else              lv_obj_add_flag(N.psk_wrap, LV_OBJ_FLAG_HIDDEN);
    }
    if(N.conn_btn) {
        if(show) lv_obj_clear_flag(N.conn_btn, LV_OBJ_FLAG_HIDDEN);
        else     lv_obj_add_flag(N.conn_btn, LV_OBJ_FLAG_HIDDEN);
    }
    if(!show && N.cc_wrap) lv_obj_add_flag(N.cc_wrap, LV_OBJ_FLAG_HIDDEN);
    if(!show && N.kb) lv_obj_add_flag(N.kb, LV_OBJ_FLAG_HIDDEN);
    update_actions();
}

static void refresh_scan_btn(void) {
    if(!N.scan_btn) return;
    bool scanning = (N.scan_timer != NULL) || (N.scan_pid > 0);
    lv_label_set_text(N.scan_btn_lbl, scanning ? "Scanning..." : "Scan again");
    if(scanning || N.connecting) lv_obj_add_state(N.scan_btn, LV_STATE_DISABLED);
    else                         lv_obj_clear_state(N.scan_btn, LV_STATE_DISABLED);
}

static void net_row_refresh(void) {
    for(int i = 0; i < N.net_count && i < MAX_NETS; i++) {
        if(!N.row[i]) continue;
        bool is_sel = (i == N.sel);
        bool is_conn = N.connected && N.connected_ssid[0] &&
                       strcmp(N.ssids[i], N.connected_ssid) == 0;
        lv_obj_set_style_text_color(N.row_name[i], lv_color_hex(is_sel ? PK_TEAL : PK_CREAM), 0);
        lv_obj_set_style_border_color(N.row[i], lv_color_hex(is_sel ? PK_TEAL : PK_LINE), 0);
        if(is_conn) {
            lv_label_set_text(N.row_note[i], "Connected");
            lv_obj_set_style_text_font(N.row_note[i], N.f_small, 0);
            lv_obj_set_style_text_color(N.row_note[i], lv_color_hex(PK_TEAL), 0);
        } else if(is_sel) {
            lv_label_set_text(N.row_note[i], LV_SYMBOL_OK);
            lv_obj_set_style_text_font(N.row_note[i], N.f_symbol, 0);
            lv_obj_set_style_text_color(N.row_note[i], lv_color_hex(PK_TEAL), 0);
        } else {
            lv_label_set_text(N.row_note[i], "");
        }
    }
}

static void net_row_cb(lv_event_t *e) {
    if(N.connecting) return;
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if(idx < 0 || idx >= N.net_count) return;
    bool changed = (idx != N.sel);
    N.sel = idx;
    if(changed) {
        if(N.psk_ta) lv_textarea_set_text(N.psk_ta, "");
        N.pass_hidden = 1;
        if(N.psk_ta) lv_textarea_set_password_mode(N.psk_ta, true);
        if(N.eye_lbl) lv_label_set_text(N.eye_lbl, "Show");
        if(N.psk_ta) {
            lv_textarea_set_placeholder_text(N.psk_ta,
                N.security[idx] == NET_SEC_UNKNOWN ? "Leave blank if open network"
                                                    : "Enter password");
        }
        if(N.status_kind == STATUS_ERR || N.status_kind == STATUS_WARN) status_base();
        if(N.kb) lv_obj_add_flag(N.kb, LV_OBJ_FLAG_HIDDEN);
    }
    net_row_refresh();
    if(N.security[idx] == NET_SEC_OPEN) {
        show_form(0);
        bool same = N.connected && N.connected_ssid[0] &&
                    strcmp(N.ssids[idx], N.connected_ssid) == 0;
        if(!same) connect_start(N.ssids[idx], "", 1);
        return;
    }
    if(!N.form_open) show_form(1);
    else update_actions();
}

static void net_list_placeholder(const char *msg, uint32_t color) {
    if(!N.net_list) return;
    lv_obj_clean(N.net_list);
    memset(N.row, 0, sizeof N.row);
    memset(N.row_name, 0, sizeof N.row_name);
    memset(N.row_note, 0, sizeof N.row_note);
    N.net_count = 0;
    lv_obj_set_height(N.net_list, N.row_h);
    lv_obj_set_scroll_dir(N.net_list, LV_DIR_NONE);
    lv_obj_set_scrollbar_mode(N.net_list, LV_SCROLLBAR_MODE_OFF);

    lv_obj_t *row = lv_obj_create(N.net_list);
    lv_obj_set_width(row, lv_pct(100));
    lv_obj_set_height(row, N.row_h);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_color(row, lv_color_hex(PK_LINE), 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_radius(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *l = mk_label(row, msg, N.f_small, color);
    lv_obj_center(l);
}

static void net_list_build(void) {
    if(!N.net_list) return;
    lv_obj_clean(N.net_list);
    memset(N.row, 0, sizeof N.row);
    memset(N.row_name, 0, sizeof N.row_name);
    memset(N.row_note, 0, sizeof N.row_note);
    int visible = N.net_count < NET_MAX_ROWS ? N.net_count : NET_MAX_ROWS;
    if(visible < 1) visible = 1;
    lv_obj_set_height(N.net_list, visible * N.row_h);
    lv_obj_set_scroll_dir(N.net_list, N.net_count > NET_MAX_ROWS ? LV_DIR_VER : LV_DIR_NONE);
    lv_obj_set_scrollbar_mode(N.net_list,
                              N.net_count > NET_MAX_ROWS ? LV_SCROLLBAR_MODE_AUTO
                                                         : LV_SCROLLBAR_MODE_OFF);
    for(int i = 0; i < N.net_count && i < MAX_NETS; i++) {
        lv_obj_t *row = lv_btn_create(N.net_list);
        N.row[i] = row;
        lv_obj_set_width(row, lv_pct(100));
        lv_obj_set_height(row, N.row_h);
        lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
        lv_obj_set_style_bg_color(row, lv_color_hex(PK_PANEL2), LV_STATE_PRESSED);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, LV_STATE_PRESSED);
        lv_obj_set_style_border_color(row, lv_color_hex(PK_LINE), 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
        lv_obj_set_style_radius(row, 0, 0);
        lv_obj_set_style_shadow_width(row, 0, 0);
        lv_obj_set_style_pad_hor(row, 8, 0);
        lv_obj_set_style_pad_ver(row, 0, 0);
        lv_obj_set_style_pad_column(row, 8, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(row, net_row_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        if(N.signals[i] != 0) {
            lv_obj_t *sig = mk_label(row, signal_text(N.signals[i]), N.f_small,
                                     signal_color(N.signals[i]));
            lv_obj_set_width(sig, clampi(N.w / 7, 72, 120));
        }

        lv_obj_t *name = mk_label(row, N.ssids[i], N.f_body, PK_CREAM);
        lv_obj_set_flex_grow(name, 1);
        lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
        N.row_name[i] = name;

        if(N.security[i] != NET_SEC_UNKNOWN) {
            lv_obj_t *sec = mk_label(row, security_text(N.security[i]), N.f_small, PK_DIM);
            lv_obj_set_width(sec, LV_SIZE_CONTENT);
        }

        lv_obj_t *note = mk_label(row, "", N.f_small, PK_TEAL);
        lv_obj_set_width(note, LV_SIZE_CONTENT);
        N.row_note[i] = note;
    }
    net_row_refresh();
}

static void net_list_apply_buffer(const char *buf) {
    char prev[NET_SSID_LEN] = "";
    int had_sel = (N.sel >= 0 && N.sel < N.net_count);
    if(had_sel) snprintf(prev, sizeof prev, "%s", N.ssids[N.sel]);

    net_entry parsed[MAX_NETS];
    int count = 0;
    if(buf) {
        const char *p = buf;
        while(*p && count < MAX_NETS) {
            const char *e = strchr(p, '\n');
            size_t len = e ? (size_t)(e - p) : strlen(p);
            while(len && (p[len - 1] == '\r' || p[len - 1] == ' ')) len--;
            if(len > 0) {
                net_entry item;
                if(parse_scan_line(p, len, &item)) {
                    int dup = -1;
                    for(int j = 0; j < count; j++) {
                        if(strcmp(parsed[j].ssid, item.ssid) == 0) { dup = j; break; }
                    }
                    if(dup >= 0) {
                        int stronger = item.signal != 0 &&
                                       (parsed[dup].signal == 0 || item.signal > parsed[dup].signal);
                        if(item.security != NET_SEC_UNKNOWN &&
                           (parsed[dup].security == NET_SEC_UNKNOWN || stronger))
                            parsed[dup] = item;
                    } else {
                        parsed[count++] = item;
                    }
                }
            }
            if(!e) break;
            p = e + 1;
        }
    }

    memset(N.ssids, 0, sizeof N.ssids);
    memset(N.signals, 0, sizeof N.signals);
    memset(N.security, 0, sizeof N.security);
    for(int i = 0; i < count; i++) {
        snprintf(N.ssids[i], NET_SSID_LEN, "%s", parsed[i].ssid);
        N.signals[i] = parsed[i].signal;
        N.security[i] = parsed[i].security;
    }
    N.net_count = count;
    N.sel = -1;
    if(count > 0) {
        if(had_sel) {
            for(int i = 0; i < count; i++) {
                if(strcmp(parsed[i].ssid, prev) == 0) { N.sel = i; break; }
            }
        }
        net_list_build();
        if(N.sel < 0) show_form(0);
        else update_actions();
    } else {
        net_list_placeholder("No networks found. Try Scan again.", PK_DIM);
        show_form(0);
    }
}

/* ---- scan ---- */
static void scan_finish_from_file(void) {
    char buf[2048];
    int n = read_file_small(SCAN_FILE, buf, sizeof buf);
    if(n > 0) {
        size_t len = strlen(buf);
        while(len && (buf[len - 1] == '\n' || buf[len - 1] == '\r' || buf[len - 1] == ' '))
            buf[--len] = '\0';
        if(len > 0) {
            net_list_apply_buffer(buf);
            return;
        }
    }
    net_list_apply_buffer("");
}

static void scan_poll(lv_timer_t *t) {
    int st;
    pid_t r = (N.scan_pid > 0) ? waitpid(N.scan_pid, &st, WNOHANG) : -1;
    if(r == N.scan_pid || r < 0) {
        N.scan_pid = 0;
        lv_timer_del(t);
        N.scan_timer = NULL;
        scan_finish_from_file();
        refresh_scan_btn();
        return;
    }
    if(++N.scan_ticks > 120) {  /* ~60s: matches backend wpa start/lock waits */
        if(N.scan_pid > 0) {
            kill(N.scan_pid, SIGTERM);
            int ws;
            (void)waitpid(N.scan_pid, &ws, 0);
            N.scan_pid = 0;
        }
        lv_timer_del(t);
        N.scan_timer = NULL;
        if(N.net_count == 0) net_list_placeholder("Scan timed out. Try again.", PK_WARN);
        if(!N.connected) set_status(STATUS_WARN, "Scan timed out. Try again.");
        refresh_scan_btn();
    }
}

static void do_scan(void) {
    if(N.scan_timer || N.scan_pid > 0 || N.connecting) return;
    if(!N.connected && (N.status_kind == STATUS_ERR || N.status_kind == STATUS_WARN)) status_base();
    if(!prp_net_present()) {
        const char *mock = (N.mock_ssids && *N.mock_ssids) ? N.mock_ssids : "";
        net_list_apply_buffer(mock);
        refresh_scan_btn();
        return;
    }
    (void)unlink(SCAN_FILE);
    if(N.net_count == 0) net_list_placeholder("Scanning for networks...", PK_DIM);
    pid_t p = spawn_prpnet("scan", NULL, NULL);
    if(p <= 0) {
        if(N.net_count == 0) net_list_placeholder("Couldn't start scan. Try again.", PK_ERROR);
        else if(!N.connected) set_status(STATUS_ERR, "Couldn't start scan. Try again.");
        refresh_scan_btn();
        return;
    }
    N.scan_pid = p;
    N.scan_ticks = 0;
    N.scan_timer = lv_timer_create(scan_poll, 500, NULL);
    refresh_scan_btn();
}
static void scan_btn_cb(lv_event_t *e) { (void)e; do_scan(); }

/* ---- connect ---- */
static void connect_started(const char *ssid, int is_open) {
    N.connecting = 1;
    N.connecting_open = is_open;
    N.connected = 0;
    N.connected_ssid[0] = '\0';
    N.connected_ip[0] = '\0';
    snprintf(N.connecting_ssid, sizeof N.connecting_ssid, "%s", ssid);
    net_row_refresh();
    if(N.conn_lbl) lv_label_set_text(N.conn_lbl, "Connecting...");
    if(N.conn_btn) lv_obj_add_state(N.conn_btn, LV_STATE_DISABLED);
    if(N.psk_ta) lv_obj_add_state(N.psk_ta, LV_STATE_DISABLED);
    if(N.eye_btn) lv_obj_add_state(N.eye_btn, LV_STATE_DISABLED);
    if(N.cc_dd) lv_obj_add_state(N.cc_dd, LV_STATE_DISABLED);
    if(N.kb) lv_obj_add_flag(N.kb, LV_OBJ_FLAG_HIDDEN);
    update_actions();
    refresh_scan_btn();
}

static void connect_restore_controls(void) {
    N.connecting = 0;
    N.connecting_open = 0;
    if(N.conn_lbl) lv_label_set_text(N.conn_lbl, "Connect");
    if(N.conn_btn) lv_obj_clear_state(N.conn_btn, LV_STATE_DISABLED);
    if(N.psk_ta) lv_obj_clear_state(N.psk_ta, LV_STATE_DISABLED);
    if(N.eye_btn) lv_obj_clear_state(N.eye_btn, LV_STATE_DISABLED);
    if(N.cc_dd) lv_obj_clear_state(N.cc_dd, LV_STATE_DISABLED);
    refresh_scan_btn();
}

static void connect_ok(const char *ip) {
    connect_restore_controls();
    N.connected = 1;
    snprintf(N.connected_ssid, sizeof N.connected_ssid, "%s", N.connecting_ssid);
    snprintf(N.connected_ip, sizeof N.connected_ip, "%s", (ip && *ip) ? ip : "online");
    net_row_refresh();
    status_base();
    show_form(0);
}

static void connect_fail(int kind, const char *msg) {
    int was_open = N.connecting_open;
    connect_restore_controls();
    N.connected = 0;
    N.connected_ssid[0] = '\0';
    N.connected_ip[0] = '\0';
    net_row_refresh();
    set_status(kind, "%s", msg);
    if(was_open) show_form(1);
    else update_actions();
}

static void connect_poll(lv_timer_t *t) {
    int st;
    pid_t r = (N.connect_pid > 0) ? waitpid(N.connect_pid, &st, WNOHANG) : -1;
    if(r == N.connect_pid || r < 0) {
        char buf[128] = "";
        N.connect_pid = 0;
        lv_timer_del(t);
        N.connect_timer = NULL;
        (void)read_file_small(STATUS_FILE, buf, sizeof buf);
        if(strncmp(buf, "ok", 2) == 0) {
            char *ip = buf + 2;
            while(*ip == ' ') ip++;
            char *nl = strchr(ip, '\n');
            if(nl) *nl = '\0';
            char *cr = strchr(ip, '\r');
            if(cr) *cr = '\0';
            connect_ok(ip);
        } else if(strncmp(buf, "fail need-country", 17) == 0) {
            if(N.cc_wrap) {
                lv_obj_clear_flag(N.cc_wrap, LV_OBJ_FLAG_HIDDEN);
                lv_obj_scroll_to_view(N.cc_wrap, LV_ANIM_OFF);
            }
            connect_fail(STATUS_WARN, "This network needs a country selected. Pick one, "
                         "then tap Connect again.");
        } else if(strncmp(buf, "fail auth", 9) == 0) {
            connect_fail(STATUS_ERR, N.connecting_open
                         ? "Couldn't join this open network. Try again."
                         : "Couldn't connect. Check the password.");
        } else if(strncmp(buf, "fail no-interface", 17) == 0) {
            connect_fail(STATUS_ERR, "Wi-Fi hardware not found.");
        } else if(strncmp(buf, "fail wpa-init", 13) == 0) {
            connect_fail(STATUS_ERR, "Couldn't start Wi-Fi. Try again.");
        } else if(strncmp(buf, "fail dhcp", 9) == 0) {
            connect_fail(STATUS_ERR, "Couldn't get an address from this network. Try again.");
        } else {
            connect_fail(STATUS_ERR, "Couldn't connect. Try again.");
        }
        return;
    }
    if(++N.connect_ticks > 180) {  /* ~90s: matches backend lock/association/DHCP waits */
        if(N.connect_pid > 0) {
            kill(N.connect_pid, SIGTERM);
            int ws;
            (void)waitpid(N.connect_pid, &ws, 0);
            N.connect_pid = 0;
        }
        lv_timer_del(t);
        N.connect_timer = NULL;
        connect_fail(STATUS_ERR, "Connection timed out. Try again.");
    }
}

static void connect_start(const char *ssid, const char *psk, int is_open) {
    /* If the region selector is showing and a real region is picked (index 0 is
     * the "Select your region" sentinel), persist the country first (fast,
     * finishes before connect) so this attempt can use 5GHz/DFS. */
    if(N.cc_wrap && !lv_obj_has_flag(N.cc_wrap, LV_OBJ_FLAG_HIDDEN) && prp_net_present()
       && lv_dropdown_get_selected(N.cc_dd) > 0) {
        char sel[64], cc[3];
        lv_dropdown_get_selected_str(N.cc_dd, sel, sizeof sel);
        cc[0] = sel[0]; cc[1] = sel[1]; cc[2] = '\0';
        pid_t p = spawn_prpnet("set-country", cc, NULL);
        if(p > 0) { int st; (void)waitpid(p, &st, 0); }
    }

    connect_started(ssid, is_open);
    set_status(STATUS_DIM, "Connecting to %s...", ssid);
    if(!prp_net_present()) {
        connect_ok("simulated");
        return;
    }
    (void)unlink(STATUS_FILE);
    N.connect_pid = spawn_prpnet("connect", ssid, psk);
    if(N.connect_pid <= 0) {
        connect_fail(STATUS_ERR, "Couldn't start the connection. Try again.");
        return;
    }
    N.connect_ticks = 0;
    N.connect_timer = lv_timer_create(connect_poll, 500, NULL);
}

static void connect_btn_cb(lv_event_t *e) {
    (void)e;
    if(N.connecting) return;
    if(N.sel < 0 || N.sel >= N.net_count) {
        set_status(STATUS_ERR, "Pick a network first.");
        return;
    }
    char ssid[NET_SSID_LEN];
    snprintf(ssid, sizeof ssid, "%s", N.ssids[N.sel]);
    int is_open = N.security[N.sel] == NET_SEC_OPEN;
    const char *psk = (!is_open && N.psk_ta) ? lv_textarea_get_text(N.psk_ta) : "";
    size_t plen = strlen(psk);
    if(plen > 0 && plen < 8) {
        set_status(STATUS_ERR, "Wi-Fi passwords are at least 8 characters. "
                   "Leave blank for open networks.");
        return;
    }
    connect_start(ssid, psk, is_open);
}

/* ---- teardown ---- */
static void net_close(void) {
    if(N.scan_timer) { lv_timer_del(N.scan_timer); N.scan_timer = NULL; }
    if(N.connect_timer) { lv_timer_del(N.connect_timer); N.connect_timer = NULL; }
    if(N.scan_pid > 0) {
        kill(N.scan_pid, SIGTERM);
        int st;
        (void)waitpid(N.scan_pid, &st, 0);
        N.scan_pid = 0;
    }
    if(N.connect_pid > 0) {
        kill(N.connect_pid, SIGTERM);
        int st;
        (void)waitpid(N.connect_pid, &st, 0);
        N.connect_pid = 0;
    }
    N.connecting = 0;
    N.connecting_open = 0;
    N.form_open = 0;
    if(N.overlay) { lv_obj_del(N.overlay); N.overlay = NULL; }
    N.scan_btn = N.scan_btn_lbl = N.net_list = NULL;
    memset(N.row, 0, sizeof N.row);
    memset(N.row_name, 0, sizeof N.row_name);
    memset(N.row_note, 0, sizeof N.row_note);
    N.psk_wrap = N.psk_ta = N.eye_btn = N.eye_lbl = NULL;
    N.cc_wrap = N.cc_dd = NULL;
    N.conn_btn = N.conn_lbl = NULL;
    N.status_lbl = N.back_btn = N.back_lbl = N.kb = NULL;
}
static void back_cb(lv_event_t *e) { (void)e; net_close(); }

void prp_net_ui_show(int screen_w, int screen_h, int scale_pct, const char *mock_ssids) {
    if(N.overlay) return;
    N.w = screen_w; N.h = screen_h; N.scale = clampi(scale_pct, 50, 200);
    N.mock_ssids = mock_ssids;
    const int margin = clampi((N.h / 30) * N.scale / 100, 14, 64);
    const int gap = clampi((N.h / 56) * N.scale / 100, 8, 28);
    int large = (N.h >= 1400 || N.w >= 800 || N.scale >= 125);
    N.f_title = large ? &pk_serif_44 : &pk_serif_30;
    N.f_body = large ? &pk_mono_20 : &pk_mono_16;
    N.f_small = &pk_mono_16;
    N.f_symbol = large ? &lv_font_montserrat_20 : &lv_font_montserrat_16;
    N.row_h = clampi(N.h / 18, 44, 80);
    N.sel = -1;
    N.net_count = 0;
    N.form_open = 0;
    N.connecting = 0;
    N.connecting_open = 0;
    N.pass_hidden = 1;
    N.status_kind = STATUS_DIM;
    memset(N.signals, 0, sizeof N.signals);
    memset(N.security, 0, sizeof N.security);
    memset(N.row, 0, sizeof N.row);
    memset(N.row_name, 0, sizeof N.row_name);
    memset(N.row_note, 0, sizeof N.row_note);

    lv_obj_t *scr = lv_scr_act();
    N.overlay = lv_obj_create(scr);
    lv_obj_set_size(N.overlay, N.w, N.h);
    lv_obj_center(N.overlay);
    lv_obj_set_style_bg_color(N.overlay, lv_color_hex(PK_BG), 0);
    lv_obj_set_style_bg_opa(N.overlay, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(N.overlay, 0, 0);
    lv_obj_set_style_radius(N.overlay, 0, 0);
    lv_obj_set_style_pad_all(N.overlay, margin, 0);
    lv_obj_set_style_pad_row(N.overlay, gap, 0);
    lv_obj_set_flex_flow(N.overlay, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(N.overlay, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(N.overlay, LV_SCROLLBAR_MODE_AUTO);

    mk_label(N.overlay, "Recovery", N.f_small, PK_DIM);
    mk_label(N.overlay, "Connect to Wi-Fi", N.f_title, PK_CREAM);

    lv_obj_t *net_head = lv_obj_create(N.overlay);
    lv_obj_set_width(net_head, lv_pct(100));
    lv_obj_set_height(net_head, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(net_head, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(net_head, 0, 0);
    lv_obj_set_style_radius(net_head, 0, 0);
    lv_obj_set_style_pad_all(net_head, 0, 0);
    lv_obj_set_flex_flow(net_head, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(net_head, LV_FLEX_ALIGN_SPACE_BETWEEN,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(net_head, LV_OBJ_FLAG_SCROLLABLE);
    mk_label(net_head, "Wi-Fi networks", N.f_small, PK_DIM);
    N.scan_btn = lv_btn_create(net_head);
    lv_obj_set_height(N.scan_btn, clampi(N.h / 22, 44, 80));
    lv_obj_set_width(N.scan_btn, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_hor(N.scan_btn, 12, 0);
    lv_obj_set_style_pad_ver(N.scan_btn, 0, 0);
    N.scan_btn_lbl = mk_label(N.scan_btn, "Scan again", N.f_small, PK_CREAM);
    lv_obj_center(N.scan_btn_lbl);
    style_btn(N.scan_btn, N.scan_btn_lbl, 0);
    lv_obj_set_style_text_color(N.scan_btn_lbl, lv_color_hex(PK_CREAM), 0);
    lv_obj_add_event_cb(N.scan_btn, scan_btn_cb, LV_EVENT_CLICKED, NULL);

    N.net_list = lv_obj_create(N.overlay);
    lv_obj_set_width(N.net_list, lv_pct(100));
    lv_obj_set_height(N.net_list, N.row_h);
    lv_obj_set_style_bg_opa(N.net_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(N.net_list, 0, 0);
    lv_obj_set_style_radius(N.net_list, 0, 0);
    lv_obj_set_style_pad_all(N.net_list, 0, 0);
    lv_obj_set_style_pad_row(N.net_list, 0, 0);
    lv_obj_set_flex_flow(N.net_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(N.net_list, LV_DIR_NONE);
    lv_obj_set_scrollbar_mode(N.net_list, LV_SCROLLBAR_MODE_OFF);

    N.psk_wrap = field_box(N.overlay, "Password");
    lv_obj_add_flag(N.psk_wrap, LV_OBJ_FLAG_HIDDEN);
    lv_obj_t *psk_row = lv_obj_create(N.psk_wrap);
    lv_obj_set_width(psk_row, lv_pct(100));
    lv_obj_set_height(psk_row, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(psk_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(psk_row, 0, 0);
    lv_obj_set_style_radius(psk_row, 0, 0);
    lv_obj_set_style_pad_all(psk_row, 0, 0);
    lv_obj_set_style_pad_column(psk_row, 8, 0);
    lv_obj_set_flex_flow(psk_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(psk_row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(psk_row, LV_OBJ_FLAG_SCROLLABLE);

    N.psk_ta = lv_textarea_create(psk_row);
    lv_textarea_set_one_line(N.psk_ta, true);
    lv_textarea_set_password_mode(N.psk_ta, true);
    lv_textarea_set_placeholder_text(N.psk_ta, "Leave blank if open network");
    lv_obj_set_flex_grow(N.psk_ta, 1);
    lv_obj_set_height(N.psk_ta, N.row_h);
    lv_obj_set_style_text_font(N.psk_ta, N.f_body, 0);
    lv_obj_add_event_cb(N.psk_ta, ta_event_cb, LV_EVENT_FOCUSED, NULL);
    lv_obj_add_event_cb(N.psk_ta, ta_event_cb, LV_EVENT_DEFOCUSED, NULL);
    lv_obj_add_event_cb(N.psk_ta, ta_event_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(N.psk_ta, ta_event_cb, LV_EVENT_VALUE_CHANGED, NULL);

    N.eye_btn = lv_btn_create(psk_row);
    lv_obj_set_width(N.eye_btn, clampi(N.w / 7, 68, 120));
    lv_obj_set_height(N.eye_btn, N.row_h);
    N.eye_lbl = mk_label(N.eye_btn, "Show", N.f_small, PK_CREAM);
    lv_obj_center(N.eye_lbl);
    style_btn(N.eye_btn, N.eye_lbl, 0);
    lv_obj_set_style_text_color(N.eye_lbl, lv_color_hex(PK_CREAM), 0);
    lv_obj_add_event_cb(N.eye_btn, eye_cb, LV_EVENT_CLICKED, NULL);

    /* Region selector. Hidden until a connect reports need-country (5GHz/DFS
     * channels can't transmit without a regulatory domain, so the radio
     * associates but DHCP never completes). Then reveal label + dropdown
     * together and ask for the region instead of blaming the password. */
    N.cc_wrap = field_box(N.overlay, "Country");
    N.cc_dd = lv_dropdown_create(N.cc_wrap);
    lv_dropdown_set_options(N.cc_dd, COUNTRY_OPTS);
    lv_obj_set_width(N.cc_dd, lv_pct(100));
    lv_obj_set_style_text_font(N.cc_dd, N.f_body, 0);
    lv_obj_set_style_text_font(N.cc_dd, N.f_symbol, LV_PART_INDICATOR);
    lv_obj_add_event_cb(N.cc_dd, cc_event_cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_flag(N.cc_wrap, LV_OBJ_FLAG_HIDDEN);

    N.conn_btn = lv_btn_create(N.overlay);
    lv_obj_set_width(N.conn_btn, lv_pct(100));
    lv_obj_set_height(N.conn_btn, clampi(N.h / 14, 60, 130));
    N.conn_lbl = mk_label(N.conn_btn, "Connect", N.f_body, PK_CREAM);
    lv_obj_center(N.conn_lbl);
    style_btn(N.conn_btn, N.conn_lbl, 1);
    lv_obj_add_event_cb(N.conn_btn, connect_btn_cb, LV_EVENT_CLICKED, NULL);

    N.status_lbl = mk_label(N.overlay, "", N.f_small, PK_DIM);
    lv_obj_set_width(N.status_lbl, lv_pct(100));
    lv_label_set_long_mode(N.status_lbl, LV_LABEL_LONG_WRAP);

    /* Flexible gap keeps the exit action at the bottom on the sparse list view
     * and collapses to nothing once the form fills the screen. */
    lv_obj_t *sp = lv_obj_create(N.overlay);
    lv_obj_set_width(sp, 1);
    lv_obj_set_height(sp, 1);
    lv_obj_set_flex_grow(sp, 1);
    lv_obj_set_style_bg_opa(sp, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(sp, 0, 0);
    lv_obj_set_style_pad_all(sp, 0, 0);
    lv_obj_clear_flag(sp, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(sp, LV_OBJ_FLAG_CLICKABLE);

    N.back_btn = lv_btn_create(N.overlay);
    lv_obj_set_width(N.back_btn, lv_pct(100));
    lv_obj_set_height(N.back_btn, clampi(N.h / 16, 52, 110));
    N.back_lbl = mk_label(N.back_btn, "Back", N.f_body, PK_DIM);
    lv_obj_center(N.back_lbl);
    style_btn(N.back_btn, N.back_lbl, 0);
    lv_obj_add_event_cb(N.back_btn, back_cb, LV_EVENT_CLICKED, NULL);

    /* Shared on-screen keyboard, floats over the content until a field focuses. */
    N.kb = lv_keyboard_create(N.overlay);
    lv_obj_add_flag(N.kb, LV_OBJ_FLAG_FLOATING);
    lv_obj_set_size(N.kb, N.w, clampi(N.h * 2 / 5, 180, 520));
    lv_obj_align(N.kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_add_flag(N.kb, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(N.kb, kb_event_cb, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(N.kb, kb_event_cb, LV_EVENT_CANCEL, NULL);

    show_form(0);
    status_base();
    refresh_scan_btn();

    /* Kick off a scan immediately on open. */
    do_scan();
}
