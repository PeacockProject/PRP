#ifndef PRP_TERM_H
#define PRP_TERM_H

// A small VT100 screen: feed it what a program prints, read back rows of text.
// Plain ASCII, no colours. Enough for a shell, less, top and vi.

#include <stdbool.h>
#include <stddef.h>

#define PRP_TERM_MAX_COLS 120
#define PRP_TERM_MAX_ROWS 80
#define PRP_TERM_HISTORY 500

typedef struct {
    int cols, rows;
    int cx, cy;                 // cursor
    bool wrap;                  // the next character starts a new line
    int top, bottom;            // scrolling region, inclusive
    int saved_x, saved_y;
    int state;
    int params[8], n_params;
    bool private_mode;
    char cell[PRP_TERM_MAX_ROWS][PRP_TERM_MAX_COLS + 1];
    char history[PRP_TERM_HISTORY][PRP_TERM_MAX_COLS + 1];  // ring of rows that scrolled away
    int hist_next, hist_len;
    // Called when a program asks the terminal a question, such as the cursor position.
    void (*reply)(const char *s, size_t n);
} prp_term_t;

void prp_term_init(prp_term_t *t, int cols, int rows);
void prp_term_feed(prp_term_t *t, const char *s, size_t n);
// Row to show when the view is scrolled back by `back` rows.
const char *prp_term_row(const prp_term_t *t, int row, int back);

#endif
