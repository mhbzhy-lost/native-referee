// HarmonyOS NAPI engine glue (Spec §4.6): stateless exports over core-managed uint64_t handles (int64 on the
// JS side, always < 2^53). Arguments are read inside a short napi_handle_scope that is closed before the
// return value is created, so results live in the caller's scope and every path leaves scopes balanced.
#include <napi/native_api.h>

#include "mde/mde_c_api.h"

#include <cstdint>
#include <string>

namespace {

constexpr int32_t k_invalid = static_cast<int32_t>(MDE_ERR_INVALID_ARG);

// Balanced handle scope: opened on construction, closed on every exit path (including early returns).
class Scope {
public:
    explicit Scope(napi_env e) : env_(e) {
        if (env_ != nullptr) ok_ = napi_open_handle_scope(env_, &scope_) == napi_ok;
    }
    ~Scope() {
        if (ok_) napi_close_handle_scope(env_, scope_);
    }
    bool ok() const { return ok_; }

private:
    napi_env env_;
    napi_handle_scope scope_ = nullptr;
    bool ok_ = false;
};

size_t read_args(napi_env env, napi_callback_info info, size_t want, napi_value* argv) {
    if (info == nullptr) return 0;
    size_t argc = want;
    if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok) return 0;
    return argc;
}

bool get_i64(napi_env env, napi_value v, int64_t* out) {
    return v != nullptr && napi_get_value_int64(env, v, out) == napi_ok;
}
bool get_i32(napi_env env, napi_value v, int32_t* out) {
    return v != nullptr && napi_get_value_int32(env, v, out) == napi_ok;
}

bool get_string(napi_env env, napi_value v, std::string* out) {
    size_t len = 0;
    if (v == nullptr || napi_get_value_string_utf8(env, v, nullptr, 0, &len) != napi_ok) return false;
    out->assign(len, '\0');
    size_t copied = 0;
    if (len > 0 && napi_get_value_string_utf8(env, v, &(*out)[0], len + 1, &copied) != napi_ok) return false;
    if (len > 0) out->resize(copied);
    return true;
}

napi_value make_i32(napi_env env, int32_t value) {
    napi_value result = nullptr;
    if (napi_create_int32(env, value, &result) != napi_ok) return nullptr;
    return result;
}
napi_value make_i64(napi_env env, int64_t value) {
    napi_value result = nullptr;
    if (napi_create_int64(env, value, &result) != napi_ok) return nullptr;
    return result;
}

// Handle argument -> id. Forged / stale / zero ids become 0, which every handle entry rejects (INVALID_ARG).
uint64_t handle_of(napi_env env, napi_value v) {
    int64_t handle = 0;
    if (!get_i64(env, v, &handle) || handle <= 0 || static_cast<uint64_t>(handle) >= (1ull << 53)) return 0;
    return static_cast<uint64_t>(handle);
}

// Arguments are read inside a scope that closes before the export builds its return value: a real runtime
// invalidates napi_value handles of a closed scope, so results must be allocated in the caller's scope.
struct Input {
    bool scope_ok = false;
    size_t argc = 0;
    uint64_t handle = 0;
    std::string text;
    bool text_ok = false;
    int32_t timeout_ms = 0;
};

Input read_input(napi_env env, napi_callback_info info, size_t want, bool text_first) {
    Input in;
    Scope scope(env);
    if (!scope.ok()) return in;
    napi_value argv[3] = {nullptr, nullptr, nullptr};
    in.argc = read_args(env, info, want, argv);
    if (text_first) {
        in.text_ok = in.argc >= 1 && get_string(env, argv[0], &in.text);
    } else {
        if (in.argc >= 1) in.handle = handle_of(env, argv[0]);
        if (in.argc >= 2) in.text_ok = get_string(env, argv[1], &in.text);
        if (in.argc >= 3) get_i32(env, argv[2], &in.timeout_ms);
    }
    in.scope_ok = true;
    return in;
}

int32_t status_of(mde_status_t status) {
    return static_cast<int32_t>(status);
}

} // namespace

extern "C" napi_value mde_napi_engine_create(napi_env env, napi_callback_info info) {
    Input in = read_input(env, info, 1, true);
    if (!in.scope_ok) return nullptr;
    if (!in.text_ok) return make_i64(env, 0); /* no config: no engine */
    return make_i64(env, static_cast<int64_t>(mde_engine_handle_create_json(in.text.data(), in.text.size())));
}

extern "C" napi_value mde_napi_engine_destroy(napi_env env, napi_callback_info info) {
    Input in = read_input(env, info, 1, false);
    if (!in.scope_ok) return nullptr;
    return make_i32(env, status_of(mde_engine_handle_try_destroy(in.handle)));
}

extern "C" napi_value mde_napi_engine_apply_catalog_json(napi_env env, napi_callback_info info) {
    Input in = read_input(env, info, 2, false);
    if (!in.scope_ok) return nullptr;
    if (!in.text_ok) return make_i32(env, k_invalid);
    return make_i32(env, status_of(mde_engine_handle_apply_catalog_json(in.handle, in.text.data(), in.text.size())));
}

extern "C" napi_value mde_napi_engine_clear_catalog(napi_env env, napi_callback_info info) {
    Input in = read_input(env, info, 1, false);
    if (!in.scope_ok) return nullptr;
    return make_i32(env, status_of(mde_engine_handle_clear_catalog(in.handle)));
}

extern "C" napi_value mde_napi_engine_is_ready(napi_env env, napi_callback_info info) {
    Input in = read_input(env, info, 1, false);
    if (!in.scope_ok) return nullptr;
    return make_i32(env, mde_engine_handle_is_ready(in.handle) != 0 ? 1 : 0);
}

extern "C" napi_value mde_napi_engine_has_ability(napi_env env, napi_callback_info info) {
    Input in = read_input(env, info, 2, false);
    if (!in.scope_ok) return nullptr;
    return make_i32(env, (in.text_ok && mde_engine_handle_has_ability(in.handle, in.text.c_str()) != 0) ? 1 : 0);
}

// Returns { status: int32, response?: string } -- response is the UTF-8 JSON envelope produced by the engine.
extern "C" napi_value mde_napi_engine_invoke_sync(napi_env env, napi_callback_info info) {
    Input in = read_input(env, info, 3, false);
    if (!in.scope_ok) return nullptr;
    napi_value obj = nullptr;
    if (napi_create_object(env, &obj) != napi_ok) return nullptr;
    mde_status_t status = MDE_ERR_INVALID_ARG;
    mde_buffer_t response{};
    if (in.text_ok) {
        status = mde_engine_handle_invoke_sync(in.handle, in.text.data(), in.text.size(),
                                               (in.timeout_ms > 0) ? static_cast<uint32_t>(in.timeout_ms) : 0u, &response);
    }
    if (response.data != nullptr) {
        napi_value resp = nullptr;
        if (napi_create_string_utf8(env, response.data, response.len, &resp) == napi_ok) {
            napi_set_named_property(env, obj, "response", resp);
        }
        mde_buffer_free(&response);
    }
    napi_value st = make_i32(env, status_of(status));
    if (st != nullptr) napi_set_named_property(env, obj, "status", st);
    return obj;
}
