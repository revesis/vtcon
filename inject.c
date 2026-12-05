/*
 * inject.c - Launcher: inject vtconhook.dll into the target process and run it
 *
 *   vtcon.exe <command> [args...]
 *   vtcon.exe cmd /c dir
 *   vtcon.exe node app.js
 *
 * The target process keeps the real console so isTTY remains true; output is intercepted by the DLL.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <stdio.h>
#include <wchar.h>
#include <tlhelp32.h>

#define MAXPROC 2048

/* ---- Follow child processes: a CLI may spawn its TUI inside a broker/daemon child process ---- */

static DWORD g_seen[MAXPROC];
static int   g_seen_n;
static volatile LONG g_stop;
static wchar_t g_dll[MAX_PATH];

static int seen_pid(DWORD pid)
{
    int i;
    for (i = 0; i < g_seen_n; i++) if (g_seen[i] == pid) return 1;
    return 0;
}

static void mark_pid(DWORD pid)
{
    if (g_seen_n < MAXPROC) g_seen[g_seen_n++] = pid;
}

static int inject_pid(DWORD pid, const wchar_t *dll)
{
    size_t bytes = (wcslen(dll) + 1) * sizeof(wchar_t);
    HANDLE hp, th;
    void *remote;
    DWORD rc = 0;
    FARPROC load_lib = GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW");

    hp = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_VM_OPERATION |
                     PROCESS_VM_WRITE | PROCESS_VM_READ, FALSE, pid);
    if (!hp) return 0;
    remote = VirtualAllocEx(hp, NULL, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remote) { CloseHandle(hp); return 0; }
    if (!WriteProcessMemory(hp, remote, dll, bytes, NULL)) {
        VirtualFreeEx(hp, remote, 0, MEM_RELEASE);
        CloseHandle(hp);
        return 0;
    }
    th = CreateRemoteThread(hp, NULL, 0, (LPTHREAD_START_ROUTINE)load_lib, remote, 0, NULL);
    if (!th) { CloseHandle(hp); return 0; }
    WaitForSingleObject(th, 10000);
    GetExitCodeThread(th, &rc);
    CloseHandle(th);
    CloseHandle(hp);
    return rc != 0;
}

static void follow_children(DWORD root)
{
    static DWORD pids[MAXPROC], ppids[MAXPROC];
    static char desc[MAXPROC];

    while (!g_stop) {
        PROCESSENTRY32 pe;
        HANDLE snap;
        int n = 0, i, j, changed, alive = 0;

        snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap == INVALID_HANDLE_VALUE) { Sleep(300); continue; }
        pe.dwSize = sizeof(pe);
        if (Process32First(snap, &pe)) {
            do {
                if (n < MAXPROC) {
                    pids[n] = pe.th32ProcessID;
                    ppids[n] = pe.th32ParentProcessID;
                    n++;
                }
            } while (Process32Next(snap, &pe));
        }
        CloseHandle(snap);

        for (i = 0; i < n; i++) if (pids[i] == root) alive = 1;
        if (!alive) return;

        memset(desc, 0, sizeof(desc));
        do {
            changed = 0;
            for (i = 0; i < n; i++) {
                int isdesc;
                if (desc[i]) continue;
                isdesc = (ppids[i] == root);
                for (j = 0; !isdesc && j < n; j++)
                    if (pids[j] == ppids[i] && desc[j]) isdesc = 1;
                if (isdesc) { desc[i] = 1; changed = 1; }
            }
        } while (changed);

        for (i = 0; i < n; i++) {
            if (!desc[i] || pids[i] == root || seen_pid(pids[i])) continue;
            mark_pid(pids[i]);
            inject_pid(pids[i], g_dll);
        }
        Sleep(200);
    }
}

static DWORD WINAPI follow_thread(LPVOID param)
{
    follow_children((DWORD)(ULONG_PTR)param);
    return 0;
}

static void die(const wchar_t *msg, DWORD err)
{
    fwprintf(stderr, L"vtcon: %ls (error %lu)\n", msg, (unsigned long)err);
}

/* Join argv back into a command line using Windows quoting rules */
static void build_cmdline(wchar_t *out, size_t cap, int argc, wchar_t **argv, int start)
{
    size_t n = 0;
    int i;
    out[0] = 0;
    for (i = start; i < argc; i++) {
        const wchar_t *s = argv[i];
        int need_quote = (s[0] == 0) || wcspbrk(s, L" \t\"") != NULL;
        if (i > start && n + 1 < cap) out[n++] = L' ';

        if (!need_quote) {
            while (*s && n + 1 < cap) out[n++] = *s++;
        } else {
            if (n + 1 < cap) out[n++] = L'"';
            while (*s && n + 2 < cap) {
                if (*s == L'"') { out[n++] = L'\\'; }
                if (n + 1 < cap) out[n++] = *s++;
            }
            if (n + 1 < cap) out[n++] = L'"';
        }
    }
    if (n < cap) out[n] = 0;
}

