"""Hardened local-only (127.0.0.1) HTTP query bridge for ReplayFold Studio.

Serves the zero-dependency Studio UI from web/studio/ and exposes read-only JSON
endpoints backed directly by the C++ `replayfold` CLI binary. Never parses raw
binary traces in Python or JavaScript and never binds to external interfaces.
"""

from __future__ import annotations

import argparse
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import stat
import subprocess
import sys
import threading
import time
from urllib.parse import parse_qs, unquote, urlparse

_HERE = Path(__file__).resolve().parent
REPO_ROOT = _HERE.parent
# Works both inside the source repo (tools/studio_server.py) and inside a
# packaged release archive (studio/studio_server.py).
STUDIO_DIR = _HERE if (_HERE / "index.html").is_file() else (REPO_ROOT / "web" / "studio")


def _default_cli_bin() -> str:
    pkg_exe = REPO_ROOT / "bin" / ("replayfold.exe" if os.name == "nt" else "replayfold")
    if pkg_exe.is_file():
        return str(pkg_exe)
    return str(REPO_ROOT / "build" / "win-msvc-release" / "replayfold.exe")


ALLOWED_EXTENSIONS = {".rftb", ".rftf", ".rfbundle", ".json"}
STATIC_FILES = {
    "/": ("index.html", "text/html; charset=utf-8"),
    "/index.html": ("index.html", "text/html; charset=utf-8"),
    "/studio.css": ("studio.css", "text/css; charset=utf-8"),
    "/studio.js": ("studio.js", "application/javascript; charset=utf-8"),
    "/studio_core.js": ("studio_core.js", "application/javascript; charset=utf-8"),
}
MAX_URL_LENGTH = 2048
MAX_STDOUT_BYTES = 8 * 1024 * 1024
MAX_STDERR_BYTES = 64 * 1024
MAX_ARTIFACTS_LIST = 256
CLI_TIMEOUT_SEC = 30.0
LOOPBACK_HOST = "127.0.0.1"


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


def resolve_safe_artifact(root_real: Path, rel_raw: str, allowed_exts: set[str]) -> Path:
    if not rel_raw or len(rel_raw) > 512:
        raise BridgeError(HTTPStatus.BAD_REQUEST, "invalid_path", "artifact path missing or too long")
    # Reject any percent-encoded sequences (catches double-encoded %252e%252e)
    # and all ASCII control characters (including NUL and DEL).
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
    if not stat.S_ISREG(st_final.st_mode):
        raise BridgeError(HTTPStatus.BAD_REQUEST, "not_regular_file", "artifact must be a regular file")
    if resolved.suffix.lower() not in allowed_exts:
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
                else "spec"
            )
            found.append({"path": rel, "kind": kind, "bytes": str(st.st_size)})
            if len(found) >= MAX_ARTIFACTS_LIST:
                return found
    return found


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
    finally:
        try:
            stream.close()
        except OSError:
            pass


