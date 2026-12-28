"""CLI entrypoint and stdio / loopback Streamable HTTP transports for replayfold-mcp."""

from __future__ import annotations

import argparse
from collections import deque
import hmac
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import math
import os
from pathlib import Path
import secrets
import sys
import threading
import time
from typing import BinaryIO

from .protocol import MAX_REQUEST_BYTES, McpDispatcher
from .security import (
    DEFAULT_CLI_TIMEOUT_SEC,
    ERR_INVALID_REQUEST,
    LOOPBACK_HOST,
    McpError,
    ServerPolicy,
    validate_bind_host,
    validate_roots,
)

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
MAX_HTTP_CONCURRENCY = 8
MAX_HTTP_CONNECTIONS = 16
HTTP_SOCKET_TIMEOUT_SEC = 10.0
HTTP_BODY_DEADLINE_SEC = 20.0
MAX_OVERSIZED_DRAIN_BYTES = 16 * 1024 * 1024
MIN_TOKEN_LEN = 32
_BUSY_503_BODY = b'{"error":"server_busy","message":"too many connections"}'
_BUSY_503_RESP = (
    b"HTTP/1.1 503 Service Unavailable\r\n"
    b"Content-Type: application/json; charset=utf-8\r\n"
    + f"Content-Length: {len(_BUSY_503_BODY)}\r\n".encode("ascii")
    + b"Connection: close\r\n\r\n"
    + _BUSY_503_BODY
)


def _default_cli_bin() -> str:
    exe = "replayfold.exe" if os.name == "nt" else "replayfold"
    for cand in (
        REPO_ROOT / "bin" / exe,
        REPO_ROOT / "build" / "win-msvc-release" / exe,
        REPO_ROOT / "build" / "win-clang-release" / exe,
        REPO_ROOT / "build" / "linux-gcc-release" / exe,
        REPO_ROOT / "build" / "macos-clang-release" / exe,
    ):
        if cand.is_file():
            return str(cand)
    return str(REPO_ROOT / "build" / "win-msvc-release" / exe)


def _read_line_bounded(stream: BinaryIO, max_bytes: int) -> tuple[bytes | None, bool]:
    """Read one LF-terminated line capped at `max_bytes` payload bytes.

    Accepts payloads up to and including `max_bytes` bytes followed by CRLF/LF.
    If a line exceeds `max_bytes`, drains up to `MAX_OVERSIZED_DRAIN_BYTES` bytes
    waiting for LF so framing recovers cleanly without unbounded work.
    """
    chunk = stream.readline(max_bytes + 2)
    if not chunk:
        return None, False
    stripped = chunk.rstrip(b"\r\n")
    if chunk.endswith(b"\n"):
        if len(stripped) <= max_bytes:
            return stripped, False
        return b"", True
    if len(chunk) <= max_bytes:
        return stripped, False
    drained = len(chunk)
    while drained < MAX_OVERSIZED_DRAIN_BYTES:
        discard = stream.readline(65536)
        if not discard or discard.endswith(b"\n"):
            break
        drained += len(discard)
    return b"", True


def serve_stdio(
    dispatcher: McpDispatcher,
    in_stream: BinaryIO | None = None,
    out_stream: BinaryIO | None = None,
) -> int:
    """Run strict newline-delimited JSON-RPC 2.0 MCP server over stdin/stdout."""
    inp = in_stream if in_stream is not None else sys.stdin.buffer
    out = out_stream if out_stream is not None else sys.stdout.buffer
    write_lock = threading.Lock()

    def _emit(raw: bytes) -> None:
        with write_lock:
            out.write(raw + b"\n")
            out.flush()

    while True:
        try:
            line, oversized = _read_line_bounded(inp, MAX_REQUEST_BYTES)
        except OSError:
            return 0
        if line is None:
            return 0
        if oversized:
            err = json.dumps(
                {
                    "jsonrpc": "2.0",
                    "id": None,
                    "error": {
                        "code": ERR_INVALID_REQUEST,
                        "message": f"request frame exceeds {MAX_REQUEST_BYTES} bytes",
                    },
                },
                separators=(",", ":"),
            ).encode("utf-8")
            try:
                _emit(err)
            except OSError:
                return 0
            continue
        if not line.strip():
            continue
        resp = dispatcher.handle_raw_bytes(line)
        if resp is not None:
            try:
                _emit(resp)
            except OSError:
                return 0


