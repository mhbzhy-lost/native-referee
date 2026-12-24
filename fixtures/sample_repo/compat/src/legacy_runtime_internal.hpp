// Internal shared declarations for the split Legacy runtime port translation units:
//   - legacy_runtime_bridge.cpp (legacy shim, stack/JSON/events helpers, reverse host bridge)
//   - legacy_runtime_port.cpp   (job drain, context lifecycle, mde_js_runtime_port_t entries, factory)
#ifndef MDE_LEGACY_RUNTIME_INTERNAL_HPP
#define MDE_LEGACY_RUNTIME_INTERNAL_HPP

#include "legacy_runtime_port.hpp"

#include "../private/legacy_include_header.h"

#include <mini_json.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace compat::legacy {

constexpr const char* kInterruptedDetail = R"({"name":"InternalError","message":"interrupted","stack":null})";

struct Shell;

struct Call {
    int refs = 1;
    std::string call_id;
    mde_call_emit_fn emit = nullptr;
    void* emit_user_data = nullptr;
    bool terminal = false;
    bool deferred = false;
    uint32_t jobs_run = 0;

    void retain() { ++refs; }
    void release() {
        if (--refs == 0) {
            delete this;
        }
    }
    void emit_named(const std::string& name, const std::string& payload) const {
        if (emit != nullptr) {
            emit(call_id.c_str(), MDE_EVENT_NAMED, name.c_str(), payload.data(), payload.size(), MDE_OK,
                 emit_user_data);
        }
    }
    void settle(mde_event_kind_t kind, const std::string& payload, mde_status_t status) {
        if (terminal) {
            return;
        }
        terminal = true;
        if (emit != nullptr) {
            emit(call_id.c_str(), kind, "", payload.data(), payload.size(), status, emit_user_data);
        }
    }
};

struct PendingReply {
    Shell* shell = nullptr;
    JSValue on_reply = JS_UNDEFINED;
    Call* call = nullptr;
    bool in_callback = false;
    bool claimed_during_callback = false;
};

struct Shell {
    JSRuntime* rt = nullptr;
    JSContext* ctx = nullptr;
    LegacyRuntimeOptions opts;
    bool alive = false;
    int entry_depth = 0;
    Call* current_call = nullptr;
    Call* drain_call = nullptr;
    mde_reverse_sync_fn sync_fn = nullptr;
    mde_reverse_async_fn async_fn = nullptr;
    void* bridge_user_data = nullptr;
    std::vector<std::shared_ptr<PendingReply>> pending_replies;
    std::unordered_map<std::string, Call*> active_legacy_calls;
    JSClassID events_class_id = 0;
    std::atomic<uint64_t> deadline_ns{0};
    bool interrupted = false;
};

inline Shell& shell_of(void* ctx) { return *static_cast<Shell*>(ctx); }
inline Shell& shell_of(JSContext* ctx) { return *static_cast<Shell*>(JS_GetContextOpaque(ctx)); }

// ---- Implemented in legacy_runtime_bridge.cpp ----
extern JSClassID g_events_class_id;
extern std::once_flag g_events_class_once;

void drop_exception(JSContext* ctx);
std::string to_std_string(JSContext* ctx, JSValueConst str);
void anchor_stack(Shell& sh);

struct EntryGuard {
    Shell& sh;
    explicit EntryGuard(Shell& s) : sh(s) {
        if (sh.entry_depth == 0) {
            sh.interrupted = false;
        }
        anchor_stack(sh);
        ++sh.entry_depth;
    }
    ~EntryGuard() { --sh.entry_depth; }
};

uint64_t steady_now_ns();
int interrupt_handler(JSRuntime* rt, void* opaque);
std::string safe_json(JSContext* ctx, JSValueConst value);
mini_json::Value make_error(mde_status_t code, const std::string& message, mini_json::Value detail);
std::string capture_exception(JSContext* ctx);
void settle_error_detail(Call& call, const std::string& detail_json);
void events_finalizer(JSRuntime* rt, JSValue val);
JSValue promise_fulfilled(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv, int magic,
                          JSValue* func_data);
JSValue promise_rejected(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv, int magic,
                         JSValue* func_data);
bool define_prop(JSContext* ctx, JSValueConst obj, const char* key, JSValue val);
JSValue make_events(JSContext* ctx, Shell& sh, Call* call, const char* const* explicit_events,
                    size_t explicit_event_count);
void clear_pending_replies(Shell& sh);
void install_globals(Shell& sh);

}  // namespace compat::legacy

#endif  // MDE_LEGACY_RUNTIME_INTERNAL_HPP
