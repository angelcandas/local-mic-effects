cmake_minimum_required(VERSION 3.22)

# Must be set before project(). Universal (arm64 + x86_64) builds are enabled in the release preset.
set(CMAKE_OSX_DEPLOYMENT_TARGET "11.0" CACHE STRING "Minimum macOS version")

project(MicFX VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

add_subdirectory(libs/JUCE)

juce_add_plugin(MicFX
    COMPANY_NAME "Angel Candas"
    BUNDLE_ID "com.angelcandas.micfx"
    PLUGIN_MANUFACTURER_CODE Angc
    PLUGIN_CODE Mcfx
    FORMATS Standalone AU VST3
    PRODUCT_NAME "MicFX"
    IS_SYNTH FALSE
    NEEDS_MIDI_INPUT TRUE
    NEEDS_MIDI_OUTPUT FALSE
    IS_MIDI_EFFECT FALSE
    EDITOR_WANTS_KEYBOARD_FOCUS FALSE
    NEEDS_WEB_BROWSER TRUE
    NEEDS_CURL FALSE
    MICROPHONE_PERMISSION_ENABLED TRUE
    MICROPHONE_PERMISSION_TEXT "MicFX processes your microphone in real time to apply audio effects."
    # Live mode's computer audio (src/ComputerAudioMac.mm) asks for this on macOS 14.2+.
    PLIST_TO_MERGE "<plist><dict><key>NSAudioCaptureUsageDescription</key><string>MicFX mixes the sound of your other apps (a video, a song) with your voice, to hear and record them together.</string></dict></plist>"
    VST3_CATEGORIES Fx
    AU_MAIN_TYPE kAudioUnitType_Effect)

# The web UI is embedded into the binary and served to the WebView by PluginEditor.
juce_add_binary_data(MicFX_WebUI
    NAMESPACE WebUI
    HEADER_NAME WebUIData.h
    SOURCES
        ui/index.html
        ui/styles.css
        ui/app.js
        ui/modules.js
        ui/widgets.js
        ui/fxviews.js
        ui/fxpresets.js
        ui/daw.js
        ui/keymap.js
        ui/mixcheck.js
        ui/songmap.js
        ui/rhythm.js
        ui/clipeditor.js
        ui/clipenvelope.js
        ui/warptool.js
        ui/voicealign.js
        ui/hitpointtool.js
        ui/tempotool.js
        ui/pitchedit.js
        ui/tempo.js
        ui/chordlane.js
        ui/guidelane.js
        ui/patterns.js
        ui/patterns.css
        ui/launcher.js
        ui/launcher.css
        ui/patternlane.js
        ui/drawtool.js
        ui/browser.js
        ui/pianoroll.js
        ui/midifx.js
        ui/takes.js
        ui/automation.js
        ui/backing.js
        ui/capture.js
        ui/computer.js
        ui/liveinstruments.js
        ui/looper.js
        ui/midilearn.js
        ui/scenes.js
        ui/soundcheck.js
        ui/setlist.js
        ui/daw.css
        ui/devices.js
        ui/racks.js
        ui/devices.css
        ui/macros.js
        ui/livemacros.js
        ui/aiviews.css
        ui/aiviews.js
        ui/practice.js
        ui/practicereview.js
        ui/practicelabels.js
        ui/practicenotes.js
        ui/setup.js
        ui/whatsnew.js
        ui/changelog.js
        ui/practice.css
        ui/projects.js
        ui/projects.css
        libs/JUCE/modules/juce_gui_extra/native/typescript/webview-interop/dist/index.js)

# The MicFX instruments (Grand, Nova, ...): built into the app for MIDI tracks, and each
# one also a VST3/AU plugin of its own (below).
set(MICFX_INSTRUMENT_SOURCES
    src/instruments/InstrumentCore.h
    src/instruments/Fx.h
    src/instruments/InstrumentProcessor.cpp
    src/instruments/InstrumentProcessor.h
    src/instruments/InstrumentEditor.cpp
    src/instruments/InstrumentEditor.h
    src/instruments/Registry.cpp
    src/instruments/Registry.h
    src/instruments/Grand.cpp
    src/instruments/Nova.cpp
    src/instruments/Tines.cpp
    src/instruments/Drawbar.cpp
    src/instruments/Pluck.cpp
    src/instruments/Mallets.cpp
    src/instruments/Beat.cpp
    src/instruments/Kit.cpp
    src/instruments/Sampler.cpp
    src/StarterContent.cpp
    src/StarterContent.h)

set(MICFX_DSP_SOURCES
    ${MICFX_INSTRUMENT_SOURCES}
    src/analysis/Analysis.cpp
    src/analysis/Analysis.h
    src/analysis/Alignment.cpp
    src/analysis/Alignment.h
    src/analysis/VocalAlign.cpp
    src/analysis/VocalAlign.h
    src/analysis/Key.cpp
    src/analysis/Key.h
    src/analysis/Chords.cpp
    src/analysis/Chords.h
    src/analysis/MixAssistant.cpp
    src/analysis/MixAssistant.h
    src/analysis/VoiceFit.cpp
    src/analysis/VoiceFit.h
    src/analysis/MixCheck.cpp
    src/analysis/MixCheck.h
    src/analysis/MixBench.cpp
    src/analysis/MixLearn.cpp
    src/analysis/MixBench.h
    src/analysis/MixCorrect.cpp
    src/analysis/MixCorrect.h
    src/analysis/MixSections.cpp
    src/analysis/MixSections.h
    src/analysis/Beats.cpp
    src/analysis/Beats.h
    src/analysis/Coach.cpp
    src/analysis/Coach.h
    src/analysis/Pitch.cpp
    src/analysis/Pitch.h
    src/analysis/TakeComp.cpp
    src/analysis/TakeComp.h
    src/analysis/ToMidi.cpp
    src/analysis/ToMidi.h
    src/analysis/Structure.cpp
    src/analysis/Structure.h
    src/analysis/Harmony.cpp
    src/analysis/Lyrics.cpp
    src/analysis/Lyrics.h
    src/analysis/Harmony.h
    src/Parameters.cpp
    src/Presets.cpp
    src/PluginProcessor.cpp
    src/Recorder.cpp
    src/PitchTap.h
    src/Practice.cpp
    src/PracticeShift.cpp
    src/Practice.h
    src/CaptureRing.cpp
    src/CaptureRing.h
    src/ComputerAudio.cpp
    src/ComputerAudio.h
    src/LiveInstruments.cpp
    src/LiveInstruments.h
    src/dsp/DriftRing.h
    src/Looper.cpp
    src/Looper.h
    src/MidiMap.cpp
    src/MidiMap.h
    src/MidiClock.cpp
    src/MidiClock.h
    src/LiveHistory.cpp
    src/LiveHistory.h
    src/Macros.h
    src/Scenes.cpp
    src/Scenes.h
    src/Setlist.cpp
    src/PresetLibrary.cpp
    src/FactoryChains.cpp
    src/FactoryChains.h
    src/Setlist.h
    src/SoundCheck.cpp
    src/SoundCheck.h
    src/Multitrack.cpp
    src/daw/AudioPool.cpp
    src/daw/BackingVocals.cpp
    src/daw/BackingVocals.h
    src/daw/DawEngine.cpp
    src/daw/Edit.cpp
    src/daw/Arrangement.cpp
    src/daw/MixVersions.cpp
    src/daw/AutomationRecorder.cpp
    src/daw/AutomationRecorder.h
    src/daw/Patterns.cpp
    src/daw/Launcher.cpp
    src/daw/Loops.cpp
    src/daw/Loops.h
    src/daw/Patterns.h
    src/daw/Exporter.cpp
    src/daw/Instruments.cpp
    src/daw/PluginHost.cpp
    src/daw/PluginInsert.cpp
    src/daw/PluginInsert.h
    src/daw/RackInsert.cpp
    src/daw/RackInsert.h
    src/daw/Project.cpp
    src/daw/Templates.cpp
    src/daw/Templates.h
    src/daw/Hitpoints.cpp
    src/daw/MidiEffects.cpp
    src/daw/MidiEffects.h
    src/daw/MidiFileIO.cpp
    src/daw/MidiFileIO.h
    src/daw/Hitpoints.h
    src/daw/Quantize.cpp
    src/daw/VoiceAlign.cpp
    src/daw/VoiceAlign.h
    src/daw/Quantize.h
    src/daw/Warp.cpp
    src/daw/TempoMap.cpp
    src/daw/Warp.h
    src/dsp/Biquad.h
    src/dsp/Effects.h
    src/dsp/FxChain.h
    src/dsp/FxModule.h
    src/dsp/FxModules.h
    src/dsp/PitchDetector.h
    src/dsp/ParametricEq.h
    src/dsp/PitchEngine.h
    src/dsp/PsolaShifter.h
    src/stems/StemSplitter.cpp
    src/stems/StemSplitter.h)

# Computer audio in Live mode: the Mac captures every app's sound with a Core Audio process tap.
if(APPLE)
    list(APPEND MICFX_DSP_SOURCES src/ComputerAudioMac.mm)
    set_source_files_properties(src/ComputerAudioMac.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
endif()

# Stem splitting (Split into stems in DAW mode) runs Demucs with demucs.cpp (MIT) on
# Eigen (MPL 2.0), both git submodules. Without them the app still builds; the split
# button then says it isn't available in this build.
set(MICFX_DEMUCS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/libs/demucs.cpp" CACHE PATH "demucs.cpp checkout")
set(MICFX_EIGEN_DIR "${CMAKE_CURRENT_SOURCE_DIR}/libs/eigen" CACHE PATH "Eigen checkout")

set(MICFX_HAS_COREML 0)

if(EXISTS "${MICFX_DEMUCS_DIR}/src/model.hpp" AND EXISTS "${MICFX_EIGEN_DIR}/Eigen/Dense")
    file(GLOB MICFX_DEMUCS_LIB_SOURCES CONFIGURE_DEPENDS "${MICFX_DEMUCS_DIR}/src/*.cpp")
    add_library(MicFXDemucs STATIC ${MICFX_DEMUCS_LIB_SOURCES})
    target_include_directories(MicFXDemucs SYSTEM PUBLIC "${MICFX_DEMUCS_DIR}/src" "${MICFX_EIGEN_DIR}")
    target_compile_features(MicFXDemucs PUBLIC cxx_std_17)
    set_target_properties(MicFXDemucs PROPERTIES POSITION_INDEPENDENT_CODE ON)
    # Eigen is far too slow unoptimised, so this library is optimised even in Debug
    # builds (a 4-minute song would take hours). Its own warnings are not ours to fix.
    target_compile_definitions(MicFXDemucs PRIVATE NDEBUG EIGEN_NO_DEBUG)
    if(MSVC)
        target_compile_options(MicFXDemucs PRIVATE /O2 /W0)
    else()
        target_compile_options(MicFXDemucs PRIVATE -O3 -fno-math-errno -w)
    endif()

    # Nearly all of Demucs is matrix multiplication (the convolutions are im2col + GEMM).
    # Eigen's own kernels are far slower than Apple's Accelerate, which runs on the M-series
    # matrix units; EIGEN_USE_BLAS hands every large product to it. (PUBLIC so DemucsSeparator,
    # which also includes Eigen, agrees with the library.) Elsewhere Eigen's kernels stay.
    if(APPLE)
        target_compile_definitions(MicFXDemucs PUBLIC EIGEN_USE_BLAS)
        target_link_libraries(MicFXDemucs PUBLIC "-framework Accelerate")
    endif()

    list(APPEND MICFX_DSP_SOURCES src/stems/DemucsSeparator.cpp src/stems/DemucsPipeline.cpp src/stems/DemucsPipeline.h)

    # On a Mac the network can also run on the GPU through Core ML (a model the user converts
    # once with scripts/export_htdemucs_coreml.py). The Objective-C++ adapter needs the system
    # frameworks, which every target that links the demucs library inherits.
    if(APPLE)
        list(APPEND MICFX_DSP_SOURCES src/stems/CoreMlSeparator.mm)
        set_source_files_properties(src/stems/CoreMlSeparator.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
        target_link_libraries(MicFXDemucs PUBLIC "-framework CoreML" "-framework Foundation")
        set(MICFX_HAS_COREML 1)
    endif()
    set(MICFX_DEMUCS_LIBRARY MicFXDemucs)
    set(MICFX_HAS_DEMUCS 1)
    message(STATUS "MicFX: stem splitting enabled (demucs.cpp)")
else()
    set(MICFX_DEMUCS_LIBRARY "")
    set(MICFX_HAS_DEMUCS 0)
    message(STATUS "MicFX: stem splitting disabled (run: git submodule update --init libs/demucs.cpp libs/eigen)")
endif()

target_sources(MicFX
    PRIVATE
        ${MICFX_DSP_SOURCES}
        src/DawBridge.cpp
        src/DawActions.cpp
        src/McpProtocol.cpp
        src/McpServer.cpp
        src/PluginEditor.cpp
        src/StandaloneApp.cpp)

target_include_directories(MicFX PRIVATE src)

target_compile_definitions(MicFX
    PUBLIC
        JUCE_WEB_BROWSER=1
        JUCE_USE_CURL=0
        JUCE_VST3_CAN_REPLACE_VST2=0
        # MP3 files open on Linux too (macOS and Windows have their own decoders for it).
        JUCE_USE_MP3AUDIOFORMAT=1
        # MIDI tracks in DAW mode host instrument plugins (src/daw/PluginHost).
        JUCE_PLUGINHOST_VST3=1
        JUCE_PLUGINHOST_AU=1
        # Our own standalone app (src/StandaloneApp.cpp) adds "Check for updates..." to the Options menu.
        JUCE_USE_CUSTOM_PLUGIN_STANDALONE_APP=1
    PRIVATE
        # Where scripts/update.sh lives, for "Check for updates...".
        MICFX_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
        MICFX_HAS_DEMUCS=${MICFX_HAS_DEMUCS}
        MICFX_HAS_COREML=${MICFX_HAS_COREML}
        # Debug builds load ui/ from disk so UI edits only need a page reload.
        $<$<CONFIG:Debug>:MICFX_UI_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/ui">
        $<$<CONFIG:Debug>:MICFX_JUCE_JS_FILE="${CMAKE_CURRENT_SOURCE_DIR}/libs/JUCE/modules/juce_gui_extra/native/typescript/webview-interop/dist/index.js">)

# JUCE's recommended warnings include a few that only add noise here: -Wfloat-equal fires on
# deliberate "did this parameter change?" caches and smoother snaps (exact compares of stored
# values, not computed ones), -Wmissing-field-initializers on partly filled Spec structs and
# -Wshadow on lambda/member names. Linked after the JUCE flags so these win.
# LAME (libs/lame): the MP3 encoder used by Export. Plain C, built apart from the JUCE flags.
file(GLOB MICFX_LAME_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/libs/lame/libmp3lame/*.c)
add_library(micfx_lame STATIC ${MICFX_LAME_SOURCES})
target_include_directories(micfx_lame
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/libs/lame/include
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/libs/lame ${CMAKE_CURRENT_SOURCE_DIR}/libs/lame/libmp3lame)
target_compile_definitions(micfx_lame PRIVATE HAVE_CONFIG_H)
set_target_properties(micfx_lame PROPERTIES POSITION_INDEPENDENT_CODE ON)
if(NOT MSVC)
    target_compile_options(micfx_lame PRIVATE -w)
    target_link_libraries(micfx_lame PUBLIC m)
endif()

add_library(micfx_quiet_warnings INTERFACE)
if(NOT MSVC)
    target_compile_options(micfx_quiet_warnings INTERFACE
        -Wno-float-equal -Wno-missing-field-initializers -Wno-shadow)
endif()

target_link_libraries(MicFX
    PRIVATE
        MicFX_WebUI
        ${MICFX_DEMUCS_LIBRARY}
        juce::juce_audio_utils
        juce::juce_cryptography
        juce::juce_dsp
    PUBLIC
        juce::juce_recommended_config_flags
        juce::juce_recommended_lto_flags
        juce::juce_recommended_warning_flags
        micfx_quiet_warnings)

# Each instrument as a VST3 (and AU on macOS) plugin of its own: "MicFX Grand", "MicFX Nova"...
#   cmake --build build/debug --target MicFXInstruments
option(MICFX_BUILD_INSTRUMENT_PLUGINS "Build the instruments as VST3/AU plugins" ON)

if(MICFX_BUILD_INSTRUMENT_PLUGINS)
    add_custom_target(MicFXInstruments)

    function(micfx_add_instrument_plugin key name code category)
        set(target "MicFX${name}")
        juce_add_plugin(${target}
            COMPANY_NAME "Angel Candas"
            BUNDLE_ID "com.angelcandas.micfx.${key}"
            PLUGIN_MANUFACTURER_CODE Angc
            PLUGIN_CODE ${code}
            FORMATS VST3 AU
            PRODUCT_NAME "MicFX ${name}"
            IS_SYNTH TRUE
            NEEDS_MIDI_INPUT TRUE
            NEEDS_MIDI_OUTPUT FALSE
            IS_MIDI_EFFECT FALSE
            EDITOR_WANTS_KEYBOARD_FOCUS FALSE
            VST3_CATEGORIES Instrument ${category}
            AU_MAIN_TYPE kAudioUnitType_MusicDevice)

        target_sources(${target} PRIVATE src/instruments/PluginEntry.cpp ${MICFX_INSTRUMENT_SOURCES})
        target_include_directories(${target} PRIVATE src)
        target_compile_definitions(${target}
            PUBLIC JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_VST3_CAN_REPLACE_VST2=0
            PRIVATE MICFX_INSTRUMENT_KEY="${key}")
        target_link_libraries(${target}
            PRIVATE juce::juce_audio_utils
            PUBLIC juce::juce_recommended_config_flags juce::juce_recommended_lto_flags juce::juce_recommended_warning_flags micfx_quiet_warnings)
        add_dependencies(MicFXInstruments ${target}_All)
    endfunction()

    micfx_add_instrument_plugin(grand Grand Mgrd Piano)
    micfx_add_instrument_plugin(nova Nova Mnov Synth)
    micfx_add_instrument_plugin(tines Tines Mtin Piano)
    micfx_add_instrument_plugin(drawbar Drawbar Mdrb Organ)
    micfx_add_instrument_plugin(pluck Pluck Mplk Synth)
    micfx_add_instrument_plugin(mallets Mallets Mmlt Synth)
    micfx_add_instrument_plugin(beat Beat Mbea Drum)
    micfx_add_instrument_plugin(kit Kit Mkit Drum)
    micfx_add_instrument_plugin(sampler Sampler Msmp Synth)
endif()

# Auto Mix test bench: mixes real multitracks with Auto Mix and scores them against the
# human mix (see tools/README-mixbench.md). Needs the audio, so it's not part of CI.
#   cmake --build --preset release --target MicFXMixBench
option(MICFX_BUILD_MIXBENCH "Build the Auto Mix test bench" ON)

if(MICFX_BUILD_MIXBENCH)
    juce_add_console_app(MicFXMixBench PRODUCT_NAME "MicFXMixBench")
    target_sources(MicFXMixBench PRIVATE tools/MixBench.cpp ${MICFX_DSP_SOURCES})
    target_include_directories(MicFXMixBench PRIVATE src)
    target_compile_definitions(MicFXMixBench
        PRIVATE
            JucePlugin_Name="MicFX"
            MICFX_HAS_DEMUCS=${MICFX_HAS_DEMUCS}
            MICFX_HAS_COREML=${MICFX_HAS_COREML}
            JUCE_PLUGINHOST_VST3=1
            JUCE_PLUGINHOST_AU=1
            JUCE_MODAL_LOOPS_PERMITTED=1
            JUCE_USE_MP3AUDIOFORMAT=1
            JUCE_WEB_BROWSER=0
            JUCE_USE_CURL=0)
    target_link_libraries(MicFXMixBench
        PRIVATE
            juce::juce_audio_processors
            juce::juce_audio_utils
            juce::juce_audio_formats
            juce::juce_cryptography
            juce::juce_dsp
            ${MICFX_DEMUCS_LIBRARY}
        PUBLIC
            juce::juce_recommended_config_flags
            juce::juce_recommended_warning_flags
            micfx_quiet_warnings)
    if(APPLE)
        target_link_libraries(MicFXMixBench PRIVATE "-framework CoreAudioKit")
    endif()
endif()

# The stdio side of AI control: AI programs start this as a command and it talks to the running app
# (src/McpRelay.cpp). Built next to the app.
add_executable(micfx-mcp src/McpRelay.cpp)
target_link_libraries(micfx-mcp PRIVATE juce::juce_core juce::juce_recommended_config_flags juce::juce_recommended_warning_flags)
target_compile_definitions(micfx-mcp PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_STANDALONE_APPLICATION=1)
if(TARGET MicFX_Standalone)
    add_dependencies(MicFX_Standalone micfx-mcp)
    add_custom_command(TARGET MicFX_Standalone POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:micfx-mcp> $<TARGET_FILE_DIR:MicFX_Standalone>)
endif()

# Headless test runner for the DSP: pitch accuracy, autotune, every preset, CPU load.
#   cmake --build --preset debug --target MicFXTests && ./build/debug/MicFXTests_artefacts/Debug/MicFXTests
option(MICFX_BUILD_TESTS "Build the DSP test runner" ON)

if(MICFX_BUILD_TESTS)
    # A tiny VST3 instrument the tests scan and load (plugin hosting for MIDI tracks).
    juce_add_plugin(MicFXTestSynth
        COMPANY_NAME "MicFX Tests"
        BUNDLE_ID "com.angelcandas.micfx.testsynth"
        PLUGIN_MANUFACTURER_CODE Mfxt
        PLUGIN_CODE Mfts
        FORMATS VST3
        PRODUCT_NAME "MicFX Test Synth"
        IS_SYNTH TRUE
        NEEDS_MIDI_INPUT TRUE
        VST3_CATEGORIES Instrument Synth)

    target_sources(MicFXTestSynth PRIVATE tests/TestSynth.cpp)
    target_compile_definitions(MicFXTestSynth PUBLIC JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_VST3_CAN_REPLACE_VST2=0)
    target_link_libraries(MicFXTestSynth
        PRIVATE juce::juce_audio_utils
        PUBLIC juce::juce_recommended_config_flags juce::juce_recommended_warning_flags)

    # And a tiny VST3 effect (plugin inserts).
    juce_add_plugin(MicFXTestEffect
        COMPANY_NAME "MicFX Tests"
        BUNDLE_ID "com.angelcandas.micfx.testeffect"
        PLUGIN_MANUFACTURER_CODE Mfxt
        PLUGIN_CODE Mfte
        FORMATS VST3
        PRODUCT_NAME "MicFX Test Effect"
        VST3_CATEGORIES Fx)

    target_sources(MicFXTestEffect PRIVATE tests/TestEffect.cpp)
    target_compile_definitions(MicFXTestEffect PUBLIC JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_VST3_CAN_REPLACE_VST2=0)
    target_link_libraries(MicFXTestEffect
        PRIVATE juce::juce_audio_utils
        PUBLIC juce::juce_recommended_config_flags juce::juce_recommended_warning_flags)

    juce_add_console_app(MicFXTests PRODUCT_NAME "MicFXTests")
    add_dependencies(MicFXTests MicFXTestSynth_VST3 MicFXTestEffect_VST3)

    target_sources(MicFXTests PRIVATE tests/DspTests.cpp src/DawBridge.cpp src/DawActions.cpp src/McpProtocol.cpp src/McpServer.cpp ${MICFX_DSP_SOURCES})
    target_include_directories(MicFXTests PRIVATE src)

    target_compile_definitions(MicFXTests
        PRIVATE
            JucePlugin_Name="MicFX"
            MICFX_HAS_DEMUCS=${MICFX_HAS_DEMUCS}
            MICFX_HAS_COREML=${MICFX_HAS_COREML}
            MICFX_TEST_SYNTH="$<GENEX_EVAL:$<TARGET_PROPERTY:MicFXTestSynth_VST3,JUCE_PLUGIN_ARTEFACT_FILE>>"
            MICFX_TEST_EFFECT="$<GENEX_EVAL:$<TARGET_PROPERTY:MicFXTestEffect_VST3,JUCE_PLUGIN_ARTEFACT_FILE>>"
            JUCE_PLUGINHOST_VST3=1
            JUCE_PLUGINHOST_AU=1
            JUCE_MODAL_LOOPS_PERMITTED=1
            JUCE_WEB_BROWSER=0
            JUCE_USE_CURL=0)

    target_link_libraries(MicFXTests
        PRIVATE
            juce::juce_audio_processors
            juce::juce_audio_utils
            juce::juce_audio_formats
            juce::juce_cryptography
            juce::juce_dsp
            ${MICFX_DEMUCS_LIBRARY}
        PUBLIC
            juce::juce_recommended_config_flags
            juce::juce_recommended_warning_flags
            micfx_quiet_warnings)

    # JUCE_PLUGINHOST_AU=1 pulls in AUGenericView, which lives in CoreAudioKit.
    if(APPLE)
        target_link_libraries(MicFXTests PRIVATE "-framework CoreAudioKit")
    endif()
    # Function names in the backtrace a crashing test prints.
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_link_options(MicFXTests PRIVATE -rdynamic)
    endif()
endif()

# Everything that builds src/daw/Exporter.cpp encodes MP3 with LAME.
foreach(micfx_target MicFX MicFXMixBench MicFXTests)
    if(TARGET ${micfx_target})
        target_link_libraries(${micfx_target} PRIVATE micfx_lame)
    endif()
endforeach()
