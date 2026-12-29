"""Hardened local-only (127.0.0.1) HTTP query bridge for ReplayFold Workbench.

Serves the zero-dependency dock-based Workbench IDE from workbench/ and exposes:
- Read-only CPG/RFTF/Merkle-diff/.rfbundle query endpoints backed by `replayfold`
- Distributed service topology builder derived strictly from CLI JSON outputs
- Dynamic plugin discovery (`GET /api/plugins`) & capability-gated execution
  (`POST /api/plugins/run`) backed by `replayfold plugin`
- Read-only Git inspector (`GET /api/git/{status,log,diff}`) with `shell=False`
  and `--` option-injection defenses
- Default-disabled integrated terminal (`--enable-terminal` + cryptographic
  per-session bearer token matched via `hmac.compare_digest` + process-tree kill)

Never binds to external interfaces, never parses raw binary traces in Python,
and enforces strict CSP (`script-src 'self'; style-src 'self'`).
"""

from __future__ import annotations

import argparse
import hmac
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import re
import secrets
import shutil
import signal
import stat
import subprocess
import sys
import tempfile
import threading
import time
from urllib.parse import parse_qs, unquote, urlparse

_HERE = Path(__file__).resolve().parent
REPO_ROOT = _HERE.parent
# Works both inside the source repo (tools/studio_server.py) and inside a
# packaged release archive (studio/studio_server.py).
STUDIO_DIR = _HERE if (_HERE / "index.html").is_file() else (REPO_ROOT / "workbench")


def _default_cli_bin() -> str:
    pkg_exe = REPO_ROOT / "bin" / ("replayfold.exe" if os.name == "nt" else "replayfold")
    if pkg_exe.is_file():
        return str(pkg_exe)
    return str(REPO_ROOT / "build" / "win-msvc-release" / "replayfold.exe")


def _default_plugin_dirs(cli_bin: Path) -> list[Path]:
    dirs: list[Path] = []
    build_dir = cli_bin.resolve().parent
    built_pd = build_dir / "plugins" / "official" / "protocol-decoder"
    repo_official = REPO_ROOT / "plugins" / "official"
    if repo_official.is_dir():
        dirs.append(repo_official)
    if built_pd.is_dir():
        dirs.append(build_dir / "plugins" / "official")
    return dirs


ALLOWED_EXTENSIONS = {".rftb", ".rftf", ".rfbundle", ".json", ".rfspec"}
STATIC_FILES = {
    "/": ("index.html", "text/html; charset=utf-8"),
    "/index.html": ("index.html", "text/html; charset=utf-8"),
    "/tokens.css": ("tokens.css", "text/css; charset=utf-8"),
    "/motion.css": ("motion.css", "text/css; charset=utf-8"),
    "/studio.css": ("studio.css", "text/css; charset=utf-8"),
    "/dom.js": ("dom.js", "application/javascript; charset=utf-8"),
    "/icons.js": ("icons.js", "application/javascript; charset=utf-8"),
    "/camera.js": ("camera.js", "application/javascript; charset=utf-8"),
    "/dock.js": ("dock.js", "application/javascript; charset=utf-8"),
    "/studio_core.js": ("studio_core.js", "application/javascript; charset=utf-8"),
    "/studio.js": ("studio.js", "application/javascript; charset=utf-8"),
    "/brand-mark.svg": ("brand-mark.svg", "image/svg+xml"),
    "/hero-causal-folds.svg": ("hero-causal-folds.svg", "image/svg+xml"),
    "/chaos-empty-motif.svg": ("chaos-empty-motif.svg", "image/svg+xml"),
}
MAX_URL_LENGTH = 2048
MAX_POST_BODY_BYTES = 64 * 1024
MAX_STDOUT_BYTES = 8 * 1024 * 1024
MAX_STDERR_BYTES = 64 * 1024
MAX_GIT_DIFF_BYTES = 256 * 1024
MAX_TERM_STDOUT_BYTES = 256 * 1024
MAX_TERM_STDERR_BYTES = 64 * 1024
MAX_ARTIFACTS_LIST = 256
CLI_TIMEOUT_SEC = 30.0
GIT_TIMEOUT_SEC = 10.0
TERM_TIMEOUT_SEC = 15.0
LOOPBACK_HOST = "127.0.0.1"

_PLUGIN_ID_RE = re.compile(r"^[a-z0-9][a-z0-9_-]*(\.[a-z0-9][a-z0-9_-]*)+$")
_PLUGIN_CMD_RE = re.compile(r"^[a-z0-9][a-z0-9._-]{0,127}$")
_HEX_SHA_RE = re.compile(r"^[0-9a-fA-F]{7,40}$")
_PLUGIN_EXACT_PATH_KEYS = frozenset(
    {"path", "file", "dir", "target", "binary", "report", "log", "input", "output"}
)
_PLUGIN_PATH_SUFFIXES = ("_path", "_file", "_dir")
_PLUGIN_ALLOWED_EXTS = {
    ".xml", ".json", ".jsonl", ".csv", ".log", ".rftb", ".rftf", ".cpg", ".rfbundle",
    ".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx",
}
_ALLOWED_WIN_ENV = frozenset(
    {
        "PATH",
        "SYSTEMROOT",
        "SYSTEMDRIVE",
        "WINDIR",
        "COMSPEC",
        "TEMP",
        "TMP",
        "PATHEXT",
        "NUMBER_OF_PROCESSORS",
        "PROCESSOR_ARCHITECTURE",
    }
)
_ALLOWED_POSIX_ENV = frozenset({"PATH", "TMPDIR", "TEMP", "TMP", "LANG", "LC_ALL", "LC_CTYPE"})


def _reject_json_constant(token: str) -> None:
    raise ValueError(f"non-finite JSON constant rejected: {token}")


class BridgeError(Exception):
    def __init__(self, status: int, code: str, message: str):
        super().__init__(message)
        self.status = status
        self.code = code
        self.message = message


def validate_bind_host(host: str) -> str:
    if host != LOOPBACK_HOST:
        raise BridgeError(
            HTTPStatus.BAD_REQUEST,
            "non_loopback_forbidden",
            "studio_server binds strictly to 127.0.0.1",
        )
    return host


def single_query_param(qs: dict[str, list[str]], name: str) -> str | None:
    vals = qs.get(name)
    if not vals:
        return None
    if len(vals) > 1:
        raise BridgeError(
            HTTPStatus.BAD_REQUEST,
            "duplicate_param",
            f"duplicate query parameter {name!r} rejected",
        )
    return vals[0]


def parse_nonneg_int(qs: dict[str, list[str]], name: str, default: int, lo: int, hi: int) -> int:
    raw = single_query_param(qs, name)
    if raw is None:
        return default
    if not raw.isascii() or not raw.isdigit():
        raise BridgeError(
            HTTPStatus.BAD_REQUEST, "invalid_param", f"query parameter {name!r} must be an integer"
        )
    val = int(raw, 10)
    if val < lo or val > hi:
        raise BridgeError(
            HTTPStatus.BAD_REQUEST,
            "param_out_of_range",
            f"query parameter {name!r} must be in [{lo}, {hi}]",
        )
    return val


def _is_link_or_reparse(st: os.stat_result) -> bool:
    if stat.S_ISLNK(st.st_mode):
        return True
    reparse_flag = getattr(stat, "FILE_ATTRIBUTE_REPARSE_POINT", 0)
    file_attrs = getattr(st, "st_file_attributes", 0)
    return bool(reparse_flag and (file_attrs & reparse_flag))


