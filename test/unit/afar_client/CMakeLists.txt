if(TARGET afar_mobile_core)
  add_executable(test_afar_mobile_core test_afar_mobile_core.c)
  target_link_libraries(test_afar_mobile_core PRIVATE afar_mobile_core)
  set_target_properties(test_afar_mobile_core PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/test"
  )
  if(UNIX)
    target_compile_definitions(test_afar_mobile_core PRIVATE _POSIX_C_SOURCE=200809L)
    if(APPLE)
      target_compile_definitions(test_afar_mobile_core PRIVATE _DARWIN_C_SOURCE=1)
    endif()
  endif()
  if(NOT MSVC)
    target_compile_options(test_afar_mobile_core PRIVATE -Wall -Wextra -Werror)
  endif()
  add_test(NAME test_afar_mobile_core COMMAND test_afar_mobile_core)
  set(_af_test_tmp "${CMAKE_BINARY_DIR}/ctest_tmp/test_afar_mobile_core")
  set_property(TEST test_afar_mobile_core APPEND PROPERTY ENVIRONMENT
    "TMPDIR=${_af_test_tmp}"
    "TEMP=${_af_test_tmp}"
    "TMP=${_af_test_tmp}")
endif()
