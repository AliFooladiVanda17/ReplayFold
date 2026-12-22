"""Independent pure-Python oracle tests for RFTB v1 binary causal traces.

Uses Python stdlib only with struct.pack('<...') and an independent Castagnoli
CRC32C implementation (reflected polynomial 0x82F63B78). Discovers the CLI
binary from REPLAYFOLD_BIN, defaulting to build/win-msvc-release/replayfold.exe.
"""

from __future__ import annotations

import json
import os
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_CLI = REPO_ROOT / "build" / "win-msvc-release" / "replayfold.exe"

FEAT_VECTOR_CLOCK = 0x00000001
OPT_HAS_CHUNK_INDEX = 0x00010000
OPT_HAS_METADATA_CHUNKS = 0x00040000

CHUNK_EVENTS = 0x0001
CHUNK_ACTOR_TABLE = 0x0002
CHUNK_METADATA = 0x0003
CHUNK_INDEX = 0x0004
CHUNK_EOF_TRAILER = 0xFFFF
CHUNK_FLAG_OPTIONAL = 0x0001

KIND_OP = 1
KIND_SYNC_RECV = 5
KIND_DISCONTINUITY_GAP = 7
KIND_THREAD_EXIT = 8

CLOCK_NONE = 0
CLOCK_VC = 1
DROP_RING_FULL = 1


def discover_cli() -> Path:
    env_bin = os.environ.get("REPLAYFOLD_BIN")
    if env_bin:
        return Path(env_bin)
    return DEFAULT_CLI


def run_cli(cli: Path, *args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [str(cli), *args],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="strict",
        timeout=30,
    )


def crc32c(data: bytes) -> int:
    crc = 0xFFFFFFFF
    for byte in data:
        crc ^= byte
        for _ in range(8):
            if crc & 1:
                crc = (crc >> 1) ^ 0x82F63B78
            else:
                crc >>= 1
    return crc ^ 0xFFFFFFFF


def encode_vc(entries: list[tuple[int, int]]) -> bytes:
    sorted_entries = sorted(entries, key=lambda pair: pair[0])
    out = bytearray(struct.pack("<I", len(sorted_entries)))
    for actor_id, counter in sorted_entries:
        out.extend(struct.pack("<QQ", actor_id, counter))
    return bytes(out)


def pack_chunk(chunk_type: int, chunk_flags: int, record_count: int, payload: bytes) -> bytes:
    header = struct.pack("<HHIII", chunk_type, chunk_flags, len(payload), record_count, 0)
    body = header + payload
    return body + struct.pack("<I", crc32c(body))


def pack_event(
    event_id: int,
    actor_id: int,
    seq_in_actor: int,
    kind: int,
    *,
    event_flags: int = 0,
    clock_tag: int = CLOCK_NONE,
    causal_deps: list[int] | None = None,
    clock_bytes: bytes = b"",
    op_descriptor: str = "",
    input_bytes: bytes = b"",
    output_bytes: bytes = b"",
    snapshot_bytes: bytes = b"",
    gap: tuple[int, int, int, int] | None = None,
) -> bytes:
    deps = causal_deps or []
    op_bytes = op_descriptor.encode("utf-8")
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
        len(op_bytes),
        len(clock_bytes),
        len(input_bytes),
        len(output_bytes),
        len(snapshot_bytes),
    )
    assert len(fixed) == 48
    var = bytearray()
    if gap is not None:
        dropped_count, first_seq, last_seq, reason = gap
        var.extend(struct.pack("<QQQB7x", dropped_count, first_seq, last_seq, reason))
    for dep in deps:
        var.extend(struct.pack("<Q", dep))
    var.extend(clock_bytes)
    var.extend(op_bytes)
    var.extend(input_bytes)
    var.extend(output_bytes)
    var.extend(snapshot_bytes)
    body = fixed + bytes(var)
    return struct.pack("<I", len(body)) + body


