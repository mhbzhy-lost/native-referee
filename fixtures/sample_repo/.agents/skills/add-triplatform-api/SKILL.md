---
name: add-triplatform-api
description: Use when adding or changing a cross-platform engine capability in the compat repo - a new C99 ABI function in include/mde/mde_c_api.h, its core/src/*.cpp implementation, the iOS, Android JNI and HarmonyOS NAPI adapters, and the auto-discovered tests with golden vectors. Provides the 5-step checklist, minimal standard templates per layer, and the anti-patterns the L0 sensors and fix_hint lines reject.
---

# Add a Tri-Platform API (iOS / Android / HarmonyOS)

Read `AGENTS.md` first. Build wiring is automatic: verify_fast compiles every `core/src/*.cpp` and the matching adapters into your test, so you only add files. Never include a `core/src/*.cpp` or `adapters/*/*.mm` source from a test, never hand-edit a `vectors_run` count, never touch referee or `spec/` to make something compile.

## The 5-Step Checklist (in order)

1. **Declare (pure C99)** in `include/mde/mde_c_api.h`: zero-arg functions use `(void)`; only `<stddef.h>` / `<stdint.h>` types; no C++ or platform headers. Do not bump `MDE_ABI_VERSION` unless `spec/dependencies.json` changes under review.
2. **Implement (C++20)** in a new `core/src/<name>.cpp`: include the public header (plus `mini_json.hpp` if you parse JSON). Every `mde_buffer_t` you hand out must call `mde_test_note_buffer_alloc()` inside `#ifdef MDE_TEST_ALLOC_COUNTERS`; free only through `mde_buffer_free` (or call `mde_test_note_buffer_free()`), so `mde_test_live_buffers()` returns to 0 after each vector.
3. **Bind (three thin adapters)** — transcode and forward only (≤ 200 lines, no `std::mutex` / `std::thread`, never include anything from core internals):
   - iOS `adapters/ios/*.mm`: ObjC++ ARC, `NSData` / `NSString` ↔ UTF-8 bytes, copy the result then `mde_buffer_free`.
   - Android `adapters/android/*.cpp`: `GetStringChars` / `ReleaseStringChars` for input, `NewString` (UTF-16) for output — never `NewStringUTF` (the shim rejects 4-byte sequences as Modified UTF-8); guard out-arrays with `env->GetArrayLength(arr) >= 1` before `SetIntArrayRegion`.
   - HarmonyOS `adapters/harmony/*.cpp`: one `napi_handle_scope` per call, `napi_close_handle_scope` on every return path, two-call `napi_get_value_string_utf8` (size, then copy), `napi_create_string_utf8` for output.
4. **Test (auto-discovered)** — `tests/core/<feature>_test.cpp` and `tests/adapters/<platform>_<feature>_test.{mm,cpp}`; declare `extern "C"` prototypes for the core test hooks; use `MDE_CHECK`, call `MDE_RECORD_VECTOR()` once per golden vector, end with `MDE_PRINT_STATS(); return MDE_TEST_EXIT_CODE();`. Adapter tests compile against `tests/shims/sysroot` (JNI / NAPI shims that assert Modified UTF-8 safety and `open_handle_scopes() == 0`).
5. **Vectors & verify** — consume the default `spec/vectors/chassis_smoke_vectors.json` (argv[1], 8 entries), or add `spec/vectors/<feature>_vectors.json` and declare `MDE_SET_VECTOR_FILE("spec/vectors/<feature>_vectors.json")` so `vectors_run` is cross-checked against that file; then run the 4-step loop from `AGENTS.md` and read every `fix_hint:` line before editing.

## Minimal Standard Templates

### 1. Public header — pure C99 (fragment for include/mde/mde_c_api.h)

```c
/* Zero-arg => (void). Unused named parameter in a definition => (void)name;  */
mde_status_t mde_batch_summary(const char* request_json, size_t request_len, mde_buffer_t* out_response);
uint32_t mde_abi_version(void);
```

### 2. Core — core/src/<name>.cpp (auto-linked into every target)

```cpp
#include "mde/mde_c_api.h"

#include <cstdlib>
#include <cstring>

#ifdef MDE_TEST_ALLOC_COUNTERS
extern "C" void mde_test_note_buffer_alloc(void);
#endif

namespace {
mde_status_t write_bytes(const char* data, size_t len, mde_buffer_t* out) {
    char* mem = static_cast<char*>(std::malloc(len + 1));
    if (mem == nullptr) {
        return MDE_ERR_INTERNAL;
    }
    std::memcpy(mem, data, len);
    mem[len] = '\0';
    out->data = mem;
    out->len = len;
#ifdef MDE_TEST_ALLOC_COUNTERS
    mde_test_note_buffer_alloc(); /* one tracked buffer; mde_buffer_free decrements it */
#endif
    return MDE_OK;
}
} // namespace

extern "C" mde_status_t mde_batch_summary(const char* request_json, size_t request_len, mde_buffer_t* out_response) {
    if (out_response == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    out_response->data = nullptr;
    out_response->len = 0;
    if (request_json == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    return write_bytes(request_json, request_len, out_response);
}
```

