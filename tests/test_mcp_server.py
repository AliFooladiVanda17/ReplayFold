"""Comprehensive protocol, real-artifact, and security tests for replayfold-mcp."""

from __future__ import annotations

import http.client
import json
import os
from pathlib import Path
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import unittest
from urllib.parse import quote

REPO_ROOT = Path(__file__).resolve().parent.parent
MCP_DIR = REPO_ROOT / "mcp"
MCP_SCRIPT = MCP_DIR / "replayfold_mcp.py"
for _p in (str(MCP_DIR), str(REPO_ROOT / "tools"), str(REPO_ROOT / "tests")):
    if _p not in sys.path:
        sys.path.insert(0, _p)

import generate_studio_samples as gen  # noqa: E402
from replayfold_mcp.protocol import MAX_REQUEST_BYTES, McpDispatcher  # noqa: E402
from replayfold_mcp.security import (  # noqa: E402
    ERR_INTERNAL,
    ERR_INVALID_PARAMS,
    ERR_INVALID_REQUEST,
    ERR_METHOD_NOT_FOUND,
    ERR_NOT_FOUND,
    ERR_PARSE,
    ERR_PERMISSION_DENIED,
    ERR_TIMEOUT,
    ERR_TOO_LARGE,
    McpError,
    ServerPolicy,
    _sanitized_env,
    run_cli_json,
    validate_roots,
)
from replayfold_mcp.server import create_http_server  # noqa: E402
from test_cpg_oracle import (  # noqa: E402
    CHUNK_ACTOR_TABLE,
    CHUNK_EOF_TRAILER,
    CHUNK_EVENTS,
    crc32c,
    pack_chunk,
    pack_event,
)

CHUNK_TRACE_CTX_TABLE = 0x0005
KIND_SEND = 10
KIND_RECV = 11


def _cli_bin() -> Path:
    env_bin = os.environ.get("REPLAYFOLD_BIN")
    if env_bin:
        return Path(env_bin)
    for rel in (
        "build/win-msvc-release/replayfold.exe",
        "build/win-clang-release/replayfold.exe",
        "build/linux-gcc-release/replayfold",
        "build/macos-clang-release/replayfold",
    ):
        cand = REPO_ROOT / rel
        if cand.exists():
            return cand
    raise unittest.SkipTest("REPLAYFOLD_BIN not set and no built CLI found")


def _write_node_rftb(
    out_path: Path,
    *,
    trace_id: int,
    node_id: int,
    event_id: int,
    kind: int,
    op: str,
    origin_node: int,
    origin_event: int,
) -> None:
    hdr_wo_crc = struct.pack(
        "<4sHHHHHHIHHQQQI8x",
        b"RFTB", 1, 0, 1, 0, 64, 0, 0, 1, 0, trace_id, 1, 0, 65536,
    )
    header = hdr_wo_crc + struct.pack("<I", crc32c(hdr_wo_crc))
    actor_lbl = f"node_{node_id}".encode("utf-8")
    actor_chunk = pack_chunk(
        CHUNK_ACTOR_TABLE, 0, 1, struct.pack("<QH", node_id, len(actor_lbl)) + actor_lbl
    )
    ev = pack_event(event_id, node_id, 1, kind, op_descriptor=op)
    ev_chunk = pack_chunk(CHUNK_EVENTS, 0, 1, ev)
    # CpgTraceContextEntry wire format: event_id(8) + trace_id_hi(8) + trace_id_lo(8)
    # + origin_node_id(8) + origin_event_id(8) + hlc_packed(8) + flags(1) + reserved(7) = 56B
    ctx_payload = struct.pack(
        "<QQQQQQB7x",
        event_id, 0, 0xABCD1234, origin_node, origin_event, 1000, 1,
    )
    ctx_chunk = pack_chunk(CHUNK_TRACE_CTX_TABLE, 0, 1, ctx_payload)
    off_trailer = len(header) + len(actor_chunk) + len(ev_chunk) + len(ctx_chunk)
    trailer_payload = struct.pack("<QQQQQ4s", 1, 0, 3, 0, off_trailer, b"RFTE")
    trailer_chunk = pack_chunk(CHUNK_EOF_TRAILER, 0, 0, trailer_payload)
    out_path.write_bytes(header + actor_chunk + ev_chunk + ctx_chunk + trailer_chunk)


class _StdioMcpClient:
    def __init__(self, extra_args: list[str], root: Path, cli: Path):
        self.proc = subprocess.Popen(
            [sys.executable, str(MCP_SCRIPT), "--root", str(root), "--cli", str(cli), *extra_args],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            shell=False,
        )
        self._next_id = 1
        self.stderr_chunks: list[bytes] = []
        self._err_thread = threading.Thread(target=self._drain_err, daemon=True)
        self._err_thread.start()

    def _drain_err(self) -> None:
        assert self.proc.stderr is not None
        while True:
            data = self.proc.stderr.read(4096)
            if not data:
                break
            self.stderr_chunks.append(data)

    def send_raw(self, raw: bytes) -> None:
        assert self.proc.stdin is not None
        self.proc.stdin.write(raw + b"\n")
        self.proc.stdin.flush()

    def notify(self, method: str, params: dict | None = None) -> None:
        msg: dict[str, object] = {"jsonrpc": "2.0", "method": method}
        if params is not None:
            msg["params"] = params
        self.send_raw(json.dumps(msg, separators=(",", ":")).encode("utf-8"))

    def request(self, method: str, params: dict | None = None) -> dict:
        rid = self._next_id
        self._next_id += 1
        msg: dict[str, object] = {"jsonrpc": "2.0", "id": rid, "method": method}
        if params is not None:
            msg["params"] = params
        self.send_raw(json.dumps(msg, separators=(",", ":")).encode("utf-8"))
        return self.read_json_line()

    def read_json_line(self) -> dict:
        assert self.proc.stdout is not None
        line = self.proc.stdout.readline()
        if not line:
            err = b"".join(self.stderr_chunks).decode("utf-8", errors="replace")
            raise AssertionError(f"unexpected EOF from MCP stdout; stderr={err!r}")
        # Strictly one valid JSON object per line (zero non-JSON bytes allowed on stdout).
        decoded = line.decode("utf-8", errors="strict")
        self.assert_json_line = decoded
        return json.loads(decoded)

    def close(self) -> str:
        if self.proc.stdin is not None:
            self.proc.stdin.close()
        self.proc.wait(timeout=10.0)
        self._err_thread.join(timeout=5.0)
        if self.proc.stdout is not None:
            self.proc.stdout.close()
        if self.proc.stderr is not None:
            self.proc.stderr.close()
        return b"".join(self.stderr_chunks).decode("utf-8", errors="replace")


