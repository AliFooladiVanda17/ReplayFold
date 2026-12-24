"""Independent Python semantic monitor evaluator, TLA+/SMT-LIB2 oracle, and .rfbundle CLI tests."""

from __future__ import annotations

import json
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest

RFTB_MAGIC = b"RFTB"
RFTB_EOF_MAGIC = b"RFTE"
CRC32C_POLY = 0x82F63B78


def crc32c(data: bytes) -> int:
    crc = 0xFFFFFFFF
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = ((crc >> 1) ^ CRC32C_POLY) if (crc & 1) else (crc >> 1)
    return crc ^ 0xFFFFFFFF


def find_cli() -> Path:
    env_bin = os.environ.get("REPLAYFOLD_BIN")
    if env_bin:
        return Path(env_bin)
    repo = Path(__file__).resolve().parent.parent
    for cand in [
        repo / "build" / "win-msvc-release" / "replayfold.exe",
        repo / "build" / "win-msvc-debug" / "replayfold.exe",
        repo / "build" / "linux-gcc-release" / "replayfold",
    ]:
        if cand.exists():
            return cand
    raise FileNotFoundError("Set REPLAYFOLD_BIN to a built replayfold binary")


def make_rftb_chunk(ctype: int, cflags: int, rcount: int, payload: bytes) -> bytes:
    hdr = struct.pack("<HHIII", ctype, cflags, len(payload), rcount, 0)
    body = hdr + payload
    return body + struct.pack("<I", crc32c(body))


def build_rftb(events: list[dict], trace_id: int = 1) -> bytes:
    hdr = struct.pack(
        "<4sHHHHHHIHHQQQI8s",
        RFTB_MAGIC, 1, 0, 1, 0, 64, 0, 0, 1, 0, trace_id, 0, 0, 262144, b"\x00" * 8
    )
    buf = bytearray(hdr + struct.pack("<I", crc32c(hdr)))
    ev_pay = bytearray()
    gaps = 0
    for ev in events:
        kind = ev.get("kind", 1)
        if kind == 7:
            gaps += 1
        flags = ev.get("event_flags", 0)
        state = ev.get("state", b"")
        inp = ev.get("input", b"")
        out = ev.get("output", b"")
        if state and (flags & 0x01) == 0:
            flags |= 0x01
        op_b = ev.get("op", "op").encode("utf-8")
        deps = ev.get("deps", [])
        gap = ev.get("gap")
        fixed = struct.pack(
            "<QQQBBBBHHIIII",
            ev["event_id"], ev["actor_id"], ev["seq_in_actor"],
            kind, flags, 0, 0,
            len(deps), len(op_b), 0, len(inp), len(out), len(state),
        )
        var = bytearray()
        if gap is not None:
            var += struct.pack("<QQQB7s", gap[0], gap[1], gap[2], gap[3], b"\x00" * 7)
        for d in deps:
            var += struct.pack("<Q", d)
        var += op_b + inp + out + state
        body = fixed + bytes(var)
        ev_pay += struct.pack("<I", len(body)) + body
    buf += make_rftb_chunk(0x0001, 0, len(events), bytes(ev_pay))
    off = len(buf)
    tp = struct.pack("<QQQQQ4s", len(events), gaps, 1, 0, off, RFTB_EOF_MAGIC)
    buf += make_rftb_chunk(0xFFFF, 0, 0, tp)
    return bytes(buf)


def parse_sexp(text: str) -> list:
    """Minimal strict SMT-LIB2 S-expression parser ignoring ';' line comments."""
    tokens: list[str] = []
    for raw_line in text.splitlines():
        line = raw_line.split(";", 1)[0].strip()
        if not line:
            continue
        i = 0
        while i < len(line):
            ch = line[i]
            if ch.isspace():
                i += 1
            elif ch in ("(", ")"):
                tokens.append(ch)
                i += 1
            else:
                j = i
                while j < len(line) and (not line[j].isspace()) and line[j] not in ("(", ")"):
                    j += 1
                tokens.append(line[i:j])
                i = j
    stack: list[list] = [[]]
    for tok in tokens:
        if tok == "(":
            lst: list = []
            stack[-1].append(lst)
            stack.append(lst)
        elif tok == ")":
            if len(stack) == 1:
                raise ValueError("Unbalanced ')' in SMT-LIB2")
            stack.pop()
        else:
            stack[-1].append(tok)
    if len(stack) != 1:
        raise ValueError("Unbalanced '(' in SMT-LIB2")
    return stack[0]


