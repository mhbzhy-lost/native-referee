// Internal shared declarations for the split built-in QuickJS runtime translation units:
//   - quickjs_runtime.cpp        (limits, helpers, JSON, events, microtask drain, __mdeRegister)
//   - quickjs_runtime_bridge.cpp (reverse host bridge __mdeHost, pending replies, interrupt poll)
//   - quickjs_runtime_port.cpp   (bootstrap/teardown, mde_js_runtime_port_t entries, extern "C" factory)
#ifndef MDE_QUICKJS_RUNTIME_INTERNAL_HPP
#define MDE_QUICKJS_RUNTIME_INTERNAL_HPP

#include "mde_internal.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#if defined(MDE_WITH_BUILTIN_QUICKJS) && MDE_WITH_BUILTIN_QUICKJS

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-parameter"
#include "quickjs.h"
#pragma clang diagnostic pop

namespace mde::qjs {

constexpr size_t kDefaultMemoryLimitBytes = 32u << 20;    // 32 MiB
constexpr size_t kDefaultMaxStackSizeBytes = 512u << 10;  // 512 KiB
constexpr size_t kDefaultGCThresholdBytes = 4u << 20;     // 4 MiB
constexpr uint32_t kDefaultMaxMicrotasks = 4096;

struct Limits {
    size_t memory_limit_bytes = kDefaultMemoryLimitBytes;
    size_t max_stack_size_bytes = kDefaultMaxStackSizeBytes;
    size_t gc_threshold_bytes = kDefaultGCThresholdBytes;
    uint32_t max_microtasks = kDefaultMaxMicrotasks;
};

struct Shell;

struct Call {
    int refs = 1;
    std::string call_id;
    mde_call_emit_fn emit = nullptr;
    void* emit_user_data = nullptr;
    bool terminal = false;  // RESULT / ERROR sent: every later settlement attempt is a no-op
    bool deferred = false;  // events.defer(): the handler's returned value is ignored
    uint32_t jobs_run = 0;  // microtasks executed on behalf of this call (bounded by max_microtasks)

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
    Shell* shell;
    JSValue on_reply;
    Call* call;                            // retained; null when issued outside any call
    bool in_callback = false;              // the continuation is on the stack (Actor thread only)
    bool claimed_during_callback = false;  // its own call settled meanwhile: release the record once it returns
};

enum class DeferredKind { kFulfilled, kRejected, kNamed };

struct DeferredSettlement {
    Call* call = nullptr;       // retained until replayed
    DeferredKind kind = DeferredKind::kFulfilled;
    std::string name;           // kNamed: the explicit event name
    std::vector<JSValue> args;  // owned reaction arguments
};

struct Shell {
    JSRuntime* rt = nullptr;
    JSContext* ctx = nullptr;
    Limits limits;
    bool alive = false;
    int entry_depth = 0;           // > 0 while a port entry is on the stack (inline host replies must not re-anchor)
    Call* current_call = nullptr;  // borrowed: the call whose handler / continuation is on the stack
    Call* drain_call = nullptr;    // retained: the call the engine's next drain_microtasks is attributed to
    mde_reverse_sync_fn sync_fn = nullptr;
    mde_reverse_async_fn async_fn = nullptr;
    void* bridge_user_data = nullptr;
    std::vector<std::shared_ptr<PendingReply>> pending_replies;
    JSClassID events_class_id = 0;
    std::atomic<uint64_t> deadline_ns{0};  // steady-clock deadline (0: none) polled by the interrupt handler
    bool interrupted = false;              // the interrupt poll aborted an entry (Actor thread only)
    bool discarding_jobs = false;          // the queue is being dropped: reactions defer their settlements
    std::vector<DeferredSettlement> deferred_settlements;  // collected while discarding, replayed afterwards
};

inline Shell& shell_of(void* ctx) { return *static_cast<Shell*>(ctx); }
inline Shell& shell_of(JSContext* ctx) { return *static_cast<Shell*>(JS_GetContextOpaque(ctx)); }

// ---- Implemented in quickjs_runtime.cpp ----
extern JSClassID g_events_class_id;
extern std::once_flag g_events_class_once;

bool resolve_limits(const mde_quickjs_options_t* opts, Limits& out);
void drop_exception(JSContext* ctx);
std::string to_std_string(JSContext* ctx, JSValueConst str);
std::optional<size_t> thread_stack_headroom();
size_t clamp_js_stack(size_t configured, const std::optional<size_t>& headroom);
void anchor_stack(Shell& sh);
void enter(Shell& sh);

struct EntryGuard {
    Shell& sh;
    explicit EntryGuard(Shell& s) : sh(s) { enter(sh); }
    ~EntryGuard() { --sh.entry_depth; }
};

std::string safe_json(JSContext* ctx, JSValueConst value);
mini_json::Value parse_json_or_null(const std::string& text);
mini_json::Value make_error(mde_status_t code, const std::string& message, mini_json::Value detail);
std::string capture_exception(JSContext* ctx);
void settle_error_detail(Call& call, const std::string& detail_json);
void events_finalizer(JSRuntime* rt, JSValue val);
std::string interrupted_detail(JSContext* ctx);
bool attach_reactions(JSContext* ctx, JSValueConst events, JSValueConst then, JSValueConst thenable);
bool define_property(JSContext* ctx, JSValueConst obj, const char* key, JSValue value);
JSValue make_events(JSContext* ctx, Shell& sh, Call* call, const char* const* explicit_events,
                    size_t explicit_event_count);
void discard_pending_jobs(Shell& sh);
void run_pending_jobs(Shell& sh, Call* call);
void set_drain_call(Shell& sh, Call* call);
JSValue mde_register(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);

// ---- Implemented in quickjs_runtime_bridge.cpp ----
void release_pending_replies(Shell& sh);
uint64_t steady_now_ns();
int on_poll_interrupt(JSRuntime* rt, void* opaque);
bool install_host(Shell& sh);

}  // namespace mde::qjs

#endif  // MDE_WITH_BUILTIN_QUICKJS

#endif  // MDE_QUICKJS_RUNTIME_INTERNAL_HPP
