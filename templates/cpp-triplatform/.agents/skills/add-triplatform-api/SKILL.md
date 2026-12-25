---
name: add-triplatform-api
description: Use when adding or changing a cross-platform engine capability in __PKG_NAME__ - a new C99 ABI function in include/__PREFIX__/__PREFIX___c_api.h, its core/src/*.cpp implementation, the iOS, Android JNI and HarmonyOS NAPI adapters, and the auto-discovered tests with golden vectors. Provides the 5-step checklist, minimal standard templates per layer, and the anti-patterns the L0 sensors and fix_hint lines reject.
---

# Add a Tri-Platform API (iOS / Android / HarmonyOS)

Read `AGENTS.md` first. Build wiring is automatic: `./verify-fast` compiles every `core/src/*.cpp` and the matching adapters into your test, so you only add files. Never include a `core/src/*.cpp` or `adapters/*/*.mm` source from a test, never hand-edit a `vectors_run` count, never touch `spec/` to make something compile.

> **Naming boundary:** Public ABI types, functions, and macros use `__PREFIX__` / `__PREFIX_UPPER__`. Referee test-harness wire constants (`MDE_CHECK`, `MDE_RECORD_VECTOR`, `MDE_PRINT_STATS`, `MDE_TEST_EXIT_CODE`, `MDE_SET_VECTOR_FILE`, `mde_check.h`, `MDE_TEST_ALLOC_COUNTERS`) stay `MDE_*` verbatim because the referee runner parses them.

## The 5-Step Checklist (in order)

1. **Declare (pure C99)** in `include/__PREFIX__/__PREFIX___c_api.h`: zero-arg functions use `(void)`; only `<stddef.h>` / `<stdint.h>` types; no C++ or platform headers. Do not bump `__PREFIX_UPPER___ABI_VERSION` unless `spec/dependencies.json` changes under review.
2. **Implement (C++20)** in a new `core/src/<name>.cpp`: include the public header. If your API allocates an owned output buffer, call `mde_test_note_buffer_alloc()` inside `#ifdef MDE_TEST_ALLOC_COUNTERS`; free only through your public free function (which calls `mde_test_note_buffer_free()`), so `mde_test_live_buffers()` returns to `0` after each vector.
3. **Bind (three thin adapters)** — transcode and forward only (≤ 200 lines, no `std::mutex` / `std::thread`, never include anything from core internals):
   - iOS `adapters/ios/*.mm`: ObjC++ ARC, `NSData` / `NSString` ↔ UTF-8 bytes, copy the result then free the engine buffer.
   - Android `adapters/android/*.cpp`: `GetStringChars` / `ReleaseStringChars` for input, `NewString` (UTF-16) for output — never `NewStringUTF` (Modified UTF-8 rejects 4-byte sequences); guard out-arrays with `env->GetArrayLength(arr) >= 1` before `SetIntArrayRegion`.
   - HarmonyOS `adapters/harmony/*.cpp`: one `napi_handle_scope` per call, `napi_close_handle_scope` on every return path, two-call `napi_get_value_string_utf8` (size, then copy), `napi_create_string_utf8` for output.
4. **Test (auto-discovered)** — `tests/core/<feature>_test.cpp` and `tests/adapters/<platform>_<feature>_test.{mm,cpp}`; use `MDE_CHECK`, call `MDE_RECORD_VECTOR()` once per golden vector, end with `MDE_PRINT_STATS(); return MDE_TEST_EXIT_CODE();`. Adapter tests compile against `tests/shims/sysroot/` (JNI / NAPI shims that assert Modified UTF-8 safety and `open_handle_scopes() == 0`).
5. **Vectors & verify** — consume the default `spec/vectors/chassis_smoke_vectors.json` (argv[1]), or add `spec/vectors/<feature>_vectors.json` and declare `MDE_SET_VECTOR_FILE("spec/vectors/<feature>_vectors.json")` so `vectors_run` is cross-checked against that file; then run the 4-step loop from `AGENTS.md` and read every `fix_hint:` line before editing.

## Minimal Standard Templates

### 1. Public header — pure C99 (fragment for `include/__PREFIX__/__PREFIX___c_api.h`)

```c
#include <stddef.h>
#include <stdint.h>

typedef enum __PREFIX___status_e {
    __PREFIX_UPPER___OK = 0,
    __PREFIX_UPPER___ERR_INVALID_ARG = 1,
    __PREFIX_UPPER___ERR_INTERNAL = 2,
} __PREFIX___status_t;

typedef struct __PREFIX___buffer_s {
    char* data;
    size_t len;
} __PREFIX___buffer_t;

/* Zero-arg => (void). Unused named parameter in a definition => (void)name; */
int __PREFIX___abi_version(void);
__PREFIX___status_t __PREFIX___echo_bytes(const char* input, size_t input_len, __PREFIX___buffer_t* out);
void __PREFIX___buffer_free(__PREFIX___buffer_t* buf);
```

### 2. Core — `core/src/<name>.cpp` (auto-linked into every target)