def resolve_safe_artifact(
    root_real: Path, rel_raw: str, allowed_exts: set[str] | None, *, allow_dir: bool = False
) -> Path:
    if not rel_raw or len(rel_raw) > 512:
        raise BridgeError(HTTPStatus.BAD_REQUEST, "invalid_path", "artifact path missing or too long")
    decoded_once = unquote(rel_raw)
    if (
        "%" in rel_raw
        or "%" in decoded_once
        or any(ord(ch) < 0x20 or ord(ch) == 0x7F for ch in rel_raw)
        or any(ord(ch) < 0x20 or ord(ch) == 0x7F for ch in decoded_once)
    ):
        raise BridgeError(HTTPStatus.BAD_REQUEST, "invalid_path", "disallowed characters in path")
    if "\\" in rel_raw or ":" in rel_raw or rel_raw.startswith("/") or rel_raw.startswith("~"):
        raise BridgeError(HTTPStatus.BAD_REQUEST, "path_traversal", "path must be relative inside root")
    parts = rel_raw.split("/")
    if any(p in ("", ".", "..") for p in parts):
        raise BridgeError(HTTPStatus.BAD_REQUEST, "path_traversal", "relative traversal rejected")

    cur = root_real
    for part in parts:
        cur = cur / part
        try:
            st = os.lstat(cur)
        except OSError as exc:
            raise BridgeError(HTTPStatus.NOT_FOUND, "not_found", "artifact not found") from exc
        if _is_link_or_reparse(st):
            raise BridgeError(HTTPStatus.FORBIDDEN, "symlink_rejected", "symlinks are rejected")

    resolved = Path(os.path.realpath(cur))
    if not resolved.is_relative_to(root_real):
        raise BridgeError(HTTPStatus.FORBIDDEN, "path_traversal", "resolved path escapes root")
    st_final = os.lstat(resolved)
    if _is_link_or_reparse(st_final):
        raise BridgeError(HTTPStatus.FORBIDDEN, "symlink_rejected", "symlinks are rejected")
    if stat.S_ISDIR(st_final.st_mode):
        if allow_dir:
            return resolved
        raise BridgeError(HTTPStatus.BAD_REQUEST, "not_regular_file", "artifact must be a regular file")
    if not stat.S_ISREG(st_final.st_mode):
        raise BridgeError(HTTPStatus.BAD_REQUEST, "not_regular_file", "artifact must be a regular file")
    if allowed_exts is not None and resolved.suffix.lower() not in allowed_exts:
        raise BridgeError(HTTPStatus.BAD_REQUEST, "disallowed_extension", "file extension not allowed")
    return resolved


def list_artifacts(root_real: Path) -> list[dict[str, object]]:
    found: list[dict[str, object]] = []
    for dirpath, dirnames, filenames in os.walk(root_real, followlinks=False):
        safe_dirs: list[str] = []
        for d in sorted(dirnames):
            try:
                if not _is_link_or_reparse(os.lstat(os.path.join(dirpath, d))):
                    safe_dirs.append(d)
            except OSError:
                continue
        dirnames[:] = safe_dirs
        for name in sorted(filenames):
            full = Path(dirpath) / name
            ext = full.suffix.lower()
            if ext not in ALLOWED_EXTENSIONS:
                continue
            try:
                st = os.lstat(full)
            except OSError:
                continue
            if _is_link_or_reparse(st) or not stat.S_ISREG(st.st_mode):
                continue
            rel = full.relative_to(root_real).as_posix()
            kind = (
                "bundle"
                if ext == ".rfbundle"
                else "folded"
                if ext == ".rftf"
                else "trace"
                if ext == ".rftb"
                else "rfspec"
                if ext == ".rfspec"
                else "report"
                if "report" in full.name.lower()
                else "spec"
            )
            found.append({"path": rel, "kind": kind, "bytes": str(st.st_size)})
            if len(found) >= MAX_ARTIFACTS_LIST:
                return found
    return found


def _scrub_env() -> dict[str, str]:
    allow = _ALLOWED_WIN_ENV if os.name == "nt" else _ALLOWED_POSIX_ENV
    return {k: v for k, v in os.environ.items() if k.upper() in allow}


def _drain_stream_capped(stream, cap: int, out_buf: bytearray, overflow_flag: list[bool]) -> None:
    try:
        while True:
            chunk = stream.read(65536)
            if not chunk:
                break
            if len(out_buf) + len(chunk) > cap:
                rem = max(0, cap - len(out_buf))
                if rem:
                    out_buf.extend(chunk[:rem])
                overflow_flag[0] = True
                break
            out_buf.extend(chunk)
    except (OSError, ValueError):
        pass
    finally:
        try:
            stream.close()
        except OSError:
            pass


def _kill_proc_tree(proc: subprocess.Popen) -> None:
    try:
        if os.name == "nt":
            subprocess.run(
                ["taskkill", "/T", "/F", "/PID", str(proc.pid)],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                shell=False,
                timeout=3.0,
            )
        else:
            os.killpg(os.getpgid(proc.pid), signal.SIGKILL)
    except (OSError, subprocess.SubprocessError):
        try:
            proc.kill()
        except OSError:
            pass


def run_process_bytes(
    argv: list[str],
    *,
    cwd: Path | None = None,
    max_stdout_bytes: int = MAX_STDOUT_BYTES,
    max_stderr_bytes: int = MAX_STDERR_BYTES,
    timeout_sec: float = CLI_TIMEOUT_SEC,
) -> tuple[int, bytes, bytes, bool]:
    kwargs: dict[str, object] = {
        "stdin": subprocess.DEVNULL,
        "stdout": subprocess.PIPE,
        "stderr": subprocess.PIPE,
        "shell": False,
        "env": _scrub_env(),
    }
    if cwd is not None:
        kwargs["cwd"] = str(cwd)
    if os.name != "nt":
        kwargs["start_new_session"] = True
    try:
        proc = subprocess.Popen(argv, **kwargs)  # type: ignore[arg-type]
    except OSError as exc:
        raise BridgeError(
            HTTPStatus.INTERNAL_SERVER_ERROR, "cli_exec_failed", f"failed to execute {Path(argv[0]).name}"
        ) from exc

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
        args=(proc.stderr, max_stderr_bytes, stderr_buf, err_overflow),
        daemon=True,
    )
    out_thread.start()
    err_thread.start()

    deadline = time.monotonic() + timeout_sec
    timed_out = False
    while proc.poll() is None:
        if out_overflow[0] or err_overflow[0]:
            _kill_proc_tree(proc)
            break
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            timed_out = True
            _kill_proc_tree(proc)
            break
        time.sleep(min(0.01, remaining))

    try:
        proc.wait(timeout=5.0)
    except subprocess.TimeoutExpired:
        timed_out = True
        _kill_proc_tree(proc)
        try:
            proc.wait(timeout=2.0)
        except subprocess.TimeoutExpired:
            pass
    out_thread.join(timeout=5.0)
    err_thread.join(timeout=5.0)
    if timed_out:
        raise BridgeError(HTTPStatus.GATEWAY_TIMEOUT, "cli_timeout", "subprocess timed out")
    return proc.returncode, bytes(stdout_buf), bytes(stderr_buf), (out_overflow[0] or err_overflow[0])


def run_cli_json(
    cli_bin: Path,
    args: list[str],
    *,
    max_stdout_bytes: int = MAX_STDOUT_BYTES,
    timeout_sec: float = CLI_TIMEOUT_SEC,
) -> tuple[int, dict[str, object]]:
    rc, raw_out, _raw_err, overflowed = run_process_bytes(
        [str(cli_bin), *args],
        max_stdout_bytes=max_stdout_bytes,
        timeout_sec=timeout_sec,
    )
    if overflowed:
        raise BridgeError(
            HTTPStatus.UNPROCESSABLE_ENTITY,
            "response_too_large",
            "engine JSON output exceeded safety cap",
        )
    try:
        payload = json.loads(
            raw_out.decode("utf-8", errors="strict"),
            parse_constant=_reject_json_constant,
        )
    except (UnicodeDecodeError, json.JSONDecodeError, ValueError) as exc:
        raise BridgeError(
            HTTPStatus.INTERNAL_SERVER_ERROR,
            "invalid_cli_output",
            "engine returned non-JSON output",
        ) from exc
    if not isinstance(payload, dict):
        raise BridgeError(
            HTTPStatus.INTERNAL_SERVER_ERROR,
            "invalid_cli_output",
            "engine JSON root must be an object",
        )
    return rc, payload


def _is_plugin_path_key(key: str) -> bool:
    low = key.lower()
    return low in _PLUGIN_EXACT_PATH_KEYS or low.endswith(_PLUGIN_PATH_SUFFIXES)


