#!/bin/bash
# Cross-compiles build/AudioFlow.exe on a Mac. Needs: brew install mingw-w64
set -e
cd "$(dirname "$0")"; mkdir -p ../build/win
T=x86_64-w64-mingw32; I="-I../Sources/CAudioCore/include -D_WIN32_WINNT=0x0A00 -DUNICODE -D_UNICODE -O2 -Wall"
$T-gcc $I -O3 -fassociative-math -fno-signed-zeros -fno-trapping-math -c ../Sources/CAudioCore/audiocore.c -o ../build/win/audiocore.o
$T-gcc $I -c third_party/monocypher.c -o ../build/win/monocypher.o
$T-g++ $I -std=c++17 ../Sources/CAudioCore/flowcore.cpp crypto_win.cpp audio_win.cpp main_win.cpp ../build/win/*.o \
  -o ../build/AudioFlow.exe -municode -mwindows -static -s \
  -lws2_32 -lbcrypt -lole32 -luuid -lavrt -lwinmm -lshell32 -ladvapi32
echo "Built build/AudioFlow.exe"
