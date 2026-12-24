# Referee v4 — Stack-Agnostic Frozen Microkernel & Open-Source Engine Reuse Specification

**Date:** 2026-12-21  
**Project:** `compat` (`mde`)  
**Milestone:** `mde-referee-v4` (Microkernel Decoupling, Open-Source `ast-grep` + `CMake/Ninja/CTest/ccache` Reuse, Meta-Verifier & `evolve-referee-slot` Skill)

---

## 1. Architectural Goal (Build vs Reuse)

Replace handwritten static regex scanners (`harness/lib/arch_sensors.py`) and handwritten C++ depfile/hash build caching (`harness/lib/cxx_runner.py`) with mature open-source tools (**`ast-grep`** for fast AST rules + `ast-grep test`, **`CMake + Ninja + CTest + ccache`** for incremental C++/ObjC++ ASan builds & test discovery), leaving a **stack-agnostic, frozen Layer 1 Referee Microkernel (`harness/kernel/`, `<= 350` non-comment/non-blank Python LOC, `<= 100` chars/line)** governed by `spec/kernel.lock`.

### 1.1 Three-Layer Freeze Model
1. **Layer 1 — Frozen Referee Microkernel (`harness/kernel/`)**:
   - Files: `harness/kernel/{__init__.py, contracts.py, scheduler.py, distiller.py, guard.py, telemetry.py}` (tracked `*.py` only; `__pycache__/` and `*.pyc` are ignored).
   - Hard budget: total non-empty, non-comment Python LOC across `harness/kernel/*.py` **`<= 350`**, max line length **`<= 100`** chars.
   - **Strict purity contract**:
     - Stdlib-only imports (NEVER import `harness.slots` or third-party packages); `git` is the ONLY external subprocess the kernel may invoke.
     - Case-insensitive word-boundary scan across ALL non-blank lines (including comments/docstrings) of `harness/kernel/*.py` MUST find `0` forbidden domain/tool literals: `clang`, `cmake`, `ninja`, `ctest`, `ccache`, `ast-grep`, `jni`, `napi`, `foundation`, `objc`, `chassis_smoke_vectors`, `xctskip`, `disabled_`, `pytest`.
     - All `protected_globs` and `skip_markers` are data-driven from `spec/architecture.json`.
   - **Two-tier tamper lock (`spec/kernel.lock`)**:
     - **Tier A (`harness/kernel/*.py` AND `spec/kernel.lock` itself)**:
       - `spec/kernel.lock` pins SHA-256 hashes of every `*.py` file in `harness/kernel/`.
       - Editing, adding, or deleting any file in `harness/kernel/*.py` or `spec/kernel.lock` is REJECTED **even when `MDE_ALLOW_PROTECTED_EDIT=1` is set**—only `MDE_ALLOW_KERNEL_EDIT=1` permits Tier A changes (printing `[KERNEL-LOCK] OVERRIDE ACTIVE`).
       - Tier A checks BOTH `git diff <merge_base> -- harness/kernel spec/kernel.lock` (plus untracked `harness/kernel/*.py`) AND SHA-256 verification against `spec/kernel.lock`.
       - Anti-self-approval: `harness/verify_gate.py` (outside `harness/kernel/`) verifies Tier A against `git show <merge_base>:spec/kernel.lock` whenever `<merge_base>` contains `spec/kernel.lock`, so a tampered `guard.py` cannot approve its own change.
       - Explicit relock command: `MDE_ALLOW_KERNEL_EDIT=1 python3 harness/verify_harness.py --relock` (refuses without `MDE_ALLOW_KERNEL_EDIT=1`).
     - **Tier B (Ordinary protected paths)**: `spec/**`, `harness/**`, `evals/**`, `.agents/**`, `.claude/**`, `AGENTS.md`, `CLAUDE.md`, `CMakeLists.txt`, `sgconfig.yml` remain guarded unless `MDE_ALLOW_PROTECTED_EDIT=1`.
2. **Layer 2 — Golden Corpus (`spec/vectors/*.json`, `evals/tasks/*.json`)**: Schema frozen; append-only JSON vectors and Canary task cards.
3. **Layer 3 — Pluggable Open-Source Engine Slots (`harness/slots/`)**:
   - All language/toolchain specifics live exclusively inside `harness/slots/slot_<NN>_<name>.py`, `sgconfig.yml`, `harness/rules/*.yml`, `harness/rule_tests/*-test.yml`, and root `CMakeLists.txt`.
   - Governed by `spec/architecture.json` `slot_caps: {"max_fast_slots": 6, "max_gate_slots": 6}` and verified mechanically by `./harness/verify-harness.sh`.

