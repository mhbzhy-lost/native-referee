# __PKG_NAME__ (`__PREFIX__`) — Agent Guide

RL-isomorphic engineering chassis for a clean-room cross-platform (iOS / Android / HarmonyOS) C++20 engine, host facades, and compat layer.
This file is the only map you need (other hosts symlink to it); see `README.md`, `REVIEW.md`, and `docs/<topic>.md` for onboarding and design rationale.

## 4-Step Closed Loop (always in this order)

1. `./doctor` — verify toolchain (add `--install-hooks` once per clone to install the `pre-commit` referee hook). Needs Xcode CLT plus `cmake`, `ninja`, `ccache`, `ast-grep`.
2. Write code + tests only; the table below wires every build. Adding a cross-platform API? Follow `.agents/skills/add-triplatform-api/SKILL.md` first.
3. `./verify-fast` (incremental, `--no-cache` forces rebuild) — L0 sensors + every target, `skipped=0`; on failure read the `fix_hint:` line before editing.
4. `./verify-gate` (anti-cheat + uncached rebuild) → commit as `feat|fix|chore(scope): <subject>`, no AI signature.

## Zero-Config Auto-Discovery (`CMakeLists.txt` globs and referee slots link the rest)

| You add | Automatically compiled & linked | Automatically applied |
|---|---|---|
| `core/src/*.cpp` | into every test target | C++20, ASan, `-Wall -Wextra -Werror`, `-DMDE_TEST_ALLOC_COUNTERS=1` |
| `tests/core/*_test.cpp` | all `core/src/*.cpp` | default vectors `spec/vectors/chassis_smoke_vectors.json` via argv[1] |
| `tests/adapters/ios_*_test.mm` | core + `adapters/ios/*.mm` | ObjC++ ARC, `-framework Foundation`, ad-hoc `codesign` |
| `tests/adapters/android_*_test.cpp` | core + `adapters/android/*.cpp` | `-I tests/shims/sysroot` |
| `tests/adapters/harmony_*_test.cpp` | core + `adapters/harmony/*.cpp` | `-I tests/shims/sysroot` |
| `spec/vectors/*.json` + `MDE_SET_VECTOR_FILE` | — | `vectors_run` must equal that file's entry count |
| `rules/<id>.yml` + `rule_tests/<id>-test.yml` | ast-grep rule | findings fail verify-fast as `[L0:<id>]`; `ast-grep test --config sgconfig.yml --skip-snapshot-tests` |

## 3 Micro-Contracts

- `include/__PREFIX__/__PREFIX___c_api.h` stays pure C99 (`(void)` zero-arg declarations, no C++/platform headers); platform glue lives only in `adapters/<platform>/` (≤ 200 LOC, stateless, no `std::mutex`/`std::thread`).
- Protocol wire constants stay `MDE_*` (`MDE_CHECK`, `MDE_RECORD_VECTOR`, `MDE_PRINT_STATS`, `MDE_TEST_EXIT_CODE`, `MDE_SET_VECTOR_FILE`, `tests/include/mde_check.h`, `MDE_TEST_ALLOC_COUNTERS`) while public API symbols use `__PREFIX___*` / `__PREFIX_UPPER___*`.
- Every test ends with `MDE_PRINT_STATS(); return MDE_TEST_EXIT_CODE();` and calls `MDE_RECORD_VECTOR()` once per vector; track allocated buffers via `mde_test_note_buffer_alloc()` / `mde_test_note_buffer_free()` so live buffers return to `0`.

## Referee (three layers)

- Layer 1 microkernel (`native-referee` / `.referee`): contracts, scheduler, distiller, guard, telemetry — stdlib + `git` only.
- Layer 2 CLI: root shims `./doctor`, `./verify-fast`, `./verify-gate`, `./calibrate` via `scripts/referee-exec.sh`.
- Layer 3 slots: `ast-grep` rules (`rules/`, `rule_tests/`), C99 header/docs sensors, CMake + Ninja + ccache build.

## Repository Zones

Top-level scaffold dirs: `core`, `evals`, `include`, `rule_tests`, `rules`, `scripts`, `spec`, `tests`.

- **Protected Truth & Referee Zone**: `spec/`, `rules/`, `rule_tests/`, `tests/include/mde_check.h`, `tests/shims/sysroot/`, `scripts/referee-exec.sh`, `scripts/protected-zone-guard.py`, `evals/tasks/`, `.agents/skills/add-triplatform-api/SKILL.md`, `.agents/skills/evolve-referee-slot/SKILL.md`, `AGENTS.md`, `CLAUDE.md`, `CMakeLists.txt`, `sgconfig.yml`.
- **Writable Implementation Zone**: `include/__PREFIX__/`, `core/src/`, `adapters/<platform>/`, `platforms/<platform>/`, `compat/src/*.cpp`, `vendor/<lib>/`, `packaging/<target>/`, `examples/<name>/`, `scripts/run-tsan-concurrency.sh`.
- **Documentation, CI & Tests**: `README.md`, `REVIEW.md`, `CODEOWNERS`, `Dockerfile.ci`, `docs/<topic>.md`, `tests/core/`, `tests/adapters/*`, `tests/facades/*`.

## Commands

- `./doctor` (`--json`, `--install-hooks`) · `./verify-fast` (`--no-cache`, `--filter <name>`) · `./verify-gate` (`--base <ref>`)
- `ast-grep test --config sgconfig.yml --skip-snapshot-tests` · `./calibrate slo` · `./calibrate canary`

## Project Skills & Host Map

- `.agents/skills/add-triplatform-api/SKILL.md` — 5-step checklist, minimal per-layer templates, and anti-patterns for adding a C99 ABI function across iOS, Android JNI, and HarmonyOS NAPI.
- `.agents/skills/evolve-referee-slot/SKILL.md` — mandatory 4-step human-in-the-loop workflow (live scan → Checkpoint #1 → YAML + tests → Checkpoint #2) for adding or tightening rules.
- Host map: `CLAUDE.md`, `GEMINI.md`, `QWEN.md` → `AGENTS.md` and `.claude/skills` → `.agents/skills` (symlinks; single source of truth).

## Hard Rules

- Clean-room isolation: public symbols use `__PREFIX__` / `__PREFIX_UPPER__` / `__PKG_NAME__`; test harness wire constants stay `MDE_*`.
- Zero external packages beyond system toolchain: `clang++`, `codesign`, `git`, Python 3.11+ stdlib, `cmake`, `ninja`, `ccache`, `ast-grep`.
- Zero silent skips: required suites must pass with `skipped=0`.
- Keep this file `<= 75` lines; every backticked path containing `/` (without `*` or `<placeholder>`) must exist on disk.
