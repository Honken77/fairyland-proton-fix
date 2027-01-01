#!/bin/sh
# Builds dinput.dll (32-bit) for Fairyland Online. Needs mingw-w64-gcc.
set -e
cd "$(dirname "$0")"
i686-w64-mingw32-g++ -O2 -std=c++17 -shared -o dinput8.dll fairyfix.cpp \
  -static -static-libgcc -static-libstdc++ -Wl,--kill-at -Wall -Wno-unused-function
i686-w64-mingw32-strip dinput8.dll
echo built "$(pwd)/dinput8.dll"