class McpHttpServer(ThreadingHTTPServer):
    allow_reuse_address = os.name != "nt"
    daemon_threads = True

    def __init__(
        self,
        server_address: tuple[str, int],
        handler_class,
        dispatcher: McpDispatcher,
        bearer_token: str,
    ):
        self.dispatcher = dispatcher
        self.bearer_token = bearer_token
        self.session_lock = threading.Lock()
        self.session_id = secrets.token_hex(16)
        self.revoked_sessions: deque[str] = deque(maxlen=64)
        self.concurrency = threading.BoundedSemaphore(MAX_HTTP_CONCURRENCY)
        self._conn_sem = threading.BoundedSemaphore(MAX_HTTP_CONNECTIONS)
        super().__init__(server_address, handler_class)

    def handle_error(self, request, client_address) -> None:  # noqa: ARG002
        # Suppress default traceback spam on malformed/aborted loopback sockets.
        return

    def process_request(self, request, client_address) -> None:
        if not self._conn_sem.acquire(blocking=False):
            try:
                request.sendall(_BUSY_503_RESP)
            except OSError:
                pass
            self.shutdown_request(request)
            return
        try:
            super().process_request(request, client_address)
        except Exception:
            self._conn_sem.release()
            raise

    def process_request_thread(self, request, client_address) -> None:
        try:
            super().process_request_thread(request, client_address)
        finally:
            self._conn_sem.release()


