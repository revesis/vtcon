#!/usr/bin/env bash
# Build vtcon: launcher + injected DLL + parser self-test
set -e
cd "$(dirname "$0")"

CC=${CC:-gcc}
CFLAGS="-O2 -Wall -Wextra -Wno-unused-parameter"

echo "[1/3] vtselftest"
$CC $CFLAGS -o vtselftest.exe selftest.c vt.c

echo "[2/3] vtconhook.dll"
$CC -O2 -Wall -Wextra -Wno-unused-parameter -shared -o vtconhook.dll \
    hook.c vt.c render.c -Wl,--kill-at -static-libgcc

echo "[3/3] vtcon.exe"
$CC $CFLAGS -o vtcon.exe inject.c -lshell32 -static-libgcc

echo "done: vtcon.exe / vtconhook.dll / vtselftest.exe"
