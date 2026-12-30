// Host-side tests for the recovery terminal. See test-term.sh.
#include "../gui/prp_term.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int pass, fail;
static prp_term_t t;
static char answer[64];
static void reply(const char *s, size_t n) { memcpy(answer, s, n); answer[n] = 0; }
static void feed(const char *s) { prp_term_feed(&t, s, strlen(s)); }
static void start(void) { t.reply = reply; prp_term_init(&t, 10, 4); }
static void row(const char *what, int y, int back, const char *want) {
    char got[PRP_TERM_MAX_COLS + 1];
    strcpy(got, prp_term_row(&t, y, back));
    for(int i = (int)strlen(got); i > 0 && got[i - 1] == ' '; i--) got[i - 1] = 0;
    if(strcmp(got, want) == 0) pass++;
    else { fail++; printf("FAIL: %s: want [%s], got [%s]\n", what, want, got); }
}
static void check(const char *what, int ok) { if(ok) pass++; else { fail++; printf("FAIL: %s\n", what); } }

int main(void) {
    start(); feed("ab\r\ncd"); row("lines", 0, 0, "ab"); row("lines", 1, 0, "cd");
    start(); feed("0123456789"); check("wrap waits", t.cy == 0); feed("x"); row("wrap", 1, 0, "x");
    start(); feed("0123456789\r\nz"); row("no empty line after a full one", 1, 0, "z");
    start(); feed("abc\b\b\x1b[J"); row("backspace and erase, as the shell edits", 0, 0, "a");
    start(); feed("1\r\n2\r\n3\r\n4\r\n5\r\n6"); row("scroll", 0, 0, "3"); row("history", 0, 2, "1");
    row("history joins the screen", 2, 2, "3"); row("back too far", 0, 99, "1");
    start(); feed("\x1b[31;1mred\x1b[0m!"); row("colours are dropped", 0, 0, "red!");
    start(); feed("\x1b]0;title\x07ok\x1b]2;x\x1b\\!"); row("titles are dropped", 0, 0, "ok!");
    start(); feed("\x1b[3;4HX\x1b[6n"); row("move", 2, 0, "   X"); check("cursor report", !strcmp(answer, "\x1b[3;5R"));
    start(); feed("abcdef\x1b[3G\x1b[2P"); row("delete characters", 0, 0, "abef");
    start(); feed("abc\x1b[1G\x1b[2@"); row("insert characters", 0, 0, "  abc");
    start(); feed("a\r\nb\r\nc\r\nd\x1b[2;3r\x1b[3;1H\nX"); row("region keeps the top", 0, 0, "a");
    row("region scrolls", 1, 0, "c"); row("region", 2, 0, "X"); row("region keeps the bottom", 3, 0, "d");
    start(); feed("a\r\nb\r\nc\x1b[2;1H\x1b[M"); row("delete line", 1, 0, "c"); check("not in history", t.hist_len == 0);
    start(); feed("a\r\nb\x1b[1;1H\x1b[L"); row("insert line", 1, 0, "a");
    start(); feed("\xc3\xa7""a"); row("other alphabets", 0, 0, "?a");
    srand(1);   // no input may write outside the screen
    static const char pool[] = "\x1b\x1b\x1b[[[;;0123456789999ABCDEFGHJKLMPSTXrdhlnsu@`?()78Mc\r\n\b\t ab";
    for(int r = 0; r < 3000; r++) {
        prp_term_init(&t, 10 + rand() % 111, 4 + rand() % 77);
        char s[600];
        for(size_t i = 0; i < sizeof(s); i++) s[i] = r % 4 ? pool[(size_t)rand() % (sizeof(pool) - 1)] : (char)rand();
        prp_term_feed(&t, s, sizeof(s));
        int ok = t.cx >= 0 && t.cx < t.cols && t.cy >= 0 && t.cy < t.rows;
        for(int y = 0; y < t.rows; y++) ok &= (int)strlen(prp_term_row(&t, y, 0)) == t.cols;
        if(!ok) { check("random input", 0); break; }
    }
    check("random input", 1);
    printf("\nterminal tests: %d passed, %d failed\n", pass, fail);
    return fail != 0;
}