def _stage_merged_plugin_dir(plugin_dirs: list[Path], target_dir: Path) -> Path | None:
    # Build a single clean discovery view only when needed; otherwise use passed plugin_dirs directly.
    if len(plugin_dirs) == 1:
        return plugin_dirs[0]
    official_names = ("cppcheck", "valgrind", "system-telemetry", "filesystem-trace")
    repo_off = next((d for d in plugin_dirs if (d / "cppcheck" / "plugin.json").is_file()), None)
    built_pd = next(
        (
            d / "protocol-decoder"
            for d in plugin_dirs
            if (d / "protocol-decoder" / "plugin.json").is_file()
            and any(
                (d / "protocol-decoder" / fn).is_file()
                for fn in ("protocol_decoder.dll", "libprotocol_decoder.so", "libprotocol_decoder.dylib")
            )
        ),
        None,
    )
    if repo_off and built_pd:
        target_dir.mkdir(parents=True, exist_ok=True)
        for nm in official_names:
            src = repo_off / nm
            if src.is_dir():
                shutil.copytree(src, target_dir / nm, dirs_exist_ok=True)
        shutil.copytree(built_pd, target_dir / "protocol-decoder", dirs_exist_ok=True)
        return target_dir
    return None


def _infer_actor_label(aid: str, ops: list[str]) -> str:
    for op in ops:
        low = op.lower()
        if low.startswith("order_") or low.startswith("gateway_") or low.startswith("gw_"):
            return "gateway"
        if low.startswith("hub_"):
            return "message_hub"
        if low.startswith("match_"):
            return "matching_core"
        if low.startswith("risk_"):
            return "risk_service"
    return f"actor_{aid}"


def _build_topology_from_cli(cli_bin: Path, trace_path: Path) -> dict[str, object]:
    rc_sum, sum_p = run_cli_json(cli_bin, ["studio-summary", str(trace_path)])
    if rc_sum != 0:
        return sum_p
    rc_rng, rng_p = run_cli_json(cli_bin, ["studio-range", str(trace_path), "--start", "0", "--count", "512"])
    if rc_rng != 0:
        return rng_p
    events = rng_p.get("events") or []
    actor_labels: dict[str, str] = {}
    actor_ops: dict[str, list[str]] = {}
    tr_obj = sum_p.get("trace")
    if isinstance(tr_obj, dict):
        for a in tr_obj.get("actors") or []:
            if isinstance(a, dict) and "id" in a:
                aid_s = str(a["id"])
                actor_labels[aid_s] = str(a.get("label") or f"actor_{aid_s}")
            elif isinstance(a, str) and a:
                actor_labels.setdefault(a, f"actor_{a}")
    for ev in events:
        if not isinstance(ev, dict):
            continue
        aid = str(ev.get("actor_id", ""))
        op = str(ev.get("op") or ev.get("op_descriptor") or "")
        if op:
            actor_ops.setdefault(aid, []).append(op)
    for aid, ops in actor_ops.items():
        if actor_labels.get(aid, f"actor_{aid}").startswith("actor_"):
            actor_labels[aid] = _infer_actor_label(aid, ops)
    node_map: dict[str, dict[str, object]] = {}
    ev_actor: dict[str, str] = {}
    for ev in events:
        if not isinstance(ev, dict):
            continue
        eid = str(ev.get("event_id", ""))
        aid = str(ev.get("actor_id", ""))
        ev_actor[eid] = aid
        nd = node_map.setdefault(
            aid,
            {
                "id": aid,
                "label": actor_labels.get(aid, f"actor_{aid}"),
                "event_count": 0,
                "has_fault": False,
                "has_gap": False,
            },
        )
        nd["event_count"] = int(nd["event_count"]) + 1  # type: ignore[arg-type]
        if ev.get("kind") == "discontinuity_gap":
            nd["has_gap"] = True
    edge_map: dict[tuple[str, str], dict[str, object]] = {}
    packets: list[dict[str, object]] = []
    for ev in events:
        if not isinstance(ev, dict):
            continue
        dst = str(ev.get("actor_id", ""))
        for dep in ev.get("deps") or []:
            src = ev_actor.get(str(dep))
            if src and src != dst:
                key = (src, dst)
                ed = edge_map.setdefault(
                    key, {"src": src, "dst": dst, "count": 0, "has_fault": False, "has_gap": False}
                )
                ed["count"] = int(ed["count"]) + 1  # type: ignore[arg-type]
        prev = str(
            ev.get("input")
            or ev.get("output")
            or ev.get("state")
            or ev.get("input_preview")
            or ev.get("output_preview")
            or ev.get("snapshot_preview")
            or ""
        )
        op_s = str(ev.get("op") or ev.get("op_descriptor") or "")
        if prev and len(packets) < 64:
            packets.append(
                {
                    "event_id": str(ev.get("event_id", "")),
                    "actor": actor_labels.get(dst, dst),
                    "op": op_s,
                    "kind": str(ev.get("kind", "")),
                    "preview": prev[:512],
                }
            )
    total_events = len(events)
    if isinstance(tr_obj, dict):
        try:
            total_events = int(tr_obj.get("event_count", len(events)))
        except (TypeError, ValueError):
            total_events = len(events)
    return {
        "trace": sum_p.get("trace"),
        "nodes": list(node_map.values()),
        "edges": list(edge_map.values()),
        "packets": packets,
        "sampled_events": len(events),
        "total_events": total_events,
        "truncated": len(events) < total_events,
    }


def _find_git_root(explicit: Path | None, fallback_root: Path) -> Path | None:
    if explicit is not None:
        return explicit if (explicit / ".git").exists() else None
    if (REPO_ROOT / ".git").exists():
        return REPO_ROOT
    if (fallback_root / ".git").exists():
        return fallback_root
    return None


def _run_git(git_root: Path, args: list[str], *, max_bytes: int = MAX_GIT_DIFF_BYTES) -> tuple[int, str, bool]:
    git_exe = shutil.which("git")
    if not git_exe:
        raise BridgeError(HTTPStatus.SERVICE_UNAVAILABLE, "git_unavailable", "git executable not found")
    rc, out_b, _err_b, ov = run_process_bytes(
        [git_exe, "-C", str(git_root), *args],
        max_stdout_bytes=max_bytes,
        max_stderr_bytes=32 * 1024,
        timeout_sec=GIT_TIMEOUT_SEC,
    )
    return rc, out_b.decode("utf-8", errors="replace"), ov


class StudioServer(ThreadingHTTPServer):
    allow_reuse_address = True

    def __init__(
        self,
        server_address,
        handler_class,
        root_dir: Path,
        cli_bin: Path,
        *,
        plugin_dirs: list[Path] | None = None,
        git_dir: Path | None = None,
        enable_terminal: bool = False,
        allow_plugin_exec: bool = False,
        allow_counterfactual: bool = False,
        terminal_token: str | None = None,
    ):
        self.root_real = Path(os.path.realpath(root_dir))
        self.cli_bin = Path(os.path.realpath(cli_bin))
        self.plugin_dirs = [Path(os.path.realpath(d)) for d in (plugin_dirs or _default_plugin_dirs(cli_bin)) if d.is_dir()]
        self._plugin_stage_td: tempfile.TemporaryDirectory[str] | None = None
        merged = self.plugin_dirs
        if len(self.plugin_dirs) > 1:
            td = tempfile.TemporaryDirectory(prefix="rf_wb_plugins_")
            staged = _stage_merged_plugin_dir(self.plugin_dirs, Path(td.name))
            if staged is not None:
                self._plugin_stage_td = td
                merged = [staged]
            else:
                td.cleanup()
        self.effective_plugin_dirs = merged
        gr = _find_git_root(git_dir, self.root_real)
        self.git_root = Path(os.path.realpath(gr)) if gr is not None else None
        self.enable_terminal = bool(enable_terminal)
        self.allow_plugin_exec = bool(allow_plugin_exec)
        self.allow_counterfactual = bool(allow_counterfactual)
        self.terminal_token = terminal_token or secrets.token_urlsafe(32)
        self.active_term_lock = threading.Lock()
        self.active_term_proc: subprocess.Popen | None = None
        super().__init__(server_address, handler_class)

    def server_close(self) -> None:
        with self.active_term_lock:
            if self.active_term_proc is not None and self.active_term_proc.poll() is None:
                _kill_proc_tree(self.active_term_proc)
                self.active_term_proc = None
        if self._plugin_stage_td is not None:
            try:
                self._plugin_stage_td.cleanup()
            except OSError:
                pass
            self._plugin_stage_td = None
        super().server_close()