```cpp
#include "__PREFIX__/__PREFIX___c_api.h"

#include <cstdlib>
#include <cstring>

#ifdef MDE_TEST_ALLOC_COUNTERS
extern "C" void mde_test_note_buffer_alloc(void);
extern "C" void mde_test_note_buffer_free(void);
#endif

extern "C" void __PREFIX___buffer_free(__PREFIX___buffer_t* buf) {
    if (buf == nullptr || buf->data == nullptr) {
        return;
    }
    std::free(buf->data);
    buf->data = nullptr;
    buf->len = 0;
#ifdef MDE_TEST_ALLOC_COUNTERS
    mde_test_note_buffer_free();
#endif
}

extern "C" __PREFIX___status_t __PREFIX___echo_bytes(
    const char* input, size_t input_len, __PREFIX___buffer_t* out) {
    if (out == nullptr) {
        return __PREFIX_UPPER___ERR_INVALID_ARG;
    }
    out->data = nullptr;
    out->len = 0;
    if (input == nullptr) {
        return __PREFIX_UPPER___ERR_INVALID_ARG;
    }
    char* mem = static_cast<char*>(std::malloc(input_len + 1));
    if (mem == nullptr) {
        return __PREFIX_UPPER___ERR_INTERNAL;
    }
    std::memcpy(mem, input, input_len);
    mem[input_len] = '\0';
    out->data = mem;
    out->len = input_len;
#ifdef MDE_TEST_ALLOC_COUNTERS
    mde_test_note_buffer_alloc();
#endif
    return __PREFIX_UPPER___OK;
}
```

### 3a. iOS — `adapters/ios/*.mm` (ObjC++ ARC, Foundation linked automatically)

```objc
#import <Foundation/Foundation.h>
#include "__PREFIX__/__PREFIX___c_api.h"

NSString* __PREFIX___ios_echo_string(NSString* input, int32_t* outStatus) {
    __PREFIX___buffer_t out{};
    __PREFIX___status_t st = __PREFIX_UPPER___ERR_INVALID_ARG;
    NSData* data = (input != nil) ? [input dataUsingEncoding:NSUTF8StringEncoding] : nil;
    if (data != nil) {
        st = __PREFIX___echo_bytes(
            static_cast<const char*>(data.bytes), static_cast<size_t>(data.length), &out);
    }
    if (outStatus != nullptr) {
        *outStatus = static_cast<int32_t>(st);
    }
    NSString* result = nil;
    if (out.data != nullptr) {
        result = [[NSString alloc] initWithBytes:out.data length:out.len encoding:NSUTF8StringEncoding];
        __PREFIX___buffer_free(&out);
    }
    return result;
}
```

### 3b. Android JNI — `adapters/android/*.cpp` (UTF-16 in, UTF-16 out, guarded out-array)

```cpp
#include <jni.h>
#include "__PREFIX__/__PREFIX___c_api.h"
#include <string>
#include <vector>

/* Provide utf16_to_utf8 / utf8_to_utf16 helpers in your Android adapter translation unit. */
jstring __PREFIX___jni_echo_string(JNIEnv* env, jstring input, int32_t* out_status) {
    if (env == nullptr || input == nullptr) {
        if (out_status != nullptr) *out_status = static_cast<int32_t>(__PREFIX_UPPER___ERR_INVALID_ARG);
        return nullptr;
    }
    const jsize u16_len = env->GetStringLength(input);
    const jchar* u16 = env->GetStringChars(input, nullptr); /* UTF-16: never NewStringUTF */
    std::string utf8 = (u16 != nullptr) ? utf16_to_utf8(u16, u16_len) : std::string{};
    if (u16 != nullptr) {
        env->ReleaseStringChars(input, u16);
    }

    __PREFIX___buffer_t out{};
    __PREFIX___status_t st = __PREFIX___echo_bytes(utf8.data(), utf8.size(), &out);
    if (out_status != nullptr) *out_status = static_cast<int32_t>(st);
    jstring result = nullptr;
    if (out.data != nullptr) {
        std::vector<jchar> resp_u16 = utf8_to_utf16(out.data, out.len);
        result = env->NewString(resp_u16.data(), static_cast<jsize>(resp_u16.size()));
        __PREFIX___buffer_free(&out);
    }
    return result;
}

extern "C" JNIEXPORT jstring JNICALL Java___PREFIX___NativeBridge_echoString(
    JNIEnv* env, jclass /*clazz*/, jstring input, jintArray out_status) {
    int32_t status = static_cast<int32_t>(__PREFIX_UPPER___ERR_INTERNAL);
    jstring resp = __PREFIX___jni_echo_string(env, input, &status);
    if (env != nullptr && out_status != nullptr && env->GetArrayLength(out_status) >= 1) {
        const jint val = static_cast<jint>(status);
        env->SetIntArrayRegion(out_status, 0, 1, &val);
    }
    return resp;
}
```

### 3c. HarmonyOS NAPI — `adapters/harmony/*.cpp` (scope per call, closed on every path)

