cmake_minimum_required(VERSION 3.19)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(data_video_plugin LANGUAGES CXX)
endif()

if(DEFINED POSDK_PLUGIN_SDK_ROOT)
    include("${POSDK_PLUGIN_SDK_ROOT}/plugins/cmake/plugin-config.cmake")
elseif(DEFINED ENV{POSDK_PLUGIN_SDK_ROOT})
    include("$ENV{POSDK_PLUGIN_SDK_ROOT}/plugins/cmake/plugin-config.cmake")
elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../cmake/plugin-config.cmake")
    include("${CMAKE_CURRENT_SOURCE_DIR}/../../cmake/plugin-config.cmake")
else()
    message(FATAL_ERROR "Set POSDK_PLUGIN_SDK_ROOT to the PoSDK Plugin SDK")
endif()

add_posdk_plugin(data_video
    CONSUMER_READY
    PLUGIN_TYPE data
    SOURCES
        DataVideo.cpp
    HEADERS
        DataVideo.hpp
    LINK_LIBRARIES
        PoSDK::po_core
    COMPILE_DEFINITIONS
        PLUGIN_VERSION="1.0.0"
    SUPPORTED_SYSTEMS
        macos
    SUPPORTED_ARCHES
        arm64
)

if(APPLE AND TARGET data_video)
    target_link_options(data_video PRIVATE "LINKER:-dead_strip_dylibs")
endif()
