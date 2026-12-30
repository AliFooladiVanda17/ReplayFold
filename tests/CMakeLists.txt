function(replayfold_add_test_executable target_name source_file)
  add_executable(${target_name} "${source_file}")
  target_compile_features(${target_name} PRIVATE cxx_std_20)
  target_include_directories(
    ${target_name}
    PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}"
      "${PROJECT_SOURCE_DIR}/core/src"
  )
  target_link_libraries(
    ${target_name}
    PRIVATE
      replayfold_core
      replayfold_warnings
  )
  add_test(NAME ${target_name} COMMAND ${target_name})
endfunction()

replayfold_add_test_executable(test_json_trace test_json_trace.cpp)
replayfold_add_test_executable(test_case_a test_case_a.cpp)
replayfold_add_test_executable(test_case_b test_case_b.cpp)
replayfold_add_test_executable(test_reduce test_reduce.cpp)
replayfold_add_test_executable(test_faults test_faults.cpp)
replayfold_add_test_executable(test_timetravel test_timetravel.cpp)
replayfold_add_test_executable(test_fuzz_smoke test_fuzz_smoke.cpp)
replayfold_add_test_executable(test_causal_clock test_causal_clock.cpp)
replayfold_add_test_executable(test_cpg_format test_cpg_format.cpp)
replayfold_add_test_executable(test_recorder test_recorder.cpp)
replayfold_add_test_executable(test_merkle test_merkle.cpp)
replayfold_add_test_executable(test_fold test_fold.cpp)
replayfold_add_test_executable(test_causal_reduce test_causal_reduce.cpp)
replayfold_add_test_executable(test_monitor test_monitor.cpp)
replayfold_add_test_executable(test_formal_and_bundle test_formal_and_bundle.cpp)
target_compile_definitions(test_formal_and_bundle PRIVATE REPLAYFOLD_SOURCE_DIR="${PROJECT_SOURCE_DIR}")

# --- Milestone 5: C99 Embeddable SDK & Legacy Integration Tests ---

