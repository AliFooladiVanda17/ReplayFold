cmake_minimum_required(VERSION 3.24)

project(ReplayFold VERSION 0.1.0 LANGUAGES CXX)

option(REPLAYFOLD_BUILD_TESTS "Build ReplayFold test suite" ON)
option(REPLAYFOLD_ENABLE_SANITIZERS "Enable ASan and UBSan on supported compilers" OFF)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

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
  src/types.cpp
  src/json_strict.cpp
  src/trace.cpp
  src/stream.cpp
  src/scheduler.cpp
  src/rover.cpp
  src/dispatch.cpp
  src/timetravel.cpp
  src/compare.cpp
  src/export_test.cpp
  src/causal_clock.cpp
  src/crc32c.cpp
  src/cpg_format.cpp
  src/recorder.cpp
  src/merkle.cpp
  src/fold.cpp
  src/causal_reduce.cpp
  src/monitor.cpp
  src/formal_export.cpp
  src/proof_bundle.cpp
  src/safe_io.cpp
)
target_compile_features(replayfold_core PUBLIC cxx_std_20)
target_include_directories(
  replayfold_core
  PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
target_link_libraries(
  replayfold_core
  PUBLIC replayfold_sanitizers Threads::Threads
  PRIVATE replayfold_warnings
)

add_executable(replayfold src/main.cpp)
target_compile_features(replayfold PRIVATE cxx_std_20)
target_include_directories(replayfold PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(replayfold PRIVATE replayfold_core replayfold_warnings)

if(REPLAYFOLD_BUILD_TESTS)
  enable_testing()
  if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/CMakeLists.txt")
    add_subdirectory(tests)
  endif()
endif()
