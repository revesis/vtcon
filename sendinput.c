/*
 * sendinput.c - Send keystrokes to a target process's console
 *   sendinput <pid> <text>     \r in text represents Enter
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <stdio.h>
#include <wchar.h>

int main(void)
{
    int argc = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    DWORD pid;
    HANDLE h;
    INPUT_RECORD *rec;
    DWORD n = 0, written = 0;
    const wchar_t *s;
    size_t i, len;

    if (argc < 3) { fprintf(stderr, "sendinput <pid> <text>\n"); return 2; }
    pid = (DWORD)_wtoi(argv[1]);
    s = argv[2];
    len = wcslen(s);

    FreeConsole();   /* Detach first, otherwise AttachConsole fails with ACCESS_DENIED */
    if (!AttachConsole(pid)) {
        fprintf(stderr, "AttachConsole(%lu) failed: %lu\n",
                (unsigned long)pid, (unsigned long)GetLastError());
        return 2;
    }
    h = CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                    OPEN_EXISTING, 0, NULL);
    if (!h || h == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "CONIN$ failed: %lu\n", (unsigned long)GetLastError());
        FreeConsole();
        return 2;
    }

    rec = (INPUT_RECORD *)calloc(len * 2 + 4, sizeof(INPUT_RECORD));
    for (i = 0; i < len; i++) {
        wchar_t c = s[i];
        WORD vk = (WORD)(VkKeyScanW(c) & 0xff);
        if (c == L'\r') vk = VK_RETURN;

        rec[n].EventType = KEY_EVENT;
        rec[n].Event.KeyEvent.bKeyDown = TRUE;
        rec[n].Event.KeyEvent.wRepeatCount = 1;
        rec[n].Event.KeyEvent.wVirtualKeyCode = vk;
        rec[n].Event.KeyEvent.uChar.UnicodeChar = c;
        n++;
        rec[n] = rec[n - 1];
        rec[n].Event.KeyEvent.bKeyDown = FALSE;
        n++;
    }

    if (!WriteConsoleInputW(h, rec, n, &written))
        fprintf(stderr, "WriteConsoleInput failed: %lu\n", (unsigned long)GetLastError());

    CloseHandle(h);
    FreeConsole();
    free(rec);
    return 0;
}
