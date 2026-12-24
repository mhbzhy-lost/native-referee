# Phase 2A-Fix: Hardening, Stateful Invariant Fuzzing & Referee Speedup Implementation Plan

> **For agentic workers:** Implement this plan task-by-task in order. Work each step as written (test-first steps: write the test, watch it fail, implement minimally, watch it pass), check off each `- [ ]` step as it completes, and commit where the plan says commit. Do not start a task before the previous task's tests pass.

**Goal:** Close all 12 verified audit findings (10 root causes) from `r-mxymn72t-e64816`, add a deterministic 8-seed stateful concurrency invariant fuzzer (`tests/core/engine_stateful_fuzz_test.cpp`), and slash `./harness/verify-harness.sh` runtime from ~600s to <90s while keeping `harness/kernel/*`, `spec/kernel.lock`, and `include/mde/mde_c_api.h` untouched.

**Architecture:** Task 1 hardens Layer 3 `slot_04_host_facades.py` against missing/empty `.ets` false passes and removes duplicate fast-lane execution in `verify_gate.py` plus `CCACHE_RECACHE=1` cache thrashing in `slot_03_cmake_ninja.py`. Task 2 fixes deterministic parser/bridge/config validation defects in `catalog_parser.cpp`, `capability_bridge.cpp`, and `engine_actor.cpp`. Task 3 introduces `g_live_engines` + `RawEngineRef` under `g_handle_mu`, `SyncCommandState`-bound delayed timeout cancellation, and `port_mu`-linearized `catalog_epoch` / `actor_applied_epoch` in `engine_actor.cpp`, pinned by targeted concurrency tests and an 8-seed stateful fuzzer.

**Tech Stack:** C++20 (`clang++`, ASan, `-Wall -Wextra -Werror`, `-DMDE_TEST_ALLOC_COUNTERS=1`), Python 3.11+ stdlib (`unittest`, `harness/slots/`, `harness/verify_gate.py`), CMake + Ninja + ccache, `mde-referee-v4`.

**Spec:** [2026-12-22-phase2a-fix-spec.md](docs/specs/2026-12-22-phase2a-fix-spec.md)

## Global Constraints

- **Tier-A Microkernel Immutable**: NEVER edit `harness/kernel/**` or `spec/kernel.lock`.
- **Public C99 ABI Unchanged**: Do NOT modify `include/mde/mde_c_api.h` or `spec/vectors/*.json`; all 14 catalog vectors and 12 engine vectors must remain 100% green.
- **Protected-Zone Discipline**: Task 1 edits `harness/` (requires human-authorized `MDE_ALLOW_PROTECTED_EDIT=1` for `verify-gate.sh`); Tasks 2 and 3 touch only writable zones (`core/src/`, `tests/core/`).
- **Lock Hierarchy**: `g_handle_mu` and `port_mu` are strictly leaf mutexes — never hold either across `mbox->post`, `run_sync`, `actor.join()`, or external callbacks. Never dereference raw `mde_engine_t*` before `RawEngineRef` retains it under `g_handle_mu`.
- **Test Micro-Contracts**: Every C++ test calls `MDE_RECORD_VECTOR()` once per golden vector consumed (8 for default `chassis_smoke_vectors.json`), asserts `mde_test_live_buffers() == 0 && mde_test_live_engines() == 0`, and ends with `MDE_PRINT_STATS(); return MDE_TEST_EXIT_CODE();`.
- **Commit Convention**: `type(scope): 中文祈使句` (<= 50 chars, no trailing period, zero AI signature).

## Review Focus

