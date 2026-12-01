cmake_minimum_required(VERSION 3.22)
cmake_policy(SET CMP0091 NEW)
project(PolyTune VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Windows: link the C++ runtime statically so the plugin loads on PCs without the
# Visual C++ Redistributable installed.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
if(APPLE)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "11.0" CACHE STRING "")
endif()

# ARA 2 (Audio Random Access, e.g. Ableton Live 13, Studio One, Logic, Cubase, Reaper): JUCE needs
# Celemony's ARA SDK. JUCE 8.0.4 expects ARA SDK 2.2.0 (JUCE docs/ARA.md). Pass
# -DJUCE_GLOBAL_ARA_SDK_PATH=/path/to/ARA_SDK to use a local copy; otherwise it is fetched here
# (Apache 2.0; only its ARA_API and ARA_Library submodules are needed). -DPOLYTUNE_ARA=OFF builds
# the plain plug-in without ARA.
option(POLYTUNE_ARA "Build PolyTune as an ARA 2 plug-in (VST3 / AU)" ON)
if(POLYTUNE_ARA AND NOT JUCE_GLOBAL_ARA_SDK_PATH)
    include(FetchContent)
    FetchContent_Declare(ARA_SDK
        GIT_REPOSITORY https://github.com/Celemony/ARA_SDK.git
        GIT_TAG releases/2.2.0
        GIT_SHALLOW TRUE
        GIT_SUBMODULES ARA_API ARA_Library
        GIT_SUBMODULES_RECURSE FALSE)
    FetchContent_MakeAvailable(ARA_SDK)   # no CMakeLists.txt in the SDK root: this only downloads it
    set(JUCE_GLOBAL_ARA_SDK_PATH "${ara_sdk_SOURCE_DIR}" CACHE PATH "ARA SDK (umbrella ARA_SDK folder)" FORCE)
endif()
if(POLYTUNE_ARA AND NOT EXISTS "${JUCE_GLOBAL_ARA_SDK_PATH}/ARA_API/ARAInterface.h")
    message(FATAL_ERROR "ARA SDK not found at '${JUCE_GLOBAL_ARA_SDK_PATH}' (expected ARA_API/ARAInterface.h)")
endif()

# JUCE: use a local checkout if JUCE_DIR is given, otherwise fetch it.
if(DEFINED JUCE_DIR)
    add_subdirectory(${JUCE_DIR} JUCE)
else()
    include(FetchContent)
    FetchContent_Declare(JUCE
        GIT_REPOSITORY https://github.com/juce-framework/JUCE.git
        GIT_TAG 8.0.4
        GIT_SHALLOW TRUE)
    FetchContent_MakeAvailable(JUCE)
endif()

set(POLYTUNE_FORMATS VST3 Standalone)
if(APPLE)
    list(APPEND POLYTUNE_FORMATS AU)
endif()

juce_add_plugin(PolyTune
    COMPANY_NAME "Rondell"
    PRODUCT_NAME "PolyTune"
    BUNDLE_ID "com.rondell.polytune"
    PLUGIN_MANUFACTURER_CODE Rndl
    PLUGIN_CODE PlTn
    FORMATS ${POLYTUNE_FORMATS}
    IS_SYNTH FALSE
    NEEDS_MIDI_INPUT TRUE
    NEEDS_MIDI_OUTPUT FALSE
    IS_MIDI_EFFECT FALSE
    EDITOR_WANTS_KEYBOARD_FOCUS TRUE
    COPY_PLUGIN_AFTER_BUILD FALSE
    # ARA 2: the host hands PolyTune each clip's audio (audio sources / playback regions). Non-ARA
    # hosts load the same VST3 / AU as a normal effect.
    IS_ARA_EFFECT ${POLYTUNE_ARA}
    ARA_ANALYSIS_TYPES kARAContentTypeNotes
    ARA_DOCUMENT_ARCHIVE_ID "\"com.rondell.polytune.aradocumentarchive.1\""
    ARA_FACTORY_ID "\"com.rondell.polytune.arafactory\""
    VST3_CATEGORIES Fx Pitch Shift
    AU_MAIN_TYPE kAudioUnitType_MusicEffect)

target_sources(PolyTune PRIVATE
    src/notes/NoteSession.cpp
    src/plugin/NoteEditor.cpp
    src/plugin/PluginProcessor.cpp
    src/plugin/TimelineFeatures.cpp
    src/plugin/PluginEditor.cpp
    # Phase 3 multi-track (MIDI guide, chord track, LINK, match to lead, batch)
    src/plugin/PluginProcessorMulti.cpp
    src/plugin/MultiTrackUi.cpp
    src/plugin/TimelineUi.cpp
    # ARA 2 (B6): document controller, clip analysis / archive / renderer, and the plug-in side
    src/ara/PolyTuneARA.cpp
    src/plugin/ARAFeatures.cpp)

target_include_directories(PolyTune PRIVATE src src/dsp)

target_compile_definitions(PolyTune PUBLIC
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0
    JUCE_VST3_CAN_REPLACE_VST2=0
    JUCE_DISPLAY_SPLASH_SCREEN=0
    JUCE_USE_MP3AUDIOFORMAT=1)   # IMPORT AUDIO reads MP3 too

target_link_libraries(PolyTune
    PRIVATE
        juce::juce_audio_utils
        juce::juce_dsp
    PUBLIC
        juce::juce_recommended_config_flags
        juce::juce_recommended_lto_flags
        juce::juce_recommended_warning_flags)