def expr_tainted(expr: dict, tainted: dict[str, bool]) -> bool:
    op = expr["op"]
    if op in ("field", "has_key"):
        return tainted.get(expr.get("scope", "state"), False)
    return any(expr_tainted(a, tainted) for a in expr.get("args", []))


def py_eval_expr(expr: dict, scopes: dict[str, dict | None], tainted: dict[str, bool], prev_state: dict | None, use_prev: bool):
    op = expr["op"]
    if op == "int":
        return expr["value"]
    if op == "bool":
        return expr["value"]
    if op == "string":
        return expr["value"]
    if op in ("field", "has_key"):
        sc = expr.get("scope", "state")
        if sc == "state" and use_prev:
            m = prev_state
            t = False
        else:
            m = scopes.get(sc)
            t = tainted.get(sc, False)
        if t or m is None:
            return None
        if op == "has_key":
            return expr["key"] in m
        return m.get(expr["key"], None)
    args = [py_eval_expr(a, scopes, tainted, prev_state, use_prev) for a in expr["args"]]
    if op == "not":
        return None if args[0] is None else (not args[0])
    if op == "and":
        if any(a is False for a in args):
            return False
        return None if any(a is None for a in args) else True
    if op == "or":
        if any(a is True for a in args):
            return True
        return None if any(a is None for a in args) else False
    if any(a is None for a in args):
        return None
    a, b = args[0], args[1]
    if op == "eq":
        return type(a) is type(b) and a == b
    if op == "ne":
        return not (type(a) is type(b) and a == b)
    if type(a) is not int or type(b) is not int:
        return None
    if op == "lt":
        return a < b
    if op == "le":
        return a <= b
    if op == "gt":
        return a > b
    if op == "ge":
        return a >= b
    if op == "add":
        return a + b
    if op == "sub":
        return a - b
    raise ValueError(f"Unknown expr op: {op}")


