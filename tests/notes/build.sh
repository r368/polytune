#!/bin/sh
# Builds and runs the note-editor tests: normal -O2 build (all tests), then the concurrency test
# (audio-thread capture of pitch + waveform and override lookups vs message-thread edits) under TSan.
set -e
cd "$(dirname "$0")"
FLAGS="-std=c++17 -Wall -Wextra -Wshadow -Wpedantic"
SRC="test_notes.cpp ../../src/notes/NoteSession.cpp"
g++ $FLAGS -O2 $SRC -o test_notes -lpthread
./test_notes
if echo 'int main(){}' | g++ -fsanitize=thread -x c++ - -o /dev/null 2>/dev/null; then
  g++ $FLAGS -O1 -g -fsanitize=thread $SRC -o test_notes_tsan -lpthread
  TSAN_OPTIONS="halt_on_error=1" ./test_notes_tsan concurrency
else
  echo "TSan not available, skipped"
fi