def _make_http_handler():
    class McpHttpHandler(BaseHTTPRequestHandler):
        server: McpHttpServer
        timeout = HTTP_SOCKET_TIMEOUT_SEC
        server_version = "replayfold-mcp"
        sys_version = ""

        def log_message(self, format: str, *args) -> None:  # noqa: A002
            return

        def _security_headers(self, *, session_id: str | None = None) -> None:
            self.send_header("X-Content-Type-Options", "nosniff")
            self.send_header("X-Frame-Options", "DENY")
            self.send_header("Referrer-Policy", "no-referrer")
            self.send_header("Cache-Control", "no-store")
            if session_id is not None:
                self.send_header("Mcp-Session-Id", session_id)

        def _send_json(
            self,
            status: int,
            body: bytes | dict[str, object],
            extra_headers: dict[str, str] | None = None,
            *,
            session_id: str | None = None,
        ) -> None:
            raw = (
                body
                if isinstance(body, bytes)
                else json.dumps(body, separators=(",", ":")).encode("utf-8")
            )
            try:
                self.send_response(status)
                self.send_header("Content-Type", "application/json; charset=utf-8")
                self.send_header("Content-Length", str(len(raw)))
                self._security_headers(session_id=session_id)
                if extra_headers:
                    for k, v in extra_headers.items():
                        self.send_header(k, v)
                self.end_headers()
                self.wfile.write(raw)
            except OSError:
                return

        def _current_session(self) -> str:
            with self.server.session_lock:
                return self.server.session_id

        def _validate_request_security(self) -> str | None:
            port = self.server.server_address[1]
            host_vals = self.headers.get_all("Host") or []
            if len(host_vals) != 1 or host_vals[0].lower() != f"127.0.0.1:{port}":
                self._send_json(HTTPStatus.FORBIDDEN, {"error": "bad_host", "message": "invalid Host header"})
                return None
            origin_vals = self.headers.get_all("Origin") or []
            if len(origin_vals) > 1:
                self._send_json(HTTPStatus.FORBIDDEN, {"error": "bad_origin", "message": "duplicate Origin header"})
                return None
            if len(origin_vals) == 1 and origin_vals[0].lower() != f"http://127.0.0.1:{port}":
                self._send_json(HTTPStatus.FORBIDDEN, {"error": "bad_origin", "message": "cross-origin request blocked"})
                return None
            auth_vals = self.headers.get_all("Authorization") or []
            if len(auth_vals) != 1 or not auth_vals[0].startswith("Bearer "):
                self._send_json(
                    HTTPStatus.UNAUTHORIZED,
                    {"error": "unauthorized", "message": "missing or invalid Bearer token"},
                    {"WWW-Authenticate": 'Bearer realm="replayfold-mcp"'},
                )
                return None
            presented = auth_vals[0][7:]
            if not hmac.compare_digest(presented.encode("utf-8"), self.server.bearer_token.encode("utf-8")):
                self._send_json(
                    HTTPStatus.UNAUTHORIZED,
                    {"error": "unauthorized", "message": "invalid Bearer token"},
                    {"WWW-Authenticate": 'Bearer realm="replayfold-mcp"'},
                )
                return None

            with self.server.session_lock:
                active_sess = self.server.session_id
                revoked = set(self.server.revoked_sessions)
            sess_vals = self.headers.get_all("Mcp-Session-Id") or []
            if len(sess_vals) > 1:
                self._send_json(HTTPStatus.BAD_REQUEST, {"error": "bad_session", "message": "duplicate Mcp-Session-Id"})
                return None
            if len(sess_vals) == 1:
                raw_sess = sess_vals[0]
                if not raw_sess.isascii() or raw_sess in revoked:
                    self._send_json(HTTPStatus.NOT_FOUND, {"error": "session_not_found", "message": "unknown Mcp-Session-Id"})
                    return None
                if not hmac.compare_digest(raw_sess.encode("utf-8"), active_sess.encode("utf-8")):
                    self._send_json(HTTPStatus.NOT_FOUND, {"error": "session_not_found", "message": "unknown Mcp-Session-Id"})
                    return None
            return active_sess

        def _read_body_with_deadline(self, length: int) -> bytes | None:
            deadline = time.monotonic() + HTTP_BODY_DEADLINE_SEC
            buf = bytearray()
            while len(buf) < length:
                remaining = deadline - time.monotonic()
                if remaining <= 0.0:
                    return None
                try:
                    self.connection.settimeout(min(HTTP_SOCKET_TIMEOUT_SEC, remaining))
                except OSError:
                    return None
                need = min(65536, length - len(buf))
                chunk = self.rfile.read1(need) if hasattr(self.rfile, "read1") else self.rfile.read(need)
                if not chunk:
                    return None
                buf.extend(chunk)
            return bytes(buf)

        def _safe_dispatch_method(self, fn) -> None:
            try:
                fn()
            except (TimeoutError, BrokenPipeError, ConnectionResetError, OSError):
                return
            except Exception:
                self._send_json(
                    HTTPStatus.INTERNAL_SERVER_ERROR,
                    {"error": "internal_error", "message": "internal MCP HTTP error"},
                )

        def do_GET(self) -> None:  # noqa: N802
            def _run() -> None:
                sess = self._validate_request_security()
                if sess is None:
                    return
                if self.path == "/health":
                    self._send_json(
                        HTTPStatus.OK,
                        {"ok": True, "transport": "streamable-http", "bind": LOOPBACK_HOST},
                        session_id=sess,
                    )
                    return
                if self.path == "/mcp":
                    self._send_json(
                        HTTPStatus.METHOD_NOT_ALLOWED,
                        {"error": "method_not_allowed", "message": "SSE GET stream not enabled; use POST /mcp"},
                        {"Allow": "POST, DELETE"},
                        session_id=sess,
                    )
                    return
                self._send_json(HTTPStatus.NOT_FOUND, {"error": "not_found", "message": "unknown route"}, session_id=sess)

            self._safe_dispatch_method(_run)

        def do_DELETE(self) -> None:  # noqa: N802
            def _run() -> None:
                sess = self._validate_request_security()
                if sess is None:
                    return
                if self.path != "/mcp":
                    self._send_json(HTTPStatus.NOT_FOUND, {"error": "not_found", "message": "unknown route"}, session_id=sess)
                    return
                sess_vals = self.headers.get_all("Mcp-Session-Id") or []
                if len(sess_vals) != 1:
                    self._send_json(
                        HTTPStatus.BAD_REQUEST,
                        {"error": "missing_session", "message": "Mcp-Session-Id required on DELETE /mcp"},
                    )
                    return
                req_sess = sess_vals[0]
                deleted = False
                with self.server.session_lock:
                    if req_sess.isascii() and hmac.compare_digest(
                        req_sess.encode("utf-8"), self.server.session_id.encode("utf-8")
                    ):
                        self.server.revoked_sessions.append(self.server.session_id)
                        self.server.session_id = secrets.token_hex(16)
                        deleted = True
                if not deleted:
                    self._send_json(
                        HTTPStatus.NOT_FOUND,
                        {"error": "session_not_found", "message": "unknown or already closed Mcp-Session-Id"},
                    )
                    return
                self._send_json(HTTPStatus.OK, {"ok": True, "session_closed": True})

            self._safe_dispatch_method(_run)

        def do_POST(self) -> None:  # noqa: N802
            def _run() -> None:
                sess = self._validate_request_security()
                if sess is None:
                    return
                if self.path != "/mcp":
                    self._send_json(HTTPStatus.NOT_FOUND, {"error": "not_found", "message": "unknown route"}, session_id=sess)
                    return
                if self.headers.get_all("Transfer-Encoding"):
                    self._send_json(
                        HTTPStatus.BAD_REQUEST,
                        {"error": "transfer_encoding_rejected", "message": "chunked Transfer-Encoding rejected"},
                        session_id=sess,
                    )
                    return
                ct_vals = self.headers.get_all("Content-Type") or []
                if len(ct_vals) != 1 or ct_vals[0].split(";", 1)[0].strip().lower() != "application/json":
                    self._send_json(
                        HTTPStatus.UNSUPPORTED_MEDIA_TYPE,
                        {"error": "bad_content_type", "message": "Content-Type must be application/json"},
                        session_id=sess,
                    )
                    return
                cl_vals = self.headers.get_all("Content-Length") or []
                if len(cl_vals) != 1 or not cl_vals[0].isascii() or not cl_vals[0].isdigit():
                    self._send_json(
                        HTTPStatus.BAD_REQUEST,
                        {"error": "bad_content_length", "message": "single numeric Content-Length required"},
                        session_id=sess,
                    )
                    return
                raw_cl = cl_vals[0].lstrip("0") or "0"
                if len(raw_cl) > 10:
                    self._send_json(
                        HTTPStatus.REQUEST_ENTITY_TOO_LARGE,
                        {"error": "payload_too_large", "message": f"body exceeds {MAX_REQUEST_BYTES} bytes"},
                        session_id=sess,
                    )
                    return
                try:
                    length = int(raw_cl, 10)
                except ValueError:
                    self._send_json(
                        HTTPStatus.BAD_REQUEST,
                        {"error": "bad_content_length", "message": "invalid Content-Length"},
                        session_id=sess,
                    )
                    return
                if length <= 0:
                    self._send_json(
                        HTTPStatus.BAD_REQUEST,
                        {"error": "empty_body", "message": "request body is empty"},
                        session_id=sess,
                    )
                    return
                if length > MAX_REQUEST_BYTES:
                    self._send_json(
                        HTTPStatus.REQUEST_ENTITY_TOO_LARGE,
                        {"error": "payload_too_large", "message": f"body exceeds {MAX_REQUEST_BYTES} bytes"},
                        session_id=sess,
                    )
                    return
                if not self.server.concurrency.acquire(blocking=False):
                    self._send_json(
                        HTTPStatus.SERVICE_UNAVAILABLE,
                        {"error": "server_busy", "message": "maximum concurrent requests reached"},
                        session_id=sess,
                    )
                    return
                try:
                    body = self._read_body_with_deadline(length)
                    if body is None or len(body) != length:
                        self._send_json(
                            HTTPStatus.REQUEST_TIMEOUT if body is None else HTTPStatus.BAD_REQUEST,
                            {"error": "incomplete_body", "message": "request body incomplete or timed out"},
                            session_id=sess,
                        )
                        return
                    resp = self.server.dispatcher.handle_raw_bytes(body)
                    if resp is None:
                        try:
                            self.send_response(HTTPStatus.ACCEPTED)
                            self._security_headers(session_id=sess)
                            self.send_header("Content-Length", "0")
                            self.end_headers()
                        except OSError:
                            return
                        return
                    self._send_json(HTTPStatus.OK, resp, session_id=sess)
                finally:
                    self.server.concurrency.release()

            self._safe_dispatch_method(_run)

    return McpHttpHandler


