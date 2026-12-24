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
        for route in ("/", "/studio.css", "/studio.js", "/studio_core.js"):
            st, hdrs, raw = self._get(route)
            self.assertEqual(st, 200)
            self.assertGreater(len(raw), 100)
            self.assertIn("script-src 'self'", hdrs.get("content-security-policy", ""))


if __name__ == "__main__":
    unittest.main()
