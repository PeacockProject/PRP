// prp_term_ui.c - terminal overlay (see prp_term_ui.h).
//
// The shell runs on a pseudo-terminal. A timer copies its output into prp_term and
// shows the result as one label per row. Drag the text to look at earlier output.

#include "prp_term_ui.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#define LV_CONF_INCLUDE_SIMPLE 1
#include "lvgl/lvgl.h"

#include "prp_term.h"
#include "prp_theme.h"

LV_FONT_DECLARE(pk_serif_30);
LV_FONT_DECLARE(pk_mono_16);
LV_FONT_DECLARE(pk_mono_20);

static struct {
    lv_obj_t *overlay, *screen, *cursor, *keys, *extra;
    lv_obj_t *row[PRP_TERM_MAX_ROWS];
    lv_timer_t *timer;
    int fd;
    pid_t pid;
    int cell_w, cell_h;
    int back, drag_from, drag_back;   // how far the view is scrolled back
    bool ctrl;
    prp_term_t term;
} T = {.fd = -1, .pid = -1};

// Keyboard. W(n) = n units wide; every row is 20 units.
#define W(n) ((lv_buttonmatrix_ctrl_t)(n))
#define MODE(n) ((lv_buttonmatrix_ctrl_t)((n) | LV_BUTTONMATRIX_CTRL_CLICK_TRIG | LV_BUTTONMATRIX_CTRL_NO_REPEAT))
#define R10 W(2), W(2), W(2), W(2), W(2), W(2), W(2), W(2), W(2), W(2)
#define BKSP LV_SYMBOL_BACKSPACE
#define ENTER LV_SYMBOL_NEW_LINE
#define SHIFT LV_SYMBOL_UP " "

static const char *const map_lower[] = {
    "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "\n",
    "q", "w", "e", "r", "t", "y", "u", "i", "o", "p", "\n",
    "a", "s", "d", "f", "g", "h", "j", "k", "l", "\n",
    SHIFT, "z", "x", "c", "v", "b", "n", "m", BKSP, "\n",
    "#+=", "/", "-", " ", ".", "|", ENTER, ""};
static const char *const map_upper[] = {
    "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "\n",
    "Q", "W", "E", "R", "T", "Y", "U", "I", "O", "P", "\n",
    "A", "S", "D", "F", "G", "H", "J", "K", "L", "\n",
    SHIFT, "Z", "X", "C", "V", "B", "N", "M", BKSP, "\n",
    "#+=", "/", "-", " ", ".", "|", ENTER, ""};
static const char *const map_symbols[] = {
    "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "\n",
    "!", "@", "#", "$", "%", "^", "&", "*", "(", ")", "\n",
    "_", "+", "=", "[", "]", "{", "}", "<", ">", "\n",
    "abc", "\\", "`", "~", "'", "\"", ":", ";", BKSP, "\n",
    "abc", "/", "?", " ", ",", "|", ENTER, ""};
static const lv_buttonmatrix_ctrl_t map_ctrl[] = {
    R10, R10, W(2), W(2), W(2), W(2), W(2), W(2), W(2), W(2), W(2),
    MODE(3), W(2), W(2), W(2), W(2), W(2), W(2), W(2), W(3),
    MODE(3), W(2), W(2), W(6), W(2), W(2), W(3)};

static const char *const map_extra[] = {
    "Esc", "Tab", "Ctrl", LV_SYMBOL_LEFT, LV_SYMBOL_UP, LV_SYMBOL_DOWN, LV_SYMBOL_RIGHT, ""};
#define EXTRA_CTRL 2

static void type_in(const char *s, size_t n) {
    if(T.fd >= 0 && write(T.fd, s, n) < 0 && errno != EAGAIN) fprintf(stderr, "prp-gui: terminal write failed\n");
}

