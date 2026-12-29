cmake_minimum_required(VERSION 3.15)
project(HostTiming LANGUAGES CXX)

set(modules "${CMAKE_CURRENT_SOURCE_DIR}/../../JUCE/modules")
add_library(HostTiming MODULE HostTiming.cpp)
target_compile_features(HostTiming PRIVATE cxx_std_17)
target_compile_definitions(HostTiming PRIVATE JUCE_GLOBAL_MODULE_SETTINGS_INCLUDED=1)
target_include_directories(HostTiming PRIVATE "${modules}"
    "${modules}/juce_audio_processors/format_types/VST3_SDK")
# Keep the plugin path independent of the generator's configuration directory.
set(output "${CMAKE_BINARY_DIR}")
if(WIN32)
    set_target_properties(HostTiming PROPERTIES SUFFIX ".vst3")
elseif(APPLE)
    set_target_properties(HostTiming PROPERTIES BUNDLE TRUE BUNDLE_EXTENSION vst3)
    target_link_libraries(HostTiming PRIVATE "-framework CoreFoundation")
else()
    set(output "${output}/HostTiming.vst3/Contents/${CMAKE_SYSTEM_PROCESSOR}-linux")
endif()
set_target_properties(HostTiming PROPERTIES PREFIX ""
    LIBRARY_OUTPUT_DIRECTORY "${output}" LIBRARY_OUTPUT_DIRECTORY_RELEASE "${output}")
