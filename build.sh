#!/bin/sh
set -e
cd "$(dirname "$0")"
x86_64-w64-mingw32-windres src/app.rc -O coff -o src/app.res.o
x86_64-w64-mingw32-g++ -O2 -std=c++17 -municode -mwindows \
  -fno-exceptions -fno-rtti \
  -static -static-libgcc -static-libstdc++ \
  src/main.cpp src/app.res.o -o AudioToggle.exe \
  -lole32 -lshell32 -lgdi32 -lgdiplus -ladvapi32 -lpropsys -luuid -lwinmm
x86_64-w64-mingw32-strip AudioToggle.exe
ls -lh AudioToggle.exe
