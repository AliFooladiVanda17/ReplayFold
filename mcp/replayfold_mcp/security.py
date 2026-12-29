"""Security defenses and bounded subprocess execution for ReplayFold MCP.

Enforces explicit allowlisted workspace roots, strict relative path validation
(blocking traversal, percent-encoding tricks, control chars, UNC/device paths,
Windows reserved names, symlinks, NTFS reparse points/junctions, and non-regular
files), and bounded argv-only subprocess execution (`shell=False`).
"""

from __future__ import annotations

from dataclasses import dataclass
import json
import os
from pathlib import Path
import re
import stat
import subprocess
import threading
import time
from urllib.parse import unquote

MAX_PATH_LENGTH = 512
MAX_STDOUT_BYTES = 4 * 1024 * 1024
MAX_STDERR_BYTES = 64 * 1024
MAX_ARTIFACTS_LIST = 256
MAX_WALK_ENTRIES = 10000
MAX_TEXT_PREVIEW_BYTES = 64 * 1024
DEFAULT_CLI_TIMEOUT_SEC = 30.0
LOOPBACK_HOST = "127.0.0.1"

ALLOWED_ARTIFACT_EXTENSIONS = frozenset(
    {".rftb", ".rftf", ".cpg", ".rfbundle", ".jsonl", ".json", ".rfspec"}
)
TRACE_EXTENSIONS = frozenset({".rftb", ".rftf", ".cpg"})
RFTB_ONLY_EXTENSIONS = frozenset({".rftb"})
JSONL_EXTENSIONS = frozenset({".jsonl"})
BUNDLE_EXTENSIONS = frozenset({".rfbundle"})
SPEC_EXTENSIONS = frozenset({".json", ".rfspec"})
WRITE_FORMAL_EXTENSIONS = frozenset({".smt2"})

_WIN_RESERVED_NAMES = frozenset(
    {
        "CON",
        "PRN",
        "AUX",
        "NUL",
        "CONIN$",
        "CONOUT$",
        "CLOCK$",
        *(f"COM{i}" for i in range(0, 10)),
        *(f"LPT{i}" for i in range(0, 10)),
    }
)
_HEX64_RE = re.compile(r"^[0-9a-fA-F]{64}\Z")


class McpError(Exception):
    """Structured JSON-RPC 2.0 error."""

    def __init__(self, code: int, message: str, data: dict[str, object] | None = None):
        super().__init__(message)
        self.code = code
        self.message = message
        self.data = data


# Standard JSON-RPC 2.0 + server-defined error codes
ERR_PARSE = -32700
ERR_INVALID_REQUEST = -32600
ERR_METHOD_NOT_FOUND = -32601
ERR_INVALID_PARAMS = -32602
ERR_INTERNAL = -32603
ERR_BUSY = -32000
ERR_PERMISSION_DENIED = -32001
ERR_NOT_FOUND = -32002
ERR_TIMEOUT = -32003
ERR_TOO_LARGE = -32004


@dataclass(frozen=True)
class AllowlistedRoot:
    index: int
    name: str
    real_path: Path


@dataclass(frozen=True)
class ServerPolicy:
    roots: tuple[AllowlistedRoot, ...]
    cli_bin: Path
    allow_exec: bool = False
    allow_write: bool = False
    timeout_sec: float = DEFAULT_CLI_TIMEOUT_SEC
    max_stdout_bytes: int = MAX_STDOUT_BYTES
    plugin_dirs: tuple[Path, ...] = ()


def is_link_or_reparse(st: os.stat_result) -> bool:
    """Return True for POSIX symlinks or Windows reparse points/junctions."""
    if stat.S_ISLNK(st.st_mode):
        return True
    reparse_flag = getattr(stat, "FILE_ATTRIBUTE_REPARSE_POINT", 0)
    file_attrs = getattr(st, "st_file_attributes", 0)
    return bool(reparse_flag and (file_attrs & reparse_flag))


