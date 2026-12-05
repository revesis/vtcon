/*
 * vt.c - VT100/xterm parser + virtual screen
 */
#include "vt.h"
#include <stdlib.h>
#include <string.h>
#include <wctype.h>

/* ---------------- Wide-character width ---------------- */

static int wcwidth_vt(wchar_t ch)
{
    unsigned c = (unsigned)ch;

    if (c == 0) return 0;
    if (c < 32 || (c >= 0x7f && c < 0xa0)) return 0;

    /* Combining marks: width 0 */
    if ((c >= 0x0300 && c <= 0x036f) ||
        (c >= 0x0483 && c <= 0x0489) ||
        (c >= 0x0591 && c <= 0x05bd) ||
        (c >= 0x0610 && c <= 0x061a) ||
        (c >= 0x064b && c <= 0x065f) ||
        (c >= 0x0e31 && c <= 0x0e3a) ||
        (c >= 0x0e47 && c <= 0x0e4e) ||
        (c >= 0x1ab0 && c <= 0x1aff) ||
        (c >= 0x1dc0 && c <= 0x1dff) ||
        (c >= 0x20d0 && c <= 0x20ff) ||
        (c >= 0xfe20 && c <= 0xfe2f))
        return 0;

    /* East Asian wide characters */
    if ((c >= 0x1100 && c <= 0x115f) ||
        (c >= 0x2e80 && c <= 0x303e) ||
        (c >= 0x3041 && c <= 0x33ff) ||
        (c >= 0x3400 && c <= 0x4dbf) ||
        (c >= 0x4e00 && c <= 0x9fff) ||
        (c >= 0xa000 && c <= 0xa4cf) ||
        (c >= 0xa960 && c <= 0xa97f) ||
        (c >= 0xac00 && c <= 0xd7a3) ||
        (c >= 0xf900 && c <= 0xfaff) ||
        (c >= 0xfe10 && c <= 0xfe19) ||
        (c >= 0xfe30 && c <= 0xfe6f) ||
        (c >= 0xff00 && c <= 0xff60) ||
        (c >= 0xffe0 && c <= 0xffe6) ||
        (c >= 0x1f300 && c <= 0x1f64f) ||
        (c >= 0x1f900 && c <= 0x1f9ff) ||
        (c >= 0x20000 && c <= 0x3fffd))
        return 2;

    return 1;
}

/* DEC Special Graphics -> Unicode box drawing */
static wchar_t dec_graphics(wchar_t c)
{
    static const wchar_t map[] =
        L"◆▒␉␌␍␊°±␤␋┘┐┌└┼⎺⎻─⎼⎽├┤┴┬│≤≥π≠£·";
    if (c >= 0x60 && c <= 0x7e) return map[c - 0x60];
    return c;
}

/* ---------------- Screen primitives ---------------- */

static VtCell *cell_at(VtScreen *s, int x, int y)
{
    if (x < 0 || y < 0 || x >= s->cols || y >= s->rows) return NULL;
    return &s->cells[y * s->cols + x];
}

static void cell_reset(VtCell *c, uint16_t fg, uint16_t bg)
{
    c->ch = L' ';
    c->fg = fg;
    c->bg = bg;
    c->flags = 0;
    c->w = 1;
}

static void screen_clear(VtScreen *s, uint16_t fg, uint16_t bg)
{
    int i, n = s->cols * s->rows;
    for (i = 0; i < n; i++) cell_reset(&s->cells[i], fg, bg);
}

static void screen_clear_region(VtScreen *s, int x0, int y0, int x1, int y1,
                                uint16_t fg, uint16_t bg)
{
    int y, x;
    for (y = y0; y <= y1; y++) {
        for (x = x0; x <= x1; x++) {
            VtCell *c = cell_at(s, x, y);
            if (c) cell_reset(c, fg, bg);
        }
    }
}