def make_handler():
    class StudioHandler(BaseHTTPRequestHandler):
        server: StudioServer
        timeout = 30.0

        def log_message(self, format: str, *args) -> None:  # noqa: A002
            return

        def _security_headers(self) -> None:
            self.send_header("X-Content-Type-Options", "nosniff")
            self.send_header("X-Frame-Options", "DENY")
            self.send_header("Referrer-Policy", "no-referrer")
            self.send_header("Cache-Control", "no-store")
            self.send_header(
                "Content-Security-Policy",
                "default-src 'self'; script-src 'self'; style-src 'self'; "
                "img-src 'self'; connect-src 'self'; form-action 'none'; "
                "base-uri 'none'; frame-ancestors 'none'",
            )

        def _send_json(
            self, status: int, body: dict[str, object], *, close_conn: bool = False
        ) -> None:
            raw = json.dumps(body, separators=(",", ":")).encode("utf-8")
            try:
                self.send_response(status)
                self.send_header("Content-Type", "application/json; charset=utf-8")
                self.send_header("Content-Length", str(len(raw)))
                if close_conn:
                    self.send_header("Connection", "close")
                    self.close_connection = True
                self._security_headers()
                self.end_headers()
                self.wfile.write(raw)
                self.wfile.flush()
            except (ConnectionAbortedError, ConnectionResetError, BrokenPipeError):
                self.close_connection = True

        def _drain_unread_post_body(self) -> None:
            """Drain small unread POST bodies before closing on early rejection to avoid Winsock RST."""
            if getattr(self, "_body_consumed", True):
                return
            self._body_consumed = True
            if self.headers.get_all("Transfer-Encoding"):
                return
            cl_vals = self.headers.get_all("Content-Length") or []
            if len(cl_vals) != 1 or not cl_vals[0].isascii() or not cl_vals[0].isdigit():
                return
            if len(cl_vals[0]) > 8:
                return
            rem = int(cl_vals[0], 10)
            if rem <= 0 or rem > MAX_POST_BODY_BYTES:
                return
            prev_timeout = self.connection.gettimeout()
            deadline = time.monotonic() + 0.5
            try:
                while rem > 0 and time.monotonic() < deadline:
                    wait_left = max(0.02, deadline - time.monotonic())
                    self.connection.settimeout(wait_left)
                    chunk = self.rfile.read(min(rem, 8192))
                    if not chunk:
                        break
                    rem -= len(chunk)
            except OSError:
                pass
            finally:
                try:
                    self.connection.settimeout(prev_timeout)
                except OSError:
                    pass

        def _check_host_and_origin(self) -> None:
            port = self.server.server_address[1]
            host_vals = self.headers.get_all("Host") or []
            if len(host_vals) != 1 or host_vals[0].lower() != f"127.0.0.1:{port}":
                raise BridgeError(HTTPStatus.FORBIDDEN, "bad_host", "invalid Host header")
            origin_vals = self.headers.get_all("Origin") or []
            if len(origin_vals) > 1:
                raise BridgeError(HTTPStatus.FORBIDDEN, "bad_origin", "duplicate Origin header")
            if len(origin_vals) == 1 and origin_vals[0].lower() != f"http://127.0.0.1:{port}":
                raise BridgeError(HTTPStatus.FORBIDDEN, "bad_origin", "cross-origin request blocked")

        def _check_terminal_auth(self) -> None:
            if not self.server.enable_terminal:
                raise BridgeError(
                    HTTPStatus.FORBIDDEN,
                    "terminal_disabled",
                    "Terminal is disabled by default; restart with --enable-terminal",
                )
            auth_vals = self.headers.get_all("Authorization") or []
            tok_vals = self.headers.get_all("X-ReplayFold-Token") or []
            if len(auth_vals) > 1 or len(tok_vals) > 1 or (auth_vals and tok_vals):
                raise BridgeError(
                    HTTPStatus.UNAUTHORIZED,
                    "unauthorized",
                    "ambiguous or duplicate authorization headers rejected",
                )
            candidate = ""
            if len(auth_vals) == 1:
                if not auth_vals[0].startswith("Bearer "):
                    raise BridgeError(
                        HTTPStatus.UNAUTHORIZED,
                        "unauthorized",
                        "valid per-session bearer token required for terminal access",
                    )
                candidate = auth_vals[0][7:].strip()
            elif len(tok_vals) == 1:
                candidate = tok_vals[0].strip()
            if (
                not candidate
                or not candidate.isascii()
                or not hmac.compare_digest(
                    candidate.encode("utf-8"),
                    self.server.terminal_token.encode("utf-8"),
                )
            ):
                raise BridgeError(
                    HTTPStatus.UNAUTHORIZED,
                    "unauthorized",
                    "valid per-session bearer token required for terminal access",
                )

        def _read_json_body(self) -> dict[str, object]:
            if self.headers.get_all("Transfer-Encoding"):
                raise BridgeError(
                    HTTPStatus.BAD_REQUEST, "bad_encoding", "Transfer-Encoding is not permitted"
                )
            cl_vals = self.headers.get_all("Content-Length") or []
            if len(cl_vals) != 1 or not cl_vals[0].isascii() or not cl_vals[0].isdigit():
                raise BridgeError(HTTPStatus.BAD_REQUEST, "bad_length", "invalid Content-Length")
            if len(cl_vals[0]) > 8:
                raise BridgeError(HTTPStatus.REQUEST_ENTITY_TOO_LARGE, "body_too_large", "body too large")
            length = int(cl_vals[0], 10)
            if length > MAX_POST_BODY_BYTES:
                raise BridgeError(HTTPStatus.REQUEST_ENTITY_TOO_LARGE, "body_too_large", "body exceeds 64 KiB")
            ct_vals = self.headers.get_all("Content-Type") or []
            if len(ct_vals) != 1:
                raise BridgeError(
                    HTTPStatus.UNSUPPORTED_MEDIA_TYPE,
                    "bad_content_type",
                    "Content-Type must be application/json",
                )
            ctype = ct_vals[0].split(";", 1)[0].strip().lower()
            if ctype != "application/json":
                raise BridgeError(
                    HTTPStatus.UNSUPPORTED_MEDIA_TYPE,
                    "bad_content_type",
                    "Content-Type must be application/json",
                )
            raw = self.rfile.read(length)
            self._body_consumed = True
            try:
                obj = json.loads(
                    raw.decode("utf-8", errors="strict"),
                    parse_constant=_reject_json_constant,
                )
            except (UnicodeDecodeError, json.JSONDecodeError, ValueError) as exc:
                raise BridgeError(HTTPStatus.BAD_REQUEST, "bad_json", "invalid JSON body") from exc
            if not isinstance(obj, dict):
                raise BridgeError(HTTPStatus.BAD_REQUEST, "bad_json", "JSON body must be an object")
            return obj

        def _plugin_dir_flags(self) -> list[str]:
            flags: list[str] = []
            for d in self.server.effective_plugin_dirs:
                flags.extend(["--plugin-dir", str(d)])
            return flags

        def do_GET(self) -> None:  # noqa: N802
            try:
                if len(self.path) > MAX_URL_LENGTH:
                    raise BridgeError(HTTPStatus.REQUEST_URI_TOO_LONG, "url_too_long", "URL too long")
                self._check_host_and_origin()
                parsed = urlparse(self.path)
                route = parsed.path
                qs = parse_qs(parsed.query, keep_blank_values=False)

                if route in STATIC_FILES:
                    fname, ctype = STATIC_FILES[route]
                    fp = STUDIO_DIR / fname
                    if not fp.is_file():
                        raise BridgeError(HTTPStatus.NOT_FOUND, "missing_asset", "UI asset missing")
                    data = fp.read_bytes()
                    self.send_response(HTTPStatus.OK)
                    self.send_header("Content-Type", ctype)
                    self.send_header("Content-Length", str(len(data)))
                    self._security_headers()
                    self.end_headers()
                    self.wfile.write(data)
                    return

                if route == "/favicon.ico":
                    self.send_response(HTTPStatus.NO_CONTENT)
                    self._security_headers()
                    self.end_headers()
                    return

                if route == "/api/health":
                    self._send_json(
                        HTTPStatus.OK,
                        {
                            "ok": True,
                            "bind": LOOPBACK_HOST,
                            "terminal_enabled": self.server.enable_terminal,
                            "plugin_exec_enabled": self.server.allow_plugin_exec,
                            "counterfactual_enabled": self.server.allow_counterfactual,
                            "git_available": self.server.git_root is not None and shutil.which("git") is not None,
                            "plugin_dirs_count": len(self.server.effective_plugin_dirs),
                        },
                    )
                    return

                if route == "/api/artifacts":
                    self._send_json(HTTPStatus.OK, {"artifacts": list_artifacts(self.server.root_real)})
                    return

                if route == "/api/plugins":
                    if not self.server.effective_plugin_dirs:
                        self._send_json(HTTPStatus.OK, {"plugins": [], "errors": []})
                        return
                    rc, payload = run_cli_json(
                        self.server.cli_bin, ["plugin", "list", *self._plugin_dir_flags(), "--json"]
                    )
                    self._send_json(HTTPStatus.OK if rc == 0 else HTTPStatus.UNPROCESSABLE_ENTITY, payload)
                    return

                if route == "/api/topology":
                    trace_p = single_query_param(qs, "trace")
                    if not trace_p:
                        raise BridgeError(HTTPStatus.BAD_REQUEST, "missing_param", "missing trace")
                    resolved = resolve_safe_artifact(self.server.root_real, trace_p, {".rftb", ".rftf"})
                    self._send_json(HTTPStatus.OK, _build_topology_from_cli(self.server.cli_bin, resolved))
                    return

                if route == "/api/git/status":
                    if self.server.git_root is None:
                        self._send_json(HTTPStatus.OK, {"available": False, "reason": "No Git repository detected"})
                        return
                    rc, text_out, _ov = _run_git(self.server.git_root, ["status", "--porcelain=v1", "-b"])
                    lines = text_out.splitlines()
                    branch = "HEAD"
                    changes: list[dict[str, str]] = []
                    if lines and lines[0].startswith("## "):
                        branch = lines[0][3:].split("...", 1)[0].strip()
                        lines = lines[1:]
                    for ln in lines[:128]:
                        if len(ln) >= 3:
                            changes.append({"status": ln[:2].strip() or "M", "path": ln[3:]})
                    rc_h, head_out, _ = _run_git(self.server.git_root, ["rev-parse", "--short", "HEAD"])
                    head_sha = head_out.strip() if rc_h == 0 else ""
                    bundle_corr: dict[str, object] | None = None
                    bundle_p = single_query_param(qs, "bundle")
                    if bundle_p:
                        rb = resolve_safe_artifact(self.server.root_real, bundle_p, {".rfbundle"})
                        b_rc, b_payload = run_cli_json(self.server.cli_bin, ["studio-summary", "--bundle", str(rb)])
                        if b_rc == 0:
                            b_info = b_payload.get("bundle") or {}
                            bundle_corr = {
                                "bundle": bundle_p,
                                "head": head_sha,
                                "schema_version": "rfbundle-v1",
                                "trace_format": str(b_info.get("trace_format", "")),
                                "merkle_root": str(b_info.get("trace_merkle_root", "")),
                                "note": "Bundle v1 stores cryptographic Merkle/spec hashes; verify commit lineage via release notes or CI provenance.",
                            }
                    self._send_json(
                        HTTPStatus.OK if rc == 0 else HTTPStatus.UNPROCESSABLE_ENTITY,
                        {
                            "available": True,
                            "branch": branch,
                            "head": head_sha,
                            "clean": len(changes) == 0,
                            "changes": changes,
                            "bundle_correlation": bundle_corr,
                        },
                    )
                    return

                if route == "/api/git/log":
                    if self.server.git_root is None:
                        self._send_json(HTTPStatus.OK, {"available": False, "commits": []})
                        return
                    limit = parse_nonneg_int(qs, "limit", 25, 1, 50)
                    rc, text_out, _ov = _run_git(
                        self.server.git_root,
                        ["log", "-n", str(limit), "--format=%H%x1f%h%x1f%an%x1f%ai%x1f%s"],
                    )
                    commits = []
                    for ln in text_out.splitlines():
                        parts = ln.split("\x1f")
                        if len(parts) == 5:
                            commits.append(
                                {
                                    "sha": parts[0],
                                    "short": parts[1],
                                    "author": parts[2],
                                    "date": parts[3],
                                    "subject": parts[4],
                                }
                            )
                    self._send_json(HTTPStatus.OK if rc == 0 else HTTPStatus.UNPROCESSABLE_ENTITY, {"available": True, "commits": commits})
                    return

                if route == "/api/git/diff":
                    if self.server.git_root is None:
                        self._send_json(HTTPStatus.OK, {"available": False, "diff": "", "truncated": False})
                        return
                    commit = single_query_param(qs, "commit")
                    rel_path = single_query_param(qs, "path")
                    if commit is not None:
                        if not _HEX_SHA_RE.fullmatch(commit):
                            raise BridgeError(HTTPStatus.BAD_REQUEST, "invalid_commit", "commit must be 7-40 hex chars")
                        rc, diff_s, ov = _run_git(
                            self.server.git_root, ["show", "--no-ext-diff", "--no-color", "--stat", "-p", commit, "--"]
                        )
                    elif rel_path is not None:
                        safe_p = resolve_safe_artifact(self.server.git_root, rel_path, None)
                        rel_norm = safe_p.relative_to(Path(os.path.realpath(self.server.git_root))).as_posix()
                        rc, diff_s, ov = _run_git(
                            self.server.git_root, ["diff", "--no-ext-diff", "--no-color", "--", rel_norm]
                        )
                    else:
                        rc, diff_s, ov = _run_git(self.server.git_root, ["diff", "--no-ext-diff", "--no-color", "--"])
                    self._send_json(
                        HTTPStatus.OK if rc == 0 else HTTPStatus.UNPROCESSABLE_ENTITY,
                        {"available": True, "diff": diff_s, "truncated": ov},
                    )
                    return

                if route == "/api/terminal/status":
                    shell_name = "powershell" if os.name == "nt" else "sh"
                    self._send_json(
                        HTTPStatus.OK,
                        {
                            "enabled": self.server.enable_terminal,
                            "cwd_name": self.server.root_real.name or str(self.server.root_real),
                            "shell": shell_name,
                        },
                    )
                    return

                if route == "/api/summary":
                    cli_args = ["studio-summary"]
                    trace_p = single_query_param(qs, "trace")
                    spec_p = single_query_param(qs, "spec")
                    bundle_p = single_query_param(qs, "bundle")
                    enforce_raw = single_query_param(qs, "enforce_causal_order")
                    if enforce_raw is not None and enforce_raw not in ("0", "1"):
                        raise BridgeError(
                            HTTPStatus.BAD_REQUEST, "invalid_param", "enforce_causal_order must be '0' or '1'"
                        )
                    if trace_p:
                        cli_args.append(
                            str(resolve_safe_artifact(self.server.root_real, trace_p, {".rftb", ".rftf"}))
                        )
                    if spec_p:
                        cli_args.extend(
                            [
                                "--spec",
                                str(resolve_safe_artifact(self.server.root_real, spec_p, {".json", ".rfspec"})),
                            ]
                        )
                    if bundle_p:
                        cli_args.extend(
                            ["--bundle", str(resolve_safe_artifact(self.server.root_real, bundle_p, {".rfbundle"}))]
                        )
                    if enforce_raw == "1":
                        cli_args.append("--enforce-causal-order")
                    if not trace_p and not bundle_p:
                        raise BridgeError(HTTPStatus.BAD_REQUEST, "missing_param", "provide trace and/or bundle parameter")
                    rc, payload = run_cli_json(self.server.cli_bin, cli_args)
                    self._send_json(HTTPStatus.OK if rc == 0 else HTTPStatus.UNPROCESSABLE_ENTITY, payload)
                    return

                if route == "/api/blocks":
                    trace_p = single_query_param(qs, "trace")
                    if not trace_p:
                        raise BridgeError(HTTPStatus.BAD_REQUEST, "missing_param", "missing trace")
                    resolved = resolve_safe_artifact(self.server.root_real, trace_p, {".rftb", ".rftf"})
                    start_leaf = parse_nonneg_int(qs, "start_leaf", 0, 0, 1_000_000)
                    limit = parse_nonneg_int(qs, "limit", 256, 1, 1024)
                    rc, payload = run_cli_json(
                        self.server.cli_bin,
                        ["studio-blocks", str(resolved), "--start-leaf", str(start_leaf), "--limit", str(limit)],
                    )
                    self._send_json(HTTPStatus.OK if rc == 0 else HTTPStatus.UNPROCESSABLE_ENTITY, payload)
                    return

                if route == "/api/range":
                    trace_p = single_query_param(qs, "trace")
                    if not trace_p:
                        raise BridgeError(HTTPStatus.BAD_REQUEST, "missing_param", "missing trace")
                    resolved = resolve_safe_artifact(self.server.root_real, trace_p, {".rftb", ".rftf"})
                    start = parse_nonneg_int(qs, "start", 0, 0, 100_000_000)
                    count = parse_nonneg_int(qs, "count", 128, 1, 512)
                    rc, payload = run_cli_json(
                        self.server.cli_bin,
                        ["studio-range", str(resolved), "--start", str(start), "--count", str(count)],
                    )
                    self._send_json(HTTPStatus.OK if rc == 0 else HTTPStatus.UNPROCESSABLE_ENTITY, payload)
                    return

                if route == "/api/diff":
                    a_p = single_query_param(qs, "a")
                    b_p = single_query_param(qs, "b")
                    if not a_p or not b_p:
                        raise BridgeError(HTTPStatus.BAD_REQUEST, "missing_param", "missing a or b parameter")
                    ra = resolve_safe_artifact(self.server.root_real, a_p, {".rftb", ".rftf"})
                    rb = resolve_safe_artifact(self.server.root_real, b_p, {".rftb", ".rftf"})
                    max_ranges = parse_nonneg_int(qs, "max_ranges", 256, 1, 1024)
                    rc, payload = run_cli_json(
                        self.server.cli_bin, ["diff-cpg", str(ra), str(rb), "--max-ranges", str(max_ranges)]
                    )
                    self._send_json(HTTPStatus.OK if rc == 0 else HTTPStatus.UNPROCESSABLE_ENTITY, payload)
                    return

                if route == "/api/step":
                    trace_p = single_query_param(qs, "trace")
                    if not trace_p:
                        raise BridgeError(HTTPStatus.BAD_REQUEST, "missing_param", "missing trace")
                    resolved = resolve_safe_artifact(self.server.root_real, trace_p, {".rftb", ".rftf"})
                    idx = parse_nonneg_int(qs, "index", 0, 0, 100_000_000)
                    stride = parse_nonneg_int(qs, "stride", 16, 1, 4096)
                    watch_raw = single_query_param(qs, "watch")
                    cli_args = ["step", str(resolved), "--index", str(idx), "--stride", str(stride)]
                    if watch_raw:
                        if len(watch_raw) > 512 or any(ord(ch) < 0x20 or ord(ch) == 0x7F for ch in watch_raw):
                            raise BridgeError(HTTPStatus.BAD_REQUEST, "invalid_param", "invalid watch expression")
                        cli_args.extend(["--watch", watch_raw])
                    rc, payload = run_cli_json(self.server.cli_bin, cli_args)
                    self._send_json(HTTPStatus.OK if rc == 0 else HTTPStatus.UNPROCESSABLE_ENTITY, payload)
                    return

                if route == "/api/bundle":
                    bundle_p = single_query_param(qs, "bundle")
                    if not bundle_p:
                        raise BridgeError(HTTPStatus.BAD_REQUEST, "missing_param", "missing bundle")
                    rb = resolve_safe_artifact(self.server.root_real, bundle_p, {".rfbundle"})
                    rc, payload = run_cli_json(self.server.cli_bin, ["studio-summary", "--bundle", str(rb)])
                    self._send_json(HTTPStatus.OK if rc == 0 else HTTPStatus.UNPROCESSABLE_ENTITY, payload)
                    return

                if route == "/api/spec":
                    spec_p = single_query_param(qs, "spec")
                    if not spec_p:
                        raise BridgeError(HTTPStatus.BAD_REQUEST, "missing_param", "missing spec")
                    rs = resolve_safe_artifact(self.server.root_real, spec_p, {".rfspec", ".json"})
                    with open(rs, "rb") as f:
                        raw_bytes = f.read(65536 + 1)
                    truncated = len(raw_bytes) > 65536
                    raw_text = raw_bytes[:65536].decode("utf-8", errors="replace")
                    rc, parsed = run_cli_json(self.server.cli_bin, ["parse-spec", str(rs)])
                    self._send_json(
                        HTTPStatus.OK if rc == 0 else HTTPStatus.UNPROCESSABLE_ENTITY,
                        {
                            "path": spec_p,
                            "raw_text": raw_text,
                            "truncated": truncated,
                            "parsed": parsed,
                            "valid": rc == 0,
                        },
                    )
                    return

                if route == "/api/chaos":
                    rep_p = single_query_param(qs, "report")
                    if not rep_p:
                        raise BridgeError(HTTPStatus.BAD_REQUEST, "missing_param", "missing report")
                    rr = resolve_safe_artifact(self.server.root_real, rep_p, {".json"})
                    with open(rr, "rb") as f:
                        raw_bytes = f.read(4 * 1024 * 1024 + 1)
                    if len(raw_bytes) > 4 * 1024 * 1024:
                        raise BridgeError(HTTPStatus.UNPROCESSABLE_ENTITY, "report_too_large", "chaos report exceeds 4 MiB")
                    try:
                        data = json.loads(raw_bytes.decode("utf-8", errors="strict"), parse_constant=_reject_json_constant)
                    except (UnicodeDecodeError, json.JSONDecodeError, ValueError) as exc:
                        raise BridgeError(HTTPStatus.UNPROCESSABLE_ENTITY, "invalid_json", "invalid chaos report JSON") from exc
                    if not isinstance(data, dict) or data.get("command") != "explore":
                        raise BridgeError(HTTPStatus.BAD_REQUEST, "invalid_chaos_report", "file is not a replayfold explore report")
                    self._send_json(HTTPStatus.OK, data)
                    return

                if route == "/api/gate":
                    base_p = single_query_param(qs, "baseline")
                    cand_p = single_query_param(qs, "candidate")
                    spec_p = single_query_param(qs, "spec")
                    if not base_p or not cand_p or not spec_p:
                        raise BridgeError(
                            HTTPStatus.BAD_REQUEST, "missing_param", "gate requires baseline, candidate, and spec"
                        )
                    rb = resolve_safe_artifact(self.server.root_real, base_p, {".rftb", ".rftf"})
                    rcp = resolve_safe_artifact(self.server.root_real, cand_p, {".rftb", ".rftf"})
                    rs = resolve_safe_artifact(self.server.root_real, spec_p, {".rfspec", ".json"})
                    cli_args = ["gate", str(rb), str(rcp), "--spec", str(rs)]
                    for flag, param, hi in (
                        ("--max-diff-segments", "max_diff_segments", 1_000_000),
                        ("--max-p99-us", "max_p99_us", 1_000_000_000),
                        ("--max-p99-regression-pct", "max_p99_regression_pct", 100000),
                    ):
                        if single_query_param(qs, param) is not None:
                            cli_args.extend([flag, str(parse_nonneg_int(qs, param, 0, 0, hi))])
                    strict_raw = single_query_param(qs, "strict_gaps")
                    if strict_raw is not None and strict_raw not in ("0", "1"):
                        raise BridgeError(
                            HTTPStatus.BAD_REQUEST, "invalid_param", "strict_gaps must be '0' or '1'"
                        )
                    if strict_raw == "0":
                        cli_args.append("--no-strict-gaps")
                    rc, payload = run_cli_json(self.server.cli_bin, cli_args)
                    self._send_json(
                        HTTPStatus.OK if rc in (0, 1, 3) else HTTPStatus.UNPROCESSABLE_ENTITY,
                        payload,
                    )
                    return

                if route == "/api/export-trace":
                    trace_p = single_query_param(qs, "trace")
                    fmt = single_query_param(qs, "format") or "otlp"
                    if not trace_p:
                        raise BridgeError(HTTPStatus.BAD_REQUEST, "missing_param", "missing trace")
                    if fmt not in ("chrome-trace", "otlp"):
                        raise BridgeError(HTTPStatus.BAD_REQUEST, "invalid_format", "format must be chrome-trace or otlp")
                    rt = resolve_safe_artifact(self.server.root_real, trace_p, {".rftb", ".rftf"})
                    with tempfile.TemporaryDirectory(prefix="rf_wb_exp_") as td:
                        tmp_out = Path(td) / "out.json"
                        rc, meta = run_cli_json(
                            self.server.cli_bin,
                            ["export-trace", str(rt), "--format", fmt, "--out", str(tmp_out), "--force"],
                        )
                        if rc != 0:
                            self._send_json(HTTPStatus.UNPROCESSABLE_ENTITY, meta)
                            return
                        with open(tmp_out, "rb") as f:
                            raw_b = f.read(65536 + 1)
                        preview = raw_b[:65536].decode("utf-8", errors="replace")
                        self._send_json(
                            HTTPStatus.OK,
                            {
                                "format": fmt,
                                "events": meta.get("events"),
                                "bytes": meta.get("bytes"),
                                "preview": preview,
                                "truncated": len(raw_b) > 65536,
                            },
                        )
                    return

                raise BridgeError(HTTPStatus.NOT_FOUND, "not_found", "unknown route")
            except BridgeError as be:
                self._drain_unread_post_body()
                self._send_json(be.status, {"error": be.code, "message": be.message}, close_conn=True)
            except (ConnectionAbortedError, ConnectionResetError, BrokenPipeError):
                self.close_connection = True
            except Exception:
                self._drain_unread_post_body()
                self._send_json(
                    HTTPStatus.INTERNAL_SERVER_ERROR,
                    {"error": "internal_error", "message": "internal studio bridge error"},
                    close_conn=True,
                )

        def do_POST(self) -> None:  # noqa: N802
            self._body_consumed = False
            try:
                if len(self.path) > MAX_URL_LENGTH:
                    raise BridgeError(HTTPStatus.REQUEST_URI_TOO_LONG, "url_too_long", "URL too long")
                self._check_host_and_origin()
                route = urlparse(self.path).path

                if route == "/api/counterfactual":
                    client_hdrs = self.headers.get_all("X-ReplayFold-Client") or []
                    if len(client_hdrs) != 1 or client_hdrs[0] != "workbench":
                        raise BridgeError(HTTPStatus.FORBIDDEN, "csrf_blocked", "missing X-ReplayFold-Client header")
                    if not self.server.allow_counterfactual:
                        raise BridgeError(
                            HTTPStatus.FORBIDDEN,
                            "counterfactual_disabled",
                            "Counterfactual replay is gated off by default; restart with --allow-counterfactual",
                        )
                    body = self._read_json_body()
                    trace_p = body.get("trace")
                    patches = body.get("patches")
                    spec_p = body.get("spec")
                    if not isinstance(trace_p, str) or not trace_p:
                        raise BridgeError(HTTPStatus.BAD_REQUEST, "invalid_param", "missing trace")
                    if not isinstance(patches, list) or not patches or len(patches) > 64 or any(not isinstance(p, dict) for p in patches):
                        raise BridgeError(HTTPStatus.BAD_REQUEST, "invalid_param", "patches must be 1..64 objects")
                    resolved_t = resolve_safe_artifact(self.server.root_real, trace_p, {".rftb", ".rftf"})
                    resolved_s: Path | None = None
                    if spec_p is not None:
                        if not isinstance(spec_p, str) or not spec_p:
                            raise BridgeError(HTTPStatus.BAD_REQUEST, "invalid_param", "invalid spec")
                        resolved_s = resolve_safe_artifact(self.server.root_real, spec_p, {".json", ".rfspec"})
                    with tempfile.TemporaryDirectory(prefix="rf_wb_cf_") as td:
                        pf = Path(td) / "patches.json"
                        pf.write_text(
                            json.dumps({"patches": patches}, separators=(",", ":"), allow_nan=False),
                            encoding="utf-8",
                            newline="\n",
                        )
                        cli_args = ["counterfactual", str(resolved_t), "--patches", str(pf)]
                        if resolved_s is not None:
                            cli_args.extend(["--spec", str(resolved_s)])
                        rc, payload = run_cli_json(self.server.cli_bin, cli_args)
                    self._send_json(HTTPStatus.OK if rc == 0 else HTTPStatus.UNPROCESSABLE_ENTITY, payload)
                    return

                if route == "/api/plugins/run":
                    client_hdrs = self.headers.get_all("X-ReplayFold-Client") or []
                    if len(client_hdrs) != 1 or client_hdrs[0] != "workbench":
                        raise BridgeError(HTTPStatus.FORBIDDEN, "csrf_blocked", "missing X-ReplayFold-Client header")
                    body = self._read_json_body()
                    pid = body.get("plugin_id")
                    cmd = body.get("command")
                    raw_args = body.get("args", {})
                    if not isinstance(pid, str) or len(pid) > 128 or not _PLUGIN_ID_RE.fullmatch(pid):
                        raise BridgeError(HTTPStatus.BAD_REQUEST, "invalid_plugin_id", "invalid plugin_id")
                    if not isinstance(cmd, str) or not _PLUGIN_CMD_RE.fullmatch(cmd) or cmd.endswith(".") or ".." in cmd:
                        raise BridgeError(HTTPStatus.BAD_REQUEST, "invalid_command", "invalid command id")
                    if not isinstance(raw_args, dict):
                        raise BridgeError(HTTPStatus.BAD_REQUEST, "invalid_args", "args must be an object")
                    safe_args: dict[str, object] = {}
                    for k, v in raw_args.items():
                        if not isinstance(k, str) or not k:
                            raise BridgeError(HTTPStatus.BAD_REQUEST, "invalid_args", "bad arg key")
                        if isinstance(v, (dict, list)):
                            raise BridgeError(HTTPStatus.BAD_REQUEST, "nested_args_rejected", "nested args rejected")
                        if _is_plugin_path_key(k):
                            if not isinstance(v, str) or not v:
                                raise BridgeError(HTTPStatus.BAD_REQUEST, "invalid_path", f"bad path arg {k}")
                            low = k.lower()
                            exts = None if low == "binary_path" else _PLUGIN_ALLOWED_EXTS
                            allow_d = low in ("target_path", "dir") or low.endswith("_dir")
                            safe_args[k] = str(resolve_safe_artifact(self.server.root_real, v, exts, allow_dir=allow_d))
                        else:
                            safe_args[k] = v

                    if not self.server.effective_plugin_dirs:
                        raise BridgeError(HTTPStatus.NOT_FOUND, "no_plugins", "no plugin directories configured")
                    pflags = self._plugin_dir_flags()
                    ins_rc, ins_payload = run_cli_json(
                        self.server.cli_bin, ["plugin", "inspect", *pflags, "--json", "--", pid]
                    )
                    if ins_rc != 0:
                        self._send_json(HTTPStatus.UNPROCESSABLE_ENTITY, ins_payload)
                        return
                    cmd_found = False
                    cmd_cap = ""
                    p_obj = ins_payload.get("plugin") or {}
                    for ci in p_obj.get("ui", {}).get("commands", []):
                        if isinstance(ci, dict) and ci.get("id") == cmd:
                            cmd_found = True
                            cmd_cap = str(ci.get("capability", ""))
                            break
                    if not cmd_found:
                        raise BridgeError(
                            HTTPStatus.BAD_REQUEST,
                            "unknown_command",
                            f"command {cmd!r} is not declared by plugin {pid!r}",
                        )
                    if cmd_cap == "run_external_tool" and not self.server.allow_plugin_exec:
                        raise BridgeError(
                            HTTPStatus.FORBIDDEN,
                            "plugin_exec_disabled",
                            "run_external_tool plugins require --allow-plugin-exec on studio_server",
                        )
                    with tempfile.TemporaryDirectory(prefix="rf_wb_pargs_") as td:
                        af = Path(td) / "args.json"
                        af.write_text(
                            json.dumps(safe_args, separators=(",", ":"), allow_nan=False),
                            encoding="utf-8",
                            newline="\n",
                        )
                        cli_args = ["plugin", "run", *pflags, "--args-file", str(af), "--timeout-ms", "10000", "--json"]
                        if cmd_cap == "run_external_tool":
                            cli_args.append("--allow-exec")
                        cli_args.extend(["--", pid, cmd])
                        rc, payload = run_cli_json(self.server.cli_bin, cli_args)
                    self._send_json(HTTPStatus.OK if rc == 0 else HTTPStatus.UNPROCESSABLE_ENTITY, payload)
                    return

                if route == "/api/terminal/kill":
                    self._check_terminal_auth()
                    killed = False
                    with self.server.active_term_lock:
                        proc = self.server.active_term_proc
                        if proc is not None and proc.poll() is None:
                            _kill_proc_tree(proc)
                            killed = True
                    self._send_json(HTTPStatus.OK, {"killed": killed})
                    return

                if route == "/api/terminal/exec":
                    self._check_terminal_auth()
                    body = self._read_json_body()
                    cmd = body.get("command")
                    if (
                        not isinstance(cmd, str)
                        or not cmd.strip()
                        or len(cmd) > 4096
                        or any((ord(ch) < 0x20 and ch != "\t") or ord(ch) == 0x7F for ch in cmd)
                    ):
                        raise BridgeError(HTTPStatus.BAD_REQUEST, "invalid_command", "invalid terminal command")
                    if os.name == "nt":
                        argv = ["powershell.exe", "-NoProfile", "-NonInteractive", "-Command", cmd]
                    else:
                        argv = ["/bin/sh", "-c", cmd]
                    t0 = time.monotonic()
                    kwargs: dict[str, object] = {
                        "cwd": str(self.server.root_real),
                        "stdin": subprocess.DEVNULL,
                        "stdout": subprocess.PIPE,
                        "stderr": subprocess.PIPE,
                        "shell": False,
                        "env": _scrub_env(),
                    }
                    if os.name != "nt":
                        kwargs["start_new_session"] = True
                    with self.server.active_term_lock:
                        if self.server.active_term_proc is not None and self.server.active_term_proc.poll() is None:
                            raise BridgeError(
                                HTTPStatus.CONFLICT,
                                "terminal_busy",
                                "another terminal command is already running; kill it or wait",
                            )
                        try:
                            proc = subprocess.Popen(argv, **kwargs)  # type: ignore[arg-type]
                        except OSError as exc:
                            raise BridgeError(
                                HTTPStatus.INTERNAL_SERVER_ERROR,
                                "terminal_exec_failed",
                                "failed to spawn terminal shell",
                            ) from exc
                        self.server.active_term_proc = proc

                    self.close_connection = True
                    self.send_response(HTTPStatus.OK)
                    self.send_header("Content-Type", "application/x-ndjson; charset=utf-8")
                    self.send_header("Connection", "close")
                    self._security_headers()
                    self.end_headers()
                    wlock = threading.Lock()
                    truncated = [False]
                    timed_out = [False]

                    def emit(obj: dict[str, object]) -> None:
                        line = (json.dumps(obj, separators=(",", ":")) + "\n").encode("utf-8")
                        with wlock:
                            try:
                                self.wfile.write(line)
                                self.wfile.flush()
                            except OSError:
                                pass

                    def pump(stream, kind: str, cap: int) -> None:
                        seen = 0
                        try:
                            while True:
                                chunk = stream.read(4096)
                                if not chunk:
                                    break
                                if seen + len(chunk) > cap:
                                    rem = max(0, cap - seen)
                                    if rem:
                                        emit({"type": kind, "data": chunk[:rem].decode("utf-8", errors="replace")})
                                    truncated[0] = True
                                    _kill_proc_tree(proc)
                                    break
                                seen += len(chunk)
                                emit({"type": kind, "data": chunk.decode("utf-8", errors="replace")})
                        except (OSError, ValueError):
                            pass
                        finally:
                            try:
                                stream.close()
                            except OSError:
                                pass

                    to = threading.Thread(target=pump, args=(proc.stdout, "stdout", MAX_TERM_STDOUT_BYTES), daemon=True)
                    te = threading.Thread(target=pump, args=(proc.stderr, "stderr", MAX_TERM_STDERR_BYTES), daemon=True)
                    to.start()
                    te.start()
                    deadline = time.monotonic() + TERM_TIMEOUT_SEC
                    while proc.poll() is None:
                        if time.monotonic() >= deadline:
                            timed_out[0] = True
                            _kill_proc_tree(proc)
                            break
                        time.sleep(0.02)
                    try:
                        rc = proc.wait(timeout=5.0)
                    except subprocess.TimeoutExpired:
                        timed_out[0] = True
                        _kill_proc_tree(proc)
                        try:
                            rc = proc.wait(timeout=2.0)
                        except subprocess.TimeoutExpired:
                            rc = -9
                    to.join(timeout=5.0)
                    te.join(timeout=5.0)
                    with self.server.active_term_lock:
                        if self.server.active_term_proc is proc:
                            self.server.active_term_proc = None
                    emit(
                        {
                            "type": "exit",
                            "exit_code": rc,
                            "duration_ms": round((time.monotonic() - t0) * 1000.0, 2),
                            "truncated": truncated[0],
                            "timed_out": timed_out[0],
                        }
                    )
                    return

                raise BridgeError(HTTPStatus.NOT_FOUND, "not_found", "unknown route")
            except BridgeError as be:
                self._drain_unread_post_body()
                self._send_json(be.status, {"error": be.code, "message": be.message}, close_conn=True)
            except (ConnectionAbortedError, ConnectionResetError, BrokenPipeError):
                self.close_connection = True
            except Exception:
                self._drain_unread_post_body()
                self._send_json(
                    HTTPStatus.INTERNAL_SERVER_ERROR,
                    {"error": "internal_error", "message": "internal studio bridge error"},
                    close_conn=True,
                )

    return StudioHandler


