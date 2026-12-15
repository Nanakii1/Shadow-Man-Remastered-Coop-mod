#!/bin/sh
# Cross-compile with MinGW-w64 (Linux, WSL or MSYS2)
x86_64-w64-mingw32-gcc -O2 -Wall -Wno-unused-function -Wno-unused-variable -Wno-misleading-indentation \
  -Wno-strict-aliasing -Wno-unused-but-set-variable -shared -s \
  -o release/coopmod_xaudio.dll src/coopmod.c src/exports.def -static-libgcc -lws2_32