def py_reference_monitor(events: list[dict], spec: dict, enforce_causal_order: bool = False) -> str:
    """Independent pure-Python reference evaluator for MonitorSpec v1."""
    saw_gap = False
    causal_ok = True
    causal_gap_obscured = False
    seen_ids: set[int] = set()
    last_seq: dict[int, int] = {}
    rule_status: dict[str, str] = {r["id"]: "satisfied" for r in spec["rules"]}
    rule_taint: dict[str, bool] = {r["id"]: False for r in spec["rules"]}
    prev_state: dict[str, dict | None] = {r["id"]: None for r in spec["rules"]}
    mono: dict[str, int | None] = {r["id"]: None for r in spec["rules"]}
    fifo: dict[str, list] = {r["id"]: [] for r in spec["rules"]}
    fifo_desync: dict[str, bool] = {r["id"]: False for r in spec["rules"]}
    linear: dict[str, dict[str, tuple[int, object]]] = {r["id"]: {} for r in spec["rules"]}
    prec_seen: dict[str, bool] = {r["id"]: False for r in spec["rules"]}
    prec_gap: dict[str, bool] = {r["id"]: False for r in spec["rules"]}
    since_seen_q: dict[str, bool] = {r["id"]: False for r in spec["rules"]}
    since_p_held: dict[str, bool] = {r["id"]: False for r in spec["rules"]}
    since_gap: dict[str, bool] = {r["id"]: False for r in spec["rules"]}
    pending_ev: dict[str, list[tuple[int, bool]]] = {r["id"]: [] for r in spec["rules"]}

    for step, ev in enumerate(events):
        if enforce_causal_order:
            eid = ev["event_id"]
            if eid in seen_ids:
                causal_ok = False
            for d in ev.get("deps", []):
                if d == eid:
                    causal_ok = False
                elif d not in seen_ids:
                    if saw_gap:
                        causal_gap_obscured = True
                    else:
                        causal_ok = False
            if ev["actor_id"] in last_seq and ev["seq_in_actor"] <= last_seq[ev["actor_id"]]:
                causal_ok = False
            last_seq[ev["actor_id"]] = max(last_seq.get(ev["actor_id"], 0), ev["seq_in_actor"])
            seen_ids.add(eid)

        if ev.get("kind", 1) == 7 or ev.get("gap") is not None:
            saw_gap = True
            for r in spec["rules"]:
                rid = r["id"]
                rule_taint[rid] = True
                prev_state[rid] = None
                mono[rid] = None
                fifo[rid].clear()
                fifo_desync[rid] = True
                linear[rid].clear()
                prec_seen[rid] = False
                prec_gap[rid] = True
                since_seen_q[rid] = False
                since_p_held[rid] = False
                since_gap[rid] = True
                pending_ev[rid] = [(dl, True) for (dl, _) in pending_ev[rid]]
            continue

        flags = ev.get("event_flags", 0)
        tainted = {
            "state": bool(flags & 0x08),
            "input": bool(flags & 0x02),
            "output": bool(flags & 0x04),
            "meta": False,
        }
        scopes = {
            "state": None if (tainted["state"] or not ev.get("state")) else json.loads(ev["state"].decode()),
            "input": None if (tainted["input"] or not ev.get("input")) else json.loads(ev["input"].decode()),
            "output": None if (tainted["output"] or not ev.get("output")) else json.loads(ev["output"].decode()),
            "meta": {"op": ev.get("op", "op"), "event_id": ev["event_id"], "actor_id": ev["actor_id"]},
        }
        for r in spec["rules"]:
            rid = r["id"]
            kind = r["kind"]
            if kind == "state_invariant":
                if tainted["state"]:
                    rule_taint[rid] = True
                elif scopes["state"] is not None:
                    v = py_eval_expr(r["expr"], scopes, tainted, prev_state[rid], False)
                    if v is False:
                        rule_status[rid] = "violated"
            elif kind == "always":
                if any(tainted.values()):
                    rule_taint[rid] = True
                else:
                    v = py_eval_expr(r["expr"], scopes, tainted, prev_state[rid], False)
                    if v is False:
                        rule_status[rid] = "violated"
            elif kind == "conservation":
                if tainted["state"]:
                    rule_taint[rid] = True
                elif scopes["state"] is not None:
                    sm = scopes["state"]
                    if all(k in sm for k in r["lhs_keys"] + r["rhs_keys"]):
                        total = sum(sm[k] for k in r["lhs_keys"]) - sum(sm[k] for k in r["rhs_keys"])
                        if total != r.get("constant", 0):
                            rule_status[rid] = "violated"
                    elif r.get("require_all_keys"):
                        rule_status[rid] = "violated"
            elif kind == "monotonic":
                sc = r.get("scope", "state")
                if tainted[sc]:
                    rule_taint[rid] = True
                    mono[rid] = None
                elif scopes[sc] is not None and r["key"] in scopes[sc]:
                    cur = scopes[sc][r["key"]]
                    if mono[rid] is not None:
                        ok = (cur > mono[rid]) if r.get("strict") else (cur >= mono[rid])
                        if not ok:
                            rule_status[rid] = "violated"
                    mono[rid] = cur
            elif kind == "action_contract":
                if r["op"] == "*" or ev.get("op") == r["op"]:
                    if "pre" in r and prev_state[rid] is not None:
                        if py_eval_expr(r["pre"], scopes, tainted, prev_state[rid], True) is False:
                            rule_status[rid] = "violated"
                    if "post" in r:
                        if py_eval_expr(r["post"], scopes, tainted, prev_state[rid], False) is False:
                            rule_status[rid] = "violated"
            elif kind == "fifo":
                if ev.get("op") == r["enqueue_op"]:
                    if tainted["input"] or not scopes["input"] or r["value_key"] not in scopes["input"]:
                        rule_taint[rid] = True
                        fifo_desync[rid] = True
                        fifo[rid].clear()
                    elif not fifo_desync[rid]:
                        fifo[rid].append(scopes["input"][r["value_key"]])
                elif ev.get("op") == r["dequeue_op"]:
                    if tainted["output"] or not scopes["output"] or r["value_key"] not in scopes["output"]:
                        rule_taint[rid] = True
                        fifo_desync[rid] = True
                        fifo[rid].clear()
                    elif not fifo_desync[rid]:
                        got = scopes["output"][r["value_key"]]
                        if not fifo[rid] or fifo[rid][0] != got:
                            rule_status[rid] = "violated"
                        else:
                            fifo[rid].pop(0)
            elif kind == "linearizable":
                opn = ev.get("op")
                if opn == r["write_op"]:
                    if tainted["input"]:
                        rule_taint[rid] = True
                        linear[rid].clear()
                    elif scopes["input"]:
                        m = scopes["input"]
                        k, ver, val = m[r["key"]], m[r["version_key"]], m.get(r.get("value_key", ""))
                        if k in linear[rid]:
                            pv, pval = linear[rid][k]
                            if ver < pv or (ver == pv and val != pval):
                                rule_status[rid] = "violated"
                        if k not in linear[rid] or ver >= linear[rid][k][0]:
                            linear[rid][k] = (ver, val)
                elif opn == r["read_op"]:
                    if tainted["output"]:
                        rule_taint[rid] = True
                        linear[rid].clear()
                    elif scopes["output"]:
                        m = scopes["output"]
                        k, ver, val = m[r["key"]], m[r["version_key"]], m.get(r.get("value_key", ""))
                        if k in linear[rid]:
                            pv, pval = linear[rid][k]
                            if ver < pv or (ver == pv and val != pval):
                                rule_status[rid] = "violated"
            elif kind == "since":
                if any(tainted.values()):
                    rule_taint[rid] = True
                    since_gap[rid] = True
                else:
                    qv = py_eval_expr(r["q_expr"], scopes, tainted, prev_state[rid], False)
                    pv = py_eval_expr(r["p_expr"], scopes, tainted, prev_state[rid], False)
                    if qv is True:
                        since_seen_q[rid] = True
                        since_p_held[rid] = True
                        since_gap[rid] = False
                    elif since_seen_q[rid] and pv is False:
                        since_p_held[rid] = False
                    aw = True if "assert_when" not in r else (
                        py_eval_expr(r["assert_when"], scopes, tainted, prev_state[rid], False) is True
                    )
                    if aw:
                        if since_gap[rid]:
                            rule_taint[rid] = True
                        elif not since_seen_q[rid] or not since_p_held[rid]:
                            rule_status[rid] = "violated"
            elif kind == "precedes":
                tg = py_eval_expr(r["trigger"], scopes, tainted, prev_state[rid], False) is True
                ta = py_eval_expr(r["target"], scopes, tainted, prev_state[rid], False) is True
                if r.get("allow_same_step") and tg:
                    prec_seen[rid] = True
                    prec_gap[rid] = False
                if ta:
                    if prec_gap[rid]:
                        rule_taint[rid] = True
                    elif not prec_seen[rid]:
                        rule_status[rid] = "violated"
                if not r.get("allow_same_step") and tg:
                    prec_seen[rid] = True
                    prec_gap[rid] = False
            elif kind == "eventually_within":
                tr_t = expr_tainted(r["trigger"], tainted)
                ta_t = expr_tainted(r["target"], tainted)
                if tr_t or ta_t:
                    rule_taint[rid] = True
                tg = (not tr_t) and (py_eval_expr(r["trigger"], scopes, tainted, prev_state[rid], False) is True)
                ta = (not ta_t) and (py_eval_expr(r["target"], scopes, tainted, prev_state[rid], False) is True)
                # Expire overdue obligations BEFORE clearing active obligations on target hit.
                while pending_ev[rid] and step > pending_ev[rid][0][0]:
                    _, sg = pending_ev[rid].pop(0)
                    if sg or rule_taint[rid]:
                        rule_taint[rid] = True
                    else:
                        rule_status[rid] = "violated"
                if ta:
                    pending_ev[rid].clear()
                elif tg:
                    if r["window_steps"] == 0:
                        if not ta_t and not rule_taint[rid]:
                            rule_status[rid] = "violated"
                        else:
                            rule_taint[rid] = True
                    else:
                        pending_ev[rid].append((step + r["window_steps"], ta_t))
            if tainted["state"]:
                prev_state[rid] = None
                if kind == "action_contract":
                    rule_taint[rid] = True
            elif scopes["state"] is not None:
                prev_state[rid] = scopes["state"]

    for r in spec["rules"]:
        rid = r["id"]
        if r["kind"] == "eventually_within" and pending_ev[rid]:
            _, sg = pending_ev[rid][0]
            if sg or rule_taint[rid] or saw_gap:
                rule_taint[rid] = True
            else:
                rule_status[rid] = "violated"
        if rule_status[rid] != "violated" and (rule_taint[rid] or saw_gap):
            rule_status[rid] = "inconclusive_due_to_gap"

    if enforce_causal_order and not causal_ok:
        return "violated"
    if any(v == "violated" for v in rule_status.values()):
        return "violated"
    if saw_gap or (enforce_causal_order and causal_gap_obscured) or any(
        v == "inconclusive_due_to_gap" for v in rule_status.values()
    ):
        return "inconclusive_due_to_gap"
    return "satisfied"


