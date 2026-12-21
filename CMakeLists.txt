cmake_minimum_required(VERSION 3.22)
project(LegatoLabzShaper VERSION 1.0.0)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_OSX_ARCHITECTURES "arm64;x86_64")
set(CMAKE_OSX_DEPLOYMENT_TARGET "11.0")
include(FetchContent)
FetchContent_Declare(JUCE GIT_REPOSITORY https://github.com/juce-framework/JUCE.git GIT_TAG 8.0.10)
FetchContent_MakeAvailable(JUCE)

function(shaper target name code bundle format midi)
  juce_add_plugin(${target}
    PRODUCT_NAME "${name}" PLUGIN_NAME "${name}" COMPANY_NAME "Legato Labz"
    BUNDLE_ID com.legatolabz.${bundle} PLUGIN_MANUFACTURER_CODE Llbz PLUGIN_CODE ${code}
    FORMATS ${format} NEEDS_MIDI_INPUT ${midi} IS_SYNTH FALSE)
  juce_generate_juce_header(${target})
  target_sources(${target} PRIVATE Source/Plugin.cpp)
  target_compile_definitions(${target} PUBLIC JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_VST3_CAN_REPLACE_VST2=0)
  target_link_libraries(${target} PRIVATE juce::juce_audio_utils juce::juce_dsp
    PUBLIC juce::juce_recommended_config_flags juce::juce_recommended_lto_flags)
endfunction()

shaper(ShaperAU     "Legato Labz Shaper"      Lshp shaper     AU  FALSE)  # Logic audio tracks
shaper(ShaperAUMidi "Legato Labz Shaper MIDI" Lshm shapermidi AU  TRUE)   # Logic MIDI-triggered
shaper(ShaperAAX    "Legato Labz Shaper"      Lshp shaperaax  AAX TRUE)   # Pro Tools
