"""Starter Conan 2 recipe skeleton for ReplayFold (zero runtime dependencies).

CMake always builds all three PIC-enabled targets together (ReplayFold::core,
ReplayFold::c_static, and ReplayFold::c_shared) so consumers pick the exact
component they need without conflicting RF_STATIC / DLL flags.

Note: Conan is unavailable in the local Windows build environment, so this
recipe is a starter skeleton (not yet executed locally).
"""

import os

from conan import ConanFile
from conan.tools.cmake import CMake, CMakeDeps, CMakeToolchain, cmake_layout
from conan.tools.files import copy


class ReplayFoldConan(ConanFile):
    name = "replayfold"
    version = "1.0.0"
    license = "MIT"
    url = "https://github.com/AliFooladiVanda17/ReplayFold"
    description = (
        "Deterministic replay, hierarchical trace folding, causal fault "
        "minimization, formal trace validation, and ABI-stable C99 SDK."
    )
    settings = "os", "compiler", "build_type", "arch"

    def export_sources(self):
        repo_root = os.path.abspath(os.path.join(self.recipe_folder, "..", ".."))
        copy(self, "CMakeLists.txt", repo_root, self.export_sources_folder)
        copy(self, "LICENSE", repo_root, self.export_sources_folder)
        copy(self, "core/*", repo_root, self.export_sources_folder)
        copy(self, "sdk/*", repo_root, self.export_sources_folder)
        copy(self, "cli/*", repo_root, self.export_sources_folder)
        copy(self, "packaging/cmake/*", repo_root, self.export_sources_folder)

    def layout(self):
        cmake_layout(self)

    def generate(self):
        tc = CMakeToolchain(self)
        tc.variables["REPLAYFOLD_BUILD_TESTS"] = False
        tc.variables["REPLAYFOLD_BUILD_EXAMPLES"] = False
        tc.variables["REPLAYFOLD_ENABLE_INSTALL"] = True
        tc.generate()
        deps = CMakeDeps(self)
        deps.generate()

    def build(self):
        cmake = CMake(self)
        cmake.configure()
        cmake.build()

    def package(self):
        cmake = CMake(self)
        cmake.install()

    def package_info(self):
        self.cpp_info.set_property("cmake_file_name", "ReplayFold")

        self.cpp_info.components["core"].libs = ["replayfold_core"]
        self.cpp_info.components["core"].set_property("cmake_target_name", "ReplayFold::core")
        if self.settings.os in ("Linux", "FreeBSD"):
            self.cpp_info.components["core"].system_libs.append("pthread")

        self.cpp_info.components["c_static"].libs = ["replayfold_c_static"]
        self.cpp_info.components["c_static"].defines = ["RF_STATIC"]
        self.cpp_info.components["c_static"].set_property(
            "cmake_target_name", "ReplayFold::c_static"
        )
        self.cpp_info.components["c_static"].requires = ["core"]

        self.cpp_info.components["c_shared"].libs = ["replayfold_c"]
        self.cpp_info.components["c_shared"].set_property(
            "cmake_target_name", "ReplayFold::c_shared"
        )
