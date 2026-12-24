# Starter vcpkg port skeleton for ReplayFold 0.1.0.
# Replace REF and SHA512 with a published release tag commit and archive hash
# before submitting to a vcpkg registry or overlay port.
# ReplayFold unconditionally builds both static (core, c_static) and shared
# (c_shared) targets; add vcpkg_check_linkage() / target gating if targeting
# strict static-only triplets.
vcpkg_from_github(
  OUT_SOURCE_PATH SOURCE_PATH
  REPO AliFooladiVanda17/ReplayFold
  REF "<COMMIT_SHA_OR_RELEASE_TAG>"
  SHA512 "<REPLACE_WITH_ARCHIVE_SHA512>"
  HEAD_REF main
)

vcpkg_cmake_configure(
  SOURCE_PATH "${SOURCE_PATH}"
  OPTIONS
    -DREPLAYFOLD_BUILD_TESTS=OFF
    -DREPLAYFOLD_BUILD_EXAMPLES=OFF
    -DREPLAYFOLD_ENABLE_INSTALL=ON
)

vcpkg_cmake_install()
vcpkg_cmake_config_fixup(PACKAGE_NAME ReplayFold CONFIG_PATH lib/cmake/ReplayFold)
vcpkg_fixup_pkgconfig()
vcpkg_copy_tools(TOOL_NAMES replayfold AUTO_CLEAN)

file(REMOVE_RECURSE "${CURRENT_PACKAGES_DIR}/debug/include")
vcpkg_install_copyright(FILE_LIST "${SOURCE_PATH}/LICENSE")
