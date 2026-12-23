"""Independent Python stdlib SHA-256 / RFC 6962 oracle for fold-cpg, unfold-cpg, diff-cpg."""

from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest

DOMAIN_LEAF = b"\x00"
DOMAIN_NODE = b"\x01"
DOMAIN_EMPTY_ROOT = b"\x04"

RFTB_MAGIC = b"RFTB"
RFTB_EOF_MAGIC = b"RFTE"
CRC32C_POLY_REFLECTED = 0x82F63B78


def crc32c(data: bytes) -> int:
    crc = 0xFFFFFFFF
    for b in data:
        crc ^= b
        for _ in range(8):
            if crc & 1:
                crc = (crc >> 1) ^ CRC32C_POLY_REFLECTED
            else:
                crc >>= 1
    return crc ^ 0xFFFFFFFF


def find_cli() -> Path:
    env_bin = os.environ.get("REPLAYFOLD_BIN")
    if env_bin:
        return Path(env_bin)
    repo = Path(__file__).resolve().parent.parent
    candidates = [
        repo / "build" / "win-msvc-release" / "replayfold.exe",
        repo / "build" / "win-msvc-debug" / "replayfold.exe",
        repo / "build" / "linux-gcc-release" / "replayfold",
    ]
    for c in candidates:
        if c.exists():
            return c
    raise FileNotFoundError("Set REPLAYFOLD_BIN to a built replayfold binary")


def canonical_event_leaf(
    event_id: int,
    actor_id: int,
    seq_in_actor: int,
    kind: int,
    event_flags: int = 0,
    clock_tag: int = 0,
    gap: tuple[int, int, int, int] | None = None,
    deps: list[int] | None = None,
    clock_bytes: bytes = b"",
    op_descriptor: str = "",
    input_bytes: bytes = b"",
    output_bytes: bytes = b"",
    snapshot_bytes: bytes = b"",
) -> bytes:
    deps = deps or []
    op_b = op_descriptor.encode("utf-8")
    out = bytearray()
    out += struct.pack("<BQQQBBB", 1, event_id, actor_id, seq_in_actor, kind, event_flags, clock_tag)
    if gap is None:
        out += b"\x00"
    else:
        dropped, first_seq, last_seq, reason = gap
        out += struct.pack("<BQQQB", 1, dropped, first_seq, last_seq, reason)
    out += struct.pack("<I", len(deps))
    for d in deps:
        out += struct.pack("<Q", d)
    for blob in (clock_bytes, op_b, input_bytes, output_bytes, snapshot_bytes):
        out += struct.pack("<I", len(blob))
        out += blob
    return bytes(out)


def rfc6962_root(leaves: list[bytes]) -> str:
    if not leaves:
        return hashlib.sha256(DOMAIN_EMPTY_ROOT).hexdigest()
    level = [hashlib.sha256(DOMAIN_LEAF + lf).digest() for lf in leaves]
    while len(level) > 1:
        nxt: list[bytes] = []
        i = 0
        while i < len(level):
            if i + 1 < len(level):
                nxt.append(hashlib.sha256(DOMAIN_NODE + level[i] + level[i + 1]).digest())
            else:
                nxt.append(level[i])
            i += 2
        level = nxt
    return level[0].hex()


def make_rftb_chunk(ctype: int, cflags: int, rcount: int, payload: bytes) -> bytes:
    hdr = struct.pack("<HHIII", ctype, cflags, len(payload), rcount, 0)
    body = hdr + payload
    return body + struct.pack("<I", crc32c(body))