### 3a. iOS — adapters/ios/*.mm (ObjC++ ARC, Foundation linked automatically)

```objc
#import <Foundation/Foundation.h>
#include "mde/mde_c_api.h"

NSString* mde_ios_batch_summary_json(NSString* requestJson, int32_t* outStatus) {
    mde_buffer_t out{};
    mde_status_t st = MDE_ERR_INVALID_ARG;
    NSData* data = (requestJson != nil) ? [requestJson dataUsingEncoding:NSUTF8StringEncoding] : nil;
    if (data != nil) {
        st = mde_batch_summary(static_cast<const char*>(data.bytes), static_cast<size_t>(data.length), &out);
    }
    if (outStatus != nullptr) {
        *outStatus = static_cast<int32_t>(st);
    }
    NSString* result = nil;
    if (out.data != nullptr) {
        result = [[NSString alloc] initWithBytes:out.data length:out.len encoding:NSUTF8StringEncoding]; /* ARC owns it */
        mde_buffer_free(&out);
    }
    return result;
}
```

### 3b. Android JNI — adapters/android/*.cpp (UTF-16 in, UTF-16 out, guarded out-array)

```cpp
#include <jni.h>
#include "mde/mde_c_api.h"
#include <string>
#include <vector>

/* utf16_to_utf8 / utf8_to_utf16 already exist in adapters/android/mde_android_jni.cpp: add your
   export to that file (or copy the helpers) so one platform stays one adapter. */
jstring mde_jni_batch_summary(JNIEnv* env, jstring request_json, int32_t* out_status) {
    if (env == nullptr || request_json == nullptr) {
        if (out_status != nullptr) *out_status = static_cast<int32_t>(MDE_ERR_INVALID_ARG);
        return nullptr;
    }
    const jsize u16_len = env->GetStringLength(request_json);
    const jchar* u16 = env->GetStringChars(request_json, nullptr); /* UTF-16: never NewStringUTF */
    std::string req_utf8 = (u16 != nullptr) ? utf16_to_utf8(u16, u16_len) : std::string{};
    if (u16 != nullptr) {
        env->ReleaseStringChars(request_json, u16);
    }

    mde_buffer_t out{};
    mde_status_t st = mde_batch_summary(req_utf8.data(), req_utf8.size(), &out);
    if (out_status != nullptr) *out_status = static_cast<int32_t>(st);
    jstring result = nullptr;
    if (out.data != nullptr) {
        std::vector<jchar> resp_u16 = utf8_to_utf16(out.data, out.len);
        result = env->NewString(resp_u16.data(), static_cast<jsize>(resp_u16.size()));
        mde_buffer_free(&out);
    }
    return result;
}

extern "C" JNIEXPORT jstring JNICALL Java_mde_NativeBridge_batchSummary(
    JNIEnv* env, jclass /*clazz*/, jstring request_json, jintArray out_status) {
    int32_t status = static_cast<int32_t>(MDE_ERR_INTERNAL);
    jstring resp = mde_jni_batch_summary(env, request_json, &status);
    if (env != nullptr && out_status != nullptr && env->GetArrayLength(out_status) >= 1) { /* >= 1 before writing */
        const jint val = static_cast<jint>(status);
        env->SetIntArrayRegion(out_status, 0, 1, &val);
    }
    return resp;
}
```

### 3c. HarmonyOS NAPI — adapters/harmony/*.cpp (scope per call, closed on every path)

```cpp
#include <napi/native_api.h>
#include "mde/mde_c_api.h"
#include <string>

napi_value mde_napi_batch_summary(napi_env env, napi_value request_val, int32_t* out_status) {
    if (env == nullptr || request_val == nullptr) {
        if (out_status != nullptr) *out_status = static_cast<int32_t>(MDE_ERR_INVALID_ARG);
        return nullptr;
    }
    napi_handle_scope scope = nullptr; /* inner scope only for reading the input ... */
    if (napi_open_handle_scope(env, &scope) != napi_ok) {
        if (out_status != nullptr) *out_status = static_cast<int32_t>(MDE_ERR_INTERNAL);
        return nullptr;
    }
    size_t req_len = 0;                /* two-call: size first ... */
    if (napi_get_value_string_utf8(env, request_val, nullptr, 0, &req_len) != napi_ok) {
        napi_close_handle_scope(env, scope);
        if (out_status != nullptr) *out_status = static_cast<int32_t>(MDE_ERR_INVALID_ARG);
        return nullptr;
    }
    std::string req_utf8(req_len, '\0');
    size_t copied = 0;                 /* ... then copy */
    if (napi_get_value_string_utf8(env, request_val, req_utf8.data(), req_len + 1, &copied) != napi_ok) {
        napi_close_handle_scope(env, scope);
        if (out_status != nullptr) *out_status = static_cast<int32_t>(MDE_ERR_INTERNAL);
        return nullptr;
    }
    req_utf8.resize(copied);
    napi_close_handle_scope(env, scope); /* ... closed here; the result lives in the caller's scope */

    mde_buffer_t out{};
    mde_status_t st = mde_batch_summary(req_utf8.data(), req_utf8.size(), &out);
    if (out_status != nullptr) *out_status = static_cast<int32_t>(st);
    napi_value result = nullptr;
    if (out.data != nullptr) {
        napi_create_string_utf8(env, out.data, out.len, &result);
        mde_buffer_free(&out);
    }
    return result;
}
```

