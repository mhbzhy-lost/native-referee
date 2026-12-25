# native-referee — Agent Guide

Independent, read-only RL-isomorphic verification engine for C++20 / C99 ABI / iOS / Android / HarmonyOS repositories.

## Common Workflows

- **Bootstrap or retrofit a business repository** (create a new tri-platform project, wire `.referee` submodule + fail-closed shims, configure `<repo>/spec/architecture.json`, add custom `ast-grep` rules, or set up trusted-SHA Linux CI):
  Follow `.agents/skills/bootstrapping-native-referee/SKILL.md` (with production templates in `.agents/skills/bootstrapping-native-referee/references/templates.md`).
- **Maintainer self-verification** (verify kernel lock, slot protocol, and all selftests):
  Run `./bin/verify-harness` — must pass with `skipped=0`.

## Hard Rules

- `referee/kernel/` is frozen and hash-locked by `spec/kernel.lock` (stdlib + `git` only, `<= 350` LOC/file, zero domain/tool literals). Never modify kernel files without an explicit Tier-A override (`MDE_ALLOW_KERNEL_EDIT=1` with `./bin/verify-harness --relock`).
- Keep `README.md`, `.agents/skills/`, and `templates/` 100% domain-neutral and sanitized (no company-internal URLs, usernames, or business-repo coupling).
- Host map symlinks: `CLAUDE.md` → `AGENTS.md`, `GEMINI.md` → `AGENTS.md`, `.claude/skills` → `.agents/skills`.
