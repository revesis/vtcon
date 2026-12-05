/*
 * hook.c - DLL injected into the target process
 *
 * Approach (similar to ANSICON / ConEmu):
 *   1. The target process keeps a real console, so process.stdout.isTTY stays true
 *   2. Patch WriteConsoleW / WriteConsoleA / WriteFile in kernel32 IAT slots
 *      with our implementations
 *   3. Feed intercepted bytes into the VT parser to maintain a virtual screen
 *   4. Render diffs back to the same console via the original APIs using absolute
 *      coordinates and attributes
 *
 * Keyboard input is untouched: the target process reads directly from the console.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>
#include "vt.h"

typedef BOOL (WINAPI *PFN_WriteConsoleW)(HANDLE, const WCHAR *, DWORD, LPDWORD, LPVOID);
typedef BOOL (WINAPI *PFN_WriteConsoleA)(HANDLE, const CHAR *, DWORD, LPDWORD, LPVOID);
typedef BOOL (WINAPI *PFN_WriteFile)(HANDLE, LPCVOID, DWORD, LPDWORD, LPOVERLAPPED);
typedef BOOL (WINAPI *PFN_GetConsoleMode)(HANDLE, LPDWORD);
typedef BOOL (WINAPI *PFN_SetConsoleMode)(HANDLE, DWORD);

/* Windows 7 console lacks the VT mode bit (0x0004). node/libuv strips ANSI when
   it sees VT is unsupported, so spoof this bit to receive raw VT sequences. */
#define VT_FLAG 0x0004

static PFN_GetConsoleMode real_GetConsoleMode;
static PFN_SetConsoleMode real_SetConsoleMode;

static BOOL WINAPI hook_GetConsoleMode(HANDLE h, LPDWORD mode)
{
    DWORD m;
    if (!h || !mode) return real_GetConsoleMode(h, mode);
    if (!real_GetConsoleMode(h, &m)) return FALSE;
    *mode = m | VT_FLAG;
    return TRUE;
}

static BOOL WINAPI hook_SetConsoleMode(HANDLE h, DWORD mode)
{
    DWORD m;
    if (!h) return real_SetConsoleMode(h, mode);
    if (real_GetConsoleMode(h, &m))
        return real_SetConsoleMode(h, mode & ~VT_FLAG) ? TRUE : TRUE;
    return real_SetConsoleMode(h, mode);
}

static PFN_WriteConsoleW real_WriteConsoleW;
static PFN_WriteConsoleA real_WriteConsoleA;
static PFN_WriteFile       real_WriteFile;

static Vt       g_vt;
static VtRender g_rnd;
static HANDLE   g_out;
static int      g_ready;
static int      g_depth;
static CRITICAL_SECTION g_lock;
static int      g_lock_ok;
static long     g_bytes;
static long     g_frames;

/* Intercept any handle pointing to console output:
   a TUI may write to stdout, stderr, or CreateFile("CONOUT$") */
static int is_console_out(HANDLE h)
{
    DWORD mode;
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    if (!h || h == INVALID_HANDLE_VALUE) return 0;
    if (h == in) return 0;
    return GetConsoleMode(h, &mode) ? 1 : 0;
}

static HANDLE out_handle(void)
{
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode;
    if (h && h != INVALID_HANDLE_VALUE && GetConsoleMode(h, &mode)) return h;
    h = GetStdHandle(STD_ERROR_HANDLE);
    if (h && h != INVALID_HANDLE_VALUE && GetConsoleMode(h, &mode)) return h;
    return NULL;
}

static void size_sync(void)
{
    CONSOLE_SCREEN_BUFFER_INFO bi;
    int cols, rows;

    if (!g_out || !GetConsoleScreenBufferInfo(g_out, &bi)) return;
    cols = bi.srWindow.Right - bi.srWindow.Left + 1;
    rows = bi.srWindow.Bottom - bi.srWindow.Top + 1;
    if (cols < 1) cols = 1;
    if (rows < 1) rows = 1;

    if (!g_ready) {
        vt_init(&g_vt, cols, rows);
        rnd_init(&g_rnd, cols, rows);
        g_ready = 1;
    } else if (cols != g_vt.scr->cols || rows != g_vt.scr->rows) {
        vt_resize(&g_vt, cols, rows);
        rnd_invalidate(&g_rnd);
    }
}

/* Must run first, otherwise feeding before vt is initialized dereferences a null pointer */
static int prepare(HANDLE co)
{
    g_out = co;
    size_sync();
    return g_ready;
}