static void set_ctrl(bool on) {
    T.ctrl = on;
    if(on) lv_buttonmatrix_set_button_ctrl(T.extra, EXTRA_CTRL, LV_BUTTONMATRIX_CTRL_CHECKED);
    else lv_buttonmatrix_clear_button_ctrl(T.extra, EXTRA_CTRL, LV_BUTTONMATRIX_CTRL_CHECKED);
}

static void redraw(void) {
    if(T.back > T.term.hist_len) T.back = T.term.hist_len;
    for(int y = 0; y < T.term.rows; y++) {
        const char *text = prp_term_row(&T.term, y, T.back);
        if(strcmp(lv_label_get_text(T.row[y]), text) != 0) lv_label_set_text(T.row[y], text);
    }
    lv_obj_set_pos(T.cursor, T.term.cx * T.cell_w, (T.term.cy + T.back) * T.cell_h);
}

static void set_keys(const char *const *map) {
    lv_buttonmatrix_set_map(T.keys, map);
    lv_buttonmatrix_set_ctrl_map(T.keys, map_ctrl);
}

static void key_cb(lv_event_t *e) {
    lv_obj_t *m = lv_event_get_target_obj(e);
    const uint32_t id = lv_buttonmatrix_get_selected_button(m);
    if(id == LV_BUTTONMATRIX_BUTTON_NONE) return;
    const char *k = lv_buttonmatrix_get_button_text(m, id);
    if(!k) return;
    if(T.back) { T.back = 0; redraw(); }

    if(strcmp(k, "Ctrl") == 0) { set_ctrl(!T.ctrl); return; }
    if(strcmp(k, SHIFT) == 0) {
        set_keys(lv_buttonmatrix_get_map(m) == map_lower ? map_upper : map_lower);
        return;
    }
    if(strcmp(k, "#+=") == 0) { set_keys(map_symbols); return; }
    if(strcmp(k, "abc") == 0) { set_keys(map_lower); return; }

    char one[2] = {k[0], 0};
    const char *out = one;
    if(strcmp(k, "Esc") == 0) out = "\x1b";
    else if(strcmp(k, "Tab") == 0) out = "\t";
    else if(strcmp(k, BKSP) == 0) out = "\x7f";
    else if(strcmp(k, ENTER) == 0) out = "\r";
    else if(strcmp(k, LV_SYMBOL_UP) == 0) out = "\x1b[A";
    else if(strcmp(k, LV_SYMBOL_DOWN) == 0) out = "\x1b[B";
    else if(strcmp(k, LV_SYMBOL_RIGHT) == 0) out = "\x1b[C";
    else if(strcmp(k, LV_SYMBOL_LEFT) == 0) out = "\x1b[D";
    else if(T.ctrl && k[0] >= '@' && k[0] < 0x7f) one[0] = (char)(k[0] & 0x1f);
    type_in(out, strlen(out));
    if(T.ctrl) set_ctrl(false);
    // Like a phone keyboard: one capital, then back to small letters.
    if(m == T.keys && lv_buttonmatrix_get_map(m) == map_upper) set_keys(map_lower);
}

static void drag_cb(lv_event_t *e) {
    lv_indev_t *in = lv_indev_active();
    if(!in) return;
    lv_point_t p;
    lv_indev_get_point(in, &p);
    if(lv_event_get_code(e) == LV_EVENT_PRESSED) {
        T.drag_from = p.y;
        T.drag_back = T.back;
        return;
    }
    int back = T.drag_back + (p.y - T.drag_from) / T.cell_h;
    if(back < 0) back = 0;
    if(back > T.term.hist_len) back = T.term.hist_len;
    if(back != T.back) { T.back = back; redraw(); }
}

static void end_shell(void) {
    if(T.fd >= 0) close(T.fd);
    T.fd = -1;
    if(T.pid > 0) {
        // The shell leads its own session, so this also ends what it started.
        kill(-T.pid, SIGHUP);
        kill(-T.pid, SIGKILL);
        while(waitpid(T.pid, NULL, 0) < 0 && errno == EINTR) {}
    }
    T.pid = -1;
}