static int dll_next_to_me(wchar_t *path, DWORD cap)
{
    DWORD n = GetModuleFileNameW(NULL, path, cap);
    DWORD i;
    if (n == 0 || n >= cap) return 0;
    for (i = n; i > 0; i--) {
        if (path[i - 1] == L'\\' || path[i - 1] == L'/') { path[i] = 0; break; }
    }
    wcsncat(path, L"vtconhook.dll", cap - wcslen(path) - 1);
    return 1;
}

int main(void)
{
    int argc = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    wchar_t cmdline[32768];
    wchar_t dll[MAX_PATH];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    size_t bytes;
    void *remote;
    HMODULE k32;
    FARPROC load_lib;
    HANDLE thread;
    HANDLE ev = NULL;
    wchar_t evname[64];
    DWORD wait_res, remote_res = 0, code = 0;

    if (argc < 2) {
        fwprintf(stderr,
            L"Usage: vtcon <command> [args...]\n"
            L"  Example: vtcon node app.js\n"
            L"           vtcon cmd /c dir\n");
        return 2;
    }
    if (!dll_next_to_me(dll, MAX_PATH)) {
        die(L"cannot locate vtconhook.dll", GetLastError());
        return 2;
    }
    if (GetFileAttributesW(dll) == INVALID_FILE_ATTRIBUTES) {
        fwprintf(stderr, L"vtcon: cannot find %ls\n", dll);
        return 2;
    }

    build_cmdline(cmdline, 32768, argc, argv, 1);

    /* Make the target process believe it is running inside an ANSI-capable terminal.
       Otherwise the Win32 console is treated as non-ANSI and falls back to line-by-line append rendering. */
    SetEnvironmentVariableW(L"WT_SESSION", L"vtcon-0000-0000-0000-000000000001");
    SetEnvironmentVariableW(L"TERM", L"xterm-256color");
    SetEnvironmentVariableW(L"COLORTERM", L"truecolor");
    SetEnvironmentVariableW(L"TERM_PROGRAM", L"vtcon");
    SetEnvironmentVariableW(L"TERM_PROGRAM_VERSION", L"1.0");
    SetEnvironmentVariableW(L"MSYSTEM", L"MINGW64");
    SetEnvironmentVariableW(L"ANSICON", L"1");
    SetEnvironmentVariableW(L"ConEmuANSI", L"ON");
    SetEnvironmentVariableW(L"FORCE_COLOR", L"3");

    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput  = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError  = GetStdHandle(STD_ERROR_HANDLE);

    if (!CreateProcessW(NULL, cmdline, NULL, NULL, TRUE,
                        CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT,
                        NULL, NULL, &si, &pi)) {
        die(L"CreateProcess failed", GetLastError());
        return 2;
    }

    /* Create the event before injection: DllMain runs synchronously inside LoadLibrary */
    _snwprintf(evname, 64, L"Local\\vtconhook-%lu", (unsigned long)pi.dwProcessId);
    ev = CreateEventW(NULL, TRUE, FALSE, evname);

    bytes = (wcslen(dll) + 1) * sizeof(wchar_t);
    remote = VirtualAllocEx(pi.hProcess, NULL, bytes, MEM_COMMIT | MEM_RESERVE,
                            PAGE_READWRITE);
    if (!remote || !WriteProcessMemory(pi.hProcess, remote, dll, bytes, NULL)) {
        DWORD e = GetLastError();
        TerminateProcess(pi.hProcess, 3);
        die(L"failed to write DLL path into target process", e);
        return 2;
    }

    k32 = GetModuleHandleW(L"kernel32.dll");
    load_lib = GetProcAddress(k32, "LoadLibraryW");
    thread = CreateRemoteThread(pi.hProcess, NULL, 0,
                                (LPTHREAD_START_ROUTINE)load_lib, remote, 0, NULL);
    if (!thread) {
        DWORD e = GetLastError();
        TerminateProcess(pi.hProcess, 3);
        die(L"CreateRemoteThread failed", e);
        return 2;
    }

    wait_res = WaitForSingleObject(thread, 15000);
    if (wait_res == WAIT_OBJECT_0) GetExitCodeThread(thread, &remote_res);
    CloseHandle(thread);

    {
        DWORD hooked = 0;
        const wchar_t *base = argv[1];
        const wchar_t *p;

        for (p = base; *p; p++)
            if (*p == L'\\' || *p == L'/') base = p + 1;

    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);

        if (wait_res == WAIT_OBJECT_0 && remote_res != 0 && ev &&
            WaitForSingleObject(ev, 3000) == WAIT_OBJECT_0)
            hooked = 1;
        if (ev) CloseHandle(ev);

        fprintf(stderr, "[vtcon] target=%ls pid=%lu hook=%s (following children)\n",
                base, (unsigned long)pi.dwProcessId,
                hooked ? "active" : "NOT ACTIVE");

        wcscpy(g_dll, dll);
        {
            HANDLE ft = CreateThread(NULL, 0, follow_thread,
                                     (LPVOID)(ULONG_PTR)pi.dwProcessId, 0, NULL);
            if (ft) CloseHandle(ft);
        }
    }

    WaitForSingleObject(pi.hProcess, INFINITE);
    InterlockedExchange(&g_stop, 1);
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    return (int)code;
}
