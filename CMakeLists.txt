cmake_minimum_required(VERSION 3.24)

project(ReplayFold VERSION 1.0.0 LANGUAGES C CXX)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

option(REPLAYFOLD_BUILD_TESTS "Build ReplayFold test suite" ${PROJECT_IS_TOP_LEVEL})
option(REPLAYFOLD_BUILD_EXAMPLES "Build ReplayFold example targets" ${PROJECT_IS_TOP_LEVEL})
option(REPLAYFOLD_BUILD_BENCHMARKS "Build Milestone 8 benchmark harness" OFF)
option(REPLAYFOLD_ENABLE_INSTALL "Generate ReplayFold install and package rules" ${PROJECT_IS_TOP_LEVEL})
option(REPLAYFOLD_ENABLE_SANITIZERS "Enable ASan and UBSan on supported compilers" OFF)

# Only set global language standard defaults when ReplayFold is the top-level
# project so FetchContent/add_subdirectory never pollutes a parent build.
if(PROJECT_IS_TOP_LEVEL)
  set(CMAKE_C_STANDARD 99)
  set(CMAKE_C_STANDARD_REQUIRED ON)
  set(CMAKE_C_EXTENSIONS OFF)

  set(CMAKE_CXX_STANDARD 20)
  set(CMAKE_CXX_STANDARD_REQUIRED ON)
  set(CMAKE_CXX_EXTENSIONS OFF)
endif()

find_package(Threads REQUIRED)

add_library(replayfold_warnings INTERFACE)
if(MSVC)
  target_compile_options(replayfold_warnings INTERFACE /W4 /permissive- /utf-8 /EHsc)
else()
  target_compile_options(
    replayfold_warnings
    INTERFACE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wsign-conversion
  )
endif()

add_library(replayfold_c_warnings INTERFACE)
if(MSVC)
  target_compile_options(replayfold_c_warnings INTERFACE /W4 /utf-8)
else()
  target_compile_options(
    replayfold_c_warnings
    INTERFACE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wsign-conversion
  )
endif()

add_library(replayfold_sanitizers INTERFACE)
if(REPLAYFOLD_ENABLE_SANITIZERS)
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU" AND NOT MSVC)
    target_compile_options(
      replayfold_sanitizers INTERFACE -fsanitize=address,undefined -fno-omit-frame-pointer
    )
    target_link_options(replayfold_sanitizers INTERFACE -fsanitize=address,undefined)
  else()
    message(
      WARNING
      "REPLAYFOLD_ENABLE_SANITIZERS=ON is only configured for GCC/Clang drivers (not MSVC)."
    )
  endif()
endif()

add_library(
  replayfold_core
  STATIC
  core/src/types.cpp
  core/src/json_strict.cpp
  core/src/trace.cpp
  core/src/stream.cpp
  core/src/scheduler.cpp
  core/src/rover.cpp
  core/src/dispatch.cpp
  core/src/timetravel.cpp
  core/src/compare.cpp
  core/src/export_test.cpp
  core/src/causal_clock.cpp
  core/src/crc32c.cpp
  core/src/cpg_format.cpp
  core/src/recorder.cpp
  core/src/merkle.cpp
  core/src/fold.cpp
  core/src/causal_reduce.cpp
  core/src/monitor.cpp
  core/src/formal_export.cpp
  core/src/proof_bundle.cpp
  core/src/safe_io.cpp
  core/src/distributed.cpp
  core/src/shm_ring.cpp
  core/src/stitch.cpp
  core/src/plugin.cpp
  core/src/flight_recorder.cpp
  core/src/time_travel.cpp
  core/src/rfspec.cpp
  core/src/chaos_explore.cpp
  core/src/otel_interop.cpp
  core/src/ci_gate.cpp
  core/src/solver_prove.cpp
)
add_library(ReplayFold::core ALIAS replayfold_core)
target_compile_features(replayfold_core PUBLIC cxx_std_20)
target_include_directories(
  replayfold_core
  PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/core/include>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>"
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/core/src"
)
target_link_libraries(
  replayfold_core
  PUBLIC Threads::Threads
  PRIVATE "$<BUILD_INTERFACE:replayfold_warnings>"
)
if(REPLAYFOLD_ENABLE_SANITIZERS)
  target_link_libraries(replayfold_core PUBLIC "$<BUILD_INTERFACE:replayfold_sanitizers>")
endif()
set_target_properties(
  replayfold_core
  PROPERTIES
    EXPORT_NAME core
    POSITION_INDEPENDENT_CODE ON
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)

