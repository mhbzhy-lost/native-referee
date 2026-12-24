#ifndef MDE_INTERNAL_HPP
#define MDE_INTERNAL_HPP

// Internal C++20 surface shared by core/src/*.cpp and tests/core/*_test.cpp. Never included from
// include/mde/ (public C99 ABI) or adapters/.
#include "mde/mde_c_api.h"
#include "mini_json.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <thread>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#ifdef MDE_TEST_ALLOC_COUNTERS
extern "C" size_t mde_test_live_buffers(void);
#endif
extern "C" size_t mde_test_live_engines(void);

namespace mde {

// Allocates a NUL-terminated mde_buffer_t copy of `text` (registered with the test alloc counters).
mde_status_t write_buffer(const std::string& text, mde_buffer_t* out);
void note_engine_alloc();
void note_engine_free();

// ---------------------------------------------------------------------------------------------
// Ability script envelope (js_bundle_envelope.cpp): every "ability:*" script is evaluated inside a lexical
// function wrapper by whichever runtime port the engine bound, so colliding top-level declarations of two
// abilities never leak into each other or into the global object. Base scripts are handed over verbatim.
// ---------------------------------------------------------------------------------------------
constexpr const char* kAbilityModulePrefix = "ability:";

bool is_ability_module_key(const char* module_key);
std::string wrap_ability_script(const std::string& script);
// Phase 2C-1 opt-in CDN-bundle envelope for "ability:<name>" scripts (compat_bundle_shim == true).
std::string wrap_ability_script_compat(const std::string& ability_name, const std::string& script);
// Reverses wrap_ability_script: true (and the inner span) when [script, script + len) carries the wrapper;
// false (and the input span, unchanged) otherwise, so non-wrapped scripts pass through untouched.
bool unwrap_ability_script(const char* script, size_t len, const char** out_inner, size_t* out_len);

// ---------------------------------------------------------------------------------------------
// Catalog domain model (mde_catalog.cpp)
// ---------------------------------------------------------------------------------------------
struct CatalogEntry {
    std::string entry_key;
    std::string page_id;
    std::string delivery_key;
    std::string resource_id;
    std::string file_type;
    std::string role;              // "base" | "ability"
    std::string version;           // raw "version" field
    std::string semver;            // parsed semver used for ordering (falls back to version)
    std::string ability_name;
    std::string min_base_version;  // "" when absent / null (no constraint)
    std::vector<std::string> apis;
    std::string url;
    std::string md5;
    int64_t size = 0;
    int64_t priority = 0;
    std::string script;            // inline script (may be empty; load via catalog port otherwise)
    std::string local_path;        // Phase 2C-1: optional on-disk copy tried before any remote download
    bool need_download = false;    // Phase 2C-1: fall back to the remote url when local_path fails
    bool explicit_delivery_mode = false;   // Phase 2C-1: always verify md5, regardless of the engine option
};

struct TargetContext {
    std::string env;
    std::string app_id;
    std::string platform;
    std::string app_version;
    std::string os_version;
};

struct CatalogSnapshot {
    bool accepted = false;
    std::string bundle_version;
    bool has_base = false;
    CatalogEntry base;
    std::vector<CatalogEntry> abilities;  // sorted by ability_name