1. **Raw `mde_engine_sync_catalog` vs `mde_engine_destroy` entry race (`F-ecfa886787ce`)**: Destroy completing before `sync_catalog` enters `RawEngineRef` must return `MDE_ERR_ENGINE_STOPPED` without dereferencing `engine` (pinned in Task 3 `engine_concurrency_test.cpp` & `engine_stateful_fuzz_test.cpp`).
2. **Stale `sync_catalog` commit after `apply_catalog_json` / `clear_catalog` / `set_catalog_port` (`F-4ef97d59f187`, `F-c9d77f767f17`, `F-680146236735`)**: Neither `port` swap before `epoch` read nor Actor queue reordering may let an older fetch overwrite or resurrect a newer catalog (pinned in Task 3).
3. **Timeout-delayed `actor_cancel` vs same-`call_id` superseding call (`F-23e5c5f4cd8d`)**: A timed-out `invoke_sync` must never cancel a newer `invoke_async` or `invoke_sync` reusing the same explicit `call_id` (pinned in Task 3).
4. **Incompatible higher ability version vs compatible lower version (`F-7816593dd003`)**: `demo@2.0.0(min_base=2.0.0)` + `demo@1.0.0(min_base=1.0.0)` on `base@1.0.0` must select `demo@1.0.0` without breaking `skipped_entries` on existing 14 golden vectors (pinned in Task 2).
5. **Missing or gutted `MdeDynamicEngine.ets` (`F-52d86722c9c0`)**: Deleting or emptying `MdeDynamicEngine.ets` must fail `facade_harmony_napi_parity` with a violation and `fix_hint` (pinned in Task 1).

---

## File Structure

- `harness/slots/slot_04_host_facades.py` — Enforce required-file existence/non-empty check for `HARMONY_MODULE`/`HARMONY_DTS`/`HARMONY_ETS` and non-zero `native.*` call sites in `HARMONY_ETS`.
- `harness/selftest/test_slot_host_facades.py` — Add deleted/gutted `.ets` negative fault-injection subtests.
- `harness/verify_gate.py` — Run only `MANIFEST.lane == "gate"` slots in the gate-lane pass (eliminating duplicate uncached fast-lane rebuilds).
- `harness/slots/slot_03_cmake_ninja.py` — Keep `--clean-first` + `CCACHE_BASEDIR` + `CCACHE_NOHASHDIR=1`, drop `CCACHE_RECACHE=1` on `no_cache=True`.
- `core/src/catalog_parser.cpp` — Defer per-`ability_name` winner selection until after `min_base_version <= snapshot.base.semver` gating.
- `core/src/capability_bridge.cpp` — Reject negative `status_code` in `engine_reverse_sync` and `map_sync_host_envelope`.
- `core/src/engine_internal.hpp` — Add `catalog_epoch`, `actor_applied_epoch`, and `actor_cancel_sync` declaration on `mde_engine`.
- `core/src/engine_actor.cpp` — Validate `default_timeout_ms` in `mde_engine_create_json`; add `g_live_engines` + `RawEngineRef`; bind timeout cancel to `SyncCommandState`; guard `set_catalog_port` & `run_sync_until` reentrancy; linearize `catalog_port` + `catalog_epoch` under `port_mu` and re-check epoch on Actor commit.
- `tests/core/catalog_parser_test.cpp` — Regression test for compatible lower ability fallback.
- `tests/core/engine_actor_test.cpp` — Regression tests for negative reverse-sync `status_code` and out-of-range/non-int `default_timeout_ms`.
- `tests/core/engine_concurrency_test.cpp` — Regression tests for raw `sync_catalog` vs `destroy`, delayed timeout cancel vs same-`call_id` supersede, atomic `port`+`epoch` swap, Actor-commit epoch re-check, malformed `apply_catalog_json` preserving in-flight `sync`, and reentrant `set_catalog_port(nullptr)`.
- `tests/core/engine_stateful_fuzz_test.cpp` — New auto-discovered 8-seed deterministic stateful concurrency & invariant fuzzer.

---

### Task 1: Harden `slot_04_host_facades` & Eliminate Redundant Rebuilds in `verify-gate` / `verify-harness`

