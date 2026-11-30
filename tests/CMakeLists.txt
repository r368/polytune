# DSP and note-editor unit tests (no JUCE). Run with: cmake -S tests -B build-tests && cmake --build build-tests && ctest --test-dir build-tests
cmake_minimum_required(VERSION 3.22)
project(PolyTuneTests CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
if(MSVC)
  add_compile_options(/O2 /W3 /D_USE_MATH_DEFINES /D_CRT_SECURE_NO_WARNINGS)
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

add_executable(test_notes notes/test_notes.cpp ${CMAKE_CURRENT_SOURCE_DIR}/../src/notes/NoteSession.cpp)
target_link_libraries(test_notes PRIVATE Threads::Threads)
add_test(NAME notes COMMAND test_notes)
