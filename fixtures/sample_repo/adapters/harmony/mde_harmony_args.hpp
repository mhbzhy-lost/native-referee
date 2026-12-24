// Shared argument / result helpers for the stateless HarmonyOS NAPI adapters (Phase 2B). Arguments are
// copied into plain C++ values inside a short handle scope so results can be created in the caller's
// scope afterwards -- the same ownership pattern as mde_harmony_engine_napi.cpp.
#pragma once

#include <napi/native_api.h>

#include "mde/mde_c_api.h"

#include <cstdint>
#include <string>

namespace mde_harmony_args {

constexpr int32_t k_invalid = MDE_ERR_INVALID_ARG;

class Scope {
public:
    explicit Scope(napi_env env) : env_(env) { ok_ = napi_open_handle_scope(env, &scope_) == napi_ok; }
    ~Scope() {
        if (ok_) napi_close_handle_scope(env_, scope_);
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
    bool ok() const { return ok_; }

private:
    napi_env env_;
    napi_handle_scope scope_ = nullptr;
    bool ok_ = false;
};

inline bool get_i64(napi_env env, napi_value v, int64_t* out) {
    return v != nullptr && napi_get_value_int64(env, v, out) == napi_ok;
}

inline bool get_i32(napi_env env, napi_value v, int32_t* out) {
    return v != nullptr && napi_get_value_int32(env, v, out) == napi_ok;
}

inline bool get_string(napi_env env, napi_value v, std::string* out) {
    if (v == nullptr) return false;
    size_t len = 0;
    if (napi_get_value_string_utf8(env, v, nullptr, 0, &len) != napi_ok) return false;
    out->assign(len, '\0');
    size_t copied = 0;
    return napi_get_value_string_utf8(env, v, out->data(), len + 1, &copied) == napi_ok;
}

inline napi_value make_i32(napi_env env, int32_t v) {
    napi_value out = nullptr;
    napi_create_int32(env, v, &out);
    return out;
}

inline napi_value make_i64(napi_env env, int64_t v) {
    napi_value out = nullptr;
    napi_create_int64(env, v, &out);
    return out;
}

inline napi_value make_string(napi_env env, const char* text, size_t len) {
    napi_value out = nullptr;
    napi_create_string_utf8(env, text, len, &out);
    return out;
}

inline void set_i32(napi_env env, napi_value obj, const char* name, int32_t v) {
    napi_set_named_property(env, obj, name, make_i32(env, v));
}

inline void set_i64(napi_env env, napi_value obj, const char* name, int64_t v) {
    napi_set_named_property(env, obj, name, make_i64(env, v));
}

struct Arg {
    bool present = false;
    bool is_i64 = false;
    bool is_i32 = false;
    bool is_str = false;
    int64_t i64 = 0;
    int32_t i32 = 0;
    std::string str;
};

template <size_t N>
struct Args {
    Arg argv[N];
    size_t argc = 0;  // arguments actually supplied by the caller (<= N)
    bool scope_ok = false;
};

template <size_t N>
Args<N> read_args(napi_env env, napi_callback_info info) {
    Args<N> out;
    Scope scope(env);
    out.scope_ok = scope.ok();
    napi_value raw[N] = {};
    size_t argc = N;
    if (napi_get_cb_info(env, info, &argc, raw, nullptr, nullptr) != napi_ok) return out;
    out.argc = argc < N ? argc : N;
    for (size_t i = 0; i < out.argc; ++i) {
        Arg& arg = out.argv[i];
        arg.present = true;
        arg.is_i64 = get_i64(env, raw[i], &arg.i64);
        arg.is_i32 = get_i32(env, raw[i], &arg.i32);
        arg.is_str = get_string(env, raw[i], &arg.str);
    }
    return out;
}

// JS holds the uint64 engine / request id as a double-safe integer.
inline uint64_t id_arg(const Arg& arg) {
    return arg.is_i64 && arg.i64 > 0 && static_cast<uint64_t>(arg.i64) < (uint64_t{1} << 53)
               ? static_cast<uint64_t>(arg.i64)
               : 0;
}

inline int32_t as_i32(const Arg& arg) {
    if (arg.is_i32) return arg.i32;
    return arg.is_i64 ? static_cast<int32_t>(arg.i64) : 0;
}

// Timeouts travel as non-negative int32 milliseconds. Anything outside [0, INT32_MAX] -- including the
// negative int32 a naive cast would turn into a near-infinite uint32 wait -- is rejected by the caller.
// An absent argument means "no wait" (0).
inline bool timeout_arg(const Arg& arg, bool present, uint32_t* out) {
    if (!present) {
        *out = 0;
        return true;
    }
    const int64_t raw = arg.is_i64 ? arg.i64 : (arg.is_i32 ? arg.i32 : 0);
    if (raw < 0 || raw > 0x7fffffffLL) return false;
    *out = static_cast<uint32_t>(raw);
    return true;
}

inline int32_t status_of(mde_status_t status) { return static_cast<int32_t>(status); }

// `{status, response?}` -- the result shape shared by every text-returning Phase 2B export.
inline napi_value result_text(napi_env env, int32_t status, const char* text, size_t len) {
    napi_value out = nullptr;
    if (napi_create_object(env, &out) != napi_ok || out == nullptr) return nullptr;
    set_i32(env, out, "status", status);
    if (text != nullptr && len > 0) napi_set_named_property(env, out, "response", make_string(env, text, len));
    return out;
}

// Consumes a core buffer (freeing it) and renders it through result_text.
inline napi_value result_from_buffer(napi_env env, int32_t status, mde_buffer_t* buffer) {
    std::string text;
    if (buffer->data != nullptr && buffer->len > 0) text.assign(buffer->data, buffer->len);
    mde_buffer_free(buffer);
    return result_text(env, status, text.data(), text.size());
}

}  // namespace mde_harmony_args
