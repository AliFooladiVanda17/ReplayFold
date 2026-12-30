add_executable(ex_gateway ex_gateway.cpp)
target_compile_features(ex_gateway PRIVATE cxx_std_20)
target_include_directories(ex_gateway PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" "${PROJECT_SOURCE_DIR}/core/src")
target_link_libraries(ex_gateway PRIVATE replayfold_core replayfold_warnings Threads::Threads)

add_executable(ex_message_hub ex_message_hub.cpp)
target_compile_features(ex_message_hub PRIVATE cxx_std_20)
target_include_directories(ex_message_hub PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" "${PROJECT_SOURCE_DIR}/core/src")
target_link_libraries(ex_message_hub PRIVATE replayfold_core replayfold_warnings Threads::Threads)

add_executable(ex_matching_core ex_matching_core.cpp)
target_compile_features(ex_matching_core PRIVATE cxx_std_20)
target_include_directories(ex_matching_core PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" "${PROJECT_SOURCE_DIR}/core/src")
target_link_libraries(ex_matching_core PRIVATE replayfold_core replayfold_warnings Threads::Threads)

add_executable(ex_risk_service ex_risk_service.cpp)
target_compile_features(ex_risk_service PRIVATE cxx_std_20)
target_include_directories(ex_risk_service PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" "${PROJECT_SOURCE_DIR}/core/src")
target_link_libraries(ex_risk_service PRIVATE replayfold_core replayfold_warnings Threads::Threads)