    const CatalogEntry* find_ability(const std::string& name) const;
    // Declared surface only: false when the ability is unknown or its api list degraded to empty.
    bool is_callable(const std::string& ability, const std::string& api) const;
};

struct CatalogParseResult {
    bool accepted = false;          // document-level verdict; false => snapshot is empty
    bool scope_mismatch = false;    // rejected because scope.env / app_id / platform disagree
    CatalogSnapshot snapshot;
    int skipped_entries = 0;
    std::string error;              // diagnostic for rejected documents
};

// ----------------------------------------------------------------------------------------------
// Catalog protocol (catalog_parser.cpp), Spec §4.1
// ---------------------------------------------------------------------------------------------
// Exact digit-string semver comparison: negative / zero / positive. `*out_valid` (when non-null) is
// false when either side is not a parseable version; the return value is then 0.
int compare_versions(const std::string& a, const std::string& b, bool* out_valid);
// Strict 32-char lowercase hex [0-9a-f].
bool is_valid_md5_lower32(const std::string& s);

enum class TriBool { False, True, Unknown };
// Three-valued, fail-closed targeting evaluation over {env, app_id, platform, app_version, os_version}.
TriBool eval_target_expr(const mini_json::Value& expr, const TargetContext& ctx);
// Whole-document verdict + deterministic winner selection; entry-level problems only bump skipped_entries.
CatalogParseResult parse_catalog_json(const char* json, size_t len, const TargetContext& ctx);

// ---------------------------------------------------------------------------------------------
// Built-in deterministic test runtime (test_js_vm.cpp), Spec §4.5
// ---------------------------------------------------------------------------------------------
// Returns a mde_js_runtime_port_t whose ctx is a heap-allocated VM state owned by the caller (the
// engine takes ownership when passed through mde_engine_config_t::js_runtime; destroy(ctx) frees it).
mde_js_runtime_port_t make_default_test_vm_port();
// Deterministic reentrancy hook: the "reenter_hook" handler mode invokes fn(user_data) from inside
// invoke_ability (i.e. on whichever thread runs the VM, normally the engine Actor thread).
void test_vm_set_reenter_callback(mde_js_runtime_port_t* port, void (*fn)(void*), void* user_data);

// ---------------------------------------------------------------------------------------------
// Concurrency primitives
// ---------------------------------------------------------------------------------------------
// Single writer / many readers cell: readers copy the shared_ptr under the leaf mutex, so the old
// generation stays alive for whoever still holds it.
template <typename T>
class SnapshotCell {
public:
    void store(std::shared_ptr<const T> value) {
        std::lock_guard<std::mutex> lock(mu_);
        value_ = std::move(value);
    }
    std::shared_ptr<const T> load() const {
        std::lock_guard<std::mutex> lock(mu_);
        return value_;
    }

private:
    mutable std::mutex mu_;
    std::shared_ptr<const T> value_;
};

// Monotonic ticket ids -> weak_ptr. The registry never keeps a ticket alive: a late external callback
// that locks an abandoned / expired id simply gets nullptr and returns.
template <typename T>
class TicketRegistry {
public:
    uint64_t add(const std::shared_ptr<T>& ticket) {
        std::lock_guard<std::mutex> lock(mu_);
        const uint64_t id = ++next_id_;
        entries_.emplace(id, ticket);
        return id;
    }
    std::shared_ptr<T> lock(uint64_t id) {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = entries_.find(id);
        if (it == entries_.end()) {
            return nullptr;
        }
        std::shared_ptr<T> live = it->second.lock();
        if (live == nullptr) {
            entries_.erase(it);
        }
        return live;
    }
    void remove(uint64_t id) {
        std::lock_guard<std::mutex> lock(mu_);
        entries_.erase(id);
    }
    size_t size() {
        std::lock_guard<std::mutex> lock(mu_);
        size_t live = 0;
        for (auto it = entries_.begin(); it != entries_.end();) {
            if (it->second.expired()) {
                it = entries_.erase(it);
            } else {
                ++live;
                ++it;
            }
        }
        return live;
    }

private:
    std::mutex mu_;
    uint64_t next_id_ = 0;
    std::map<uint64_t, std::weak_ptr<T>> entries_;
};

// Exception firewall for the C99 ABI (Spec §2.2.2): no C++ exception may cross a `extern "C"` entry, so each
// trampoline runs its body through guard_c and answers `fallback` when anything escapes. `noexcept` on the
// wrapper keeps a throwing `fallback` copy a hard terminate instead of a silent unwind through C frames.
template <typename R, typename Fn, typename F>
R guard_c(Fn&& fn, F fallback) noexcept {
    try {
        return std::forward<Fn>(fn)();
    } catch (...) {
        return fallback;
    }
}

// Pure RFC 1321 MD5, lowercase 32-hex (md5.cpp).
std::string md5_hex(const char* data, size_t len);
inline std::string md5_hex(const std::string& text) { return md5_hex(text.data(), text.size()); }

// ---------------------------------------------------------------------------------------------
// Phase 2C-1: non-head-of-line-blocking lazy artifact loader (artifact_loader.cpp).

struct ArtifactRequest {
    uint64_t epoch = 0;        // catalog epoch the Actor applied when it submitted the job
    uint64_t generation = 0;   // Actor context generation
    std::string module_key;    // "base" or the ability name
    std::string url;
    std::string md5;
    std::string local_path;
    bool need_download = false;
    bool verify_md5 = false;   // engine option OR the entry's explicit_delivery_mode
    std::string key() const;   // "epoch:generation:module_key"
};

struct ArtifactResult {
    uint64_t seq = 0;
    ArtifactRequest request;
    mde_status_t status = MDE_ERR_INTERNAL;
    std::string script;        // verified bytes on MDE_OK, empty otherwise
    std::string reason;        // fallback reason on failure
    int attempts = 0;
    bool timed_out = false;    // settled by the watchdog: a late real completion is dropped
    double load_ms = 0;
};

class ArtifactLoader {
public:
    using Deliver = std::function<void(const std::shared_ptr<ArtifactResult>&)>;
    // `engine` is borrowed, never retained: it stays valid until stop_and_join() has returned. `deliver` is
    // invoked from a worker / the watchdog without any loader lock held and must never block.
    ArtifactLoader(mde_engine* engine, uint32_t workers, uint32_t timeout_ms, uint32_t retries, Deliver deliver);
    ~ArtifactLoader();
    ArtifactLoader(const ArtifactLoader&) = delete;
    ArtifactLoader& operator=(const ArtifactLoader&) = delete;
    // Single-flight: an identical in-flight request returns its existing seq.
    uint64_t submit(const ArtifactRequest& request);
    // Idempotent; joins the worker pool and the watchdog. Callable from any thread, including the Actor.
    void stop_and_join();
    // Marks the loader stopped and wakes waiters without joining (used when destroy runs on a loader thread).
    void mark_stopped();
    // True when called from one of this loader's own worker or watchdog threads.
    bool on_worker_thread() const;
    size_t in_flight() const;
    size_t workers() const { return workers_.size(); }

private:
    struct Job;
    void worker_loop();
    void watchdog_loop();
    mde_status_t fetch_once(const ArtifactRequest& request, std::string* script, std::string* reason);
    bool take_job(uint64_t seq, Job* out);          // false when the watchdog already settled that seq