def build_valid_rftb_trace() -> tuple[bytes, dict[str, int]]:
    feature_flags = FEAT_VECTOR_CLOCK | OPT_HAS_CHUNK_INDEX | OPT_HAS_METADATA_CHUNKS
    hdr_wo_crc = struct.pack(
        "<4sHHHHHHIHHQQQI8x",
        b"RFTB",
        1,  # format_major
        0,  # format_minor
        1,  # schema_major
        0,  # schema_minor
        64,  # header_len
        0,  # reserved0
        feature_flags,
        1,  # checksum_algo = CRC32C
        0,  # compression_algo = none
        0x1234,  # trace_id
        42,  # seed
        1700000000,  # created_unix_ns
        65536,  # max_chunk_hint
    )
    assert len(hdr_wo_crc) == 60
    header = hdr_wo_crc + struct.pack("<I", crc32c(hdr_wo_crc))
    assert len(header) == 64

    # kActorTable chunk.
    actor_payload = bytearray()
    for actor_id, label in ((1, "worker-a"), (2, "worker-b")):
        lbl = label.encode("utf-8")
        actor_payload.extend(struct.pack("<QH", actor_id, len(lbl)))
        actor_payload.extend(lbl)
    actor_chunk = pack_chunk(CHUNK_ACTOR_TABLE, 0, 2, bytes(actor_payload))

    # kMetadata chunk.
    key = b"oracle"
    val = b"python"
    meta_payload = struct.pack("<H", len(key)) + key + struct.pack("<I", len(val)) + val
    meta_chunk = pack_chunk(CHUNK_METADATA, 0, 1, meta_payload)

    # kEvents chunk with VC records and a discontinuity gap record.
    ev1 = pack_event(
        100,
        1,
        1,
        KIND_OP,
        clock_tag=CLOCK_VC,
        clock_bytes=encode_vc([(1, 1)]),
        op_descriptor="init",
        input_bytes=b"in",
        output_bytes=b"out",
    )
    ev2 = pack_event(
        200,
        2,
        1,
        KIND_SYNC_RECV,
        causal_deps=[100],
        clock_tag=CLOCK_VC,
        clock_bytes=encode_vc([(1, 1), (2, 1)]),
        op_descriptor="recv",
    )
    ev3 = pack_event(
        300,
        1,
        3,
        KIND_DISCONTINUITY_GAP,
        op_descriptor="gap",
        gap=(2, 2, 3, DROP_RING_FULL),
    )
    ev4 = pack_event(
        400,
        1,
        4,
        KIND_THREAD_EXIT,
        clock_tag=CLOCK_VC,
        clock_bytes=encode_vc([(1, 2)]),
        op_descriptor="exit",
    )
    events_payload = ev1 + ev2 + ev3 + ev4
    events_chunk = pack_chunk(CHUNK_EVENTS, 0, 4, events_payload)

    # Unknown kOptional chunk with valid CRC32C.
    opt_payload = b"future-ext" * 10
    opt_chunk = pack_chunk(0x7777, CHUNK_FLAG_OPTIONAL, 0, opt_payload)

    # Track exact offsets.
    off_actor = len(header)
    off_meta = off_actor + len(actor_chunk)
    off_events = off_meta + len(meta_chunk)
    off_opt = off_events + len(events_chunk)
    off_index = off_opt + len(opt_chunk)

    # kChunkIndex chunk covering preceding 4 chunks.
    index_specs = [
        (off_actor, len(actor_chunk) - 20, 2, CHUNK_ACTOR_TABLE, 0, 0, 0),
        (off_meta, len(meta_chunk) - 20, 1, CHUNK_METADATA, 0, 0, 0),
        (off_events, len(events_chunk) - 20, 4, CHUNK_EVENTS, 0, 100, 400),
        (off_opt, len(opt_chunk) - 20, 0, 0x7777, CHUNK_FLAG_OPTIONAL, 0, 0),
    ]
    index_payload = bytearray()
    for c_off, p_len, r_cnt, c_type, c_flags, first_id, last_id in index_specs:
        entry = struct.pack("<QIIHHQQI", c_off, p_len, r_cnt, c_type, c_flags, first_id, last_id, 0)
        assert len(entry) == 40
        index_payload.extend(entry)
    index_chunk = pack_chunk(CHUNK_INDEX, 0, len(index_specs), bytes(index_payload))

    off_trailer = off_index + len(index_chunk)
    trailer_payload = struct.pack(
        "<QQQQQ4s",
        4,  # total_events
        1,  # total_gap_events
        5,  # total_chunks (actor, meta, events, opt, index)
        off_index,
        off_trailer,
        b"RFTE",
    )
    assert len(trailer_payload) == 44
    trailer_chunk = pack_chunk(CHUNK_EOF_TRAILER, 0, 0, trailer_payload)
    assert len(trailer_chunk) == 64

    full = header + actor_chunk + meta_chunk + events_chunk + opt_chunk + index_chunk + trailer_chunk
    offsets = {
        "off_actor": off_actor,
        "off_meta": off_meta,
        "off_events": off_events,
        "off_opt": off_opt,
        "off_index": off_index,
        "off_trailer": off_trailer,
        "events_payload_byte": off_events + 20,
        "opt_payload_byte": off_opt + 20,
        "trailer_payload_byte": off_trailer + 20,
    }
    return full, offsets


