"""JSON-RPC 2.0 & MCP lifecycle dispatcher with strict framing and payload caps."""

from __future__ import annotations

from collections import deque
import json
import math
import threading
from typing import Any

from . import (
    DEFAULT_PROTOCOL_VERSION,
    SERVER_NAME,
    SUPPORTED_PROTOCOL_VERSIONS,
    __version__,
)
from .security import (
    ERR_INTERNAL,
    ERR_INVALID_PARAMS,
    ERR_INVALID_REQUEST,
    ERR_METHOD_NOT_FOUND,
    ERR_PARSE,
    ERR_TOO_LARGE,
    McpError,
    ServerPolicy,
)
from .tools import (
    PROMPTS,
    TOOLS,
    call_tool,
    get_prompt,
    list_resources,
    list_resource_templates,
    read_resource,
)

MAX_REQUEST_BYTES = 1 * 1024 * 1024
MAX_RESPONSE_BYTES = 1 * 1024 * 1024
MAX_BATCH_SIZE = 16
MAX_JSON_DEPTH = 32


def _has_surrogate(text: str) -> bool:
    for ch in text:
        code = ord(ch)
        if 0xD800 <= code <= 0xDFFF:
            return True
    return False


def _validate_json_values(value: Any, max_depth: int = MAX_JSON_DEPTH) -> None:
    """Iteratively reject deeply nested JSON, lone surrogates, and non-finite floats."""
    stack: list[tuple[Any, int]] = [(value, 0)]
    while stack:
        cur, depth = stack.pop()
        if isinstance(cur, str):
            if _has_surrogate(cur):
                raise McpError(ERR_PARSE, "lone UTF-16 surrogate rejected")
        elif isinstance(cur, float):
            if not math.isfinite(cur):
                raise McpError(ERR_PARSE, "non-finite JSON number rejected")
        elif isinstance(cur, dict):
            if depth >= max_depth:
                raise McpError(ERR_PARSE, f"JSON nesting depth exceeds {max_depth}")
            for k, v in cur.items():
                if isinstance(k, str) and _has_surrogate(k):
                    raise McpError(ERR_PARSE, "lone UTF-16 surrogate in key rejected")
                if isinstance(v, (dict, list, str, float)):
                    stack.append((v, depth + 1))
        elif isinstance(cur, list):
            if depth >= max_depth:
                raise McpError(ERR_PARSE, f"JSON nesting depth exceeds {max_depth}")
            for item in cur:
                if isinstance(item, (dict, list, str, float)):
                    stack.append((item, depth + 1))


def _prescan_json_depth(text: str, max_depth: int = MAX_JSON_DEPTH) -> None:
    """Fast linear bracket-depth guard run before json.loads to prevent stack exhaustion."""
    depth = 0
    in_string = False
    escaped = False
    for ch in text:
        if in_string:
            if escaped:
                escaped = False
            elif ch == "\\":
                escaped = True
            elif ch == '"':
                in_string = False
            continue
        if ch == '"':
            in_string = True
        elif ch == "{" or ch == "[":
            depth += 1
            if depth > max_depth:
                raise McpError(ERR_PARSE, f"JSON nesting depth exceeds {max_depth}")
        elif ch == "}" or ch == "]":
            if depth > 0:
                depth -= 1


def _reject_json_constant(token: str) -> Any:
    raise McpError(ERR_PARSE, f"non-standard JSON constant rejected: {token}")


