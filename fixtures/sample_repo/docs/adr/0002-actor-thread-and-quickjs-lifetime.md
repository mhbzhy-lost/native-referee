# ADR 0002: Actor-Serialized JS Execution and Destroy-Safe Borrowing

- **Status**: Accepted
- **Date**: 2026-12-24

## Context

QuickJS runtimes are single-threaded and sensitive to native stack boundaries (especially on `std::thread` stacks as small as 512 KiB). Meanwhile, host apps invoke `mde_engine_*`, cancel calls, trigger catalog refreshes, and call `mde_engine_destroy` concurrently from arbitrary UI/worker threads.

## Decision

1. **Single Actor Thread Ownership**: All JS runtime entries (script eval, ability invocation, microtask draining, reverse-reply continuations, and context resets) execute exclusively on the engine's Actor thread.
2. **Borrow-Before-Deref**: Every raw pointer C API entry borrows through `mde::RawEngineRef` (lookup in `g_live_engines` under `g_handle_mu` + `retain()`) before dereferencing `mde_engine*`; handle entries borrow through `mde::HandleRef`. Destroy claims the engine atomically once, unregisters it, and lets in-flight borrows drain before freeing.
3. **Stack Anchoring & Bounded Execution**: Every QuickJS/Legacy entry re-anchors `JS_UpdateStackTop` and clamps the JS stack limit against real thread stack headroom (`kNativeStackReserveBytes` reserve), polls a monotonic deadline interrupt to break infinite loops, and caps microtasks per call.
4. **Deterministic Leak Contract**: Every core allocation handed out as `mde_buffer_t` is tracked via `mde_test_note_buffer_alloc()` / `mde_test_note_buffer_free()` so every test verifies `mde_test_live_buffers() == 0`.

## Consequences

- **Positive**: Eliminates cross-thread JS corruption, prevents use-after-free on concurrent destroy, and keeps wedged JS from hanging host shutdown indefinitely.
- **Negative**: Synchronous C API calls from inside the Actor thread itself must be rejected (`MDE_ERR_REENTRANT`) rather than deadlocking, and `RawEngineRef` lookups must never be "simplified away" as seemingly redundant pointer checks.