def run_cli_json(
    cli_bin: Path,
    args: list[str],
    *,
    max_stdout_bytes: int = MAX_STDOUT_BYTES,
    timeout_sec: float = CLI_TIMEOUT_SEC,
) -> tuple[int, dict[str, object]]:
    try:
        proc = subprocess.Popen(
            [str(cli_bin), *args],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            shell=False,
        )
    except OSError as exc:
        raise BridgeError(
            HTTPStatus.INTERNAL_SERVER_ERROR, "cli_exec_failed", "failed to execute replayfold CLI"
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

    proc.wait(timeout=5.0)
    out_thread.join(timeout=5.0)
    err_thread.join(timeout=5.0)

    if timed_out:
        raise BridgeError(HTTPStatus.GATEWAY_TIMEOUT, "cli_timeout", "engine query timed out")
    if out_overflow[0]:
        raise BridgeError(
            HTTPStatus.UNPROCESSABLE_ENTITY,
            "response_too_large",
            "engine JSON output exceeded safety cap",
        )
    try:
        payload = json.loads(bytes(stdout_buf).decode("utf-8", errors="strict"))
    except (UnicodeDecodeError, json.JSONDecodeError) as exc:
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
    return proc.returncode, payload


class StudioServer(ThreadingHTTPServer):
    allow_reuse_address = True

    def __init__(self, server_address, handler_class, root_dir: Path, cli_bin: Path):
        self.root_real = Path(os.path.realpath(root_dir))
        self.cli_bin = Path(os.path.realpath(cli_bin))
        super().__init__(server_address, handler_class)


def make_handler():
    class StudioHandler(BaseHTTPRequestHandler):
        server: StudioServer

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
                "img-src 'self' data:; connect-src 'self'; base-uri 'none'; frame-ancestors 'none'",
            )

        def _send_json(self, status: int, body: dict[str, object]) -> None:
            raw = json.dumps(body, separators=(",", ":")).encode("utf-8")
            self.send_response(status)
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.send_header("Content-Length", str(len(raw)))
            self._security_headers()
            self.end_headers()
            self.wfile.write(raw)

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
                    self._send_json(HTTPStatus.OK, {"ok": True, "bind": LOOPBACK_HOST})
                    return

                if route == "/api/artifacts":
                    self._send_json(
                        HTTPStatus.OK, {"artifacts": list_artifacts(self.server.root_real)}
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
                            HTTPStatus.BAD_REQUEST,
                            "invalid_param",
                            "enforce_causal_order must be '0' or '1'",
                        )
                    if trace_p:
                        cli_args.append(
                            str(resolve_safe_artifact(self.server.root_real, trace_p, {".rftb", ".rftf"}))
                        )
                    if spec_p:
                        cli_args.extend(
                            [
                                "--spec",
                                str(resolve_safe_artifact(self.server.root_real, spec_p, {".json"})),
                            ]
                        )
                    if bundle_p:
                        cli_args.extend(
                            [
                                "--bundle",
                                str(
                                    resolve_safe_artifact(
                                        self.server.root_real, bundle_p, {".rfbundle"}
                                    )
                                ),
                            ]
                        )
                    if enforce_raw == "1":
                        cli_args.append("--enforce-causal-order")
                    if not trace_p and not bundle_p:
                        raise BridgeError(
                            HTTPStatus.BAD_REQUEST,
                            "missing_param",
                            "provide trace and/or bundle parameter",
                        )
                    rc, payload = run_cli_json(self.server.cli_bin, cli_args)
                    self._send_json(
                        HTTPStatus.OK if rc == 0 else HTTPStatus.UNPROCESSABLE_ENTITY, payload
                    )
                    return

                if route == "/api/blocks":
                    trace_p = single_query_param(qs, "trace")
                    if not trace_p:
                        raise BridgeError(HTTPStatus.BAD_REQUEST, "missing_param", "missing trace")
                    resolved = resolve_safe_artifact(
                        self.server.root_real, trace_p, {".rftb", ".rftf"}
                    )
                    start_leaf = parse_nonneg_int(qs, "start_leaf", 0, 0, 1_000_000)
                    limit = parse_nonneg_int(qs, "limit", 256, 1, 1024)
                    rc, payload = run_cli_json(
                        self.server.cli_bin,
                        [
                            "studio-blocks",
                            str(resolved),
                            "--start-leaf",
                            str(start_leaf),
                            "--limit",
                            str(limit),
                        ],
                    )
                    self._send_json(
                        HTTPStatus.OK if rc == 0 else HTTPStatus.UNPROCESSABLE_ENTITY, payload
                    )
                    return

                if route == "/api/range":
                    trace_p = single_query_param(qs, "trace")
                    if not trace_p:
                        raise BridgeError(HTTPStatus.BAD_REQUEST, "missing_param", "missing trace")
                    resolved = resolve_safe_artifact(
                        self.server.root_real, trace_p, {".rftb", ".rftf"}
                    )
                    start = parse_nonneg_int(qs, "start", 0, 0, 100_000_000)
                    count = parse_nonneg_int(qs, "count", 128, 1, 512)
                    rc, payload = run_cli_json(
                        self.server.cli_bin,
                        [
                            "studio-range",
                            str(resolved),
                            "--start",
                            str(start),
                            "--count",
                            str(count),
                        ],
                    )
                    self._send_json(
                        HTTPStatus.OK if rc == 0 else HTTPStatus.UNPROCESSABLE_ENTITY, payload
                    )
                    return

                if route == "/api/diff":
                    a_p = single_query_param(qs, "a")
                    b_p = single_query_param(qs, "b")
                    if not a_p or not b_p:
                        raise BridgeError(
                            HTTPStatus.BAD_REQUEST, "missing_param", "missing a or b parameter"
                        )
                    ra = resolve_safe_artifact(self.server.root_real, a_p, {".rftb", ".rftf"})
                    rb = resolve_safe_artifact(self.server.root_real, b_p, {".rftb", ".rftf"})
                    max_ranges = parse_nonneg_int(qs, "max_ranges", 256, 1, 1024)
                    rc, payload = run_cli_json(
                        self.server.cli_bin,
                        ["diff-cpg", str(ra), str(rb), "--max-ranges", str(max_ranges)],
                    )
                    self._send_json(
                        HTTPStatus.OK if rc == 0 else HTTPStatus.UNPROCESSABLE_ENTITY, payload
                    )
                    return

                if route == "/api/bundle":
                    bundle_p = single_query_param(qs, "bundle")
                    if not bundle_p:
                        raise BridgeError(HTTPStatus.BAD_REQUEST, "missing_param", "missing bundle")
                    rb = resolve_safe_artifact(self.server.root_real, bundle_p, {".rfbundle"})
                    rc, payload = run_cli_json(
                        self.server.cli_bin, ["studio-summary", "--bundle", str(rb)]
                    )
                    self._send_json(
                        HTTPStatus.OK if rc == 0 else HTTPStatus.UNPROCESSABLE_ENTITY, payload
                    )
                    return

                raise BridgeError(HTTPStatus.NOT_FOUND, "not_found", "unknown route")
            except BridgeError as be:
                self._send_json(be.status, {"error": be.code, "message": be.message})
            except Exception:
                self._send_json(
                    HTTPStatus.INTERNAL_SERVER_ERROR,
                    {"error": "internal_error", "message": "internal studio bridge error"},
                )

    return StudioHandler


