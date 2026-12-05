/*
 * render.c - Render the virtual screen back to the Windows console using absolute positioning and attributes
 *
 * Incremental redraw only: compare cell by cell and coalesce changed runs with matching
 * attributes, avoiding "append a line per frame" ghosting.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "vt.h"
#include <stdlib.h>
#include <string.h>

/* ANSI 0..7 is RGB(1,2,4) while Windows attributes are BGR(1,2,4); swap red and blue bits */
static int to_win(int a)
{
    int bright = a & 8;
    int x = a & 7;
    return bright | ((x & 1) ? 4 : 0) | (x & 2) | ((x & 4) ? 1 : 0);
}

static int basic16(uint16_t c)
{
    if (c < 16) return to_win((int)c);
    if (c >= 232) return ((c - 232) * 10 + 8) < 128 ? 0 : 7;
    {
        int r = (c - 16) / 36;
        int g = ((c - 16) % 36) / 6;
        int b = (c - 16) % 6;
        return (r >= 3 ? 4 : 0) | (g >= 3 ? 2 : 0) | (b >= 3 ? 1 : 0);
    }
}

static WORD attr_for(const VtCell *c)
{
    int fg = basic16(c->fg);
    int bg = basic16(c->bg);
    WORD w;

    if (c->flags & VT_HIDDEN) fg = bg;
    if ((c->flags & VT_BOLD) && fg < 8) fg |= 8;
    if (c->flags & VT_REVERSE) { int t = fg; fg = bg; bg = t; }

    w = (WORD)(fg | (bg << 4));
    if (c->flags & VT_UNDERLINE) w |= COMMON_LVB_UNDERSCORE;
    return w;
}

static int cell_eq(const VtCell *a, const VtCell *b)
{
    return a->ch == b->ch && a->fg == b->fg &&
           a->bg == b->bg && a->flags == b->flags && a->w == b->w;
}

void rnd_init(VtRender *r, int cols, int rows)
{
    memset(r, 0, sizeof(*r));
    r->cols = cols;
    r->rows = rows;
    r->prev = (VtCell *)malloc((size_t)cols * rows * sizeof(VtCell));
    r->valid = 0;
}

void rnd_free(VtRender *r)
{
    free(r->prev);
    r->prev = NULL;
}

void rnd_invalidate(VtRender *r)
{
    r->valid = 0;
}

static void put_cursor(HANDLE con, int x, int y, int visible)
{
    CONSOLE_CURSOR_INFO ci;
    COORD pos;
    pos.X = (SHORT)x;
    pos.Y = (SHORT)y;
    SetConsoleCursorPosition(con, pos);
    ci.dwSize = 25;
    ci.bVisible = visible ? TRUE : FALSE;
    SetConsoleCursorInfo(con, &ci);
}

int rnd_frame(VtRender *r, const Vt *vt, void *conp)
{
    HANDLE con = (HANDLE)conp;
    CONSOLE_SCREEN_BUFFER_INFO bi;
    const VtScreen *s = vt->scr;
    int cols = s->cols, rows = s->rows;
    int x, y;
    wchar_t line[VT_MAXCOLS + 2];

    if (!con || !GetConsoleScreenBufferInfo(con, &bi)) return -1;

    if (cols != r->cols || rows != r->rows) {
        VtCell *p = (VtCell *)realloc(r->prev, (size_t)cols * rows * sizeof(VtCell));
        if (!p) return -1;
        r->prev = p;
        r->cols = cols;
        r->rows = rows;
        r->valid = 0;
    }

    /* Buffer size must match the viewport: programs check dwSize for height, and an extra
       row makes them write to a row absent from our model. Scrolling is avoided by skipping the bottom-right cell. */
    if (bi.dwSize.X != cols || bi.dwSize.Y != rows ||
        bi.srWindow.Top != 0 || bi.srWindow.Left != 0 ||
        bi.srWindow.Right - bi.srWindow.Left + 1 != cols ||
        bi.srWindow.Bottom - bi.srWindow.Top + 1 != rows) {
        COORD bsz;
        SMALL_RECT win;

        bsz.X = (SHORT)cols;
        bsz.Y = (SHORT)rows;
        if (bi.dwSize.X != bsz.X || bi.dwSize.Y != bsz.Y) {
            if (SetConsoleScreenBufferSize(con, bsz)) r->valid = 0;
        }
        win.Left = 0;
        win.Top = 0;
        win.Right = (SHORT)(cols - 1);
        win.Bottom = (SHORT)(rows - 1);
        if (SetConsoleWindowInfo(con, TRUE, &win)) r->valid = 0;
        GetConsoleScreenBufferInfo(con, &bi);
    }

    {
        CONSOLE_CURSOR_INFO ci;
        ci.dwSize = 25;
        ci.bVisible = FALSE;
        SetConsoleCursorInfo(con, &ci);
    }

    for (y = 0; y < rows; y++) {
        const VtCell *row = &s->cells[y * cols];
        VtCell *prow = &r->prev[y * cols];
        /* Skip the bottom-right cell on the last row: writing it triggers automatic console scrolling */
        int limit = (y == rows - 1) ? cols - 1 : cols;

        x = 0;
        while (x < limit) {
            const VtCell *c = &row[x];
            WORD attr;
            int start, len = 0;

            /* Wide-character continuation cells are handled by the leading cell */
            if (c->w == 0) { x++; continue; }
            if (r->valid && cell_eq(c, &prow[x])) { x++; continue; }

            start = x;
            attr = attr_for(c);
            while (x < limit) {
                const VtCell *cc = &row[x];
                if (cc->w == 0) { x++; continue; }
                if (r->valid && cell_eq(cc, &prow[x])) break;
                if (attr_for(cc) != attr) break;
                if (cc->w == 2 && x + 1 >= limit) break;
                line[len++] = cc->ch;
                x += cc->w;
            }

            if (len > 0) {
                COORD pos;
                DWORD written = 0;
                pos.X = (SHORT)start;
                pos.Y = (SHORT)y;
                SetConsoleCursorPosition(con, pos);
                SetConsoleTextAttribute(con, attr);
                WriteConsoleW(con, line, (DWORD)len, &written, NULL);
            }
        }

        if (!r->valid) {
            /* On full redraw, pad trailing spaces on the row to clear stale content */
        }
        memcpy(prow, row, (size_t)cols * sizeof(VtCell));
    }

    r->valid = 1;
    put_cursor(con, vt->cur.cx, vt->cur.cy, vt->cursor_visible);
    return 0;
}