def encode_rftb_event_record(
    event_id: int,
    actor_id: int,
    seq_in_actor: int,
    kind: int,
    event_flags: int = 0,
    clock_tag: int = 0,
    gap: tuple[int, int, int, int] | None = None,
    deps: list[int] | None = None,
    clock_bytes: bytes = b"",
    op_descriptor: str = "",
    input_bytes: bytes = b"",
    output_bytes: bytes = b"",
    snapshot_bytes: bytes = b"",
) -> bytes:
    deps = deps or []
    op_b = op_descriptor.encode("utf-8")
    fixed = struct.pack(
        "<QQQBBBBHHIIII",
        event_id,
        actor_id,
        seq_in_actor,
        kind,
        event_flags,
        clock_tag,
        0,
        len(deps),
        len(op_b),
        len(clock_bytes),
        len(input_bytes),
        len(output_bytes),
        len(snapshot_bytes),
    )
    var = bytearray()
    if gap is not None:
        dropped, first_seq, last_seq, reason = gap
        var += struct.pack("<QQQB7s", dropped, first_seq, last_seq, reason, b"\x00" * 7)
    for d in deps:
        var += struct.pack("<Q", d)
    var += clock_bytes
    var += op_b
    var += input_bytes
    var += output_bytes
    var += snapshot_bytes
    body = fixed + bytes(var)
    return struct.pack("<I", len(body)) + body


def build_rftb_file(events: list[dict], feature_flags: int = 0, trace_id: int = 42) -> tuple[bytes, list[bytes]]:
    hdr_wo_crc = struct.pack(
        "<4sHHHHHHIHHQQQI8s",
        RFTB_MAGIC,
        1,
        0,
        1,
        0,
        64,
        0,
        feature_flags,
        1,
        0,
        trace_id,
        0,
        0,
        262144,
        b"\x00" * 8,
    )
    assert len(hdr_wo_crc) == 60
    buf = bytearray(hdr_wo_crc + struct.pack("<I", crc32c(hdr_wo_crc)))
    ev_payload = bytearray()
    canonical_leaves: list[bytes] = []
    gap_count = 0
    for ev in events:
        if ev.get("kind") == 7:
            gap_count += 1
        ev_payload += encode_rftb_event_record(**ev)
        canonical_leaves.append(canonical_event_leaf(**ev))
    buf += make_rftb_chunk(0x0001, 0, len(events), bytes(ev_payload))
    trailer_offset = len(buf)
    tp = struct.pack("<QQQQQ4s", len(events), gap_count, 1, 0, trailer_offset, RFTB_EOF_MAGIC)
    buf += make_rftb_chunk(0xFFFF, 0, 0, tp)
    return bytes(buf), canonical_leaves