class TestMcpServerEndToEnd(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.cli = _cli_bin()
        cls.td = tempfile.TemporaryDirectory(prefix="rf_mcp_test_")
        cls.base = Path(cls.td.name)
        cls.root = cls.base / "workspace"
        cls.outside = cls.base / "outside"
        cls.root.mkdir()
        cls.outside.mkdir()
        gen.generate_samples(cls.root, cls.cli, large_events=131072)
        (cls.outside / "secret.rftf").write_bytes(b"SECRET")
        (cls.root / "notes.txt").write_text("not an artifact", encoding="utf-8")

        # Generate real Case B golden JSONL trace for replay/minimize tests.
        subprocess.run(
            [
                str(cls.cli),
                "generate",
                "--case",
                "dispatch",
                "--golden",
                "--out",
                str(cls.root / "case_b.jsonl"),
                "--force",
            ],
            check=True,
            capture_output=True,
        )

        # Generate 2-node distributed SEND -> RECV traces.
        _write_node_rftb(
            cls.root / "dist_sender.rftb",
            trace_id=1001,
            node_id=1001,
            event_id=1,
            kind=KIND_SEND,
            op="send_order",
            origin_node=1001,
            origin_event=1,
        )
        _write_node_rftb(
            cls.root / "dist_receiver.rftb",
            trace_id=1002,
            node_id=1002,
            event_id=1,
            kind=KIND_RECV,
            op="recv_order",
            origin_node=1001,
            origin_event=1,
        )

        # Tampered 1-byte bit-flipped bundle.
        raw_bundle = bytearray((cls.root / "bounded_queue_pass.rfbundle").read_bytes())
        raw_bundle[-8] ^= 0x01
        (cls.root / "tampered.rfbundle").write_bytes(bytes(raw_bundle))

    @classmethod
    def tearDownClass(cls) -> None:
        cls.td.cleanup()

    def test_requires_explicit_root(self) -> None:
        cp = subprocess.run(
            [sys.executable, str(MCP_SCRIPT), "--cli", str(self.cli)],
            capture_output=True,
            text=True,
            timeout=10,
        )
        self.assertEqual(cp.returncode, 2)
        self.assertEqual(cp.stdout, "")
        self.assertIn("--root", cp.stderr)

    def test_stdio_lifecycle_real_artifacts_and_read_only_gates(self) -> None:
        client = _StdioMcpClient([], self.root, self.cli)
        try:
            init = client.request(
                "initialize",
                {"protocolVersion": "2025-03-26", "capabilities": {}, "clientInfo": {"name": "test", "version": "1.0"}},
            )
            self.assertEqual(init["result"]["protocolVersion"], "2025-03-26")
            self.assertEqual(init["result"]["serverInfo"]["name"], "replayfold-mcp")

            # Notification must emit zero stdout bytes before ping response.
            client.notify("notifications/initialized")
            pong = client.request("ping")
            self.assertEqual(pong["result"], {})

            tools_resp = client.request("tools/list")
            tool_names = {t["name"] for t in tools_resp["result"]["tools"]}
            self.assertEqual(
                tool_names,
                {
                    "replayfold_list_artifacts",
                    "replayfold_trace_summary",
                    "replayfold_query_blocks",
                    "replayfold_expand_range",
                    "replayfold_check_invariants",
                    "replayfold_causal_cone",
                    "replayfold_diff_traces",
                    "replayfold_verify_bundle",
                    "replayfold_stitch_summary",
                    "replayfold_export_formal",
                    "replayfold_minimize_fault",
                    "replayfold_replay",
                    "replayfold_time_travel_step",
                    "replayfold_counterfactual",
                    "replayfold_list_plugins",
                    "replayfold_run_plugin",
                    "replayfold_parse_spec",
                    "replayfold_gate_report",
                    "replayfold_export_otel",
                },
            )

            # Resources & templates
            res_list = client.request("resources/list")
            uris = {r["uri"] for r in res_list["result"]["resources"]}
            self.assertIn("replayfold://workspace/artifacts", uris)
            tmpl = client.request("resources/templates/list")
            self.assertEqual(tmpl["result"]["resourceTemplates"][0]["uriTemplate"], "replayfold://artifact/{path}/summary")
            ws = client.request("resources/read", {"uri": "replayfold://workspace/artifacts"})
            ws_json = json.loads(ws["result"]["contents"][0]["text"])
            self.assertGreaterEqual(ws_json["count"], 5)

            art_uri = f"replayfold://artifact/{quote('bounded_queue_pass.rftf', safe='')}/summary"
            art = client.request("resources/read", {"uri": art_uri})
            art_json = json.loads(art["result"]["contents"][0]["text"])
            self.assertEqual(art_json["trace"]["event_count"], "5")

            # Prompts
            plist = client.request("prompts/list")
            pnames = {p["name"] for p in plist["result"]["prompts"]}
            self.assertEqual(
                pnames,
                {"diagnose-fault", "compare-regression", "audit-proof-bundle", "trace-distributed-incident"},
            )
            pget = client.request("prompts/get", {"name": "diagnose-fault", "arguments": {"trace": "bounded_queue_fail.rftb"}})
            self.assertIn("INCONCLUSIVE_DUE_TO_GAP", pget["result"]["messages"][0]["content"]["text"])

            # 131k-event folded trace summary, LOD blocks, and bounded range
            large_sum = client.request(
                "tools/call", {"name": "replayfold_trace_summary", "arguments": {"trace": "large_131072.rftf"}}
            )["result"]["structuredContent"]
            self.assertEqual(large_sum["trace"]["event_count"], "131072")
            self.assertEqual(large_sum["trace"]["format"], "rftf")

            blocks = client.request(
                "tools/call",
                {"name": "replayfold_query_blocks", "arguments": {"trace": "large_131072.rftf", "start_leaf": 0, "limit": 8}},
            )["result"]["structuredContent"]
            self.assertEqual(len(blocks["blocks"]), 8)

            rng = client.request(
                "tools/call",
                {"name": "replayfold_expand_range", "arguments": {"trace": "large_131072.rftf", "start": 250, "count": 16}},
            )["result"]["structuredContent"]
            self.assertEqual(rng["returned"], 16)
            self.assertTrue(rng["cross_edges_computed"])

            # Invariants: SATISFIED, VIOLATED, INCONCLUSIVE_DUE_TO_GAP, CONFLICT
            chk_pass = client.request(
                "tools/call",
                {
                    "name": "replayfold_check_invariants",
                    "arguments": {"trace": "bounded_queue_pass.rftb", "spec": "bounded_queue_spec.json", "enforce_causal_order": True},
                },
            )["result"]["structuredContent"]
            self.assertEqual(chk_pass["verdict"], "SATISFIED")

            chk_fail = client.request(
                "tools/call",
                {
                    "name": "replayfold_check_invariants",
                    "arguments": {"trace": "bounded_queue_fail.rftb", "spec": "bounded_queue_spec.json"},
                },
            )["result"]["structuredContent"]
            self.assertEqual(chk_fail["verdict"], "VIOLATED")

            chk_gap = client.request(
                "tools/call",
                {
                    "name": "replayfold_check_invariants",
                    "arguments": {"trace": "gap_inconclusive.rftb", "spec": "legacy_spec.json"},
                },
            )["result"]["structuredContent"]
            self.assertEqual(chk_gap["verdict"], "INCONCLUSIVE_DUE_TO_GAP")
            self.assertTrue(chk_gap["saw_gap"])

            chk_conflict = client.request(
                "tools/call",
                {
                    "name": "replayfold_check_invariants",
                    "arguments": {
                        "trace": "bounded_queue_fail.rftb",
                        "spec": "bounded_queue_spec.json",
                        "bundle": "bounded_queue_pass.rfbundle",
                    },
                },
            )["result"]["structuredContent"]
            self.assertEqual(chk_conflict["verdict"], "CONFLICT")

            chk_match_causal = client.request(
                "tools/call",
                {
                    "name": "replayfold_check_invariants",
                    "arguments": {
                        "trace": "bounded_queue_pass.rftb",
                        "spec": "bounded_queue_spec.json",
                        "bundle": "bounded_queue_pass.rfbundle",
                        "enforce_causal_order": True,
                    },
                },
            )["result"]["structuredContent"]
            self.assertEqual(chk_match_causal["verdict"], "SATISFIED")

            # Causal cone: violation, truncation, and gap-obscured honesty
            cone = client.request(
                "tools/call",
                {"name": "replayfold_causal_cone", "arguments": {"trace": "bounded_queue_fail.rftb", "spec": "bounded_queue_spec.json"}},
            )["result"]["structuredContent"]
            self.assertEqual(cone["verdict"], "VIOLATED")
            self.assertIn(cone["first_violating_event_id"], cone["backward_cone_ids"])

            cone_trim = client.request(
                "tools/call",
                {
                    "name": "replayfold_causal_cone",
                    "arguments": {"trace": "bounded_queue_fail.rftb", "spec": "bounded_queue_spec.json", "max_nodes": 1},
                },
            )["result"]["structuredContent"]
            self.assertTrue(cone_trim["truncated"])
            self.assertIn(cone_trim["first_violating_event_id"], cone_trim["backward_cone_ids"])

            cone_gap = client.request(
                "tools/call",
                {"name": "replayfold_causal_cone", "arguments": {"trace": "gap_inconclusive.rftb", "spec": "legacy_spec.json"}},
            )["result"]["structuredContent"]
            self.assertEqual(cone_gap["verdict"], "INCONCLUSIVE_DUE_TO_GAP")
            self.assertTrue(cone_gap["gap_obscured"])

            # Diff: identical & divergent with before/after snapshots
            diff_eq = client.request(
                "tools/call",
                {"name": "replayfold_diff_traces", "arguments": {"baseline": "bounded_queue_pass.rftf", "candidate": "bounded_queue_pass.rftf"}},
            )["result"]["structuredContent"]
            self.assertTrue(diff_eq["identical"])

            diff_neq = client.request(
                "tools/call",
                {"name": "replayfold_diff_traces", "arguments": {"baseline": "bounded_queue_pass.rftf", "candidate": "bounded_queue_fail.rftf"}},
            )["result"]["structuredContent"]
            self.assertFalse(diff_neq["identical"])
            self.assertIsNotNone(diff_neq["first_divergence"])
            self.assertGreaterEqual(len(diff_neq["first_divergence"]["baseline_events"]), 1)

            # Verify bundle: valid pass, valid fail, tampered, wrong expected root
            bv_ok = client.request(
                "tools/call",
                {"name": "replayfold_verify_bundle", "arguments": {"bundle": "bounded_queue_pass.rfbundle", "require_causal_order": True}},
            )["result"]
            self.assertFalse(bv_ok["isError"])
            self.assertTrue(bv_ok["structuredContent"]["verified"])
            self.assertEqual(bv_ok["structuredContent"]["monitor_verdict"], "SATISFIED")

            bv_tampered = client.request(
                "tools/call", {"name": "replayfold_verify_bundle", "arguments": {"bundle": "tampered.rfbundle"}}
            )["result"]
            self.assertTrue(bv_tampered["isError"])
            self.assertFalse(bv_tampered["structuredContent"]["verified"])

            bv_bad_root = client.request(
                "tools/call",
                {
                    "name": "replayfold_verify_bundle",
                    "arguments": {"bundle": "bounded_queue_pass.rfbundle", "expected_root": "0" * 64},
                },
            )["result"]
            self.assertTrue(bv_bad_root["isError"])

            # Stitch: complete pair vs missing sender gap
            st_ok = client.request(
                "tools/call",
                {"name": "replayfold_stitch_summary", "arguments": {"inputs": ["dist_sender.rftb", "dist_receiver.rftb"]}},
            )["result"]["structuredContent"]
            self.assertEqual(st_ok["stitch_status"], "COMPLETE")
            self.assertEqual(st_ok["matched_links"], 1)

            st_gap = client.request(
                "tools/call",
                {"name": "replayfold_stitch_summary", "arguments": {"inputs": ["dist_receiver.rftb"]}},
            )["result"]["structuredContent"]
            self.assertEqual(st_gap["stitch_status"], "INCONCLUSIVE_DUE_TO_GAP")
            self.assertGreaterEqual(st_gap["orphaned_recvs"], 1)

            # Formal export previews (read-only) + write denied without --allow-write
            tla = client.request(
                "tools/call",
                {"name": "replayfold_export_formal", "arguments": {"trace": "bounded_queue_fail.rftb", "format": "tla", "spec": "bounded_queue_spec.json"}},
            )["result"]["structuredContent"]
            self.assertFalse(tla["written"])
            self.assertIn("TraceSpec.tla", tla["files"])

            smt = client.request(
                "tools/call",
                {"name": "replayfold_export_formal", "arguments": {"trace": "bounded_queue_fail.rftb", "format": "smt", "spec": "bounded_queue_spec.json"}},
            )["result"]["structuredContent"]
            self.assertFalse(smt["written"])
            self.assertIn("(set-logic QF_LIA)", smt["smt2_preview"])

            write_denied = client.request(
                "tools/call",
                {
                    "name": "replayfold_export_formal",
                    "arguments": {
                        "trace": "bounded_queue_fail.rftb",
                        "format": "smt",
                        "spec": "bounded_queue_spec.json",
                        "out_path": "denied.smt2",
                    },
                },
            )
            self.assertEqual(write_denied["error"]["code"], ERR_PERMISSION_DENIED)

            # --allow-exec default deny for minimize, replay, and plugin execution
            for tool_name, targs in (
                ("replayfold_minimize_fault", {"trace": "case_b.jsonl"}),
                ("replayfold_replay", {"trace": "case_b.jsonl", "policy": "faulty"}),
                ("replayfold_run_plugin", {"plugin_id": "io.replayfold.system-telemetry", "command": "capture_snapshot"}),
            ):
                denied = client.request("tools/call", {"name": tool_name, "arguments": targs})
                self.assertEqual(denied["error"]["code"], ERR_PERMISSION_DENIED)

            plist_resp = client.request("tools/call", {"name": "replayfold_list_plugins", "arguments": {}})
            self.assertFalse(plist_resp["result"]["isError"])

            # Malformed framing & strict JSON-RPC errors; server recovers cleanly.
            client.send_raw(b"{not-json")
            self.assertEqual(client.read_json_line()["error"]["code"], ERR_PARSE)
            client.send_raw(b'{"jsonrpc":"2.0","id":99,"method":"ping","params":{"a":1,"a":2}}')
            self.assertEqual(client.read_json_line()["error"]["code"], ERR_PARSE)
            client.send_raw(b'{"jsonrpc":"2.0","id":100,"method":"ping","params":{"x":NaN}}')
            self.assertEqual(client.read_json_line()["error"]["code"], ERR_PARSE)
            client.send_raw(b'{"jsonrpc":"2.0","id":101,"method":"ping","params":{"x":Infinity}}')
            self.assertEqual(client.read_json_line()["error"]["code"], ERR_PARSE)
            client.send_raw(b'{"jsonrpc":"2.0","id":102,"method":"ping","params":{"x":1e9999}}')
            self.assertEqual(client.read_json_line()["error"]["code"], ERR_PARSE)
            client.send_raw(b'{"jsonrpc":"2.0","id":"\\ud800","method":"ping"}')
            self.assertEqual(client.read_json_line()["error"]["code"], ERR_PARSE)
            client.send_raw(('{"jsonrpc":"2.0","id":103,"method":"ping","params":{"x":' + ("9" * 5000) + "}}").encode("ascii"))
            self.assertEqual(client.read_json_line()["error"]["code"], ERR_PARSE)
            client.send_raw(b"[" * 1500 + b"]" * 1500)
            self.assertEqual(client.read_json_line()["error"]["code"], ERR_PARSE)
            client.send_raw(b"{" * 40 + b'"a":' + b"1" + b"}" * 40)
            self.assertEqual(client.read_json_line()["error"]["code"], ERR_PARSE)
            client.send_raw(b'{"jsonrpc":"2.0","id":104,"method":"ping","params":null}')
            self.assertEqual(client.read_json_line()["error"]["code"], ERR_INVALID_PARAMS)
            client.send_raw(b"\xff\xfe")
            self.assertEqual(client.read_json_line()["error"]["code"], ERR_PARSE)
            client.send_raw(b"[]")
            self.assertEqual(client.read_json_line()["error"]["code"], ERR_INVALID_REQUEST)
            # Exactly MAX_REQUEST_BYTES payload with trailing newline must NOT trigger frame-too-large
            pad = " " * (MAX_REQUEST_BYTES - len('{"jsonrpc":"2.0","id":105,"method":"ping"}'))
            client.send_raw(('{"jsonrpc":"2.0","id":105,"method":"ping"}' + pad).encode("ascii"))
            self.assertEqual(client.read_json_line()["result"], {})
            client.send_raw(b" " * (MAX_REQUEST_BYTES + 32))
            self.assertEqual(client.read_json_line()["error"]["code"], ERR_INVALID_REQUEST)
            # Confirm server stays alive & clean after adversarial frames.
            self.assertEqual(client.request("ping")["result"], {})
            self.assertEqual(client.request("does/not/exist")["error"]["code"], ERR_METHOD_NOT_FOUND)
            # trace_summary bundle cross-check detects mismatched bundle as CONFLICT
            sum_conflict = client.request(
                "tools/call",
                {
                    "name": "replayfold_trace_summary",
                    "arguments": {
                        "trace": "bounded_queue_fail.rftb",
                        "spec": "bounded_queue_spec.json",
                        "bundle": "bounded_queue_pass.rfbundle",
                    },
                },
            )["result"]["structuredContent"]
            self.assertTrue(sum_conflict["bundle_conflict"])
            self.assertEqual(sum_conflict["monitor_verdict"], "CONFLICT")
            # notifications/cancelled produces zero stdout bytes
            client.notify("notifications/cancelled", {"requestId": 105, "reason": "test"})
            self.assertEqual(client.request("ping")["result"], {})
        finally:
            stderr_out = client.close()
        self.assertEqual(client.proc.returncode, 0, stderr_out)

    def test_allow_exec_and_allow_write_opt_in(self) -> None:
        client = _StdioMcpClient(["--allow-exec"], self.root, self.cli)
        try:
            client.request("initialize", {"protocolVersion": "2025-03-26"})
            rep_faulty = client.request(
                "tools/call", {"name": "replayfold_replay", "arguments": {"trace": "case_b.jsonl", "policy": "faulty"}}
            )["result"]["structuredContent"]
            self.assertEqual(rep_faulty["exit_code"], 10)
            self.assertEqual(rep_faulty["normalized_verdict"], "TARGET_REPRODUCED")

            rep_fixed = client.request(
                "tools/call", {"name": "replayfold_replay", "arguments": {"trace": "case_b.jsonl", "policy": "fixed"}}
            )["result"]["structuredContent"]
            self.assertEqual(rep_fixed["exit_code"], 0)

            rep_svc = client.request(
                "tools/call", {"name": "replayfold_replay", "arguments": {"trace": "dist_receiver.rftb"}}
            )["result"]["structuredContent"]
            self.assertEqual(rep_svc["command"], "replay-service")
            self.assertEqual(rep_svc["normalized_verdict"], "LOADED_NO_SPEC")

            # replay-service with gap trace surfaces INCONCLUSIVE_DUE_TO_GAP
            rep_gap = client.request(
                "tools/call", {"name": "replayfold_replay", "arguments": {"trace": "gap_inconclusive.rftb"}}
            )["result"]["structuredContent"]
            self.assertEqual(rep_gap["normalized_verdict"], "INCONCLUSIVE_DUE_TO_GAP")

            # Missing spec rejected with ERR_NOT_FOUND before spawning CLI
            rep_missing_spec = client.request(
                "tools/call",
                {"name": "replayfold_replay", "arguments": {"trace": "dist_receiver.rftb", "spec": "missing_spec.json"}},
            )
            self.assertEqual(rep_missing_spec["error"]["code"], ERR_NOT_FOUND)

            # Existing malformed spec exercises HandleReplayService single-JSON error fix (M8)
            (self.root / "bad_spec.json").write_text("{not-json", encoding="utf-8")
            rep_bad_spec = client.request(
                "tools/call",
                {"name": "replayfold_replay", "arguments": {"trace": "dist_receiver.rftb", "spec": "bad_spec.json"}},
            )["result"]
            self.assertTrue(rep_bad_spec["isError"])
            self.assertEqual(rep_bad_spec["structuredContent"]["verdict"], "malformed_input")

            # replay-service with producer_crashed=1 metadata + passing spec MUST report INCONCLUSIVE_DUE_TO_GAP (M8 fix)
            crashed_path = self.root / "crashed_svc.rftb"
            hdr_wo_crc = struct.pack("<4sHHHHHHIHHQQQI8x", b"RFTB", 1, 0, 1, 0, 64, 0, 0, 1, 0, 5001, 1, 0, 65536)
            hdr = hdr_wo_crc + struct.pack("<I", crc32c(hdr_wo_crc))
            lbl = b"svc_c"
            ac = pack_chunk(CHUNK_ACTOR_TABLE, 0, 1, struct.pack("<QH", 5001, len(lbl)) + lbl)
            ev = pack_event(1, 5001, 1, 6, event_flags=1, op_descriptor="cp", snapshot_bytes=b'{"acct_a":500,"acct_b":500}')
            ec = pack_chunk(CHUNK_EVENTS, 0, 1, ev)
            k = b"producer_crashed"
            v = b"1"
            mc = pack_chunk(0x0003, 0, 1, struct.pack("<H", len(k)) + k + struct.pack("<I", len(v)) + v)
            off = len(hdr) + len(ac) + len(ec) + len(mc)
            tc = pack_chunk(CHUNK_EOF_TRAILER, 0, 0, struct.pack("<QQQQQ4s", 1, 0, 3, 0, off, b"RFTE"))
            crashed_path.write_bytes(hdr + ac + ec + mc + tc)
            rep_crashed = client.request(
                "tools/call",
                {"name": "replayfold_replay", "arguments": {"trace": "crashed_svc.rftb", "spec": "legacy_spec.json"}},
            )["result"]["structuredContent"]
            self.assertEqual(rep_crashed["normalized_verdict"], "INCONCLUSIVE_DUE_TO_GAP")

            red = client.request(
                "tools/call", {"name": "replayfold_minimize_fault", "arguments": {"trace": "case_b.jsonl", "strategy": "ddmin"}}
            )["result"]["structuredContent"]
            self.assertFalse(red["written"])
            self.assertEqual(red["verification"]["reduced_count"], 5)

            # Writing out_path still denied without --allow-write
            denied_w = client.request(
                "tools/call",
                {"name": "replayfold_minimize_fault", "arguments": {"trace": "case_b.jsonl", "out_path": "out.jsonl"}},
            )
            self.assertEqual(denied_w["error"]["code"], ERR_PERMISSION_DENIED)
        finally:
            client.close()

        # Now enable --allow-write and confirm export writes inside root without clobbering.
        client_w = _StdioMcpClient(["--allow-write"], self.root, self.cli)
        try:
            client_w.request("initialize", {"protocolVersion": "2025-03-26"})
            exp = client_w.request(
                "tools/call",
                {
                    "name": "replayfold_export_formal",
                    "arguments": {
                        "trace": "bounded_queue_pass.rftb",
                        "format": "smt",
                        "spec": "bounded_queue_spec.json",
                        "out_path": "exported.smt2",
                    },
                },
            )["result"]["structuredContent"]
            self.assertTrue(exp["written"])
            self.assertTrue((self.root / "exported.smt2").is_file())
            no_clobber = client_w.request(
                "tools/call",
                {
                    "name": "replayfold_export_formal",
                    "arguments": {
                        "trace": "bounded_queue_pass.rftb",
                        "format": "smt",
                        "spec": "bounded_queue_spec.json",
                        "out_path": "exported.smt2",
                    },
                },
            )
            self.assertEqual(no_clobber["error"]["code"], ERR_INVALID_PARAMS)
        finally:
            client_w.close()

    def test_mcp_plugin_security_and_exec(self) -> None:
        # 1. --allow-exec without explicit --plugin-dir fails closed on replayfold_run_plugin.
        client_no_pdir = _StdioMcpClient(["--allow-exec"], self.root, self.cli)
        try:
            client_no_pdir.request("initialize", {"protocolVersion": "2025-03-26"})
            r_list = client_no_pdir.request("tools/call", {"name": "replayfold_list_plugins", "arguments": {}})
            self.assertEqual(r_list["result"]["structuredContent"]["plugins"], [])
            r_run = client_no_pdir.request(
                "tools/call",
                {"name": "replayfold_run_plugin", "arguments": {"plugin_id": "io.replayfold.system-telemetry", "command": "capture_snapshot"}},
            )
            self.assertEqual(r_run["error"]["code"], ERR_PERMISSION_DENIED)
        finally:
            client_no_pdir.close()

        # 2. Explicit --plugin-dir + --allow-exec: option injection, nested args, and path traversal rejected;
        #    valid report_path inside --root and directory target_path succeed cleanly.
        pdir = self.base / "mcp_plugins"
        if pdir.exists():
            shutil.rmtree(pdir)
        pdir.mkdir()
        shutil.copytree(REPO_ROOT / "plugins" / "official" / "cppcheck", pdir / "cppcheck")
        shutil.copytree(REPO_ROOT / "plugins" / "official" / "system-telemetry", pdir / "system-telemetry")
        report_xml = self.root / "cppcheck_sample.xml"
        report_xml.write_text(
            '<?xml version="1.0"?><results version="2"><errors>'
            '<error id="uninitvar" severity="error" msg="Uninitialized"><location file="a.cpp" line="3"/></error>'
            "</errors></results>",
            encoding="utf-8",
        )
        src_dir = self.root / "src_sample"
        src_dir.mkdir(exist_ok=True)
        (src_dir / "a.cpp").write_text("int main(){return 0;}\n", encoding="utf-8")

        client_p = _StdioMcpClient(["--allow-exec", "--plugin-dir", str(pdir)], self.root, self.cli)
        try:
            client_p.request("initialize", {"protocolVersion": "2025-03-26"})
            r_inj = client_p.request(
                "tools/call",
                {"name": "replayfold_run_plugin", "arguments": {"plugin_id": "--plugin-dir", "command": "x"}},
            )
            self.assertEqual(r_inj["error"]["code"], ERR_INVALID_PARAMS)
            r_cmd_inj = client_p.request(
                "tools/call",
                {"name": "replayfold_run_plugin", "arguments": {"plugin_id": "io.replayfold.cppcheck", "command": "--config"}},
            )
            self.assertEqual(r_cmd_inj["error"]["code"], ERR_INVALID_PARAMS)
            r_nested = client_p.request(
                "tools/call",
                {
                    "name": "replayfold_run_plugin",
                    "arguments": {
                        "plugin_id": "io.replayfold.cppcheck",
                        "command": "cppcheck.import_xml",
                        "args": {"sub": {"report_path": "../secret.xml"}},
                    },
                },
            )
            self.assertEqual(r_nested["error"]["code"], ERR_INVALID_PARAMS)
            r_trav = client_p.request(
                "tools/call",
                {
                    "name": "replayfold_run_plugin",
                    "arguments": {
                        "plugin_id": "io.replayfold.cppcheck",
                        "command": "cppcheck.import_xml",
                        "args": {"input_file": "../secret.xml"},
                    },
                },
            )
            self.assertEqual(r_trav["error"]["code"], ERR_INVALID_PARAMS)

            # Valid read-only XML import via --args-file path confinement.
            r_ok = client_p.request(
                "tools/call",
                {
                    "name": "replayfold_run_plugin",
                    "arguments": {
                        "plugin_id": "io.replayfold.cppcheck",
                        "command": "cppcheck.import_xml",
                        "args": {"report_path": "cppcheck_sample.xml"},
                    },
                },
            )
            self.assertFalse(r_ok["result"]["isError"], r_ok["result"])
            self.assertEqual(r_ok["result"]["structuredContent"]["result"]["count"], 1)

            # Directory target_path inside --root works cleanly for run_cppcheck.
            r_dir = client_p.request(
                "tools/call",
                {
                    "name": "replayfold_run_plugin",
                    "arguments": {
                        "plugin_id": "io.replayfold.cppcheck",
                        "command": "run_cppcheck",
                        "args": {"target_path": "src_sample"},
                    },
                },
            )
            self.assertFalse(r_dir["result"]["isError"], r_dir["result"])
            self.assertIn("available", r_dir["result"]["structuredContent"]["result"])
        finally:
            client_p.close()

    def test_path_hardening_and_link_escape(self) -> None:
        roots = validate_roots([str(self.root)])
        disp = McpDispatcher(ServerPolicy(roots=roots, cli_bin=self.cli))
        bad_paths = [
            "../outside/secret.rftf",
            "sub/../../outside/secret.rftf",
            "%2e%2e/outside/secret.rftf",
            "%252e%252e/outside/secret.rftf",
            r"\\?\C:\Windows\win.ini",
            r"\\.\pipe\test",
            r"\\server\share\a.rftb",
            "C:/Windows/win.ini",
            "bounded_queue_pass.rftb:ads",
            "/etc/passwd",
            "~/secret.rftb",
            "CON.rftb",
            "NUL",
            "bounded_queue_pass.rftb.",
            "bad\x01.rftb",
            "notes.txt",
        ]
        for bad in bad_paths:
            resp = disp.dispatch_parsed(
                {
                    "jsonrpc": "2.0",
                    "id": 1,
                    "method": "tools/call",
                    "params": {"name": "replayfold_trace_summary", "arguments": {"trace": bad}},
                }
            )
            self.assertIn("error", resp, f"Expected rejection for {bad!r}, got {resp}")
            self.assertEqual(resp["error"]["code"], ERR_INVALID_PARAMS, f"Bad code for {bad!r}: {resp}")

        # Double-encoded resource URI rejected
        uri_resp = disp.dispatch_parsed(
            {
                "jsonrpc": "2.0",
                "id": 2,
                "method": "resources/read",
                "params": {"uri": "replayfold://artifact/%252e%252e%252foutside%252fsecret.rftf/summary"},
            }
        )
        self.assertIn("error", uri_resp)

        # Symlink or Windows NTFS junction escape rejected
        link_dir = self.root / "escape_link"
        created = False
        try:
            if os.name == "nt":
                import _winapi

                _winapi.CreateJunction(str(self.outside), str(link_dir))
                created = True
            else:
                os.symlink(str(self.outside), str(link_dir))
                created = True
        except OSError:
            created = False
        if created:
            try:
                resp = disp.dispatch_parsed(
                    {
                        "jsonrpc": "2.0",
                        "id": 3,
                        "method": "tools/call",
                        "params": {"name": "replayfold_trace_summary", "arguments": {"trace": "escape_link/secret.rftf"}},
                    }
                )
                self.assertEqual(resp["error"]["code"], ERR_PERMISSION_DENIED)
            finally:
                if os.name == "nt":
                    os.rmdir(link_dir)
                else:
                    link_dir.unlink()

    def test_http_transport_auth_host_origin_and_bounds(self) -> None:
        roots = validate_roots([str(self.root)])
        policy = ServerPolicy(roots=roots, cli_bin=self.cli)
        token = "t" * 40
        for bad_host in ("0.0.0.0", "::", "localhost"):
            with self.assertRaises(McpError):
                create_http_server(policy, host=bad_host, port=0, bearer_token=token)

        server = create_http_server(policy, host="127.0.0.1", port=0, bearer_token=token)
        port = server.server_address[1]
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            def raw_post(body: bytes, headers: list[tuple[str, str]], path: str = "/mcp", method: str = "POST") -> tuple[int, str]:
                with socket.create_connection(("127.0.0.1", port), timeout=10) as sock:
                    lines = [f"{method} {path} HTTP/1.1"]
                    for k, v in headers:
                        lines.append(f"{k}: {v}")
                    lines.append("Connection: close")
                    sock.sendall(("\r\n".join(lines) + "\r\n\r\n").encode("ascii") + body)
                    chunks = []
                    while True:
                        d = sock.recv(4096)
                        if not d:
                            break
                        chunks.append(d)
                raw = b"".join(chunks).decode("utf-8", errors="replace")
                status_line = raw.split("\r\n", 1)[0]
                return int(status_line.split(" ", 2)[1]), raw

            init_body = json.dumps({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {"protocolVersion": "2025-03-26"}}).encode("utf-8")
            base_hdrs = [
                ("Host", f"127.0.0.1:{port}"),
                ("Authorization", f"Bearer {token}"),
                ("Content-Type", "application/json"),
                ("Content-Length", str(len(init_body))),
            ]
            # Missing / wrong bearer -> 401 and MUST NOT leak Mcp-Session-Id (M4)
            st401, r401 = raw_post(init_body, [("Host", f"127.0.0.1:{port}"), ("Content-Type", "application/json"), ("Content-Length", str(len(init_body)))])
            self.assertEqual(st401, 401)
            self.assertNotIn("mcp-session-id", r401.lower())
            st401b, r401b = raw_post(init_body, [("Host", f"127.0.0.1:{port}"), ("Authorization", "Bearer " + "x" * 40), ("Content-Type", "application/json"), ("Content-Length", str(len(init_body)))])
            self.assertEqual(st401b, 401)
            self.assertNotIn("mcp-session-id", r401b.lower())
            # Spoofed/duplicate Host & Origin -> 403 and MUST NOT leak Mcp-Session-Id (M4)
            st403, r403 = raw_post(init_body, [("Host", "evil.example:80"), ("Authorization", f"Bearer {token}"), ("Content-Type", "application/json"), ("Content-Length", str(len(init_body)))])
            self.assertEqual(st403, 403)
            self.assertNotIn("mcp-session-id", r403.lower())
            self.assertEqual(raw_post(init_body, [("Host", f"localhost:{port}"), ("Authorization", f"Bearer {token}"), ("Content-Type", "application/json"), ("Content-Length", str(len(init_body)))])[0], 403)
            self.assertEqual(raw_post(init_body, [*base_hdrs, ("Host", f"127.0.0.1:{port}")])[0], 403)
            self.assertEqual(raw_post(init_body, [*base_hdrs, ("Origin", "https://evil.example")])[0], 403)
            self.assertEqual(raw_post(init_body, [*base_hdrs, ("Origin", f"http://127.0.0.1:{port}"), ("Origin", f"http://127.0.0.1:{port}")])[0], 403)
            # Chunked Transfer-Encoding -> 400, bad Content-Type -> 415, oversized/5000-digit CL -> 413, GET /mcp -> 405
            self.assertEqual(raw_post(b"0\r\n\r\n", [("Host", f"127.0.0.1:{port}"), ("Authorization", f"Bearer {token}"), ("Content-Type", "application/json"), ("Transfer-Encoding", "chunked")])[0], 400)
            self.assertEqual(raw_post(init_body, [("Host", f"127.0.0.1:{port}"), ("Authorization", f"Bearer {token}"), ("Content-Type", "text/plain"), ("Content-Length", str(len(init_body)))])[0], 415)
            self.assertEqual(raw_post(b"", [("Host", f"127.0.0.1:{port}"), ("Authorization", f"Bearer {token}"), ("Content-Type", "application/json"), ("Content-Length", str(MAX_REQUEST_BYTES + 1))])[0], 413)
            self.assertEqual(raw_post(b"", [("Host", f"127.0.0.1:{port}"), ("Authorization", f"Bearer {token}"), ("Content-Type", "application/json"), ("Content-Length", "1" * 5000)])[0], 413)
            self.assertEqual(raw_post(b"", [("Host", f"127.0.0.1:{port}"), ("Authorization", f"Bearer {token}")], path="/mcp", method="GET")[0], 405)
            # Non-ASCII Mcp-Session-Id -> clean 404 (fixed M2)
            with socket.create_connection(("127.0.0.1", port), timeout=10) as sock:
                hdr_bytes = (
                    f"POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\n"
                    f"Authorization: Bearer {token}\r\nContent-Type: application/json\r\n"
                    f"Content-Length: {len(init_body)}\r\nMcp-Session-Id: "
                ).encode("ascii") + b"\xff\xfe\r\nConnection: close\r\n\r\n" + init_body
                sock.sendall(hdr_bytes)
                resp_raw = sock.recv(4096).decode("utf-8", errors="replace")
                self.assertEqual(int(resp_raw.split(" ", 2)[1]), 404)

            # Valid initialize -> 200, notification -> 202, bad session -> 404, DELETE invalidates session (M4)
            conn = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
            try:
                conn.request("POST", "/mcp", body=init_body, headers={"Authorization": f"Bearer {token}", "Content-Type": "application/json"})
                resp = conn.getresponse()
                data = json.loads(resp.read().decode("utf-8"))
                self.assertEqual(resp.status, 200)
                self.assertEqual(data["result"]["serverInfo"]["name"], "replayfold-mcp")
                sess_id = resp.getheader("Mcp-Session-Id")
                self.assertTrue(sess_id)

                notif = json.dumps({"jsonrpc": "2.0", "method": "notifications/initialized"}).encode("utf-8")
                conn.request("POST", "/mcp", body=notif, headers={"Authorization": f"Bearer {token}", "Content-Type": "application/json", "Mcp-Session-Id": sess_id})
                resp2 = conn.getresponse()
                resp2.read()
                self.assertEqual(resp2.status, 202)

                conn.request("POST", "/mcp", body=init_body, headers={"Authorization": f"Bearer {token}", "Content-Type": "application/json", "Mcp-Session-Id": "deadbeef"})
                resp3 = conn.getresponse()
                resp3.read()
                self.assertEqual(resp3.status, 404)

                conn.request("DELETE", "/mcp", headers={"Authorization": f"Bearer {token}"})
                resp_del_missing = conn.getresponse()
                resp_del_missing.read()
                self.assertEqual(resp_del_missing.status, 400)

                conn.request("DELETE", "/mcp", headers={"Authorization": f"Bearer {token}", "Mcp-Session-Id": sess_id})
                resp4 = conn.getresponse()
                resp4.read()
                self.assertEqual(resp4.status, 200)

                # Replaying DELETE on already closed session must return 404 (no double-rotation)
                conn.request("DELETE", "/mcp", headers={"Authorization": f"Bearer {token}", "Mcp-Session-Id": sess_id})
                resp4b = conn.getresponse()
                resp4b.read()
                self.assertEqual(resp4b.status, 404)

                # Closed session must now be rejected with 404 (M4)
                conn.request("POST", "/mcp", body=init_body, headers={"Authorization": f"Bearer {token}", "Content-Type": "application/json", "Mcp-Session-Id": sess_id})
                resp5 = conn.getresponse()
                resp5.read()
                self.assertEqual(resp5.status, 404)
            finally:
                conn.close()
        finally:
            server.shutdown()
            server.server_close()
            thread.join(timeout=5.0)

    def test_subprocess_bounds_and_env_sanitization(self) -> None:
        old = os.environ.get("REPLAYFOLD_MCP_TOKEN")
        os.environ["REPLAYFOLD_MCP_TOKEN"] = "s" * 40
        try:
            self.assertNotIn("REPLAYFOLD_MCP_TOKEN", _sanitized_env())
        finally:
            if old is None:
                os.environ.pop("REPLAYFOLD_MCP_TOKEN", None)
            else:
                os.environ["REPLAYFOLD_MCP_TOKEN"] = old

        with self.assertRaises(McpError) as cm_big:
            run_cli_json(
                Path(sys.executable),
                ["-c", "print('{\"x\":\"' + 'a'*4096 + '\"}')"],
                max_stdout_bytes=512,
                timeout_sec=5.0,
            )
        self.assertEqual(cm_big.exception.code, ERR_TOO_LARGE)

        with self.assertRaises(McpError) as cm_nan:
            run_cli_json(
                Path(sys.executable),
                ["-c", "print('{\"x\":NaN}')"],
                max_stdout_bytes=4096,
                timeout_sec=5.0,
            )
        self.assertEqual(cm_nan.exception.code, ERR_INTERNAL)

        # Verify _BUSY_503_RESP Content-Length matches exact body byte length
        from replayfold_mcp.server import _BUSY_503_BODY, _BUSY_503_RESP
        self.assertIn(f"Content-Length: {len(_BUSY_503_BODY)}".encode("ascii"), _BUSY_503_RESP)
        self.assertTrue(_BUSY_503_RESP.endswith(b"\r\n\r\n" + _BUSY_503_BODY))

        # Verify replayfold_replay reports isError=True when CLI exits 3 without monitor_status
        roots = validate_roots([str(self.root)])
        from replayfold_mcp import tools as mcp_tools
        orig_run = mcp_tools.run_cli_json
        try:
            mcp_tools.run_cli_json = lambda *a, **kw: (3, {"verdict": "invalid_history"}, "bad")
            res = mcp_tools._handle_replay(
                ServerPolicy(roots=roots, cli_bin=self.cli, allow_exec=True),
                {"trace": "dist_receiver.rftb"},
            )
            self.assertTrue(res["isError"])
            self.assertEqual(res["structuredContent"]["normalized_verdict"], "INVALID_HISTORY")
        finally:
            mcp_tools.run_cli_json = orig_run

        with self.assertRaises(McpError) as cm_to:
            run_cli_json(
                Path(sys.executable),
                ["-c", "import time; time.sleep(10)"],
                max_stdout_bytes=4096,
                timeout_sec=0.25,
            )
        self.assertEqual(cm_to.exception.code, ERR_TIMEOUT)

    def test_multi_root_ambiguity_and_protocol_2025_06_18_batch_reject(self) -> None:
        r2 = self.base / "workspace2"
        r2.mkdir(exist_ok=True)
        (r2 / "bounded_queue_spec.json").write_bytes((self.root / "bounded_queue_spec.json").read_bytes())
        roots = validate_roots([str(self.root), str(r2)])
        disp = McpDispatcher(ServerPolicy(roots=roots, cli_bin=self.cli, allow_write=True))

        # Write without root_index under multi-root rejected (M6)
        w_resp = disp.dispatch_parsed(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "tools/call",
                "params": {
                    "name": "replayfold_export_formal",
                    "arguments": {
                        "trace": "bounded_queue_pass.rftb",
                        "format": "smt",
                        "spec": "bounded_queue_spec.json",
                        "out_path": "x.smt2",
                    },
                },
            }
        )
        self.assertEqual(w_resp["error"]["code"], ERR_INVALID_PARAMS)

        # Multi-root artifact URI without @root<index>/ rejected (M6)
        u_resp = disp.dispatch_parsed(
            {
                "jsonrpc": "2.0",
                "id": 2,
                "method": "resources/read",
                "params": {"uri": "replayfold://artifact/bounded_queue_pass.rftb/summary"},
            }
        )
        self.assertEqual(u_resp["error"]["code"], ERR_INVALID_PARAMS)

        # Cross-root pairing rejected (M6)
        x_resp = disp.dispatch_parsed(
            {
                "jsonrpc": "2.0",
                "id": 3,
                "method": "tools/call",
                "params": {
                    "name": "replayfold_check_invariants",
                    "arguments": {"trace": "bounded_queue_pass.rftb", "spec": "bounded_queue_spec.json"},
                },
            }
        )
        self.assertEqual(x_resp["error"]["code"], ERR_INVALID_PARAMS)

        # Protocol 2025-06-18 rejects JSON-RPC batching
        disp.dispatch_parsed({"jsonrpc": "2.0", "id": 4, "method": "initialize", "params": {"protocolVersion": "2025-06-18"}})
        b_resp = disp.dispatch_parsed([{"jsonrpc": "2.0", "id": 5, "method": "ping"}])
        self.assertEqual(b_resp["error"]["code"], ERR_INVALID_REQUEST)

        # --timeout nan rejected cleanly
        cp = subprocess.run(
            [sys.executable, str(MCP_SCRIPT), "--root", str(self.root), "--cli", str(self.cli), "--timeout", "nan"],
            capture_output=True,
            text=True,
            timeout=10,
        )
        self.assertEqual(cp.returncode, 2)


if __name__ == "__main__":
    unittest.main()
