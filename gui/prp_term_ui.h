#ifndef PRP_TERM_UI_H
#define PRP_TERM_UI_H

// Full-screen terminal with its own keyboard, running a shell. For devices without a
// text console (/dev/tty1), and for the many phones that have no keyboard either way.
void prp_term_ui_show(int screen_w, int screen_h);

#endif