def create_server(
    root_dir: Path,
    cli_bin: Path,
    host: str = LOOPBACK_HOST,
    port: int = 0,
    *,
    plugin_dirs: list[Path] | None = None,
    git_dir: Path | None = None,
    enable_terminal: bool = False,
    allow_plugin_exec: bool = False,
    allow_counterfactual: bool = False,
    terminal_token: str | None = None,
) -> StudioServer:
    validate_bind_host(host)
    if not root_dir.is_dir():
        raise BridgeError(HTTPStatus.BAD_REQUEST, "invalid_root", "root directory does not exist")
    if not cli_bin.is_file():
        raise BridgeError(HTTPStatus.BAD_REQUEST, "invalid_cli", "replayfold CLI binary not found")
    return StudioServer(
        (host, port),
        make_handler(),
        root_dir,
        cli_bin,
        plugin_dirs=plugin_dirs,
        git_dir=git_dir,
        enable_terminal=enable_terminal,
        allow_plugin_exec=allow_plugin_exec,
        allow_counterfactual=allow_counterfactual,
        terminal_token=terminal_token,
    )


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="ReplayFold Workbench local-only bridge (127.0.0.1)")
    parser.add_argument("--root", required=True, help="Allowlisted artifact root directory")
    parser.add_argument("--cli", default=_default_cli_bin(), help="Path to replayfold CLI binary")
    parser.add_argument("--plugin-dir", action="append", help="Plugin discovery directory (repeatable)")
    parser.add_argument("--git-dir", help="Optional Git repository directory for read-only Git panel")
    parser.add_argument("--host", default=LOOPBACK_HOST, help="Bind host (strictly 127.0.0.1)")
    parser.add_argument("--port", type=int, default=8787, help="Port on 127.0.0.1 (0 for ephemeral)")
    parser.add_argument(
        "--enable-terminal",
        action="store_true",
        help="Opt-in: enable authenticated local shell terminal inside --root",
    )
    parser.add_argument(
        "--allow-plugin-exec",
        action="store_true",
        help="Opt-in: allow run_external_tool plugin commands (e.g. cppcheck/valgrind)",
    )
    parser.add_argument(
        "--allow-counterfactual",
        action="store_true",
        help="Opt-in: enable gated counterfactual What-If seam replay endpoint",
    )
    args = parser.parse_args(argv)
    pdirs = [Path(p) for p in args.plugin_dir] if args.plugin_dir else None
    gdir = Path(args.git_dir) if args.git_dir else None
    try:
        server = create_server(
            Path(args.root),
            Path(args.cli),
            args.host,
            args.port,
            plugin_dirs=pdirs,
            git_dir=gdir,
            enable_terminal=args.enable_terminal,
            allow_plugin_exec=args.allow_plugin_exec,
            allow_counterfactual=args.allow_counterfactual,
        )
    except BridgeError as be:
        print(f"error [{be.code}]: {be.message}", file=sys.stderr)
        return 2
    bound_port = server.server_address[1]
    print(f"ReplayFold Workbench listening at http://127.0.0.1:{bound_port}/", flush=True)
    if args.enable_terminal:
        print(f"TERMINAL_TOKEN={server.terminal_token}", file=sys.stderr, flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
