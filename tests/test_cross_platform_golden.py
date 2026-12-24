"""Cross-platform canonical trace, RFTF, TLA+/SMT-LIB2, and .rfbundle equivalence tests."""

import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parent.parent
GOLDEN_MANIFEST = REPO_ROOT / "examples" / "golden_cross_platform" / "expected_hashes.json"

if str(Path(__file__).resolve().parent) not in sys.path:
    sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_cpg_oracle import (  # noqa: E402
    CHUNK_ACTOR_TABLE,
    CHUNK_EOF_TRAILER,
    CHUNK_EVENTS,
    crc32c,
    pack_chunk,
    pack_event,
)

GOLDEN_SPEC = {
    "spec_version": 1,
    "spec_id": "cross_platform_golden_v1",
    "description": "Canonical conservation and non-negative balance check",
    "rules": [
        {
            "id": "balance_conservation",
            "kind": "conservation",
            "scope": "state",
            "lhs_keys": ["a", "b"],
            "rhs_keys": [],
            "constant": 100,
        },
        {
            "id": "non_negative",
            "kind": "state_invariant",
            "expr": {
                "op": "and",
                "args": [
                    {
                        "op": "ge",
                        "args": [
                            {"op": "field", "scope": "state", "key": "a"},
                            {"op": "int", "value": 0},
                        ],
                    },
                    {
                        "op": "ge",
                        "args": [
                            {"op": "field", "scope": "state", "key": "b"},
                            {"op": "int", "value": 0},
                        ],
                    },
                ],
            },
        },
    ],
}


def build_golden_rftb() -> bytes:
    hdr_wo_crc = struct.pack(
        "<4sHHHHHHIHHQQQI8x",
        b"RFTB",
        1,  # format_major
        0,  # format_minor
        1,  # schema_major
        0,  # schema_minor
        64,  # header_len
        0,  # reserved0
        0,  # feature_flags
        1,  # checksum_algo = CRC32C
        0,  # compression_algo = none
        20261224,  # trace_id
        42,  # seed
        0,  # created_unix_ns (fixed deterministic zero)
        65536,  # max_chunk_hint
    )
    header = hdr_wo_crc + struct.pack("<I", crc32c(hdr_wo_crc))

    actor_payload = bytearray()
    for actor_id, label in ((1, "worker-1"), (2, "worker-2")):
        lbl = label.encode("utf-8")
        actor_payload.extend(struct.pack("<QH", actor_id, len(lbl)))
        actor_payload.extend(lbl)
    actor_chunk = pack_chunk(CHUNK_ACTOR_TABLE, 0, 2, bytes(actor_payload))

    events = [
        pack_event(
            1,
            1,
            1,
            6,  # kCheckpoint
            event_flags=1,
            op_descriptor="cp_init",
            snapshot_bytes=b'{"a":60,"b":40}',
        ),
        pack_event(
            2,
            1,
            2,
            1,  # kOp
            event_flags=1,
            causal_deps=[1],
            op_descriptor="transfer",
            input_bytes=b'{"delta":15}',
            output_bytes=b'{"ok":true}',
            snapshot_bytes=b'{"a":45,"b":55}',
        ),
        pack_event(
            3,
            2,
            1,
            6,  # kCheckpoint
            event_flags=1,
            causal_deps=[2],
            op_descriptor="cp_verify",
            snapshot_bytes=b'{"a":45,"b":55}',
        ),
        pack_event(
            4,
            2,
            2,
            1,  # kOp
            event_flags=1,
            causal_deps=[3],
            op_descriptor="utf8_note_\u00e9",
            snapshot_bytes=b'{"a":45,"b":55}',
        ),
    ]
    events_chunk = pack_chunk(CHUNK_EVENTS, 0, len(events), b"".join(events))

    off_trailer = len(header) + len(actor_chunk) + len(events_chunk)
    trailer_payload = struct.pack(
        "<QQQQQ4s",
        len(events),  # total_events
        0,  # total_gap_events
        2,  # total_chunks (actor, events)
        0,  # index_offset (no index chunk)
        off_trailer,  # trailer_offset
        b"RFTE",
    )
    trailer_chunk = pack_chunk(CHUNK_EOF_TRAILER, 0, 0, trailer_payload)
    return header + actor_chunk + events_chunk + trailer_chunk


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def produce_artifacts(cli_bin: str, work_dir: Path) -> dict[str, str]:
    work_dir.mkdir(parents=True, exist_ok=True)
    trace_path = work_dir / "golden.rftb"
    spec_path = work_dir / "spec.json"
    folded_path = work_dir / "golden.rftf"
    tla_dir = work_dir / "tla"
    smt_path = work_dir / "trace.smt2"
    bundle_path = work_dir / "proof.rfbundle"

    raw_rftb = build_golden_rftb()
    trace_path.write_bytes(raw_rftb)
    spec_bytes = (json.dumps(GOLDEN_SPEC, sort_keys=True, separators=(",", ":")) + "\n").encode(
        "utf-8"
    )
    spec_path.write_bytes(spec_bytes)

    subprocess.run(
        [cli_bin, "fold-cpg", str(trace_path), "--out", str(folded_path), "--force"],
        check=True,
        capture_output=True,
        text=True,
        encoding="utf-8",
    )
    subprocess.run(
        [
            cli_bin,
            "export-tla",
            str(trace_path),
            "--spec",
            str(spec_path),
            "--out-dir",
            str(tla_dir),
            "--force",
        ],
        check=True,
        capture_output=True,
        text=True,
        encoding="utf-8",
    )
    subprocess.run(
        [
            cli_bin,
            "export-smt",
            str(trace_path),
            "--spec",
            str(spec_path),
            "--out",
            str(smt_path),
            "--force",
        ],
        check=True,
        capture_output=True,
        text=True,
        encoding="utf-8",
    )
    subprocess.run(
        [
            cli_bin,
            "bundle-create",
            str(trace_path),
            "--spec",
            str(spec_path),
            "--out",
            str(bundle_path),
            "--include-tla",
            "--include-smt",
            "--enforce-causal-order",
            "--force",
        ],
        check=True,
        capture_output=True,
        text=True,
        encoding="utf-8",
    )
    verify_res = subprocess.run(
        [
            cli_bin,
            "bundle-verify",
            str(bundle_path),
            "--require-causal-order",
        ],
        check=True,
        capture_output=True,
        text=True,
        encoding="utf-8",
    )
    verify_json = json.loads(verify_res.stdout)

    # Check LF-only line endings & BOM-free UTF-8 on every text export.
    for tf in (
        tla_dir / "trace.ndjson",
        tla_dir / "TraceSpec.tla",
        tla_dir / "TraceSpec.cfg",
        smt_path,
    ):
        raw = tf.read_bytes()
        assert not raw.startswith(b"\xef\xbb\xbf"), f"BOM found in {tf.name}"
        assert b"\r\n" not in raw, f"CRLF found in {tf.name}"
        raw.decode("utf-8")

    return {
        "rftb_sha256": sha256_bytes(raw_rftb),
        "rftf_sha256": sha256_bytes(folded_path.read_bytes()),
        "tla_ndjson_sha256": sha256_bytes((tla_dir / "trace.ndjson").read_bytes()),
        "tla_spec_sha256": sha256_bytes((tla_dir / "TraceSpec.tla").read_bytes()),
        "tla_cfg_sha256": sha256_bytes((tla_dir / "TraceSpec.cfg").read_bytes()),
        "smt2_sha256": sha256_bytes(smt_path.read_bytes()),
        "bundle_sha256": sha256_bytes(bundle_path.read_bytes()),
        "trace_merkle_root": verify_json["trace_merkle_root"],
        "spec_hash": verify_json["spec_hash"],
        "binding_hash": verify_json["binding_hash"],
    }