**Depends on:** `none` *(Disjoint files from Tasks 2 & 3 — parallelizable candidate if using worktrees)*

**Files:**
- Modify: `harness/slots/slot_04_host_facades.py:300-341`
- Modify: `harness/selftest/test_slot_host_facades.py:192-218`
- Modify: `harness/verify_gate.py:19,153-160`
- Modify: `harness/slots/slot_03_cmake_ninja.py:181-187`

**Interfaces:**
- Consumes: `harness.kernel.scheduler.{compute_context, load_slots, run_slot, worktree_hash}`
- Produces: Required-file & non-empty `harmony_violations` checks; `_run_gate_only_slots` in `verify_gate.py`; ccache-friendly `--clean-first` in `slot_03_cmake_ninja.py`.

- [ ] **Step 1: Write failing selftests for missing and gutted `MdeDynamicEngine.ets` and dynamic target count**
  Add `_mutate_harmony_ets_deleted(repo)` (`(repo / "platforms/harmony/ets/MdeDynamicEngine.ets").unlink()`) and `_mutate_harmony_ets_gutted(repo)` (`write_text("// gutted\n")`) to `test_negative_fault_injection_per_platform` in `harness/selftest/test_slot_host_facades.py`, asserting `facade_harmony_napi_parity` fails with `outcome.violations` non-empty and `fix_hint` non-empty. Also replace the hardcoded `targets=15/17` assertion in `test_verify_gate_schedules_the_gate_lane_and_fails_on_a_facade_fault` (`:229`) with dynamic target counting (`fast_count + GATE_LANE_TARGETS`) so Task 3's new `engine_stateful_fuzz_test` target does not break the selftest.

- [ ] **Step 2: Run selftest to verify it fails (RED)**
  Run: `python3 -m unittest harness.selftest.test_slot_host_facades.TestSlot04HostFacades.test_negative_fault_injection_per_platform -v`
  Expected: FAIL on both new subtests (`result.ok` is `True` with `call_sites=0`).

- [ ] **Step 3: Implement required-file + non-empty checks in `harness/slots/slot_04_host_facades.py`**
  In `harmony_violations(root)`:
  - For each `rel` in `(HARMONY_MODULE, HARMONY_DTS, HARMONY_ETS)`: if `not (root / rel).is_file()` or `not _read(root / rel).strip()`, append `Violation("harmony_source_missing", rel, 1, f"required HarmonyOS facade file is missing or empty: {rel}", HINT_MISSING_SOURCES)`.
  - If `HARMONY_ETS` is present and non-empty, compute `calls = _call_arities(ets)` and if `not calls`, append `Violation("harmony_ets_no_calls", HARMONY_ETS, 1, f"no native.<fn>(...) call sites found in {HARMONY_ETS}", HINT_HARMONY_ARITY)`.

- [ ] **Step 4: Eliminate duplicate fast-lane execution in `harness/verify_gate.py` and `CCACHE_RECACHE=1` in `harness/slots/slot_03_cmake_ninja.py`**
  - In `harness/verify_gate.py`: add `_run_gate_only_slots(root: Path) -> list[SlotOutcome]` calling `load_slots(root, "gate")`, filtering to `getattr(getattr(m, "MANIFEST", None), "lane", None) == "gate"`, and invoking `run_slot(m, ctx, no_cache=True)` with `slot_crash` exception capture; replace `run_lane(root, "gate", no_cache=True)` at line 158.
  - In `harness/slots/slot_03_cmake_ninja.py`: in `_env(root, no_cache)`, remove `if no_cache: env["CCACHE_RECACHE"] = "1"` while keeping `CCACHE_BASEDIR=str(root)`, `CCACHE_NOHASHDIR="1"`, and `--clean-first` in `_build`.

