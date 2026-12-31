cmake_minimum_required(VERSION 3.16)

# Standalone pure-C11 shared mobile Afar client engine (zero DM/libuv/mbedTLS deps).
# Reusable by macOS/Linux host CTest, iOS static build, Android NDK, and HarmonyOS NDK.

set(_af_monocypher_dir "${CMAKE_CURRENT_LIST_DIR}/../../public/ext/third_party/monocypher")
set(_af_monocypher_c "${_af_monocypher_dir}/monocypher.c")

set(_af_mob_sources
  "${CMAKE_CURRENT_LIST_DIR}/src/af_direct_proto.c"
  "${CMAKE_CURRENT_LIST_DIR}/src/af_vid_udp.c"
  "${CMAKE_CURRENT_LIST_DIR}/src/af_aud_udp.c"
  "${CMAKE_CURRENT_LIST_DIR}/src/af_ipad_touch.c"
  "${CMAKE_CURRENT_LIST_DIR}/src/af_ipad_layout.c"
  "${CMAKE_CURRENT_LIST_DIR}/src/af_mob_crypto.c"
  "${CMAKE_CURRENT_LIST_DIR}/src/af_mob_session.c"
  "${CMAKE_CURRENT_LIST_DIR}/src/af_mob_vid_rx.c"
  "${CMAKE_CURRENT_LIST_DIR}/src/af_mob_in_tx.c"
  "${CMAKE_CURRENT_LIST_DIR}/src/af_mob_aud.c"
)

add_library(afar_mobile_core STATIC
  ${_af_mob_sources}
  "${_af_monocypher_c}"
)

set_target_properties(afar_mobile_core PROPERTIES
  OUTPUT_NAME "afar_mobile_core"
  C_STANDARD 11
  C_STANDARD_REQUIRED ON
  C_EXTENSIONS OFF
  POSITION_INDEPENDENT_CODE ON
)

target_include_directories(afar_mobile_core
  PUBLIC
    "${CMAKE_CURRENT_LIST_DIR}/include"
  PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}/src"
    "${_af_monocypher_dir}"
)

if(UNIX)
  target_compile_definitions(afar_mobile_core PRIVATE _POSIX_C_SOURCE=200809L)
  if(APPLE)
    target_compile_definitions(afar_mobile_core PRIVATE _DARWIN_C_SOURCE=1)
  endif()
endif()

if(MSVC)
  set_source_files_properties(${_af_mob_sources} PROPERTIES COMPILE_OPTIONS "/W4;/WX")
  set_source_files_properties("${_af_monocypher_c}" PROPERTIES COMPILE_OPTIONS "/w")
else()
  set_source_files_properties(${_af_mob_sources} PROPERTIES
    COMPILE_OPTIONS "-Wall;-Wextra;-Werror")
  set_source_files_properties("${_af_monocypher_c}" PROPERTIES
    COMPILE_OPTIONS "-w")
endif()

if(UNIX AND NOT APPLE AND NOT ANDROID)
  target_link_libraries(afar_mobile_core PUBLIC pthread m)
elseif(APPLE)
  target_link_libraries(afar_mobile_core PUBLIC pthread m)
elseif(ANDROID)
  target_link_libraries(afar_mobile_core PUBLIC m)
endif()
