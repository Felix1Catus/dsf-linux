#!/bin/sh
# Build DSFRemaster.asi (32-bit Windows DLL) with llvm-mingw, on Linux or in Git Bash on Windows.
#   sh build.sh [path/to/Driver.exe.orig]
# Needs i686-w64-mingw32-clang on PATH (https://github.com/mstorsjo/llvm-mingw, tested with 20261117),
# or LLVM_MINGW=/path/to/llvm-mingw. src/engine_sigs.h is generated from YOUR original Driver.exe
# (v1.04.1114) the first time; it holds byte signatures of the game, so it is not in the repository.
set -e
cd "$(dirname "$0")"
CC=i686-w64-mingw32-clang
[ -n "$LLVM_MINGW" ] && CC="$LLVM_MINGW/bin/i686-w64-mingw32-clang"
if [ ! -f src/engine_sigs.h ]; then
  EXE="${1:-../../Driver.exe.orig}"
  [ -f "$EXE" ] || { echo "src/engine_sigs.h is missing: run  sh build.sh /path/to/original/Driver.exe" >&2; exit 1; }
  python3 tools/gen_sigs.py "$EXE" src/engine_sigs.h
fi
mkdir -p dist
"$CC" -O2 -std=gnu11 -Wall -Wextra -Wno-unused-parameter -Wno-cast-function-type \
  -shared -static -s -Wl,--subsystem,windows \
  -o dist/DSFRemaster.asi src/*.c -luser32 -lkernel32
ls -la dist/DSFRemaster.asi