- [ ] **Step 5: Verify selftests and full `verify-harness.sh` pass fast (GREEN)**
  Run: `./harness/verify-harness.sh`
  Expected: `[VERIFY-HARNESS] PASS (<90s) | selftest=79 | skipped=0` (and `MDE_ALLOW_PROTECTED_EDIT=1 ./harness/verify-gate.sh --base main --no-selftest` -> `PASS | targets=17/17 | skipped=0`).

- [ ] **Step 6: Commit**
  ```bash
  git add harness/slots/slot_04_host_facades.py harness/selftest/test_slot_host_facades.py harness/verify_gate.py harness/slots/slot_03_cmake_ninja.py
  git commit -m "fix(harness): 修复鸿蒙门面空文件假通过并消除门禁重复构建"
  ```

---

### Task 2: Fix Catalog Gating Order, Reverse Sync Negative Status & JSON Timeout Bounds

**Depends on:** `none`

**Files:**
- Modify: `core/src/catalog_parser.cpp:462-512`
- Modify: `core/src/capability_bridge.cpp:87-107,257-264`
- Modify: `core/src/engine_actor.cpp:602-620`
- Modify: `tests/core/catalog_parser_test.cpp`
- Modify: `tests/core/engine_actor_test.cpp`

**Interfaces:**
- Consumes: `mde::parse_catalog_json`, `mde::engine_reverse_sync`, `mde_engine_create_json`
- Produces: Base-compatible-first ability winner selection; strict non-negative `status_code` check in reverse sync; strict `0..UINT32_MAX` integer validation for `default_timeout_ms`.

- [ ] **Step 1: Write failing unit tests in `tests/core/catalog_parser_test.cpp` and `tests/core/engine_actor_test.cpp`**
  - In `catalog_parser_test.cpp`: add a test with `base@1.0.0` and two entries for `demo`: `demo@2.0.0` (`min_base_version: "2.0.0"`) and `demo@1.0.0` (`min_base_version: "1.0.0"`), asserting `snapshot.find_ability("demo")` selects `1.0.0` and `skipped_entries == 1`.
  - In `engine_actor_test.cpp`:
    1) Reverse sync host returning `{"status_code":-1,"data":{"x":1}}` and `{"status_code":-1}` must yield `host.ok == false` with `MDE_ERR_HOST_BRIDGE`.
    2) `mde_engine_create_json` with `"default_timeout_ms": -1`, `4294967296`, `4294967297`, `"100"`, `true`, `1.5` must return `nullptr`; `0`, `null`, omitted, and `4294967295` must succeed.

- [ ] **Step 2: Run fast tests to verify failure (RED)**
  Run: `./harness/verify-fast.sh --filter catalog_parser_test` and `./harness/verify-fast.sh --filter engine_actor_test`
  Expected: FAIL on the new `MDE_CHECK` assertions.

- [ ] **Step 3: Implement minimal fixes in `catalog_parser.cpp`, `capability_bridge.cpp`, and `engine_actor.cpp`**
  - `catalog_parser.cpp`: store all valid `role != "base"` entries in `std::vector<CatalogEntry> ability_candidates`; after picking `snapshot.base`, filter by `min_base_version <= snapshot.base.semver` first, then deduplicate surviving compatible entries by `ability_name` using `beats`.
  - `capability_bridge.cpp`: forward-declare or move `make_host_failure` above `map_sync_host_envelope`, add `parsed.find("status_code")->as_int() >= 0` in `engine_reverse_sync` `usable`, and guard `if (code < 0) return make_host_failure(...)` in `map_sync_host_envelope`.
  - `engine_actor.cpp`: validate `default_timeout_ms` in `mde_engine_create_json` (`is_int()` and `0 <= raw <= UINT32_MAX`, else `return nullptr`).

- [ ] **Step 4: Run full `verify-fast.sh` to verify pass (GREEN)**
  Run: `./harness/verify-fast.sh`
  Expected: `[VERIFY-FAST] PASS | targets=14/14 | skipped=0` (all 14 catalog vectors & 12 engine vectors intact, zero live buffer/engine leaks).