static void hide(void) {
    end_shell();
    if(T.timer) lv_timer_delete(T.timer);
    if(T.overlay) lv_obj_delete_async(T.overlay);   // can be called from one of its buttons
    T.timer = NULL;
    T.overlay = NULL;
}

static void close_cb(lv_event_t *e) { (void)e; hide(); }

static void poll_cb(lv_timer_t *timer) {
    (void)timer;
    char buf[4096];
    bool changed = false;
    for(int i = 0; i < 8; i++) {   // stay responsive when a program prints a lot
        const ssize_t n = read(T.fd, buf, sizeof(buf));
        if(n > 0) {
            prp_term_feed(&T.term, buf, (size_t)n);
            changed = true;
            continue;
        }
        if(n < 0 && (errno == EAGAIN || errno == EINTR)) break;
        hide();   // the shell ended
        return;
    }
    if(changed) redraw();
}

static bool start_shell(void) {
    const int master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
    const char *slave_name = NULL;
    if(master < 0 || grantpt(master) != 0 || unlockpt(master) != 0 || !(slave_name = ptsname(master))) {
        fprintf(stderr, "prp-gui: no pseudo-terminal: %s\n", strerror(errno));
        if(master >= 0) close(master);
        return false;
    }
    struct winsize ws = {.ws_col = (unsigned short)T.term.cols, .ws_row = (unsigned short)T.term.rows};
    // vt100: no colours, which prp_term would drop anyway.
    static char *const env[] = {
        "TERM=vt100", "HOME=/root", "PATH=/sbin:/bin:/usr/sbin:/usr/bin", "PS1=\\w # ", NULL};
    const pid_t pid = fork();
    if(pid < 0) { close(master); return false; }
    if(pid == 0) {
        setsid();
        const int slave = open(slave_name, O_RDWR);
        if(slave < 0) _exit(127);
        ioctl(slave, TIOCSCTTY, 0);
        ioctl(slave, TIOCSWINSZ, &ws);
        for(int i = 0; i < 3; i++) dup2(slave, i);
        for(int i = 3; i < 256; i++) close(i);   // the display, input and log files
        if(chdir("/root") != 0 && chdir("/") != 0) _exit(127);
        execle("/bin/sh", "-sh", (char *)NULL, env);
        _exit(127);
    }
    fcntl(master, F_SETFL, O_RDWR | O_NONBLOCK);
    T.fd = master;
    T.pid = pid;
    return true;
}

