// Shared golden-vector replay helpers for the Phase 2A engine tests (core + three adapter tests).
// Header-only: loads a vector file, compares JSON structurally, builds engine configs / requests and
// provides the deterministic inline mock host port (sync_reply / async_replies).
#ifndef MDE_PHASE2A_REPLAY_HPP
#define MDE_PHASE2A_REPLAY_HPP

#include "mde/mde_c_api.h"
#include "mini_json.hpp"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

namespace mde_replay {

inline std::string read_file_all(const std::string& path) {
    std::ifstream ifs(path, std::ios::binary);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

inline bool parse_json(const std::string& text, mini_json::Value& out) {
    std::string err;
    return mini_json::parse(text, out, err);
}

// Convenience overload for inline literals; returns null when the text is not valid JSON.
inline mini_json::Value parse_json(const std::string& text) {
    mini_json::Value out;
    std::string err;
    return mini_json::parse(text, out, err) ? out : mini_json::Value(nullptr);
}

inline std::string str_or_empty(const mini_json::Value* v) {
    return (v != nullptr && v->is_string()) ? v->as_string() : std::string();
}

inline int64_t int_or_zero(const mini_json::Value* v) {
    return (v != nullptr && v->is_int()) ? v->as_int() : 0;
}

inline bool bool_or_false(const mini_json::Value* v) {
    return (v != nullptr && v->is_bool()) ? v->as_bool() : false;
}

// Structural equality: object key order is irrelevant, array order matters, int/double must match by type.
inline bool json_equal(const mini_json::Value& a, const mini_json::Value& b) {
    if (a.type() != b.type()) {
        return false;
    }
    if (a.is_object()) {
        std::map<std::string, const mini_json::Value*> lhs;
        for (const auto& kv : a.as_object()) {
            lhs.emplace(kv.first, &kv.second);
        }
        for (const auto& kv : b.as_object()) {
            auto it = lhs.find(kv.first);
            if (it == lhs.end() || !json_equal(*it->second, kv.second)) {
                return false;
            }
        }
        return lhs.size() == b.as_object().size();
    }
    if (a.is_array()) {
        const auto& la = a.as_array();
        const auto& lb = b.as_array();
        if (la.size() != lb.size()) {
            return false;
        }
        for (size_t i = 0; i < la.size(); ++i) {
            if (!json_equal(la[i], lb[i])) {
                return false;
            }
        }
        return true;
    }
    if (a.is_string()) {
        return a.as_string() == b.as_string();
    }
    if (a.is_int()) {
        return a.as_int() == b.as_int();
    }
    if (a.is_double()) {
        return a.as_double() == b.as_double();
    }
    if (a.is_bool()) {
        return a.as_bool() == b.as_bool();
    }
    return true; /* both null */
}

struct EngineConfig {
    std::string env;
    std::string app_id;
    std::string platform;
    std::string app_version;
    std::string os_version;
    uint32_t timeout_ms = 0;

    static EngineConfig from(const mini_json::Value& cfg) {
        EngineConfig out;
        out.env = str_or_empty(cfg.find("env"));
        out.app_id = str_or_empty(cfg.find("app_id"));
        out.platform = str_or_empty(cfg.find("platform"));
        out.app_version = str_or_empty(cfg.find("app_version"));
        out.os_version = str_or_empty(cfg.find("os_version"));
        out.timeout_ms = static_cast<uint32_t>(int_or_zero(cfg.find("default_timeout_ms")));
        return out;
    }

    mde_engine_config_t apply(const mde_js_runtime_port_t* js, const mde_host_capability_port_t* host) const {
        mde_engine_config_t raw{};
        raw.env = env.c_str();
        raw.app_id = app_id.c_str();
        raw.platform = platform.c_str();
        raw.app_version = app_version.c_str();
        raw.os_version = os_version.c_str();
        raw.default_timeout_ms = timeout_ms;
        raw.js_runtime = js;
        raw.catalog_port = nullptr;
        raw.host_port = host;
        return raw;
    }
};

inline std::string build_request(const mini_json::Value& req) {
    mini_json::Value out = mini_json::Value::make_object();
    if (const mini_json::Value* v = req.find("call_id")) {
        out.set("call_id", *v);
    }
    out.set("ability", *req.find("ability"));
    out.set("api", *req.find("api"));
    out.set("params", req.find("params") != nullptr ? *req.find("params") : mini_json::Value(mini_json::Value::make_object()));
    if (const mini_json::Value* v = req.find("events")) {
        out.set("events", *v);
    }
    return mini_json::dump(out);
}

// Deterministic mock host capability port: every invoke replies inline on the calling (actor) thread.
struct MockHost {
    std::string sync_reply;
    std::vector<std::string> async_replies;
    bool throw_on_invoke = false;
    bool hold_async = false;     /* capture on_reply instead of replying (tests reply manually later) */
    mde_status_t async_return_status = MDE_OK; /* non-OK: return without replying (engine must synthesize) */
    std::atomic<int> sync_calls{0};
    std::atomic<int> async_calls{0};
    struct PendingReply {
        mde_host_reply_fn reply;
        void* user;
    };
    std::mutex pending_mu;
    std::vector<PendingReply> pending; /* one entry per held invoke_async, oldest first */
    std::string last_ability;
    std::string last_api;
    std::string last_params;

    void reset() {
        sync_reply.clear();
        async_replies.clear();
        throw_on_invoke = false;
        hold_async = false;
        async_return_status = MDE_OK;
        sync_calls.store(0);
        async_calls.store(0);
        {
            std::lock_guard<std::mutex> lock(pending_mu);
            pending.clear();
        }
        last_ability.clear();
        last_api.clear();
        last_params.clear();
    }

    mde_host_capability_port_t port() {
        mde_host_capability_port_t out{};
        out.ctx = this;
        out.invoke_sync = &mock_invoke_sync;
        out.invoke_async = &mock_invoke_async;
        return out;
    }

    // Replies to the most recent (index == SIZE_MAX) or a specific held call; the entry is consumed once.
    void reply_later(const char* envelope, size_t index = static_cast<size_t>(-1)) {
        PendingReply held{};
        {
            std::lock_guard<std::mutex> lock(pending_mu);
            if (pending.empty()) {
                return;
            }
            if (index >= pending.size()) {
                index = pending.size() - 1;
            }
            held = pending[index];
            pending.erase(pending.begin() + static_cast<std::ptrdiff_t>(index));
        }
        held.reply(envelope, std::char_traits<char>::length(envelope), held.user);
    }

    static mde_status_t mock_invoke_sync(void* ctx, const char* ability, const char* api, const char* params,
                                         size_t len, mde_buffer_t* out_envelope) {
        auto* self = static_cast<MockHost*>(ctx);
        ++self->sync_calls;
        self->last_ability = ability;
        self->last_api = api;
        self->last_params.assign(params, len);
        if (self->throw_on_invoke) {
            throw std::runtime_error("mock host: invoke_sync threw");
        }
        mde_buffer_copy_bytes(self->sync_reply.data(), self->sync_reply.size(), out_envelope);
        return MDE_OK;
    }

    static mde_status_t mock_invoke_async(void* ctx, const char* ability, const char* api, const char* params,
                                          size_t len, mde_host_reply_fn on_reply, void* reply_user) {
        auto* self = static_cast<MockHost*>(ctx);
        ++self->async_calls;
        self->last_ability = ability;
        self->last_api = api;
        self->last_params.assign(params, len);
        if (self->throw_on_invoke) {
            throw std::runtime_error("mock host: invoke_async threw");
        }
        if (self->async_return_status != MDE_OK) {
            return self->async_return_status;
        }
        if (self->hold_async) {
            std::lock_guard<std::mutex> lock(self->pending_mu);
            self->pending.push_back(PendingReply{on_reply, reply_user});
            return MDE_OK;
        }
        for (const std::string& reply : self->async_replies) {
            on_reply(reply.data(), reply.size(), reply_user);
        }
        return MDE_OK;
    }
};

// Catalog with a base and optionally one ability (script + comma-separated api list).
inline std::string make_catalog(const std::string& base_version, const std::string& base_md5, const std::string& ability_name,
                         const std::string& ability_script, const std::string& apis) {
    using Value = mini_json::Value;
    mini_json::Value doc = Value::make_object();
    doc.set("schema_version", mini_json::Value(int64_t(2)));
    mini_json::Value scope = Value::make_object();
    scope.set("env", mini_json::Value(std::string("prod")));
    scope.set("app_id", mini_json::Value(std::string("app.mde")));
    scope.set("platform", mini_json::Value(std::string("ios")));
    doc.set("scope", scope);
    doc.set("bundle_version", mini_json::Value(std::string("1")));
    mini_json::Value resources = Value::make_array();
    auto resource = [&](const std::string& key, const std::string& version, const std::string& md5,
                        const std::string& script, mini_json::Value meta) {
        mini_json::Value entry = Value::make_object();
        entry.set("entry_key", mini_json::Value("p1:" + key + ":js:" + key + ":" + version + ":ios"));
        entry.set("version", mini_json::Value(version));
        mini_json::Value artifact = Value::make_object();
        artifact.set("url", mini_json::Value("https://cdn.mde/" + key + ".js"));
        artifact.set("md5", mini_json::Value(md5));
        artifact.set("size", mini_json::Value(int64_t(10)));
        artifact.set("script", mini_json::Value(script));
        entry.set("artifact", artifact);
        entry.set("meta", meta);
        mini_json::Value res = Value::make_object();
        res.set("delivery_key", Value(key));
        res.set("file_type", mini_json::Value(std::string("js")));
        res.set("resource_id", Value(key));
        res.set("priority", mini_json::Value(int64_t(1)));
        mini_json::Value entries = Value::make_array();
        entries.as_array().push_back(entry);
        res.set("entries", entries);
        resources.as_array().push_back(res);
    };
    mini_json::Value base_meta = Value::make_object();
    base_meta.set("role", mini_json::Value(std::string("base")));
    base_meta.set("semver", mini_json::Value(base_version));
    resource("base", base_version, base_md5, "{\"kind\":\"base\",\"version\":\"" + base_version + "\"}", base_meta);
    if (!ability_name.empty()) {
        mini_json::Value meta = Value::make_object();
        meta.set("role", mini_json::Value(std::string("ability")));
        meta.set("ability_name", mini_json::Value(ability_name));
        meta.set("semver", mini_json::Value(std::string("1.0.0")));
        meta.set("min_base_version", mini_json::Value(std::string("1.0.0")));
        mini_json::Value api_list = Value::make_array();
        std::string api;
        for (char c : apis + ",") {
            if (c == ',') {
                if (!api.empty()) {
                    api_list.as_array().push_back(mini_json::Value(api));
                }
                api.clear();
            } else {
                api.push_back(c);
            }
        }
        meta.set("apis", api_list);
        resource(ability_name, "1.0.0", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", ability_script, meta);
    }
    mini_json::Value page = Value::make_object();
    page.set("page_id", mini_json::Value(std::string("p1")));
    page.set("biz_id", mini_json::Value(std::string("b1")));
    page.set("resources", resources);
    mini_json::Value pages = Value::make_array();
    pages.as_array().push_back(page);
    doc.set("pages", pages);
    return mini_json::dump(doc);
}

inline void free_buf(mde_buffer_t& buf) {
    mde_buffer_free(&buf);
    buf.data = nullptr;
    buf.len = 0;
}

}  // namespace mde_replay

#endif  // MDE_PHASE2A_REPLAY_HPP