def _reject_duplicate_keys(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
    obj: dict[str, Any] = {}
    for k, v in pairs:
        if _has_surrogate(k):
            raise McpError(ERR_PARSE, "lone UTF-16 surrogate in key rejected")
        if k in obj:
            raise McpError(ERR_PARSE, f"duplicate JSON object key rejected: {k}")
        obj[k] = v
    return obj


def _jsonrpc_error(
    req_id: Any, code: int, message: str, data: dict[str, Any] | None = None
) -> dict[str, Any]:
    err: dict[str, Any] = {"code": code, "message": message}
    if data is not None:
        err["data"] = data
    return {"jsonrpc": "2.0", "id": req_id, "error": err}


def _jsonrpc_result(req_id: Any, result: Any) -> dict[str, Any]:
    return {"jsonrpc": "2.0", "id": req_id, "result": result}


def _is_valid_id(value: Any) -> bool:
    if value is None:
        return True
    if isinstance(value, str):
        return not _has_surrogate(value)
    if isinstance(value, int) and not isinstance(value, bool):
        return True
    return False


class McpDispatcher:
    """Thread-safe MCP JSON-RPC 2.0 request dispatcher."""

    def __init__(self, policy: ServerPolicy):
        self.policy = policy
        self._lock = threading.Lock()
        self._initialized = False
        self._negotiated_version = DEFAULT_PROTOCOL_VERSION
        self._cancelled_ids: deque[tuple[str, str]] = deque(maxlen=256)

    def handle_raw_bytes(self, raw: bytes) -> bytes | None:
        """Parse and dispatch one JSON-RPC message or bounded batch.

        Returns UTF-8 encoded JSON bytes (without trailing newline), or None for
        notifications that produce no response.
        """
        if len(raw) > MAX_REQUEST_BYTES:
            return self._encode_response(
                _jsonrpc_error(None, ERR_INVALID_REQUEST, "request frame exceeds maximum size")
            )
        try:
            text = raw.decode("utf-8", errors="strict")
        except UnicodeDecodeError:
            return self._encode_response(_jsonrpc_error(None, ERR_PARSE, "invalid UTF-8"))
        try:
            _prescan_json_depth(text)
            msg = json.loads(
                text,
                parse_constant=_reject_json_constant,
                object_pairs_hook=_reject_duplicate_keys,
            )
            _validate_json_values(msg)
        except McpError as exc:
            return self._encode_response(_jsonrpc_error(None, exc.code, exc.message))
        except (json.JSONDecodeError, RecursionError, ValueError):
            return self._encode_response(_jsonrpc_error(None, ERR_PARSE, "invalid JSON"))

        resp_obj = self.dispatch_parsed(msg)
        if resp_obj is None:
            return None
        return self._encode_response(resp_obj)

    def _safe_fallback_id(self, obj: Any) -> Any:
        if not isinstance(obj, dict):
            return None
        raw_id = obj.get("id")
        if not _is_valid_id(raw_id):
            return None
        if isinstance(raw_id, str) and len(raw_id) > 256:
            return None
        if isinstance(raw_id, int) and abs(raw_id) > 10**30:
            return None
        return raw_id

    def _encode_response(self, obj: Any) -> bytes:
        try:
            encoded = json.dumps(obj, separators=(",", ":"), ensure_ascii=False).encode("utf-8")
        except (UnicodeEncodeError, ValueError, TypeError):
            fallback = _jsonrpc_error(
                self._safe_fallback_id(obj), ERR_INTERNAL, "failed to encode JSON-RPC response"
            )
            return json.dumps(fallback, separators=(",", ":"), ensure_ascii=True).encode("utf-8")
        if len(encoded) > MAX_RESPONSE_BYTES:
            fallback = _jsonrpc_error(
                self._safe_fallback_id(obj),
                ERR_TOO_LARGE,
                f"response exceeded maximum size ({MAX_RESPONSE_BYTES} bytes); narrow query bounds",
            )
            return json.dumps(fallback, separators=(",", ":"), ensure_ascii=True).encode("utf-8")
        return encoded

    def dispatch_parsed(self, msg: Any) -> Any | None:
        try:
            _validate_json_values(msg)
        except McpError as exc:
            return _jsonrpc_error(None, exc.code, exc.message)
        if isinstance(msg, list):
            with self._lock:
                neg_ver = self._negotiated_version
            if neg_ver == "2025-06-18":
                return _jsonrpc_error(
                    None,
                    ERR_INVALID_REQUEST,
                    "JSON-RPC batching is not supported in protocolVersion 2025-06-18",
                )
            if len(msg) == 0 or len(msg) > MAX_BATCH_SIZE:
                return _jsonrpc_error(
                    None,
                    ERR_INVALID_REQUEST,
                    f"batch size must be in [1, {MAX_BATCH_SIZE}]",
                )
            responses: list[dict[str, Any]] = []
            for item in msg:
                r = self._dispatch_single(item)
                if r is not None:
                    responses.append(r)
            return responses if responses else None
        return self._dispatch_single(msg)

    def _dispatch_single(self, msg: Any) -> dict[str, Any] | None:
        if not isinstance(msg, dict):
            return _jsonrpc_error(None, ERR_INVALID_REQUEST, "request must be a JSON object")
        if msg.get("jsonrpc") != "2.0":
            raw_id = msg.get("id") if _is_valid_id(msg.get("id")) else None
            return _jsonrpc_error(raw_id, ERR_INVALID_REQUEST, "jsonrpc must be '2.0'")

        has_id = "id" in msg
        req_id = msg.get("id")
        if has_id and not _is_valid_id(req_id):
            return _jsonrpc_error(None, ERR_INVALID_REQUEST, "invalid request id type")

        method = msg.get("method")
        if not isinstance(method, str) or not method:
            return _jsonrpc_error(req_id if has_id else None, ERR_INVALID_REQUEST, "missing method")

        if "params" in msg:
            params = msg["params"]
            if not isinstance(params, dict):
                if not has_id:
                    return None
                return _jsonrpc_error(req_id, ERR_INVALID_PARAMS, "params must be a JSON object")
        else:
            params = {}

        # Notifications (no id) never receive a JSON-RPC response.
        if not has_id:
            if method == "notifications/initialized":
                with self._lock:
                    self._initialized = True
            elif method == "notifications/cancelled":
                cid = params.get("requestId")
                if _is_valid_id(cid) and cid is not None:
                    with self._lock:
                        self._cancelled_ids.append((type(cid).__name__, str(cid)))
            return None

        try:
            result = self._route_request(method, params)
            return _jsonrpc_result(req_id, result)
        except McpError as exc:
            return _jsonrpc_error(req_id, exc.code, exc.message, exc.data)
        except Exception:
            return _jsonrpc_error(req_id, ERR_INTERNAL, "internal MCP server error")

    def _route_request(self, method: str, params: dict[str, Any]) -> dict[str, Any]:
        if method == "initialize":
            req_ver = params.get("protocolVersion")
            if req_ver is not None and not isinstance(req_ver, str):
                raise McpError(ERR_INVALID_PARAMS, "protocolVersion must be a string")
            chosen = req_ver if req_ver in SUPPORTED_PROTOCOL_VERSIONS else DEFAULT_PROTOCOL_VERSION
            with self._lock:
                self._negotiated_version = chosen
            return {
                "protocolVersion": chosen,
                "capabilities": {
                    "tools": {"listChanged": False},
                    "resources": {"subscribe": False, "listChanged": False},
                    "prompts": {"listChanged": False},
                },
                "serverInfo": {
                    "name": SERVER_NAME,
                    "version": __version__,
                },
                "instructions": (
                    "ReplayFold MCP provides read-only, bounded inspection of CPG traces, "
                    "folded RFTF files, MonitorSpec v1 verdicts, causal cones, Merkle diffs, "
                    "and tamper-evident .rfbundle v1 proof certificates. Always report "
                    "INCONCLUSIVE_DUE_TO_GAP, truncation, and lossy flags honestly. "
                    "replayfold_minimize_fault and replayfold_replay require --allow-exec; "
                    "file writes require --allow-write."
                ),
            }

        if method == "ping":
            return {}

        if method == "tools/list":
            return {"tools": TOOLS}

        if method == "tools/call":
            name = params.get("name")
            if not isinstance(name, str) or not name:
                raise McpError(ERR_INVALID_PARAMS, "tools/call requires a string 'name'")
            arguments = params.get("arguments")
            if arguments is None:
                arguments = {}
            elif not isinstance(arguments, dict):
                raise McpError(ERR_INVALID_PARAMS, "tools/call 'arguments' must be an object")
            return call_tool(self.policy, name, arguments)

        if method == "resources/list":
            return {"resources": list_resources(self.policy)}

        if method == "resources/templates/list":
            return {"resourceTemplates": list_resource_templates()}

        if method == "resources/read":
            uri = params.get("uri")
            if not isinstance(uri, str) or not uri:
                raise McpError(ERR_INVALID_PARAMS, "resources/read requires a string 'uri'")
            return {"contents": read_resource(self.policy, uri)}

        if method == "prompts/list":
            return {"prompts": PROMPTS}

        if method == "prompts/get":
            name = params.get("name")
            if not isinstance(name, str) or not name:
                raise McpError(ERR_INVALID_PARAMS, "prompts/get requires a string 'name'")
            arguments = params.get("arguments")
            if arguments is None:
                arguments = {}
            elif not isinstance(arguments, dict):
                raise McpError(ERR_INVALID_PARAMS, "prompts/get 'arguments' must be an object")
            return get_prompt(self.policy, name, arguments)

        raise McpError(ERR_METHOD_NOT_FOUND, f"method not found: {method}")