class TestMerkleFoldOracle(unittest.TestCase):
    def setUp(self) -> None:
        self.cli = find_cli()

    def _run(self, *args: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run([str(self.cli), *args], text=True, capture_output=True, check=False)

    def test_fold_unfold_verify_and_sha256_oracle(self) -> None:
        events: list[dict] = []
        seq_by_actor: dict[int, int] = {1: 0, 2: 0}
        eid = 1
        for i in range(100):
            actor = 1 if (i % 2 == 0) else 2
            seq_by_actor[actor] += 1
            vc_bytes = struct.pack("<IQQ", 1, actor, seq_by_actor[actor])
            ev: dict = {
                "event_id": eid,
                "actor_id": actor,
                "seq_in_actor": seq_by_actor[actor],
                "kind": 1,
                "clock_tag": 1,
                "clock_bytes": vc_bytes,
                "op_descriptor": f"loop_{i % 4}",
                "input_bytes": b"payload-in",
                "output_bytes": b"payload-out",
            }
            if i == 50:
                ev["deps"] = [1]
            events.append(ev)
            eid += 1

        raw_a, leaves_a = build_rftb_file(events, feature_flags=1, trace_id=7)
        expected_root_a = rfc6962_root(leaves_a)

        # Modify a single event for diff check.
        events_b = [dict(e) for e in events]
        events_b[73] = dict(events_b[73])
        events_b[73]["output_bytes"] = b"MUTATED-OUT"
        raw_b, leaves_b = build_rftb_file(events_b, feature_flags=1, trace_id=7)
        expected_root_b = rfc6962_root(leaves_b)
        self.assertNotEqual(expected_root_a, expected_root_b)

        with tempfile.TemporaryDirectory(prefix="replayfold_fold_oracle_") as tmp:
            t = Path(tmp)
            in_a = t / "a.rftb"
            in_b = t / "b.rftb"
            fold_a = t / "a.rftf"
            fold_b = t / "b.rftf"
            unfold_a = t / "a_unfold.rftb"
            in_a.write_bytes(raw_a)
            in_b.write_bytes(raw_b)

            r_fa = self._run("fold-cpg", str(in_a), "--out", str(fold_a), "--block-events", "64")
            self.assertEqual(r_fa.returncode, 0, r_fa.stderr)
            ja = json.loads(r_fa.stdout)
            self.assertEqual(ja["command"], "fold-cpg")
            self.assertEqual(ja["verdict"], "clean")
            self.assertEqual(ja["mode"], "bit_identical")
            self.assertTrue(ja["bit_identical"])
            self.assertEqual(ja["original_events"], "100")
            self.assertEqual(ja["folded_events"], "100")
            self.assertEqual(ja["block_events"], 64)
            self.assertEqual(ja["leaf_blocks"], "2")
            self.assertEqual(ja["root_state_hash"], expected_root_a)

            # No-clobber check without --force.
            r_nc = self._run("fold-cpg", str(in_a), "--out", str(fold_a))
            self.assertEqual(r_nc.returncode, 2)

            r_fb = self._run("fold-cpg", str(in_b), "--out", str(fold_b), "--block-events", "64")
            self.assertEqual(r_fb.returncode, 0, r_fb.stderr)
            jb = json.loads(r_fb.stdout)
            self.assertEqual(jb["root_state_hash"], expected_root_b)

            # Unfold + verify-cpg --check-dag.
            r_ua = self._run("unfold-cpg", str(fold_a), "--out", str(unfold_a))
            self.assertEqual(r_ua.returncode, 0, r_ua.stderr)
            ju = json.loads(r_ua.stdout)
            self.assertEqual(ju["command"], "unfold-cpg")
            self.assertTrue(ju["merkle_verified"])
            self.assertEqual(ju["events_written"], "100")
            self.assertEqual(ju["root_state_hash"], expected_root_a)

            r_va = self._run("verify-cpg", str(unfold_a), "--check-dag")
            self.assertEqual(r_va.returncode, 0, r_va.stderr)

            # Diff identical (mixed RFTB vs RFTF).
            r_same = self._run("diff-cpg", str(in_a), str(fold_a))
            self.assertEqual(r_same.returncode, 0, r_same.stderr)
            js = json.loads(r_same.stdout)
            self.assertEqual(js["command"], "diff-cpg")
            self.assertTrue(js["identical"])
            self.assertFalse(js["truncated"])
            self.assertEqual(js["ranges"], [])
            self.assertEqual(js["baseline_root"], expected_root_a)
            self.assertEqual(js["candidate_root"], expected_root_a)

            # Diff single-event change across RFTF vs RFTB.
            r_diff = self._run("diff-cpg", str(fold_a), str(in_b))
            self.assertEqual(r_diff.returncode, 0, r_diff.stderr)
            jd = json.loads(r_diff.stdout)
            self.assertFalse(jd["identical"])
            self.assertEqual(jd["ranges"], [{"start": "73", "count": "1"}])
            self.assertGreater(int(jd["subtrees_pruned"]), 0)
            self.assertLess(int(jd["node_comparisons"]), 40)

            # Corrupt RFTF byte -> unfold-cpg exits 2.
            bad_rftf = t / "bad.rftf"
            raw_fold = bytearray(fold_a.read_bytes())
            raw_fold[len(raw_fold) // 2] ^= 0x01
            bad_rftf.write_bytes(bytes(raw_fold))
            r_bad = self._run("unfold-cpg", str(bad_rftf), "--out", str(t / "bad_out.rftb"))
            self.assertEqual(r_bad.returncode, 2)


if __name__ == "__main__":
    unittest.main()
