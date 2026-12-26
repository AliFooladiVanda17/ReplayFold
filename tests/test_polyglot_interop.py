"""Live 4-runtime polyglot distributed interop test (Python -> C99 -> C++ -> Node.js -> Python).

Proves that every locally available runtime records SEND/RECV + checkpoints with matching
wire32 & W3C traceparent/tracestate context headers, and that `replayfold stitch` +
`bundle-verify --require-causal-order` certify a single unbroken cross-language causal DAG
(while omitting a hop honestly triggers orphaned_recvs and inconclusive_due_to_gap).
"""

from __future__ import annotations

import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parent.parent
PY_SRC = REPO_ROOT / "bindings" / "python" / "src"
if str(PY_SRC) not in sys.path:
    sys.path.insert(0, str(PY_SRC))

import replayfold as rf  # noqa: E402


def _build_dir() -> Path:
    env_bin = os.environ.get("REPLAYFOLD_BIN")
    if env_bin:
        return Path(env_bin).resolve().parent
    for rel in (
        "build/win-msvc-release",
        "build/win-clang-release",
        "build/linux-gcc-release",
        "build/macos-clang-release",
    ):
        cand = REPO_ROOT / rel
        if (cand / ("replayfold.exe" if os.name == "nt" else "replayfold")).exists():
            return cand
    raise unittest.SkipTest("No built replayfold directory found")


