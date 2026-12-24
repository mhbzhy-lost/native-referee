# ADR 0001: Pure C99 ABI Boundary and Thin Stateless Adapters

- **Status**: Accepted
- **Date**: 2026-12-24

## Context

`compat` targets three mobile platforms with incompatible native toolchains and runtimes: iOS (ObjC++ / Swift), Android (JNI / Java), and HarmonyOS (NAPI / ArkTS). Putting business logic, concurrency primitives, or C++ STL types into platform adapters duplicates bugs across platforms and makes offline verification impossible without all three mobile SDKs.

## Decision

1. **Pure C99 Public ABI**: `include/mde/mde_c_api.h` is the sole public contract between `core/` and all platform layers. It must compile cleanly under `clang -x c -std=c99 -pedantic -Werror`, forbid C++/platform headers (`spec/architecture.json` `public_header_forbidden`), and pass data via explicit `mde_buffer_t` ownership.
2. **Handle Table Isolation**: Platform adapters and host facades must reference engine instances via opaque `uint64_t` handles (`mde_engine_handle_*`) rather than raw `mde_engine_t*` pointers, enforced by `harness/rules/no-adapter-raw-engine.yml`.
3. **Thin Stateless Adapters**: Files under `adapters/{ios,android,harmony}` are capped at `<= 200` LOC, forbidden from using `std::mutex`/`std::thread` (`harness/rules/no-adapter-concurrency.yml`), and forbidden from including `core/src/*` or `core/private/*`.

## Consequences

- **Positive**: All business logic, concurrency, and memory safety live once in `core/src/` and can be verified offline with ASan/UBSan and lightweight JNI/NAPI sysroot shims (`tests/shims/sysroot`).
- **Negative**: Cross-boundary payloads incur JSON/buffer marshalling and require keeping `mde_c_api.h` disciplined; compatibility shims for legacy host APIs live in `compat/` rather than polluting `core/`.
