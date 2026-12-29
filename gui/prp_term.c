#include "prp_term.h"

#include <stdio.h>
#include <string.h>

enum { GROUND, ESC, CSI, OSC, OSC_ESC, CHARSET };

static int clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

static void blank(prp_term_t *t, int row, int from, int to) {
    for(int x = from; x < to; x++) t->cell[row][x] = ' ';
    t->cell[row][t->cols] = '\0';
}

void prp_term_init(prp_term_t *t, int cols, int rows) {
    void (*reply)(const char *, size_t) = t->reply;
    memset(t, 0, sizeof(*t));
    t->reply = reply;
    t->cols = clampi(cols, 10, PRP_TERM_MAX_COLS);
    t->rows = clampi(rows, 4, PRP_TERM_MAX_ROWS);
    t->bottom = t->rows - 1;
    for(int y = 0; y < t->rows; y++) blank(t, y, 0, t->cols);
}

static void scroll_up(prp_term_t *t, int from, int n) {
    n = clampi(n, 0, t->bottom - from + 1);
    for(int i = 0; i < n; i++) {
        if(from == 0) {
            memcpy(t->history[t->hist_next], t->cell[0], sizeof(t->cell[0]));
            t->hist_next = (t->hist_next + 1) % PRP_TERM_HISTORY;
            if(t->hist_len < PRP_TERM_HISTORY) t->hist_len++;
        }
        memmove(t->cell[from], t->cell[from + 1], (size_t)(t->bottom - from) * sizeof(t->cell[0]));
        blank(t, t->bottom, 0, t->cols);
    }
}

static void scroll_down(prp_term_t *t, int from, int n) {
    n = clampi(n, 0, t->bottom - from + 1);
    for(int i = 0; i < n; i++) {
        memmove(t->cell[from + 1], t->cell[from], (size_t)(t->bottom - from) * sizeof(t->cell[0]));
        blank(t, from, 0, t->cols);
    }
}

static void line_down(prp_term_t *t) {
    t->wrap = false;
    if(t->cy == t->bottom) scroll_up(t, t->top, 1);
    else if(t->cy < t->rows - 1) t->cy++;
}

static void put(prp_term_t *t, char c) {
    if(t->wrap) { t->cx = 0; line_down(t); }
    t->cell[t->cy][t->cx] = c;
    if(t->cx == t->cols - 1) t->wrap = true;
    else t->cx++;
}

static void move_to(prp_term_t *t, int x, int y) {
    t->cx = clampi(x, 0, t->cols - 1);
    t->cy = clampi(y, 0, t->rows - 1);
    t->wrap = false;
}

static void csi(prp_term_t *t, char c) {
    const int p0 = t->params[0], p1 = t->params[1];
    const int n = p0 > 0 ? p0 : 1;
    char *row = t->cell[t->cy];
    switch(c) {
        case 'A': move_to(t, t->cx, t->cy - n); break;
        case 'B': case 'e': move_to(t, t->cx, t->cy + n); break;
        case 'C': case 'a': move_to(t, t->cx + n, t->cy); break;
        case 'D': move_to(t, t->cx - n, t->cy); break;
        case 'E': move_to(t, 0, t->cy + n); break;
        case 'F': move_to(t, 0, t->cy - n); break;
        case 'G': case '`': move_to(t, n - 1, t->cy); break;
        case 'd': move_to(t, t->cx, n - 1); break;
        case 'H': case 'f': move_to(t, (p1 > 0 ? p1 : 1) - 1, n - 1); break;
        case 'J':
            if(p0 == 0) blank(t, t->cy, t->cx, t->cols);
            if(p0 == 1) blank(t, t->cy, 0, t->cx + 1);
            for(int y = 0; y < t->rows; y++)
                if(p0 >= 2 || (p0 == 0 && y > t->cy) || (p0 == 1 && y < t->cy)) blank(t, y, 0, t->cols);
            break;
        case 'K':
            blank(t, t->cy, p0 == 0 ? t->cx : 0, p0 == 1 ? t->cx + 1 : t->cols);
            break;
        case 'L': if(t->cy >= t->top && t->cy <= t->bottom) scroll_down(t, t->cy, n); break;
        case 'M':
            if(t->cy >= t->top && t->cy <= t->bottom) {
                // Deleted lines are gone, they do not belong in the history.
                const int len = t->hist_len, next = t->hist_next;
                scroll_up(t, t->cy, n);
                t->hist_len = len;
                t->hist_next = next;
            }
            break;
        case 'P': {
            const int k = clampi(n, 0, t->cols - t->cx);
            memmove(row + t->cx, row + t->cx + k, (size_t)(t->cols - t->cx - k));
            blank(t, t->cy, t->cols - k, t->cols);
            break;
        }
        case '@': {
            const int k = clampi(n, 0, t->cols - t->cx);
            memmove(row + t->cx + k, row + t->cx, (size_t)(t->cols - t->cx - k));
            blank(t, t->cy, t->cx, t->cx + k);
            break;
        }
        case 'X': blank(t, t->cy, t->cx, clampi(t->cx + n, 0, t->cols)); break;
        case 'S': scroll_up(t, t->top, n); break;
        case 'T': scroll_down(t, t->top, n); break;
        case 'r': {
            const int top = n - 1, bottom = (p1 > 0 ? p1 : t->rows) - 1;
            if(!t->private_mode && top < bottom && bottom < t->rows) {
                t->top = top;
                t->bottom = bottom;
                move_to(t, 0, 0);
            }
            break;
        }
        case 's': t->saved_x = t->cx; t->saved_y = t->cy; break;
        case 'u': move_to(t, t->saved_x, t->saved_y); break;
        case 'n':
            if(t->reply && p0 == 6) {
                char s[32];
                const int len = snprintf(s, sizeof(s), "\x1b[%d;%dR", t->cy + 1, t->cx + 1);
                t->reply(s, (size_t)len);
            }
            break;
        case 'h': case 'l':
            if(t->private_mode && (p0 == 1049 || p0 == 47))   // full-screen programs
                for(int y = 0; y < t->rows; y++) blank(t, y, 0, t->cols);
            break;
        default: break;   // colours and everything else
    }
}

