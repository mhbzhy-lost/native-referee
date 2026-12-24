# Legacy Dynamic Engine (Agent Map)

Single source of truth for agent navigation. Read `.agents/skills/add-triplatform-api/SKILL.md` before editing. On failure, read the `fix_hint:` line first.

## Commands
- `doctor` (run via native-referee)
- `verify-fast` (run via native-referee)
- `verify-gate` (run via native-referee)

## Repository Zones
- `core/` — C++20 core implementation (<= 800 lines per file)
- `include/` — pure C99 public ABI header (`include/mde/mde_c_api.h`)
- `adapters/` — thin iOS/Android/Harmony glue (<= 200 lines per file)
- `platforms/` — host-language facades (Swift/Java/ArkTS)
- `tests/` — core, adapter & facade tests (`tests/include/mde_check.h`)
- `spec/` — architecture, dependencies & golden vectors
- `rules/` — ast-grep declarative AST rules
- `rule_tests/` — paired ast-grep rule tests
- `scripts/` — build & smoke scripts
- `vendor/` — vendored third-party QuickJS C99 core
- `compat/` — compat runtime layer
- `docs/` — architecture decisions & plans
- `examples/` — example integrations
- `packaging/` — packaging scripts
- `evals/` — evaluation assets

## Host Map
- `CLAUDE.md` -> symlink to `AGENTS.md`