class TestCpgOracle(unittest.TestCase):
    def test_python_crc32c_vectors(self) -> None:
        self.assertEqual(crc32c(b""), 0x00000000)
        self.assertEqual(crc32c(b"123456789"), 0xE3069283)

    def test_build_valid_rftb_structure(self) -> None:
        data, offsets = build_valid_rftb_trace()
        self.assertEqual(data[:4], b"RFTB")
        self.assertEqual(offsets["off_trailer"] + 64, len(data))

    def test_cli_verify_and_inspect_cpg(self) -> None:
        cli = discover_cli()
        if not cli.exists():
            raise unittest.SkipTest(f"ReplayFold CLI binary not found at {cli}")

        data, offsets = build_valid_rftb_trace()
        with tempfile.TemporaryDirectory(prefix="replayfold_cpg_oracle_") as tmp_str:
            work = Path(tmp_str)
            valid_path = work / "valid.rftb"
            valid_path.write_bytes(data)

            ver = run_cli(cli, "verify-cpg", str(valid_path), "--check-dag")
            self.assertEqual(ver.returncode, 0, f"stdout={ver.stdout}\nstderr={ver.stderr}")

            ins = run_cli(cli, "inspect-cpg", str(valid_path))
            self.assertEqual(ins.returncode, 0, f"stdout={ins.stdout}\nstderr={ins.stderr}")
            self.assertTrue(ins.stdout.strip())
            if ins.stdout.lstrip().startswith("{"):
                parsed = json.loads(ins.stdout)
                self.assertIsInstance(parsed, dict)

            # Flip 1 byte in header, event payload, unknown optional chunk, and trailer.
            for label, flip_pos in (
                ("header", 10),
                ("event_payload", offsets["events_payload_byte"]),
                ("optional_chunk", offsets["opt_payload_byte"]),
                ("trailer", offsets["trailer_payload_byte"]),
            ):
                with self.subTest(corruption=label):
                    corrupted = bytearray(data)
                    corrupted[flip_pos] ^= 0x01
                    bad_path = work / f"bad_{label}.rftb"
                    bad_path.write_bytes(bytes(corrupted))
                    res = run_cli(cli, "verify-cpg", str(bad_path), "--check-dag")
                    self.assertEqual(
                        res.returncode,
                        2,
                        f"{label}: expected exit 2, got {res.returncode}\nstdout={res.stdout}\nstderr={res.stderr}",
                    )

            # Trailing byte after kEofTrailer must be rejected with exit 2.
            trailing_path = work / "trailing.rftb"
            trailing_path.write_bytes(data + b"\x00")
            res_trail = run_cli(cli, "verify-cpg", str(trailing_path), "--check-dag")
            self.assertEqual(
                res_trail.returncode,
                2,
                f"trailing: expected exit 2, got {res_trail.returncode}\nstdout={res_trail.stdout}\nstderr={res_trail.stderr}",
            )

            # Truncations at chunk boundary and mid-record must report non-complete EOF and exit 2.
            for label, trunc_len in (
                ("after_actor_table_boundary", offsets["off_meta"]),
                ("before_trailer_boundary", offsets["off_trailer"]),
                ("mid_header", 20),
                ("mid_events_payload", offsets["off_events"] + 30),
                ("mid_trailer", offsets["off_trailer"] + 25),
            ):
                with self.subTest(truncation=label):
                    trunc_path = work / f"trunc_{label}.rftb"
                    trunc_path.write_bytes(data[:trunc_len])
                    res = run_cli(cli, "verify-cpg", str(trunc_path), "--check-dag")
                    self.assertEqual(
                        res.returncode,
                        2,
                        f"{label}: expected exit 2, got {res.returncode}\nstdout={res.stdout}\nstderr={res.stderr}",
                    )
                    combined = (res.stdout + "\n" + res.stderr).lower()
                    self.assertIn("truncat", combined, f"{label}: output did not report truncation: {combined}")
                    if res.stdout.lstrip().startswith("{"):
                        obj = json.loads(res.stdout)
                        eof_val = str(obj.get("eof_status", "")).lower()
                        self.assertNotEqual(eof_val, "eof_complete")
                        self.assertNotEqual(eof_val, "keofcomplete")


if __name__ == "__main__":
    unittest.main()