add_library(replayfold_c_static STATIC sdk/c/src/replayfold_c.cpp)
add_library(ReplayFold::c_static ALIAS replayfold_c_static)
target_compile_features(replayfold_c_static PRIVATE cxx_std_20)
target_compile_definitions(replayfold_c_static PUBLIC RF_STATIC)
target_include_directories(
  replayfold_c_static
  PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/sdk/c/include>"
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/sdk/cpp/include>"
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/sdk/shims/include>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>"
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/core/src"
)
target_link_libraries(
  replayfold_c_static
  PRIVATE replayfold_core "$<BUILD_INTERFACE:replayfold_warnings>"
)
if(REPLAYFOLD_ENABLE_SANITIZERS)
  target_link_libraries(replayfold_c_static PUBLIC "$<BUILD_INTERFACE:replayfold_sanitizers>")
endif()
set_target_properties(
  replayfold_c_static
  PROPERTIES
    EXPORT_NAME c_static
    POSITION_INDEPENDENT_CODE ON
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)

add_library(replayfold_c SHARED sdk/c/src/replayfold_c.cpp)
add_library(ReplayFold::c_shared ALIAS replayfold_c)
target_compile_features(replayfold_c PRIVATE cxx_std_20)
target_compile_definitions(replayfold_c PRIVATE RF_EXPORTS)
target_include_directories(
  replayfold_c
  PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/sdk/c/include>"
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/sdk/cpp/include>"
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/sdk/shims/include>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>"
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/core/src"
)
target_link_libraries(
  replayfold_c
  PRIVATE replayfold_core "$<BUILD_INTERFACE:replayfold_warnings>"
)
if(REPLAYFOLD_ENABLE_SANITIZERS)
  target_link_libraries(replayfold_c PRIVATE "$<BUILD_INTERFACE:replayfold_sanitizers>")
endif()
set_target_properties(
  replayfold_c
  PROPERTIES
    EXPORT_NAME c_shared
    C_VISIBILITY_PRESET hidden
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    OUTPUT_NAME replayfold_c
)
if(APPLE)
  target_link_options(
    replayfold_c
    PRIVATE
      "-Wl,-exported_symbols_list,${CMAKE_CURRENT_SOURCE_DIR}/sdk/c/src/replayfold_c.exp"
  )
  set_target_properties(
    replayfold_c
    PROPERTIES LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/sdk/c/src/replayfold_c.exp"
  )
elseif(UNIX)
  target_link_options(
    replayfold_c
    PRIVATE
      "-Wl,--exclude-libs,ALL"
      "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/sdk/c/src/replayfold_c.map"
  )
  set_target_properties(
    replayfold_c
    PROPERTIES LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/sdk/c/src/replayfold_c.map"
  )
endif()

add_executable(replayfold cli/main.cpp cli/studio_query.cpp)
target_compile_features(replayfold PRIVATE cxx_std_20)
target_include_directories(
  replayfold
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/cli" "${CMAKE_CURRENT_SOURCE_DIR}/core/src"
)
target_link_libraries(replayfold PRIVATE replayfold_core replayfold_warnings)

add_executable(replayfold-agent cli/agent_main.cpp)
target_compile_features(replayfold-agent PRIVATE cxx_std_20)
target_include_directories(
  replayfold-agent
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/cli" "${CMAKE_CURRENT_SOURCE_DIR}/core/src"
)
target_link_libraries(replayfold-agent PRIVATE replayfold_core replayfold_warnings Threads::Threads)
if(UNIX)
  target_link_libraries(replayfold_core PUBLIC ${CMAKE_DL_LIBS})
endif()
if(UNIX AND NOT APPLE)
  target_link_libraries(replayfold-agent PRIVATE rt)
  target_link_libraries(replayfold_core PUBLIC rt)
endif()

