cmake_minimum_required(VERSION 3.19)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(posdk_video_extractor_plugin LANGUAGES CXX)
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

find_package(OpenCV REQUIRED COMPONENTS core imgproc imgcodecs videoio video calib3d)
if(APPLE)
    enable_language(OBJCXX)
endif()

add_posdk_plugin(posdk_video_extractor
    CONSUMER_READY
    PLUGIN_TYPE methods
    SOURCES
        method_PoSDKVideoExtractor.cpp
        video_frame_utils.cpp
        smart_keyframe_selector.cpp
    HEADERS
        method_PoSDKVideoExtractor.hpp
        video_frame_utils.hpp
        smart_keyframe_selector.hpp
        avfoundation_video_extractor.hpp
    INCLUDE_DIRS
        ${OpenCV_INCLUDE_DIRS}
    LINK_LIBRARIES
        PoSDK::po_core
        ${OpenCV_LIBS}
    COMPILE_DEFINITIONS
        PLUGIN_VERSION="1.0.0"
    SUPPORTED_SYSTEMS
        macos
    SUPPORTED_ARCHES
        arm64
)

if(APPLE AND TARGET posdk_video_extractor)
    target_sources(posdk_video_extractor PRIVATE avfoundation_video_extractor.mm)
    set_source_files_properties(avfoundation_video_extractor.mm
        PROPERTIES COMPILE_FLAGS "-fobjc-arc -Wno-deprecated-declarations")
    target_link_libraries(posdk_video_extractor PRIVATE
        "-framework AVFoundation"
        "-framework CoreVideo"
        "-framework CoreMedia"
        "-framework CoreGraphics"
        "-framework ImageIO"
        "-framework Foundation"
        "-framework Accelerate")
    target_link_options(posdk_video_extractor PRIVATE "LINKER:-dead_strip_dylibs")
endif()

if((BUILD_TESTS OR POSDK_BUILD_VIDEO_EXTRACTOR_TESTS) AND
   EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_posdk_video_extractor.cpp" AND
   NOT POSDK_GUI_CONSUMER_BUILD)
    find_package(GTest REQUIRED)
    add_executable(test_posdk_video_extractor
        tests/test_posdk_video_extractor.cpp
        video_frame_utils.cpp
        smart_keyframe_selector.cpp)
    target_compile_features(test_posdk_video_extractor PRIVATE cxx_std_17)
    target_include_directories(test_posdk_video_extractor PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${OpenCV_INCLUDE_DIRS})
    target_link_libraries(test_posdk_video_extractor PRIVATE
        PoSDK::po_core
        ${OpenCV_LIBS}
        ${CMAKE_DL_LIBS}
        GTest::gtest
        GTest::gtest_main)
    if(APPLE)
        target_link_libraries(test_posdk_video_extractor PRIVATE "-framework Accelerate")
    endif()
    if(TARGET data_video)
        add_dependencies(test_posdk_video_extractor data_video)
        target_compile_definitions(test_posdk_video_extractor PRIVATE
            POSDK_DATA_VIDEO_PLUGIN_PATH="$<TARGET_FILE:data_video>")
    elseif(DEFINED POSDK_DATA_VIDEO_PLUGIN_PATH)
        target_compile_definitions(test_posdk_video_extractor PRIVATE
            POSDK_DATA_VIDEO_PLUGIN_PATH="${POSDK_DATA_VIDEO_PLUGIN_PATH}")
    endif()
    if(TARGET posdk_video_extractor)
        add_dependencies(test_posdk_video_extractor posdk_video_extractor)
        target_compile_definitions(test_posdk_video_extractor PRIVATE
            POSDK_VIDEO_EXTRACTOR_PLUGIN_PATH="$<TARGET_FILE:posdk_video_extractor>")
    endif()
    set_target_properties(test_posdk_video_extractor PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/output/bin/plugin-tests")
endif()
