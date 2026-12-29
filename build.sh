#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")"
mkdir -p dist

CXX="${CXX:-x86_64-w64-mingw32-g++}"
WINDRES="${WINDRES:-x86_64-w64-mingw32-windres}"

"$WINDRES" src/resource.rc -O coff -o dist/resource.o

"$CXX" \
  -std=c++17 \
  -O2 \
  -Wall -Wextra -Wpedantic \
  -DUNICODE -D_UNICODE \
  -municode -mwindows \
  -static -static-libgcc -static-libstdc++ \
  src/main.cpp \
  src/app.cpp \
  src/audio.cpp \
  src/displays.cpp \
  src/log.cpp \
  src/native_host.cpp \
  src/router.cpp \
  src/settings.cpp \
  src/util.cpp \
  dist/resource.o \
  -o dist/display-audio-router.exe \
  -lole32 -loleaut32 -luuid -lshell32 -luser32 -lgdi32 -ladvapi32 \
  -lcomctl32 -ldwmapi -lpropsys

rm -f dist/resource.o
ls -lh dist/display-audio-router.exe
