cmake_minimum_required(VERSION 3.16)
project(h264_ohos_napi LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(h264_ohos_napi SHARED
    h264_ohos_napi.cpp
)

target_compile_options(h264_ohos_napi PRIVATE
    -Wall
    -Wextra
    -fvisibility=hidden
)

target_link_libraries(h264_ohos_napi PUBLIC
    libace_napi.z.so
    libnative_media_codecbase.so
    libnative_media_vdec.so
    libnative_media_core.so
    libnative_window.so
    libhilog_ndk.z.so
)
