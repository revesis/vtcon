# vtcon

A lightweight VT100/xterm ANSI escape sequence renderer for legacy Windows consoles (such as Windows 7 without ConPTY).

`vtcon` keeps the target process attached to a real Windows console (so `isatty` / `process.stdout.isTTY` remains `true`) while intercepting console output APIs via DLL injection and IAT hooking, feeding the output through an in-memory VT parser and virtual screen, and incrementally rendering cell diffs back to the Win32 console.

## How It Works

1. **`vtcon.exe` (`inject.c`)**: Launches the target command suspended with ANSI-friendly environment variables (`TERM=xterm-256color`, `COLORTERM=truecolor`, `WT_SESSION`, etc.), injects `vtconhook.dll`, and monitors child processes to inject into spawned subprocesses.
2. **`vtconhook.dll` (`hook.c`, `vt.c`, `render.c`)**:
   - Patches `kernel32.dll` IAT entries (`WriteConsoleW`, `WriteConsoleA`, `WriteFile`, `GetConsoleMode`, `SetConsoleMode`) across loaded modules.
   - Spoofs the `ENABLE_VIRTUAL_TERMINAL_PROCESSING` (`0x0004`) flag in `GetConsoleMode` so runtimes such as Node.js/libuv emit raw ANSI sequences instead of stripping them.
   - Parses VT100/xterm sequences into a virtual screen (`vt.c`) and incrementally writes changed cell runs back to the Win32 console (`render.c`).

## Usage

Keep `vtcon.exe` and `vtconhook.dll` in the same directory and run:

```cmd
vtcon.exe <command> [args...]
```

Examples:

```cmd
vtcon.exe node app.js
vtcon.exe cmd /c dir
```

### Debugging

- Set `VTCON_DEBUG=1` to write frame/hook diagnostics to `vtcon_debug.log` and `%TEMP%\vtcon-<pid>.log`.
- Hook attach logs (`%TEMP%\vtcon-<pid>.log`), raw output dumps (`%TEMP%\vtcon-<pid>.dump`), and screen snapshots (`%TEMP%\vtcon-<pid>.screen`) are written to `%TEMP%`.

## Building from Source

### On Windows (MSYS2 / MinGW-w64)

```bash
./build.sh
```

### Cross-compiling on Linux (MinGW-w64)

```bash
CC=x86_64-w64-mingw32-gcc ./build.sh
```

This produces `vtcon.exe`, `vtconhook.dll`, and `vtselftest.exe`.

## Testing

- **Parser/screen unit tests** (`selftest.c`, no console required):
  - Windows: `vtselftest.exe`
  - Linux native: `gcc -O2 -Wall -Wextra -Wno-unused-parameter -o /tmp/vtselftest selftest.c vt.c && /tmp/vtselftest`
- **End-to-end console probe** (`consoleprobe.c`):
  - Compile with `x86_64-w64-mingw32-gcc -O2 -Wall -Wextra -Wno-unused-parameter -o consoleprobe.exe consoleprobe.c`
  - Run `vtcon.exe consoleprobe.exe` on Windows and check `probe_result.txt`.
- **Utilities**: `harness.c` (timed console capture harness) and `sendinput.c` (console keystroke injector).
