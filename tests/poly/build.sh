#!/bin/sh
# Builds and runs the PolyTuner test program. Output WAVs go to ./out/
set -e
cd "$(dirname "$0")"
mkdir -p out
g++ -std=c++17 -O2 -Wall -Wextra -Wshadow -Wconversion -Wno-sign-conversion -o test_poly test_poly.cpp
[ "$1" = "--no-run" ] || ./test_poly out