static void dbg(const char *fmt, ...)
{
    if (!getenv("VTCON_DEBUG")) return;
    {
        FILE *f = fopen("vtcon_debug.log", "a");
        va_list ap;
        if (!f) return;
        va_start(ap, fmt);
        vfprintf(f, fmt, ap);
        va_end(ap);
        fputc(10, f);
        fclose(f);
    }
}

/* Capture the first 64KB of raw output to inspect what the target actually emits */
static long g_dump_total;

static void dump_bytes(const wchar_t *s, int n)
{
    char path[MAX_PATH];
    const char *t = getenv("TEMP");
    FILE *f;
    int i;

    if (g_dump_total > 65536 || n <= 0) return;
    if (!t) t = ".";
    _snprintf(path, sizeof(path), "%s\\vtcon-%lu.dump", t,
              (unsigned long)GetCurrentProcessId());
    f = fopen(path, "a");
    if (!f) return;
    for (i = 0; i < n && g_dump_total <= 65536; i++) {
        wchar_t c = s[i];
        g_dump_total++;
        if (c == 0x1b) fputs("<ESC>", f);
        else if (c == L'\n') fputs("<LF>", f);
        else if (c == L'\r') fputs("<CR>", f);
        else if (c == L'\t') fputs("<TAB>", f);
        else if (c < 32) fprintf(f, "<%02X>", (unsigned)c);
        else if (c < 127) fputc((int)c, f);
        else fprintf(f, "<U+%04X>", (unsigned)c);
    }
    fputc(10, f);
    fclose(f);
}

static void pump(void)
{
    g_frames++;
    if (g_ready) {
        int rc = rnd_frame(&g_rnd, &g_vt, g_out);
        if (g_frames <= 10 || (g_frames % 50) == 0) {
            char sp[MAX_PATH];
            const char *tt = getenv("TEMP");
            FILE *sf;
            int yy, xx;
            if (!tt) tt = ".";
            _snprintf(sp, sizeof(sp), "%s\\vtcon-%lu.screen", tt,
                      (unsigned long)GetCurrentProcessId());
            sf = fopen(sp, "wb");
            if (sf) {
                for (yy = 0; yy < g_vt.scr->rows; yy++) {
                    for (xx = 0; xx < g_vt.scr->cols; xx++) {
                        wchar_t ch = g_vt.scr->cells[yy * g_vt.scr->cols + xx].ch;
                        if (!ch) ch = L' ';
                        fputc((ch < 0x10000) ? (char)ch : '?', sf);
                    }
                    fputc(10, sf);
                }
                fclose(sf);
            }
        }
        if ((g_frames % 200) == 0) {
            char path[MAX_PATH];
            const char *t = getenv("TEMP");
            FILE *f;
            if (!t) t = ".";
            _snprintf(path, sizeof(path), "%s\\vtcon-%lu.log", t,
                      (unsigned long)GetCurrentProcessId());
            f = fopen(path, "a");
            if (f) {
                fprintf(f, "frames=%ld bytes=%ld rc=%d %dx%d\n", g_frames, g_bytes,
                        rc, g_vt.scr->cols, g_vt.scr->rows);
                fclose(f);
            }
        }
        dbg("frame rc=%d %dx%d cur=(%d,%d) cell0=%lc", rc,
            g_vt.scr->cols, g_vt.scr->rows, g_vt.cur.cx, g_vt.cur.cy,
            g_vt.scr->cells[0].ch);
    }
}

static BOOL WINAPI hook_WriteConsoleW(HANDLE h, const WCHAR *buf, DWORD len,
                                      LPDWORD written, LPVOID rsv)
{
    HANDLE co = out_handle();
    if (buf && len && !g_depth && co && is_console_out(h)) {
        g_depth++;
        g_bytes += (long)len;
        if (g_lock_ok) EnterCriticalSection(&g_lock);
        if (prepare(co)) { dump_bytes(buf, (int)len); vt_feed(&g_vt, buf, (int)len); pump(); }
        if (g_lock_ok) LeaveCriticalSection(&g_lock);
        g_depth--;
        if (written) *written = len;
        return TRUE;
    }
    return real_WriteConsoleW(h, buf, len, written, rsv);
}