---

## 2. Layer 1 Microkernel Contracts (`harness/kernel/`)

### 2.1 `contracts.py` (Slot ABI)
- `ProbeResult(name: str, ok: bool, detail: str, fix_cmd: str = "", advisory: bool = False)`
- `Violation(rule: str, file: str, line: int, message: str, fix_hint: str)` — `fix_hint` MUST be non-empty (enforced by `distiller.py` and Meta-Verifier).
- `TargetResult(name: str, ok: bool, cached: bool, returncode: int, duration_sec: float, stdout: str, stderr: str, vectors_run: int | None = None, vector_file: str | None = None, error_summary: str = "", fix_hint: str = "", repro_cmd: str = "")`
- `ChangeContext(repo_root: Path, base_ref: str, merge_base: str | None, changed_files: set[str], untracked_files: set[str], worktree_hash: str)`
- `SlotManifest(slot_id: str, lane: Literal["fast", "gate"], budget_ms: int, description: str)`
- Every `harness/slots/slot_<NN>_<name>.py` module exports:
  - `MANIFEST: SlotManifest`
  - `probe_environment(repo_root: Path) -> list[ProbeResult]`
  - Optional `run_checks(ctx: ChangeContext) -> list[Violation]`
  - Optional `run_targets(ctx: ChangeContext, *, no_cache: bool = False, name_filter: str | None = None) -> list[TargetResult]`

### 2.2 `scheduler.py`, `distiller.py`, `guard.py`, `telemetry.py`
- `scheduler.py`: Dynamically loads `harness/slots/slot_*.py` in sorted order, computes `ChangeContext`, filters by `lane` (`fast` executes `lane == "fast"`; `gate` executes `lane in ("fast", "gate")`), tracks per-slot wall-clock against warm `budget_ms` (exceeding `budget_ms` emits `[BUDGET-WARN]` and sets `budget_exceeded: true` in telemetry).
- `distiller.py`: Uniformly formats v3-compatible `[VERIFY-FAST]` / `[VERIFY-GATE]` headers, caps stdout to `<= 50` lines, writes full `raw_log`, enforces `total > 0` for PASS, and verifies non-empty `fix_hint` on violations.
- `guard.py`: Data-driven Tier A (`spec/kernel.lock` + `harness/kernel/*.py`) and Tier B (`protected_globs`, `skip_markers` from `spec/architecture.json`, `tests/**` deletion/assertion-drop, `[MDE_VECTOR_FILE]`/`vectors_run` cross-check).
- `telemetry.py`: ONLY `append_metric` (appends `.harness/metrics.jsonl` records). `audit_slo` and 6-bucket `autopsy_trajectory` remain in `harness/calibrate.py` (tool-specific `pi-worker` parsing stays outside the microkernel).

---

## 3. Blessed Open-Source Toolchain, Layer 3 Slots & v3 Rule Parity

`spec/dependencies.json` pins the blessed open-source host toolchain:
- `clang++` (C++20 / C99 / ObjC++ Foundation / ASan)
- `cmake >= 3.20`, `ninja >= 1.10`, `ccache >= 4.0`, `ast-grep >= 0.30` (invoked as `ast-grep`, never `sg`), `python >= 3.11`

