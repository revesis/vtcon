/*
 * vt.h - VT100/xterm subset terminal model
 *
 * Virtual screen + parser + renderer interface.
 * Does not depend on windows.h (the renderer's console handle is passed as void*)
 * so the parser can be unit-tested standalone.
 */
#ifndef VTCON_VT_H
#define VTCON_VT_H

#include <stdint.h>
#include <wchar.h>

#define VT_MAXCOLS 512
#define VT_MAXROWS 256

/* Screen cell. w: 0=wide-char trailing half, 1=normal, 2=wide-char leading half */
typedef struct {
    wchar_t  ch;
    uint16_t fg;    /* 0..255 */
    uint16_t bg;    /* 0..255 */
    uint8_t  flags;
    uint8_t  w;
} VtCell;

enum {
    VT_BOLD      = 1,
    VT_DIM       = 2,
    VT_ITALIC    = 4,
    VT_UNDERLINE = 8,
    VT_BLINK     = 16,
    VT_REVERSE   = 32,
    VT_HIDDEN    = 64,
    VT_STRIKE    = 128
};

typedef struct {
    VtCell *cells;
    int cols, rows;
} VtScreen;

typedef struct {
    int cx, cy;
    uint16_t fg, bg;
    uint8_t flags;
} VtCursor;

/* Parser states */
enum {
    ST_GROUND = 0,
    ST_ESC,
    ST_ESC_INT,
    ST_CSI_ENTRY,
    ST_CSI_PARAM,
    ST_CSI_INT,
    ST_CSI_IGNORE,
    ST_OSC,
    ST_OSC_ESC,
    ST_STR,        /* DCS/PM/APC, discarded */
    ST_STR_ESC
};

typedef struct {
    VtScreen main, alt;
    VtScreen *scr;          /* active screen */

    VtCursor cur;
    VtCursor saved_main, saved_alt;

    int autowrap;
    int origin_mode;
    int wrap_pending;
    int scroll_top, scroll_bot;   /* scroll region (0-based, inclusive) */
    int cursor_visible;
    int alt_active;

    unsigned tabstop[VT_MAXCOLS];

    /* Parser */
    int state;
    int params[32];
    int nparams;
    int cur_param;
    int have_param;
    int priv;               /* CSI private prefix '?' '>' '=' '<' */
    int inter;              /* CSI intermediate byte */
    wchar_t osc[1024];
    int osc_len;
    int charset_graphics;   /* DEC Special Graphics set selected by ESC ( 0 */
} Vt;

void vt_init(Vt *vt, int cols, int rows);
void vt_free(Vt *vt);
void vt_resize(Vt *vt, int cols, int rows);
void vt_reset(Vt *vt);
void vt_feed(Vt *vt, const wchar_t *s, int n);
void vt_feed_utf8(Vt *vt, const char *s, int n);

/* ---- Renderer ---- */
typedef struct {
    VtCell *prev;
    int cols, rows;
    int valid;
    int last_fresh;      /* whether the previous frame was a full redraw */
} VtRender;

void rnd_init(VtRender *r, int cols, int rows);
void rnd_free(VtRender *r);
void rnd_invalidate(VtRender *r);

/* con is a HANDLE. Returns 0 on success, -1 if con is unavailable */
int rnd_frame(VtRender *r, const Vt *vt, void *con);

#endif
