#!/usr/bin/env python3
"""Deterministic cross-platform release packager and verifier for ReplayFold.

Stages a release archive directly from a `cmake --install` prefix plus Studio
assets, legacy integration example, and top-level governance files.

Outputs `.zip` on Windows and `.tar.gz` on Linux/macOS into `dist/`, alongside
`SHA256SUMS.txt`. `--verify-package` verifies the SHA-256 digest, safely
extracts the archive (with zip-slip/tar-slip/symlink protections), runs CLI and
bundle smoke checks, and compiles/runs an external out-of-tree pure C99 CMake
consumer via `find_package(ReplayFold CONFIG REQUIRED)`.
"""

from __future__ import annotations

import argparse
import gzip
import hashlib
import io
import json
import os
from pathlib import Path, PurePosixPath
import platform
import re
import shutil
import stat
import subprocess
import sys
import tarfile
import tempfile
import zipfile

REPO_ROOT = Path(__file__).resolve().parent.parent
SAFE_TOKEN_RE = re.compile(r"[A-Za-z0-9][A-Za-z0-9._-]{0,63}\Z")
SHA256_LINE_RE = re.compile(r"^([0-9a-f]{64}) [ *](.+)$")
FIXED_MTIME = 1767225600  # 2026-01-01T00:00:00Z (deterministic archive metadata)
FIXED_ZIP_DATE = (2026, 1, 1, 0, 0, 0)

C99_CONSUMER_CMAKE = """\
cmake_minimum_required(VERSION 3.24)
project(ReplayFoldPkgSmoke LANGUAGES C)
enable_testing()
find_package(ReplayFold CONFIG REQUIRED)
add_executable(pkg_smoke smoke.c)
set_target_properties(
  pkg_smoke
  PROPERTIES
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)
target_link_libraries(pkg_smoke PRIVATE ReplayFold::c_shared)
if(MSVC)
  target_compile_options(pkg_smoke PRIVATE /TC /W4 /WX)
else()
  target_compile_options(pkg_smoke PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()
if(WIN32)
  add_custom_command(
    TARGET pkg_smoke
    POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      $<TARGET_FILE:ReplayFold::c_shared>
      $<TARGET_FILE_DIR:pkg_smoke>
  )
endif()
add_test(NAME pkg_smoke COMMAND pkg_smoke)
"""

C99_CONSUMER_SRC = """\
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include "replayfold/legacy_shims.h"
#include "replayfold/replayfold_c.h"
#include <stdio.h>
#include <string.h>

int main(void) {
  rf_context_options_t opts;
  rf_context_t* ctx = NULL;
  rf_monitor_t* mon = NULL;
  rf_event_desc_t ev;
  rf_monitor_report_t rep;
  const char* spec_json =
      "{\\"spec_version\\":1,\\"spec_id\\":\\"pkg_smoke\\",\\"rules\\":["
      "{\\"id\\":\\"r\\",\\"kind\\":\\"state_invariant\\",\\"expr\\":{"
      "\\"op\\":\\"ge\\",\\"args\\":[{\\"op\\":\\"field\\",\\"scope\\":\\"state\\",\\"key\\":\\"x\\"},"
      "{\\"op\\":\\"int\\",\\"value\\":0}]}}]}";
  const char* snap = "{\\"x\\":7}";
  uint64_t rng = 1u;

  if (rf_abi_version() != RF_ABI_VERSION) return 1;
  RF_INIT_STRUCT(&opts, rf_context_options_t);
  opts.start_active = 1u;
  if (rf_context_create(&opts, &ctx) != RF_OK || ctx == NULL) return 2;
  (void)rf_shim_time_ns(ctx);
  if (rf_shim_rand_u64(ctx, &rng) == 0u) {
    rf_context_destroy(ctx);
    return 3;
  }
  if (rf_monitor_create_from_json(ctx, spec_json, strlen(spec_json), NULL, &mon) != RF_OK) {
    rf_context_destroy(ctx);
    return 4;
  }
  RF_INIT_STRUCT(&ev, rf_event_desc_t);
  ev.kind = RF_EVENT_CHECKPOINT;
  ev.op_descriptor = "cp";
  ev.op_descriptor_len = 2u;
  ev.has_state_snapshot = 1u;
  ev.state_snapshot_bytes = (const uint8_t*)snap;
  ev.state_snapshot_len = strlen(snap);
  if (rf_monitor_feed_event(mon, 1u, 1u, 1u, &ev) != RF_OK) {
    rf_monitor_destroy(mon);
    rf_context_destroy(ctx);
    return 5;
  }
  RF_INIT_STRUCT(&rep, rf_monitor_report_t);
  if (rf_monitor_finalize(mon, &rep) != RF_OK || rep.status != RF_MONITOR_SATISFIED) {
    rf_monitor_destroy(mon);
    rf_context_destroy(ctx);
    return 6;
  }
  rf_monitor_destroy(mon);
  rf_context_destroy(ctx);
  printf("pkg_smoke PASSED\\n");
  return 0;
}
"""