- [ ] **Step 5: Commit**
  ```bash
  git add core/src/catalog_parser.cpp core/src/capability_bridge.cpp core/src/engine_actor.cpp tests/core/catalog_parser_test.cpp tests/core/engine_actor_test.cpp
  git commit -m "fix(core): 修复目录版本门禁遮蔽、反向负状态码与超时参数回绕"
  ```

---

### Task 3: Fix Raw-Borrow UAF, Token-Bound Timeout Cancel, Epoch Linearization & Add Stateful Invariant Fuzzer

**Depends on:** `Task 2` *(shares `core/src/engine_actor.cpp`)*

**Files:**
- Modify: `core/src/engine_internal.hpp:171-226`
- Modify: `core/src/engine_actor.cpp:10-125,477-485,550-638,695-730,837-1035,1089-1103`
- Modify: `tests/core/engine_concurrency_test.cpp`
- Create: `tests/core/engine_stateful_fuzz_test.cpp`

**Interfaces:**
- Consumes: `mde::SyncCommandState`, `mde::g_handle_mu`, `mde_engine::port_mu`
- Produces: `g_live_engines` + `RawEngineRef`; `mde_engine::actor_cancel_sync(const std::string&, const std::shared_ptr<mde::SyncCommandState>&)`; linearized `catalog_epoch` / `actor_applied_epoch`; auto-discovered target `engine_stateful_fuzz_test`.

- [ ] **Step 1: Write failing concurrency regression tests in `tests/core/engine_concurrency_test.cpp`**
  Add deterministic tests pinning:
  1. `F-ecfa886787ce`: `mde_engine_sync_catalog` racing against `mde_engine_destroy` *before* `fetch_catalog` starts (and calling `sync_catalog` on an already-destroyed engine via a barrier loop) returns `MDE_ERR_ENGINE_STOPPED` with zero ASan UAF.
  2. `F-23e5c5f4cd8d`: `invoke_sync` with explicit `call_id="dup-1"` times out while Actor is busy; before the delayed cancel runs, `invoke_async` with `call_id="dup-1"` is queued and must complete with `MDE_EVENT_RESULT` (never `MDE_ERR_CANCELLED`).
  3. `F-4ef97d59f187` / `F-c9d77f767f17`: Replacing `catalog_port` (or setting `nullptr`) concurrently with `sync_catalog` never allows old provider P1's response to commit.
  4. `F-680146236735`: `sync_catalog` passing caller-thread epoch check then stalling before Actor commit must NOT overwrite a newer `apply_catalog_json` or `clear_catalog` (for both `MDE_SYNC_OK` and `MDE_SYNC_NO_DELIVERY`).
  5. `F-ed948294cece`: A malformed `apply_catalog_json` while `sync_catalog` is in flight must NOT invalidate the valid in-flight `sync_catalog`.
  6. `F-440e071553e1`: Calling `mde_engine_set_catalog_port(engine, nullptr)` from inside a custom JS runtime Actor callback immediately returns `MDE_ERR_REENTRANT` (elapsed `< 50ms`, not waiting `default_timeout_ms`) and leaves the catalog intact.

- [ ] **Step 2: Run concurrency test to verify failure (RED)**
  Run: `./harness/verify-fast.sh --filter engine_concurrency_test`
  Expected: FAIL on the new regression tests.

