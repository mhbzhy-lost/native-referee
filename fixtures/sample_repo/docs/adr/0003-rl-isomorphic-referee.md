# ADR 0003: Three-Layer RL-Isomorphic Referee Architecture

- **Status**: Accepted
- **Date**: 2026-12-24

## Context

Autonomous coding agents fail in traditional repositories due to ambiguous build commands, slow/noisy feedback loops, and accidental reward hacking (deleting assertions, adding skip markers, or weakening lint rules to make tests pass).

## Decision

Structure verification as a three-layer deterministic referee (`harness/`):
1. **Layer 1 Microkernel (`harness/kernel/*.py`)**: Language-agnostic contracts, scheduler, 50-line output distiller, and anti-cheat guard (stdlib + `git` only), hash-locked by `spec/kernel.lock` (Tier-A lock). Never edited by business tasks.
2. **Layer 2 CLI (`doctor.py`, `verify_fast.py`, `verify_gate.py`, `verify_harness.py`, `calibrate.py`)**: Thin orchestration and distilled verdict rendering with actionable `fix_hint:` lines.
3. **Layer 3 Declarative Rules & Slots (`harness/rules/*.yml`, `harness/slots/slot_*.py`)**: Extensible `ast-grep` rules and structural sensors governed by `spec/architecture.json` SLOs (`verify-fast <= 10s`, `max_stdout_lines <= 50`, `required_skip_count = 0`).
4. **Protected Truth Zone**: `anti_cheat()` computes protected globs as the union of immutable defaults, `merge-base`, and worktree `spec/architecture.json` so a branch cannot weaken its own gate.

## Consequences

- **Positive**: Agents receive fast, low-noise, binary feedback with zero silent skips and cannot silently tamper with verification criteria.
- **Negative**: Legitimate referee evolution requires following `.agents/skills/evolve-referee-slot/SKILL.md` with explicit human approval (`MDE_ALLOW_PROTECTED_EDIT=1`) and separate commits from business changes.
