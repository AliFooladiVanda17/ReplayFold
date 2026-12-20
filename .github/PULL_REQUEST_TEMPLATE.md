## Summary
- What changed and why:
- Related contract/ADR updated (`docs/DESIGN.md`, `docs/TRACE.md`, `schemas/*.json`):

## Verification Evidence
List only commands actually run and their real outcomes (mark unavailable checks explicitly).

- [ ] Debug & Release build (`0` new warnings)
- [ ] CTest (`test_json_trace`, `test_case_a`, `test_case_b`, `test_reduce`, `test_faults`, `test_timetravel`)
- [ ] Python suite (`python -m unittest discover -s tests -p "test_*.py" -v`)
- [ ] `docs/index.html` rebuilt & `--check-drift` passed (if engine/viewer changed)
- [ ] No proprietary data, credentials, `.agents/` edits, or fabricated measurements

## Notes / Remaining Risks
- Unverified platforms or follow-up checks:
