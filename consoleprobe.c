/*
 * consoleprobe.c - End-to-end test: open a console, write ANSI, and read the screen buffer back
 *
 * Usage: vtcon.exe consoleprobe.exe
 * Results are written to probe_result.txt in the same directory (bypassing the console to avoid interference)
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <wchar.h>

static int fails;
static FILE *out;

static void logw(const wchar_t *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfwprintf(out, fmt, ap);
    va_end(ap);
    fwprintf(out, L"\n");
}

static void check(const wchar_t *name, const wchar_t *got, const wchar_t *want)
{
    if (wcscmp(got, want) != 0) {
        fails++;
        logw(L"FAIL %-22ls got=[%ls] want=[%ls]", name, got, want);
    } else {
        logw(L"ok   %ls", name);
    }
}

static void read_row(HANDLE con, int y, int cols, wchar_t *buf)
{
    COORD pos;
    DWORD n = 0;
    pos.X = 0;
    pos.Y = (SHORT)y;
    ReadConsoleOutputCharacterW(con, buf, (DWORD)cols, pos, &n);
    buf[n < (DWORD)cols ? n : cols] = 0;
    while (wcslen(buf) > 0 && buf[wcslen(buf) - 1] == L' ') buf[wcslen(buf) - 1] = 0;
}

static void feed(HANDLE con, const wchar_t *s)
{
    DWORD n = 0;
    WriteConsoleW(con, s, (DWORD)wcslen(s), &n, NULL);
}

int main(void)
{
    HANDLE con;
    wchar_t buf[256];
    CONSOLE_SCREEN_BUFFER_INFO bi;

    out = _wfopen(L"probe_result.txt", L"w, ccs=UTF-8");
    if (!out) return 2;

    if (!GetConsoleWindow()) AllocConsole();

    con = GetStdHandle(STD_OUTPUT_HANDLE);
    {
        DWORD mode;
        if (!con || !GetConsoleMode(con, &mode)) {
            con = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                              OPEN_EXISTING, 0, NULL);
            SetStdHandle(STD_OUTPUT_HANDLE, con);
        }
    }
    if (!con || con == INVALID_HANDLE_VALUE) {
        logw(L"FAIL cannot acquire console handle");
        fclose(out);
        return 2;
    }

    /* Point stderr to the same console so the stderr channel can be verified */
    {
        HANDLE e = GetStdHandle(STD_ERROR_HANDLE);
        DWORD m;
        if (!e || !GetConsoleMode(e, &m)) SetStdHandle(STD_ERROR_HANDLE, con);
    }

    GetConsoleScreenBufferInfo(con, &bi);
    logw(L"console %dx%d", bi.srWindow.Right - bi.srWindow.Left + 1,
         bi.srWindow.Bottom - bi.srWindow.Top + 1);

    /* 1. Clear screen + cursor positioning + color */
    feed(con, L"\x1b[2J\x1b[1;1HHello");
    read_row(con, 0, 20, buf);
    check(L"cursor+text", buf, L"Hello");

    /* 2. CUP jump to specific position */
    feed(con, L"\x1b[2;5Habc");
    read_row(con, 1, 20, buf);
    check(L"CUP row 2 col 5", buf, L"    abc");

    /* 3. Wide CJK characters occupy two columns */
    feed(con, L"\x1b[3;1H中文");
    read_row(con, 2, 20, buf);
    check(L"wide chars", buf, L"中文");

    /* 4. Full-screen redraw must not produce duplicate lines (classic winpty bug) */
    {
        int y;
        int dup = 0;
        for (y = 4; y < 10; y++) {
            read_row(con, y, 20, buf);
            if (buf[0]) dup++;
        }
        check(L"no duplicate ghosts", dup == 0 ? L"" : L"yes", L"");
    }

    /* 5. Overwrite (redraw at the same position) */
    feed(con, L"\x1b[1;1H12345");
    read_row(con, 0, 20, buf);
    check(L"overwrite", buf, L"12345");

    /* 6. Attributes: red text */
    feed(con, L"\x1b[2J\x1b[1;1H\x1b[31mR");
    {
        COORD pos = {0, 0};
        WORD attr = 0;
        DWORD n = 0;
        ReadConsoleOutputAttribute(con, &attr, 1, pos, &n);
        logw(L"%ls red attribute got=0x%02x", (attr & 0x0f) == 4 ? L"ok  " : L"FAIL", attr);
        if ((attr & 0x0f) != 4) fails++;
    }

    /* 7. Writes to stderr must also be intercepted (TUI apps often draw to stderr) */
    {
        HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
        DWORD n = 0;
        if (err && err != INVALID_HANDLE_VALUE &&
            WriteConsoleW(err, L"\x1b[7;1Hstderr",
                          (DWORD)wcslen(L"\x1b[7;1Hstderr"), &n, NULL)) {
            read_row(con, 6, 20, buf);
            check(L"stderr channel", buf, L"stderr");
        } else {
            logw(L"skip stderr channel (handle not writable)");
        }
    }

    logw(L"");
    logw(fails ? L"FAILED (%d)" : L"PASSED (%d)", fails);
    fclose(out);

    if (!getenv("VTCON_KEEP_CONSOLE")) FreeConsole();
    return fails ? 1 : 0;
}
