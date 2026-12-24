// Shared helpers for the Phase 2B QuickJS tests (core golden-vector replay + stateful fuzz). Header-only:
// a thread-safe deterministic mock host whose reverse asyncCall replies can be held and delivered later from
// any thread, a catalog builder with configurable ability md5 / semver (evict_module vs reload_context), and
// QuickJS port construction from a vector `config` object.
#ifndef MDE_PHASE2B_REPLAY_HPP
#define MDE_PHASE2B_REPLAY_HPP

#include "mde/mde_c_api.h"
#include "mini_json.hpp"
#include "phase2a_replay.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace mde_replay {

// Thread-safe deterministic mock host. Inline replies are delivered on the calling (Actor) thread; held
// calls (hold_async) are answered later from any thread through reply_later() / reply_all(). Counters and
// the last call record are guarded, so test threads may read them while the engine is busy.
class ThreadSafeHost {
public:
    struct Held {
        mde_host_reply_fn reply = nullptr;
        void* user = nullptr;
    };

    static constexpr const char* kDefaultSyncReply =
        "{\"status_code\":0,\"type\":\"ok\",\"error_code\":0,\"message\":\"\",\"data\":{\"sync\":true}}";
    static constexpr const char* kDefaultAsyncReply =
        "{\"status_code\":99,\"type\":\"ok\",\"error_code\":0,\"message\":\"\",\"data\":{\"async\":true}}";

    void set_sync_reply(const std::string& envelope) {
        std::lock_guard<std::mutex> lock(mu_);
        sync_reply_ = envelope;
    }
    void set_async_replies(std::vector<std::string> envelopes) {
        std::lock_guard<std::mutex> lock(mu_);
        async_replies_ = std::move(envelopes);
    }
    void set_hold_async(bool hold) {
        std::lock_guard<std::mutex> lock(mu_);
        hold_async_ = hold;
    }
    void set_async_return_status(mde_status_t status) {
        std::lock_guard<std::mutex> lock(mu_);
        async_return_status_ = status;
    }

    mde_host_capability_port_t port() const {
        mde_host_capability_port_t p{};
        p.ctx = const_cast<ThreadSafeHost*>(this);
        p.invoke_sync = &ThreadSafeHost::mock_invoke_sync;
        p.invoke_async = &ThreadSafeHost::mock_invoke_async;
        return p;
    }

    // Blocks until at least `count` held calls are pending; false on timeout.
    bool wait_pending(size_t count, int timeout_ms) {
        std::unique_lock<std::mutex> lock(mu_);
        return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                            [&] { return pending_.size() >= count; });
    }
    size_t pending_count() const {
        std::lock_guard<std::mutex> lock(mu_);
        return pending_.size();
    }
    // Replies to the most recent held call (index == SIZE_MAX) or a specific one; each held call is consumed once.
    bool reply_later(const std::string& envelope, size_t index = static_cast<size_t>(-1)) {
        Held held;
        {
            std::lock_guard<std::mutex> lock(mu_);
            const size_t at = index == static_cast<size_t>(-1) ? pending_.size() - 1 : index;
            if (pending_.empty() || at >= pending_.size()) {
                return false;
            }
            held = pending_[at];
            pending_.erase(pending_.begin() + static_cast<std::ptrdiff_t>(at));
            cv_.notify_all();
        }
        held.reply(envelope.data(), envelope.size(), held.user);
        return true;
    }
    // Replies to a held call (most recent by default) while keeping it held, so the same reverse asyncCall can
    // receive several intermediate envelopes before its terminal one. Returns false when nothing is held.
    bool reply_intermediate(const std::string& envelope, size_t index = static_cast<size_t>(-1)) {
        Held held;
        {
            std::lock_guard<std::mutex> lock(mu_);
            const size_t at = index == static_cast<size_t>(-1) ? pending_.size() - 1 : index;
            if (pending_.empty() || at >= pending_.size()) {
                return false;
            }
            held = pending_[at];
        }
        held.reply(envelope.data(), envelope.size(), held.user);
        return true;
    }
    // Replies to every held call (oldest first) and forgets them; returns how many were answered.
    size_t reply_all(const std::string& envelope) {
        std::vector<Held> all;
        {
            std::lock_guard<std::mutex> lock(mu_);
            all.swap(pending_);
            cv_.notify_all();
        }
        for (const Held& held : all) {
            held.reply(envelope.data(), envelope.size(), held.user);
        }
        return all.size();
    }

    int sync_calls() const { return sync_calls_.load(); }
    int async_calls() const { return async_calls_.load(); }
    std::string last_ability() const {
        std::lock_guard<std::mutex> lock(mu_);
        return last_ability_;
    }
    std::string last_api() const {
        std::lock_guard<std::mutex> lock(mu_);
        return last_api_;
    }
    std::string last_params() const {
        std::lock_guard<std::mutex> lock(mu_);
        return last_params_;
    }

    // Applies a vector `mock_host` object: sync_reply (object) / async_replies (array of objects) / hold_async.
    void apply_vector(const mini_json::Value& mock) {
        if (const mini_json::Value* sync = mock.find("sync_reply")) {
            set_sync_reply(mini_json::dump(*sync));
        }
        if (const mini_json::Value* async = mock.find("async_replies")) {
            std::vector<std::string> envelopes;
            for (const mini_json::Value& reply : async->as_array()) {
                envelopes.push_back(mini_json::dump(reply));
            }
            set_async_replies(std::move(envelopes));
        }
        set_hold_async(bool_or_false(mock.find("hold_async")));
    }