class TestPolyglotInterop(unittest.TestCase):
    def test_python_c99_cpp_node_python_stitch_and_gap_honesty(self) -> None:
        node = shutil.which("node")
        if not node:
            self.skipTest("node not available")
        bdir = _build_dir()
        ext = ".exe" if os.name == "nt" else ""
        dll_name = (
            "replayfold_c.dll"
            if sys.platform == "win32"
            else ("libreplayfold_c.dylib" if sys.platform == "darwin" else "libreplayfold_c.so")
        )
        cli = bdir / f"replayfold{ext}"
        dll = bdir / dll_name
        hop_c99 = bdir / "tests" / f"polyglot_hop_c99{ext}"
        hop_cpp = bdir / "tests" / f"polyglot_hop_cpp{ext}"
        for p in (cli, dll, hop_c99, hop_cpp):
            if not p.exists():
                self.skipTest(f"Missing required artifact: {p}")

        with tempfile.TemporaryDirectory(prefix="rf_polyglot_") as td:
            tdir = Path(td)
            py1_rftb = tdir / "01_py_client.rftb"
            c99_rftb = tdir / "02_c99_svc.rftb"
            cpp_rftb = tdir / "03_cpp_svc.rftb"
            node_rftb = tdir / "04_node_svc.rftb"
            py2_rftb = tdir / "05_py_sink.rftb"
            stitched_rftb = tdir / "stitched.rftb"
            spec_path = tdir / "polyglot_spec.json"
            bundle_path = tdir / "polyglot.rfbundle"

            spec_path.write_text(
                json.dumps(
                    {
                        "spec_version": 1,
                        "spec_id": "polyglot_non_neg_pos",
                        "rules": [
                            {
                                "id": "pos_non_negative",
                                "kind": "state_invariant",
                                "expr": {
                                    "op": "ge",
                                    "args": [
                                        {"op": "field", "scope": "state", "key": "pos"},
                                        {"op": "int", "value": 0},
                                    ],
                                },
                            }
                        ],
                    }
                ),
                encoding="utf-8",
            )

            # Hop 1: Python client starts trace (node_id=1), encodes compact 32-byte header.
            with rf.Context(start_active=True, lib_path=dll) as ctx:
                with ctx.open_recorder(py1_rftb, trace_id=1, force_overwrite=True) as rec:
                    rec.checkpoint("py1.state", {"pos": 1})
                    _ev1, msg1 = rec.send("py1.send", node_id=1, payload=b'{"pos":1}')
                    wire1_hex = rf.encode_binary_header(msg1, dll).hex()

            # Hop 2: Pure C99 service decodes wire32, records RECV/checkpoint/SEND, outputs W3C + wire32.
            c99_proc = subprocess.run(
                [str(hop_c99), str(c99_rftb), wire1_hex],
                capture_output=True,
                text=True,
                check=True,
                timeout=20,
            )
            c99_out = json.loads(c99_proc.stdout)

            # Hop 3: C++ no-exc/no-RTTI service parses W3C, records RECV/checkpoint/SEND, outputs W3C.
            cpp_proc = subprocess.run(
                [str(hop_cpp), str(cpp_rftb), c99_out["traceparent"], c99_out["tracestate"]],
                capture_output=True,
                text=True,
                check=True,
                timeout=20,
            )
            cpp_out = json.loads(cpp_proc.stdout)

            # Hop 4: Node.js/TypeScript SDK parses W3C inside AsyncLocalStorage, records RFTB v1 + SEND.
            ts_mod = (REPO_ROOT / "bindings" / "typescript" / "src" / "index.js").as_uri()
            node_script = f"""
import {{ Context, parseW3cHeaders, formatW3cHeaders, withTraceContext }} from {json.dumps(ts_mod)};
const rx = parseW3cHeaders(process.argv[2], process.argv[3]);
const ctx = new Context({{ startActive: true }});
const rec = ctx.openRecorder(process.argv[1], {{ nodeId: 4n, serviceName: "node_svc", forceOverwrite: true }});
const out = withTraceContext(rx, () => {{
  rec.recv("node.recv", rx, '{{"hop":"node","pos":4}}');
  rec.checkpoint("node.state", {{ pos: 4 }});
  const {{ traceContext }} = rec.send("node.send", 4n, '{{"hop":"node","pos":4}}');
  return formatW3cHeaders(traceContext);
}});
rec.close();
console.log(JSON.stringify(out));
"""
            node_proc = subprocess.run(
                [
                    node,
                    "--input-type=module",
                    "-e",
                    node_script,
                    str(node_rftb),
                    cpp_out["traceparent"],
                    cpp_out["tracestate"],
                ],
                capture_output=True,
                text=True,
                check=True,
                timeout=20,
            )
            node_out = json.loads(node_proc.stdout)

            # Hop 5: Python sink parses W3C from Node.js and closes causal chain.
            with rf.Context(start_active=True, lib_path=dll) as ctx:
                rx4 = rf.parse_w3c_headers(node_out["traceparent"], node_out["tracestate"], dll)
                with ctx.open_recorder(py2_rftb, trace_id=5, force_overwrite=True) as rec:
                    rec.recv("py2.recv", rx4, b'{"hop":"py2","pos":5}')
                    rec.checkpoint("py2.state", {"pos": 5})

            # Stitch all 5 node traces across Python/C99/C++/Node.js/Python.
            stitch = subprocess.run(
                [
                    str(cli),
                    "stitch",
                    str(py1_rftb),
                    str(c99_rftb),
                    str(cpp_rftb),
                    str(node_rftb),
                    str(py2_rftb),
                    "--out",
                    str(stitched_rftb),
                    "--force",
                ],
                capture_output=True,
                text=True,
                timeout=20,
            )
            self.assertEqual(stitch.returncode, 0, stitch.stdout + "\nSTDERR:\n" + stitch.stderr)
            st_json = json.loads(stitch.stdout)
            self.assertEqual(st_json["verdict"], "clean")
            self.assertEqual(st_json["node_count"], 5)
            self.assertEqual(st_json["matched_links"], 4)
            self.assertEqual(st_json["orphaned_recvs"], 0)
            self.assertEqual(st_json["duplicate_deliveries"], 0)
            self.assertFalse(st_json["has_gaps"])

            # Verify monitor satisfied & .rfbundle v1 causal-order proof verified.
            chk = subprocess.run(
                [str(cli), "check-cpg", str(stitched_rftb), "--spec", str(spec_path)],
                capture_output=True,
                text=True,
                timeout=20,
            )
            self.assertEqual(chk.returncode, 0, chk.stdout + chk.stderr)
            self.assertEqual(json.loads(chk.stdout)["report"]["status"], "satisfied")

            bc = subprocess.run(
                [
                    str(cli),
                    "bundle-create",
                    str(stitched_rftb),
                    "--spec",
                    str(spec_path),
                    "--out",
                    str(bundle_path),
                    "--include-tla",
                    "--include-smt",
                    "--enforce-causal-order",
                    "--force",
                ],
                capture_output=True,
                text=True,
                timeout=20,
            )
            self.assertEqual(bc.returncode, 0, bc.stdout + bc.stderr)
            bv = subprocess.run(
                [str(cli), "bundle-verify", str(bundle_path), "--require-causal-order"],
                capture_output=True,
                text=True,
                timeout=20,
            )
            self.assertEqual(bv.returncode, 0, bv.stdout + bv.stderr)
            bv_json = json.loads(bv.stdout)
            self.assertEqual(bv_json["verdict"], "clean")
            self.assertTrue(bv_json["causal_order_checked"])
            self.assertEqual(bv_json["monitor_status"], "satisfied")

            # Negative control: omit Node.js hop => orphan detected & INCONCLUSIVE_DUE_TO_GAP!
            partial_rftb = tdir / "partial.rftb"
            p_stitch = subprocess.run(
                [
                    str(cli),
                    "stitch",
                    str(py1_rftb),
                    str(c99_rftb),
                    str(cpp_rftb),
                    str(py2_rftb),
                    "--out",
                    str(partial_rftb),
                    "--force",
                ],
                capture_output=True,
                text=True,
                check=True,
                timeout=20,
            )
            pj = json.loads(p_stitch.stdout)
            self.assertGreaterEqual(pj["orphaned_recvs"], 1)
            self.assertTrue(pj["has_gaps"])
            p_chk = subprocess.run(
                [str(cli), "check-cpg", str(partial_rftb), "--spec", str(spec_path)],
                capture_output=True,
                text=True,
                timeout=20,
            )
            self.assertNotEqual(p_chk.returncode, 0)
            self.assertEqual(json.loads(p_chk.stdout)["report"]["status"], "inconclusive_due_to_gap")


if __name__ == "__main__":
    unittest.main()