- [ ] **Step 3: Implement lifetime, cancel-token, reentrancy, and epoch linearization fixes in `engine_internal.hpp` & `engine_actor.cpp`**
  - Add `std::unordered_set<mde_engine*> g_live_engines` under `g_handle_mu`; insert in `engine_create` **before** launching `engine->actor = std::thread(...)`; replace `EngineBorrow` with `RawEngineRef`; claim destruction atomically in `mde_engine_destroy` / `mde_engine_handle_try_destroy` via a shared `destroy_claimed_engine(mde_engine*)` helper.
  - Add `actor_cancel_sync(call_id, sync)` and pass `state` from `mde_engine_invoke_sync` on `MDE_ERR_TIMEOUT`.
  - Add `on_actor_thread(engine)` guard in `mde_engine_set_catalog_port` and `run_sync_until`.
  - Guard `catalog_epoch` under `port_mu` and `actor_applied_epoch` on Actor; parse before bumping `catalog_epoch` in `apply_catalog_json`; capture `(port, catalog_epoch)` atomically under `port_mu` in `sync_catalog`; re-check `ticket->epoch == current_epoch && ticket->epoch >= actor_applied_epoch` inside Actor lambdas before `apply_snapshot` / `clear_snapshot_on_actor`.

- [ ] **Step 4: Create `tests/core/engine_stateful_fuzz_test.cpp` (8-seed deterministic invariant fuzzer)**
  - Run 8 deterministic PRNG seeds (`MDE_RECORD_VECTOR()` once per seed; `< 0.5s` total under ASan).
  - Fuzz 4–6 threads performing ~120 mixed operations per seed (`apply_catalog_json` valid/malformed, `sync_catalog` ok/no_delivery/timeout/late-callback, `set_catalog_port` swap/null, `clear_catalog`, `invoke_sync`/`invoke_async`/`cancel_call` with colliding `call_id`s); race `mde_engine_destroy` strictly against `mde_engine_sync_catalog` on raw `mde_engine_t*` (after joining other raw-pointer threads) and race `mde_engine_handle_try_destroy` against all `mde_engine_handle_*` APIs concurrently.
  - Assert zero ASan/UAF, bounded timeout waits, zero false cancels, zero stale resurrection, and `mde_test_live_buffers() == 0 && mde_test_live_engines() == 0` after every seed; end with `MDE_PRINT_STATS(); return MDE_TEST_EXIT_CODE();`.

- [ ] **Step 5: Run full verification suite (GREEN)**
  Run: `./harness/verify-fast.sh`
  Expected: `[VERIFY-FAST] PASS | targets=15/15 | skipped=0`

- [ ] **Step 6: Commit**
  ```bash
  git add core/src/engine_internal.hpp core/src/engine_actor.cpp tests/core/engine_concurrency_test.cpp tests/core/engine_stateful_fuzz_test.cpp
  git commit -m "fix(engine): 修复裸指针并发销毁与目录代际竞态并新增状态机模糊测试"
  ```

---

## Independent Plan Review Record (Stage ①)

- **Reviewer**: `pi-worker heavy` (`Kimi-K3.1-Pro`, `readOnly: true`, task `6ecafb07-937d-4dc1-adde-e70988fbbcd1`)
- **Findings Applied (3 Critical + 3 Suggestion/Minor — 0 Unresolved)**:
  1. **Critical — Hardcoded `targets=15/17` in `test_slot_host_facades.py:229`**: Updated Task 1 to compute expected target count dynamically (`fast_count + GATE_LANE_TARGETS`) so adding `engine_stateful_fuzz_test` (target #15) does not break selftests.
  2. **Critical — Raw APIs vs `mde_engine_destroy` in `engine_stateful_fuzz_test.cpp`**: Scoped concurrent raw-pointer destruction racing to `mde_engine_sync_catalog` vs `mde_engine_destroy`, while racing `mde_engine_handle_try_destroy` against all `mde_engine_handle_*` APIs (`ScopedEngineRef`).
  3. **Critical — Protected-zone authorization**: Explicitly gated Task 1 (`harness/`) behind user confirmation via Stage ② `ask_question` before execution.
  4. **Suggestion/Minor**: Pinned `g_live_engines.insert(engine)` in `engine_create` *before* launching `engine->actor` thread; pinned forward-declaring/moving `make_host_failure` above `map_sync_host_envelope` in `capability_bridge.cpp`; added `1.5` float test case for `default_timeout_ms`.
