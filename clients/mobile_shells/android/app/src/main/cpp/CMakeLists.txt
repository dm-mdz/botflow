cmake_minimum_required(VERSION 3.22.1)
project(afar_android_jni LANGUAGES C)

add_subdirectory(
    "${CMAKE_CURRENT_SOURCE_DIR}/../../../../../../../third/afar-client"
    "${CMAKE_CURRENT_BINARY_DIR}/afar_client_build"
)

add_library(afar_android_jni SHARED
    afar_android_jni.c
    "${CMAKE_CURRENT_SOURCE_DIR}/../../../../../shared_c/af_mob_gesture.c"
)

target_include_directories(afar_android_jni PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../../../../shared_c"
)

target_compile_features(afar_android_jni PRIVATE c_std_11)
target_compile_options(afar_android_jni PRIVATE -Wall -Wextra -Werror)
target_link_libraries(afar_android_jni PRIVATE afar_mobile_core log android m)