# End-to-end host test (links the plugin's shared code directly).
option(POLYTUNE_HOST_TEST "Build the end-to-end plugin host test" OFF)
if(POLYTUNE_HOST_TEST)
    juce_add_console_app(PolyTuneHostTest PRODUCT_NAME "PolyTuneHostTest")
    target_sources(PolyTuneHostTest PRIVATE tests/host/host_test.cpp)
    target_include_directories(PolyTuneHostTest PRIVATE src src/dsp src/plugin)
    target_compile_definitions(PolyTuneHostTest PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0)
    target_link_libraries(PolyTuneHostTest PRIVATE PolyTune juce::juce_audio_utils juce::juce_dsp juce::juce_recommended_config_flags)

    # Live features (breath / octave guard / stabilizer / low latency / harmony / MIDI learn / scenes / key)
    juce_add_console_app(PolyTuneLiveHostTest PRODUCT_NAME "PolyTuneLiveHostTest")
    target_sources(PolyTuneLiveHostTest PRIVATE tests/host/live_host_test.cpp)
    target_include_directories(PolyTuneLiveHostTest PRIVATE src src/dsp src/plugin)
    target_compile_definitions(PolyTuneLiveHostTest PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0)
    target_link_libraries(PolyTuneLiveHostTest PRIVATE PolyTune juce::juce_audio_utils juce::juce_dsp juce::juce_recommended_config_flags)

    # Note editor timeline features (timing edits, takes, tracking, HQ render, clip follow, beat lock)
    juce_add_console_app(PolyTuneTimelineHostTest PRODUCT_NAME "PolyTuneTimelineHostTest")
    target_sources(PolyTuneTimelineHostTest PRIVATE tests/host/timeline_host_test.cpp)
    target_include_directories(PolyTuneTimelineHostTest PRIVATE src src/dsp src/plugin)
    target_compile_definitions(PolyTuneTimelineHostTest PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0)
    target_link_libraries(PolyTuneTimelineHostTest PRIVATE PolyTune juce::juce_audio_utils juce::juce_dsp juce::juce_recommended_config_flags)

    # Phase 3 multi-track: MIDI guide, chord track, LINK (two instances), match to lead, batch
    juce_add_console_app(PolyTuneMultiHostTest PRODUCT_NAME "PolyTuneMultiHostTest")
    target_sources(PolyTuneMultiHostTest PRIVATE tests/host/multi_host_test.cpp)
    target_include_directories(PolyTuneMultiHostTest PRIVATE src src/dsp src/plugin)
    target_compile_definitions(PolyTuneMultiHostTest PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0)
    target_link_libraries(PolyTuneMultiHostTest PRIVATE PolyTune juce::juce_audio_utils juce::juce_dsp juce::juce_recommended_config_flags)

    # With ARA, the plug-in's shared code needs the ARA library's plug-in side, which JUCE compiles
    # into each plug-in format target (juce_audio_plugin_client_ARA.cpp); the tests link it themselves.
    if(POLYTUNE_ARA)
        foreach(t PolyTuneHostTest PolyTuneLiveHostTest PolyTuneTimelineHostTest PolyTuneMultiHostTest)
            target_sources(${t} PRIVATE tests/host/ara_plugin_client.cpp)
        endforeach()
    endif()

    # ARA 2: an ARA host (JUCE's ARA hosting) that loads the built VST3 as an ARA plug-in. It does not
    # link the plug-in code (only NoteSession, to edit an archive the way a saved project carries it).
    if(POLYTUNE_ARA)
        juce_add_console_app(PolyTuneARAHostTest PRODUCT_NAME "PolyTuneARAHostTest")
        target_sources(PolyTuneARAHostTest PRIVATE tests/host/ara_host_test.cpp src/notes/NoteSession.cpp)
        target_include_directories(PolyTuneARAHostTest PRIVATE src src/dsp src/notes)
        target_compile_definitions(PolyTuneARAHostTest PRIVATE
            JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_MODAL_LOOPS_PERMITTED=1
            JUCE_PLUGINHOST_VST3=1 JUCE_PLUGINHOST_ARA=1
            POLYTUNE_VST3_PATH="$<TARGET_FILE_DIR:PolyTune>/VST3/PolyTune.vst3")
        target_link_libraries(PolyTuneARAHostTest PRIVATE juce::juce_audio_processors juce::juce_audio_formats juce::juce_recommended_config_flags)
        add_dependencies(PolyTuneARAHostTest PolyTune_VST3)

        # ARA 2 in process: the real processor + Note Editor bound to an ARA document (clip shown,
        # host selection, status line, editor edits -> clip).
        juce_add_console_app(PolyTuneARAEditorTest PRODUCT_NAME "PolyTuneARAEditorTest")
        target_sources(PolyTuneARAEditorTest PRIVATE tests/host/ara_editor_test.cpp tests/host/ara_plugin_client.cpp)
        target_include_directories(PolyTuneARAEditorTest PRIVATE src src/dsp src/plugin)
        target_compile_definitions(PolyTuneARAEditorTest PRIVATE
            JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_MODAL_LOOPS_PERMITTED=1 JUCE_PLUGINHOST_VST3=1 JUCE_PLUGINHOST_ARA=1)
        target_link_libraries(PolyTuneARAEditorTest PRIVATE PolyTune juce::juce_audio_utils juce::juce_dsp juce::juce_recommended_config_flags)
    endif()
endif()