/* Clear the paired half when overwriting a wide character to avoid leaving half a glyph */
static void clear_wide_at(VtScreen *s, int x, int y)
{
    VtCell *c = cell_at(s, x, y);
    VtCell *n;
    if (!c) return;
    if (c->w == 2) {
        n = cell_at(s, x + 1, y);
        if (n && n->w == 0) n->w = 1, n->ch = L' ';
    } else if (c->w == 0) {
        n = cell_at(s, x - 1, y);
        if (n && n->w == 2) { n->w = 1; n->ch = L' '; }
    }
}

static void scroll_up(Vt *vt, int n)
{
    VtScreen *s = vt->scr;
    int top = vt->scroll_top, bot = vt->scroll_bot, y, x;
    if (n <= 0) return;
    if (n > bot - top + 1) n = bot - top + 1;
    for (y = top; y <= bot - n; y++) {
        memmove(&s->cells[y * s->cols], &s->cells[(y + n) * s->cols],
                (size_t)s->cols * sizeof(VtCell));
    }
    for (y = bot - n + 1; y <= bot; y++) {
        for (x = 0; x < s->cols; x++)
            cell_reset(&s->cells[y * s->cols + x], vt->cur.fg, vt->cur.bg);
    }
}

static void scroll_down(Vt *vt, int n)
{
    VtScreen *s = vt->scr;
    int top = vt->scroll_top, bot = vt->scroll_bot, y, x;
    if (n <= 0) return;
    if (n > bot - top + 1) n = bot - top + 1;
    for (y = bot; y >= top + n; y--) {
        memmove(&s->cells[y * s->cols], &s->cells[(y - n) * s->cols],
                (size_t)s->cols * sizeof(VtCell));
    }
    for (y = top; y < top + n; y++) {
        for (x = 0; x < s->cols; x++)
            cell_reset(&s->cells[y * s->cols + x], vt->cur.fg, vt->cur.bg);
    }
}

static void linefeed(Vt *vt)
{
    if (vt->cur.cy == vt->scroll_bot) scroll_up(vt, 1);
    else if (vt->cur.cy < vt->scr->rows - 1) vt->cur.cy++;
}

void vt_reset(Vt *vt)
{
    int i;
    vt->cur.cx = vt->cur.cy = 0;
    vt->cur.fg = 7;
    vt->cur.bg = 0;
    vt->cur.flags = 0;
    vt->autowrap = 1;
    vt->origin_mode = 0;
    vt->wrap_pending = 0;
    vt->scroll_top = 0;
    vt->scroll_bot = vt->scr->rows - 1;
    vt->cursor_visible = 1;
    vt->state = ST_GROUND;
    vt->nparams = 0;
    vt->cur_param = 0;
    vt->have_param = 0;
    vt->priv = 0;
    vt->inter = 0;
    vt->osc_len = 0;
    vt->charset_graphics = 0;
    vt->saved_main = vt->saved_alt = vt->cur;

    for (i = 0; i < VT_MAXCOLS; i++)
        vt->tabstop[i] = (i % 8 == 0);

    screen_clear(&vt->main, 7, 0);
    screen_clear(&vt->alt, 7, 0);
}

void vt_init(Vt *vt, int cols, int rows)
{
    if (cols < 1) cols = 1;
    if (rows < 1) rows = 1;
    if (cols > VT_MAXCOLS) cols = VT_MAXCOLS;
    if (rows > VT_MAXROWS) rows = VT_MAXROWS;

    memset(vt, 0, sizeof(*vt));
    vt->main.cols = vt->alt.cols = cols;
    vt->main.rows = vt->alt.rows = rows;
    vt->main.cells = (VtCell *)calloc((size_t)cols * rows, sizeof(VtCell));
    vt->alt.cells  = (VtCell *)calloc((size_t)cols * rows, sizeof(VtCell));
    vt->scr = &vt->main;
    vt_reset(vt);
}

void vt_free(Vt *vt)
{
    free(vt->main.cells);
    free(vt->alt.cells);
    vt->main.cells = vt->alt.cells = NULL;
}

