#ifndef MDE_HOST_SYSROOT_NAPI_NATIVE_API_H
#define MDE_HOST_SYSROOT_NAPI_NATIVE_API_H

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

typedef enum {
    napi_ok = 0,
    napi_invalid_arg = 1,
    napi_string_expected = 4,
    napi_generic_failure = 11
} napi_status;

// Module registration primitives (N-API): a callback is a plain function pointer over the env / cb-info pair.
struct napi_env__;
struct napi_value__;
struct napi_callback_info__;
typedef struct napi_env__* napi_env;
typedef struct napi_value__* napi_value;
typedef struct napi_callback_info__* napi_callback_info;
typedef napi_value (*napi_callback)(napi_env env, napi_callback_info info);

struct napi_value__ {
    enum class Kind { Undefined, Int32, Int64, String, Object, Function };
    Kind kind = Kind::Undefined;
    int32_t i32 = 0;
    int64_t i64 = 0;
    std::string str;
    std::unordered_map<std::string, napi_value__*> props;
    int scope_id = 0;              // id of the handle scope the value was created in (0 = none)
    bool escaped_invalid = false;  // that scope has been closed: a real runtime would hand out a dead handle
    napi_callback fn = nullptr;    // Kind::Function: the native callback behind a registered property (str = name)
};

struct napi_handle_scope__ {
    int id = 0;
};

struct napi_ref__ {
    napi_value__* target = nullptr;
};

struct napi_callback_info__ {
    std::vector<napi_value__*> args;
};

struct napi_env__ {
    std::vector<std::unique_ptr<napi_value__>> values;
    std::unordered_set<napi_ref__*> live_refs;
    std::unordered_set<napi_handle_scope__*> open_scopes;
    std::vector<napi_handle_scope__*> scope_stack;   // open scopes, outermost first
    int next_scope_id = 1;
};

typedef napi_env__* napi_env;
typedef napi_value__* napi_value;
typedef napi_handle_scope__* napi_handle_scope;
typedef napi_ref__* napi_ref;
typedef napi_callback_info__* napi_callback_info;

// Phase 2D: loadable-module registration (mirrors the SDK's napi_module / napi_module_register shape). The
// shim records the descriptor instead of handing it to a runtime, so host tests can inspect it.
typedef napi_value (*napi_addon_register_func)(napi_env env, napi_value exports);
struct napi_module {
    int nm_version;
    uint32_t nm_flags;
    const char* nm_filename;
    napi_addon_register_func nm_register_func;
    const char* nm_modname;
    const char* nm_priv;
    void* reserved[4];
};
#define NAPI_MODULE_VERSION 1
inline napi_module* mde_napi_test_registered_module = nullptr;
inline void napi_module_register(napi_module* mod) { mde_napi_test_registered_module = mod; }

static constexpr size_t NAPI_AUTO_LENGTH = static_cast<size_t>(-1);

inline napi_env mde_napi_test_create_env() {
    return new napi_env__{};
}

inline void mde_napi_test_destroy_env(napi_env env) {
    if (env == nullptr) return;
    for (auto* r : env->live_refs) delete r;
    for (auto* s : env->open_scopes) delete s;
    env->scope_stack.clear();
    delete env;
}

// Allocates a value in the innermost open handle scope (where a real runtime would place the handle).
inline napi_value mde_napi_test_new_value(napi_env env) {
    auto v = std::make_unique<napi_value__>();
    v->scope_id = env->scope_stack.empty() ? 0 : env->scope_stack.back()->id;
    napi_value raw = v.get();
    env->values.push_back(std::move(v));
    return raw;
}

inline int mde_napi_test_live_refs(napi_env env) {
    return env ? static_cast<int>(env->live_refs.size()) : 0;
}

inline int mde_napi_test_open_scopes(napi_env env) {
    return env ? static_cast<int>(env->open_scopes.size()) : 0;
}

inline napi_callback_info mde_napi_test_make_cb_info(napi_env, napi_value* argv, size_t argc) {
    auto* info = new napi_callback_info__{};
    if (argv != nullptr && argc > 0) {
        info->args.assign(argv, argv + argc);
    }
    return info;
}

inline void mde_napi_test_free_cb_info(napi_callback_info info) {
    delete info;
}

