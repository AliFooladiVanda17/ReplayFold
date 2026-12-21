# ReplayFold Trace Format (`replayfold.trace`, v1)

ReplayFold stores synthetic discrete-event simulations as UTF-8 **JSON Lines** (one RFC 8259 JSON object per line, LF-terminated).

## 1. Record Structure

### Line 1: Header Record
```json
{"record_type":"header","format":"replayfold.trace","schema_version":1,"model":"retry","seed":"17","event_count":4,"generator":"golden-retry-v1"}
```

Required fields:
- `record_type`: `"header"`
- `format`: `"replayfold.trace"`
- `schema_version`: JSON integer `1`
- `model`: `"retry"` or `"dispatch"`
- `seed`: canonical unsigned 64-bit decimal string
- `event_count`: non-negative JSON integer matching the exact number of following event lines (`0` is valid and clean)

Optional fields:
- `generator`: bounded UTF-8 string (max 128 bytes) identifying synthetic generator provenance
- `queue_limit`: positive JSON integer (max `4096` by default) specifying the simulated in-flight queue capacity (defaults to `4096`)
- `ordered`: boolean indicating whether lines are guaranteed monotonic in `(tick, event_id)` (defaults to `true`)

Unknown header fields are rejected in v1.

### Lines 2..N+1: Event Records
```json
{"record_type":"event","event_id":"37","tick":"37","actor":"0","action":"STEP","payload":{"command_id":"42"}}
{"record_type":"event","event_id":"4","tick":"4","emit_tick":"2","actor":"A","action":"REDELIVER","payload":{},"causal_ref":"2"}
```

Required fields:
- `record_type`: `"event"`
- `event_id`: canonical unsigned 64-bit decimal string, `>= 1`, unique across the trace
- `tick`: canonical unsigned 64-bit decimal string (virtual delivery tick)
- `actor`: non-empty UTF-8 string (max 64 bytes, no control chars `U+0000..U+001F` or `DEL`)
- `action`: model-specific action string
- `payload`: JSON object matching the strict key set for `action`

Optional fields:
- `emit_tick`: canonical unsigned 64-bit decimal string, must satisfy `emit_tick <= tick`
- `causal_ref`: canonical unsigned 64-bit decimal string (required on `REDELIVER`, forbidden on all other actions)
- `fault`: `"interrupted_write"` (allowed on `SAVE`) or `"drop"` (allowed on `STEP`, `SAVE`, `RESTART`, `RELEASE`)

Unknown event or payload fields are rejected in v1.

### Per-Model Actions & Payloads

| Model | Action | Required `payload` | `causal_ref` |
| --- | --- | --- | --- |
| `retry` | `STEP` | `{"command_id":"<int64 decimal string>"}` | forbidden |
| `retry` | `SAVE` | `{}` | forbidden |
| `retry` | `RESTART` | `{}` | forbidden |
| `dispatch` | `REQUEST` | `{"bay":"<utf8>","reservation_id":"<int64 decimal string>"}` | forbidden |
| `dispatch` | `RELEASE` | `{"bay":"<utf8>","reservation_id":"<int64 decimal string>"}` | forbidden |
| `dispatch` | `REDELIVER` | `{}` | required |

## 2. Canonical Decimal String Encoding

To keep 64-bit integers exact across C++, Python, and JavaScript (`Number.MAX_SAFE_INTEGER = 2^53 - 1`):
- Unsigned 64-bit fields (`event_id`, `tick`, `emit_tick`, `seed`, `causal_ref`): match `^(0|[1-9][0-9]*)$` within `[0, 18446744073709551615]`; `event_id` and `causal_ref` must be `>= 1`.
- Signed 64-bit fields (`command_id`, `reservation_id`): match `^-?(0|[1-9][0-9]*)$` (no `"-0"`) within `[-9223372036854775808, 9223372036854775807]`. Values `<= 0` are parsed successfully and rejected by the simulator as `invalid_history`.
- Leading zeros, `+` prefixes, hex prefixes, whitespace, decimals, and exponents are rejected as `malformed_input`.
- Comparisons always use numeric integer order, never lexicographic string order.

## 3. Strict Validation & Rejection Rules

- Valid UTF-8 only; reject UTF-8 BOM (`EF BB BF`), overlong encodings, lone surrogates, invalid surrogate pairs, codepoints `> U+10FFFF`, and NUL (`\u0000`).
- Strict RFC 8259 JSON per line; reject duplicate object keys at any nesting level **after** JSON unescaping (e.g., `{"a":1,"\u0061":2}`).
- Reject comments, trailing commas, `NaN`, `Infinity`, unescaped control characters, trailing garbage after `}`, blank lines, mismatched `event_count`, and missing trailing newline on non-empty files.
- Writers emit LF (`\n`) using binary mode on Windows. Readers accept LF and CRLF, and reject bare `\r`.
- Actionable errors report `(line, col)` on stderr and exit with status `2` (`malformed_input`) or `4` (`resource_exhaustion`).
- Strict JSON Schema note: JSON Schema `maxLength` counts Unicode codepoints, whereas the C++ parser enforces byte limits (`64` UTF-8 bytes for `actor`/`bay`, `128` UTF-8 bytes for `generator`, `256` UTF-8 bytes for generic strings).
- Traces are pure data; never evaluate trace strings as code, HTML, or shell commands.

## 4. Resource Limits

| Limit | Default (in-memory) | Opt-in streaming mode | Verdict on exceed |
| --- | ---: | ---: | --- |
| Max file size | 64 MiB | 512 MiB | `resource_exhaustion` (`4`) |
| Max line length | 16 KiB | 16 KiB | `resource_exhaustion` (`4`) |
| Max JSON nesting depth | 16 | 16 | `resource_exhaustion` (`4`) |
| Max keys per JSON object | 32 | 32 | `resource_exhaustion` (`4`) |
| Max string bytes | 256 | 256 | `resource_exhaustion` (`4`) |
| Max events | 100,000 | 1,000,000 | `resource_exhaustion` (`4`) |
| Max distinct actors / bays | 4,096 | 4,096 | `resource_exhaustion` (`4`) |
| Simulated queue limit | 4,096 | 4,096 | `resource_exhaustion` (`4`) |

Streaming mode (`--stream`) enforces strict monotonic `(tick, event_id)` ordering (`"ordered": false` is rejected), uses a compact open-addressed `event_id` uniqueness table (`16 MiB` at `1,000,000` events) plus an `O(queue_limit)` delayed-event min-heap. Zero false positives hold for simulated queue limits; when `emit_tick` is non-monotonic across non-overlapping intervening intervals, the single-pass heap can miss an overflow or report a different `event_id` than the full lookahead sweep (`CheckSimulatedQueueLimit`). Note also that `dispatch` retains `O(events)` release/reservation observer history (`~159 MiB` peak RSS at `1,000,000` events vs `~29 MiB` for `retry`).