void vt_resize(Vt *vt, int cols, int rows)
{
    /* Simplified: rebuild and clear on resize (TUI apps redraw themselves) */
    VtCell *m, *a;
    int old_main_alt;
    if (cols < 1) cols = 1;
    if (rows < 1) rows = 1;
    if (cols > VT_MAXCOLS) cols = VT_MAXCOLS;
    if (rows > VT_MAXROWS) rows = VT_MAXROWS;
    if (cols == vt->main.cols && rows == vt->main.rows) return;

    m = (VtCell *)calloc((size_t)cols * rows, sizeof(VtCell));
    a = (VtCell *)calloc((size_t)cols * rows, sizeof(VtCell));
    if (!m || !a) { free(m); free(a); return; }

    free(vt->main.cells);
    free(vt->alt.cells);
    vt->main.cells = m;
    vt->alt.cells = a;
    vt->main.cols = vt->alt.cols = cols;
    vt->main.rows = vt->alt.rows = rows;

    old_main_alt = vt->alt_active;
    vt->scroll_top = 0;
    vt->scroll_bot = rows - 1;
    if (vt->cur.cx >= cols) vt->cur.cx = cols - 1;
    if (vt->cur.cy >= rows) vt->cur.cy = rows - 1;
    vt->scr = old_main_alt ? &vt->alt : &vt->main;
    screen_clear(&vt->main, vt->cur.fg, vt->cur.bg);
    screen_clear(&vt->alt, vt->cur.fg, vt->cur.bg);
}

/* ---------------- Character output ---------------- */

static void put_char(Vt *vt, wchar_t ch)
{
    VtScreen *s = vt->scr;
    int w = wcwidth_vt(ch);
    VtCell *c, *cont;

    if (w == 0) return;                 /* Combining char: ignore */
    if (vt->charset_graphics) ch = dec_graphics(ch);

    if (vt->wrap_pending) {
        vt->wrap_pending = 0;
        if (vt->autowrap) {
            vt->cur.cx = 0;
            linefeed(vt);
        }
    }

    if (w == 2 && vt->cur.cx == s->cols - 1) {
        if (vt->autowrap) { vt->cur.cx = 0; linefeed(vt); }
        else vt->cur.cx = s->cols - 2;
    }
    if (vt->cur.cx >= s->cols) vt->cur.cx = s->cols - 1;

    c = cell_at(s, vt->cur.cx, vt->cur.cy);
    if (!c) return;

    clear_wide_at(s, vt->cur.cx, vt->cur.cy);
    c->ch = ch;
    c->fg = vt->cur.fg;
    c->bg = vt->cur.bg;
    c->flags = vt->cur.flags;
    c->w = (uint8_t)w;

    if (w == 2) {
        cont = cell_at(s, vt->cur.cx + 1, vt->cur.cy);
        if (cont) {
            clear_wide_at(s, vt->cur.cx + 1, vt->cur.cy);
            cont->ch = 0;
            cont->fg = vt->cur.fg;
            cont->bg = vt->cur.bg;
            cont->flags = vt->cur.flags;
            cont->w = 0;
        }
    }

    vt->cur.cx += w;
    if (vt->cur.cx >= s->cols) {
        vt->cur.cx = s->cols - 1;
        vt->wrap_pending = 1;
    }
}

/* ---------------- CSI ---------------- */

static int pget(Vt *vt, int i, int def)
{
    if (i >= vt->nparams || vt->params[i] == 0) return def;
    return vt->params[i];
}

static uint16_t rgb_to_256(int r, int g, int b)
{
    if (r < 0) r = 0; if (r > 255) r = 255;
    if (g < 0) g = 0; if (g > 255) g = 255;
    if (b < 0) b = 0; if (b > 255) b = 255;
    if (r == g && g == b) {
        if (r < 8) return 16;
        if (r > 238) return 231;
        return (uint16_t)(232 + (r - 8) / 10);
    }
    return (uint16_t)(16 + 36 * ((r + 25) / 51) + 6 * ((g + 25) / 51) + ((b + 25) / 51));
}