def _resolve_bearer_token() -> tuple[str, bool]:
    env_tok = os.environ.get("REPLAYFOLD_MCP_TOKEN")
    if env_tok is not None:
        if (
            len(env_tok) < MIN_TOKEN_LEN
            or not env_tok.isascii()
            or any(ord(c) <= 0x20 or ord(c) == 0x7F for c in env_tok)
        ):
            raise McpError(
                ERR_INVALID_REQUEST,
                f"REPLAYFOLD_MCP_TOKEN must be >= {MIN_TOKEN_LEN} printable non-whitespace ASCII chars",
            )
        return env_tok, False
    return secrets.token_urlsafe(32), True


def create_http_server(
    policy: ServerPolicy,
    *,
    host: str = LOOPBACK_HOST,
    port: int = 8788,
    bearer_token: str | None = None,
) -> McpHttpServer:
    validate_bind_host(host)
    if port < 0 or port > 65535:
        raise McpError(ERR_INVALID_REQUEST, "port must be in [0, 65535]")
    if bearer_token is None:
        token, _ = _resolve_bearer_token()
    else:
        if (
            len(bearer_token) < MIN_TOKEN_LEN
            or not bearer_token.isascii()
            or any(ord(c) <= 0x20 or ord(c) == 0x7F for c in bearer_token)
        ):
            raise McpError(
                ERR_INVALID_REQUEST,
                f"bearer token must be >= {MIN_TOKEN_LEN} printable non-whitespace ASCII chars",
            )
        token = bearer_token
    dispatcher = McpDispatcher(policy)
    return McpHttpServer((host, port), _make_http_handler(), dispatcher, token)