static lv_obj_t *plain(lv_obj_t *parent, int x, int y, int w, int h) {
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

static lv_obj_t *key_matrix(int y, int w, int h) {
    lv_obj_t *m = lv_buttonmatrix_create(T.overlay);
    lv_obj_set_pos(m, 0, y);
    lv_obj_set_size(m, w, h);
    lv_obj_set_style_bg_color(m, lv_color_hex(PK_PANEL), 0);
    lv_obj_set_style_bg_opa(m, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(m, 0, 0);
    lv_obj_set_style_radius(m, 0, 0);
    lv_obj_set_style_pad_all(m, 4, 0);
    lv_obj_set_style_pad_gap(m, 4, 0);
    lv_obj_set_style_bg_color(m, lv_color_hex(PK_LINE), LV_PART_ITEMS);
    lv_obj_set_style_bg_opa(m, LV_OPA_COVER, LV_PART_ITEMS);
    lv_obj_set_style_bg_color(m, lv_color_hex(PK_TEALDK), LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_set_style_bg_color(m, lv_color_hex(PK_TEALDK), LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_text_color(m, lv_color_hex(PK_CREAM), LV_PART_ITEMS);
    lv_obj_set_style_text_color(m, lv_color_hex(PK_TEAL), LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_text_font(m, &lv_font_montserrat_20, LV_PART_ITEMS);
    lv_obj_set_style_border_width(m, 0, LV_PART_ITEMS);
    lv_obj_set_style_shadow_width(m, 0, LV_PART_ITEMS);
    lv_obj_set_style_radius(m, 6, LV_PART_ITEMS);
    lv_obj_add_event_cb(m, key_cb, LV_EVENT_VALUE_CHANGED, NULL);
    return m;
}

void prp_term_ui_show(int w, int h) {
    if(T.overlay) return;
    const int bar = h / 18 < 48 ? 48 : h / 18, extra = h / 22 < 40 ? 40 : h / 22;
    const int keys = h * 30 / 100, pad = 8;
    const int view = h - bar - extra - keys;

    T.overlay = plain(lv_screen_active(), 0, 0, w, h);
    lv_obj_set_style_bg_color(T.overlay, lv_color_hex(PK_BG), 0);
    lv_obj_set_style_bg_opa(T.overlay, LV_OPA_COVER, 0);
    lv_obj_add_flag(T.overlay, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *title = lv_label_create(T.overlay);
    lv_label_set_text(title, "Terminal");
    lv_obj_set_style_text_font(title, &pk_serif_30, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(PK_CREAM), 0);
    lv_obj_set_pos(title, 16, (bar - lv_font_get_line_height(&pk_serif_30)) / 2);

    lv_obj_t *done = plain(T.overlay, w - 120, 0, 120, bar);
    lv_obj_add_flag(done, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(done, close_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *l = lv_label_create(done);
    lv_label_set_text(l, "Close");
    lv_obj_set_style_text_font(l, &pk_mono_20, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(PK_TEAL), 0);
    lv_obj_center(l);

    const lv_font_t *font = &pk_mono_16;
    T.cell_w = lv_font_get_glyph_width(font, 'M', 'M');
    T.cell_h = lv_font_get_line_height(font) + 2;
    T.term.reply = type_in;
    prp_term_init(&T.term, (w - 2 * pad) / T.cell_w, (view - pad) / T.cell_h);
    T.back = 0;
    T.ctrl = false;

    T.screen = plain(T.overlay, pad, bar, w - 2 * pad, view);
    lv_obj_add_flag(T.screen, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(T.screen, drag_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(T.screen, drag_cb, LV_EVENT_PRESSING, NULL);
    T.cursor = plain(T.screen, 0, 0, T.cell_w, T.cell_h);
    lv_obj_set_style_bg_color(T.cursor, lv_color_hex(PK_TEAL), 0);
    lv_obj_set_style_bg_opa(T.cursor, LV_OPA_60, 0);
    lv_obj_remove_flag(T.cursor, LV_OBJ_FLAG_CLICKABLE);
    for(int y = 0; y < T.term.rows; y++) {
        T.row[y] = lv_label_create(T.screen);
        lv_label_set_long_mode(T.row[y], LV_LABEL_LONG_MODE_CLIP);
        lv_obj_set_pos(T.row[y], 0, y * T.cell_h);
        lv_obj_set_size(T.row[y], w - 2 * pad, T.cell_h);
        lv_obj_set_style_text_font(T.row[y], font, 0);
        lv_obj_set_style_text_color(T.row[y], lv_color_hex(PK_CREAM), 0);
    }

    T.extra = key_matrix(bar + view, w, extra);
    lv_buttonmatrix_set_map(T.extra, map_extra);
    lv_buttonmatrix_set_button_ctrl(T.extra, EXTRA_CTRL, LV_BUTTONMATRIX_CTRL_NO_REPEAT);
    T.keys = key_matrix(bar + view + extra, w, keys);
    set_keys(map_lower);

    if(start_shell()) {
        T.timer = lv_timer_create(poll_cb, 20, NULL);
    } else {
        static const char msg[] = "Could not start a shell.\r\n";
        prp_term_feed(&T.term, msg, sizeof(msg) - 1);
    }
    redraw();
}