def validate_bind_host(host: str) -> str:
    """Permit strictly literal IPv4 loopback `127.0.0.1`."""
    if host != LOOPBACK_HOST:
        raise McpError(
            ERR_INVALID_PARAMS,
            "replayfold-mcp HTTP transport binds strictly to 127.0.0.1",
        )
    return host


def validate_hex64(value: str, field_name: str) -> str:
    if not isinstance(value, str) or not _HEX64_RE.fullmatch(value):
        raise McpError(ERR_INVALID_PARAMS, f"{field_name} must be exactly 64 hex characters")
    return value.lower()


def validate_roots(raw_roots: list[str]) -> tuple[AllowlistedRoot, ...]:
    """Validate and canonicalize explicit --root allowlist directories."""
    if not raw_roots:
        raise McpError(
            ERR_INVALID_PARAMS,
            "at least one --root <dir> allowlist directory is required",
        )
    resolved: list[AllowlistedRoot] = []
    seen_real: set[Path] = set()
    for raw in raw_roots:
        if not raw or "\x00" in raw or any(ord(ch) < 0x20 or ord(ch) == 0x7F for ch in raw):
            raise McpError(ERR_INVALID_PARAMS, "invalid control character in --root path")
        if os.name == "nt" and (
            raw.startswith("\\\\?\\")
            or raw.startswith("\\\\.\\")
            or raw.startswith("//?/")
            or raw.startswith("//./")
            or raw.startswith("\\\\")
            or raw.startswith("//")
        ):
            raise McpError(ERR_INVALID_PARAMS, "Windows device or UNC paths are rejected for --root")
        p = Path(raw)
        try:
            st = os.lstat(p)
        except OSError as exc:
            raise McpError(ERR_INVALID_PARAMS, f"--root directory does not exist: {raw}") from exc
        if is_link_or_reparse(st):
            raise McpError(ERR_INVALID_PARAMS, "--root must not be a symlink or reparse point")
        if not stat.S_ISDIR(st.st_mode):
            raise McpError(ERR_INVALID_PARAMS, "--root path must be a directory")
        real = Path(os.path.realpath(p))
        if real in seen_real:
            continue
        seen_real.add(real)
        base_name = real.name or f"root{len(resolved)}"
        resolved.append(AllowlistedRoot(index=len(resolved), name=base_name, real_path=real))
    if not resolved:
        raise McpError(ERR_INVALID_PARAMS, "no valid --root directories supplied")
    return tuple(resolved)


def _check_segment_safe(part: str) -> None:
    if part in ("", ".", ".."):
        raise McpError(ERR_INVALID_PARAMS, "relative path traversal rejected")
    if part.endswith(" ") or part.endswith("."):
        raise McpError(ERR_INVALID_PARAMS, "trailing dot or space in path segment rejected")
    stem = part.split(".", 1)[0].rstrip(" ").upper()
    if stem in _WIN_RESERVED_NAMES:
        raise McpError(ERR_INVALID_PARAMS, "reserved device name in path segment rejected")


def _validate_rel_parts(rel_raw: str) -> list[str]:
    if not isinstance(rel_raw, str) or not rel_raw or len(rel_raw) > MAX_PATH_LENGTH:
        raise McpError(ERR_INVALID_PARAMS, "artifact path missing or exceeds length limit")
    # Reject raw '%' (also catches double-encoding after single URI unquote) and
    # all ASCII control characters including NUL and DEL.
    decoded_once = unquote(rel_raw)
    if (
        "%" in rel_raw
        or "%" in decoded_once
        or any(ord(ch) < 0x20 or ord(ch) == 0x7F for ch in rel_raw)
        or any(ord(ch) < 0x20 or ord(ch) == 0x7F for ch in decoded_once)
    ):
        raise McpError(ERR_INVALID_PARAMS, "disallowed characters in artifact path")
    # Reject backslashes (UNC \\server\share, \\?\, \\.\), colons (drive/ADS),
    # absolute paths, and tilde expansion.
    if (
        "\\" in rel_raw
        or ":" in rel_raw
        or rel_raw.startswith("/")
        or rel_raw.startswith("~")
    ):
        raise McpError(ERR_INVALID_PARAMS, "path must be relative within an allowlisted root")
    parts = rel_raw.split("/")
    for part in parts:
        _check_segment_safe(part)
    return parts


