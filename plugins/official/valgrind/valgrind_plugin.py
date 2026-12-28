#!/usr/bin/env python3
"""Official ReplayFold Valgrind JSON-RPC 2.0 plugin (io.replayfold.valgrind)."""

from __future__ import annotations

import ctypes
import json
import os
from pathlib import Path
import shutil
import stat
import subprocess
import sys
import tempfile
import threading
import xml.parsers.expat as expat

MAX_XML_BYTES = 16 * 1024 * 1024
MAX_STDIO_BYTES = 64 * 1024
MAX_FINDINGS = 1024
MAX_FRAMES_PER_ERROR = 16
MAX_XML_DEPTH = 32
MAX_XML_ELEMENTS = 50000
ALLOWED_TOOLS = {"memcheck", "helgrind", "drd"}
_FILE_ATTRIBUTE_REPARSE_POINT = 0x0400


class _XmlNode:
    __slots__ = ("tag", "children", "text_parts")

    def __init__(self, tag: str) -> None:
        self.tag = tag
        self.children: list[_XmlNode] = []
        self.text_parts: list[str] = []

    def text(self) -> str:
        return "".join(self.text_parts).strip()

    def find(self, tag: str) -> _XmlNode | None:
        return next((c for c in self.children if c.tag == tag), None)

    def findtext(self, tag: str) -> str:
        child = self.find(tag)
        return child.text() if child is not None else ""


def _parse_xml_strict(xml_text: str) -> _XmlNode:
    encoded = xml_text.encode("utf-8")
    if len(encoded) > MAX_XML_BYTES:
        raise ValueError("Valgrind XML exceeds 16 MiB cap")
    root_holder: list[_XmlNode] = []
    stack: list[_XmlNode] = []
    elem_count = 0

    def reject_dtd(*_args: object) -> None:
        raise ValueError("XML DTD/entity declarations are rejected (XXE defense)")

    def on_start(name: str, _attrs: dict[str, str]) -> None:
        nonlocal elem_count
        elem_count += 1
        if elem_count > MAX_XML_ELEMENTS:
            raise ValueError("XML exceeds maximum element count")
        if len(stack) >= MAX_XML_DEPTH:
            raise ValueError("XML exceeds maximum nesting depth")
        node = _XmlNode(name)
        if stack:
            stack[-1].children.append(node)
        else:
            root_holder.append(node)
        stack.append(node)

    def on_end(_name: str) -> None:
        if stack:
            stack.pop()

    def on_data(data: str) -> None:
        if stack:
            stack[-1].text_parts.append(data)

    parser = expat.ParserCreate("UTF-8")
    parser.SetParamEntityParsing(expat.XML_PARAM_ENTITY_PARSING_NEVER)
    parser.StartDoctypeDeclHandler = reject_dtd
    parser.EntityDeclHandler = reject_dtd
    parser.UnparsedEntityDeclHandler = reject_dtd
    parser.NotationDeclHandler = reject_dtd
    parser.ExternalEntityRefHandler = lambda *_a: (_ for _ in ()).throw(
        ValueError("External XML entities are rejected")
    )
    parser.StartElementHandler = on_start
    parser.EndElementHandler = on_end
    parser.CharacterDataHandler = on_data
    parser.Parse(encoded, True)
    if not root_holder:
        raise ValueError("XML document is empty")
    return root_holder[0]


def _parse_nonneg_int(val: str) -> int:
    return int(val) if val and val.isascii() and val.isdigit() and len(val) <= 10 else 0