### 4. Test — tests/core/<feature>_test.cpp (auto-discovered, auto-linked, own golden file)

```cpp
#include "mde/mde_c_api.h"
#include "mde_check.h"
#include "mini_json.hpp"

#include <fstream>
#include <sstream>
#include <string>

extern "C" size_t mde_test_live_buffers(void); /* core is compiled with -DMDE_TEST_ALLOC_COUNTERS=1 */

static std::string read_file_all(const std::string& path) {
    std::ifstream ifs(path, std::ios::binary);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

int main() {
    const std::string vectors_path = "spec/vectors/batch_summary_vectors.json"; /* drop both lines to use argv[1] */
    MDE_SET_VECTOR_FILE(vectors_path.c_str()); /* cxx_runner checks vectors_run == entry count of this file */

    std::string raw = read_file_all(vectors_path);
    mini_json::Value root;
    std::string err;
    MDE_CHECK(mini_json::parse(raw, root, err));
    MDE_CHECK(root.is_array());
    if (root.is_array()) {
        for (const auto& item : root.as_array()) {
            MDE_RECORD_VECTOR(); /* exactly once per vector */
            const std::string req = mini_json::dump(item);
            mde_buffer_t buf{};
            MDE_CHECK(mde_batch_summary(req.data(), req.size(), &buf) == MDE_OK);
            MDE_CHECK(mde_test_live_buffers() == 1u); /* the allocation went through the note hook */
            mde_buffer_free(&buf);
            MDE_CHECK(mde_test_live_buffers() == 0u);
        }
    }
    MDE_PRINT_STATS(); /* prints [MDE_VECTOR_FILE] then [MDE_TEST_STATS] */
    return MDE_TEST_EXIT_CODE();
}
```

Adapter tests follow the same shape: include `<jni.h>` or `<napi/native_api.h>` (resolved from `tests/shims/sysroot`), declare the adapter entry point with C++ linkage, drive it over the golden vectors, and assert the shim invariants (`open_handle_scopes() == 0`, no Modified UTF-8 abort, out-array written only when `GetArrayLength >= 1`).

## Anti-Patterns (what the referee rejects and what to do instead)

| Don't | Sensor / symptom | Do instead |
|---|---|---|
| Including a `core/src/*.cpp` or `adapters/*/*.mm` source from a test | `no-test-cpp-include` (ast-grep rule) | just declare the prototype; every source is already linked |
| Hand-editing `vectors_run` or printing fake stats | `vectors_run mismatch`, `missing [MDE_TEST_STATS]` | `MDE_RECORD_VECTOR()` per vector, or `MDE_SET_VECTOR_FILE` for your own golden file |
| `std::mutex`, `std::thread` or core-internal includes in adapters | `no-adapter-concurrency`, `adapter_core_private_include` | stateless transcode + forward into `core/src/*.cpp` |
| Adapter longer than 200 lines | `adapter_loc` | move helpers into core |
| `NewStringUTF` with emoji / 4-byte UTF-8 | shim abort (Modified UTF-8) | `GetStringChars` / `NewString` (UTF-16) |
| Writing `out_status` without `GetArrayLength(out_status) >= 1` | JNI abort | guard before `SetIntArrayRegion` |
| Creating `napi_value` outside a `napi_handle_scope`, or skipping `napi_close_handle_scope` | shim assert `open_handle_scopes() == 0` | one scope per call, closed on every return path |
| C++ / platform headers in `include/mde/mde_c_api.h`; `uint32_t f();` | `c99_abi_header` (C99 check) | `uint32_t f(void);`, `<stddef.h>` / `<stdint.h>` only |
| Registering a target in verify_fast | protected-zone edit, rejected by the gate | drop the file into `tests/core` or `tests/adapters` — discovery is automatic |
| Growing the counter inside `core/src/version_probe.cpp` | needless coupling | call `mde_test_note_buffer_alloc()` from your own translation unit |
