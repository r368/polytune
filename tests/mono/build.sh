#!/bin/sh
# Builds and runs the MonoTuner tests. Usage: ./build.sh [test-number|perf]
set -e
cd "$(dirname "$0")"
mkdir -p out
g++ -std=c++17 -O2 -Wall -Wextra -Wshadow -Wpedantic -DOUT_DIR="\"$(pwd)/out\"" test_mono.cpp -o test_mono
./test_mono "$@"