def select_root(policy: ServerPolicy, root_index: int | None) -> AllowlistedRoot:
    if root_index is None:
        return policy.roots[0]
    if not isinstance(root_index, int) or isinstance(root_index, bool):
        raise McpError(ERR_INVALID_PARAMS, "root_index must be an integer")
    if root_index < 0 or root_index >= len(policy.roots):
        raise McpError(
            ERR_INVALID_PARAMS,
            f"root_index {root_index} out of range [0, {len(policy.roots) - 1}]",
        )
    return policy.roots[root_index]


def _walk_existing_dir(root_real: Path, dir_parts: list[str]) -> Path:
    cur = root_real
    for part in dir_parts:
        cur = cur / part
        try:
            st = os.lstat(cur)
        except OSError as exc:
            raise McpError(ERR_NOT_FOUND, "directory not found in allowlisted root") from exc
        if is_link_or_reparse(st):
            raise McpError(ERR_PERMISSION_DENIED, "symlinks and reparse points are rejected")
        if not stat.S_ISDIR(st.st_mode):
            raise McpError(ERR_INVALID_PARAMS, "parent path component is not a directory")
        cur_real = Path(os.path.realpath(cur))
        if not cur_real.is_relative_to(root_real):
            raise McpError(ERR_PERMISSION_DENIED, "resolved directory escapes allowlisted root")
    return cur


def resolve_safe_read_path(
    policy: ServerPolicy,
    rel_raw: str,
    allowed_exts: frozenset[str],
    root_index: int | None = None,
) -> tuple[AllowlistedRoot, Path]:
    """Validate and resolve a readable regular file strictly inside an allowlisted root."""
    parts = _validate_rel_parts(rel_raw)
    if root_index is not None:
        candidates = [select_root(policy, root_index)]
    elif len(policy.roots) == 1:
        candidates = [policy.roots[0]]
    else:
        # When multiple roots exist and root_index is omitted, resolve only if unambiguous.
        matches: list[tuple[AllowlistedRoot, Path]] = []
        last_err: McpError | None = None
        for root in policy.roots:
            try:
                resolved = _resolve_in_single_root(root.real_path, parts, allowed_exts)
                matches.append((root, resolved))
            except McpError as exc:
                if exc.code == ERR_NOT_FOUND:
                    last_err = exc
                    continue
                raise
        if len(matches) == 1:
            return matches[0]
        if len(matches) > 1:
            raise McpError(
                ERR_INVALID_PARAMS,
                "ambiguous path across multiple --root directories; specify root_index",
            )
        raise last_err or McpError(ERR_NOT_FOUND, "artifact not found")

    root = candidates[0]
    return root, _resolve_in_single_root(root.real_path, parts, allowed_exts)


def _resolve_in_single_root(root_real: Path, parts: list[str], allowed_exts: frozenset[str]) -> Path:
    parent = _walk_existing_dir(root_real, parts[:-1])
    cur = parent / parts[-1]
    try:
        st = os.lstat(cur)
    except OSError as exc:
        raise McpError(ERR_NOT_FOUND, "artifact not found") from exc
    if is_link_or_reparse(st):
        raise McpError(ERR_PERMISSION_DENIED, "symlinks and reparse points are rejected")
    resolved = Path(os.path.realpath(cur))
    if not resolved.is_relative_to(root_real):
        raise McpError(ERR_PERMISSION_DENIED, "resolved path escapes allowlisted root")
    try:
        st_final = os.lstat(resolved)
    except OSError as exc:
        raise McpError(ERR_NOT_FOUND, "artifact not found") from exc
    if is_link_or_reparse(st_final):
        raise McpError(ERR_PERMISSION_DENIED, "symlinks and reparse points are rejected")
    if not stat.S_ISREG(st_final.st_mode):
        raise McpError(ERR_INVALID_PARAMS, "artifact must be a regular file")
    if resolved.suffix.lower() not in allowed_exts:
        raise McpError(ERR_INVALID_PARAMS, f"disallowed file extension: {resolved.suffix or '(none)'}")
    return resolved


