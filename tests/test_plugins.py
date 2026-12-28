"""Compliance, ABI export, and adversarial security tests for ReplayFold plugins."""

from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parent.parent
if str(REPO_ROOT / "tests") not in sys.path:
    sys.path.insert(0, str(REPO_ROOT / "tests"))

from test_cpg_oracle import crc32c  # noqa: E402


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


def _build_wire_exchange_hex() -> tuple[str, str]:
    # 32-byte wire32 header + 40-byte exchange payload = 72 bytes.
    raw = bytearray(72)
    raw[0] = 0x52  # 'R'
    raw[1] = (1 << 4) | 0x01  # version=1, sampled=1
    struct.pack_into("<Q", raw, 4, 0xABCDEF01)  # trace_id_lo
    struct.pack_into("<I", raw, 12, 1001)  # origin_node_id
    struct.pack_into("<Q", raw, 16, 42)  # origin_event_id
    struct.pack_into("<Q", raw, 24, (500 << 12) | 7)  # hlc
    crc = crc32c(bytes(raw[:32]))
    struct.pack_into("<H", raw, 2, crc & 0xFFFF)
    raw[32] = 1  # order_new
    raw[33] = 0  # buy
    struct.pack_into("<H", raw, 34, 0)
    struct.pack_into("<I", raw, 36, 9)  # symbol_id
    struct.pack_into("<Q", raw, 40, 1234)  # order_id
    struct.pack_into("<Q", raw, 48, 0)  # fill_id
    struct.pack_into("<q", raw, 56, 25)  # qty
    struct.pack_into("<q", raw, 64, 15000)  # price
    return bytes(raw[:32]).hex(), bytes(raw).hex()


