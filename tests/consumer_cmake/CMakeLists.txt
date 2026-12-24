cmake_minimum_required(VERSION 3.24)
project(ReplayFoldInstalledConsumer LANGUAGES C CXX)

enable_testing()

find_package(ReplayFold CONFIG REQUIRED)

# 1. Pure ISO C99 consumer linking ReplayFold::c_shared
add_executable(consumer_c99_shared consumer_c99.c)
set_target_properties(
  consumer_c99_shared
  PROPERTIES
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)
target_link_libraries(consumer_c99_shared PRIVATE ReplayFold::c_shared)
if(MSVC)
  target_compile_options(consumer_c99_shared PRIVATE /TC /W4 /WX)
else()
  target_compile_options(consumer_c99_shared PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()
if(WIN32)
  add_custom_command(
    TARGET consumer_c99_shared
    POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      $<TARGET_FILE:ReplayFold::c_shared>
      $<TARGET_FILE_DIR:consumer_c99_shared>
  )
endif()
add_test(NAME consumer_c99_shared COMMAND consumer_c99_shared)

# 2. Pure ISO C99 consumer linking ReplayFold::c_static
add_executable(consumer_c99_static consumer_c99.c)
set_target_properties(
  consumer_c99_static
  PROPERTIES
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)
target_link_libraries(consumer_c99_static PRIVATE ReplayFold::c_static)
if(MSVC)
  target_compile_options(consumer_c99_static PRIVATE /TC /W4 /WX)
else()
  target_compile_options(consumer_c99_static PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()
add_test(NAME consumer_c99_static COMMAND consumer_c99_static)

# 3. C++11 no-exceptions / no-RTTI consumer linking ReplayFold::c_shared
if(MSVC)
  string(REPLACE "/EHsc" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
endif()
add_executable(consumer_cpp11_noexc consumer_cpp11.cpp)
set_target_properties(
  consumer_cpp11_noexc
  PROPERTIES
    CXX_STANDARD 11
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)
target_link_libraries(consumer_cpp11_noexc PRIVATE ReplayFold::c_shared)
if(MSVC)
  target_compile_options(consumer_cpp11_noexc PRIVATE /W4 /WX /utf-8 /EHs-c- /GR-)
else()
  target_compile_options(
    consumer_cpp11_noexc
    PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra -Wpedantic -Werror
  )
endif()
if(WIN32)
  add_custom_command(
    TARGET consumer_cpp11_noexc
    POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      $<TARGET_FILE:ReplayFold::c_shared>
      $<TARGET_FILE_DIR:consumer_cpp11_noexc>
  )
endif()
add_test(NAME consumer_cpp11_noexc COMMAND consumer_cpp11_noexc)

# 4. C++20 consumer linking ReplayFold::core and verifying header macro hygiene
add_executable(consumer_cpp20_core consumer_cpp20.cpp)
set_target_properties(
  consumer_cpp20_core
  PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)
target_link_libraries(consumer_cpp20_core PRIVATE ReplayFold::core)
if(MSVC)
  target_compile_options(consumer_cpp20_core PRIVATE /W4 /WX /permissive- /utf-8 /EHsc)
else()
  target_compile_options(consumer_cpp20_core PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()
add_test(NAME consumer_cpp20_core COMMAND consumer_cpp20_core)