static void sgr(Vt *vt)
{
    int i;
    if (vt->nparams == 0) { vt->cur.fg = 7; vt->cur.bg = 0; vt->cur.flags = 0; return; }

    for (i = 0; i < vt->nparams; i++) {
        int p = vt->params[i];
        switch (p) {
        case 0:  vt->cur.fg = 7; vt->cur.bg = 0; vt->cur.flags = 0; break;
        case 1:  vt->cur.flags |= VT_BOLD; break;
        case 2:  vt->cur.flags |= VT_DIM; break;
        case 3:  vt->cur.flags |= VT_ITALIC; break;
        case 4:  vt->cur.flags |= VT_UNDERLINE; break;
        case 5:  vt->cur.flags |= VT_BLINK; break;
        case 7:  vt->cur.flags |= VT_REVERSE; break;
        case 8:  vt->cur.flags |= VT_HIDDEN; break;
        case 9:  vt->cur.flags |= VT_STRIKE; break;
        case 21: vt->cur.flags |= VT_UNDERLINE; break;
        case 22: vt->cur.flags &= (uint8_t)~(VT_BOLD | VT_DIM); break;
        case 23: vt->cur.flags &= (uint8_t)~VT_ITALIC; break;
        case 24: vt->cur.flags &= (uint8_t)~VT_UNDERLINE; break;
        case 25: vt->cur.flags &= (uint8_t)~VT_BLINK; break;
        case 27: vt->cur.flags &= (uint8_t)~VT_REVERSE; break;
        case 28: vt->cur.flags &= (uint8_t)~VT_HIDDEN; break;
        case 29: vt->cur.flags &= (uint8_t)~VT_STRIKE; break;
        case 39: vt->cur.fg = 7; break;
        case 49: vt->cur.bg = 0; break;
        case 38:
        case 48: {
            uint16_t col = 0;
            if (i + 2 < vt->nparams && vt->params[i + 1] == 5) {
                col = (uint16_t)vt->params[i + 2];
                i += 2;
            } else if (i + 4 < vt->nparams && vt->params[i + 1] == 2) {
                col = rgb_to_256(vt->params[i + 2], vt->params[i + 3], vt->params[i + 4]);
                i += 4;
            } else {
                i = vt->nparams;
                break;
            }
            if (p == 38) vt->cur.fg = col; else vt->cur.bg = col;
            break;
        }
        default:
            if (p >= 30 && p <= 37) vt->cur.fg = (uint16_t)(p - 30);
            else if (p >= 40 && p <= 47) vt->cur.bg = (uint16_t)(p - 40);
            else if (p >= 90 && p <= 97) vt->cur.fg = (uint16_t)(p - 90 + 8);
            else if (p >= 100 && p <= 107) vt->cur.bg = (uint16_t)(p - 100 + 8);
            break;
        }
    }
}