# Strip CMake's default /EHsc locally so test_c_sdk_cpp11_noexc compiles with
# /EHs-c- without D9025; all C++20 tests still receive /EHsc via replayfold_warnings.
if(MSVC)
  string(REPLACE "/EHsc" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
endif()

set(rf_c99_extra_sources "")
if(WIN32)
  list(APPEND rf_c99_extra_sources "${PROJECT_SOURCE_DIR}/examples/legacy_interposition/win_hook_table.c")
endif()

add_executable(test_c_sdk_c99 test_c_sdk_c99.c ${rf_c99_extra_sources})
set_target_properties(
  test_c_sdk_c99
  PROPERTIES
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)
target_include_directories(
  test_c_sdk_c99
  PRIVATE "${PROJECT_SOURCE_DIR}/examples/legacy_interposition"
)
target_link_libraries(test_c_sdk_c99 PRIVATE replayfold_c_static replayfold_c_warnings)
if(MSVC)
  target_compile_options(test_c_sdk_c99 PRIVATE /TC /W4 /WX)
else()
  target_compile_options(test_c_sdk_c99 PRIVATE -pedantic-errors -Werror)
endif()
add_test(NAME test_c_sdk_c99 COMMAND test_c_sdk_c99)

add_executable(test_c_sdk_disabled test_c_sdk_disabled.c)
set_target_properties(
  test_c_sdk_disabled
  PROPERTIES
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)
target_compile_definitions(test_c_sdk_disabled PRIVATE REPLAYFOLD_DISABLE=1)
target_include_directories(
  test_c_sdk_disabled
  PRIVATE
    "${PROJECT_SOURCE_DIR}/sdk/c/include"
    "${PROJECT_SOURCE_DIR}/sdk/cpp/include"
    "${PROJECT_SOURCE_DIR}/sdk/shims/include"
)
target_link_libraries(test_c_sdk_disabled PRIVATE replayfold_c_warnings)
if(MSVC)
  target_compile_options(test_c_sdk_disabled PRIVATE /TC /W4 /WX)
else()
  target_compile_options(test_c_sdk_disabled PRIVATE -pedantic-errors -Werror)
endif()
add_test(NAME test_c_sdk_disabled COMMAND test_c_sdk_disabled)

add_executable(test_c_sdk_cpp11_noexc test_c_sdk_cpp11_noexc.cpp)
set_target_properties(
  test_c_sdk_cpp11_noexc
  PROPERTIES
    CXX_STANDARD 11
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)
target_link_libraries(test_c_sdk_cpp11_noexc PRIVATE replayfold_c_static)
if(MSVC)
  target_compile_options(test_c_sdk_cpp11_noexc PRIVATE /W4 /WX /utf-8 /EHs-c- /GR-)
else()
  target_compile_options(
    test_c_sdk_cpp11_noexc
    PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wsign-conversion -Werror
  )
endif()
add_test(NAME test_c_sdk_cpp11_noexc COMMAND test_c_sdk_cpp11_noexc)

# Shared-library (DLL/.so) ABI & host-safety test suite.
add_executable(test_c_sdk_abi test_c_sdk_abi.cpp)
target_compile_features(test_c_sdk_abi PRIVATE cxx_std_20)
target_include_directories(
  test_c_sdk_abi
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${PROJECT_SOURCE_DIR}/core/include"
)
target_link_libraries(test_c_sdk_abi PRIVATE replayfold_c replayfold_warnings replayfold_sanitizers Threads::Threads)
if(WIN32)
  add_custom_command(
    TARGET test_c_sdk_abi
    POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      $<TARGET_FILE:replayfold_c>
      $<TARGET_FILE_DIR:test_c_sdk_abi>
  )
endif()
add_test(NAME test_c_sdk_abi COMMAND test_c_sdk_abi)

# --- Milestone 8: Fuzz Corpus Regression & Concurrency Chaos Stress ---

add_executable(test_fuzz_corpus test_fuzz_corpus.cpp fuzz/fuzz_targets.cpp)
target_compile_features(test_fuzz_corpus PRIVATE cxx_std_20)
target_compile_definitions(
  test_fuzz_corpus PRIVATE REPLAYFOLD_SOURCE_DIR="${PROJECT_SOURCE_DIR}"
)
target_include_directories(
  test_fuzz_corpus
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${PROJECT_SOURCE_DIR}/core/include"
    "${PROJECT_SOURCE_DIR}/core/src"
)
target_link_libraries(
  test_fuzz_corpus
  PRIVATE
    replayfold_c_static
    replayfold_warnings
    replayfold_sanitizers
    Threads::Threads
)
add_test(NAME test_fuzz_corpus COMMAND test_fuzz_corpus)

add_executable(test_concurrency_chaos test_concurrency_chaos.cpp)
target_compile_features(test_concurrency_chaos PRIVATE cxx_std_20)
target_include_directories(
  test_concurrency_chaos
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${PROJECT_SOURCE_DIR}/core/include"
    "${PROJECT_SOURCE_DIR}/core/src"
)
target_link_libraries(
  test_concurrency_chaos
  PRIVATE
    replayfold_c_static
    replayfold_warnings
    replayfold_sanitizers
    Threads::Threads
)
add_test(NAME test_concurrency_chaos COMMAND test_concurrency_chaos)

# --- Milestone 12: Distributed Context, SHM Ring, Stitcher & Isolated Replay ---

add_executable(test_distributed test_distributed.cpp)
target_compile_features(test_distributed PRIVATE cxx_std_20)
target_include_directories(
  test_distributed
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${PROJECT_SOURCE_DIR}/core/include"
    "${PROJECT_SOURCE_DIR}/core/src"
)
target_link_libraries(
  test_distributed PRIVATE replayfold_c_static replayfold_warnings Threads::Threads
)
add_test(NAME test_distributed COMMAND test_distributed)

# --- Milestone 17: Flight Recorder, Time-Travel & Counterfactual Replay ---

add_executable(test_flight_and_time_travel test_flight_and_time_travel.cpp)
target_compile_features(test_flight_and_time_travel PRIVATE cxx_std_20)
target_include_directories(
  test_flight_and_time_travel
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${PROJECT_SOURCE_DIR}/core/include"
    "${PROJECT_SOURCE_DIR}/core/src"
)
target_link_libraries(
  test_flight_and_time_travel PRIVATE replayfold_c_static replayfold_warnings Threads::Threads
)
add_test(NAME test_flight_and_time_travel COMMAND test_flight_and_time_travel)

# --- Milestone 15: Native C99 Plugin ABI & Protocol Decoder Fuzz Test ---

add_executable(
  test_plugin_abi
  test_plugin_abi.cpp
  "${PROJECT_SOURCE_DIR}/plugins/official/protocol-decoder/protocol_decoder.c"
)
target_compile_features(test_plugin_abi PRIVATE cxx_std_20)
set_source_files_properties(
  "${PROJECT_SOURCE_DIR}/plugins/official/protocol-decoder/protocol_decoder.c"
  PROPERTIES
    LANGUAGE C
    COMPILE_OPTIONS "$<IF:$<C_COMPILER_ID:MSVC>,/TC;/W4;/WX,-std=c99;-pedantic-errors;-Werror>"
)
target_include_directories(
  test_plugin_abi
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${PROJECT_SOURCE_DIR}/core/src"
    "${PROJECT_SOURCE_DIR}/plugins/sdk"
)
target_link_libraries(
  test_plugin_abi
  PRIVATE
    replayfold_core
    replayfold_warnings
    replayfold_sanitizers
)
add_test(NAME test_plugin_abi COMMAND test_plugin_abi)

# --- Milestone 13: Polyglot Interop Hop Helpers (Pure C99 & C++11 no-exc) ---

add_executable(polyglot_hop_c99 polyglot_hop_c99.c)
set_target_properties(
  polyglot_hop_c99
  PROPERTIES
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)
target_link_libraries(polyglot_hop_c99 PRIVATE replayfold_c_static replayfold_c_warnings)
if(MSVC)
  target_compile_options(polyglot_hop_c99 PRIVATE /TC /W4 /WX)
else()
  target_compile_options(polyglot_hop_c99 PRIVATE -pedantic-errors -Werror)
endif()

add_executable(polyglot_hop_cpp polyglot_hop_cpp.cpp)
set_target_properties(
  polyglot_hop_cpp
  PROPERTIES
    CXX_STANDARD 11
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)
target_link_libraries(polyglot_hop_cpp PRIVATE replayfold_c_static)
if(MSVC)
  target_compile_options(polyglot_hop_cpp PRIVATE /W4 /WX /utf-8 /EHs-c- /GR-)
else()
  target_compile_options(
    polyglot_hop_cpp
    PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra -Wpedantic -Werror
  )
endif()

# --- Milestone 18: Chaos Explorer, .rfspec DSL, OTLP/Chrome Interop, CI Gate & Solver Prove ---

add_executable(test_m18_core test_m18_core.cpp)
target_include_directories(
  test_m18_core
  PRIVATE "${PROJECT_SOURCE_DIR}/core/src"
)
target_link_libraries(
  test_m18_core
  PRIVATE replayfold_core replayfold_warnings replayfold_sanitizers
)
add_test(NAME test_m18_core COMMAND test_m18_core)