    mde_engine* engine_;
    uint32_t timeout_ms_;
    uint32_t retries_;
    Deliver deliver_;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::condition_variable watchdog_cv_;
    std::deque<uint64_t> queue_;
    std::map<std::string, uint64_t> active_keys_;   // request.key() -> seq
    std::map<uint64_t, Job> jobs_;
    bool stopped_ = false;
    uint64_t next_seq_ = 1;
    std::vector<std::thread> workers_;
    std::thread watchdog_;
    std::vector<std::thread::id> worker_ids_;   // guarded by mu_: live worker/watchdog ids for self-destroy detection
    std::mutex join_mu_;          // serializes stop_and_join() from both destroy paths
};

template <typename Fn>
void guard_c_void(Fn&& fn) noexcept {
    try {
        fn();
    } catch (...) {
    }
}

}  // namespace mde

// Spelling for the trampolines: the function body becomes the lambda, early `return`s included.
//   mde_status_t mde_x(...) {
//       MDE_GUARD_BEGIN(mde_status_t)
//       ...
//       MDE_GUARD_END(MDE_ERR_INTERNAL)
//   }
#define MDE_GUARD_BEGIN(R) return ::mde::guard_c<R>([&]() -> R {
#define MDE_GUARD_END(fallback) }, fallback);
#define MDE_GUARD_VOID_BEGIN return ::mde::guard_c_void([&] {
#define MDE_GUARD_VOID_END });

#endif  // MDE_INTERNAL_HPP