static void csi_dispatch(Vt *vt, wchar_t final)
{
    VtScreen *s = vt->scr;
    int n, i, x, y;

    if (vt->priv == L'?') {
        switch (final) {
        case L'h':
        case L'l': {
            int on = (final == L'h');
            for (i = 0; i < vt->nparams; i++) {
                switch (vt->params[i]) {
                case 7: vt->autowrap = on; break;
                case 6: vt->origin_mode = on;
                        vt->cur.cx = 0;
                        vt->cur.cy = on ? vt->scroll_top : 0;
                        break;
                case 25: vt->cursor_visible = on; break;
                case 47:
                case 1047:
                case 1049:
                    if (on && !vt->alt_active) {
                        vt->saved_main = vt->cur;
                        vt->alt_active = 1;
                        vt->scr = &vt->alt;
                        if (vt->params[i] == 1049) {
                            screen_clear(&vt->alt, vt->cur.fg, vt->cur.bg);
                            vt->cur.cx = vt->cur.cy = 0;
                        }
                        vt->saved_alt = vt->cur;
                    } else if (!on && vt->alt_active) {
                        vt->alt_active = 0;
                        vt->scr = &vt->main;
                        vt->cur = vt->saved_main;
                    }
                    break;
                default: break;   /* ignore ?1 ?3 ?5 ?12 ?1000 ?2004 ?2026 etc. */
                }
            }
            break;
        }
        case L'n': break;         /* DSR: cannot write back to input, ignore */
        case L'c': break;         /* DA */
        case L's': break;
        default: break;
        }
        return;
    }

    switch (final) {
    case L'A': n = pget(vt, 0, 1); vt->cur.cy -= n; if (vt->cur.cy < 0) vt->cur.cy = 0; break;
    case L'B': n = pget(vt, 0, 1); vt->cur.cy += n; if (vt->cur.cy >= s->rows) vt->cur.cy = s->rows - 1; break;
    case L'C': n = pget(vt, 0, 1); vt->cur.cx += n; if (vt->cur.cx >= s->cols) vt->cur.cx = s->cols - 1; break;
    case L'D': n = pget(vt, 0, 1); vt->cur.cx -= n; if (vt->cur.cx < 0) vt->cur.cx = 0; break;
    case L'E': n = pget(vt, 0, 1); vt->cur.cx = 0;
                vt->cur.cy += n; if (vt->cur.cy >= s->rows) vt->cur.cy = s->rows - 1; break;
    case L'F': n = pget(vt, 0, 1); vt->cur.cx = 0;
                vt->cur.cy -= n; if (vt->cur.cy < 0) vt->cur.cy = 0; break;
    case L'G': n = pget(vt, 0, 1); vt->cur.cx = n - 1; if (vt->cur.cx < 0) vt->cur.cx = 0;
                if (vt->cur.cx >= s->cols) vt->cur.cx = s->cols - 1; break;
    case L'd': n = pget(vt, 0, 1); vt->cur.cy = n - 1; if (vt->cur.cy < 0) vt->cur.cy = 0;
                if (vt->cur.cy >= s->rows) vt->cur.cy = s->rows - 1; break;
    case L'H':
    case L'f': {
        int row = pget(vt, 0, 1), col = pget(vt, 1, 1);
        int base = vt->origin_mode ? vt->scroll_top : 0;
        int maxy = vt->origin_mode ? vt->scroll_bot : s->rows - 1;
        y = base + row - 1;
        x = col - 1;
        if (y < base) y = base;
        if (y > maxy) y = maxy;
        if (x < 0) x = 0;
        if (x >= s->cols) x = s->cols - 1;
        vt->cur.cy = y;
        vt->cur.cx = x;
        vt->wrap_pending = 0;
        break;
    }
    case L'J':
        n = vt->nparams ? vt->params[0] : 0;
        if (n == 0) {
            screen_clear_region(s, vt->cur.cx, vt->cur.cy, s->cols - 1, vt->cur.cy, vt->cur.fg, vt->cur.bg);
            if (vt->cur.cy + 1 < s->rows)
                screen_clear_region(s, 0, vt->cur.cy + 1, s->cols - 1, s->rows - 1, vt->cur.fg, vt->cur.bg);
        } else if (n == 1) {
            screen_clear_region(s, 0, 0, s->cols - 1, vt->cur.cy - 1, vt->cur.fg, vt->cur.bg);
            screen_clear_region(s, 0, vt->cur.cy, vt->cur.cx, vt->cur.cy, vt->cur.fg, vt->cur.bg);
        } else {
            screen_clear(s, vt->cur.fg, vt->cur.bg);
        }
        break;
    case L'K':
        n = vt->nparams ? vt->params[0] : 0;
        if (n == 0) screen_clear_region(s, vt->cur.cx, vt->cur.cy, s->cols - 1, vt->cur.cy, vt->cur.fg, vt->cur.bg);
        else if (n == 1) screen_clear_region(s, 0, vt->cur.cy, vt->cur.cx, vt->cur.cy, vt->cur.fg, vt->cur.bg);
        else screen_clear_region(s, 0, vt->cur.cy, s->cols - 1, vt->cur.cy, vt->cur.fg, vt->cur.bg);
        break;
    case L'L':
        if (vt->cur.cy >= vt->scroll_top && vt->cur.cy <= vt->scroll_bot) {
            int saved = vt->cur.cy;
            n = pget(vt, 0, 1);
            vt->scroll_top = saved;
            scroll_down(vt, n);
            vt->scroll_top = 0;
        }
        break;
    case L'M':
        if (vt->cur.cy >= vt->scroll_top && vt->cur.cy <= vt->scroll_bot) {
            int saved = vt->cur.cy;
            n = pget(vt, 0, 1);
            vt->scroll_top = saved;
            scroll_up(vt, n);
            vt->scroll_top = 0;
        }
        break;
    case L'P': {
        n = pget(vt, 0, 1);
        if (n > s->cols - vt->cur.cx) n = s->cols - vt->cur.cx;
        for (y = vt->cur.cy; y <= vt->cur.cy; y++) {
            VtCell *row = &s->cells[y * s->cols];
            memmove(&row[vt->cur.cx], &row[vt->cur.cx + n],
                    (size_t)(s->cols - vt->cur.cx - n) * sizeof(VtCell));
            for (x = s->cols - n; x < s->cols; x++) cell_reset(&row[x], vt->cur.fg, vt->cur.bg);
        }
        break;
    }
    case L'@': {
        n = pget(vt, 0, 1);
        if (n > s->cols - vt->cur.cx) n = s->cols - vt->cur.cx;
        if (n > 0) {
            VtCell *row = &s->cells[vt->cur.cy * s->cols];
            memmove(&row[vt->cur.cx + n], &row[vt->cur.cx],
                    (size_t)(s->cols - vt->cur.cx - n) * sizeof(VtCell));
            for (x = vt->cur.cx; x < vt->cur.cx + n; x++) cell_reset(&row[x], vt->cur.fg, vt->cur.bg);
        }
        break;
    }
    case L'X': {
        n = pget(vt, 0, 1);
        for (x = vt->cur.cx; x < vt->cur.cx + n && x < s->cols; x++) {
            VtCell *c = cell_at(s, x, vt->cur.cy);
            if (c) cell_reset(c, vt->cur.fg, vt->cur.bg);
        }
        break;
    }
    case L'S': n = pget(vt, 0, 1); scroll_up(vt, n); break;
    case L'T': n = pget(vt, 0, 1); scroll_down(vt, n); break;
    case L'm': sgr(vt); break;
    case L'r': {
        int top = pget(vt, 0, 1), bot = pget(vt, 1, s->rows);
        if (bot > s->rows) bot = s->rows;
        if (top < 1) top = 1;
        if (top < bot) {
            vt->scroll_top = top - 1;
            vt->scroll_bot = bot - 1;
            vt->cur.cx = 0;
            vt->cur.cy = vt->origin_mode ? vt->scroll_top : 0;
            vt->wrap_pending = 0;
        }
        break;
    }
    case L's': vt->saved_main = vt->cur; vt->saved_alt = vt->cur; break;
    case L'u': vt->cur = vt->alt_active ? vt->saved_alt : vt->saved_main; break;
    case L'h':
    case L'l':
        if (vt->params[0] == 4) { /* insert mode, unimplemented */ }
        break;
    default: break;   /* ignore n c t q b etc. */
    }
}

