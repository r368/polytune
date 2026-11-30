#!/bin/sh
# Builds and runs the note-editor tests: normal -O2 build, then the concurrency test under TSan.
set -e
cd "$(dirname "$0")"
FLAGS="-std=c++17 -Wall -Wextra -Wshadow -Wpedantic"
g++ $FLAGS -O2 test_notes.cpp ../../src/notes/NoteSession.cpp -o test_notes -lpthread
./test_notes
if echo 'int main(){}' | g++ -fsanitize=thread -x c++ - -o /dev/null 2>/dev/null; then
  g++ $FLAGS -O1 -g -fsanitize=thread test_notes.cpp ../../src/notes/NoteSession.cpp -o test_notes_tsan -lpthread
  TSAN_OPTIONS="halt_on_error=1" ./test_notes_tsan concurrency
else
  echo "TSan not available, skipped"
fi