def validate_token(name: str, value: str) -> str:
    if (
        not value
        or ".." in value
        or value.endswith(".")
        or "\n" in value
        or "\r" in value
        or not SAFE_TOKEN_RE.fullmatch(value)
    ):
        raise ValueError(f"Invalid {name} token: {value!r}")
    return value


def detect_os() -> str:
    if sys.platform == "win32":
        return "windows"
    if sys.platform == "darwin":
        return "macos"
    return "linux"


def detect_arch() -> str:
    m = platform.machine().lower()
    if m in ("amd64", "x86_64", "x64"):
        return "x64"
    if m in ("arm64", "aarch64"):
        return "arm64"
    return re.sub(r"[^a-z0-9]+", "_", m).strip("_") or "unknown"


def is_executable_entry(rel_posix: str) -> bool:
    name = PurePosixPath(rel_posix).name.lower()
    if rel_posix.startswith("bin/") or rel_posix == "mcp/replayfold-mcp":
        return True
    if name.endswith((".so", ".dylib", ".sh", ".py")) or ".so." in name:
        return True
    return False


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            chunk = f.read(1024 * 1024)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def _is_link_or_junction(path: Path) -> bool:
    if path.is_symlink():
        return True
    is_junc = getattr(path, "is_junction", None)
    if callable(is_junc) and is_junc():
        return True
    try:
        st = os.lstat(path)
        reparse = getattr(stat, "FILE_ATTRIBUTE_REPARSE_POINT", 0)
        attrs = getattr(st, "st_file_attributes", 0)
        if reparse and (attrs & reparse):
            return True
    except OSError:
        pass
    return False


def copy_tree_clean(src: Path, dst: Path) -> None:
    if _is_link_or_junction(src) or not src.is_dir():
        raise FileNotFoundError(f"Required real directory missing: {src}")
    skip_names = {"__pycache__", ".DS_Store", "Thumbs.db", "build", "dist"}
    for item in sorted(src.rglob("*"), key=lambda p: p.relative_to(src).as_posix()):
        rel = item.relative_to(src)
        if any(part in skip_names or part.endswith(".egg-info") for part in rel.parts) or item.suffix in (".pyc", ".pyo"):
            continue
        if _is_link_or_junction(item):
            raise ValueError(f"Refusing to package symlink/junction: {item}")
        target = dst / rel
        if item.is_dir():
            target.mkdir(parents=True, exist_ok=True)
        elif item.is_file():
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(item, target)
        else:
            raise ValueError(f"Refusing to package non-regular entry: {item}")


def copy_file_clean(src: Path, dst: Path) -> None:
    if _is_link_or_junction(src) or not src.is_file():
        raise FileNotFoundError(f"Required regular file missing: {src}")
    dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(src, dst)


