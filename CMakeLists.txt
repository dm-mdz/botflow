cmake_minimum_required(VERSION 3.16)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

project(BotFlow
  VERSION 3.0.0
  DESCRIPTION "BotFlow Phase 3 Core and CLI"
  LANGUAGES C)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE "Debug" CACHE STRING "Build type" FORCE)
endif()

# 屏蔽 DM 子工程自带的演示应用与测试，仅构建 DM 库与插件客户端库
set(DM_BUILD_MAIN  OFF CACHE BOOL "" FORCE)
set(DM_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(DM_BUILD_PLUG  ON  CACHE BOOL "" FORCE)
set(DM_BUILD_CMDDM OFF CACHE BOOL "" FORCE)

set(DM_EXT_PROC   ON CACHE BOOL "" FORCE)
set(DM_EXT_HTTP   ON CACHE BOOL "" FORCE)
set(DM_EXT_CRYPTO ON CACHE BOOL "" FORCE)
set(DM_EXT_SQLITE ON CACHE BOOL "" FORCE)
set(DM_EXT_JSON   ON CACHE BOOL "" FORCE)
add_subdirectory(public)
add_subdirectory(public/ext/screen)

function(bf_enable_strict_warnings target)
  if(MSVC)
    target_compile_options(${target} PRIVATE /W4 /WX /experimental:c11atomics /utf-8 /wd4200 /wd4127)
    target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS)
  else()
    target_compile_options(${target} PRIVATE -Wall -Wextra -Werror)
  endif()
endfunction()

# ---- bf_core_lib (auto-discovered common / svc / biz / api core sources) ----
file(GLOB_RECURSE bf_common_sources CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/common/*.c")
file(GLOB_RECURSE bf_svc_sources CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/svc/*.c")
file(GLOB_RECURSE bf_biz_sources CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/biz/*.c")
file(GLOB_RECURSE bf_api_core_sources CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/src/api/local_rpc/*.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/api/mcp_server/*.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/api/proxy/*.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/api/agent_acp/*.c")
set(bf_core_lib_sources ${bf_common_sources} ${bf_svc_sources} ${bf_biz_sources} ${bf_api_core_sources})
if(bf_core_lib_sources)
  add_library(bf_core_lib STATIC ${bf_core_lib_sources})
  target_include_directories(bf_core_lib PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
  target_link_libraries(bf_core_lib PUBLIC
    dm_static
    dm::ext_http
    dm::ext_sqlite
    dm::ext_json
    dm::ext_crypto
    dm::ext_proc
    dm_ext_screen)
  if(TARGET mbedtls)
    target_link_libraries(bf_core_lib PRIVATE mbedtls mbedx509 mbedcrypto)
    target_compile_definitions(bf_core_lib PRIVATE BF_HAS_MBEDTLS=1)
  endif()
  set_target_properties(bf_core_lib PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
  bf_enable_strict_warnings(bf_core_lib)
endif()

# ---- Bundled Mozilla CA certificates for TLS proxy (BF-526) ----
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/packaging/common/cacert.pem")
  configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/packaging/common/cacert.pem"
    "${CMAKE_BINARY_DIR}/certs/cacert.pem"
    COPYONLY)
endif()

# ---- botflow-core ----
add_executable(botflow-core
  src/main.c
  src/main_hooks.c)
target_include_directories(botflow-core PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(TARGET bf_core_lib)
  target_link_libraries(botflow-core PRIVATE bf_core_lib dm_static)
else()
  target_link_libraries(botflow-core PRIVATE dm_static)
endif()
set_target_properties(botflow-core PROPERTIES
  C_STANDARD 11
  C_STANDARD_REQUIRED ON
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
bf_enable_strict_warnings(botflow-core)

# ---- botflow-cli ----
add_executable(botflow-cli
  src/api/cli/bf_cli_main.c)
target_include_directories(botflow-cli PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
  "${CMAKE_CURRENT_SOURCE_DIR}/public/core/dm/include")
target_compile_definitions(botflow-cli PRIVATE BF_CLI_USE_PLUG_FULL=1)
target_link_libraries(botflow-cli PRIVATE dm_plug_full_static)
set_target_properties(botflow-cli PROPERTIES
  C_STANDARD 11
  C_STANDARD_REQUIRED ON
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
bf_enable_strict_warnings(botflow-cli)

# ---- Auto-discovered C11 unit tests under test/unit/**/CMakeLists.txt ----
option(BF_BUILD_TESTS "Build BotFlow C11 unit tests" ON)
if(BF_BUILD_TESTS)
  enable_testing()
  function(bf_add_unit_test target)
    add_executable(${target} ${ARGN} "${CMAKE_SOURCE_DIR}/test/unit/common/bf_test_loopback_init.c")
    target_include_directories(${target} PRIVATE "${CMAKE_SOURCE_DIR}/src")
    if(TARGET bf_core_lib)
      target_link_libraries(${target} PRIVATE bf_core_lib dm_static)
    else()
      target_link_libraries(${target} PRIVATE dm_static)
    endif()
    set_target_properties(${target} PROPERTIES
      C_STANDARD 11
      C_STANDARD_REQUIRED ON
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/test")
    bf_enable_strict_warnings(${target})
    add_test(NAME "${target}" COMMAND "${target}")
    set_property(TEST "${target}" APPEND PROPERTY ENVIRONMENT "BOTFLOW_BIND_LOOPBACK=1")
  endfunction()
  file(GLOB_RECURSE bf_unit_manifests CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/test/unit/*/CMakeLists.txt")
  foreach(_m IN LISTS bf_unit_manifests)
    get_filename_component(_d "${_m}" DIRECTORY)
    file(RELATIVE_PATH _rel "${CMAKE_CURRENT_SOURCE_DIR}" "${_d}")
    add_subdirectory("${_d}" "${CMAKE_BINARY_DIR}/${_rel}")
  endforeach()
endif()
