cmake_minimum_required(VERSION 3.24)
project(ReplayFoldFetchContentSmoke LANGUAGES C CXX)

include(FetchContent)
enable_testing()

set(REPLAYFOLD_SOURCE_DIR "" CACHE PATH "Local path to ReplayFold source tree")
if(NOT REPLAYFOLD_SOURCE_DIR)
  message(FATAL_ERROR "Pass -DREPLAYFOLD_SOURCE_DIR=/path/to/ReplayFold")
endif()

# Verify parent C++ standard / options are NOT polluted by ReplayFold.
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

FetchContent_Declare(
  ReplayFold
  SOURCE_DIR "${REPLAYFOLD_SOURCE_DIR}"
)
FetchContent_MakeAvailable(ReplayFold)

if(REPLAYFOLD_BUILD_TESTS)
  message(FATAL_ERROR "FetchContent unexpectedly defaulted REPLAYFOLD_BUILD_TESTS=ON")
endif()
if(REPLAYFOLD_BUILD_EXAMPLES)
  message(FATAL_ERROR "FetchContent unexpectedly defaulted REPLAYFOLD_BUILD_EXAMPLES=ON")
endif()
if(REPLAYFOLD_ENABLE_INSTALL)
  message(FATAL_ERROR "FetchContent unexpectedly defaulted REPLAYFOLD_ENABLE_INSTALL=ON")
endif()
if(NOT CMAKE_CXX_STANDARD STREQUAL "17")
  message(FATAL_ERROR "FetchContent polluted parent CMAKE_CXX_STANDARD=${CMAKE_CXX_STANDARD}")
endif()

add_executable(fetch_smoke consumer_fetch.cpp)
target_compile_features(fetch_smoke PRIVATE cxx_std_17)
target_link_libraries(fetch_smoke PRIVATE ReplayFold::c_static)
if(MSVC)
  target_compile_options(fetch_smoke PRIVATE /W4 /WX /utf-8 /EHsc)
else()
  target_compile_options(fetch_smoke PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()
add_test(NAME fetch_smoke COMMAND fetch_smoke)
