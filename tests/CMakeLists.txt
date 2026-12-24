function(replayfold_add_test_executable target_name source_file)
  add_executable(${target_name} "${source_file}")
  target_compile_features(${target_name} PRIVATE cxx_std_20)
  target_include_directories(
    ${target_name}
    PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}"
      "${CMAKE_SOURCE_DIR}/src"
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
target_compile_definitions(test_formal_and_bundle PRIVATE REPLAYFOLD_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
