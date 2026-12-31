cmake_minimum_required(VERSION 3.16)
project(h264_ohos_napi LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_subdirectory(
    "${CMAKE_CURRENT_SOURCE_DIR}/../../../../../../../third/afar-client"
    "${CMAKE_CURRENT_BINARY_DIR}/afar_client_build"
)
# OHOS NDK hmos.toolchain.cmake injects --gcc-toolchain=... which clang warns unused under -Werror.
target_compile_options(afar_mobile_core PRIVATE -Wno-unused-command-line-argument)

set(AF_SHARED_C_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../../../shared_c")

add_library(h264_ohos_napi SHARED
    h264_ohos_napi.cpp
    "${AF_SHARED_C_DIR}/af_mob_gesture.c"
)

target_include_directories(h264_ohos_napi PRIVATE
    "${AF_SHARED_C_DIR}"
)

target_compile_options(h264_ohos_napi PRIVATE
    -Wall
    -Wextra
    -Wno-unused-command-line-argument
    -fvisibility=hidden
)

target_link_libraries(h264_ohos_napi PUBLIC
    afar_mobile_core
    libace_napi.z.so
    libnative_media_codecbase.so
    libnative_media_vdec.so
    libnative_media_acodec.so
    libnative_media_core.so
    libnative_window.so
    libohaudio.so
    libhilog_ndk.z.so
)