static BOOL WINAPI hook_WriteConsoleA(HANDLE h, const CHAR *buf, DWORD len,
                                      LPDWORD written, LPVOID rsv)
{
    HANDLE co = out_handle();
    if (buf && len && !g_depth && co && is_console_out(h)) {
        WCHAR *wbuf;
        int wlen;

        wbuf = (WCHAR *)HeapAlloc(GetProcessHeap(), 0, (size_t)(len + 1) * sizeof(WCHAR));
        if (!wbuf) return real_WriteConsoleA(h, buf, len, written, rsv);

        wlen = MultiByteToWideChar(CP_UTF8, 0, buf, (int)len, wbuf, (int)(len + 1));
        if (wlen <= 0)
            wlen = MultiByteToWideChar(CP_ACP, 0, buf, (int)len, wbuf, (int)(len + 1));

        g_depth++;
        g_bytes += (long)len;
        if (g_lock_ok) EnterCriticalSection(&g_lock);
        if (prepare(co)) {
            if (wlen > 0) { dump_bytes(wbuf, wlen); vt_feed(&g_vt, wbuf, wlen); }
            pump();
        }
        if (g_lock_ok) LeaveCriticalSection(&g_lock);
        g_depth--;

        HeapFree(GetProcessHeap(), 0, wbuf);
        if (written) *written = len;
        return TRUE;
    }
    return real_WriteConsoleA(h, buf, len, written, rsv);
}

static BOOL WINAPI hook_WriteFile(HANDLE h, LPCVOID buf, DWORD len,
                                  LPDWORD written, LPOVERLAPPED ov)
{
    static wchar_t wconv[4096];
    HANDLE co = out_handle();
    if (buf && len && !g_depth && co && is_console_out(h)) {
        g_depth++;
        g_bytes += (long)len;
        if (g_lock_ok) EnterCriticalSection(&g_lock);
        if (prepare(co)) {
            int wn = MultiByteToWideChar(CP_UTF8, 0, (const char *)buf, (int)len, wconv, 4096);
            if (wn > 0) dump_bytes(wconv, wn);
            vt_feed_utf8(&g_vt, (const char *)buf, (int)len);
            pump();
        }
        if (g_lock_ok) LeaveCriticalSection(&g_lock);
        g_depth--;
        if (written) *written = len;
        return TRUE;
    }
    return real_WriteFile(h, buf, len, written, ov);
}

/* ---------------- IAT Patching ---------------- */

static BOOL patch_slot(PVOID *slot, PVOID target, PVOID replacement)
{
    DWORD old;
    if (*slot != target) return FALSE;
    if (!VirtualProtect(slot, sizeof(PVOID), PAGE_READWRITE, &old)) return FALSE;
    *slot = replacement;
    VirtualProtect(slot, sizeof(PVOID), old, &old);
    return TRUE;
}

static int g_patched;

