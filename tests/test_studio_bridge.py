"""Tests for ReplayFold Studio C++ query endpoints and hardened 127.0.0.1 HTTP bridge."""

from __future__ import annotations

import http.client
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
import unittest

REPO_ROOT = Path(__file__).resolve().parent.parent
if str(REPO_ROOT / "tools") not in sys.path:
    sys.path.insert(0, str(REPO_ROOT / "tools"))

import generate_studio_samples as gen  # noqa: E402
import studio_server  # noqa: E402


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


class TestStudioBridgeAndSecurity(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.cli = _cli_bin()
        cls.td = tempfile.TemporaryDirectory(prefix="rf_studio_test_")
        cls.root = Path(cls.td.name)
        gen.generate_samples(cls.root, cls.cli, large_events=8192)
        cls.server = studio_server.create_server(cls.root, cls.cli, "127.0.0.1", 0)
        cls.port = cls.server.server_address[1]
        cls.thread = threading.Thread(target=cls.server.serve_forever, daemon=True)
        cls.thread.start()

    @classmethod
    def tearDownClass(cls) -> None:
        cls.server.shutdown()
        cls.server.server_close()
        cls.thread.join(timeout=5.0)
        cls.td.cleanup()

    def _get(self, path: str, headers: dict[str, str] | None = None) -> tuple[int, dict[str, str], bytes]:
        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=15)
        try:
            conn.request("GET", path, headers=headers or {})
            resp = conn.getresponse()
            body = resp.read()
            hdrs = {k.lower(): v for k, v in resp.getheaders()}
            return resp.status, hdrs, body
        finally:
            conn.close()

    def test_rejects_non_loopback_bind(self) -> None:
        for bad_host in ("0.0.0.0", "::", "localhost"):
            with self.assertRaises(studio_server.BridgeError):
                studio_server.create_server(self.root, self.cli, bad_host, 0)

    def _raw_get_with_headers(self, path: str, raw_headers: list[tuple[str, str]]) -> int:
        import socket

        with socket.create_connection(("127.0.0.1", self.port), timeout=10) as sock:
            lines = [f"GET {path} HTTP/1.1"]
            for k, v in raw_headers:
                lines.append(f"{k}: {v}")
            lines.append("Connection: close")
            sock.sendall(("\r\n".join(lines) + "\r\n\r\n").encode("ascii"))
            data = sock.recv(4096).decode("latin1", errors="replace")
        return int(data.split(" ", 2)[1])

    def test_security_headers_host_origin_and_traversal(self) -> None:
        st, hdrs, body = self._get("/api/health")
        self.assertEqual(st, 200)
        self.assertEqual(hdrs.get("x-content-type-options"), "nosniff")
        self.assertEqual(hdrs.get("x-frame-options"), "DENY")
        self.assertNotIn("access-control-allow-origin", hdrs)
        self.assertNotIn("unsafe-inline", hdrs.get("content-security-policy", ""))
        self.assertEqual(json.loads(body)["bind"], "127.0.0.1")

        # DNS-rebinding & localhost Host headers blocked, duplicate Host/Origin blocked
        for bad_hdr in (
            {"Host": "evil.example:80"},
            {"Host": f"localhost:{self.port}"},
            {"Origin": "https://evil.example"},
            {"Origin": f"http://localhost:{self.port}"},
        ):
            st, _, _ = self._get("/api/health", headers=bad_hdr)
            self.assertEqual(st, 403, f"Expected 403 for {bad_hdr}, got {st}")

        self.assertEqual(
            self._raw_get_with_headers(
                "/api/health",
                [("Host", f"127.0.0.1:{self.port}"), ("Host", f"127.0.0.1:{self.port}")],
            ),
            403,
        )
        self.assertEqual(
            self._raw_get_with_headers(
                "/api/health",
                [
                    ("Host", f"127.0.0.1:{self.port}"),
                    ("Origin", f"http://127.0.0.1:{self.port}"),
                    ("Origin", f"http://127.0.0.1:{self.port}"),
                ],
            ),
            403,
        )

        # Traversal, encoded/double-encoded traversal, Windows backslash/drive/UNC,
        # control chars, disallowed ext, duplicate/invalid params -> strict 400/403 (never 404).
        for bad in (
            "/api/blocks?trace=../secret.rftf",
            "/api/blocks?trace=%2e%2e/secret.rftf",
            "/api/blocks?trace=%252e%252e/secret.rftf",
            "/api/blocks?trace=a%5cb.rftf",
            "/api/blocks?trace=C:/Windows/win.ini",
            "/api/blocks?trace=//server/share/x.rftf",
            "/api/blocks?trace=/etc/passwd",
            "/api/blocks?trace=stream:ads.rftf",
            "/api/blocks?trace=bad%01.rftf",
            "/api/blocks?trace=bounded_queue_spec.json",
            "/api/blocks?trace=bounded_queue_pass.rftf&limit=9999",
            "/api/blocks?trace=bounded_queue_pass.rftf&trace=bounded_queue_fail.rftf",
            "/api/range?trace=bounded_queue_pass.rftf&count=9999",
            "/api/range?trace=bounded_queue_pass.rftf&start=notanint",
            "/api/summary?trace=bounded_queue_pass.rftf&enforce_causal_order=true",
        ):
            st, _, _ = self._get(bad)
            self.assertIn(st, (400, 403), f"Expected 400/403 for {bad}, got {st}")

        st, _, _ = self._get("/api/artifacts/" + ("a" * 2100))
        self.assertEqual(st, 414)

        # Favicon returns 204 with security headers (zero console 404 noise)
        st, hdrs, _ = self._get("/favicon.ico")
        self.assertEqual(st, 204)
        self.assertEqual(hdrs.get("x-content-type-options"), "nosniff")

        # Streaming stdout cap & timeout enforcement in run_cli_json
        with self.assertRaises(studio_server.BridgeError) as cm_big:
            studio_server.run_cli_json(
                Path(sys.executable),
                ["-c", "print('{\"x\":\"' + 'a'*4096 + '\"}')"],
                max_stdout_bytes=512,
                timeout_sec=5.0,
            )
        self.assertEqual(cm_big.exception.code, "response_too_large")
        with self.assertRaises(studio_server.BridgeError) as cm_to:
            studio_server.run_cli_json(
                Path(sys.executable),
                ["-c", "import time; time.sleep(5)"],
                max_stdout_bytes=4096,
                timeout_sec=0.2,
            )
        self.assertEqual(cm_to.exception.code, "cli_timeout")

        # Tampered proof bundle rejected cleanly with 422
        tampered = self.root / "tampered.rfbundle"
        raw_b = bytearray((self.root / "bounded_queue_pass.rfbundle").read_bytes())
        raw_b[len(raw_b) // 2] ^= 0x01
        tampered.write_bytes(bytes(raw_b))
        try:
            st, _, body = self._get("/api/bundle?bundle=tampered.rfbundle")
            self.assertEqual(st, 422)
            self.assertIn("diagnostic", json.loads(body))
        finally:
            tampered.unlink(missing_ok=True)

        # Symlink rejection (when OS allows creating symlinks without elevation)
        link = self.root / "link_pass.rftf"
        try:
            os.symlink(self.root / "bounded_queue_pass.rftf", link)
        except OSError:
            pass
        else:
            try:
                st, _, _ = self._get("/api/blocks?trace=link_pass.rftf")
                self.assertEqual(st, 403)
            finally:
                link.unlink(missing_ok=True)

    def test_real_bounded_queue_legacy_gap_diff_and_lod_endpoints(self) -> None:
        st, _, body = self._get("/api/artifacts")
        self.assertEqual(st, 200)
        paths = {a["path"] for a in json.loads(body)["artifacts"]}
        self.assertIn("bounded_queue_pass.rfbundle", paths)
        self.assertIn("bounded_queue_fail.rfbundle", paths)
        self.assertIn("legacy_fault.rfbundle", paths)
        self.assertIn("large_8192.rftf", paths)

        # Passing bounded queue bundle + trace
        st, _, body = self._get(
            "/api/summary?trace=bounded_queue_pass.rftf&spec=bounded_queue_spec.json&bundle=bounded_queue_pass.rfbundle"
        )
        self.assertEqual(st, 200)
        jpass = json.loads(body)
        self.assertEqual(jpass["monitor"]["status"], "satisfied")
        self.assertTrue(jpass["bundle"]["verified"])
        self.assertTrue(jpass["bundle"]["has_tla"])
        self.assertTrue(jpass["bundle"]["has_smt"])
        self.assertIn("---- MODULE", jpass["bundle"]["tla_preview"])
        self.assertIn("set-logic QF_LIA", jpass["bundle"]["smt_preview"])

        # Failing bounded queue: exact violation + backward causal cone
        st, _, body = self._get(
            "/api/summary?trace=bounded_queue_fail.rftf&spec=bounded_queue_spec.json&bundle=bounded_queue_fail.rfbundle"
        )
        self.assertEqual(st, 200)
        jfail = json.loads(body)
        self.assertEqual(jfail["monitor"]["status"], "violated")
        self.assertEqual(jfail["monitor"]["first_violating_event_id"], "3")
        self.assertEqual(jfail["monitor"]["backward_cone_ids"], ["1", "2", "3"])

        # Gap-obscured inconclusive trace MUST report inconclusive_due_to_gap
        st, _, body = self._get(
            "/api/summary?trace=gap_inconclusive.rftb&spec=legacy_spec.json"
        )
        self.assertEqual(st, 200)
        jgap = json.loads(body)
        self.assertEqual(jgap["monitor"]["status"], "inconclusive_due_to_gap")
        self.assertTrue(jgap["monitor"]["saw_gap"])
        self.assertTrue(jgap["trace"]["saw_gap"])

        # Legacy fault bundle verification
        st, _, body = self._get("/api/bundle?bundle=legacy_fault.rfbundle")
        self.assertEqual(st, 200)
        jleg = json.loads(body)["bundle"]
        self.assertEqual(jleg["monitor_status"], "violated")
        self.assertEqual(jleg["first_violating_rule_id"], "total_conservation")

        # Progressive LOD blocks & range slicing on 8192-event folded trace
        st, _, body = self._get("/api/blocks?trace=large_8192.rftf&start_leaf=0&limit=4")
        self.assertEqual(st, 200)
        jblk = json.loads(body)
        self.assertEqual(jblk["event_count"], "8192")
        self.assertEqual(len(jblk["blocks"]), 2)
        self.assertEqual(jblk["blocks"][0]["start_pos"], "0")
        self.assertEqual(jblk["blocks"][1]["start_pos"], "4096")
        st, _, body = self._get("/api/range?trace=large_8192.rftf&start=4090&count=16")
        self.assertEqual(st, 200)
        jrng = json.loads(body)
        self.assertEqual(jrng["returned"], 16)
        self.assertEqual(jrng["events"][0]["pos"], "4090")
        self.assertIn("op_truncated", jrng["events"][0])
        self.assertTrue(jrng["cross_edges_computed"])

        # Merkle diff pass vs fail
        st, _, body = self._get("/api/diff?a=bounded_queue_pass.rftf&b=bounded_queue_fail.rftf")
        self.assertEqual(st, 200)
        jdiff = json.loads(body)
        self.assertFalse(jdiff["identical"])
        self.assertGreaterEqual(len(jdiff["ranges"]), 1)

        # Static assets served with strict CSP
        for route in (
            "/",
            "/tokens.css",
            "/motion.css",
            "/studio.css",
            "/dom.js",
            "/icons.js",
            "/camera.js",
            "/dock.js",
            "/studio_core.js",
            "/studio.js",
            "/brand-mark.svg",
            "/hero-causal-folds.svg",
        ):
            st, hdrs, raw = self._get(route)
            self.assertEqual(st, 200, f"Expected 200 for {route}, got {st}")
            self.assertGreater(len(raw), 50)
            self.assertIn("script-src 'self'", hdrs.get("content-security-policy", ""))
            self.assertNotIn("unsafe-inline", hdrs.get("content-security-policy", ""))


class TestWorkbenchEndpointsAndSecurity(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.cli = _cli_bin()
        cls.td = tempfile.TemporaryDirectory(prefix="rf_wb_test_")
        cls.root = Path(cls.td.name)
        gen.generate_samples(cls.root, cls.cli, large_events=256)
        cls.term_token = "unit-test-secret-token-0123456789abcdef"
        cls.srv_default = studio_server.create_server(cls.root, cls.cli, "127.0.0.1", 0)
        cls.port_default = cls.srv_default.server_address[1]
        cls.t_default = threading.Thread(target=cls.srv_default.serve_forever, daemon=True)
        cls.t_default.start()

        cls.srv_term = studio_server.create_server(
            cls.root,
            cls.cli,
            "127.0.0.1",
            0,
            enable_terminal=True,
            terminal_token=cls.term_token,
        )
        cls.port_term = cls.srv_term.server_address[1]
        cls.t_term = threading.Thread(target=cls.srv_term.serve_forever, daemon=True)
        cls.t_term.start()

    @classmethod
    def tearDownClass(cls) -> None:
        for srv, th in ((cls.srv_default, cls.t_default), (cls.srv_term, cls.t_term)):
            srv.shutdown()
            srv.server_close()
            th.join(timeout=5.0)
        cls.td.cleanup()

    def _req(
        self,
        port: int,
        method: str,
        path: str,
        body: dict[str, object] | None = None,
        headers: dict[str, str] | None = None,
    ) -> tuple[int, dict[str, str], bytes]:
        conn = http.client.HTTPConnection("127.0.0.1", port, timeout=15)
        try:
            hdrs = dict(headers or {})
            payload: bytes | None = None
            if body is not None:
                payload = json.dumps(body).encode("utf-8")
                hdrs.setdefault("Content-Type", "application/json")
            conn.request(method, path, body=payload, headers=hdrs)
            resp = conn.getresponse()
            raw = resp.read()
            rh = {k.lower(): v for k, v in resp.getheaders()}
            return resp.status, rh, raw
        finally:
            conn.close()

    def test_plugins_discovery_and_capability_gated_execution(self) -> None:
        st, _, raw = self._req(self.port_default, "GET", "/api/plugins")
        self.assertEqual(st, 200)
        plugins = json.loads(raw)["plugins"]
        ids = {p["id"] for p in plugins}
        self.assertIn("io.replayfold.cppcheck", ids)
        self.assertIn("io.replayfold.valgrind", ids)
        self.assertIn("io.replayfold.system-telemetry", ids)
        self.assertIn("io.replayfold.filesystem", ids)
        if any(
            (self.cli.parent / "plugins" / "official" / "protocol-decoder" / nm).is_file()
            for nm in ("protocol_decoder.dll", "libprotocol_decoder.so", "libprotocol_decoder.dylib")
        ):
            self.assertIn("io.replayfold.protocol-decoder", ids)

        # Missing CSRF header rejected
        st, _, _ = self._req(
            self.port_default,
            "POST",
            "/api/plugins/run",
            {"plugin_id": "io.replayfold.cppcheck", "command": "cppcheck.import_xml", "args": {}},
        )
        self.assertEqual(st, 403)

        wb_hdr = {"X-ReplayFold-Client": "workbench"}
        # Nested args, path traversal, unknown command, and external-tool execution blocked
        for payload, expected in (
            (
                {
                    "plugin_id": "io.replayfold.cppcheck",
                    "command": "cppcheck.import_xml",
                    "args": {"nested": {"bad": 1}},
                },
                400,
            ),
            (
                {
                    "plugin_id": "io.replayfold.cppcheck",
                    "command": "cppcheck.import_xml",
                    "args": {"report_path": "../secret.xml"},
                },
                400,
            ),
            (
                {
                    "plugin_id": "io.replayfold.cppcheck",
                    "command": "not.a.command",
                    "args": {},
                },
                400,
            ),
            (
                {
                    "plugin_id": "io.replayfold.cppcheck",
                    "command": "run_cppcheck",
                    "args": {"target_path": "bounded_queue_spec.json"},
                },
                403,
            ),
        ):
            st, _, _ = self._req(self.port_default, "POST", "/api/plugins/run", payload, wb_hdr)
            self.assertEqual(st, expected, f"Unexpected {st} for {payload}")

        # Safe native C99 protocol-decoder execution when built
        if "io.replayfold.protocol-decoder" in ids:
            st, _, raw = self._req(
                self.port_default,
                "POST",
                "/api/plugins/run",
                {
                    "plugin_id": "io.replayfold.protocol-decoder",
                    "command": "decode",
                    "args": {"content_type": "application/json", "text": '{"oid":7,"qty":3,"px":100}'},
                },
                wb_hdr,
            )
            self.assertEqual(st, 200, raw.decode("utf-8", errors="replace"))
            j = json.loads(raw)
            self.assertEqual(j["verdict"], "clean")
            self.assertEqual(j["result"]["format"], "json_order")

    def test_topology_and_git_endpoints(self) -> None:
        trace_name = "exchange_fault.rftb" if (self.root / "exchange_fault.rftb").is_file() else "bounded_queue_fail.rftb"
        st, _, raw = self._req(self.port_default, "GET", f"/api/topology?trace={trace_name}")
        self.assertEqual(st, 200)
        topo = json.loads(raw)
        self.assertGreaterEqual(len(topo["nodes"]), 2)
        if trace_name == "exchange_fault.rftb":
            labels = {n["label"] for n in topo["nodes"]}
            self.assertEqual(labels, {"gateway", "message_hub", "matching_core", "risk_service"})
            self.assertGreaterEqual(len(topo["edges"]), 3)

        st, _, raw = self._req(self.port_default, "GET", "/api/git/status")
        self.assertEqual(st, 200)
        self.assertTrue(json.loads(raw)["available"])

        st, _, raw = self._req(self.port_default, "GET", "/api/git/log?limit=5")
        self.assertEqual(st, 200)
        self.assertGreaterEqual(len(json.loads(raw)["commits"]), 1)

        for bad_q in ("?commit=--exec=evil", "?commit=nothex!", "?path=../secret.txt"):
            st, _, _ = self._req(self.port_default, "GET", f"/api/git/diff{bad_q}")
            self.assertIn(st, (400, 403), f"Expected 400/403 for {bad_q}, got {st}")

    def test_terminal_default_disabled_auth_streaming_concurrency_and_kill(self) -> None:
        # Default server refuses terminal execution with 403
        st, _, raw = self._req(self.port_default, "GET", "/api/terminal/status")
        self.assertEqual(st, 200)
        self.assertFalse(json.loads(raw)["enabled"])
        st, _, _ = self._req(self.port_default, "POST", "/api/terminal/exec", {"command": "echo hi"})
        self.assertEqual(st, 403)

        # Enabled server: missing/wrong/non-ASCII token -> 401; bad Origin/Host -> 403
        st, _, _ = self._req(self.port_term, "POST", "/api/terminal/exec", {"command": "echo hi"})
        self.assertEqual(st, 401)
        st, _, _ = self._req(
            self.port_term,
            "POST",
            "/api/terminal/exec",
            {"command": "echo hi"},
            {"Authorization": "Bearer wrong-token"},
        )
        self.assertEqual(st, 401)
        st, _, _ = self._req(
            self.port_term,
            "POST",
            "/api/terminal/exec",
            {"command": "echo hi"},
            {"Authorization": "Bearer \u00e9\u00f1"},
        )
        self.assertEqual(st, 401)
        # Duplicate / conflicting auth headers fail closed with 401
        st, _, _ = self._req(
            self.port_term,
            "POST",
            "/api/terminal/exec",
            {"command": "echo hi"},
            {
                "Authorization": f"Bearer {self.term_token}",
                "X-ReplayFold-Token": self.term_token,
            },
        )
        self.assertEqual(st, 401)
        # Non-finite JSON constant rejected with 400
        conn = http.client.HTTPConnection("127.0.0.1", self.port_term, timeout=10)
        try:
            conn.request(
                "POST",
                "/api/terminal/exec",
                body=b'{"command":"echo hi","x":NaN}',
                headers={
                    "Content-Type": "application/json",
                    "Authorization": f"Bearer {self.term_token}",
                },
            )
            self.assertEqual(conn.getresponse().status, 400)
        finally:
            conn.close()
        # Duplicate X-ReplayFold-Client rejected on /api/plugins/run
        import socket

        body_b = b'{"plugin_id":"io.replayfold.cppcheck","command":"cppcheck.import_xml","args":{}}'
        with socket.create_connection(("127.0.0.1", self.port_default), timeout=10) as sock:
            req = (
                "POST /api/plugins/run HTTP/1.1\r\n"
                f"Host: 127.0.0.1:{self.port_default}\r\n"
                "Content-Type: application/json\r\n"
                f"Content-Length: {len(body_b)}\r\n"
                "X-ReplayFold-Client: workbench\r\n"
                "X-ReplayFold-Client: workbench\r\n"
                "Connection: close\r\n\r\n"
            ).encode("ascii") + body_b
            sock.sendall(req)
            resp_line = sock.recv(1024).decode("latin1", errors="replace")
        self.assertEqual(int(resp_line.split(" ", 2)[1]), 403)
        # Git bundle correlation returns non-empty schema_version
        st_g, _, raw_g = self._req(
            self.port_default, "GET", "/api/git/status?bundle=bounded_queue_pass.rfbundle"
        )
        self.assertEqual(st_g, 200)
        self.assertEqual(json.loads(raw_g)["bundle_correlation"]["schema_version"], "rfbundle-v1")
        # Topology reports honest truncated boolean
        st_t, _, raw_t = self._req(self.port_default, "GET", "/api/topology?trace=bounded_queue_fail.rftb")
        self.assertEqual(st_t, 200)
        self.assertIn("truncated", json.loads(raw_t))
        self.assertFalse(json.loads(raw_t)["truncated"])
        st, _, _ = self._req(
            self.port_term,
            "POST",
            "/api/terminal/exec",
            {"command": "echo hi"},
            {"Authorization": f"Bearer {self.term_token}", "Origin": "https://evil.example"},
        )
        self.assertEqual(st, 403)

        # Valid token executes command and terminates cleanly with Connection: close
        auth_h = {"Authorization": f"Bearer {self.term_token}"}
        st, hdrs, raw = self._req(
            self.port_term,
            "POST",
            "/api/terminal/exec",
            {"command": "echo wb_term_ok"},
            auth_h,
        )
        self.assertEqual(st, 200)
        self.assertEqual(hdrs.get("content-type"), "application/x-ndjson; charset=utf-8")
        self.assertEqual(hdrs.get("connection", "").lower(), "close")
        events = [json.loads(ln) for ln in raw.decode("utf-8").splitlines() if ln.strip()]
        combined = "".join(e.get("data", "") for e in events if e.get("type") == "stdout")
        self.assertIn("wb_term_ok", combined)
        self.assertEqual(events[-1]["type"], "exit")
        self.assertEqual(events[-1]["exit_code"], 0)

        # Concurrent exec rejected with 409 Conflict, and kill endpoint terminates running tree
        sleep_cmd = "Start-Sleep -Seconds 10" if os.name == "nt" else "sleep 10"
        holder: dict[str, object] = {}

        def run_long() -> None:
            holder["res"] = self._req(
                self.port_term, "POST", "/api/terminal/exec", {"command": sleep_cmd}, auth_h
            )

        bg = threading.Thread(target=run_long, daemon=True)
        bg.start()
        import time

        for _ in range(40):
            if self.srv_term.active_term_proc is not None:
                break
            time.sleep(0.05)
        st_busy, _, _ = self._req(
            self.port_term, "POST", "/api/terminal/exec", {"command": "echo second"}, auth_h
        )
        self.assertEqual(st_busy, 409)
        st_kill, _, raw_kill = self._req(self.port_term, "POST", "/api/terminal/kill", {}, auth_h)
        self.assertEqual(st_kill, 200)
        self.assertTrue(json.loads(raw_kill)["killed"])
        bg.join(timeout=8.0)
        self.assertFalse(bg.is_alive())
        self.assertIn("res", holder)


if __name__ == "__main__":
    unittest.main()