def parse_valgrind_xml(xml_text: str) -> dict[str, object]:
    root = _parse_xml_strict(xml_text)
    if root.tag != "valgrindoutput":
        raise ValueError(f"expected <valgrindoutput> root element, got <{root.tag}>")
    tool = root.findtext("tool")
    protocol = root.findtext("protocolversion")
    findings: list[dict[str, object]] = []
    truncated = False
    for err in root.children:
        if err.tag != "error":
            continue
        if len(findings) >= MAX_FINDINGS:
            truncated = True
            break
        tid_s = err.findtext("tid")
        kind = err.findtext("kind") or "Unknown"
        what = err.findtext("what")
        if not what:
            xwhat = err.find("xwhat")
            if xwhat is not None:
                what = xwhat.findtext("text")
        frames: list[dict[str, object]] = []
        stack_el = err.find("stack")
        if stack_el is not None:
            for fr in stack_el.children:
                if fr.tag != "frame":
                    continue
                if len(frames) >= MAX_FRAMES_PER_ERROR:
                    break
                frames.append(
                    {
                        "fn": fr.findtext("fn"),
                        "dir": fr.findtext("dir"),
                        "file": fr.findtext("file"),
                        "line": _parse_nonneg_int(fr.findtext("line")),
                    }
                )
        primary = frames[0] if frames else {"fn": "", "file": "", "line": 0}
        findings.append(
            {
                "unique": err.findtext("unique"),
                "tid": _parse_nonneg_int(tid_s),
                "kind": kind,
                "what": what,
                "file": primary["file"],
                "line": primary["line"],
                "fn": primary["fn"],
                "frames": frames,
            }
        )
    return {
        "plugin": "io.replayfold.valgrind",
        "format": "valgrind_xml",
        "tool": tool,
        "protocol_version": protocol,
        "count": len(findings),
        "truncated": truncated,
        "findings": findings,
    }


def _check_not_reparse_win32(path_str: str) -> None:
    if os.name != "nt":
        return
    from ctypes import wintypes

    k32 = ctypes.WinDLL("kernel32", use_last_error=True, winmode=0x00000800)
    k32.GetFileAttributesW.argtypes = [wintypes.LPCWSTR]
    k32.GetFileAttributesW.restype = wintypes.DWORD
    attrs = k32.GetFileAttributesW(path_str)
    if attrs == 0xFFFFFFFF:
        raise ValueError("path does not exist or cannot be inspected")
    if attrs & _FILE_ATTRIBUTE_REPARSE_POINT:
        raise ValueError("reparse points/junctions are rejected")


def _read_regular_utf8(path_str: str) -> str:
    if not path_str or any(ord(ch) < 0x20 or ord(ch) == 0x7F for ch in path_str):
        raise ValueError("report_path contains invalid characters")
    _check_not_reparse_win32(path_str)
    flags = os.O_RDONLY | getattr(os, "O_BINARY", 0)
    flags |= getattr(os, "O_NOFOLLOW", 0)
    flags |= getattr(os, "O_NONBLOCK", 0)
    flags |= getattr(os, "O_CLOEXEC", 0)
    fd = os.open(path_str, flags)
    try:
        st = os.fstat(fd)
        if not stat.S_ISREG(st.st_mode):
            raise ValueError("report_path must be a regular non-symlink file")
        if st.st_size > MAX_XML_BYTES:
            raise ValueError("report_path exceeds 16 MiB cap")
        chunks: list[bytes] = []
        total = 0
        while True:
            chunk = os.read(fd, 65536)
            if not chunk:
                break
            total += len(chunk)
            if total > MAX_XML_BYTES:
                raise ValueError("report_path exceeds 16 MiB cap")
            chunks.append(chunk)
        return b"".join(chunks).decode("utf-8", errors="strict")
    finally:
        os.close(fd)


def _run_bounded(argv: list[str], timeout_s: float) -> tuple[int, str, str]:
    proc = subprocess.Popen(
        argv,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        shell=False,
    )
    out_buf = bytearray()
    err_buf = bytearray()
    overflow = [False]

    def drain(stream: object, dst: bytearray, cap: int) -> None:
        while True:
            chunk = stream.read(16384)  # type: ignore[union-attr]
            if not chunk:
                break
            if len(dst) + len(chunk) > cap:
                overflow[0] = True
                try:
                    proc.kill()
                except OSError:
                    pass
                break
            dst.extend(chunk)

    t_out = threading.Thread(target=drain, args=(proc.stdout, out_buf, MAX_STDIO_BYTES), daemon=True)
    t_err = threading.Thread(target=drain, args=(proc.stderr, err_buf, MAX_STDIO_BYTES), daemon=True)
    t_out.start()
    t_err.start()
    try:
        rc = proc.wait(timeout=timeout_s)
    except subprocess.TimeoutExpired:
        proc.kill()
        if proc.stdout:
            proc.stdout.close()
        if proc.stderr:
            proc.stderr.close()
        proc.wait(timeout=5.0)
        t_out.join(timeout=2.0)
        t_err.join(timeout=2.0)
        raise TimeoutError("valgrind exceeded timeout")
    t_out.join(timeout=5.0)
    t_err.join(timeout=5.0)
    if overflow[0]:
        raise ValueError("valgrind output exceeded safety cap")
    return rc, out_buf.decode("utf-8", errors="replace"), err_buf.decode("utf-8", errors="replace")