def build_policy(args: argparse.Namespace) -> ServerPolicy:
    roots = validate_roots(args.root or [])
    cli_path = Path(args.cli)
    if not cli_path.is_file():
        raise McpError(ERR_INVALID_REQUEST, f"replayfold CLI binary not found: {cli_path}")
    timeout_sec = float(args.timeout)
    if not math.isfinite(timeout_sec) or timeout_sec <= 0.0 or timeout_sec > 300.0:
        raise McpError(ERR_INVALID_REQUEST, "--timeout must be a finite value in (0, 300] seconds")
    plugin_dirs_raw = list(getattr(args, "plugin_dir", None) or [])
    plugin_dirs = tuple(r.real_path for r in validate_roots(plugin_dirs_raw)) if plugin_dirs_raw else ()
    return ServerPolicy(
        roots=roots,
        cli_bin=Path(os.path.realpath(cli_path)),
        allow_exec=bool(args.allow_exec),
        allow_write=bool(args.allow_write),
        timeout_sec=timeout_sec,
        plugin_dirs=plugin_dirs,
    )


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        prog="replayfold-mcp",
        description="Zero-dependency, security-hardened MCP server for ReplayFold",
    )
    parser.add_argument(
        "--root",
        action="append",
        help="Allowlisted workspace directory (repeatable, required)",
    )
    parser.add_argument(
        "--plugin-dir",
        action="append",
        help="Allowlisted plugin discovery directory (repeatable, optional)",
    )
    parser.add_argument("--cli", default=_default_cli_bin(), help="Path to replayfold CLI binary")
    parser.add_argument(
        "--allow-exec",
        action="store_true",
        help="Enable replayfold_replay, replayfold_minimize_fault, and replayfold_run_plugin",
    )
    parser.add_argument(
        "--allow-write",
        action="store_true",
        help="Enable writing exported formal/stitched/reduced artifacts inside --root",
    )
    parser.add_argument(
        "--timeout",
        type=float,
        default=DEFAULT_CLI_TIMEOUT_SEC,
        help="Per-CLI-call timeout in seconds (default: 30)",
    )
    parser.add_argument(
        "--http",
        action="store_true",
        help="Serve Streamable HTTP strictly on 127.0.0.1 instead of stdio",
    )
    parser.add_argument("--host", default=LOOPBACK_HOST, help="HTTP bind host (strictly 127.0.0.1)")
    parser.add_argument("--port", type=int, default=8788, help="HTTP bind port on 127.0.0.1 (0 for ephemeral)")
    args = parser.parse_args(argv)

    try:
        policy = build_policy(args)
    except McpError as exc:
        print(f"error [{exc.code}]: {exc.message}", file=sys.stderr, flush=True)
        return 2

    if args.http:
        try:
            token, generated = _resolve_bearer_token()
            server = create_http_server(policy, host=args.host, port=args.port, bearer_token=token)
        except McpError as exc:
            print(f"error [{exc.code}]: {exc.message}", file=sys.stderr, flush=True)
            return 2
        bound_port = server.server_address[1]
        print(
            f"replayfold-mcp listening at http://127.0.0.1:{bound_port}/mcp (session={server.session_id})",
            file=sys.stderr,
            flush=True,
        )
        if generated:
            print(f"REPLAYFOLD_MCP_TOKEN={token}", file=sys.stderr, flush=True)
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass
        finally:
            server.server_close()
        return 0

    if args.host != LOOPBACK_HOST:
        print("error: --host applies only to --http and must be 127.0.0.1", file=sys.stderr, flush=True)
        return 2

    dispatcher = McpDispatcher(policy)
    return serve_stdio(dispatcher)


if __name__ == "__main__":
    raise SystemExit(main())