private:
    static mde_status_t mock_invoke_sync(void* ctx, const char* ability, const char* api, const char* params,
                                         size_t params_len, mde_buffer_t* out_data) {
        ThreadSafeHost& self = *static_cast<ThreadSafeHost*>(ctx);
        std::string reply;
        {
            std::lock_guard<std::mutex> lock(self.mu_);
            reply = self.sync_reply_;
            self.note(ability, api, params, params_len);
        }
        self.sync_calls_.fetch_add(1);
        if (!reply.empty()) {
            return mde_buffer_copy_bytes(reply.data(), reply.size(), out_data);
        }
        return mde_buffer_copy_bytes(kDefaultSyncReply, std::strlen(kDefaultSyncReply), out_data);
    }
    static mde_status_t mock_invoke_async(void* ctx, const char* ability, const char* api, const char* params,
                                          size_t params_len, mde_host_reply_fn on_reply, void* user) {
        ThreadSafeHost& self = *static_cast<ThreadSafeHost*>(ctx);
        std::vector<std::string> replies;
        bool hold = false;
        mde_status_t status = MDE_OK;
        {
            std::lock_guard<std::mutex> lock(self.mu_);
            self.note(ability, api, params, params_len);
            hold = self.hold_async_;
            status = self.async_return_status_;
            if (hold) {
                self.pending_.push_back(Held{on_reply, user});
                self.cv_.notify_all();
            } else {
                replies = self.async_replies_;
                if (replies.empty()) {
                    replies.push_back(kDefaultAsyncReply);
                }
            }
        }
        self.async_calls_.fetch_add(1);
        if (status != MDE_OK) {
            return status;
        }
        for (const std::string& reply : replies) {
            on_reply(reply.data(), reply.size(), user);
        }
        return MDE_OK;
    }
    void note(const char* ability, const char* api, const char* params, size_t params_len) {
        last_ability_ = ability != nullptr ? ability : "";
        last_api_ = api != nullptr ? api : "";
        last_params_.assign(params != nullptr ? params : "", params_len);
    }

    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::string sync_reply_;
    std::vector<std::string> async_replies_;
    bool hold_async_ = false;
    mde_status_t async_return_status_ = MDE_OK;
    std::vector<Held> pending_;
    std::atomic<int> sync_calls_{0};
    std::atomic<int> async_calls_{0};
    std::string last_ability_;
    std::string last_api_;
    std::string last_params_;
};

