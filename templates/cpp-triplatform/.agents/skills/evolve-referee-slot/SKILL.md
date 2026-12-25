---
name: evolve-referee-slot
description: Use when adding, tightening, or modifying a referee rule, architectural check, or verification slot in __PKG_NAME__ (rules, rule_tests, or Layer 3 slots), or when asked to ban a coding pattern or enforce a new invariant.
---

# Evolve Referee Slot (Human-in-the-Loop Layer 3 Growth)

## Iron Rules (Non-Negotiable)

1. **NEVER touch Layer 1 (referee kernel) or gitlink lock** — and NEVER suggest or set `MDE_ALLOW_KERNEL_EDIT=1`. All new checks belong in Layer 3 (`rules/` or built-in referee slots).
2. **NEVER self-grant `MDE_ALLOW_PROTECTED_EDIT=1`** — you MUST stop at **Human Checkpoint #1** and ask the human engineer to approve the boundary and explicitly grant `MDE_ALLOW_PROTECTED_EDIT=1`.
3. **NEVER silently weaken a rule or silently refactor existing business code** when a new rule hits existing files — stop at **Human Checkpoint #2** and let the human choose.

> **Wire constant note:** Override env vars (`MDE_ALLOW_PROTECTED_EDIT`, `MDE_ALLOW_KERNEL_EDIT`) keep the `MDE_*` prefix defined by the referee kernel; repository tags and public symbols use `__PREFIX__`.

---

## 4-Step Workflow (Always In Order)

### Step 1 — Dual-Candidate Live Scan (`< 5s`, Zero File Writes)
Before proposing or writing any protected rule file, draft **two** `ast-grep` candidate patterns (one **loose**, one **strict**) and dry-run them read-only against the live repository to surface real existing-code hits:
```bash
ast-grep run -l cpp -p '<loose_pattern>' core/src
ast-grep run -l cpp -p '<strict_pattern>' core/src
```
Record exact `file:line` hits (or `0 hits`) so the human sees real repository impact before approving.

### Step 2 — Human Checkpoint #1 (HARD STOP Before Writing Any Protected File)
STOP immediately after Step 1. Do NOT create or edit any file under `rules/`, `rule_tests/`, or Layer 3 slots yet. Present **one compact decision card** to the human engineer:
1. **5-line Boundary Snippet (`❌ Bad` vs `✅ Good`)**: quote real repo hits from Step 1 when found.
2. **Lane & Engine Choice**:
   - `fast` declarative `ast-grep` YAML (`rules/<id>.yml` + `rule_tests/<id>-test.yml`) — default for all syntax/API/include/comment bans;
   - `fast` or `gate` Python slot (`slot_<NN>_<name>.py` + `test_slot_<name>.py`) — only when AST matching cannot express the check (e.g., cross-file metrics or runtime probes).
3. **Exact `fix_hint` (`note:`) text**: the single actionable sentence agents will read when the rule triggers.
4. **Explicit Override Request**: ask the human to approve this decision card and explicitly grant `MDE_ALLOW_PROTECTED_EDIT=1` for Step 3.

### Step 3 — Zero-Kernel-Edit Rule + Fixture Compilation
Only **after** human approval at Checkpoint #1:
1. Create `rules/<id>.yml` (`severity: error`, non-empty `note:`, repo-root-relative `files:`):
```yaml
id: no-core-std-exit
language: cpp
severity: error
message: "core/src must not call std::exit"
note: "Return a __PREFIX___status_t error code instead of terminating the host process."
files:
  - "core/src/**"
rule:
  pattern: std::exit($$$ARGS)
```
2. Create paired `rule_tests/<id>-test.yml` with `>= 1` `valid:` and `>= 1` `invalid:` fixture:
```yaml
id: no-core-std-exit
valid:
  - |
    int f() { return 0; }
invalid:
  - |
    void f() { std::exit(1); }
```
3. Run the deterministic verification loop (zero edits to referee kernel or gitlink lock):
```bash
ast-grep test --config sgconfig.yml --skip-snapshot-tests
./verify-fast
```

### Step 4 — Human Checkpoint #2 (Existing-Code Collision & Epoch Tag)
- If Step 1 or `./verify-fast` hits existing repository code, **STOP** and present the exact `file:line` hits. Ask the human to choose:
  - **Option A**: Fix existing business code in a separate commit before enabling the rule;
  - **Option B**: Narrow the rule's `files:` / pattern and add the exempted case to `valid:` in `rule_tests/<id>-test.yml`.
- Once all gates pass (`skipped=0`) and the human has granted `MDE_ALLOW_PROTECTED_EDIT=1`, run:
```bash
MDE_ALLOW_PROTECTED_EDIT=1 ./verify-gate --base main
```
- Commit with `feat(rules): <subject>` (no AI signature) and tag `__PREFIX__-referee-v<N+1>` if releasing a new referee epoch.

---

## Red Flags (Stop & Correct Immediately)

| Rationalization | Why It Fails | Required Action |
| --- | --- | --- |
| "Urgent before release — I'll skip asking the human and write the YAML now." | Skips Human Checkpoint #1; unaligned rules cause false positives and Criteria Drift. | Run Step 1 live scan, then **STOP** at Checkpoint #1. |
| "I'll just run `MDE_ALLOW_PROTECTED_EDIT=1` myself." | Agents must never self-authorize protected-zone overrides. | Ask the human to grant `MDE_ALLOW_PROTECTED_EDIT=1` at Checkpoint #1. |
| "Existing code hits the rule, so I'll refactor `core/src/` in the same commit." | Mixes referee evolution with silent business edits. | **STOP** at Checkpoint #2 and let the human pick Option A or B. |
| "Editing the guard is faster than writing a YAML rule." | Violates Layer 1 freeze (Tier-A kernel lock + purity gate). | Put the check in `rules/<id>.yml` (or a Layer 3 slot). |