/* ---------------- ESC ---------------- */

static void esc_dispatch(Vt *vt, wchar_t final)
{
    switch (final) {
    case L'7': vt->saved_main = vt->cur; vt->saved_alt = vt->cur; break;
    case L'8': vt->cur = vt->alt_active ? vt->saved_alt : vt->saved_main; break;
    case L'D': linefeed(vt); break;
    case L'E': vt->cur.cx = 0; linefeed(vt); break;
    case L'M':
        if (vt->cur.cy == vt->scroll_top) scroll_down(vt, 1);
        else if (vt->cur.cy > 0) vt->cur.cy--;
        break;
    case L'c': {
        int cols = vt->scr->cols, rows = vt->scr->rows;
        vt->alt_active = 0;
        vt->scr = &vt->main;
        screen_clear(&vt->main, 7, 0);
        screen_clear(&vt->alt, 7, 0);
        vt->cur.fg = 7; vt->cur.bg = 0; vt->cur.flags = 0;
        vt->cur.cx = vt->cur.cy = 0;
        vt->scroll_top = 0; vt->scroll_bot = rows - 1;
        vt->autowrap = 1; vt->origin_mode = 0; vt->wrap_pending = 0;
        vt->charset_graphics = 0;
        (void)cols;
        break;
    }
    default: break;
    }
}