// Catalog with a base and one ability whose md5 / semver are parameters (same shape as make_catalog): a
// changed ability md5 or semver with the base unchanged must evict the module and run GC without cancelling
// in-flight calls, while a changed base reloads the whole context.
inline std::string make_catalog_ex(const std::string& base_version, const std::string& base_md5,
                                   const std::string& ability, const std::string& script, const std::string& apis,
                                   const std::string& ability_md5, const std::string& ability_semver) {
    using Value = mini_json::Value;
    mini_json::Value doc = Value::make_object();
    doc.set("schema_version", Value(int64_t(2)));
    mini_json::Value scope = Value::make_object();
    scope.set("env", Value(std::string("prod")));
    scope.set("app_id", Value(std::string("app.mde")));
    scope.set("platform", Value(std::string("ios")));
    doc.set("scope", scope);
    doc.set("bundle_version", Value(std::string("1")));
    mini_json::Value resources = Value::make_array();
    auto resource = [&](const std::string& key, const std::string& version, const std::string& md5,
                        const std::string& body, Value meta) {
        mini_json::Value entry = Value::make_object();
        entry.set("entry_key", Value("p1:" + key + ":js:" + key + ":" + version + ":ios"));
        entry.set("version", Value(version));
        mini_json::Value artifact = Value::make_object();
        artifact.set("url", Value("https://cdn.mde/" + key + ".js"));
        artifact.set("md5", Value(md5));
        artifact.set("size", Value(int64_t(10)));
        artifact.set("script", Value(body));
        entry.set("artifact", artifact);
        entry.set("meta", meta);
        mini_json::Value res = Value::make_object();
        res.set("delivery_key", Value(key));
        res.set("file_type", Value(std::string("js")));
        res.set("resource_id", Value(key));
        res.set("priority", Value(int64_t(1)));
        mini_json::Value entries = Value::make_array();
        entries.as_array().push_back(entry);
        res.set("entries", entries);
        resources.as_array().push_back(res);
    };
    mini_json::Value base_meta = Value::make_object();
    base_meta.set("role", Value(std::string("base")));
    base_meta.set("semver", Value(base_version));
    /* JS base (evaluated by the QuickJS runtime): defines the module table the ability scripts register into */
    resource("base", base_version, base_md5,
             "globalThis.__mdeModules = globalThis.__mdeModules || Object.create(null);\n", base_meta);
    if (!ability.empty()) {
        mini_json::Value meta = Value::make_object();
        meta.set("role", Value(std::string("ability")));
        meta.set("ability_name", Value(ability));
        meta.set("semver", Value(ability_semver));
        meta.set("min_base_version", Value(std::string("1.0.0")));
        mini_json::Value api_list = Value::make_array();
        std::string api;
        for (char c : apis + ",") {
            if (c == ',') {
                if (!api.empty()) {
                    api_list.as_array().push_back(Value(api));
                }
                api.clear();
            } else {
                api.push_back(c);
            }
        }
        meta.set("apis", api_list);
        resource(ability, ability_semver, ability_md5, script, meta);
    }
    mini_json::Value page = Value::make_object();
    page.set("page_id", Value(std::string("p1")));
    page.set("biz_id", Value(std::string("b1")));
    page.set("resources", resources);
    mini_json::Value pages = Value::make_array();
    pages.as_array().push_back(page);
    doc.set("pages", pages);
    return mini_json::dump(doc);
}

// Builds the built-in QuickJS port from a vector `config` object (memory_limit_bytes / max_stack_size_bytes /
// gc_threshold_bytes / max_microtasks; 0 selects the runtime default). False when the port cannot be built.
inline bool make_quickjs_port(const mini_json::Value& config, mde_js_runtime_port_t* out_port) {
    mde_quickjs_options_t opts{};
    opts.memory_limit_bytes = static_cast<size_t>(int_or_zero(config.find("memory_limit_bytes")));
    opts.max_stack_size_bytes = static_cast<size_t>(int_or_zero(config.find("max_stack_size_bytes")));
    opts.gc_threshold_bytes = static_cast<size_t>(int_or_zero(config.find("gc_threshold_bytes")));
    opts.max_microtasks = static_cast<uint32_t>(int_or_zero(config.find("max_microtasks")));
    return mde_make_quickjs_runtime_port(&opts, out_port) == MDE_OK;
}

}  // namespace mde_replay

#endif  // MDE_PHASE2B_REPLAY_HPP