### 3.1 Slot 01 — `harness/slots/slot_01_ast_grep.py` (`lane="fast"`, `budget_ms=1500`)
- Wraps **`ast-grep`** via repo-root `sgconfig.yml` (`ruleDirs: [harness/rules]`, `testConfigs: [{testDir: harness/rule_tests}]`, `languageGlobs` mapping `*.mm` → `cpp` and `*.h` → `c`) so rule `files:` globs resolve cleanly from repo root.
- `probe_environment()` checks `ast-grep --version` (`fix_cmd: "brew install ast-grep"`).
- `run_checks(ctx)` executes `ast-grep scan --config sgconfig.yml --json`, treats exit code `1` with valid JSON array as findings (only non-JSON / exit `>= 2` as tool crash), and maps each match (`file`, `range.start.line + 1`, `ruleId`, `message`, `note` → `fix_hint`) into `Violation`.
- Declarative YAML rules (`severity: error`, non-empty `note:`) in `harness/rules/` with paired `valid:` / `invalid:` tests in `harness/rule_tests/*-test.yml` (single source of truth; remove duplicated `adapter_forbidden` from `spec/architecture.json`):
  1. `no-adapter-concurrency.yml` (blocks `#include <mutex>`, `#include <thread>`, `#import <mutex>`, `std::mutex`, `std::thread` under `adapters/**`, with `.mm` ObjC++ `[obj msg:]` / `@"..."` fixture coverage);
  2. `no-jni-modified-utf8.yml` (blocks `NewStringUTF` / `GetStringUTFChars` under `adapters/android/**`);
  3. `no-test-cpp-include.yml` (blocks `#include "...cpp"` / `#include "...mm"` under `tests/**`).

### 3.2 Slot 02 — `harness/slots/slot_02_header_and_docs.py` (`lane="fast"`, `budget_ms=1500`)
- Owns all non-AST structural & documentation L0 checks (with non-empty `fix_hint`s moved out of kernel):
  - `spec_missing`: required `spec/*.json` files exist and parse as valid JSON.
  - `c99_abi_header`: strict C99 check (`clang -x c -std=c99 -pedantic -Werror -fsyntax-only`) + forbidden include list + `MDE_ABI_VERSION` sync on `include/mde/**/*.h`.
  - `adapter_loc` & `adapter_core_private_include`: adapter LOC `<= 200` and forbidden `core/src/` / `core/private/` includes.
  - `agents_map_links` & `agents_map_lines`: `AGENTS.md` `<= 75` lines, live backtick paths in `AGENTS.md`, `CLAUDE.md` symlink check, and `.agents/skills/**/SKILL.md` live backtick-path check.

### 3.3 Slot 03 — `harness/slots/slot_03_cmake_ninja.py` (`lane="fast"`, `budget_ms=7000`) + Root `CMakeLists.txt`
- Replaces `harness/lib/cxx_runner.py` with **`CMake + Ninja + CTest + ccache`**!
- `probe_environment()` checks `cmake`, `ninja`, `ccache` (`fix_cmd: "brew install cmake ninja ccache"`), `clang++` C++20/ObjC++/ASan, Darwin `codesign`, plus advisory `atomic_shared_ptr` probe.
- Root `CMakeLists.txt`:
  - `enable_testing()`; `if(APPLE) enable_language(OBJCXX)`.
  - `file(GLOB_RECURSE CORE_SOURCES CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/core/src/*.cpp")`.
  - Separate `CONFIGURE_DEPENDS` globs for `tests/core/*_test.cpp`, `tests/adapters/*_test.cpp`, and `tests/adapters/*_test.mm` (NO `{}` brace syntax); routes adapter links by prefix (`ios_*`, `android_*`, `harmony_*`, or all 3 adapter sets when unprefixed) and preserves v3's unique target-name rule for colliding stems.
  - Enables `-std=c++20 -g -O1 -Wall -Wextra -Werror -fsanitize=address -fno-omit-frame-pointer -DMDE_TEST_ALLOC_COUNTERS=1`, `add_link_options(-fsanitize=address)`, `-fobjc-arc` + `-framework Foundation` for ObjC++ targets, `tests/shims/sysroot` for non-iOS targets only, `CMAKE_CXX_COMPILER_LAUNCHER=ccache` / `CMAKE_OBJCXX_COMPILER_LAUNCHER=ccache`, Darwin `POST_BUILD` `codesign --force --sign - $<TARGET_FILE:tgt>`, and `add_test(NAME <tgt> COMMAND $<TARGET_FILE:<tgt>>)`.
  - Per-worktree build dir `.harness/build/<worktree_hash>/cmake` under `fcntl.flock`; sets `CCACHE_BASEDIR=<repo_root>` and `CCACHE_NOHASHDIR=1`; `--no-cache` runs `cmake --build ... --clean-first` with `CCACHE_RECACHE=1`.
  - Discovers active test binaries strictly from `ctest --test-dir <build_dir> --show-only=json-v1` (never stale filesystem binaries); computes `cached = (before_mtime_ns == after_mtime_ns) and not no_cache`; executes in parallel with `ASAN_OPTIONS=detect_leaks=0:abort_on_error=0:halt_on_error=1`, parses `[MDE_TEST_STATS]` & `[MDE_VECTOR_FILE]`, and attaches JNI/NAPI/ASan `fix_hint`s.