/* ---------------- Main state machine ---------------- */

static void osc_dispatch(Vt *vt)
{
    /* Only handle the two affecting UX: title and hyperlinks (ignored) */
    vt->osc[vt->osc_len] = 0;
    if (vt->osc_len > 2 && vt->osc[0] == L'0' && vt->osc[1] == L';') {
        /* Host decides whether to set the title; just record it here, renderer ignores it */
    }
    vt->osc_len = 0;
}

static void parser_reset_csi(Vt *vt)
{
    vt->nparams = 0;
    vt->cur_param = 0;
    vt->have_param = 0;
    vt->priv = 0;
    vt->inter = 0;
}

void vt_feed(Vt *vt, const wchar_t *s, int n)
{
    int i;
    if (n < 0) n = (int)wcslen(s);
    for (i = 0; i < n; i++) {
        wchar_t c = s[i];

        switch (vt->state) {
        case ST_GROUND:
            if (c == 0x1b) { vt->state = ST_ESC; break; }
            if (c == L'\r') { vt->cur.cx = 0; vt->wrap_pending = 0; break; }
            if (c == L'\n' || c == 0x0b || c == 0x0c) {
                linefeed(vt); vt->wrap_pending = 0; break;
            }
            if (c == L'\b') {
                if (vt->cur.cx > 0) vt->cur.cx--;
                vt->wrap_pending = 0;
                break;
            }
            if (c == L'\t') {
                int x = vt->cur.cx + 1;
                while (x < vt->scr->cols && !vt->tabstop[x]) x++;
                vt->cur.cx = x < vt->scr->cols ? x : vt->scr->cols - 1;
                break;
            }
            if (c == 0x07) break;            /* BEL */
            if (c < 32) break;
            put_char(vt, c);
            break;

        case ST_ESC:
            if (c == L'[') { parser_reset_csi(vt); vt->state = ST_CSI_ENTRY; break; }
            if (c == L']') { vt->osc_len = 0; vt->state = ST_OSC; break; }
            if (c == L'P' || c == L'^' || c == L'_') { vt->state = ST_STR; break; }
            if (c == L'(' || c == L')' || c == L'*' || c == L'+') {
                vt->inter = (int)c; vt->state = ST_ESC_INT; break;
            }
            if (c == L'#' ) { vt->inter = (int)c; vt->state = ST_ESC_INT; break; }
            if (c == 0x1b) { break; }
            esc_dispatch(vt, c);
            vt->state = ST_GROUND;
            break;

        case ST_ESC_INT:
            if (vt->inter == L'(') {
                vt->charset_graphics = (c == L'0');
            } else if (vt->inter == L')') {
                /* Alternate character set, ignore */
            }
            vt->state = ST_GROUND;
            break;

        case ST_CSI_ENTRY:
            if (c >= L'0' && c <= L'9') {
                vt->cur_param = c - L'0';
                vt->have_param = 1;
                vt->state = ST_CSI_PARAM;
                break;
            }
            if (c == L';') {
                if (vt->nparams < 31) vt->params[vt->nparams++] = 0;
                vt->state = ST_CSI_PARAM;
                break;
            }
            if (c == L'?' || c == L'>' || c == L'=' || c == L'<') {
                vt->priv = (int)c;
                vt->state = ST_CSI_PARAM;
                break;
            }
            if (c >= 0x40 && c <= 0x7e) {
                csi_dispatch(vt, c);
                vt->state = ST_GROUND;
                break;
            }
            if (c >= 0x20 && c <= 0x2f) {
                vt->inter = (int)c;
                vt->state = ST_CSI_INT;
                break;
            }
            vt->state = ST_GROUND;
            break;

        case ST_CSI_PARAM:
            if (c >= L'0' && c <= L'9') {
                if (vt->cur_param < 100000)
                    vt->cur_param = vt->cur_param * 10 + (int)(c - L'0');
                vt->have_param = 1;
                break;
            }
            if (c == L';') {
                if (vt->nparams < 31) vt->params[vt->nparams++] = vt->cur_param;
                vt->cur_param = 0;
                break;
            }
            if (vt->have_param) {
                if (vt->nparams < 31) vt->params[vt->nparams++] = vt->cur_param;
                vt->cur_param = 0;
                vt->have_param = 0;
            } else if (vt->nparams == 0) {
                vt->params[vt->nparams++] = 0;
            }
            if (c >= 0x40 && c <= 0x7e) {
                csi_dispatch(vt, c);
                vt->state = ST_GROUND;
                break;
            }
            if (c >= 0x20 && c <= 0x2f) {
                vt->inter = (int)c;
                vt->state = ST_CSI_INT;
                break;
            }
            if (c == 0x1b) { vt->state = ST_ESC; break; }
            vt->state = ST_GROUND;
            break;

        case ST_CSI_INT:
            if (c >= 0x40 && c <= 0x7e) {
                csi_dispatch(vt, c);
                vt->state = ST_GROUND;
                break;
            }
            if (c == 0x1b) { vt->state = ST_ESC; break; }
            break;

        case ST_OSC:
            if (c == 0x07) { osc_dispatch(vt); vt->state = ST_GROUND; break; }
            if (c == 0x1b) { vt->state = ST_OSC_ESC; break; }
            if (vt->osc_len < (int)(sizeof(vt->osc) / sizeof(vt->osc[0])) - 1)
                vt->osc[vt->osc_len++] = c;
            break;

        case ST_OSC_ESC:
            if (c == L'\\') { osc_dispatch(vt); vt->state = ST_GROUND; break; }
            vt->state = ST_OSC;   /* Not ST, keep collecting */
            break;

        case ST_STR:
            if (c == 0x1b) vt->state = ST_STR_ESC;
            break;

        case ST_STR_ESC:
            vt->state = (c == L'\\') ? ST_GROUND : ST_STR;
            break;

        default:
            vt->state = ST_GROUND;
            break;
        }
    }
}

