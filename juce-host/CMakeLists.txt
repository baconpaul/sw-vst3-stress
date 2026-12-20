cmake_minimum_required(VERSION 3.22)
project(swjucehost VERSION 0.1.0 LANGUAGES C CXX OBJC OBJCXX)

set(CMAKE_CXX_STANDARD 20)
set(JUCE_DIR "" CACHE PATH "a JUCE checkout")
add_subdirectory(${JUCE_DIR} juce)

juce_add_console_app(swjucehost PRODUCT_NAME swjucehost)
target_sources(swjucehost PRIVATE swjucehost.cpp)
target_compile_definitions(swjucehost PRIVATE
    JUCE_PLUGINHOST_VST3=1
    JUCE_PLUGINHOST_AU=0
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0
    JUCE_MODAL_LOOPS_PERMITTED=0)
target_link_libraries(swjucehost PRIVATE
    juce::juce_audio_processors
    juce::juce_recommended_config_flags)
