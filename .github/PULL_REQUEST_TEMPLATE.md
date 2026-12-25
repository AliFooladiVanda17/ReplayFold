## Summary
- What changed and why:
- Related docs/ADRs/schemas updated (`docs/DESIGN.md`, `docs/TRACE.md`, `docs/C_SDK.md`, `docs/FORMAL_VALIDATION.md`, `schemas/*.json`):

## Verification Evidence
List only commands actually executed and their exact observed outcomes. Mark unavailable platforms or tools explicitly.

- [ ] Built cleanly with zero new warnings (all applicable local presets / ASan / UBSan)
- [ ] CTest passed (`23/23` per tested build configuration)
- [ ] Python oracle & bridge suite passed (`python -m unittest discover -s tests -p "test_*.py" -v`)
- [ ] Studio JS checks passed (`node --check web/studio/*.js` and `node --test tests/test_studio_core.mjs`)
- [ ] `clang-format --dry-run --Werror` passed on edited C/C++ files
- [ ] `python tools/report.py --check-drift` passed (if `web/` or offline viewer changed)
- [ ] Live headless Chrome check completed (if `web/studio/` changed)
- [ ] Synthetic data only — no proprietary traces, secrets, `dist/` archives, or `.agents/` edits

## Notes / Unverified Platforms
- List any CI-only or unavailable environments (e.g., Linux/TSan, macOS, `z3`/`cvc5`/`tlc`):