def resolve_safe_plugin_input_path(
    policy: ServerPolicy,
    rel_raw: str,
    *,
    allowed_exts: frozenset[str] | None,
    allow_dir: bool = False,
    root_index: int | None = None,
) -> tuple[AllowlistedRoot, Path]:
    """Resolve a plugin file or directory argument strictly inside an allowlisted root."""
    parts = _validate_rel_parts(rel_raw)
    if root_index is not None:
        candidates = [select_root(policy, root_index)]
    elif len(policy.roots) == 1:
        candidates = [policy.roots[0]]
    else:
        matches: list[tuple[AllowlistedRoot, Path]] = []
        last_err: McpError | None = None
        for root in policy.roots:
            try:
                resolved = _resolve_plugin_in_single_root(
                    root.real_path, parts, allowed_exts=allowed_exts, allow_dir=allow_dir
                )
                matches.append((root, resolved))
            except McpError as exc:
                if exc.code == ERR_NOT_FOUND:
                    last_err = exc
                    continue
                raise
        if len(matches) == 1:
            return matches[0]
        if len(matches) > 1:
            raise McpError(
                ERR_INVALID_PARAMS,
                "ambiguous path across multiple --root directories; specify root_index",
            )
        raise last_err or McpError(ERR_NOT_FOUND, "plugin input path not found")

    root = candidates[0]
    return root, _resolve_plugin_in_single_root(
        root.real_path, parts, allowed_exts=allowed_exts, allow_dir=allow_dir
    )


def _resolve_plugin_in_single_root(
    root_real: Path,
    parts: list[str],
    *,
    allowed_exts: frozenset[str] | None,
    allow_dir: bool,
) -> Path:
    parent = _walk_existing_dir(root_real, parts[:-1])
    cur = parent / parts[-1]
    try:
        st = os.lstat(cur)
    except OSError as exc:
        raise McpError(ERR_NOT_FOUND, "plugin input path not found") from exc
    if is_link_or_reparse(st):
        raise McpError(ERR_PERMISSION_DENIED, "symlinks and reparse points are rejected")
    resolved = Path(os.path.realpath(cur))
    if not resolved.is_relative_to(root_real):
        raise McpError(ERR_PERMISSION_DENIED, "resolved path escapes allowlisted root")
    try:
        st_final = os.lstat(resolved)
    except OSError as exc:
        raise McpError(ERR_NOT_FOUND, "plugin input path not found") from exc
    if is_link_or_reparse(st_final):
        raise McpError(ERR_PERMISSION_DENIED, "symlinks and reparse points are rejected")
    if stat.S_ISDIR(st_final.st_mode):
        if not allow_dir:
            raise McpError(ERR_INVALID_PARAMS, "expected a regular file, got a directory")
        return resolved
    if not stat.S_ISREG(st_final.st_mode):
        raise McpError(ERR_INVALID_PARAMS, "plugin input path must be a regular file or directory")
    if allowed_exts is not None and resolved.suffix.lower() not in allowed_exts:
        raise McpError(ERR_INVALID_PARAMS, f"disallowed file extension: {resolved.suffix or '(none)'}")
    return resolved


def resolve_safe_write_path(
    policy: ServerPolicy,
    rel_raw: str,
    allowed_exts: frozenset[str] | None,
    *,
    root_index: int | None = None,
    expect_dir: bool = False,
    force: bool = False,
) -> tuple[AllowlistedRoot, Path]:
    """Validate a writable target file or directory strictly inside an allowlisted root."""
    if not policy.allow_write:
        raise McpError(
            ERR_PERMISSION_DENIED,
            "write operation disabled; start replayfold-mcp with --allow-write",
        )
    parts = _validate_rel_parts(rel_raw)
    if root_index is None and len(policy.roots) > 1:
        raise McpError(
            ERR_INVALID_PARAMS,
            "root_index is required for write operations when multiple --root directories are configured",
        )
    root = select_root(policy, root_index)
    parent = _walk_existing_dir(root.real_path, parts[:-1])
    target = parent / parts[-1]
    real_parent = Path(os.path.realpath(parent))
    if not real_parent.is_relative_to(root.real_path):
        raise McpError(ERR_PERMISSION_DENIED, "resolved output parent escapes allowlisted root")
    candidate_real = real_parent / parts[-1]
    if not candidate_real.is_relative_to(root.real_path):
        raise McpError(ERR_PERMISSION_DENIED, "resolved output path escapes allowlisted root")

    if expect_dir:
        try:
            st = os.lstat(target)
        except FileNotFoundError:
            return root, candidate_real
        except OSError as exc:
            raise McpError(ERR_INVALID_PARAMS, "unable to inspect output directory") from exc
        if is_link_or_reparse(st):
            raise McpError(ERR_PERMISSION_DENIED, "output symlink/reparse point rejected")
        if not stat.S_ISDIR(st.st_mode):
            raise McpError(ERR_INVALID_PARAMS, "output path exists and is not a directory")
        if not force:
            raise McpError(ERR_INVALID_PARAMS, "output directory already exists; pass force=true")
        return root, candidate_real

    if allowed_exts is not None and candidate_real.suffix.lower() not in allowed_exts:
        raise McpError(
            ERR_INVALID_PARAMS,
            f"disallowed output extension: {candidate_real.suffix or '(none)'}",
        )
    try:
        st = os.lstat(target)
    except FileNotFoundError:
        return root, candidate_real
    except OSError as exc:
        raise McpError(ERR_INVALID_PARAMS, "unable to inspect output path") from exc
    if is_link_or_reparse(st):
        raise McpError(ERR_PERMISSION_DENIED, "output symlink/reparse point rejected")
    if not stat.S_ISREG(st.st_mode):
        raise McpError(ERR_INVALID_PARAMS, "output target exists and is not a regular file")
    if not force:
        raise McpError(ERR_INVALID_PARAMS, "output file already exists; pass force=true")
    return root, candidate_real


def make_artifact_uri(policy: ServerPolicy, root: AllowlistedRoot, rel_posix: str) -> str:
    from urllib.parse import quote

    key = rel_posix if len(policy.roots) == 1 else f"@root{root.index}/{rel_posix}"
    return f"replayfold://artifact/{quote(key, safe='')}/summary"


def parse_artifact_uri(policy: ServerPolicy, uri: str) -> tuple[AllowlistedRoot, str]:
    """Decode `replayfold://artifact/<encoded-rel-path>/summary` strictly."""
    prefix = "replayfold://artifact/"
    suffix = "/summary"
    if not isinstance(uri, str) or not uri.startswith(prefix) or not uri.endswith(suffix):
        raise McpError(ERR_NOT_FOUND, "unknown resource URI")
    encoded = uri[len(prefix) : -len(suffix)]
    if not encoded or len(encoded) > MAX_PATH_LENGTH * 3:
        raise McpError(ERR_INVALID_PARAMS, "invalid artifact URI")
    # Single unquote; any residual '%' (e.g. %252e) is rejected by _validate_rel_parts.
    decoded = unquote(encoded)
    if "%" in decoded:
        raise McpError(ERR_INVALID_PARAMS, "double-encoded artifact URI rejected")
    root_index: int | None = None
    rel_raw = decoded
    if decoded.startswith("@root"):
        slash = decoded.find("/")
        if slash <= 5:
            raise McpError(ERR_INVALID_PARAMS, "malformed root selector in artifact URI")
        idx_str = decoded[5:slash]
        if not idx_str.isascii() or not idx_str.isdigit():
            raise McpError(ERR_INVALID_PARAMS, "invalid root index in artifact URI")
        root_index = int(idx_str, 10)
        rel_raw = decoded[slash + 1 :]
    elif len(policy.roots) > 1:
        raise McpError(
            ERR_INVALID_PARAMS,
            "multi-root artifact URIs must include @root<index>/ prefix",
        )
    root = select_root(policy, root_index)
    # Validate syntax eagerly even before filesystem lookup.
    _validate_rel_parts(rel_raw)
    return root, rel_raw


