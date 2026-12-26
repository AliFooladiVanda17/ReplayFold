# Packaging

Build-system, package-manager, and container definitions for ReplayFold:

| Path | Description |
| --- | --- |
| [`cmake/`](cmake/) | `ReplayFoldConfig.cmake.in`, `replayfold-c.pc.in`, and `replayfold.pc.in` templates used by `CMakeLists.txt` |
| [`vcpkg/`](vcpkg/) | Starter `vcpkg` port skeleton (`portfile.cmake`, `vcpkg.json`); release `REF`/`SHA512` placeholders are filled upon publication |
| [`conan/conanfile.py`](conan/conanfile.py) | Starter Conan 2 recipe skeleton (unexecuted locally; Conan unavailable) |
| [`Containerfile`](Containerfile) | Multi-stage minimal Linux build definition (`debian:bookworm-slim`; unexecuted locally; Docker unavailable) |

> **Note:** A minimal manifest-mode `vcpkg.json` remains at the repository root because `vcpkg` manifest discovery expects it at the project root.