if(REPLAYFOLD_ENABLE_INSTALL)
  install(
    TARGETS replayfold_core replayfold_c_static replayfold_c
    EXPORT ReplayFoldTargets
    ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
    LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
  )
  install(
    TARGETS replayfold replayfold-agent
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
  )
  install(
    DIRECTORY
      "${CMAKE_CURRENT_SOURCE_DIR}/core/include/replayfold"
      "${CMAKE_CURRENT_SOURCE_DIR}/sdk/c/include/replayfold"
      "${CMAKE_CURRENT_SOURCE_DIR}/sdk/cpp/include/replayfold"
      "${CMAKE_CURRENT_SOURCE_DIR}/sdk/shims/include/replayfold"
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
    FILES_MATCHING
      PATTERN "*.h"
      PATTERN "*.hpp"
  )
  install(
    EXPORT ReplayFoldTargets
    FILE ReplayFoldTargets.cmake
    NAMESPACE ReplayFold::
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/ReplayFold"
  )
  configure_package_config_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/packaging/cmake/ReplayFoldConfig.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/ReplayFoldConfig.cmake"
    INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/ReplayFold"
  )
  write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/ReplayFoldConfigVersion.cmake"
    VERSION "${PROJECT_VERSION}"
    COMPATIBILITY SameMinorVersion
  )
  install(
    FILES
      "${CMAKE_CURRENT_BINARY_DIR}/ReplayFoldConfig.cmake"
      "${CMAKE_CURRENT_BINARY_DIR}/ReplayFoldConfigVersion.cmake"
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/ReplayFold"
  )

  if(IS_ABSOLUTE "${CMAKE_INSTALL_LIBDIR}")
    set(REPLAYFOLD_PC_PREFIX "${CMAKE_INSTALL_PREFIX}")
    set(REPLAYFOLD_PC_LIBDIR "${CMAKE_INSTALL_LIBDIR}")
  else()
    file(
      RELATIVE_PATH
      REPLAYFOLD_PC_PREFIX_REL
      "${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_LIBDIR}/pkgconfig"
      "${CMAKE_INSTALL_PREFIX}"
    )
    string(REGEX REPLACE "/+$" "" REPLAYFOLD_PC_PREFIX_REL "${REPLAYFOLD_PC_PREFIX_REL}")
    if(REPLAYFOLD_PC_PREFIX_REL STREQUAL "")
      set(REPLAYFOLD_PC_PREFIX "\${pcfiledir}")
    else()
      set(REPLAYFOLD_PC_PREFIX "\${pcfiledir}/${REPLAYFOLD_PC_PREFIX_REL}")
    endif()
    set(REPLAYFOLD_PC_LIBDIR "\${exec_prefix}/${CMAKE_INSTALL_LIBDIR}")
  endif()
  if(IS_ABSOLUTE "${CMAKE_INSTALL_INCLUDEDIR}")
    set(REPLAYFOLD_PC_INCLUDEDIR "${CMAKE_INSTALL_INCLUDEDIR}")
  else()
    set(REPLAYFOLD_PC_INCLUDEDIR "\${prefix}/${CMAKE_INSTALL_INCLUDEDIR}")
  endif()
  foreach(_rf_pc_var REPLAYFOLD_PC_PREFIX REPLAYFOLD_PC_LIBDIR REPLAYFOLD_PC_INCLUDEDIR)
    if(NOT "${${_rf_pc_var}}" MATCHES "^(/+|[A-Za-z]:/+)$")
      string(REGEX REPLACE "/+$" "" ${_rf_pc_var} "${${_rf_pc_var}}")
    endif()
  endforeach()
  unset(_rf_pc_var)
  if(WIN32)
    set(REPLAYFOLD_PC_LIBS_PRIVATE_LINE "")
  else()
    set(REPLAYFOLD_PC_LIBS_PRIVATE_LINE "Libs.private: -lpthread\n")
  endif()
  configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/packaging/cmake/replayfold-c.pc.in"
    "${CMAKE_CURRENT_BINARY_DIR}/replayfold-c.pc"
    @ONLY
    NEWLINE_STYLE LF
  )
  configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/packaging/cmake/replayfold.pc.in"
    "${CMAKE_CURRENT_BINARY_DIR}/replayfold.pc"
    @ONLY
    NEWLINE_STYLE LF
  )
  install(
    FILES
      "${CMAKE_CURRENT_BINARY_DIR}/replayfold-c.pc"
      "${CMAKE_CURRENT_BINARY_DIR}/replayfold.pc"
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/pkgconfig"
  )
endif()

if(REPLAYFOLD_BUILD_TESTS)
  enable_testing()
endif()

if(REPLAYFOLD_BUILD_BENCHMARKS)
  add_executable(replayfold_shm_bench benchmarks/shm_bench.cpp)
  target_compile_features(replayfold_shm_bench PRIVATE cxx_std_20)
  target_include_directories(
    replayfold_shm_bench
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/core/include" "${CMAKE_CURRENT_SOURCE_DIR}/core/src"
  )
  target_link_libraries(
    replayfold_shm_bench
    PRIVATE replayfold_c_static replayfold_warnings Threads::Threads
  )

  add_executable(
    replayfold_m8_bench
    benchmarks/m8_bench.cpp
    benchmarks/m8_bench_disabled.cpp
  )
  target_compile_features(replayfold_m8_bench PRIVATE cxx_std_20)
  target_include_directories(
    replayfold_m8_bench
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/core/include" "${CMAKE_CURRENT_SOURCE_DIR}/core/src"
  )
  target_link_libraries(
    replayfold_m8_bench
    PRIVATE
      replayfold_c_static
      replayfold_warnings
      Threads::Threads
  )
endif()

if(REPLAYFOLD_BUILD_EXAMPLES AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/examples/legacy_integration/CMakeLists.txt")
  add_subdirectory(examples/legacy_integration)
endif()

if(REPLAYFOLD_BUILD_EXAMPLES AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/examples/distributed_exchange/CMakeLists.txt")
  add_subdirectory(examples/distributed_exchange)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/plugins/official/protocol-decoder/CMakeLists.txt")
  add_subdirectory(plugins/official/protocol-decoder)
endif()

if(REPLAYFOLD_BUILD_TESTS)
  if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/CMakeLists.txt")
    add_subdirectory(tests)
  endif()
endif()