def _default_cli_bin() -> str:
    env_bin = os.environ.get("REPLAYFOLD_BIN")
    if env_bin:
        return env_bin
    for rel in (
        "build/win-msvc-release/replayfold.exe",
        "build/win-clang-release/replayfold.exe",
        "build/linux-gcc-release/replayfold",
        "build/macos-clang-release/replayfold",
    ):
        cand = REPO_ROOT / rel
        if cand.exists():
            return str(cand)
    raise unittest.SkipTest("REPLAYFOLD_BIN not set and no built CLI found")


class TestCrossPlatformGolden(unittest.TestCase):
    def test_canonical_outputs_and_optional_multi_compiler_parity(self):
        cli_bin = _default_cli_bin()
        with tempfile.TemporaryDirectory(prefix="rf_golden_") as td:
            primary = produce_artifacts(cli_bin, Path(td) / "primary")

            self.assertTrue(
                GOLDEN_MANIFEST.exists(),
                f"Missing golden manifest: {GOLDEN_MANIFEST}",
            )
            expected = json.loads(GOLDEN_MANIFEST.read_text(encoding="utf-8"))
            self.assertEqual(primary, expected, "Cross-platform golden artifact mismatch")

            compare_env = os.environ.get("REPLAYFOLD_COMPARE_BINS", "")
            for idx, other_bin in enumerate(
                [p.strip() for p in compare_env.split(os.pathsep) if p.strip()]
            ):
                other = produce_artifacts(other_bin, Path(td) / f"cmp_{idx}")
                self.assertEqual(
                    primary,
                    other,
                    f"Byte-for-byte mismatch between {cli_bin} and {other_bin}",
                )


if __name__ == "__main__":
    unittest.main()