inline napi_status napi_open_handle_scope(napi_env env, napi_handle_scope* result) {
    if (!env || !result) return napi_invalid_arg;
    auto* s = new napi_handle_scope__{env->next_scope_id++};
    env->open_scopes.insert(s);
    env->scope_stack.push_back(s);
    *result = s;
    return napi_ok;
}

// Closes the scope (and anything opened after it); values created inside them are marked invalid.
inline napi_status napi_close_handle_scope(napi_env env, napi_handle_scope scope) {
    if (!env || !scope) return napi_invalid_arg;
    auto it = env->open_scopes.find(scope);
    if (it == env->open_scopes.end()) return napi_generic_failure;
    while (!env->scope_stack.empty()) {
        napi_handle_scope__* top = env->scope_stack.back();
        env->scope_stack.pop_back();
        for (const auto& v : env->values) {
            if (v->scope_id == top->id) v->escaped_invalid = true;
        }
        env->open_scopes.erase(top);
        delete top;
        if (top == scope) break;
    }
    return napi_ok;
}

inline napi_status napi_create_reference(napi_env env, napi_value value, uint32_t, napi_ref* result) {
    if (!env || !value || !result) return napi_invalid_arg;
    auto* r = new napi_ref__{value};
    env->live_refs.insert(r);
    *result = r;
    return napi_ok;
}

inline napi_status napi_delete_reference(napi_env env, napi_ref ref) {
    if (!env || !ref) return napi_invalid_arg;
    auto it = env->live_refs.find(ref);
    if (it == env->live_refs.end()) return napi_generic_failure;
    env->live_refs.erase(it);
    delete ref;
    return napi_ok;
}

inline napi_status napi_create_string_utf8(napi_env env, const char* str, size_t length, napi_value* result) {
    if (!env || !str || !result) return napi_invalid_arg;
    size_t actual_len = (length == NAPI_AUTO_LENGTH) ? std::strlen(str) : length;
    napi_value v = mde_napi_test_new_value(env);
    v->kind = napi_value__::Kind::String;
    v->str.assign(str, actual_len);
    *result = v;
    return napi_ok;
}

inline napi_status napi_get_value_string_utf8(
    napi_env env, napi_value value, char* buf, size_t bufsize, size_t* result) {
    if (!env || !value) return napi_invalid_arg;
    if (value->kind != napi_value__::Kind::String) return napi_string_expected;
    if (buf == nullptr) {
        if (result != nullptr) *result = value->str.size();
        return napi_ok;
    }
    if (bufsize == 0) {
        if (result != nullptr) *result = 0;
        return napi_ok;
    }
    size_t copy_len = std::min(value->str.size(), bufsize - 1);
    if (copy_len > 0) {
        std::memcpy(buf, value->str.data(), copy_len);
    }
    buf[copy_len] = '\0';
    if (result != nullptr) *result = copy_len;
    return napi_ok;
}

inline napi_status napi_create_int32(napi_env env, int32_t value, napi_value* result) {
    if (!env || !result) return napi_invalid_arg;
    napi_value v = mde_napi_test_new_value(env);
    v->kind = napi_value__::Kind::Int32;
    v->i32 = value;
    *result = v;
    return napi_ok;
}

inline napi_status napi_get_value_int32(napi_env env, napi_value value, int32_t* result) {
    if (!env || !value || !result || value->kind != napi_value__::Kind::Int32) return napi_invalid_arg;
    *result = value->i32;
    return napi_ok;
}

inline napi_status napi_create_int64(napi_env env, int64_t value, napi_value* result) {
    if (!env || !result) return napi_invalid_arg;
    napi_value v = mde_napi_test_new_value(env);
    v->kind = napi_value__::Kind::Int64;
    v->i64 = value;
    *result = v;
    return napi_ok;
}

inline napi_status napi_get_value_int64(napi_env env, napi_value value, int64_t* result) {
    if (!env || !value || !result || value->kind != napi_value__::Kind::Int64) return napi_invalid_arg;
    *result = value->i64;
    return napi_ok;
}

inline napi_status napi_create_object(napi_env env, napi_value* result) {
    if (!env || !result) return napi_invalid_arg;
    napi_value v = mde_napi_test_new_value(env);
    v->kind = napi_value__::Kind::Object;
    *result = v;
    return napi_ok;
}