def stage_package(prefix: Path, source_root: Path, pkg_root: Path, os_name: str) -> None:
    prefix = prefix.resolve()
    if not prefix.is_dir():
        raise FileNotFoundError(f"Install prefix not found: {prefix}")

    # 1. Copy installed bin/, include/replayfold/, and lib* directories verbatim
    #    so ReplayFoldTargets.cmake relative _IMPORT_PREFIX paths remain valid.
    copy_tree_clean(prefix / "bin", pkg_root / "bin")
    copy_tree_clean(prefix / "include" / "replayfold", pkg_root / "include" / "replayfold")

    lib_dirs = [p for p in sorted(prefix.iterdir()) if p.is_dir() and p.name in ("lib", "lib64")]
    if not lib_dirs:
        raise FileNotFoundError(f"No lib/ directory found under install prefix: {prefix}")
    for ld in lib_dirs:
        copy_tree_clean(ld, pkg_root / ld.name)

    # On POSIX, CMake installs libreplayfold_c.{so,dylib} under lib*/.
    # Mirror the shared library into bin/ as well (without removing it from lib*/)
    # so both the documented bin/ layout and ReplayFoldTargets.cmake stay intact.
    if os_name != "windows":
        for ld in lib_dirs:
            for item in sorted((pkg_root / ld.name).rglob("*")):
                if not item.is_file():
                    continue
                if item.name.startswith("libreplayfold_c.") and (
                    item.name.endswith(".so")
                    or ".so." in item.name
                    or item.name.endswith(".dylib")
                ):
                    dst = pkg_root / "bin" / item.name
                    if not dst.exists():
                        shutil.copy2(item, dst)

    # 2. Studio UI + local bridge + relocatable sample generator support
    studio_dst = pkg_root / "studio"
    for fname in (
        "index.html",
        "tokens.css",
        "motion.css",
        "studio.css",
        "dom.js",
        "icons.js",
        "camera.js",
        "dock.js",
        "studio_core.js",
        "studio.js",
        "brand-mark.svg",
        "hero-causal-folds.svg",
    ):
        copy_file_clean(source_root / "workbench" / fname, studio_dst / fname)
    copy_file_clean(source_root / "tools" / "studio_server.py", studio_dst / "studio_server.py")
    copy_file_clean(
        source_root / "tools" / "generate_studio_samples.py",
        studio_dst / "generate_studio_samples.py",
    )
    copy_file_clean(
        source_root / "tests" / "test_cpg_oracle.py",
        studio_dst / "support" / "test_cpg_oracle.py",
    )
    copy_file_clean(
        source_root / "examples" / "bounded_queue_case" / "bounded_queue_spec.json",
        studio_dst / "support" / "bounded_queue_spec.json",
    )
    copy_file_clean(
        source_root / "examples" / "legacy_integration" / "legacy_spec.json",
        studio_dst / "support" / "legacy_spec.json",
    )
    copy_file_clean(
        source_root / "examples" / "distributed_exchange" / "risk_spec.json",
        studio_dst / "support" / "risk_spec.json",
    )

    # 3. Legacy integration example, zero-dependency MCP server & plugin SDK/official plugins
    copy_tree_clean(
        source_root / "examples" / "legacy_integration",
        pkg_root / "examples" / "legacy_integration",
    )
    copy_tree_clean(source_root / "mcp", pkg_root / "mcp")
    copy_tree_clean(source_root / "plugins" / "sdk", pkg_root / "plugins" / "sdk")
    copy_tree_clean(source_root / "plugins" / "official", pkg_root / "plugins" / "official")
    installed_pd = prefix / "plugins" / "official" / "protocol-decoder"
    pd_lib_name = (
        "protocol_decoder.dll"
        if os_name == "windows"
        else ("libprotocol_decoder.dylib" if os_name == "macos" else "libprotocol_decoder.so")
    )
    if not (installed_pd / pd_lib_name).is_file():
        raise RuntimeError(
            f"Built native plugin binary missing in install prefix: {installed_pd / pd_lib_name}"
        )
    copy_tree_clean(installed_pd, pkg_root / "plugins" / "official" / "protocol-decoder")

    # 4. Top-level release docs, MCP guide, plugin SDK guide & license
    copy_file_clean(source_root / "docs" / "MCP_GUIDE.md", pkg_root / "docs" / "MCP_GUIDE.md")
    copy_file_clean(source_root / "docs" / "PLUGIN_SDK.md", pkg_root / "docs" / "PLUGIN_SDK.md")
    for doc in ("README.md", "CHANGELOG.md", "LICENSE", "SECURITY.md"):
        copy_file_clean(source_root / doc, pkg_root / doc)


