#!/bin/sh
# Builds PauseToSkip.red. Needs mingw-w64.
set -e
cd "$(dirname "$0")"
zstd="$(mktemp)"
trap 'rm -f "$zstd"' EXIT
x86_64-w64-mingw32-gcc -O2 -w -c third_party/zstd/zstddeclib.c -o "$zstd"
x86_64-w64-mingw32-g++ -std=c++20 -O2 -Wall -Wextra -fno-exceptions -fno-rtti -shared -static -s \
    PauseToSkip.cpp "$zstd" -o PauseToSkip.red -lgdi32 -lbcrypt