class TestFormalOracleAndBundles(unittest.TestCase):
    def setUp(self) -> None:
        self.cli = find_cli()
        self.repo = Path(__file__).resolve().parent.parent
        self.queue_spec_path = self.repo / "examples" / "bounded_queue_case" / "bounded_queue_spec.json"
        self.queue_spec = json.loads(self.queue_spec_path.read_text(encoding="utf-8"))

    def _run(self, *args: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run([str(self.cli), *args], text=True, capture_output=True, check=False)

    def test_cross_check_native_monitor_vs_python_oracle(self) -> None:
        cases = [
            (
                "passing_queue",
                [
                    {"event_id": 1, "actor_id": 1, "seq_in_actor": 1, "op": "enqueue",
                     "state": b'{"size":1,"cap":4,"enqueued":1,"dequeued":0}', "input": b'{"item":"A"}'},
                    {"event_id": 2, "actor_id": 2, "seq_in_actor": 1, "op": "dequeue", "deps": [1],
                     "state": b'{"size":0,"cap":4,"enqueued":1,"dequeued":1}', "output": b'{"item":"A"}'},
                ],
                self.queue_spec,
                True,
            ),
            (
                "conservation_bug",
                [
                    {"event_id": 1, "actor_id": 1, "seq_in_actor": 1, "op": "enqueue",
                     "state": b'{"size":1,"cap":4,"enqueued":1,"dequeued":0}', "input": b'{"item":"A"}'},
                    {"event_id": 2, "actor_id": 2, "seq_in_actor": 1, "op": "dequeue", "deps": [1],
                     "state": b'{"size":0,"cap":4,"enqueued":1,"dequeued":2}', "output": b'{"item":"A"}'},
                ],
                self.queue_spec,
                True,
            ),
            (
                "fifo_mismatch",
                [
                    {"event_id": 1, "actor_id": 1, "seq_in_actor": 1, "op": "enqueue",
                     "state": b'{"size":1,"cap":4,"enqueued":1,"dequeued":0}', "input": b'{"item":"A"}'},
                    {"event_id": 2, "actor_id": 1, "seq_in_actor": 2, "op": "enqueue", "deps": [1],
                     "state": b'{"size":2,"cap":4,"enqueued":2,"dequeued":0}', "input": b'{"item":"B"}'},
                    {"event_id": 3, "actor_id": 2, "seq_in_actor": 1, "op": "dequeue", "deps": [2],
                     "state": b'{"size":1,"cap":4,"enqueued":2,"dequeued":1}', "output": b'{"item":"B"}'},
                ],
                self.queue_spec,
                True,
            ),
            (
                "reordered_causal_dep",
                [
                    {"event_id": 2, "actor_id": 2, "seq_in_actor": 1, "op": "dequeue", "deps": [1],
                     "state": b'{"size":0,"cap":4,"enqueued":1,"dequeued":1}', "output": b'{"item":"A"}'},
                    {"event_id": 1, "actor_id": 1, "seq_in_actor": 1, "op": "enqueue",
                     "state": b'{"size":1,"cap":4,"enqueued":1,"dequeued":0}', "input": b'{"item":"A"}'},
                ],
                self.queue_spec,
                True,
            ),
            (
                "truncated_snapshot",
                [
                    {"event_id": 1, "actor_id": 1, "seq_in_actor": 1, "op": "enqueue",
                     "event_flags": 0x09, "input": b'{"item":"A"}'},
                ],
                self.queue_spec,
                True,
            ),
            (
                "gap_discontinuity",
                [
                    {"event_id": 1, "actor_id": 1, "seq_in_actor": 2, "kind": 7, "op": "gap",
                     "gap": (1, 2, 2, 1)},
                    {"event_id": 2, "actor_id": 1, "seq_in_actor": 3, "op": "dequeue", "deps": [1],
                     "state": b'{"size":0,"cap":4,"enqueued":1,"dequeued":1}', "output": b'{"item":"lost"}'},
                ],
                self.queue_spec,
                True,
            ),
            (
                "stale_read_linearizable",
                [
                    {"event_id": 1, "actor_id": 1, "seq_in_actor": 1, "op": "put",
                     "input": b'{"k":"x","v":1,"val":"a"}'},
                    {"event_id": 2, "actor_id": 1, "seq_in_actor": 2, "op": "put", "deps": [1],
                     "input": b'{"k":"x","v":2,"val":"b"}'},
                    {"event_id": 3, "actor_id": 2, "seq_in_actor": 1, "op": "get", "deps": [2],
                     "output": b'{"k":"x","v":1,"val":"a"}'},
                ],
                {"spec_version": 1, "spec_id": "lin_oracle", "rules": [
                    {"id": "lin", "kind": "linearizable", "write_op": "put", "read_op": "get",
                     "key": "k", "version_key": "v", "value_key": "val"}
                ]},
                True,
            ),
            (
                "since_and_always_violated",
                [
                    {"event_id": 1, "actor_id": 1, "seq_in_actor": 1, "op": "start",
                     "state": b'{"locked":true,"ok":true}'},
                    {"event_id": 2, "actor_id": 1, "seq_in_actor": 2, "op": "step", "deps": [1],
                     "state": b'{"locked":false,"ok":true}'},
                    {"event_id": 3, "actor_id": 1, "seq_in_actor": 3, "op": "commit", "deps": [2],
                     "state": b'{"locked":false,"ok":true}'},
                ],
                {"spec_version": 1, "spec_id": "since_oracle", "rules": [
                    {"id": "alw", "kind": "always", "expr": {"op": "field", "scope": "state", "key": "ok"}},
                    {"id": "snc", "kind": "since",
                     "p_expr": {"op": "field", "scope": "state", "key": "locked"},
                     "q_expr": {"op": "eq", "args": [{"op": "field", "scope": "meta", "key": "op"}, {"op": "string", "value": "start"}]},
                     "assert_when": {"op": "eq", "args": [{"op": "field", "scope": "meta", "key": "op"}, {"op": "string", "value": "commit"}]}},
                ]},
                True,
            ),
            (
                "eventually_within_unresolved",
                [
                    {"event_id": 1, "actor_id": 1, "seq_in_actor": 1, "op": "req"},
                    {"event_id": 2, "actor_id": 1, "seq_in_actor": 2, "op": "wait", "deps": [1]},
                ],
                {"spec_version": 1, "spec_id": "ev_oracle", "rules": [
                    {"id": "ev", "kind": "eventually_within", "window_steps": 3,
                     "trigger": {"op": "eq", "args": [{"op": "field", "scope": "meta", "key": "op"}, {"op": "string", "value": "req"}]},
                     "target": {"op": "eq", "args": [{"op": "field", "scope": "meta", "key": "op"}, {"op": "string", "value": "ack"}]}},
                ]},
                True,
            ),
            (
                "eventually_within_late_target",
                [
                    {"event_id": 1, "actor_id": 1, "seq_in_actor": 1, "op": "req"},
                    {"event_id": 2, "actor_id": 1, "seq_in_actor": 2, "op": "noop", "deps": [1]},
                    {"event_id": 3, "actor_id": 1, "seq_in_actor": 3, "op": "ack", "deps": [2]},
                ],
                {"spec_version": 1, "spec_id": "ev_late_oracle", "rules": [
                    {"id": "ev", "kind": "eventually_within", "window_steps": 1,
                     "trigger": {"op": "eq", "args": [{"op": "field", "scope": "meta", "key": "op"}, {"op": "string", "value": "req"}]},
                     "target": {"op": "eq", "args": [{"op": "field", "scope": "meta", "key": "op"}, {"op": "string", "value": "ack"}]}},
                ]},
                True,
            ),
            (
                "action_contract_state_tainted_nonmatching_op",
                [
                    {"event_id": 1, "actor_id": 1, "seq_in_actor": 1, "op": "init",
                     "state": b'{"size":0}'},
                    {"event_id": 2, "actor_id": 1, "seq_in_actor": 2, "op": "enqueue", "deps": [1],
                     "event_flags": 0x09},
                    {"event_id": 3, "actor_id": 1, "seq_in_actor": 3, "op": "dequeue", "deps": [2],
                     "state": b'{"size":0}'},
                ],
                {"spec_version": 1, "spec_id": "ac_taint_oracle", "rules": [
                    {"id": "dc", "kind": "action_contract", "op": "dequeue",
                     "pre": {"op": "gt", "args": [{"op": "field", "scope": "state", "key": "size"}, {"op": "int", "value": 0}]}},
                ]},
                True,
            ),
            (
                "duplicate_seq_in_actor",
                [
                    {"event_id": 1, "actor_id": 1, "seq_in_actor": 5, "op": "a"},
                    {"event_id": 2, "actor_id": 1, "seq_in_actor": 5, "op": "b"},
                ],
                {"spec_version": 1, "spec_id": "dup_seq_oracle", "rules": []},
                True,
            ),
        ]

        with tempfile.TemporaryDirectory(prefix="replayfold_formal_oracle_") as tmp:
            t = Path(tmp)
            for name, events, spec, enforce_co in cases:
                expected = py_reference_monitor(events, spec, enforce_causal_order=enforce_co)
                tr_p = t / f"{name}.rftb"
                sp_p = t / f"{name}.json"
                tr_p.write_bytes(build_rftb(events, trace_id=10))
                sp_p.write_text(json.dumps(spec), encoding="utf-8")
                args = ["check-cpg", str(tr_p), "--spec", str(sp_p)]
                if enforce_co:
                    args.append("--enforce-causal-order")
                res = self._run(*args)
                exp_ec = {"satisfied": 0, "violated": 1, "inconclusive_due_to_gap": 3}[expected]
                self.assertEqual(res.returncode, exp_ec, f"{name}: stdout={res.stdout} stderr={res.stderr}")
                payload = json.loads(res.stdout)
                self.assertEqual(payload["report"]["status"], expected, name)

    def test_tla_smt_exports_and_bundle_cli(self) -> None:
        events = [
            {"event_id": 1, "actor_id": 1, "seq_in_actor": 1, "op": "enqueue",
             "state": b'{"size":1,"cap":4,"enqueued":1,"dequeued":0}', "input": b'{"item":"m1"}'},
            {"event_id": 2, "actor_id": 2, "seq_in_actor": 1, "op": "dequeue", "deps": [1],
             "state": b'{"size":0,"cap":4,"enqueued":1,"dequeued":1}', "output": b'{"item":"m1"}'},
        ]
        with tempfile.TemporaryDirectory(prefix="replayfold_bundle_cli_") as tmp:
            t = Path(tmp)
            tr_p = t / "queue.rftb"
            tla_dir = t / "tla_out"
            smt_p = t / "query.smt2"
            bun_p = t / "proof.rfbundle"
            tr_p.write_bytes(build_rftb(events, trace_id=55))

            # TLA+ export + schema validation.
            r_tla = self._run("export-tla", str(tr_p), "--spec", str(self.queue_spec_path),
                              "--out-dir", str(tla_dir))
            self.assertEqual(r_tla.returncode, 0, r_tla.stderr)
            ndjson_lines = (tla_dir / "trace.ndjson").read_text(encoding="utf-8").splitlines()
            self.assertEqual(len(ndjson_lines), 2)
            for idx, line in enumerate(ndjson_lines):
                rec = json.loads(line)
                self.assertEqual(rec["step"], idx)
                self.assertIn("merkle_leaf_hex", rec)
                self.assertEqual(len(rec["merkle_leaf_hex"]), 64)
            tla_text = (tla_dir / "TraceSpec.tla").read_text(encoding="utf-8")
            self.assertIn("---- MODULE TraceSpec ----", tla_text)
            self.assertIn("====\n", tla_text)
            self.assertIn("SPECIFICATION Spec", (tla_dir / "TraceSpec.cfg").read_text(encoding="utf-8"))

            # SMT-LIB2 export + independent S-expression parse check.
            r_smt = self._run("export-smt", str(tr_p), "--spec", str(self.queue_spec_path),
                              "--out", str(smt_p))
            self.assertEqual(r_smt.returncode, 0, r_smt.stderr)
            smt_text = smt_p.read_text(encoding="utf-8")
            sexps = parse_sexp(smt_text)
            heads = [s[0] for s in sexps if isinstance(s, list) and s]
            self.assertIn("set-logic", heads)
            self.assertIn("push", heads)
            self.assertIn("pop", heads)
            self.assertIn("check-sat", heads)
            self.assertNotIn("get-model", heads)

            # Lossy folded RFTF must be rejected by check-cpg (exit 2).
            lossy_p = t / "lossy.rftf"
            r_lf = self._run("fold-cpg", str(tr_p), "--out", str(lossy_p),
                             "--mode", "observational", "--drop-snapshots")
            self.assertEqual(r_lf.returncode, 0, r_lf.stderr)
            r_lc = self._run("check-cpg", str(lossy_p), "--spec", str(self.queue_spec_path))
            self.assertEqual(r_lc.returncode, 2, r_lc.stdout)
            self.assertIn("lossy_folded_trace", r_lc.stdout)

            # Create & verify .rfbundle with TLA+ and SMT attached.
            r_bc = self._run(
                "bundle-create", str(tr_p), "--spec", str(self.queue_spec_path),
                "--out", str(bun_p), "--include-tla", "--include-smt", "--enforce-causal-order",
            )
            self.assertEqual(r_bc.returncode, 0, r_bc.stderr)
            jbc = json.loads(r_bc.stdout)
            self.assertEqual(jbc["monitor_status"], "satisfied")

            r_bv = self._run(
                "bundle-verify", str(bun_p),
                "--expected-spec-hash", jbc["spec_hash"],
                "--expected-root", jbc["trace_merkle_root"],
                "--require-causal-order",
            )
            self.assertEqual(r_bv.returncode, 0, r_bv.stderr)
            jbv = json.loads(r_bv.stdout)
            self.assertTrue(jbv["monitor_rechecked"])
            self.assertTrue(jbv["causal_order_checked"])
            self.assertEqual(jbv["trace_format"], "rftb")
            self.assertTrue(jbv["has_tla"])
            self.assertTrue(jbv["has_smt"])

            # --require-causal-order rejects bundle built without --enforce-causal-order.
            noco_p = t / "noco.rfbundle"
            r_nc = self._run("bundle-create", str(tr_p), "--spec", str(self.queue_spec_path),
                             "--out", str(noco_p))
            self.assertEqual(r_nc.returncode, 0, r_nc.stderr)
            r_ncv = self._run("bundle-verify", str(noco_p), "--require-causal-order")
            self.assertEqual(r_ncv.returncode, 2, r_ncv.stdout)
            self.assertIn("causal_order_not_checked", r_ncv.stdout)

            # Tamper byte -> exit 2.
            bad_p = t / "tampered.rfbundle"
            raw = bytearray(bun_p.read_bytes())
            raw[len(raw) // 2] ^= 0x01
            bad_p.write_bytes(bytes(raw))
            r_bad = self._run("bundle-verify", str(bad_p))
            self.assertEqual(r_bad.returncode, 2)


if __name__ == "__main__":
    unittest.main()