static void patch_module(HMODULE mod)
{
    BYTE *base = (BYTE *)mod;
    IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER *)base;
    IMAGE_NT_HEADERS *nt;
    IMAGE_DATA_DIRECTORY dir;
    IMAGE_IMPORT_DESCRIPTOR *imp;
    PVOID pW = (PVOID)real_WriteConsoleW;
    PVOID pA = (PVOID)real_WriteConsoleA;
    PVOID pF = (PVOID)real_WriteFile;

    if (!base || dos->e_magic != IMAGE_DOS_SIGNATURE) return;
    nt = (IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return;

    dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return;

    for (imp = (IMAGE_IMPORT_DESCRIPTOR *)(base + dir.VirtualAddress);
         imp->Name; imp++) {
        IMAGE_THUNK_DATA *orig;
        IMAGE_THUNK_DATA *thunk;

        if (!imp->FirstThunk) continue;
        orig = (IMAGE_THUNK_DATA *)(base +
               (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
        thunk = (IMAGE_THUNK_DATA *)(base + imp->FirstThunk);

        for (; orig->u1.AddressOfData; orig++, thunk++) {
            IMAGE_IMPORT_BY_NAME *nm;
            const char *name;

            if (IMAGE_SNAP_BY_ORDINAL(orig->u1.Ordinal)) continue;
            nm = (IMAGE_IMPORT_BY_NAME *)(base + orig->u1.AddressOfData);
            name = (const char *)nm->Name;

            if (strcmp(name, "WriteConsoleW") == 0) {
                if (patch_slot((PVOID *)&thunk->u1.Function, pW, (PVOID)hook_WriteConsoleW)) g_patched++;
            } else if (strcmp(name, "WriteConsoleA") == 0) {
                if (patch_slot((PVOID *)&thunk->u1.Function, pA, (PVOID)hook_WriteConsoleA)) g_patched++;
            } else if (strcmp(name, "WriteFile") == 0) {
                if (patch_slot((PVOID *)&thunk->u1.Function, pF, (PVOID)hook_WriteFile)) g_patched++;
            } else if (strcmp(name, "GetConsoleMode") == 0) {
                if (patch_slot((PVOID *)&thunk->u1.Function, (PVOID)real_GetConsoleMode,
                               (PVOID)hook_GetConsoleMode)) g_patched++;
            } else if (strcmp(name, "SetConsoleMode") == 0) {
                if (patch_slot((PVOID *)&thunk->u1.Function, (PVOID)real_SetConsoleMode,
                               (PVOID)hook_SetConsoleMode)) g_patched++;
            }
        }
    }
}

static void patch_all_modules(void)
{
    HANDLE snap;
    MODULEENTRY32 me;

    snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE) {
        patch_module(GetModuleHandleW(NULL));
        return;
    }
    me.dwSize = sizeof(me);
    if (Module32First(snap, &me)) {
        do {
            patch_module((HMODULE)me.modBaseAddr);
        } while (Module32Next(snap, &me));
    }
    CloseHandle(snap);
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);

        real_WriteConsoleW = (PFN_WriteConsoleW)GetProcAddress(
            GetModuleHandleW(L"kernel32.dll"), "WriteConsoleW");
        real_WriteConsoleA = (PFN_WriteConsoleA)GetProcAddress(
            GetModuleHandleW(L"kernel32.dll"), "WriteConsoleA");
        real_WriteFile = (PFN_WriteFile)GetProcAddress(
            GetModuleHandleW(L"kernel32.dll"), "WriteFile");
        real_GetConsoleMode = (PFN_GetConsoleMode)GetProcAddress(
            GetModuleHandleW(L"kernel32.dll"), "GetConsoleMode");
        real_SetConsoleMode = (PFN_SetConsoleMode)GetProcAddress(
            GetModuleHandleW(L"kernel32.dll"), "SetConsoleMode");

        if (real_WriteConsoleW && real_WriteConsoleA && real_WriteFile) {
            HANDLE h0;

            InitializeCriticalSection(&g_lock);
            g_lock_ok = 1;
            patch_all_modules();

            h0 = out_handle();
            if (h0) prepare(h0);

            /* Signal the launcher: DLL is loaded and initialized */
            {
                wchar_t evname[64];
                HANDLE ev;
                _snwprintf(evname, 64, L"Local\\vtconhook-%lu",
                           (unsigned long)GetCurrentProcessId());
                ev = OpenEventW(EVENT_MODIFY_STATE, FALSE, evname);
                if (ev) { SetEvent(ev); CloseHandle(ev); }
                if (getenv("VTCON_DEBUG")) {
                    char p2[MAX_PATH];
                    const char *t = getenv("TEMP");
                    FILE *f2;
                    if (!t) t = ".";
                    _snprintf(p2, sizeof(p2), "%s\\vtcon-%lu.log", t,
                              (unsigned long)GetCurrentProcessId());
                    f2 = fopen(p2, "a");
                    if (f2) {
                        fprintf(f2, "event open=%s err=%lu\n",
                                ev ? "ok" : "fail",
                                (unsigned long)GetLastError());
                        fclose(f2);
                    }
                }
            }

            /* Always write one log line as reliable evidence of whether injection succeeded */
            {
                char path[MAX_PATH];
                const char *tmp = getenv("TEMP");
                FILE *f;
                if (!tmp) tmp = ".";
                _snprintf(path, sizeof(path), "%s\\vtcon-%lu.log", tmp,
                          (unsigned long)GetCurrentProcessId());
                f = fopen(path, "a");
                if (f) {
                    CONSOLE_SCREEN_BUFFER_INFO bi2;
                    int cols = 0, rows = 0;
                    if (h0 && GetConsoleScreenBufferInfo(h0, &bi2)) {
                        cols = bi2.srWindow.Right - bi2.srWindow.Left + 1;
                        rows = bi2.srWindow.Bottom - bi2.srWindow.Top + 1;
                    }
                    fprintf(f, "attach pid=%lu patched=%d console=%s %dx%d wt=%s term=%s\n",
                            (unsigned long)GetCurrentProcessId(), g_patched,
                            h0 ? "yes" : "no", cols, rows,
                            getenv("WT_SESSION") ? "y" : "n",
                            getenv("TERM") ? getenv("TERM") : "-");
                    fclose(f);
                }
            }
        }
    } else if (reason == DLL_PROCESS_DETACH) {
        /* Cursor is hidden during rendering; restore it on exit so it doesn't stay invisible */
        if (g_ready && g_out) {
            CONSOLE_CURSOR_INFO ci;
            ci.dwSize = 25;
            ci.bVisible = TRUE;
            SetConsoleCursorInfo(g_out, &ci);
        }
    }
    return TRUE;
}
