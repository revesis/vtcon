/*
 * selftest.c - Regression tests for the VT parser and virtual screen (no console required)
 */
#include "vt.h"
#include <stdio.h>
#include <wchar.h>
#include <string.h>

static int fails;

static void row_text(const Vt *vt, int y, wchar_t *out, int cap)
{
    int x, n = 0;
    const VtScreen *s = vt->scr;
    for (x = 0; x < s->cols && n + 1 < cap; x++) {
        const VtCell *c = &s->cells[y * s->cols + x];
        if (c->w == 0) continue;
        out[n++] = c->ch ? c->ch : L' ';
    }
    out[n] = 0;
}

static void trim(wchar_t *s)
{
    size_t n = wcslen(s);
    while (n > 0 && s[n - 1] == L' ') s[--n] = 0;
}

static void check(const char *name, const wchar_t *got, const wchar_t *want)
{
    if (wcscmp(got, want) != 0) {
        fails++;
        printf("FAIL %-24s got=[%ls] want=[%ls]\n", name, got, want);
    } else {
        printf("ok   %s\n", name);
    }
}

static void check_int(const char *name, int got, int want)
{
    if (got != want) {
        fails++;
        printf("FAIL %-24s got=%d want=%d\n", name, got, want);
    } else {
        printf("ok   %s\n", name);
    }
}

int main(void)
{
    Vt vt;
    wchar_t buf[512];

    /* 1. Plain text + newline */
    vt_init(&vt, 20, 5);
    vt_feed(&vt, L"hello\r\nworld", -1);
    row_text(&vt, 0, buf, 512); trim(buf); check("plain text", buf, L"hello");
    row_text(&vt, 1, buf, 512); trim(buf); check("crlf", buf, L"world");

    /* 2. CUP absolute positioning */
    vt_reset(&vt);
    vt_feed(&vt, L"\x1b[3;5HX", -1);
    row_text(&vt, 2, buf, 512); trim(buf); check("CUP", buf, L"    X");
    check_int("CUP cursor.x", vt.cur.cx, 5);

    /* 3. SGR */
    {
        const VtCell *c;
        vt_reset(&vt);
        vt_feed(&vt, L"\x1b[1;31;42mR", -1);
        c = &vt.scr->cells[0];
        check_int("SGR fg", c->fg, 1);
        check_int("SGR bg", c->bg, 2);
        check_int("SGR bold", (c->flags & VT_BOLD) ? 1 : 0, 1);
        row_text(&vt, 0, buf, 512); trim(buf); check("SGR char", buf, L"R");
    }

    /* 4. 256-color / truecolor */
    vt_reset(&vt);
    vt_feed(&vt, L"\x1b[38;5;208mX", -1);
    check_int("SGR 256 fg", vt.scr->cells[0].fg, 208);
    vt_reset(&vt);
    vt_feed(&vt, L"\x1b[48;2;255;0;0mX", -1);
    check_int("SGR rgb bg", vt.scr->cells[0].bg, 196);

    /* 5. Wide characters occupy two columns */
    vt_reset(&vt);
    vt_feed(&vt, L"中文A", -1);
    check_int("wide cursor", vt.cur.cx, 5);
    check_int("wide leader", vt.scr->cells[0].w, 2);
    check_int("wide cont", vt.scr->cells[1].w, 0);
    check_int("wide next", vt.scr->cells[4].ch, L'A');

    /* 6. EL / ED */
    vt_reset(&vt);
    vt_feed(&vt, L"abcdef\x1b[1;4H\x1b[K", -1);
    row_text(&vt, 0, buf, 512); trim(buf); check("EL0", buf, L"abc");

    /* 7. Scroll region + LF */
    vt_reset(&vt);
    vt_feed(&vt, L"1\r\n2\r\n3\r\n4\r\n5", -1);
    vt_feed(&vt, L"\x1b[2;4r", -1);          /* scroll rows 2..4 */
    vt_feed(&vt, L"\x1b[4;1H\n", -1);        /* LF at bottom triggers scroll up */
    row_text(&vt, 0, buf, 512); trim(buf); check("scroll row0", buf, L"1");
    row_text(&vt, 1, buf, 512); trim(buf); check("scroll row1", buf, L"3");
    row_text(&vt, 2, buf, 512); trim(buf); check("scroll row2", buf, L"4");
    row_text(&vt, 3, buf, 512); trim(buf); check("scroll row3", buf, L"");

    /* 8. Alternate screen */
    vt_reset(&vt);
    vt_feed(&vt, L"main", -1);
    vt_feed(&vt, L"\x1b[?1049h", -1);
    check_int("alt active", vt.alt_active, 1);
    row_text(&vt, 0, buf, 512); trim(buf); check("alt empty", buf, L"");
    vt_feed(&vt, L"alt", -1);
    vt_feed(&vt, L"\x1b[?1049l", -1);
    check_int("alt off", vt.alt_active, 0);
    row_text(&vt, 0, buf, 512); trim(buf); check("main restored", buf, L"main");

    /* 9. DEC Special Graphics character set */
    vt_reset(&vt);
    vt_feed(&vt, L"\x1b(0lqk\x1b(B", -1);
    check_int("decs l", vt.scr->cells[0].ch, 0x250c);   /* ┌ */
    check_int("decs q", vt.scr->cells[1].ch, 0x2500);   /* ─ */
    check_int("decs k", vt.scr->cells[2].ch, 0x2510);   /* ┐ */

    /* 10. Autowrap */
    vt_reset(&vt);
    vt_feed(&vt, L"123456789012345678901", -1);   /* 20 columns */
    check_int("wrap row", vt.cur.cy, 1);
    check_int("wrap col", vt.cur.cx, 1);

    /* 11. IL / DL */
    vt_reset(&vt);
    vt_feed(&vt, L"a\r\nb\r\nc", -1);
    vt_feed(&vt, L"\x1b[2;1H\x1b[L", -1);
    row_text(&vt, 0, buf, 512); trim(buf); check("IL row0", buf, L"a");
    row_text(&vt, 1, buf, 512); trim(buf); check("IL row1", buf, L"");
    row_text(&vt, 2, buf, 512); trim(buf); check("IL row2", buf, L"b");

    /* 12. OSC title must not pollute the screen */
    vt_reset(&vt);
    vt_feed(&vt, L"\x1b]0;my title\x07ok", -1);
    row_text(&vt, 0, buf, 512); trim(buf); check("OSC", buf, L"ok");

    /* 13. Unterminated CSI must not crash */
    vt_reset(&vt);
    vt_feed(&vt, L"\x1b[12", -1);
    vt_feed(&vt, L";34", -1);
    vt_feed(&vt, L"mz", -1);
    check_int("partial CSI", vt.scr->cells[0].ch, L'z');

    vt_free(&vt);
    printf("\n%s (%d failure%s)\n", fails ? "FAILED" : "PASSED",
           fails, fails == 1 ? "" : "s");
    return fails ? 1 : 0;
}
