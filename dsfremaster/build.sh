#!/bin/sh
# Build DSFRemaster.asi (32-bit Windows DLL) with llvm-mingw, on Linux or in Git Bash on Windows.
#   sh build.sh
# Needs i686-w64-mingw32-clang on PATH (https://github.com/mstorsjo/llvm-mingw, tested with 20261117),
# or LLVM_MINGW=/path/to/llvm-mingw.
set -e
cd "$(dirname "$0")"
CC=i686-w64-mingw32-clang
[ -n "$LLVM_MINGW" ] && CC="$LLVM_MINGW/bin/i686-w64-mingw32-clang"
mkdir -p dist
"$CC" -O2 -std=gnu11 -Wall -Wextra -Wno-unused-parameter -Wno-cast-function-type \
  -shared -static -s -Wl,--subsystem,windows \
  -o dist/DSFRemaster.asi src/*.c -luser32 -lkernel32
ls -la dist/DSFRemaster.asi