static void escape(prp_term_t *t, char c) {
    t->state = GROUND;
    switch(c) {
        case '[':
            t->state = CSI;
            memset(t->params, 0, sizeof(t->params));
            t->n_params = 0;
            t->private_mode = false;
            break;
        case ']': case 'P': case '^': case '_': t->state = OSC; break;
        case '(': case ')': case '#': t->state = CHARSET; break;
        case '7': t->saved_x = t->cx; t->saved_y = t->cy; break;
        case '8': move_to(t, t->saved_x, t->saved_y); break;
        case 'D': line_down(t); break;
        case 'E': t->cx = 0; line_down(t); break;
        case 'M':
            if(t->cy == t->top) scroll_down(t, t->top, 1);
            else move_to(t, t->cx, t->cy - 1);
            break;
        case 'c': prp_term_init(t, t->cols, t->rows); break;
        default: break;
    }
}

void prp_term_feed(prp_term_t *t, const char *s, size_t n) {
    for(size_t i = 0; i < n; i++) {
        const unsigned char c = (unsigned char)s[i];
        if(t->state == OSC || t->state == OSC_ESC) {   // titles and the like
            if(c == 7 || (t->state == OSC_ESC && c == '\\')) t->state = GROUND;
            else t->state = c == 27 ? OSC_ESC : OSC;
            continue;
        }
        if(c == 27) { t->state = ESC; continue; }
        if(c < 32) {   // control characters work inside sequences too
            if(c == '\n' || c == 11 || c == 12) line_down(t);
            else if(c == '\r') { t->cx = 0; t->wrap = false; }
            else if(c == '\b') { if(t->cx > 0) t->cx--; t->wrap = false; }
            else if(c == '\t') move_to(t, (t->cx / 8 + 1) * 8, t->cy);
            continue;
        }
        switch(t->state) {
            case ESC: escape(t, (char)c); break;
            case CHARSET: t->state = GROUND; break;
            case CSI:
                if(c >= '0' && c <= '9') {
                    if(t->n_params == 0) t->n_params = 1;
                    int *p = &t->params[t->n_params - 1];
                    if(*p < 10000) *p = *p * 10 + (c - '0');
                } else if(c == ';') {
                    if(t->n_params == 0) t->n_params = 1;
                    if(t->n_params < 8) t->n_params++;
                } else if(c >= '<' && c <= '?') {
                    t->private_mode = true;
                } else if(c >= 0x40 && c < 0x7f) {
                    t->state = GROUND;
                    csi(t, (char)c);
                }
                break;
            default:
                if(c < 127) put(t, (char)c);
                else if(c >= 0xc0) put(t, '?');   // first byte of a UTF-8 character
                break;
        }
    }
}

const char *prp_term_row(const prp_term_t *t, int row, int back) {
    const int y = row - clampi(back, 0, t->hist_len);
    if(y >= 0) return t->cell[y];
    return t->history[(t->hist_next + y + PRP_TERM_HISTORY) % PRP_TERM_HISTORY];
}