def write_deterministic_zip(pkg_root: Path, archive_path: Path) -> None:
    files = sorted(
        (p for p in pkg_root.rglob("*") if p.is_file()),
        key=lambda p: p.relative_to(pkg_root).as_posix(),
    )
    top_name = pkg_root.name
    with zipfile.ZipFile(archive_path, mode="w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as zf:
        for fpath in files:
            rel = fpath.relative_to(pkg_root).as_posix()
            arcname = f"{top_name}/{rel}"
            zi = zipfile.ZipInfo(arcname, date_time=FIXED_ZIP_DATE)
            zi.create_system = 3  # Unix permissions metadata
            zi.compress_type = zipfile.ZIP_DEFLATED
            mode = 0o755 if is_executable_entry(rel) else 0o644
            zi.external_attr = (stat.S_IFREG | mode) << 16
            zf.writestr(zi, fpath.read_bytes())


def write_deterministic_targz(pkg_root: Path, archive_path: Path) -> None:
    files = sorted(
        (p for p in pkg_root.rglob("*") if p.is_file()),
        key=lambda p: p.relative_to(pkg_root).as_posix(),
    )
    top_name = pkg_root.name
    with archive_path.open("wb") as raw_f:
        with gzip.GzipFile(filename="", mode="wb", fileobj=raw_f, mtime=0, compresslevel=9) as gz_f:
            with tarfile.open(fileobj=gz_f, mode="w", format=tarfile.USTAR_FORMAT) as tf:
                for fpath in files:
                    rel = fpath.relative_to(pkg_root).as_posix()
                    arcname = f"{top_name}/{rel}"
                    data = fpath.read_bytes()
                    ti = tarfile.TarInfo(name=arcname)
                    ti.size = len(data)
                    ti.mtime = FIXED_MTIME
                    ti.uid = 0
                    ti.gid = 0
                    ti.uname = ""
                    ti.gname = ""
                    ti.mode = 0o755 if is_executable_entry(rel) else 0o644
                    ti.type = tarfile.REGTYPE
                    tf.addfile(ti, io.BytesIO(data))


def _check_safe_member_path(name: str, dest_root: Path) -> Path:
    if not name or "\x00" in name or "\\" in name or ":" in name:
        raise ValueError(f"Unsafe archive member name: {name!r}")
    pp = PurePosixPath(name)
    if pp.is_absolute() or ".." in pp.parts:
        raise ValueError(f"Archive path traversal rejected: {name!r}")
    target = (dest_root / Path(*pp.parts)).resolve()
    target.relative_to(dest_root.resolve())  # raises ValueError if escaped
    return target


def safe_extract(archive_path: Path, dest_dir: Path) -> None:
    dest_root = dest_dir.resolve()
    if archive_path.name.endswith(".zip"):
        with zipfile.ZipFile(archive_path, "r") as zf:
            for info in zf.infolist():
                file_type = stat.S_IFMT(info.external_attr >> 16)
                if file_type not in (0, stat.S_IFREG, stat.S_IFDIR):
                    raise ValueError(f"Refusing non-regular zip entry: {info.filename!r}")
                if info.create_system == 0 and (info.external_attr & 0x0400) != 0:
                    raise ValueError(f"Refusing reparse-point zip entry: {info.filename!r}")
                target = _check_safe_member_path(info.filename, dest_root)
                if info.is_dir():
                    target.mkdir(parents=True, exist_ok=True)
                else:
                    target.parent.mkdir(parents=True, exist_ok=True)
                    with zf.open(info, "r") as src, target.open("wb") as dst:
                        shutil.copyfileobj(src, dst)
    elif archive_path.name.endswith(".tar.gz"):
        with tarfile.open(archive_path, "r:gz") as tf:
            for member in tf.getmembers():
                if not (member.isreg() or member.isdir()):
                    raise ValueError(f"Refusing non-regular tar entry: {member.name!r}")
                target = _check_safe_member_path(member.name, dest_root)
                if member.isdir():
                    target.mkdir(parents=True, exist_ok=True)
                else:
                    target.parent.mkdir(parents=True, exist_ok=True)
                    src = tf.extractfile(member)
                    if src is None:
                        raise ValueError(f"Failed to read tar member: {member.name!r}")
                    with src, target.open("wb") as dst:
                        shutil.copyfileobj(src, dst)
                    if member.mode & 0o111:
                        os.chmod(target, 0o755)
    else:
        raise ValueError(f"Unsupported archive format: {archive_path.name}")


def verify_sha256sums(sums_path: Path, archive_path: Path) -> None:
    lines = [ln.strip() for ln in sums_path.read_text(encoding="utf-8").splitlines() if ln.strip()]
    seen_names: set[str] = set()
    expected = None
    for ln in lines:
        m = SHA256_LINE_RE.match(ln)
        if m is None:
            raise ValueError(f"Malformed SHA256SUMS line: {ln!r}")
        digest, fname = m.groups()
        if (
            "/" in fname
            or "\\" in fname
            or ":" in fname
            or "\x00" in fname
            or ".." in fname
        ):
            raise ValueError(f"Unsafe or malformed SHA256SUMS entry: {ln!r}")
        if fname in seen_names:
            raise ValueError(f"Duplicate SHA256SUMS entry: {fname!r}")
        seen_names.add(fname)
        if fname == archive_path.name:
            expected = digest
    if expected is None:
        raise ValueError(f"{archive_path.name} missing from {sums_path}")
    actual = sha256_file(archive_path)
    if actual != expected:
        raise ValueError(f"SHA-256 mismatch for {archive_path.name}: expected {expected}, got {actual}")


def run_checked(
    cmd: list[str], cwd: Path | None = None, timeout: float = 120.0
) -> subprocess.CompletedProcess[str]:
    cp = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, encoding="utf-8", timeout=timeout)
    if cp.returncode != 0:
        raise RuntimeError(
            f"Command failed ({cp.returncode}): {cmd}\nSTDOUT:\n{cp.stdout}\nSTDERR:\n{cp.stderr}"
        )
    return cp


