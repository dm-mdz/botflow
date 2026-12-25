# ============================================================================
# dm_ext_screen —— 跨平台屏幕快照捕获与运行平台标识可选静态扩展库
#
#   对外暴露 <dm/screen.h>，零 OS 公共头依赖，PIC 静态库，PUBLIC 链接核心 DM。
# ============================================================================

set(_dm_ext_screen_core "${DM_EXT_CORE_TARGET}")
if(NOT _dm_ext_screen_core)
  set(_dm_ext_screen_core "dm_static")
endif()

if(WIN32)
  set(_dm_ext_screen_sources src/plat/win/screen_plat.c)
elseif(APPLE)
  set(_dm_ext_screen_sources src/plat/mac/screen_plat_mac.c)
else()
  set(_dm_ext_screen_sources src/plat/posix/screen_plat.c)
endif()

add_library(dm_ext_screen STATIC
  ${_dm_ext_screen_sources}
  include/dm/screen.h)
set_target_properties(dm_ext_screen PROPERTIES
  C_STANDARD 11
  C_STANDARD_REQUIRED ON
  POSITION_INDEPENDENT_CODE ON)
if(COMMAND dm_enable_strict_warnings)
  dm_enable_strict_warnings(dm_ext_screen)
elseif(MSVC)
  target_compile_options(dm_ext_screen PRIVATE /W4 /WX)
else()
  target_compile_options(dm_ext_screen PRIVATE -Wall -Wextra -Werror)
endif()
target_include_directories(dm_ext_screen PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(dm_ext_screen PUBLIC ${_dm_ext_screen_core})
if(WIN32)
  target_link_libraries(dm_ext_screen PRIVATE gdi32 user32)
elseif(APPLE)
  find_library(DM_COREGRAPHICS_FW CoreGraphics REQUIRED)
  find_library(DM_APPLICATIONSERVICES_FW ApplicationServices REQUIRED)
  find_library(DM_COREFOUNDATION_FW CoreFoundation REQUIRED)
  target_link_libraries(dm_ext_screen PRIVATE
    ${DM_COREGRAPHICS_FW}
    ${DM_APPLICATIONSERVICES_FW}
    ${DM_COREFOUNDATION_FW})
endif()
add_library(dm::ext_screen ALIAS dm_ext_screen)