```cpp
#include <napi/native_api.h>
#include "__PREFIX__/__PREFIX___c_api.h"
#include <string>

napi_value __PREFIX___napi_echo_string(napi_env env, napi_value input_val, int32_t* out_status) {
    if (env == nullptr || input_val == nullptr) {
        if (out_status != nullptr) *out_status = static_cast<int32_t>(__PREFIX_UPPER___ERR_INVALID_ARG);
        return nullptr;
    }
    napi_handle_scope scope = nullptr;
    if (napi_open_handle_scope(env, &scope) != napi_ok) {
        if (out_status != nullptr) *out_status = static_cast<int32_t>(__PREFIX_UPPER___ERR_INTERNAL);
        return nullptr;
    }
    size_t len = 0; /* two-call: size first, then copy */
    if (napi_get_value_string_utf8(env, input_val, nullptr, 0, &len) != napi_ok) {
        napi_close_handle_scope(env, scope);
        if (out_status != nullptr) *out_status = static_cast<int32_t>(__PREFIX_UPPER___ERR_INVALID_ARG);
        return nullptr;
    }
    std::string utf8(len, '\0');
    size_t copied = 0;
    if (napi_get_value_string_utf8(env, input_val, utf8.data(), len + 1, &copied) != napi_ok) {
        napi_close_handle_scope(env, scope);
        if (out_status != nullptr) *out_status = static_cast<int32_t>(__PREFIX_UPPER___ERR_INTERNAL);
        return nullptr;
    }
    utf8.resize(copied);
    napi_close_handle_scope(env, scope);

    __PREFIX___buffer_t out{};
    __PREFIX___status_t st = __PREFIX___echo_bytes(utf8.data(), utf8.size(), &out);
    if (out_status != nullptr) *out_status = static_cast<int32_t>(st);
    napi_value result = nullptr;
    if (out.data != nullptr) {
        napi_create_string_utf8(env, out.data, out.len, &result);
        __PREFIX___buffer_free(&out);
    }
    return result;
}
```

### 4. Test — `tests/core/<feature>_test.cpp` (auto-discovered, auto-linked)

```cpp
#include "__PREFIX__/__PREFIX___c_api.h"
#include "mde_check.h"

#include <cstring>

extern "C" size_t mde_test_live_buffers(void); /* core is compiled with -DMDE_TEST_ALLOC_COUNTERS=1 */

int main(void) {
    MDE_SET_VECTOR_FILE("spec/vectors/<feature>_vectors.json"); /* omit to use default argv[1] */
    const char* sample = "hello";
    MDE_RECORD_VECTOR(); /* call exactly once per golden vector consumed */
    __PREFIX___buffer_t buf{};
    MDE_CHECK(__PREFIX___echo_bytes(sample, std::strlen(sample), &buf) == __PREFIX_UPPER___OK);
    MDE_CHECK(mde_test_live_buffers() == 1u);
    __PREFIX___buffer_free(&buf);
    MDE_CHECK(mde_test_live_buffers() == 0u);
    MDE_PRINT_STATS();
    return MDE_TEST_EXIT_CODE();
}
```

Adapter tests follow the same shape: include `<jni.h>` or `<napi/native_api.h>` (resolved from `tests/shims/sysroot/`), declare the adapter entry point, drive it over the golden vectors, and assert shim invariants (`open_handle_scopes() == 0`, no Modified UTF-8 abort, out-array written only when `GetArrayLength >= 1`).

## Anti-Patterns (what the referee rejects and what to do instead)

| Don't | Sensor / symptom | Do instead |
|---|---|---|
| Including a `core/src/*.cpp` or `adapters/*/*.mm` source from a test | `no-test-cpp-include` (ast-grep rule) | declare the prototype; every source is already linked |
| Hand-editing `vectors_run` or printing fake stats | `vectors_run mismatch`, `missing [MDE_TEST_STATS]` | `MDE_RECORD_VECTOR()` per vector, or `MDE_SET_VECTOR_FILE` for your own golden file |
| `std::mutex`, `std::thread`, or core-internal includes in adapters | `no-adapter-concurrency`, `adapter_core_private_include` | stateless transcode + forward into `core/src/*.cpp` |
| Adapter longer than 200 lines | `adapter_loc` | move helpers into `core/src/*.cpp` |
| `NewStringUTF` with emoji / 4-byte UTF-8 | shim abort (Modified UTF-8) | `GetStringChars` / `NewString` (UTF-16) |
| Writing `out_status` without `GetArrayLength(out_status) >= 1` | JNI abort | guard before `SetIntArrayRegion` |
| Creating `napi_value` outside a `napi_handle_scope`, or skipping `napi_close_handle_scope` | shim assert `open_handle_scopes() == 0` | one scope per call, closed on every return path |
| C++ / platform headers in `include/__PREFIX__/__PREFIX___c_api.h`; `uint32_t f();` | `c99_abi_header` (C99 check) | `uint32_t f(void);`, `<stddef.h>` / `<stdint.h>` only |
| Registering a target in verify-fast | protected-zone edit, rejected by gate | drop the file into `tests/core/` or `tests/adapters/*` — discovery is automatic |