def _validate_binary_path(binary: str) -> str:
    if not binary or binary.startswith("-") or any(ord(ch) < 0x20 or ord(ch) == 0x7F for ch in binary):
        raise ValueError("binary_path must not be empty, start with '-', or contain control chars")
    _check_not_reparse_win32(binary)
    st = os.lstat(binary)
    if stat.S_ISLNK(st.st_mode) or not stat.S_ISREG(st.st_mode):
        raise ValueError("binary_path must be a real regular non-symlink file")
    return str(Path(binary).resolve(strict=True))


def handle(command: str, args: dict[str, object], granted: list[str]) -> dict[str, object]:
    if command == "valgrind.import_xml":
        if "read_trace" not in granted:
            raise PermissionError("missing read_trace capability")
        if "xml_text" in args and isinstance(args["xml_text"], str):
            return parse_valgrind_xml(args["xml_text"])
        if "report_path" in args and isinstance(args["report_path"], str):
            return parse_valgrind_xml(_read_regular_utf8(args["report_path"]))
        raise ValueError("valgrind.import_xml requires 'xml_text' or 'report_path'")

    if command == "run_valgrind":
        if "run_external_tool" not in granted:
            raise PermissionError("missing run_external_tool capability")
        tool = str(args.get("tool", "memcheck")).lower()
        if tool not in ALLOWED_TOOLS:
            raise ValueError(f"unsupported valgrind tool: {tool}")
        binary = args.get("binary_path")
        if not isinstance(binary, str):
            raise ValueError("run_valgrind requires non-empty 'binary_path'")
        exe = shutil.which("valgrind")
        if not exe:
            if not binary or binary.startswith("-") or any(ord(ch) < 0x20 or ord(ch) == 0x7F for ch in binary):
                raise ValueError("binary_path must not be empty, start with '-', or contain control chars")
            return {
                "plugin": "io.replayfold.valgrind",
                "available": False,
                "reason": "valgrind not available on this host",
                "findings": [],
            }
        safe_bin = _validate_binary_path(binary)
        with tempfile.TemporaryDirectory(prefix="rf_vg_") as td:
            xml_out = Path(td) / "vg.xml"
            rc, _out_s, err_s = _run_bounded(
                [exe, f"--tool={tool}", "--xml=yes", f"--xml-file={xml_out}", "--", safe_bin],
                25.0,
            )
            if xml_out.is_file():
                parsed = parse_valgrind_xml(_read_regular_utf8(str(xml_out)))
                parsed["available"] = True
                parsed["exit_code"] = rc
                return parsed
            return {
                "plugin": "io.replayfold.valgrind",
                "available": True,
                "exit_code": rc,
                "count": 0,
                "findings": [],
                "stderr": err_s[:1024],
            }

    raise KeyError(f"unknown command: {command}")


def main() -> int:
    line = sys.stdin.readline()
    if not line:
        return 0
    req_id = None
    try:
        req = json.loads(line)
        req_id = req.get("id")
        if req.get("jsonrpc") != "2.0" or req.get("method") != "plugin/run":
            raise ValueError("unsupported JSON-RPC request")
        params = req.get("params")
        if not isinstance(params, dict):
            raise ValueError("params must be an object")
        cmd = str(params.get("command", ""))
        args = params["args"] if "args" in params else {}
        granted = params.get("granted_capabilities", [])
        if not isinstance(args, dict) or not isinstance(granted, list):
            raise ValueError("params.args must be an object and granted_capabilities must be a list")
        result = handle(cmd, args, granted)
        sys.stdout.write(json.dumps({"jsonrpc": "2.0", "id": req_id, "result": result}, separators=(",", ":")) + "\n")
        sys.stdout.flush()
        return 0
    except PermissionError as exc:
        code, msg = -32001, str(exc)
    except Exception as exc:
        code, msg = -32602, str(exc)
    sys.stdout.write(json.dumps({"jsonrpc": "2.0", "id": req_id, "error": {"code": code, "message": msg}}, separators=(",", ":")) + "\n")
    sys.stdout.flush()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