def verify_package(archive_path: Path, sums_path: Path, version: str, os_name: str) -> None:
    verify_sha256sums(sums_path, archive_path)
    base_version = version.split("-", 1)[0]

    with tempfile.TemporaryDirectory(prefix="rf_pkg_verify_") as td:
        extract_dir = Path(td) / "extracted"
        extract_dir.mkdir()
        safe_extract(archive_path, extract_dir)

        top_dirs = [p for p in extract_dir.iterdir() if p.is_dir()]
        if len(top_dirs) != 1:
            raise RuntimeError(f"Expected 1 top-level directory in archive, found {top_dirs}")
        pkg = top_dirs[0]

        exe_name = "replayfold.exe" if os_name == "windows" else "replayfold"
        cli = pkg / "bin" / exe_name
        required = [
            cli,
            pkg / "include" / "replayfold" / "replayfold_c.h",
            pkg / "include" / "replayfold" / "replayfold.hpp",
            pkg / "include" / "replayfold" / "legacy_shims.h",
            pkg / "studio" / "index.html",
            pkg / "studio" / "tokens.css",
            pkg / "studio" / "motion.css",
            pkg / "studio" / "studio.css",
            pkg / "studio" / "dom.js",
            pkg / "studio" / "icons.js",
            pkg / "studio" / "camera.js",
            pkg / "studio" / "dock.js",
            pkg / "studio" / "studio_core.js",
            pkg / "studio" / "studio.js",
            pkg / "studio" / "brand-mark.svg",
            pkg / "studio" / "hero-causal-folds.svg",
            pkg / "studio" / "studio_server.py",
            pkg / "studio" / "generate_studio_samples.py",
            pkg / "studio" / "support" / "test_cpg_oracle.py",
            pkg / "studio" / "support" / "risk_spec.json",
            pkg / "examples" / "legacy_integration" / "legacy_store.c",
            pkg / "mcp" / "replayfold_mcp.py",
            pkg / "mcp" / "replayfold-mcp",
            pkg / "mcp" / "pyproject.toml",
            pkg / "plugins" / "sdk" / "rf_plugin_v1.h",
            pkg / "plugins" / "sdk" / "rf_plugin.map",
            pkg / "plugins" / "sdk" / "rf_plugin.exp",
            pkg / "plugins" / "official" / "cppcheck" / "plugin.json",
            pkg / "plugins" / "official" / "valgrind" / "plugin.json",
            pkg / "plugins" / "official" / "system-telemetry" / "plugin.json",
            pkg / "plugins" / "official" / "filesystem-trace" / "plugin.json",
            pkg / "plugins" / "official" / "protocol-decoder" / "plugin.json",
            pkg
            / "plugins"
            / "official"
            / "protocol-decoder"
            / (
                "protocol_decoder.dll"
                if os_name == "windows"
                else ("libprotocol_decoder.dylib" if os_name == "macos" else "libprotocol_decoder.so")
            ),
            pkg / "docs" / "MCP_GUIDE.md",
            pkg / "docs" / "PLUGIN_SDK.md",
            pkg / "README.md",
            pkg / "CHANGELOG.md",
            pkg / "LICENSE",
            pkg / "SECURITY.md",
        ]
        for req in required:
            if not req.is_file():
                raise RuntimeError(f"Missing required packaged file: {req}")

        cfg_matches = list(pkg.glob("lib*/**/cmake/ReplayFold/ReplayFoldConfig.cmake"))
        if not cfg_matches:
            raise RuntimeError(f"ReplayFoldConfig.cmake missing under {pkg}/lib*/**/cmake/ReplayFold/")

        # 1. Exact version check & official plugin discovery check
        ver_cp = run_checked([str(cli), "--version"])
        plug_cp = run_checked(
            [str(cli), "plugin", "list", "--plugin-dir", str(pkg / "plugins" / "official"), "--json"]
        )
        plug_data = json.loads(plug_cp.stdout)
        if plug_data.get("errors"):
            raise RuntimeError(f"Packaged official plugins reported discovery errors: {plug_data['errors']}")
        got_ids = {p.get("id") for p in plug_data.get("plugins", [])}
        expected_ids = {
            "io.replayfold.cppcheck",
            "io.replayfold.valgrind",
            "io.replayfold.system-telemetry",
            "io.replayfold.filesystem",
            "io.replayfold.protocol-decoder",
        }
        if got_ids != expected_ids:
            raise RuntimeError(f"Packaged plugin set mismatch: got {got_ids}, expected {expected_ids}")
        if not all(p.get("enabled") is True for p in plug_data.get("plugins", [])):
            raise RuntimeError(f"Packaged plugins must all be enabled: {plug_data.get('plugins')}")
        if ver_cp.stdout.strip() != f"replayfold {base_version}":
            raise RuntimeError(f"Unexpected --version output: {ver_cp.stdout!r}")

        # 2. End-to-end trace/bundle verification using packaged studio/ generator
        sample_dir = Path(td) / "samples"
        run_checked(
            [
                sys.executable,
                str(pkg / "studio" / "generate_studio_samples.py"),
                "--cli",
                str(cli),
                "--out-dir",
                str(sample_dir),
                "--large-events",
                "0",
            ]
        )
        run_checked([str(cli), "verify-cpg", str(sample_dir / "bounded_queue_pass.rftb"), "--check-dag"])
        run_checked(
            [str(cli), "bundle-verify", str(sample_dir / "bounded_queue_pass.rfbundle"), "--require-causal-order"]
        )
        run_checked(
            [str(cli), "bundle-verify", str(sample_dir / "bounded_queue_fail.rfbundle"), "--require-causal-order"]
        )

        # Confirm packaged studio_server.py and mcp server import cleanly
        run_checked(
            [
                sys.executable,
                "-c",
                (
                    f"import sys; sys.path.insert(0, {str(pkg / 'studio')!r}); "
                    "import studio_server; "
                    "assert (studio_server.STUDIO_DIR / 'index.html').is_file(); "
                    "assert str(studio_server.STUDIO_DIR.resolve()) == "
                    f"{str((pkg / 'studio').resolve())!r}; "
                    f"sys.path.insert(0, {str(pkg / 'mcp')!r}); "
                    "import replayfold_mcp.server as ms; "
                    "assert len(ms.McpDispatcher.__name__) > 0"
                ),
            ]
        )

        # 3. External out-of-tree pure C99 CMake consumer against extracted prefix
        cons_src = Path(td) / "consumer_src"
        cons_bld = Path(td) / "consumer_bld"
        cons_src.mkdir()
        (cons_src / "CMakeLists.txt").write_text(C99_CONSUMER_CMAKE, encoding="utf-8", newline="\n")
        (cons_src / "smoke.c").write_text(C99_CONSUMER_SRC, encoding="utf-8", newline="\n")

        cfg_cmd = [
            "cmake",
            "-S",
            str(cons_src),
            "-B",
            str(cons_bld),
            "-G",
            "Ninja",
            "-DCMAKE_BUILD_TYPE=Release",
            f"-DCMAKE_PREFIX_PATH={pkg}",
        ]
        if os_name == "windows" and shutil.which("cl"):
            cfg_cmd.extend(
                [
                    "-DCMAKE_C_COMPILER=cl",
                    "-DCMAKE_POLICY_DEFAULT_CMP0141=NEW",
                    "-DCMAKE_MSVC_DEBUG_INFORMATION_FORMAT=Embedded",
                ]
            )
        run_checked(cfg_cmd)
        run_checked(["cmake", "--build", str(cons_bld)])
        run_checked(["ctest", "--test-dir", str(cons_bld), "--output-on-failure"])

    print(f"VERIFIED OK: {archive_path.name}")


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Package and verify ReplayFold release archives")
    ap.add_argument("--prefix", required=True, help="Path to cmake --install staging prefix")
    ap.add_argument("--version", default="0.1.0", help="Release version without leading v")
    ap.add_argument("--os", dest="os_name", default=detect_os(), help="Target OS label")
    ap.add_argument("--arch", default=detect_arch(), help="Target arch label")
    ap.add_argument("--out-dir", default=str(REPO_ROOT / "dist"), help="Output directory (gitignored)")
    ap.add_argument("--verify-package", action="store_true", help="Verify SHA-256, extract, and smoke-test")
    args = ap.parse_args(argv)

    version = validate_token("version", args.version)
    os_name = validate_token("os", args.os_name.lower())
    arch = validate_token("arch", args.arch.lower())
    out_dir = Path(args.out_dir).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)

    stem = f"replayfold-{version}-{os_name}-{arch}"
    ext = ".zip" if os_name == "windows" else ".tar.gz"
    archive_path = out_dir / f"{stem}{ext}"
    sums_path = out_dir / "SHA256SUMS.txt"

    with tempfile.TemporaryDirectory(prefix="rf_stage_") as td:
        pkg_root = Path(td) / stem
        stage_package(Path(args.prefix), REPO_ROOT, pkg_root, os_name)
        if ext == ".zip":
            write_deterministic_zip(pkg_root, archive_path)
        else:
            write_deterministic_targz(pkg_root, archive_path)

    digest = sha256_file(archive_path)
    sums_path.write_text(f"{digest}  {archive_path.name}\n", encoding="utf-8", newline="\n")
    print(f"PACKAGED: {archive_path} ({archive_path.stat().st_size} bytes)")
    print(f"SHA256:   {digest}")

    if args.verify_package:
        verify_package(archive_path, sums_path, version, os_name)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
