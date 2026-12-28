# FFUBox Agent Guidelines

- **Search tools**: `rg` is NOT installed. Use `git grep` or `grep -En`.
- **Build & test targets**:
  - Primary shell target: `cmake --build build-dynarmic --target test_w10m_shell`
  - Shell scorecard script: `scripts/check_shell.sh`
  - Regression targets: `test_phase0_phase1` and `test_real_ntdll` (run with both `FFUBOX_FASTMEM=0` and `FFUBOX_FASTMEM=1`).
- **Debugging & code hygiene**:
  - Keep disassembly strictly narrow; focus on the exact faulting/diverging function or callsite.
  - Never commit speculative hacks that fake visuals (e.g., `NaN`-to-viewport fallbacks).
- **Context & state**:
  - Always check the last 2 sections of `docs/W10M_SHELL_MAP.md` and `git log -n 5` for the current state before starting work.
