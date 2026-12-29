"""Generate real C++ artifacts for ReplayFold Workbench demos and verification."""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time

_HERE = Path(__file__).resolve().parent
REPO_ROOT = _HERE.parent
# Support both source-tree (tools/) and packaged-archive (studio/) layouts.
_SUPPORT_DIR = _HERE / "support"
_ORACLE_DIR = _SUPPORT_DIR if (_SUPPORT_DIR / "test_cpg_oracle.py").is_file() else (REPO_ROOT / "tests")
if str(_ORACLE_DIR) not in sys.path:
    sys.path.insert(0, str(_ORACLE_DIR))

from test_cpg_oracle import (  # noqa: E402
    CHUNK_ACTOR_TABLE,
    CHUNK_EOF_TRAILER,
    CHUNK_EVENTS,
    CHUNK_METADATA,
    DROP_RING_FULL,
    KIND_DISCONTINUITY_GAP,
    crc32c,
    pack_chunk,
    pack_event,
)

DROP_WINDOW_WRAPPED = 6
KIND_TRIGGER = 12


def _pack_metadata_chunk(entries: list[tuple[str, str]]) -> bytes:
    body = bytearray()
    for k, v in entries:
        kb = k.encode("utf-8")
        vb = v.encode("utf-8")
        body.extend(struct.pack("<H", len(kb)))
        body.extend(kb)
        body.extend(struct.pack("<I", len(vb)))
        body.extend(vb)
    return pack_chunk(CHUNK_METADATA, 0, len(entries), bytes(body))


def write_rftb(
    out_path: Path,
    events: list[bytes],
    actors: list[tuple[int, str]],
    trace_id: int,
    gap_count: int = 0,
    metadata: list[tuple[str, str]] | None = None,
) -> None:
    hdr_wo_crc = struct.pack(
        "<4sHHHHHHIHHQQQI8x", b"RFTB", 1, 0, 1, 0, 64, 0, 0, 1, 0, trace_id, 17, 0, 65536
    )
    header = hdr_wo_crc + struct.pack("<I", crc32c(hdr_wo_crc))
    actor_payload = bytearray()
    for aid, lbl in actors:
        lb = lbl.encode("utf-8")
        actor_payload.extend(struct.pack("<QH", aid, len(lb)))
        actor_payload.extend(lb)
    actor_chunk = pack_chunk(CHUNK_ACTOR_TABLE, 0, len(actors), bytes(actor_payload))
    extra_chunks = [_pack_metadata_chunk(metadata)] if metadata else []
    events_chunk = pack_chunk(CHUNK_EVENTS, 0, len(events), b"".join(events))
    off_trailer = len(header) + len(actor_chunk) + sum(len(c) for c in extra_chunks) + len(events_chunk)
    trailer_payload = struct.pack(
        "<QQQQQ4s", len(events), gap_count, 2 + len(extra_chunks), 0, off_trailer, b"RFTE"
    )
    trailer_chunk = pack_chunk(CHUNK_EOF_TRAILER, 0, 0, trailer_payload)
    out_path.write_bytes(header + actor_chunk + b"".join(extra_chunks) + events_chunk + trailer_chunk)


def run_cli(cli: Path, *args: str) -> None:
    res = subprocess.run([str(cli), *args], capture_output=True, text=True, encoding="utf-8")
    if res.returncode != 0:
        raise RuntimeError(f"CLI failed ({res.returncode}): {args}\n{res.stdout}\n{res.stderr}")


