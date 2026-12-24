# Legacy Dynamic Engine (`mde`) — Phase 2A-Fix Hardening, Stateful Invariant Fuzzing & Referee Speedup Specification

**Date:** 2026-12-22  
**Project:** `compat` (`mde`)  
**Phase:** Phase 2A-Fix — Closing 10 Verified Audit Defects (`r-mxymn72t-e64816`), Stateful Concurrency Invariant Fuzzer & Referee Build Speedup  
**Baseline:** `main` @ `45b9fd5` (`mde-phase2a`)

---

## 1. Goal & Scope

Close all 12 verified true-positive findings (10 distinct root causes) from independent whole-Phase-2A code-review ledger `r-mxymn72t-e64816` (`revisionStamp: r-mxymn7@45b9fd5#r5:2fd917d1`), add a deterministic seed-driven multi-threaded stateful invariant fuzzer (`tests/core/engine_stateful_fuzz_test.cpp`), and eliminate redundant rebuilds in `verify-gate.sh` / `verify-harness.sh` without touching `harness/kernel/*`, `spec/kernel.lock`, or `include/mde/mde_c_api.h`.

---

## 2. Functional & Invariant Requirements

### 2.1 Referee Anti-Cheat Hardening & Selftest Speedup (`harness/`)

1. **HarmonyOS Facade Required-File & Non-Empty Enforcement (`F-52d86722c9c0`)**:
   - In `harness/slots/slot_04_host_facades.py` (`harmony_violations`), every required HarmonyOS facade file (`HARMONY_MODULE`, `HARMONY_DTS`, `HARMONY_ETS`) MUST exist (`is_file()`) and be non-empty after `.strip()`. Otherwise emit `Violation("harmony_source_missing", rel, 1, ..., HINT_MISSING_SOURCES)`.
   - When `HARMONY_ETS` exists and is non-empty, `_call_arities(ets)` MUST find at least 1 `native.<fn>(...)` call site; otherwise emit `Violation("harmony_ets_no_calls", HARMONY_ETS, 1, ..., HINT_HARMONY_ARITY)` so a deleted, empty, or gutted `MdeDynamicEngine.ets` can never pass `facade_harmony_napi_parity` with `call_sites=0`.
   - `harness/selftest/test_slot_host_facades.py` MUST pin both negative fault-injection scenarios (deleted `.ets` and gutted `"// gutted\n"` `.ets`) asserting `result.ok is False`, non-empty `outcome.violations`, and non-empty `fix_hint`, AND dynamically compute the expected total target count in `test_verify_gate_schedules_the_gate_lane_and_fails_on_a_facade_fault` (instead of hardcoding `targets=15/17`) so adding `engine_stateful_fuzz_test.cpp` (target #15) keeps selftests green.
2. **Eliminate Duplicate Fast-Lane Execution in `harness/verify_gate.py`**:
   - `run_verify_gate` already executes `run_verify_fast(root, no_cache=True, ...)` (covering `slot_01..03` uncached). The subsequent gate-lane pass MUST execute only slots whose `MANIFEST.lane == "gate"` (e.g. `slot_04_host_facades`), preserving `slot_crash` exception wrapping and identical `targets=18/18` (`15` fast + `3` gate-lane) output format.
3. **Eliminate `CCACHE_RECACHE=1` Cache Thrashing (`harness/slots/slot_03_cmake_ninja.py`)**:
   - `_env(root, no_cache)` keeps `CCACHE_BASEDIR=str(root)` and `CCACHE_NOHASHDIR="1"` and omits `CCACHE_RECACHE=1`. `--clean-first` in `_build` still wipes `.harness/build/<worktree>/cmake` objects and binaries on `no_cache=True`, guaranteeing fresh relinking, `codesign`, and `cached=False` while letting temporary selftest repos hit `ccache`.
   - Tier-A microkernel (`harness/kernel/*`) and `spec/kernel.lock` remain 100% untouched.

### 2.2 Catalog Parser, Reverse Sync Bridge & JSON Config Validation (`core/src/`)

1. **Base-Compatibility Gating Before Ability Winner Selection (`F-7816593dd003`)**:
   - In `core/src/catalog_parser.cpp` (`parse_catalog_json`), collect all structurally valid `role != "base"` entries into `std::vector<CatalogEntry> ability_candidates` before selecting the winning `base`.
   - If no `base` survives, `result.skipped_entries += static_cast<int>(ability_candidates.size())` and return an empty accepted snapshot.
   - Once `snapshot.base` is selected, filter `ability_candidates` by `compare_versions(candidate.min_base_version, snapshot.base.semver, &valid)` (`!valid || cmp > 0` increments `result.skipped_entries` and skips the candidate). Only among surviving base-compatible candidates, select one winner per `ability_name` via `beats(candidate, current)` (without incrementing `skipped_entries` when one compatible entry beats another compatible entry, preserving 100% parity with the 14 frozen golden vectors in `spec/vectors/phase2a_catalog_vectors.json`).
2. **Reject Negative `status_code` in Reverse Sync Host Bridge (`F-061d7480472f`)**:
   - In `core/src/capability_bridge.cpp`, both `engine_reverse_sync` (`usable` check) and `map_sync_host_envelope` MUST reject `status_code < 0` and return `make_host_failure(MDE_ERR_HOST_BRIDGE, ...)` (matching the async reverse bridge's rejection of negative status codes).
3. **Strict `default_timeout_ms` Bounds in `mde_engine_create_json` (`F-d84dbbf3807d`, `F-9fb9c48f7d27`)**:
   - In `core/src/engine_actor.cpp` (`mde_engine_create_json`), when `"default_timeout_ms"` is present and not `null`, it MUST be a JSON integer in `[0, UINT32_MAX]`. Any negative value (`-1`), overflow (`4294967296`, `4294967297`), or non-integer (`"100"`, `true`, `1.5`) MUST return `nullptr`. Omitted, `null`, or `0` selects the documented `3000` ms default.

### 2.3 Engine Raw-Borrow Lifetime, Token-Bound Timeout Cancel, Epoch Linearization & Stateful Fuzzer

1. **Atomic Raw-Pointer Borrow Synchronized with `mde_engine_destroy` (`F-ecfa886787ce`)**:
   - Track every live `mde_engine*` in `std::unordered_set<mde_engine*> g_live_engines` under `g_handle_mu` (inserted in `engine_create` **before** launching `engine->actor = std::thread(...)` so an Actor callback can never observe an unregistered engine).
   - Replace `EngineBorrow` with `RawEngineRef(mde_engine* engine)` which locks `g_handle_mu`, checks `g_live_engines.find(engine) != g_live_engines.end()`, and only then calls `engine->retain()` (never dereferencing `engine` if absent).
   - `mde_engine_destroy` and `mde_engine_handle_try_destroy` atomically claim destruction under `g_handle_mu` by erasing `engine` from `g_live_engines` (and `g_handles` if `handle_id != 0`) *before* `post_stop()` / `actor.join()` / `release()`. If `engine` was already claimed, return immediately.
   - `mde_engine_sync_catalog` checks `on_actor_thread(engine)` (pointer comparison only, zero dereference) and immediately acquires `RawEngineRef borrow(engine)`; if `borrow.get() == nullptr`, sets `*out_outcome = MDE_SYNC_NOT_READY` and returns `MDE_ERR_ENGINE_STOPPED` without dereferencing `engine`.
2. **Token/State-Bound Delayed Timeout Cancel (`F-23e5c5f4cd8d`)**:
   - `mde_engine_invoke_sync` allocates `std::shared_ptr<mde::SyncCommandState> state` and passes it to `actor_invoke`. On `MDE_ERR_TIMEOUT`, it posts `engine->actor_cancel_sync(id, state)` which cancels `calls[id]` **only if** `it != calls.end() && it->second->sync == state`. A superseding `invoke_async` or newer `invoke_sync` reusing the same explicit `call_id` is never cancelled by the late timeout cancel.
3. **Reentrancy Guard & Linearizable Catalog Epoch (`F-440e071553e1`, `F-ed948294cece`, `F-4ef97d59f187`, `F-c9d77f767f17`, `F-680146236735`)**:
   - `mde_engine_set_catalog_port` checks `if (on_actor_thread(engine)) return MDE_ERR_REENTRANT;` before any state mutation; `run_sync_until` also defensively returns `MDE_ERR_REENTRANT` when `on_actor_thread(engine)`.
   - `catalog_epoch` is guarded by leaf mutex `port_mu` (synchronized with `std::atomic<uint64_t> epoch` inside `port_mu`), and `actor_applied_epoch` is actor-owned:
     - `mde_engine_set_catalog_port`: atomically updates `catalog_port` and increments `catalog_epoch` under `port_mu`. When `port == nullptr`, Actor clears snapshot only if `new_epoch >= actor_applied_epoch` (updating `actor_applied_epoch`).
     - `mde_engine_apply_catalog_json`: runs `parse_catalog_json` **first**; malformed/rejected inputs return `MDE_ERR_MALFORMED_JSON` without modifying `catalog_epoch`. Only after `parsed.accepted`, increments `catalog_epoch` under `port_mu` and commits on Actor if `new_epoch >= actor_applied_epoch`.
     - `mde_engine_clear_catalog`: increments `catalog_epoch` under `port_mu` and clears on Actor if `new_epoch >= actor_applied_epoch`.
     - `mde_engine_sync_catalog`: captures both `port` and `ticket->epoch = engine->catalog_epoch` in a **single** `port_mu` critical section. Before committing on Actor (both `MDE_SYNC_OK` and `MDE_SYNC_NO_DELIVERY`), re-reads `current_epoch` under `port_mu` and commits only if `ticket->epoch == current_epoch && ticket->epoch >= actor_applied_epoch` (updating `actor_applied_epoch`), otherwise discards cleanly.
4. **Deterministic Stateful Concurrency & Invariant Fuzzer (`tests/core/engine_stateful_fuzz_test.cpp`)**:
   - Auto-discovered target #15 in `verify-fast.sh`; runs 8 deterministic PRNG seeds (`MDE_RECORD_VECTOR()` once per seed, matching the 8-entry default vector file) in `< 0.5s` under ASan.
   - Fuzzes concurrent `apply_catalog_json` (valid + malformed), `sync_catalog` (ok, no_delivery, timeout, late callback), `set_catalog_port` (swap + null), `clear_catalog`, `invoke_sync`/`invoke_async`/`cancel_call` with colliding `call_id`s, and concurrent destruction: specifically racing `mde_engine_destroy` against `mde_engine_sync_catalog` on raw `mde_engine_t*` (after joining other raw-pointer worker threads) and racing `mde_engine_handle_try_destroy` against all `mde_engine_handle_*` APIs concurrently.
   - Asserts zero ASan/UAF, bounded timeout waits, no stale resurrection, no false cancel of superseding calls, and `mde_test_live_buffers() == 0 && mde_test_live_engines() == 0` after every seed.

---

## 3. Acceptance Criteria

- `./harness/doctor.sh` → `PASS | checks=13/13 | skipped=0`
- `./harness/verify-fast.sh` → `PASS | targets=15/15 | skipped=0`
- `MDE_ALLOW_PROTECTED_EDIT=1 ./harness/verify-gate.sh --base main --no-selftest` → `PASS | targets=18/18 | skipped=0`
- `./harness/verify-harness.sh` → `PASS (< 90s) | selftest=79+ | skipped=0`
- `./harness/calibrate.sh slo` → `PASS | breaches=0 | corrupt=0 | skipped=0`
- Incremental `code-review` (`sinceReviewId: "r-mxymn72t-e64816"`) closes all 12 inherited findings (`resolved`) with 0 unresolved `medium+` findings.
