#!/bin/sh
# Builds PauseToSkip.red. Needs mingw-w64.
set -e
cd "$(dirname "$0")"
x86_64-w64-mingw32-g++ -std=c++20 -O2 -Wall -Wextra -fno-exceptions -fno-rtti -shared -static -s \
    PauseToSkip.cpp -o PauseToSkip.red -lgdi32
