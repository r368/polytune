# DSP and note-editor unit tests (no JUCE). Run with: cmake -S tests -B build-tests && cmake --build build-tests && ctest --test-dir build-tests
cmake_minimum_required(VERSION 3.22)
project(PolyTuneTests CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
if(MSVC)
  add_compile_options(/W3 /D_USE_MATH_DEFINES /D_CRT_SECURE_NO_WARNINGS)
else()
  add_compile_options(-O2 -Wall -Wextra)
endif()
find_package(Threads REQUIRED)
enable_testing()

set(OUT ${CMAKE_CURRENT_BINARY_DIR}/out)
file(MAKE_DIRECTORY ${OUT})

add_executable(test_mono mono/test_mono.cpp)
target_compile_definitions(test_mono PRIVATE OUT_DIR="${OUT}")
add_test(NAME mono COMMAND test_mono)

add_executable(test_poly poly/test_poly.cpp)
add_test(NAME poly COMMAND test_poly ${OUT})

add_executable(test_mono_controls mono/test_mono_controls.cpp)
add_test(NAME mono_controls COMMAND test_mono_controls)

add_executable(test_poly_controls poly/test_poly_controls.cpp)
add_test(NAME poly_controls COMMAND test_poly_controls)

# VoiceCorrector unit tests and level / distortion tests (both engines)
add_executable(test_corrector correction/test_corrector.cpp)
add_test(NAME corrector COMMAND test_corrector)

add_executable(test_level correction/test_level.cpp)
add_test(NAME level COMMAND test_level)

add_executable(test_notes notes/test_notes.cpp ${CMAKE_CURRENT_SOURCE_DIR}/../src/notes/NoteSession.cpp)
target_link_libraries(test_notes PRIVATE Threads::Threads)
add_test(NAME notes COMMAND test_notes)

# Timeline features: timing edits (WSOLA), takes, beat lock, from-store playback
add_executable(test_timeline notes/test_timeline.cpp ${CMAKE_CURRENT_SOURCE_DIR}/../src/notes/NoteSession.cpp)
target_link_libraries(test_timeline PRIVATE Threads::Threads)
add_test(NAME timeline COMMAND test_timeline)

# Live features: breath / sibilant protection and octave guard (both engines)
add_executable(test_protect correction/test_protect.cpp)
add_test(NAME protect COMMAND test_protect)

# Live features: ultra-low-latency mono mode (reported vs actual latency)
add_executable(test_live_latency mono/test_live_latency.cpp)
add_test(NAME live_latency COMMAND test_live_latency)

# Live features: harmonies and doubles (HarmonyEngine)
add_executable(test_harmony live/test_harmony.cpp)
add_test(NAME harmony COMMAND test_harmony)

# Live features: key detection from the sung pitch
add_executable(test_keydetect live/test_keydetect.cpp)
add_test(NAME keydetect COMMAND test_keydetect)

# Phase 3 multi-track: chord track, MIDI guide snapping, MATCH TO LEAD
add_executable(test_multi multi/test_multi.cpp ${CMAKE_CURRENT_SOURCE_DIR}/../src/notes/NoteSession.cpp)
target_link_libraries(test_multi PRIVATE Threads::Threads)
add_test(NAME multi COMMAND test_multi)

# CHARACTER (F4): voice character (gender / brightness / breath / grit / nasal / width, presets, bit-exact Off)
add_executable(test_character live/test_character.cpp)
add_test(NAME character COMMAND test_character)