def classify_artifact_kind(ext: str) -> str:
    if ext == ".rfbundle":
        return "bundle"
    if ext == ".rftf":
        return "folded"
    if ext == ".jsonl":
        return "jsonl_trace"
    if ext in (".json", ".rfspec"):
        return "spec"
    return "trace"


def list_workspace_artifacts(
    policy: ServerPolicy,
    *,
    kind_filter: str | None = None,
    root_index: int | None = None,
    limit: int = MAX_ARTIFACTS_LIST,
) -> tuple[list[dict[str, object]], bool]:
    """Walk allowlisted roots safely (no symlink/reparse traversal) and return artifacts."""
    roots = (select_root(policy, root_index),) if root_index is not None else policy.roots
    eff_limit = max(1, min(limit, MAX_ARTIFACTS_LIST))
    found: list[dict[str, object]] = []
    truncated = False
    walked = 0

    for root in roots:
        for dirpath, dirnames, filenames in os.walk(root.real_path, followlinks=False):
            walked += 1
            if walked > MAX_WALK_ENTRIES:
                return found, True
            safe_dirs: list[str] = []
            for d in sorted(dirnames):
                try:
                    if not is_link_or_reparse(os.lstat(os.path.join(dirpath, d))):
                        safe_dirs.append(d)
                except OSError:
                    continue
            dirnames[:] = safe_dirs
            for name in sorted(filenames):
                walked += 1
                if walked > MAX_WALK_ENTRIES:
                    return found, True
                full = Path(dirpath) / name
                ext = full.suffix.lower()
                if ext not in ALLOWED_ARTIFACT_EXTENSIONS:
                    continue
                kind = classify_artifact_kind(ext)
                if kind_filter and kind != kind_filter:
                    continue
                try:
                    st = os.lstat(full)
                except OSError:
                    continue
                if is_link_or_reparse(st) or not stat.S_ISREG(st.st_mode):
                    continue
                rel = full.relative_to(root.real_path).as_posix()
                found.append(
                    {
                        "root_index": root.index,
                        "root_name": root.name,
                        "path": rel,
                        "kind": kind,
                        "bytes": str(st.st_size),
                        "uri": make_artifact_uri(policy, root, rel),
                    }
                )
                if len(found) >= eff_limit:
                    truncated = True
                    return found, truncated
    return found, truncated


def read_regular_text_bounded(path: Path, max_bytes: int = MAX_TEXT_PREVIEW_BYTES) -> tuple[str, bool]:
    """Read a regular file up to `max_bytes` bytes safely without following symlinks.

    Note: on Windows `os.O_NOFOLLOW` is 0, so this helper is intended strictly for
    files created inside private `TemporaryDirectory` workspaces (not untrusted paths).
    """
    flags = os.O_RDONLY | getattr(os, "O_BINARY", 0) | getattr(os, "O_NOFOLLOW", 0) | getattr(os, "O_NONBLOCK", 0)
    try:
        fd = os.open(str(path), flags)
    except OSError as exc:
        raise McpError(ERR_INTERNAL, "failed to open generated export file safely") from exc
    try:
        st = os.fstat(fd)
        if is_link_or_reparse(st) or not stat.S_ISREG(st.st_mode):
            raise McpError(ERR_INTERNAL, "generated export entry is not a regular file")
        with os.fdopen(fd, "rb", closefd=False) as f:
            data = f.read(max_bytes + 1)
    finally:
        os.close(fd)
    truncated = len(data) > max_bytes
    if truncated:
        data = data[:max_bytes]
    text = data.decode("utf-8", errors="replace" if truncated else "strict")
    return text, truncated


