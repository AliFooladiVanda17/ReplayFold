add_library(rf_plugin_protocol_decoder SHARED protocol_decoder.c)
set_target_properties(
  rf_plugin_protocol_decoder
  PROPERTIES
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
    C_VISIBILITY_PRESET hidden
    OUTPUT_NAME protocol_decoder
    RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/plugins/official/protocol-decoder"
    LIBRARY_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/plugins/official/protocol-decoder"
)
target_include_directories(rf_plugin_protocol_decoder PRIVATE "${PROJECT_SOURCE_DIR}/plugins/sdk")
target_link_libraries(rf_plugin_protocol_decoder PRIVATE replayfold_c_warnings)
if(MSVC)
  target_compile_options(rf_plugin_protocol_decoder PRIVATE /TC /W4 /WX)
else()
  target_compile_options(rf_plugin_protocol_decoder PRIVATE -pedantic-errors -Werror)
endif()
if(APPLE)
  target_link_options(
    rf_plugin_protocol_decoder
    PRIVATE "-Wl,-exported_symbols_list,${PROJECT_SOURCE_DIR}/plugins/sdk/rf_plugin.exp"
  )
  set_target_properties(
    rf_plugin_protocol_decoder
    PROPERTIES LINK_DEPENDS "${PROJECT_SOURCE_DIR}/plugins/sdk/rf_plugin.exp"
  )
elseif(UNIX)
  target_link_options(
    rf_plugin_protocol_decoder
    PRIVATE
      "-Wl,--exclude-libs,ALL"
      "-Wl,--version-script=${PROJECT_SOURCE_DIR}/plugins/sdk/rf_plugin.map"
  )
  set_target_properties(
    rf_plugin_protocol_decoder
    PROPERTIES LINK_DEPENDS "${PROJECT_SOURCE_DIR}/plugins/sdk/rf_plugin.map"
  )
endif()
add_custom_command(
  TARGET rf_plugin_protocol_decoder
  POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
    "${CMAKE_CURRENT_SOURCE_DIR}/plugin.json"
    "${PROJECT_BINARY_DIR}/plugins/official/protocol-decoder/plugin.json"
)
if(REPLAYFOLD_ENABLE_INSTALL)
  install(
    TARGETS rf_plugin_protocol_decoder
    RUNTIME DESTINATION "plugins/official/protocol-decoder"
    LIBRARY DESTINATION "plugins/official/protocol-decoder"
  )
  install(
    FILES "${CMAKE_CURRENT_SOURCE_DIR}/plugin.json"
    DESTINATION "plugins/official/protocol-decoder"
  )
endif()
