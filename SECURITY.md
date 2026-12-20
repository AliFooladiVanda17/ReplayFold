# Security Policy

ReplayFold is a local, offline developer tool operating solely on synthetic discrete-event simulation traces.

## Reporting a Vulnerability

**No public security contact email has been designated yet.** Before any public release, the repository owner must publish a real monitored contact or enable GitHub Private Vulnerability Reporting. Do not submit exploit details against unconfigured addresses.

## Threat Model & Built-in Defenses

ReplayFold treats every trace file, identifier string, and embedded JSON payload as untrusted data:

- **Strict parsing (`src/json_strict.cpp`, `src/trace.cpp`)**: rejects invalid UTF-8, BOM, overlong encodings, lone surrogates, NUL bytes, duplicate object keys after JSON unescaping, unknown fields, mismatched `event_count`, bare CR, and truncated records without trailing newlines.
- **Bounded resource limits**: enforces file size (64 MiB default), line length (16 KiB), nesting depth (16), object key count (32), string byte length (256), event count (100,000 default), actors/bays (4,096), and simulated queue limit (4,096).
- **Safe file handling**: `WriteFileAtomic` refuses overwrites and dangling symlinks unless `--force` is specified, creates temporary files exclusively (`CREATE_NEW` / `O_CREAT | O_EXCL | O_NOFOLLOW`), and validates output paths before running multi-file commands.
- **No code execution from trace data**: traces are never parsed as code, HTML, or shell commands. Exported `test_regression.py` reads `trace.jsonl` and `manifest.json` as pure data and executes the CLI with `shell=False`.
- **Viewer XSS defenses**: embedded JSON escapes `<`, `>`, `&`, `U+2028`, and `U+2029`; DOM rendering uses `textContent` exclusively; HTML templates include a restrictive offline `Content-Security-Policy` blocking network requests.
- **Terminal hygiene**: stderr diagnostics sanitize control characters (`< 0x20` and `0x7F`).
- **CI hardening**: `.github/workflows/ci.yml` uses least-privilege `contents: read`, explicit timeouts, and third-party actions pinned to full 40-character commit SHAs.

## Out of Scope / Remaining Risks

- ReplayFold is not formally audited or certified for safety-critical or hostile multi-tenant deployments.
- Arbitrary third-party AI adapters (disabled by default) must not receive private or proprietary traces without explicit operator authorization.