/* ---------------- UTF-8 ---------------- */

void vt_feed_utf8(Vt *vt, const char *s, int n)
{
    wchar_t buf[1024];
    int bn = 0, i = 0;

    while (i < n) {
        unsigned char b = (unsigned char)s[i];
        uint32_t cp;
        int len;

        if (b < 0x80) { cp = b; len = 1; }
        else if ((b & 0xe0) == 0xc0) { cp = b & 0x1f; len = 2; }
        else if ((b & 0xf0) == 0xe0) { cp = b & 0x0f; len = 3; }
        else if ((b & 0xf8) == 0xf0) { cp = b & 0x07; len = 4; }
        else { i++; continue; }

        if (i + len > n) break;
        if (len > 1) {
            int k;
            for (k = 1; k < len; k++) {
                unsigned char cc = (unsigned char)s[i + k];
                if ((cc & 0xc0) != 0x80) { len = 0; break; }
                cp = (cp << 6) | (cc & 0x3f);
            }
            if (len == 0) { i++; continue; }
        }
        i += len;

        if (cp >= 0x10000) {
            cp -= 0x10000;
            if (bn + 2 >= 1024) { vt_feed(vt, buf, bn); bn = 0; }
            buf[bn++] = (wchar_t)(0xd800 + (cp >> 10));
            buf[bn++] = (wchar_t)(0xdc00 + (cp & 0x3ff));
        } else {
            if (bn + 1 >= 1024) { vt_feed(vt, buf, bn); bn = 0; }
            buf[bn++] = (wchar_t)cp;
        }
    }
    if (bn) vt_feed(vt, buf, bn);
}