def _drain_stream_capped(stream, cap: int, out_buf: bytearray, overflow_flag: list[bool]) -> None:
    try:
        while True:
            chunk = stream.read(65536)
            if not chunk:
                break
            if len(out_buf) + len(chunk) > cap:
                overflow_flag[0] = True
                break
            out_buf.extend(chunk)
    except OSError:
        overflow_flag[0] = True
    finally:
        try:
            stream.close()
        except OSError:
            pass


def _sanitized_env() -> dict[str, str]:
    env = dict(os.environ)
    env.pop("REPLAYFOLD_MCP_TOKEN", None)
    return env


def run_cli_json(
    cli_bin: Path,
    args: list[str],
    *,
    max_stdout_bytes: int = MAX_STDOUT_BYTES,
    timeout_sec: float = DEFAULT_CLI_TIMEOUT_SEC,
) -> tuple[int, dict[str, object], str]:
    """Execute replayfold CLI via argv (`shell=False`) with bounded streams and hard deadline."""
    try:
        proc = subprocess.Popen(
            [str(cli_bin), *args],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            stdin=subprocess.DEVNULL,
            shell=False,
            env=_sanitized_env(),
        )
    except OSError as exc:
        raise McpError(ERR_INTERNAL, "failed to execute replayfold CLI binary") from exc

    stdout_buf = bytearray()
    stderr_buf = bytearray()
    out_overflow = [False]
    err_overflow = [False]
    out_thread = threading.Thread(
        target=_drain_stream_capped,
        args=(proc.stdout, max_stdout_bytes, stdout_buf, out_overflow),
        daemon=True,
    )
    err_thread = threading.Thread(
        target=_drain_stream_capped,
        args=(proc.stderr, MAX_STDERR_BYTES, stderr_buf, err_overflow),
        daemon=True,
    )
    out_thread.start()
    err_thread.start()

    deadline = time.monotonic() + timeout_sec
    timed_out = False
    while proc.poll() is None:
        if out_overflow[0]:
            proc.kill()
            break
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            timed_out = True
            proc.kill()
            break
        time.sleep(min(0.01, remaining))

    try:
        proc.wait(timeout=5.0)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait(timeout=5.0)
    out_thread.join(timeout=5.0)
    err_thread.join(timeout=5.0)

    if timed_out:
        raise McpError(ERR_TIMEOUT, f"replayfold CLI timed out after {timeout_sec:.1f}s")
    if out_overflow[0]:
        raise McpError(
            ERR_TOO_LARGE,
            f"replayfold CLI output exceeded safety cap ({max_stdout_bytes} bytes)",
        )

    stderr_text = bytes(stderr_buf).decode("utf-8", errors="replace").strip()
    if len(stderr_text) > 1024:
        stderr_text = stderr_text[:1024] + "..."

    def _reject_nonstd_const(token: str) -> object:
        raise McpError(ERR_INTERNAL, f"replayfold CLI returned non-standard JSON constant: {token}")

    try:
        payload = json.loads(
            bytes(stdout_buf).decode("utf-8", errors="strict"),
            parse_constant=_reject_nonstd_const,
        )
    except McpError:
        raise
    except (UnicodeDecodeError, json.JSONDecodeError, ValueError, RecursionError) as exc:
        raise McpError(
            ERR_INTERNAL,
            "replayfold CLI returned non-JSON output",
            {"exit_code": proc.returncode, "stderr": stderr_text},
        ) from exc
    if not isinstance(payload, dict):
        raise McpError(ERR_INTERNAL, "replayfold CLI JSON root must be an object")
    return proc.returncode, payload, stderr_text