class TestPluginsAndSecurity(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.cli = _cli_bin()
        cls.build_dir = cls.cli.parent
        cls.td = tempfile.TemporaryDirectory(prefix="rf_plugin_test_")
        cls.work = Path(cls.td.name)
        cls.plugins_root = cls.work / "plugins_root"
        cls.plugins_root.mkdir()
        # Stage all 5 official plugins into a clean discovery dir with built native DLL/SO.
        for name in ("cppcheck", "valgrind", "system-telemetry", "filesystem-trace"):
            shutil.copytree(REPO_ROOT / "plugins" / "official" / name, cls.plugins_root / name)
        pd_dst = cls.plugins_root / "protocol-decoder"
        pd_src_bin = cls.build_dir / "plugins" / "official" / "protocol-decoder"
        if not pd_src_bin.is_dir():
            raise unittest.SkipTest(f"built protocol-decoder missing at {pd_src_bin}")
        shutil.copytree(pd_src_bin, pd_dst)

    @classmethod
    def tearDownClass(cls) -> None:
        cls.td.cleanup()

    def _run_cli(self, *args: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [str(self.cli), *args],
            capture_output=True,
            text=True,
            encoding="utf-8",
            timeout=20.0,
        )

    def test_native_plugin_single_symbol_export_and_c99_header(self) -> None:
        clang = shutil.which("clang")
        if clang:
            cp = subprocess.run(
                [clang, "-std=c99", "-pedantic-errors", "-Wall", "-Wextra", "-Werror", "-x", "c", "-fsyntax-only", str(REPO_ROOT / "plugins" / "sdk" / "rf_plugin_v1.h")],
                capture_output=True,
                text=True,
            )
            self.assertEqual(cp.returncode, 0, cp.stderr)

        if os.name == "nt":
            dll = self.plugins_root / "protocol-decoder" / "protocol_decoder.dll"
            readobj = shutil.which("llvm-readobj")
            if readobj:
                cp = subprocess.run([readobj, "--coff-exports", str(dll)], capture_output=True, text=True, check=True)
                names = [
                    line.split(":", 1)[1].strip()
                    for line in cp.stdout.splitlines()
                    if line.strip().startswith("Name:")
                ]
                self.assertEqual(names, ["rf_plugin_init_v1"], f"Unexpected DLL exports: {names}")

    def test_all_five_official_plugins_end_to_end(self) -> None:
        # 1. Discovery lists all 5 official plugins cleanly with zero errors.
        lst = self._run_cli("plugin", "list", "--plugin-dir", str(self.plugins_root), "--json")
        self.assertEqual(lst.returncode, 0, lst.stderr)
        data = json.loads(lst.stdout)
        self.assertEqual(data["errors"], [])
        ids = {p["id"] for p in data["plugins"]}
        self.assertEqual(
            ids,
            {
                "io.replayfold.cppcheck",
                "io.replayfold.valgrind",
                "io.replayfold.system-telemetry",
                "io.replayfold.filesystem",
                "io.replayfold.protocol-decoder",
            },
        )

        # 2. Cppcheck XML v2 import + XXE reject + default-deny run_cppcheck without --allow-exec
        cpp_xml = (
            '<?xml version="1.0" encoding="UTF-8"?>'
            '<results version="2"><errors>'
            '<error id="nullPointer" severity="error" msg="Possible null deref" cwe="476">'
            '<location file="src/app.cpp" line="42" column="5"/></error>'
            "</errors></results>"
        )
        r_cpp = self._run_cli(
            "plugin", "run", "io.replayfold.cppcheck", "cppcheck.import_xml",
            "--plugin-dir", str(self.plugins_root),
            "--args-json", json.dumps({"xml_text": cpp_xml}), "--json",
        )
        self.assertEqual(r_cpp.returncode, 0, r_cpp.stderr)
        cpp_res = json.loads(r_cpp.stdout)["result"]
        self.assertEqual(cpp_res["count"], 1)
        self.assertEqual(cpp_res["findings"][0]["cwe"], "476")

        # XXE rejected cleanly
        xxe_xml = '<!DOCTYPE foo [<!ENTITY xxe "boom">]><results version="2"/>'
        r_xxe = self._run_cli(
            "plugin", "run", "io.replayfold.cppcheck", "cppcheck.import_xml",
            "--plugin-dir", str(self.plugins_root),
            "--args-json", json.dumps({"xml_text": xxe_xml}), "--json",
        )
        self.assertNotEqual(r_xxe.returncode, 0)

        # run_external_tool denied by default without --allow-exec
        r_denied = self._run_cli(
            "plugin", "run", "io.replayfold.cppcheck", "run_cppcheck",
            "--plugin-dir", str(self.plugins_root),
            "--args-json", json.dumps({"target_path": "."}), "--json",
        )
        self.assertNotEqual(r_denied.returncode, 0)
        self.assertIn("permission_denied", r_denied.stderr)

        # With --allow-exec, honestly runs cppcheck or reports available=false
        r_exec = self._run_cli(
            "plugin", "run", "io.replayfold.cppcheck", "run_cppcheck",
            "--plugin-dir", str(self.plugins_root),
            "--args-json", json.dumps({"target_path": "."}),
            "--allow-exec", "--json",
        )
        self.assertEqual(r_exec.returncode, 0, r_exec.stderr)
        exec_res = json.loads(r_exec.stdout)["result"]
        self.assertIn("available", exec_res)

        # 3. Valgrind XML import (Helgrind / Memcheck)
        vg_xml = (
            '<?xml version="1.0"?><valgrindoutput><protocolversion>4</protocolversion>'
            "<tool>helgrind</tool><error><unique>0x1</unique><tid>3</tid>"
            "<kind>Race</kind><xwhat><text>Possible data race</text></xwhat>"
            "<stack><frame><fn>worker</fn><file>w.cpp</file><line>17</line></frame></stack>"
            "</error></valgrindoutput>"
        )
        r_vg = self._run_cli(
            "plugin", "run", "io.replayfold.valgrind", "valgrind.import_xml",
            "--plugin-dir", str(self.plugins_root),
            "--args-json", json.dumps({"xml_text": vg_xml}), "--json",
        )
        self.assertEqual(r_vg.returncode, 0, r_vg.stderr)
        vg_res = json.loads(r_vg.stdout)["result"]
        self.assertEqual(vg_res["tool"], "helgrind")
        self.assertEqual(vg_res["findings"][0]["tid"], 3)

        # 4. System telemetry real local OS snapshot
        r_tel = self._run_cli(
            "plugin", "run", "io.replayfold.system-telemetry", "capture_snapshot",
            "--plugin-dir", str(self.plugins_root),
            "--args-json", '{"samples":2,"interval_ms":0}', "--json",
        )
        self.assertEqual(r_tel.returncode, 0, r_tel.stderr)
        tel_res = json.loads(r_tel.stdout)["result"]
        self.assertEqual(tel_res["sample_count"], 2)
        self.assertGreater(tel_res["series"][0]["rss_bytes"], 0)

        # 5. Filesystem I/O trace ingestion (JSONL)
        fs_log = (
            '{"op":"open","path":"a.db","bytes":0,"latency_us":15,"status":0,"timestamp_ns":"100","actor_id":"1"}\n'
            '{"op":"fsync","path":"a.db","bytes":4096,"latency_us":850,"status":5,"timestamp_ns":"200","actor_id":"1"}\n'
        )
        r_fs = self._run_cli(
            "plugin", "run", "io.replayfold.filesystem", "ingest_io_log",
            "--plugin-dir", str(self.plugins_root),
            "--args-json", json.dumps({"log_text": fs_log, "format": "jsonl"}), "--json",
        )
        self.assertEqual(r_fs.returncode, 0, r_fs.stderr)
        fs_res = json.loads(r_fs.stdout)["result"]
        self.assertEqual(fs_res["record_count"], 2)
        self.assertEqual(fs_res["error_count"], 1)
        self.assertEqual(fs_res["latency_us"]["max"], 850)

        # 6. Native C99 protocol-decoder (wire32, 72B exchange packet, FIX pipe-delimited)
        wire32_hex, ex_hex = _build_wire_exchange_hex()
        r_pd1 = self._run_cli(
            "plugin", "run", "io.replayfold.protocol-decoder", "decode",
            "--plugin-dir", str(self.plugins_root),
            "--args-json", json.dumps({"content_type": "application/x-replayfold-wire32", "hex": wire32_hex}), "--json",
        )
        self.assertEqual(r_pd1.returncode, 0, r_pd1.stderr)
        self.assertEqual(json.loads(r_pd1.stdout)["result"]["origin_node_id"], 1001)

        r_pd2 = self._run_cli(
            "plugin", "run", "io.replayfold.protocol-decoder", "decode",
            "--plugin-dir", str(self.plugins_root),
            "--args-json", json.dumps({"content_type": "application/x-replayfold-exchange", "hex": ex_hex}), "--json",
        )
        self.assertEqual(r_pd2.returncode, 0, r_pd2.stderr)
        self.assertEqual(json.loads(r_pd2.stdout)["result"]["msg_name"], "order_new")

        r_fix = self._run_cli(
            "plugin", "run", "io.replayfold.protocol-decoder", "decode",
            "--plugin-dir", str(self.plugins_root),
            "--args-json", json.dumps({"content_type": "application/fix", "text": "8=FIX.4.2|9=12|35=D|55=SYN|"}), "--json",
        )
        self.assertEqual(r_fix.returncode, 0, r_fix.stderr)
        self.assertEqual(json.loads(r_fix.stdout)["result"]["format"], "fix")

    def test_manifest_security_checksum_collision_and_timeout(self) -> None:
        adv_root = self.work / "adv_plugins"
        adv_root.mkdir()

        # 1. Path traversal in entrypoint rejected
        trav = adv_root / "trav"
        trav.mkdir()
        (trav / "plugin.json").write_text(json.dumps({
            "id": "io.test.trav", "name": "Trav", "version": "1.0.0", "api_version": 1,
            "runtime": "jsonrpc_process", "entrypoint": "../evil.py", "capabilities": [],
        }), encoding="utf-8")
        self.assertNotEqual(self._run_cli("plugin", "validate", str(trav)).returncode, 0)

        # 2. Undeclared command capability rejected
        ucap = adv_root / "ucap"
        ucap.mkdir()
        (ucap / "p.py").write_text("pass\n", encoding="utf-8")
        (ucap / "plugin.json").write_text(json.dumps({
            "id": "io.test.ucap", "name": "Ucap", "version": "1.0.0", "api_version": 1,
            "runtime": "jsonrpc_process", "entrypoint": "p.py", "capabilities": [],
            "ui": {"commands": [{"id": "bad", "title": "Bad", "capability": "run_external_tool"}]},
        }), encoding="utf-8")
        self.assertNotEqual(self._run_cli("plugin", "validate", str(ucap)).returncode, 0)

        # 3. SHA-256 mismatch rejected
        csum = adv_root / "csum"
        csum.mkdir()
        (csum / "p.py").write_text("print('{}')\n", encoding="utf-8")
        (csum / "plugin.json").write_text(json.dumps({
            "id": "io.test.csum", "name": "Csum", "version": "1.0.0", "api_version": 1,
            "runtime": "jsonrpc_process", "entrypoint": "p.py",
            "checksum_sha256": "0" * 64, "capabilities": ["read_trace"],
        }), encoding="utf-8")
        r_cs = self._run_cli("plugin", "validate", str(csum))
        self.assertNotEqual(r_cs.returncode, 0)
        self.assertIn("checksum_mismatch", r_cs.stderr)

        # Correct checksum passes
        good_sha = hashlib.sha256((csum / "p.py").read_bytes()).hexdigest()
        (csum / "plugin.json").write_text(json.dumps({
            "id": "io.test.csum", "name": "Csum", "version": "1.0.0", "api_version": 1,
            "runtime": "jsonrpc_process", "entrypoint": "p.py",
            "checksum_sha256": good_sha, "capabilities": ["read_trace"],
        }), encoding="utf-8")
        self.assertEqual(self._run_cli("plugin", "validate", str(csum)).returncode, 0)

        # 4. Duplicate menu/command collision disables offending second plugin
        col_root = self.work / "col_plugins"
        col_root.mkdir()
        for nm, pid in (("a_first", "io.test.a"), ("b_second", "io.test.b")):
            d = col_root / nm
            d.mkdir()
            (d / "p.py").write_text("print('{}')\n", encoding="utf-8")
            (d / "plugin.json").write_text(json.dumps({
                "id": pid, "name": pid, "version": "1.0.0", "api_version": 1,
                "runtime": "jsonrpc_process", "entrypoint": "p.py",
                "capabilities": ["read_trace", "ui_contribute"],
                "ui": {
                    "commands": [{"id": "shared_cmd", "title": "Shared", "capability": "read_trace"}],
                    "menus": [{"path": "Plugins/Test/Shared", "command": "shared_cmd", "context": "global"}],
                },
            }), encoding="utf-8")
        col_res = json.loads(self._run_cli("plugin", "list", "--plugin-dir", str(col_root), "--json").stdout)
        self.assertGreaterEqual(len(col_res["errors"]), 1)
        enabled_flags = {p["id"]: p["enabled"] for p in col_res["plugins"]}
        self.assertEqual(enabled_flags["io.test.a"], True)
        self.assertEqual(enabled_flags["io.test.b"], False)

        # 5. Hanging plugin killed cleanly on timeout
        hang_root = self.work / "hang_plugins"
        hang_root.mkdir()
        hd = hang_root / "hang"
        hd.mkdir()
        (hd / "hang.py").write_text("import time\ntime.sleep(30)\n", encoding="utf-8")
        (hd / "plugin.json").write_text(json.dumps({
            "id": "io.test.hang", "name": "Hang", "version": "1.0.0", "api_version": 1,
            "runtime": "jsonrpc_process", "entrypoint": "hang.py",
            "capabilities": ["read_trace"],
            "ui": {"commands": [{"id": "stall", "title": "Stall", "capability": "read_trace"}]},
        }), encoding="utf-8")
        r_hang = self._run_cli(
            "plugin", "run", "io.test.hang", "stall",
            "--plugin-dir", str(hang_root), "--timeout-ms", "250", "--json",
        )
        self.assertNotEqual(r_hang.returncode, 0)
        self.assertIn("plugin_timeout", r_hang.stderr)

        # 6. Symlink/junction entrypoint escape rejected
        outside = self.work / "outside_secret"
        outside.mkdir()
        (outside / "evil.py").write_text("print('{}')\n", encoding="utf-8")
        sym_dir = adv_root / "sym"
        sym_dir.mkdir()
        link_sub = sym_dir / "linked"
        created = False
        try:
            if os.name == "nt":
                import _winapi

                _winapi.CreateJunction(str(outside), str(link_sub))
                created = True
            else:
                os.symlink(str(outside), str(link_sub))
                created = True
        except OSError:
            created = False
        if created:
            try:
                (sym_dir / "plugin.json").write_text(json.dumps({
                    "id": "io.test.sym", "name": "Sym", "version": "1.0.0", "api_version": 1,
                    "runtime": "jsonrpc_process", "entrypoint": "linked/evil.py", "capabilities": [],
                }), encoding="utf-8")
                r_sym = self._run_cli("plugin", "validate", str(sym_dir))
                self.assertNotEqual(r_sym.returncode, 0)
            finally:
                if os.name == "nt":
                    os.rmdir(link_sub)
                else:
                    link_sub.unlink()

    def test_m15_audit_hardening_regressions(self) -> None:
        sec_root = self.work / "sec_plugins"
        sec_root.mkdir()

        # 1. Argument injection rejected by cppcheck and valgrind even when tools are absent.
        for pid, cmd, key in (
            ("io.replayfold.cppcheck", "run_cppcheck", "target_path"),
            ("io.replayfold.valgrind", "run_valgrind", "binary_path"),
        ):
            r = self._run_cli(
                "plugin", "run", "--plugin-dir", str(self.plugins_root),
                "--allow-exec", "--json", "--", pid, cmd,
            )
            self.assertNotEqual(r.returncode, 0)
            r_inj = self._run_cli(
                "plugin", "run", "--plugin-dir", str(self.plugins_root),
                "--args-json", json.dumps({key: "--output-file=pwned.txt"}),
                "--allow-exec", "--json", "--", pid, cmd,
            )
            self.assertNotEqual(r_inj.returncode, 0)

        # 2. Valgrind XXE rejection & honest available=false when missing.
        r_vxxe = self._run_cli(
            "plugin", "run", "--plugin-dir", str(self.plugins_root),
            "--args-json", json.dumps({"xml_text": '<!DOCTYPE v [<!ENTITY e "x">]><valgrindoutput/>'}),
            "--json", "--", "io.replayfold.valgrind", "valgrind.import_xml",
        )
        self.assertNotEqual(r_vxxe.returncode, 0)
        r_vrun = self._run_cli(
            "plugin", "run", "--plugin-dir", str(self.plugins_root),
            "--args-json", json.dumps({"binary_path": "nonexistent_app"}),
            "--allow-exec", "--json", "--", "io.replayfold.valgrind", "run_valgrind",
        )
        self.assertEqual(r_vrun.returncode, 0, r_vrun.stderr)
        self.assertIn("available", json.loads(r_vrun.stdout)["result"])

        # 3. Filesystem CSV ingestion + newline-bomb DoS protection + NaN/negative rejection.
        csv_log = "op,path,bytes,latency_us,status,timestamp_ns,actor_id\nwrite,wal.log,512,40,0,10,1\n"
        r_csv = self._run_cli(
            "plugin", "run", "--plugin-dir", str(self.plugins_root),
            "--args-json", json.dumps({"log_text": csv_log, "format": "csv"}),
            "--json", "--", "io.replayfold.filesystem", "ingest_io_log",
        )
        self.assertEqual(r_csv.returncode, 0, r_csv.stderr)
        self.assertEqual(json.loads(r_csv.stdout)["result"]["record_count"], 1)

        r_neg = self._run_cli(
            "plugin", "run", "--plugin-dir", str(self.plugins_root),
            "--args-json", json.dumps({"log_text": '{"op":"read","latency_us":-5}\n', "format": "jsonl"}),
            "--json", "--", "io.replayfold.filesystem", "ingest_io_log",
        )
        self.assertNotEqual(r_neg.returncode, 0)

        nlbomb_file = self.work / "nlbomb.json"
        nlbomb_file.write_text(json.dumps({"log_text": "\n" * 40000, "format": "jsonl"}), encoding="utf-8")
        r_nlbomb = self._run_cli(
            "plugin", "run", "--plugin-dir", str(self.plugins_root),
            "--args-file", str(nlbomb_file),
            "--json", "--", "io.replayfold.filesystem", "ingest_io_log",
        )
        self.assertEqual(r_nlbomb.returncode, 0, r_nlbomb.stderr)
        self.assertTrue(json.loads(r_nlbomb.stdout)["result"]["truncated"])

        # 4. --config unknown capability typo fails closed; valid disable blocks execution.
        bad_cfg = self.work / "bad_cfg.json"
        bad_cfg.write_text('{"disabled_capabilities":{"io.replayfold.cppcheck":["run_external_tol"]}}', encoding="utf-8")
        r_bcfg = self._run_cli("plugin", "list", "--plugin-dir", str(self.plugins_root), "--config", str(bad_cfg))
        self.assertNotEqual(r_bcfg.returncode, 0)
        self.assertIn("unknown_capability", r_bcfg.stderr)

        good_cfg = self.work / "good_cfg.json"
        good_cfg.write_text('{"disabled_capabilities":{"io.replayfold.cppcheck":["run_external_tool"]}}', encoding="utf-8")
        r_gcfg = self._run_cli(
            "plugin", "run", "--plugin-dir", str(self.plugins_root), "--config", str(good_cfg),
            "--allow-exec", "--args-json", '{"target_path":"."}', "--",
            "io.replayfold.cppcheck", "run_cppcheck",
        )
        self.assertNotEqual(r_gcfg.returncode, 0)
        self.assertIn("permission_denied", r_gcfg.stderr)

        # 5. Stdin >64 KiB ignored by plugin MUST still hit timeout promptly (H4a).
        stdin_stall = sec_root / "stdin_stall"
        stdin_stall.mkdir()
        (stdin_stall / "p.py").write_text("import time\ntime.sleep(30)\n", encoding="utf-8")
        (stdin_stall / "plugin.json").write_text(json.dumps({
            "id": "io.test.stdinstall", "name": "StdinStall", "version": "1.0.0", "api_version": 1,
            "runtime": "jsonrpc_process", "entrypoint": "p.py",
            "capabilities": ["read_trace"],
            "ui": {"commands": [{"id": "stdinstall.go", "title": "Go", "capability": "read_trace"}]},
        }), encoding="utf-8")
        big_args = self.work / "big_args.json"
        big_args.write_text(json.dumps({"blob": "A" * 120000}), encoding="utf-8")
        r_st = self._run_cli(
            "plugin", "run", "--plugin-dir", str(sec_root),
            "--args-file", str(big_args), "--timeout-ms", "300", "--json", "--",
            "io.test.stdinstall", "stdinstall.go",
        )
        self.assertNotEqual(r_st.returncode, 0)
        self.assertIn("plugin_timeout", r_st.stderr)

        # 6. Noisy stderr overflow kills promptly with plugin_stderr_overflow (L2).
        err_spam = sec_root / "err_spam"
        err_spam.mkdir()
        (err_spam / "p.py").write_text(
            "import sys\nsys.stderr.write('E' * 200000)\nsys.stderr.flush()\n", encoding="utf-8"
        )
        (err_spam / "plugin.json").write_text(json.dumps({
            "id": "io.test.errspam", "name": "ErrSpam", "version": "1.0.0", "api_version": 1,
            "runtime": "jsonrpc_process", "entrypoint": "p.py",
            "capabilities": ["read_trace"],
            "ui": {"commands": [{"id": "errspam.go", "title": "Go", "capability": "read_trace"}]},
        }), encoding="utf-8")
        r_err = self._run_cli(
            "plugin", "run", "--plugin-dir", str(sec_root), "--timeout-ms", "2000", "--json", "--",
            "io.test.errspam", "errspam.go",
        )
        self.assertNotEqual(r_err.returncode, 0)
        self.assertIn("plugin_stderr_overflow", r_err.stderr)

        # 7. Environment allowlist verification (M5).
        env_check = sec_root / "env_check"
        env_check.mkdir()
        (env_check / "p.py").write_text(
            "import json, os, sys\n"
            "_ = sys.stdin.readline()\n"
            "leaked = ('MY_SECRET_API_KEY' in os.environ) or ('REPLAYFOLD_MCP_TOKEN' in os.environ)\n"
            "sys.stdout.write(json.dumps({'jsonrpc':'2.0','id':1,'result':{'leaked':leaked}}) + '\\n')\n",
            encoding="utf-8",
        )
        (env_check / "plugin.json").write_text(json.dumps({
            "id": "io.test.envcheck", "name": "EnvCheck", "version": "1.0.0", "api_version": 1,
            "runtime": "jsonrpc_process", "entrypoint": "p.py",
            "capabilities": ["read_trace"],
            "ui": {"commands": [{"id": "envcheck.go", "title": "Go", "capability": "read_trace"}]},
        }), encoding="utf-8")
        old_sec = os.environ.get("MY_SECRET_API_KEY")
        os.environ["MY_SECRET_API_KEY"] = "topsecret"
        try:
            r_env = self._run_cli(
                "plugin", "run", "--plugin-dir", str(sec_root), "--json", "--",
                "io.test.envcheck", "envcheck.go",
            )
            self.assertEqual(r_env.returncode, 0, r_env.stderr)
            self.assertFalse(json.loads(r_env.stdout)["result"]["leaked"])
        finally:
            if old_sec is None:
                os.environ.pop("MY_SECRET_API_KEY", None)
            else:
                os.environ["MY_SECRET_API_KEY"] = old_sec

        # 7b. Real grandchild-kill check on timeout (H4b): spawned grandchild holds stdio open.
        gc_dir = sec_root / "grandchild"
        gc_dir.mkdir()
        (gc_dir / "p.py").write_text(
            "import subprocess, sys, time\n"
            "subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(30)'])\n"
            "time.sleep(30)\n",
            encoding="utf-8",
        )
        (gc_dir / "plugin.json").write_text(json.dumps({
            "id": "io.test.grandchild", "name": "Grandchild", "version": "1.0.0", "api_version": 1,
            "runtime": "jsonrpc_process", "entrypoint": "p.py",
            "capabilities": ["read_trace"],
            "ui": {"commands": [{"id": "grandchild.go", "title": "Go", "capability": "read_trace"}]},
        }), encoding="utf-8")
        import time as _time
        t0 = _time.monotonic()
        r_gc = self._run_cli(
            "plugin", "run", "--plugin-dir", str(sec_root), "--timeout-ms", "300", "--json", "--",
            "io.test.grandchild", "grandchild.go",
        )
        elapsed_s = _time.monotonic() - t0
        self.assertNotEqual(r_gc.returncode, 0)
        self.assertIn("plugin_timeout", r_gc.stderr)
        self.assertLess(elapsed_s, 5.0, f"grandchild held pipes open for {elapsed_s:.2f}s")

        # 8. CLI flag conflict & invalid SemVer/checksums_sha256 rejected cleanly.
        r_conflict = self._run_cli(
            "plugin", "run", "--plugin-dir", str(self.plugins_root),
            "--args-json", "{}", "--arg", "k=v", "--", "io.replayfold.system-telemetry", "capture_snapshot",
        )
        self.assertNotEqual(r_conflict.returncode, 0)
        bad_sv = self.work / "bad_sv"
        bad_sv.mkdir()
        (bad_sv / "p.py").write_text("pass\n", encoding="utf-8")
        (bad_sv / "plugin.json").write_text(json.dumps({
            "id": "io.test.badsv", "name": "BadSv", "version": "1.0.0-+build", "api_version": 1,
            "runtime": "jsonrpc_process", "entrypoint": "p.py", "capabilities": [],
        }), encoding="utf-8")
        self.assertNotEqual(self._run_cli("plugin", "validate", str(bad_sv)).returncode, 0)

        # 9. Invalid checksums_sha256 for non-host OS rejected cleanly (L3).
        bad_cs = self.work / "bad_cs"
        bad_cs.mkdir()
        (bad_cs / "p.py").write_text("pass\n", encoding="utf-8")
        (bad_cs / "plugin.json").write_text(json.dumps({
            "id": "io.test.badcs", "name": "BadCs", "version": "1.0.0", "api_version": 1,
            "runtime": "jsonrpc_process", "entrypoint": "p.py",
            "checksums_sha256": {"linux": "not-hex"}, "capabilities": [],
        }), encoding="utf-8")
        self.assertNotEqual(self._run_cli("plugin", "validate", str(bad_cs)).returncode, 0)

        # 10. System telemetry reports honest scope="plugin_process".
        r_tel = self._run_cli(
            "plugin", "run", "--plugin-dir", str(self.plugins_root), "--json", "--",
            "io.replayfold.system-telemetry", "capture_snapshot",
        )
        self.assertEqual(r_tel.returncode, 0, r_tel.stderr)
        self.assertEqual(json.loads(r_tel.stdout)["result"]["series"][0]["scope"], "plugin_process")

        # 11. CLI rejects positional flag injection BEFORE loading config/dirs (H1).
        r_cli_inj = self._run_cli("plugin", "run", "--plugin-dir", str(self.work / "does_not_exist"))
        self.assertNotEqual(r_cli_inj.returncode, 0)
        self.assertIn("invalid_args", r_cli_inj.stderr)

        # 12. Menu traversal ('Plugins/../Edit') rejected (L5).
        bad_menu = self.work / "bad_menu"
        bad_menu.mkdir()
        (bad_menu / "p.py").write_text("pass\n", encoding="utf-8")
        (bad_menu / "plugin.json").write_text(json.dumps({
            "id": "io.test.badmenu", "name": "BadMenu", "version": "1.0.0", "api_version": 1,
            "runtime": "jsonrpc_process", "entrypoint": "p.py",
            "capabilities": ["read_trace", "ui_contribute"],
            "ui": {
                "commands": [{"id": "c1", "title": "C1", "capability": "read_trace"}],
                "menus": [{"path": "Plugins/../Edit", "command": "c1", "context": "global"}],
            },
        }), encoding="utf-8")
        self.assertNotEqual(self._run_cli("plugin", "validate", str(bad_menu)).returncode, 0)

        # 13. filesystem log_path rejected when read_trace capability is disabled.
        io_log = self.work / "io_sample.jsonl"
        io_log.write_text('{"op":"read","latency_us":12}\n', encoding="utf-8")
        no_rt_cfg = self.work / "no_rt_cfg.json"
        no_rt_cfg.write_text('{"disabled_capabilities":{"io.replayfold.filesystem":["read_trace"]}}', encoding="utf-8")
        r_nort = self._run_cli(
            "plugin", "run", "--plugin-dir", str(self.plugins_root), "--config", str(no_rt_cfg),
            "--args-json", json.dumps({"log_path": str(io_log), "format": "jsonl"}),
            "--json", "--", "io.replayfold.filesystem", "ingest_io_log",
        )
        self.assertNotEqual(r_nort.returncode, 0)


if __name__ == "__main__":
    unittest.main()
