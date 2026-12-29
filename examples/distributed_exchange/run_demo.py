#!/usr/bin/env python3
"""End-to-end 4-process distributed exchange SHM + stitch + isolated replay demo."""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time


def run_stack(build_dir: Path, work_dir: Path, prefix: str, inject_fault: bool) -> dict:
    ext = ".exe" if os.name == "nt" else ""
    agent = build_dir / f"replayfold-agent{ext}"
    cli = build_dir / f"replayfold{ext}"
    ex_dir = build_dir / "examples" / "distributed_exchange"
    gw = ex_dir / f"ex_gateway{ext}"
    hub = ex_dir / f"ex_message_hub{ext}"
    match = ex_dir / f"ex_matching_core{ext}"
    risk = ex_dir / f"ex_risk_service{ext}"
    spec = Path(__file__).resolve().parent / "risk_spec.json"

    work_dir.mkdir(parents=True, exist_ok=True)
    agent_cmd = [
        str(agent),
        "--create-rings",
        "--ring", f"{prefix}_gateway:1001:gateway",
        "--ring", f"{prefix}_message_hub:1002:message_hub",
        "--ring", f"{prefix}_matching_core:1003:matching_core",
        "--ring", f"{prefix}_risk_service:1004:risk_service",
        "--out-dir", str(work_dir),
        "--idle-exit-ms", "5000",
        "--force",
    ]
    agent_p = subprocess.Popen(agent_cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    assert agent_p.stderr is not None
    ready_line = agent_p.stderr.readline().strip()
    if ready_line != "READY":
        rest_err = agent_p.stderr.read()
        agent_p.wait(timeout=5)
        raise RuntimeError(f"agent failed before READY: {ready_line!r} {rest_err}")

    hub_cmd = [str(hub), "--prefix", prefix]
    if inject_fault:
        hub_cmd.extend(["--inject-fault", "duplicate-fill"])

    # Start downstream services + hub + gateway concurrently (all wait cleanly on SHM rings).
    p_risk = subprocess.Popen([str(risk), "--prefix", prefix])
    p_match = subprocess.Popen([str(match), "--prefix", prefix])
    p_hub = subprocess.Popen(hub_cmd)
    time.sleep(0.05)
    p_gw = subprocess.Popen([str(gw), "--prefix", prefix, "--orders", "4"])

    for p in (p_gw, p_hub, p_match, p_risk):
        assert p.wait(timeout=15) == 0, f"process {p.args} failed"
    agent_out, agent_err = agent_p.communicate(timeout=15)
    assert agent_p.returncode == 0, f"agent failed: {agent_err}"
    agent_json = json.loads(agent_out)

    # Stitch all 4 node traces into a unified distributed CPG.
    stitched = work_dir / "cluster.rftb"
    stitch_res = subprocess.run(
        [
            str(cli), "stitch",
            str(work_dir / f"{prefix}_gateway.rftb"),
            str(work_dir / f"{prefix}_message_hub.rftb"),
            str(work_dir / f"{prefix}_matching_core.rftb"),
            str(work_dir / f"{prefix}_risk_service.rftb"),
            "--out", str(stitched), "--force",
        ],
        capture_output=True, text=True, check=True,
    )
    stitch_json = json.loads(stitch_res.stdout)

    # Check monitor verdict on stitched trace.
    check_res = subprocess.run(
        [str(cli), "check-cpg", str(stitched), "--spec", str(spec)],
        capture_output=True, text=True,
    )
    check_json = json.loads(check_res.stdout)

    # Standalone isolated replay of matching_core only (no gateway/hub/risk running).
    replay_res = subprocess.run(
        [str(match), "--replay", str(work_dir / f"{prefix}_matching_core.rftb")],
        capture_output=True, text=True,
    )
    replay_json = json.loads(replay_res.stdout)

    # Package verified proof bundle (.rfbundle v1).
    bundle = work_dir / "cluster.rfbundle"
    subprocess.run(
        [str(cli), "bundle-create", str(stitched), "--spec", str(spec),
         "--out", str(bundle), "--include-tla", "--include-smt", "--force"],
        capture_output=True, text=True, check=True,
    )
    verify_res = subprocess.run(
        [str(cli), "bundle-verify", str(bundle)],
        capture_output=True, text=True, check=True,
    )
    verify_json = json.loads(verify_res.stdout)

    return {
        "agent": agent_json,
        "stitch": stitch_json,
        "check_rc": check_res.returncode,
        "check": check_json,
        "isolated_replay_rc": replay_res.returncode,
        "isolated_replay": replay_json,
        "bundle_verify": verify_json,
    }


def run_flight_recorder_and_counterfactual(build_dir: Path, work_dir: Path, prefix: str) -> dict:
    """Exercise Milestone 17: live 4-service Flight Recorder trigger & counterfactual what-if."""
    ext = ".exe" if os.name == "nt" else ""
    agent = build_dir / f"replayfold-agent{ext}"
    cli = build_dir / f"replayfold{ext}"
    ex_dir = build_dir / "examples" / "distributed_exchange"
    gw = ex_dir / f"ex_gateway{ext}"
    hub = ex_dir / f"ex_message_hub{ext}"
    match = ex_dir / f"ex_matching_core{ext}"
    risk = ex_dir / f"ex_risk_service{ext}"
    spec = Path(__file__).resolve().parent / "risk_spec.json"

    work_dir.mkdir(parents=True, exist_ok=True)
    agent_p = subprocess.Popen(
        [
            str(agent),
            "--create-rings",
            "--ring", f"{prefix}_gateway:1001:gateway",
            "--ring", f"{prefix}_message_hub:1002:message_hub",
            "--ring", f"{prefix}_matching_core:1003:matching_core",
            "--ring", f"{prefix}_risk_service:1004:risk_service",
            "--out-dir", str(work_dir),
            "--flight-recorder",
            "--window-events", "16",
            "--post-trigger-events", "0",
            "--spec", str(spec),
            "--fold",
            "--bundle",
            "--idle-exit-ms", "4000",
            "--force",
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    assert agent_p.stderr is not None
    if agent_p.stderr.readline().strip() != "READY":
        rest = agent_p.stderr.read()
        agent_p.wait(timeout=5)
        raise RuntimeError(f"flight-recorder agent failed before READY: {rest}")

    p_risk = subprocess.Popen([str(risk), "--prefix", prefix])
    p_match = subprocess.Popen([str(match), "--prefix", prefix])
    p_hub = subprocess.Popen([str(hub), "--prefix", prefix, "--inject-fault", "duplicate-fill"])
    time.sleep(0.05)
    p_gw = subprocess.Popen([str(gw), "--prefix", prefix, "--orders", "4"])
    for p in (p_gw, p_hub, p_match, p_risk):
        assert p.wait(timeout=15) == 0, f"process {p.args} failed"
    fr_out, fr_err = agent_p.communicate(timeout=15)
    assert agent_p.returncode == 0, f"flight-recorder agent failed: {fr_err}"
    fr_json = json.loads(fr_out)

    # Counterfactual what-if: drop and duplicate an event in the dumped risk_service trace.
    match_trace = work_dir / f"{prefix}_risk_service.rftb"
    if not match_trace.is_file():
        return {"flight_recorder": fr_json, "counterfactual_drop": None, "counterfactual_dup": None}

    drop_p = work_dir / "patch_drop.json"
    drop_p.write_text('{"patches":[{"target_event_id":"1","action":"drop"}]}', encoding="utf-8")
    cf_drop = subprocess.run(
        [str(cli), "counterfactual", str(match_trace), "--patches", str(drop_p), "--spec", str(spec)],
        capture_output=True, text=True, check=True,
    )
    dup_p = work_dir / "patch_dup.json"
    dup_p.write_text('{"patches":[{"target_event_id":"1","action":"duplicate"}]}', encoding="utf-8")
    cf_dup = subprocess.run(
        [str(cli), "counterfactual", str(match_trace), "--patches", str(dup_p), "--spec", str(spec)],
        capture_output=True, text=True, check=True,
    )
    return {
        "flight_recorder": fr_json,
        "counterfactual_drop": json.loads(cf_drop.stdout),
        "counterfactual_dup": json.loads(cf_dup.stdout),
    }


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--build-dir", required=True)
    args = ap.parse_args()
    bdir = Path(args.build_dir).resolve()
    pid = os.getpid()
    with tempfile.TemporaryDirectory(prefix="rf_ex_demo_") as td:
        clean = run_stack(bdir, Path(td) / "clean", f"exclean_{pid}", inject_fault=False)
        fault = run_stack(bdir, Path(td) / "fault", f"exfault_{pid}", inject_fault=True)
        m17 = run_flight_recorder_and_counterfactual(bdir, Path(td) / "m17", f"exm17_{pid}")
        print(json.dumps({"clean": clean, "fault": fault, "m17": m17}, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