### 3.4 v3 → v4 L0 Rule Parity Map
| v3 L0 Rule | v4 Owner |
| --- | --- |
| `spec_missing` | `slot_02_header_and_docs.py` |
| `c99_abi_header` / `abi_version_mismatch` | `slot_02_header_and_docs.py` |
| `adapter_loc` / `adapter_core_private_include` | `slot_02_header_and_docs.py` |
| `adapter_forbidden` (concurrency / JNI Modified UTF-8) | `slot_01_ast_grep.py` (`no-adapter-concurrency`, `no-jni-modified-utf8`) |
| `test_includes_cpp` | `slot_01_ast_grep.py` (`no-test-cpp-include`) |
| `agents_map_lines` / `agents_map_links` / `claude_symlink` / `skill_dead_link` | `slot_02_header_and_docs.py` |

---

## 4. Meta-Verifier (`harness/verify_harness.py`) & `evolve-referee-slot` Skill

### 4.1 Meta-Verifier Gates in `./harness/verify-harness.sh`
1. **Kernel Lock & Purity**: Verifies `spec/kernel.lock` SHA-256 matches every `harness/kernel/*.py`, total non-comment/non-blank LOC `<= 350`, max line length `<= 100`, stdlib-only imports, and `0` forbidden domain/tool literals.
2. **Slot Protocol, Pairing & Budgets**: Verifies all `harness/slots/slot_<NN>_<name>.py` expose valid `MANIFEST` + `probe_environment`, respect `max_fast_slots` / `max_gate_slots`, `sum(fast_slot.budget_ms) <= 10000`, and have paired `harness/selftest/test_slot_<name>.py`.
3. **Open-Source Rule Test Gate**: Verifies every `harness/rules/*.yml` `id` has a paired `harness/rule_tests/*-test.yml` with `>= 1` valid and `>= 1` invalid fixture, and executes `ast-grep test --config sgconfig.yml --skip-snapshot-tests` (100% pass, `> 0` tests).
4. **Full Selftest Suite**: Executes `python3 -m unittest discover -s harness/selftest -v` (`skipped == 0`, `ran > 0`, `REQUIRED_SELFTEST_FILES` updated to v4 suite; `MDE_IN_VERIFY_HARNESS=1` prevents recursion).

### 4.2 Human-in-the-Loop Layer 3 Growth Skill (`.agents/skills/evolve-referee-slot/SKILL.md`)
- Codifies the 4-step workflow grounded in `EvalGen` + `Trail of Bits semgrep-rule-creator`:
  1. **Dual-Candidate Live Scan**: Draft loose & strict `ast-grep` patterns and dry-run against the live repo (`< 5s`) to surface real code hits before asking the human.
  2. **Human Checkpoint #1 (Hard Stop Before Writing Files)**: Present 1 compact decision card: (a) 5-line ❌ Bad vs ✅ Good boundary snippet (using real repo hits when found), (b) Lane choice (`fast` `ast-grep` YAML vs `gate` runtime check), (c) exact `fix_hint` text, and request human approval to set `MDE_ALLOW_PROTECTED_EDIT=1`.
  3. **Zero-Kernel-Edit Compilation & `ast-grep test`**: Only after human approval (never `MDE_ALLOW_KERNEL_EDIT=1`), add `harness/rules/<id>.yml` + `harness/rule_tests/<id>-test.yml` (or `harness/slots/slot_<NN>_<name>.py` + paired `test_slot_<name>.py`), iterate `ast-grep test --config sgconfig.yml --skip-snapshot-tests` & `./harness/verify-harness.sh` until 100% pass and `kernel.lock` intact.
  4. **Human Checkpoint #2 (Existing-Code Collision & Epoch Tag)**: If live repo scan hits existing code, ask human (`fix now` vs `narrow rule with new valid fixture`); once green, commit and tag `mde-referee-v<N+1>`.
- Verified via uncontaminated `writing-skills` RED → GREEN → REFACTOR subagent pressure suite (3 scenarios, `docs/` hidden in RED baseline, 3/3 pass bar).