inline napi_status napi_set_named_property(napi_env env, napi_value obj, const char* name, napi_value value) {
    if (!env || !obj || !name || !value || obj->kind != napi_value__::Kind::Object) return napi_invalid_arg;
    obj->props[std::string(name)] = value;
    return napi_ok;
}

inline napi_status napi_get_named_property(napi_env env, napi_value obj, const char* name, napi_value* result) {
    if (!env || !obj || !name || !result || obj->kind != napi_value__::Kind::Object) return napi_invalid_arg;
    auto it = obj->props.find(std::string(name));
    if (it == obj->props.end()) return napi_generic_failure;
    *result = it->second;
    return napi_ok;
}

typedef enum {
    napi_default = 0,
    napi_writable = 1 << 0,
    napi_enumerable = 1 << 1,
    napi_configurable = 1 << 2,
    napi_static = 1 << 10
} napi_property_attributes;

struct napi_property_descriptor {
    const char* utf8name;
    napi_value name;
    napi_callback method;
    napi_callback getter;
    napi_callback setter;
    napi_value value;
    napi_property_attributes attributes;
    void* data;
};

// Module registration: every descriptor with a `method` becomes a callable property (Kind::Function) that
// mde_napi_test_call_property invokes by name, exactly like a JS call site; `value` descriptors are copied as-is.
inline napi_status napi_define_properties(
    napi_env env, napi_value obj, size_t property_count, const napi_property_descriptor* properties) {
    if (!env || !obj || obj->kind != napi_value__::Kind::Object) return napi_invalid_arg;
    if (property_count > 0 && properties == nullptr) return napi_invalid_arg;
    for (size_t i = 0; i < property_count; ++i) {
        const napi_property_descriptor& d = properties[i];
        if (d.method == nullptr && d.value == nullptr) return napi_invalid_arg;
        std::string key;
        if (d.utf8name != nullptr) {
            key.assign(d.utf8name);
        } else if (d.name != nullptr && d.name->kind == napi_value__::Kind::String) {
            key = d.name->str;
        } else {
            return napi_invalid_arg;
        }
        if (d.method == nullptr) {
            obj->props[key] = d.value;
            continue;
        }
        napi_value fn = mde_napi_test_new_value(env);
        fn->kind = napi_value__::Kind::Function;
        fn->fn = d.method;
        fn->str = key;
        obj->props[key] = fn;
    }
    return napi_ok;
}

// True when `name` is registered on `obj` as a callable property (napi_define_properties with a method).
inline bool mde_napi_test_is_function_property(napi_env env, napi_value obj, const char* name) {
    napi_value fn = nullptr;
    return napi_get_named_property(env, obj, name, &fn) == napi_ok && fn != nullptr &&
           fn->kind == napi_value__::Kind::Function && fn->fn != nullptr;
}

// Calls a registered function property by JS name with explicit argv; the cb-info is released afterwards.
inline napi_value mde_napi_test_call_property(
    napi_env env, napi_value obj, const char* name, napi_value* argv, size_t argc) {
    if (!mde_napi_test_is_function_property(env, obj, name)) return nullptr;
    napi_value fn = nullptr;
    if (napi_get_named_property(env, obj, name, &fn) != napi_ok) return nullptr;
    napi_callback_info info = mde_napi_test_make_cb_info(env, argv, argc);
    napi_value r = fn->fn(env, info);
    mde_napi_test_free_cb_info(info);
    return r;
}

inline napi_status napi_get_cb_info(
    napi_env env,
    napi_callback_info cbinfo,
    size_t* argc,
    napi_value* argv,
    napi_value* this_arg,
    void** data) {
    if (!env || !cbinfo) return napi_invalid_arg;
    if (this_arg != nullptr) *this_arg = nullptr;
    if (data != nullptr) *data = nullptr;
    size_t available = cbinfo->args.size();
    if (argc != nullptr) {
        size_t to_copy = (argv != nullptr) ? std::min(*argc, available) : 0;
        for (size_t i = 0; i < to_copy; ++i) {
            argv[i] = cbinfo->args[i];
        }
        *argc = available;
    }
    return napi_ok;
}

#endif /* MDE_HOST_SYSROOT_NAPI_NATIVE_API_H */