def _generate_distributed_exchange(out_dir: Path, cli: Path) -> bool:
    ext = ".exe" if os.name == "nt" else ""
    build_dir = cli.resolve().parent
    agent = build_dir / f"replayfold-agent{ext}"
    ex_dir = build_dir / "examples" / "distributed_exchange"
    gw = ex_dir / f"ex_gateway{ext}"
    hub = ex_dir / f"ex_message_hub{ext}"
    match = ex_dir / f"ex_matching_core{ext}"
    risk = ex_dir / f"ex_risk_service{ext}"
    spec = (
        _SUPPORT_DIR / "risk_spec.json"
        if (_SUPPORT_DIR / "risk_spec.json").is_file()
        else (REPO_ROOT / "examples" / "distributed_exchange" / "risk_spec.json")
    )
    if not all(p.is_file() for p in (agent, gw, hub, match, risk, spec)):
        return False
    (out_dir / "risk_spec.json").write_bytes(spec.read_bytes())
    pid = os.getpid()
    with tempfile.TemporaryDirectory(prefix="rf_wb_ex_") as td:
        for label, inject in (("clean", False), ("fault", True)):
            work = Path(td) / label
            work.mkdir(parents=True, exist_ok=True)
            prefix = f"wbex_{label}_{pid}"
            agent_cmd = [
                str(agent),
                "--create-rings",
                "--ring",
                f"{prefix}_gateway:1001:gateway",
                "--ring",
                f"{prefix}_message_hub:1002:message_hub",
                "--ring",
                f"{prefix}_matching_core:1003:matching_core",
                "--ring",
                f"{prefix}_risk_service:1004:risk_service",
                "--out-dir",
                str(work),
                "--idle-exit-ms",
                "4000",
                "--force",
            ]
            ap = subprocess.Popen(agent_cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            assert ap.stderr is not None
            if ap.stderr.readline().strip() != "READY":
                ap.kill()
                ap.wait(timeout=5)
                return False
            hub_cmd = [str(hub), "--prefix", prefix]
            if inject:
                hub_cmd.extend(["--inject-fault", "duplicate-fill"])
            p_risk = subprocess.Popen([str(risk), "--prefix", prefix])
            p_match = subprocess.Popen([str(match), "--prefix", prefix])
            p_hub = subprocess.Popen(hub_cmd)
            time.sleep(0.05)
            p_gw = subprocess.Popen([str(gw), "--prefix", prefix, "--orders", "4"])
            for proc in (p_gw, p_hub, p_match, p_risk):
                if proc.wait(timeout=15) != 0:
                    ap.kill()
                    ap.wait(timeout=5)
                    return False
            ap.communicate(timeout=15)
            if ap.returncode != 0:
                return False
            out_rftb = out_dir / f"exchange_{label}.rftb"
            run_cli(
                cli,
                "stitch",
                str(work / f"{prefix}_gateway.rftb"),
                str(work / f"{prefix}_message_hub.rftb"),
                str(work / f"{prefix}_matching_core.rftb"),
                str(work / f"{prefix}_risk_service.rftb"),
                "--out",
                str(out_rftb),
                "--force",
            )
            if label == "fault":
                run_cli(
                    cli,
                    "bundle-create",
                    str(out_rftb),
                    "--spec",
                    str(out_dir / "risk_spec.json"),
                    "--out",
                    str(out_dir / "exchange_fault.rfbundle"),
                    "--include-tla",
                    "--include-smt",
                    "--force",
                )
    return True


def generate_samples(out_dir: Path, cli: Path, large_events: int = 131072) -> dict[str, str]:
    out_dir.mkdir(parents=True, exist_ok=True)
    bq_spec = (
        _SUPPORT_DIR / "bounded_queue_spec.json"
        if (_SUPPORT_DIR / "bounded_queue_spec.json").is_file()
        else (REPO_ROOT / "examples" / "bounded_queue_case" / "bounded_queue_spec.json")
    )
    legacy_spec = (
        _SUPPORT_DIR / "legacy_spec.json"
        if (_SUPPORT_DIR / "legacy_spec.json").is_file()
        else (REPO_ROOT / "examples" / "legacy_integration" / "legacy_spec.json")
    )
    (out_dir / "bounded_queue_spec.json").write_bytes(bq_spec.read_bytes())
    (out_dir / "legacy_spec.json").write_bytes(legacy_spec.read_bytes())

    # 1. Bounded-queue passing trace + bundle
    bq_pass = [
        pack_event(1, 1, 1, 6, event_flags=1, op_descriptor="init", snapshot_bytes=b'{"size":0,"cap":4,"enqueued":0,"dequeued":0}'),
        pack_event(2, 1, 2, 1, event_flags=1, causal_deps=[1], op_descriptor="enqueue", input_bytes=b'{"item":"A"}', snapshot_bytes=b'{"size":1,"cap":4,"enqueued":1,"dequeued":0}'),
        pack_event(3, 2, 1, 1, event_flags=1, causal_deps=[2], op_descriptor="enqueue", input_bytes=b'{"item":"B"}', snapshot_bytes=b'{"size":2,"cap":4,"enqueued":2,"dequeued":0}'),
        pack_event(4, 2, 2, 1, event_flags=1, causal_deps=[3], op_descriptor="dequeue", output_bytes=b'{"item":"A"}', snapshot_bytes=b'{"size":1,"cap":4,"enqueued":2,"dequeued":1}'),
        pack_event(5, 2, 3, 1, event_flags=1, causal_deps=[4], op_descriptor="dequeue", output_bytes=b'{"item":"B"}', snapshot_bytes=b'{"size":0,"cap":4,"enqueued":2,"dequeued":2}'),
    ]
    bq_pass_rftb = out_dir / "bounded_queue_pass.rftb"
    bq_pass_bundle = out_dir / "bounded_queue_pass.rfbundle"
    write_rftb(bq_pass_rftb, bq_pass, [(1, "prod"), (2, "cons")], trace_id=101)
    run_cli(cli, "fold-cpg", str(bq_pass_rftb), "--out", str(out_dir / "bounded_queue_pass.rftf"), "--force")
    run_cli(
        cli, "bundle-create", str(bq_pass_rftb), "--spec", str(out_dir / "bounded_queue_spec.json"),
        "--out", str(bq_pass_bundle), "--include-tla", "--include-smt", "--enforce-causal-order", "--force",
    )

    # 2. Bounded-queue failing trace + bundle
    bq_fail = [
        pack_event(1, 1, 1, 6, event_flags=1, op_descriptor="init", snapshot_bytes=b'{"size":0,"cap":4,"enqueued":0,"dequeued":0}'),
        pack_event(2, 1, 2, 1, event_flags=1, causal_deps=[1], op_descriptor="enqueue", input_bytes=b'{"item":"A"}', snapshot_bytes=b'{"size":1,"cap":4,"enqueued":1,"dequeued":0}'),
        pack_event(3, 2, 1, 1, event_flags=1, causal_deps=[2], op_descriptor="enqueue", input_bytes=b'{"item":"B"}', snapshot_bytes=b'{"size":5,"cap":4,"enqueued":2,"dequeued":0}'),
        pack_event(4, 2, 2, 1, event_flags=1, causal_deps=[3], op_descriptor="dequeue", output_bytes=b'{"item":"A"}', snapshot_bytes=b'{"size":1,"cap":4,"enqueued":2,"dequeued":1}'),
        pack_event(5, 2, 3, 1, event_flags=1, causal_deps=[4], op_descriptor="dequeue", output_bytes=b'{"item":"B"}', snapshot_bytes=b'{"size":0,"cap":4,"enqueued":2,"dequeued":2}'),
    ]
    bq_fail_rftb = out_dir / "bounded_queue_fail.rftb"
    bq_fail_bundle = out_dir / "bounded_queue_fail.rfbundle"
    write_rftb(bq_fail_rftb, bq_fail, [(1, "prod"), (2, "cons")], trace_id=102)
    run_cli(cli, "fold-cpg", str(bq_fail_rftb), "--out", str(out_dir / "bounded_queue_fail.rftf"), "--force")
    run_cli(
        cli, "bundle-create", str(bq_fail_rftb), "--spec", str(out_dir / "bounded_queue_spec.json"),
        "--out", str(bq_fail_bundle), "--include-tla", "--include-smt", "--enforce-causal-order", "--force",
    )

    # 3. Gap-obscured inconclusive trace
    gap_evs = [
        pack_event(1, 1, 1, 6, event_flags=1, op_descriptor="init", snapshot_bytes=b'{"acct_a":500,"acct_b":500}'),
        pack_event(2, 1, 4, KIND_DISCONTINUITY_GAP, op_descriptor="gap", gap=(3, 2, 4, DROP_RING_FULL)),
        pack_event(3, 1, 5, 6, event_flags=1, causal_deps=[1], op_descriptor="after_gap", snapshot_bytes=b'{"acct_a":500,"acct_b":500}'),
    ]
    write_rftb(out_dir / "gap_inconclusive.rftb", gap_evs, [(1, "ledger")], trace_id=103, gap_count=1)

    # 4. Legacy integration conservation fault trace + bundle
    leg_evs = [
        pack_event(1, 1, 1, 6, event_flags=1, op_descriptor="ledger_cp", snapshot_bytes=b'{"acct_a":490,"acct_b":510,"tx":1}'),
        pack_event(2, 2, 1, 6, event_flags=1, causal_deps=[1], op_descriptor="ledger_cp", snapshot_bytes=b'{"acct_a":480,"acct_b":520,"tx":2}'),
        pack_event(3, 1, 2, 6, event_flags=1, causal_deps=[2], op_descriptor="ledger_cp", snapshot_bytes=b'{"acct_a":470,"acct_b":520,"tx":3}'),
    ]
    leg_rftb = out_dir / "legacy_fault.rftb"
    write_rftb(leg_rftb, leg_evs, [(1, "os_worker_1"), (2, "os_worker_2")], trace_id=2002)
    run_cli(
        cli, "bundle-create", str(leg_rftb), "--spec", str(out_dir / "legacy_spec.json"),
        "--out", str(out_dir / "legacy_fault.rfbundle"), "--include-tla", "--include-smt", "--enforce-causal-order", "--force",
    )

    # 5. Real 100k+ folded RFTF trace (131,072 events)
    if large_events > 0:
        large_rftb = out_dir / f"large_{large_events}.rftb"
        large_rftf = out_dir / f"large_{large_events}.rftf"
        hdr_wo_crc = struct.pack(
            "<4sHHHHHHIHHQQQI8x", b"RFTB", 1, 0, 1, 0, 64, 0, 0, 1, 0, 99999, 7, 0, 65536
        )
        header = hdr_wo_crc + struct.pack("<I", crc32c(hdr_wo_crc))
        actors = [(1, "w1"), (2, "w2"), (3, "w3"), (4, "w4")]
        ap = bytearray()
        for aid, lbl in actors:
            lb = lbl.encode("utf-8")
            ap.extend(struct.pack("<QH", aid, len(lb)))
            ap.extend(lb)
        actor_chunk = pack_chunk(CHUNK_ACTOR_TABLE, 0, len(actors), bytes(ap))
        seqs = [0, 0, 0, 0]
        chunks = [header, actor_chunk]
        total_chunks = 1
        batch: list[bytes] = []
        for i in range(1, large_events + 1):
            a_idx = (i - 1) & 3
            aid = a_idx + 1
            seqs[a_idx] += 1
            deps = [i - 1] if (i > 1 and (i % 257 == 0)) else []
            batch.append(pack_event(i, aid, seqs[a_idx], 1, causal_deps=deps, op_descriptor="tick"))
            if len(batch) == 4096:
                chunks.append(pack_chunk(CHUNK_EVENTS, 0, len(batch), b"".join(batch)))
                total_chunks += 1
                batch.clear()
        if batch:
            chunks.append(pack_chunk(CHUNK_EVENTS, 0, len(batch), b"".join(batch)))
            total_chunks += 1
        off_trailer = sum(len(c) for c in chunks)
        trailer_payload = struct.pack("<QQQQQ4s", large_events, 0, total_chunks, 0, off_trailer, b"RFTE")
        chunks.append(pack_chunk(CHUNK_EOF_TRAILER, 0, 0, trailer_payload))
        large_rftb.write_bytes(b"".join(chunks))
        run_cli(cli, "fold-cpg", str(large_rftb), "--out", str(large_rftf), "--block-events", "4096", "--force")

    # 6. Real 4-process distributed exchange (clean + duplicate-fill fault) when built alongside CLI
    has_exchange = _generate_distributed_exchange(out_dir, cli)

    # 7. Flight-Recorder wrapped-window dump (honest kWindowWrapped leading gap + latency spike trigger)
    fr_evs = [
        pack_event(
            900001,
            0xFFFFFF0000000001,
            128,
            KIND_DISCONTINUITY_GAP,
            op_descriptor="window_wrapped",
            gap=(128, 1, 128, DROP_WINDOW_WRAPPED),
        ),
        pack_event(129, 1, 10, 6, event_flags=1, op_descriptor="match_state", snapshot_bytes=b'{"pos":10,"cash":5000,"lat_us":140}'),
        pack_event(130, 2, 10, 6, event_flags=1, causal_deps=[129], op_descriptor="hub_fwd_order", snapshot_bytes=b'{"pos":10,"cash":5000,"lat_us":820}'),
        pack_event(131, 1, 11, KIND_TRIGGER, event_flags=1, causal_deps=[130], op_descriptor="flight_trigger", input_bytes=b'{"reason":"latency_spike"}', snapshot_bytes=b'{"pos":12,"cash":4800,"lat_us":2450}'),
        pack_event(132, 3, 10, 6, event_flags=1, causal_deps=[131], op_descriptor="risk_state", snapshot_bytes=b'{"pos":12,"cash":4800,"lat_us":190}'),
    ]
    write_rftb(
        out_dir / "flight_wrapped_dump.rftb",
        fr_evs,
        [
            (1, "matching_core"),
            (2, "message_hub"),
            (3, "risk_service"),
            (0xFFFFFF0000000001, "flight_gap"),
        ],
        trace_id=777,
        gap_count=1,
        metadata=[
            ("flight_recorder", "1"),
            ("window_wrapped", "1"),
            ("evicted_events", "128"),
            ("trigger_reason", "latency_spike"),
            ("trigger_event_id", "131"),
            ("trigger_latency_us", "2450"),
            ("trigger_threshold_us", "1000"),
        ],
    )
    # 8. Milestone 18 real artifacts: .rfspec DSL, Chaos Explorer report + minimized bundle,
    #    CI regression gate scorecards (pass + fail), and OTLP / Chrome Trace exports.
    bq_rfspec = out_dir / "bounded_queue.rfspec"
    bq_rfspec.write_text(
        "\n".join(
            [
                '# ReplayFold declarative specification (.rfspec)',
                'spec bounded_queue_rfspec "Bounded queue safety & conservation"',
                'invariant queue_bounds: state.size >= 0 and state.size <= state.cap',
                'conservation queue_conservation: state.enqueued == state.dequeued + state.size require_all',
                'monotonic enqueued_mono: state.enqueued',
                'monotonic dequeued_mono: state.dequeued',
                'always non_negative_size: state.size >= 0',
                'contract enqueue_step on "enqueue": pre state.size < state.cap; post state.size >= 0',
                "",
            ]
        ),
        encoding="utf-8",
        newline="\n",
    )
    ex_rfspec = out_dir / "exchange_risk.rfspec"
    ex_rfspec.write_text(
        "\n".join(
            [
                '# ReplayFold declarative specification (.rfspec)',
                'spec exchange_risk_rfspec "Distributed exchange fill & position invariants"',
                'invariant non_negative_position: state.position >= 0',
                'invariant no_overfill: state.filled_qty <= state.ordered_qty',
                'monotonic filled_mono: state.filled_qty',
                "",
            ]
        ),
        encoding="utf-8",
        newline="\n",
    )
    chaos_dir = out_dir / "chaos"
    chaos_dir.mkdir(parents=True, exist_ok=True)
    # explore returns 1 when a bug is found (expected!), so invoke via subprocess directly.
    exp_res = subprocess.run(
        [
            str(cli),
            "explore",
            "--workload",
            "bounded_queue",
            "--seeds",
            "1..40",
            "--depth",
            "2",
            "--reorder-pct",
            "25",
            "--drop-pct",
            "0",
            "--all",
            "--spec",
            str(bq_rfspec),
            "--out-dir",
            str(chaos_dir),
            "--force",
        ],
        capture_output=True,
        text=True,
        encoding="utf-8",
    )
    if exp_res.returncode not in (0, 1):
        raise RuntimeError(f"explore failed ({exp_res.returncode}): {exp_res.stderr}\n{exp_res.stdout}")
    if (chaos_dir / "explore_report.json").is_file():
        (out_dir / "explore_report.json").write_bytes((chaos_dir / "explore_report.json").read_bytes())
    if (chaos_dir / "chaos_win.rfbundle").is_file():
        (out_dir / "chaos_win.rfbundle").write_bytes((chaos_dir / "chaos_win.rfbundle").read_bytes())
    if (chaos_dir / "winning_minimized.rftb").is_file():
        (out_dir / "chaos_minimized.rftb").write_bytes((chaos_dir / "winning_minimized.rftb").read_bytes())

    # 2b. Latency-annotated pass/fail traces so CI Gate displays real proportional p50/p99 bars.
    bq_pass_lat = [
        pack_event(1, 1, 1, 6, event_flags=1, op_descriptor="init", snapshot_bytes=b'{"size":0,"cap":4,"enqueued":0,"dequeued":0,"lat_us":95}'),
        pack_event(2, 1, 2, 1, event_flags=1, causal_deps=[1], op_descriptor="enqueue", snapshot_bytes=b'{"size":1,"cap":4,"enqueued":1,"dequeued":0,"lat_us":110}'),
        pack_event(3, 2, 1, 1, event_flags=1, causal_deps=[2], op_descriptor="enqueue", snapshot_bytes=b'{"size":2,"cap":4,"enqueued":2,"dequeued":0,"lat_us":125}'),
        pack_event(4, 2, 2, 1, event_flags=1, causal_deps=[3], op_descriptor="dequeue", snapshot_bytes=b'{"size":1,"cap":4,"enqueued":2,"dequeued":1,"lat_us":108}'),
        pack_event(5, 2, 3, 1, event_flags=1, causal_deps=[4], op_descriptor="dequeue", snapshot_bytes=b'{"size":0,"cap":4,"enqueued":2,"dequeued":2,"lat_us":115}'),
    ]
    bq_fail_lat = [
        pack_event(1, 1, 1, 6, event_flags=1, op_descriptor="init", snapshot_bytes=b'{"size":0,"cap":4,"enqueued":0,"dequeued":0,"lat_us":105}'),
        pack_event(2, 1, 2, 1, event_flags=1, causal_deps=[1], op_descriptor="enqueue", snapshot_bytes=b'{"size":1,"cap":4,"enqueued":1,"dequeued":0,"lat_us":160}'),
        pack_event(3, 2, 1, 1, event_flags=1, causal_deps=[2], op_descriptor="enqueue", snapshot_bytes=b'{"size":5,"cap":4,"enqueued":2,"dequeued":0,"lat_us":340}'),
        pack_event(4, 2, 2, 1, event_flags=1, causal_deps=[3], op_descriptor="dequeue", snapshot_bytes=b'{"size":1,"cap":4,"enqueued":2,"dequeued":1,"lat_us":210}'),
        pack_event(5, 2, 3, 1, event_flags=1, causal_deps=[4], op_descriptor="dequeue", snapshot_bytes=b'{"size":0,"cap":4,"enqueued":2,"dequeued":2,"lat_us":185}'),
    ]
    bq_pass_lat_rftb = out_dir / "bounded_queue_pass_lat.rftb"
    bq_fail_lat_rftb = out_dir / "bounded_queue_fail_lat.rftb"
    write_rftb(bq_pass_lat_rftb, bq_pass_lat, [(1, "prod"), (2, "cons")], trace_id=111)
    write_rftb(bq_fail_lat_rftb, bq_fail_lat, [(1, "prod"), (2, "cons")], trace_id=112)
    run_cli(cli, "fold-cpg", str(bq_pass_lat_rftb), "--out", str(out_dir / "bounded_queue_pass_lat.rftf"), "--force")
    run_cli(cli, "fold-cpg", str(bq_fail_lat_rftb), "--out", str(out_dir / "bounded_queue_fail_lat.rftf"), "--force")

    # CI Gate reports (exit 0 = PASS, exit 1 = FAIL, exit 3 = INCONCLUSIVE_DUE_TO_GAP)
    for gname, base_f, cand_f in (
        ("gate_pass.json", bq_pass_lat_rftb, bq_pass_lat_rftb),
        ("gate_fail.json", bq_pass_lat_rftb, bq_fail_lat_rftb),
    ):
        g_res = subprocess.run(
            [
                str(cli),
                "gate",
                str(base_f),
                str(cand_f),
                "--spec",
                str(bq_rfspec),
                "--max-diff-segments",
                "0",
                "--out",
                str(out_dir / gname),
                "--force",
            ],
            capture_output=True,
            text=True,
            encoding="utf-8",
        )
        if g_res.returncode not in (0, 1, 3):
            raise RuntimeError(f"gate failed ({g_res.returncode}): {g_res.stderr}\n{g_res.stdout}")

    run_cli(
        cli, "export-trace", str(bq_fail_rftb), "--format", "otlp", "--out", str(out_dir / "sample_otlp.json"), "--force"
    )
    run_cli(
        cli,
        "export-trace",
        str(bq_fail_rftb),
        "--format",
        "chrome-trace",
        "--out",
        str(out_dir / "sample_chrome_trace.json"),
        "--force",
    )

    return {
        "out_dir": str(out_dir),
        "large_events": str(large_events),
        "distributed_exchange": "true" if has_exchange else "false",
        "flight_recorder_sample": "true",
        "m18_artifacts": "true",
    }


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out-dir", required=True)
    pkg_exe = REPO_ROOT / "bin" / ("replayfold.exe" if sys.platform == "win32" else "replayfold")
    default_cli = (
        str(pkg_exe)
        if pkg_exe.is_file()
        else str(REPO_ROOT / "build" / "win-msvc-release" / "replayfold.exe")
    )
    ap.add_argument("--cli", default=default_cli)
    ap.add_argument("--large-events", type=int, default=131072)
    args = ap.parse_args()
    print(json.dumps(generate_samples(Path(args.out_dir), Path(args.cli), args.large_events)))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
