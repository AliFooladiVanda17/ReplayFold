# Strip CMake's default /EHsc locally so legacy_worker_* compile cleanly with
# /EHs-c- /GR- (no D9025); legacy_integration_* re-add /EHsc explicitly.
if(MSVC)
  string(REPLACE "/EHsc" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
endif()

function(rf_configure_noexc_nortti target_name)
  set_target_properties(
    ${target_name}
    PROPERTIES
      CXX_STANDARD 11
      CXX_STANDARD_REQUIRED ON
      CXX_EXTENSIONS OFF
  )
  if(MSVC)
    target_compile_options(${target_name} PRIVATE /W4 /utf-8 /EHs-c- /GR-)
  else()
    target_compile_options(
      ${target_name}
      PRIVATE
        -fno-exceptions
        -fno-rtti
        -Wall
        -Wextra
        -Wpedantic
        -Wconversion
        -Wshadow
        -Wsign-conversion
    )
  endif()
endfunction()

# Shared-SDK variant (links replayfold_c DLL / .so).
add_library(legacy_worker_shared OBJECT legacy_worker.cpp)
rf_configure_noexc_nortti(legacy_worker_shared)
target_include_directories(
  legacy_worker_shared
  PRIVATE
    "${PROJECT_SOURCE_DIR}/sdk/c/include"
    "${PROJECT_SOURCE_DIR}/sdk/cpp/include"
    "${PROJECT_SOURCE_DIR}/sdk/shims/include"
    "${CMAKE_CURRENT_SOURCE_DIR}"
)

add_executable(legacy_integration_demo legacy_main.cpp legacy_store.c $<TARGET_OBJECTS:legacy_worker_shared>)
target_include_directories(legacy_integration_demo PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(legacy_integration_demo PRIVATE replayfold_c replayfold_c_warnings Threads::Threads)
target_compile_definitions(
  legacy_integration_demo
  PRIVATE REPLAYFOLD_LEGACY_SPEC_PATH="${CMAKE_CURRENT_SOURCE_DIR}/legacy_spec.json"
)
if(MSVC)
  target_compile_options(legacy_integration_demo PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/W4 /permissive- /utf-8 /EHsc>)
else()
  target_compile_options(
    legacy_integration_demo
    PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wsign-conversion>
  )
endif()
if(WIN32)
  add_custom_command(
    TARGET legacy_integration_demo
    POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      $<TARGET_FILE:replayfold_c>
      $<TARGET_FILE_DIR:legacy_integration_demo>
  )
endif()

# Static compile-out variant (REPLAYFOLD_DISABLE=1, links replayfold_c_static).
add_library(legacy_worker_disabled OBJECT legacy_worker.cpp)
rf_configure_noexc_nortti(legacy_worker_disabled)
target_compile_definitions(legacy_worker_disabled PRIVATE RF_STATIC REPLAYFOLD_DISABLE=1)
target_include_directories(
  legacy_worker_disabled
  PRIVATE
    "${PROJECT_SOURCE_DIR}/sdk/c/include"
    "${PROJECT_SOURCE_DIR}/sdk/cpp/include"
    "${PROJECT_SOURCE_DIR}/sdk/shims/include"
    "${CMAKE_CURRENT_SOURCE_DIR}"
)

add_executable(legacy_integration_disabled legacy_main.cpp legacy_store.c $<TARGET_OBJECTS:legacy_worker_disabled>)
target_include_directories(legacy_integration_disabled PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(legacy_integration_disabled PRIVATE replayfold_c_static replayfold_c_warnings Threads::Threads)
target_compile_definitions(
  legacy_integration_disabled
  PRIVATE
    REPLAYFOLD_DISABLE=1
    REPLAYFOLD_LEGACY_SPEC_PATH="${CMAKE_CURRENT_SOURCE_DIR}/legacy_spec.json"
)
if(MSVC)
  target_compile_options(legacy_integration_disabled PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/W4 /permissive- /utf-8 /EHsc>)
else()
  target_compile_options(
    legacy_integration_disabled
    PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wsign-conversion>
  )
endif()

if(REPLAYFOLD_BUILD_TESTS)
  add_test(NAME legacy_integration_demo COMMAND legacy_integration_demo)
  add_test(NAME legacy_integration_disabled COMMAND legacy_integration_disabled)
endif()