def create_server(root_dir: Path, cli_bin: Path, host: str = LOOPBACK_HOST, port: int = 0) -> StudioServer:
    validate_bind_host(host)
    if not root_dir.is_dir():
        raise BridgeError(HTTPStatus.BAD_REQUEST, "invalid_root", "root directory does not exist")
    if not cli_bin.is_file():
        raise BridgeError(HTTPStatus.BAD_REQUEST, "invalid_cli", "replayfold CLI binary not found")
    return StudioServer((host, port), make_handler(), root_dir, cli_bin)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="ReplayFold Studio local-only bridge (127.0.0.1)")
    parser.add_argument("--root", required=True, help="Allowlisted artifact root directory")
    parser.add_argument(
        "--cli",
        default=_default_cli_bin(),
        help="Path to replayfold CLI binary",
    )
    parser.add_argument("--host", default=LOOPBACK_HOST, help="Bind host (strictly 127.0.0.1)")
    parser.add_argument("--port", type=int, default=8787, help="Port on 127.0.0.1 (0 for ephemeral)")
    args = parser.parse_args(argv)
    try:
        server = create_server(Path(args.root), Path(args.cli), args.host, args.port)
    except BridgeError as be:
        print(f"error [{be.code}]: {be.message}", file=sys.stderr)
        return 2
    bound_port = server.server_address[1]
    print(f"ReplayFold Studio listening at http://127.0.0.1:{bound_port}/", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
