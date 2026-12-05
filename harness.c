/*
 * harness.c - Automation harness: open a console, run a command in it, and kill it after N seconds
 * Used to capture raw output of target programs unattended (paired with vtcon's dump)
 *
 *   harness.exe <seconds> <command> [args...]
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <stdio.h>

static HANDLE g_job;

static void build_cmdline(wchar_t *out, size_t cap, int argc, wchar_t **argv, int start)
{
    size_t n = 0;
    int i;
    out[0] = 0;
    for (i = start; i < argc; i++) {
        const wchar_t *s = argv[i];
        int q = (s[0] == 0) || wcspbrk(s, L" \t\"") != NULL;
        if (i > start && n + 1 < cap) out[n++] = L' ';
        if (!q) {
            while (*s && n + 1 < cap) out[n++] = *s++;
        } else {
            if (n + 1 < cap) out[n++] = L'"';
            while (*s && n + 2 < cap) {
                if (*s == L'"') out[n++] = L'\\';
                if (n + 1 < cap) out[n++] = *s++;
            }
            if (n + 1 < cap) out[n++] = L'"';
        }
    }
    if (n < cap) out[n] = 0;
}

int main(void)
{
    int argc = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    wchar_t cmdline[32768];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    HANDLE conin, conout;
    int secs;

    if (argc < 3) {
        fprintf(stderr, "harness <seconds> <command> [args...]\n");
        return 2;
    }
    secs = _wtoi(argv[1]);
    if (secs <= 0) secs = 5;

    if (!AllocConsole()) {
        DWORD e = GetLastError();
        if (e != ERROR_ACCESS_DENIED) fprintf(stderr, "AllocConsole: %lu\n", (unsigned long)e);
    }

    conout = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                         OPEN_EXISTING, 0, NULL);
    conin = CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                        OPEN_EXISTING, 0, NULL);
    if (!conout || conout == INVALID_HANDLE_VALUE ||
        !conin || conin == INVALID_HANDLE_VALUE)
        fprintf(stderr, "no console handles (conout=%p conin=%p err=%lu)\n",
                (void *)conout, (void *)conin, (unsigned long)GetLastError());

    SetStdHandle(STD_OUTPUT_HANDLE, conout);
    SetStdHandle(STD_ERROR_HANDLE, conout);
    SetStdHandle(STD_INPUT_HANDLE, conin);

    build_cmdline(cmdline, 32768, argc, argv, 2);

    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);

    /* Omit STARTF_USESTDHANDLES so the child process automatically inherits this console */
    {
        HANDLE job = CreateJobObjectW(NULL, NULL);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jl;
        ZeroMemory(&jl, sizeof(jl));
        jl.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jl, sizeof(jl));
        g_job = job;
    }

    if (!CreateProcessW(NULL, cmdline, NULL, NULL, FALSE,
                        CREATE_UNICODE_ENVIRONMENT | CREATE_NEW_CONSOLE |
                        CREATE_SUSPENDED, NULL, NULL, &si, &pi)) {
        fprintf(stderr, "CreateProcess failed: %lu\n", (unsigned long)GetLastError());
        return 2;
    }

    {
        DWORD list[8];
        DWORD c = GetConsoleProcessList(list, 8);
        fprintf(stderr, "console processes=%lu childpid=%lu\n",
                (unsigned long)c, (unsigned long)pi.dwProcessId);
    }

    if (g_job) AssignProcessToJobObject(g_job, pi.hProcess);
    ResumeThread(pi.hThread);

    {
        DWORD wr = WaitForSingleObject(pi.hProcess, (DWORD)secs * 1000);
        DWORD ec = 0;
        if (wr == WAIT_OBJECT_0) {
            GetExitCodeProcess(pi.hProcess, &ec);
            fprintf(stderr, "child exited by itself, code=%lu\n", (unsigned long)ec);
        } else {
            fprintf(stderr, "child still alive after %d s -> killed\n", secs);
        }
        if (g_job) CloseHandle(g_job);
        TerminateProcess(pi.hProcess, 0);
    }
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    FreeConsole();
    return 0;
}
