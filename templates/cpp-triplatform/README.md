# __PKG_NAME__

Clean-room cross-platform (iOS / Android / HarmonyOS) C++20 engine chassis built with `native-referee`.

## Quick Start

```bash
./doctor --install-hooks   # verify toolchain and install pre-commit hook
./verify-fast              # incremental L0 sensors + build + tests (skipped=0)
./verify-gate              # anti-cheat checks + uncached rebuild gate
```

Requirements: Xcode CLT (or `clang++`), `cmake`, `ninja`, `ccache`, `ast-grep`, `git`, and Python 3.11+.

## Naming Contract

- **Public ABI & package symbols** use `__PKG_NAME__`, `__PREFIX___*`, and `__PREFIX_UPPER___*`.
- **Referee test-harness wire constants** stay `MDE_*` (`MDE_CHECK`, `MDE_RECORD_VECTOR`, `MDE_PRINT_STATS`, `MDE_TEST_EXIT_CODE`, `MDE_SET_VECTOR_FILE`, `tests/include/mde_check.h`, `MDE_TEST_ALLOC_COUNTERS`) so the referee runner can parse test output uniformly.

## Repository Layout

| Path | Purpose |
| --- | --- |
| `include/__PREFIX__/` | Pure C99 public ABI (`include/__PREFIX__/__PREFIX___c_api.h`) |
| `core/src/` | C++20 core implementation (auto-discovered by `CMakeLists.txt`) |
| `tests/core/` | Auto-discovered core unit tests |
| `tests/shims/sysroot/` | JNI / NAPI shims for adapter contract testing |
| `spec/` | Protected architecture spec and golden vectors |
| `rules/`, `rule_tests/` | Declarative `ast-grep` rules and paired fixtures |
| `evals/tasks/` | Evaluation tasks |
| `scripts/` | Referee CLI wrapper, protected-zone guard, TSan script |
| `.agents/skills/` | Project skills for agents |

## Guides

- [AGENTS.md](AGENTS.md) — single agent guide (`CLAUDE.md`, `GEMINI.md`, `QWEN.md` symlink here)
- [REVIEW.md](REVIEW.md) — review checklist and merge criteria
- [.agents/skills/add-triplatform-api/SKILL.md](.agents/skills/add-triplatform-api/SKILL.md) — add a C99 API across iOS, Android JNI, and HarmonyOS NAPI
- [.agents/skills/evolve-referee-slot/SKILL.md](.agents/skills/evolve-referee-slot/SKILL.md) — human-in-the-loop workflow for evolving referee rules
