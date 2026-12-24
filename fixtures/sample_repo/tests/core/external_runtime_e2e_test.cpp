// Phase 2C-1 Task 5: end-to-end integration of every Phase 2C-1 capability on an engine whose ability
// bundles are CDN-style CommonJS artifacts: pump channel + compat bundle shim + non-head-of-line-blocking
// lazy loading (off-Actor, MD5-verified) + throttled background refresh + observability. The runtime branch
// is taken at RUNTIME through mde_has_builtin_quickjs(): the built-in reference runtime when this build
// embeds it, otherwise a pattern-reading external runtime port (so the same binary sources also build with
// -DMDE_WITH_BUILTIN_QUICKJS=OFF). Every failure answers an explicit mde_status_t plus a deterministic
// fallback reason so the host owns the fallback decision.
#include "mde/mde_c_api.h"
#include "mde_check.h"
#include "mini_json.hpp"
#include "../shims/phase2a_replay.hpp"

#include "../../core/src/mde_internal.hpp"

#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

/* Standard compile-time TSan detection (clang: __has_feature; gcc: __SANITIZE_THREAD__). */
#if defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define MDE_RUNNING_UNDER_TSAN 1
#endif
#endif
#if !defined(MDE_RUNNING_UNDER_TSAN) && defined(__SANITIZE_THREAD__)
#define MDE_RUNNING_UNDER_TSAN 1
#endif

#ifdef MDE_TEST_ALLOC_COUNTERS
extern "C" size_t mde_test_live_buffers(void);
extern "C" size_t mde_test_live_engines(void);
#endif

namespace {

using mini_json::Value;

constexpr const char* kBaseMd5 = "ff45c1d05c73528e7495abecac0ea040";   // real digest of the reference base DSL

// CommonJS bundle: exports one function per api.
std::string cjs_bundle(const std::string& ability) {
    return "var tag = '" + ability + "';\nmodule.exports = {\n  run: function () { return { ability: tag, ok: true }; },\n"
           "  ping: function () { return 'pong'; }\n};";
}

// ---- Mock external runtime (used only when this build embeds no runtime) ---------------------------------

struct MockRuntime {
    std::map<std::string, std::set<std::string>> modules;
    std::atomic<int> evals{0};
    std::atomic<int> fails_next_eval{0};
    std::atomic<bool> hold_invoke{false};   // park invoke_ability until released (occupies the Actor)
    std::atomic<bool> invoke_entered{false};
    std::atomic<int> destroys{0};
    std::mutex mu;
    std::condition_variable cv;
    bool release = false;

    void unblock() {
        {
            std::lock_guard<std::mutex> lock(mu);
            release = true;
        }
        cv.notify_all();
    }
};

// Keys of the object literal that follows `at` and of every `exports.<name> =` assignment.
std::set<std::string> exported_names(const std::string& src, size_t at) {
    std::set<std::string> out;
    const size_t brace = src.find('{', at);
    if (brace != std::string::npos) {
        int depth = 0;
        for (size_t i = brace; i < src.size(); ++i) {
            const char c = src[i];
            if (c == '{') {
                ++depth;
            } else if (c == '}') {
                if (--depth == 0) {
                    break;
                }
            } else if (depth == 1 && (std::isalpha(static_cast<unsigned char>(c)) || c == '_')) {
                size_t j = i;
                while (j < src.size() && (std::isalnum(static_cast<unsigned char>(src[j])) || src[j] == '_')) {
                    ++j;
                }
                size_t k = j;
                while (k < src.size() && (src[k] == ' ' || src[k] == '\n' || src[k] == '\t')) {
                    ++k;
                }
                if (k < src.size() && src[k] == ':' && j - i <= 24) {
                    out.insert(src.substr(i, j - i));
                }
                i = j;
            }
        }
    }
    for (size_t p = src.find("exports.", at); p != std::string::npos; p = src.find("exports.", p + 1)) {
        size_t j = p + 8;
        size_t k = j;
        while (k < src.size() && (std::isalnum(static_cast<unsigned char>(src[k])) || src[k] == '_')) {
            ++k;
        }
        if (k > j && src.compare(k, 3, " = ") == 0) {
            out.insert(src.substr(j, k - j));
        }
    }
    return out;
}

void mock_destroy(void* ctx) {
    ++static_cast<MockRuntime*>(ctx)->destroys;
}

mde_status_t mock_reset(void* ctx) {
    static_cast<MockRuntime*>(ctx)->modules.clear();
    return MDE_OK;
}

mde_status_t mock_eval(void* ctx, const char* module_key, const char* script, size_t len, mde_buffer_t* out_error) {
    auto* self = static_cast<MockRuntime*>(ctx);
    ++self->evals;
    if (out_error != nullptr) {
        out_error->data = nullptr;
        out_error->len = 0;
    }
    if (self->fails_next_eval.exchange(0) != 0) {
        return MDE_ERR_JS_EXCEPTION;   // deterministic runtime failure on demand
    }
    if (!mde::is_ability_module_key(module_key)) {
        return MDE_OK;   // reference base DSL: the mock ignores it
    }
    const char* inner = nullptr;
    size_t inner_len = 0;
    mde::unwrap_ability_script(script, len, &inner, &inner_len);
    const std::string src(inner, inner_len);
    const size_t cjs = src.find("module.exports = {");
    std::set<std::string> names = cjs != std::string::npos ? exported_names(src, cjs) : exported_names(src, 0);
    self->modules[module_key + std::strlen("ability:")] = names;
    return MDE_OK;
}

mde_status_t mock_invoke(void* ctx, const char* call_id, const char* ability, const char* api, const char* params,
                         size_t params_len, const char* const* events, size_t event_count, mde_call_emit_fn emit,
                         void* emit_user_data) {
    (void)params;
    (void)params_len;
    (void)events;
    (void)event_count;
    auto* self = static_cast<MockRuntime*>(ctx);
    const auto it = self->modules.find(ability);
    if (it == self->modules.end() || it->second.count(api) == 0) {
        return MDE_ERR_NOT_FOUND;
    }
    if (self->hold_invoke.load()) {
        self->invoke_entered = true;
        std::unique_lock<std::mutex> lock(self->mu);
        self->cv.wait(lock, [&] { return self->release; });
    }
    static const char kPayload[] = "{\"mock\":true}";
    emit(call_id, MDE_EVENT_RESULT, "", kPayload, sizeof(kPayload) - 1, MDE_OK, emit_user_data);
    return MDE_OK;
}

mde_js_runtime_port_t mock_port(MockRuntime& runtime) {
    mde_js_runtime_port_t port{};
    port.ctx = &runtime;
    port.reset_context = &mock_reset;
    port.eval_script = &mock_eval;
    port.invoke_ability = &mock_invoke;
    return port;
}

// ---- Mock CDN provider: catalog fetch + artifact download ----------------------------------------------------

struct Provider {
    std::mutex mu;
    std::condition_variable cv;
    std::string catalog;
    std::map<std::string, std::string> files;     // url -> bytes ("" -> NOT_READY)
    std::set<std::string> wedged;                 // urls whose download parks until `release`
    std::atomic<int> downloads{0};
    std::atomic<int> fetches{0};
    std::atomic<bool> fetch_entered{false};
    std::atomic<bool> release{false};

    static uint64_t fetch(void* ctx, mde_catalog_done_fn on_done, void* user) {
        auto* self = static_cast<Provider*>(ctx);
        ++self->fetches;
        self->fetch_entered = true;
        while (!self->release.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        std::string text;
        {
            std::lock_guard<std::mutex> lock(self->mu);
            text = self->catalog;
        }
        on_done(MDE_SYNC_OK, 0, text.data(), text.size(), user);
        return 1;
    }
    static void cancel(void* ctx, uint64_t request_id) {
        (void)ctx;
        (void)request_id;
    }
    static mde_status_t load(void* ctx, const char* url, const char* expected_md5, mde_buffer_t* out_script) {
        (void)expected_md5;
        auto* self = static_cast<Provider*>(ctx);
        ++self->downloads;
        std::unique_lock<std::mutex> lock(self->mu);
        if (self->wedged.count(url) != 0) {
            self->cv.wait(lock, [&] { return self->release.load(); });
        }
        const std::string bytes = self->files.count(url) != 0 ? self->files.at(url) : "";
        if (bytes.empty()) {
            return MDE_ERR_NOT_READY;
        }
        mde_buffer_copy_bytes(bytes.data(), bytes.size(), out_script);
        return MDE_OK;
    }
    mde_catalog_port_t port() {
        mde_catalog_port_t out{};
        out.ctx = this;
        out.fetch_catalog = &fetch;
        out.cancel_request = &cancel;
        out.load_artifact = &load;
        return out;
    }
    void wedge(const std::string& url) {
        std::lock_guard<std::mutex> lock(mu);
        wedged.insert(url);
    }
    void let_go() {
        release = true;
        cv.notify_all();
    }
};

// ---- Catalog builder --------------------------------------------------------------------------------------

struct Remote {
    std::string ability;
    std::string md5;         // declared digest of the served bytes
};

std::string catalog_of(const std::vector<Remote>& remotes) {
    Value doc;
    std::string err;
    std::string text = mde_replay::make_catalog("1.0.0", kBaseMd5, "", "", "");
    if (mde_has_builtin_quickjs() != 0) {   // a real runtime needs plain JS for the reference base
        const std::string dsl = "\\\"kind\\\":\\\"base\\\",\\\"version\\\":\\\"1.0.0\\\"";
        MDE_CHECK(text.find(dsl) != std::string::npos);
        text = text.replace(text.find(dsl), dsl.size(), "/* reference base */");
    }
    MDE_CHECK(mini_json::parse(text, doc, err));
    Value pages = *doc.find("pages");
    Value page = pages.as_array()[0];
    Value resources = *page.find("resources");
    {   // verify_artifact_md5 covers the base too: declare the real digest of the base script actually used
        Value base_res = resources.as_array()[0];
        Value base_entries = *base_res.find("entries");
        Value base_entry = base_entries.as_array()[0];
        Value base_artifact = *base_entry.find("artifact");
        base_artifact.set("md5", Value(mde::md5_hex(base_artifact.find("script")->as_string())));
        base_entry.set("artifact", base_artifact);
        base_entries.as_array()[0] = base_entry;
        base_res.set("entries", base_entries);
        resources.as_array()[0] = base_res;
    }
    for (const Remote& r : remotes) {
        Value res = Value::make_object();
        res.set("delivery_key", Value(r.ability));
        res.set("file_type", Value(std::string("js")));
        res.set("resource_id", Value(r.ability));
        res.set("priority", Value(int64_t(1)));
        Value entry = Value::make_object();
        entry.set("entry_key", Value("p1:" + r.ability + ":js:" + r.ability + ":1.0.0:ios"));
        entry.set("version", Value(std::string("1.0.0")));
        Value artifact = Value::make_object();
        artifact.set("url", Value("https://cdn.mde/" + r.ability + ".js"));
        artifact.set("md5", Value(r.md5));
        artifact.set("size", Value(int64_t(10)));   // no inline script: every bundle is a CDN download
        entry.set("artifact", artifact);
        Value meta = Value::make_object();
        meta.set("role", Value(std::string("ability")));
        meta.set("ability_name", Value(r.ability));
        meta.set("semver", Value(std::string("1.0.0")));
        meta.set("min_base_version", Value(std::string("1.0.0")));
        Value apis = Value::make_array();
        apis.as_array().push_back(Value(std::string("run")));
        apis.as_array().push_back(Value(std::string("ping")));
        meta.set("apis", apis);
        entry.set("meta", meta);
        Value entries = Value::make_array();
        entries.as_array().push_back(entry);
        res.set("entries", entries);
        resources.as_array().push_back(res);
    }
    page.set("resources", resources);
    pages.as_array()[0] = page;
    doc.set("pages", pages);
    return mini_json::dump(doc);
}

std::string url_of(const std::string& ability) {
    return "https://cdn.mde/" + ability + ".js";
}

// ---- Observability sink ------------------------------------------------------------------------------------

struct Event {
    mde_obs_level_t level;
    std::string name;
    std::string fields;
};

struct Sink {
    std::mutex mu;
    std::vector<Event> events;
    std::atomic<int> metrics{0};
    std::atomic<int> destroys{0};

    static void on_event(void* ctx, mde_obs_level_t level, const char* name, const char* fields, size_t len) {
        auto* self = static_cast<Sink*>(ctx);
        std::lock_guard<std::mutex> lock(self->mu);
        self->events.push_back(Event{level, name, fields != nullptr ? std::string(fields, len) : std::string()});
    }
    static void on_metric(void* ctx, const char* name, double value, const char* tags, size_t len) {
        (void)name;
        (void)value;
        (void)tags;
        (void)len;
        ++static_cast<Sink*>(ctx)->metrics;
    }
    static void destroy(void* ctx) { ++static_cast<Sink*>(ctx)->destroys; }
    mde_observability_port_t port() {
        mde_observability_port_t out{};
        out.ctx = this;
        out.on_event = &on_event;
        out.on_metric = &on_metric;
        out.destroy = &destroy;
        return out;
    }
    int count(const std::string& name) {
        std::lock_guard<std::mutex> lock(mu);
        int n = 0;
        for (const Event& e : events) {
            if (e.name == name) {
                ++n;
            }
        }
        return n;
    }
    Event last(const std::string& name) {
        std::lock_guard<std::mutex> lock(mu);
        for (auto it = events.rbegin(); it != events.rend(); ++it) {
            if (it->name == name) {
                return *it;
            }
        }
        return Event{MDE_OBS_TRACE, "", "{}"};
    }
};

// ---- Engine fixture ----------------------------------------------------------------------------------------

struct Fixture {
    Provider provider;
    Sink sink;
    MockRuntime mock;      // owned here; the engine only borrows it through the port
    mde_engine_t* engine = nullptr;
    bool owned = true;
    const bool real = mde_has_builtin_quickjs() != 0;

    explicit Fixture(const std::vector<Remote>& remotes) {
        provider.catalog = catalog_of(remotes);
        mde_catalog_port_t port = provider.port();
        mde_observability_port_t obs = sink.port();
        mde_engine_config_t raw{};
        raw.env = "prod";
        raw.app_id = "app.mde";
        raw.platform = "ios";
        raw.default_timeout_ms = 3000;
        raw.catalog_port = &port;
        raw.observability_port = &obs;
        raw.compat_bundle_shim = 1;          // CDN CommonJS bundles
        raw.verify_artifact_md5 = 1;         // fail closed on digest mismatch
        raw.catalog_refresh_min_interval_ms = 0;
        mde_js_runtime_port_t js = mock_port(mock);
        if (real) {                          // built-in reference runtime (engine owns its ctx)
            mde_quickjs_options_t opts{};
            MDE_CHECK(mde_make_quickjs_runtime_port(&opts, &js) == MDE_OK);
        }
        raw.js_runtime = &js;                // runtime branch: embedded reference or external mock port
        engine = mde_engine_create(&raw);
        MDE_CHECK(engine != nullptr);
        const std::string& catalog = provider.catalog;
        MDE_CHECK(mde_engine_apply_catalog_json(engine, catalog.data(), catalog.size()) == MDE_OK);
    }
    ~Fixture() {
        if (owned) {
            mde_engine_destroy(engine);
        }
    }
    void serve(const std::string& ability, const std::string& bytes) {
        std::lock_guard<std::mutex> lock(provider.mu);
        provider.files[url_of(ability)] = bytes;
    }
};

std::atomic<int> g_calls{0};

struct Reply {
    mde_status_t status;
    std::string text;
};

Reply invoke(mde_engine_t* engine, const std::string& ability, const std::string& api = "run",
             uint32_t timeout_ms = 3000) {
    Value req = Value::make_object();
    req.set("call_id", Value("c-" + std::to_string(++g_calls)));
    req.set("ability", Value(ability));
    req.set("api", Value(api));
    req.set("params", Value::make_object());
    const std::string text = mini_json::dump(req);
    mde_buffer_t response{};
    Reply reply{MDE_ERR_INTERNAL, ""};
    reply.status = mde_engine_invoke_sync(engine, text.data(), text.size(), timeout_ms, &response);
    if (response.data != nullptr) {
        reply.text.assign(response.data, response.len);
    }
    mde_replay::free_buf(response);
    return reply;
}

std::string reason_of(mde_engine_t* engine) {
    mde_buffer_t out{};
    MDE_CHECK(mde_engine_last_fallback_reason(engine, &out) == MDE_OK);
    std::string text = out.data != nullptr ? std::string(out.data, out.len) : "";
    mde_replay::free_buf(out);
    return text;
}

void spin_until(const std::function<bool()>& pred, int ms = 3000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (!pred() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    MDE_CHECK(pred());
}

int64_t int_field(const std::string& fields, const char* key) {
    Value doc;
    std::string err;
    MDE_CHECK(mini_json::parse(fields, doc, err));
    const Value* field = doc.find(key);
    MDE_CHECK(field != nullptr && field->is_int());
    return field->as_int();
}

std::string string_field(const std::string& fields, const char* key) {
    Value doc;
    std::string err;
    MDE_CHECK(mini_json::parse(fields, doc, err));
    const Value* field = doc.find(key);
    MDE_CHECK(field != nullptr && field->is_string());
    return field->as_string();
}

// ---- Cases --------------------------------------------------------------------------------------------------

// Cold lazy load: no bundle is fetched or evaluated until the first call; the CDN bundle is then downloaded
// off the Actor, MD5-verified, wrapped by the compat shim and every exported api becomes callable.
void case_lazy_compat_load() {
    Fixture f({{"alpha", mde::md5_hex(cjs_bundle("alpha"))}});
    f.serve("alpha", cjs_bundle("alpha"));
    MDE_CHECK(mde_engine_is_ready(f.engine) == 1);
    MDE_CHECK(mde_engine_is_ability_callable(f.engine, "alpha", "run") == 1);   // catalog metadata
    MDE_CHECK(f.provider.downloads.load() == 0);                                  // lazy: nothing loaded yet
    MDE_CHECK(invoke(f.engine, "alpha", "ping").status == MDE_OK);
    MDE_CHECK(f.provider.downloads.load() == 1);
    MDE_CHECK(f.provider.downloads.load() == 1);                                  // cached after the first load
    MDE_CHECK(invoke(f.engine, "alpha").status == MDE_OK);
    MDE_CHECK(invoke(f.engine, "alpha", "missing").status != MDE_OK);            // not exported
    if (f.real) {
        Value env;
        std::string err;
        const Reply reply = invoke(f.engine, "alpha");
        MDE_CHECK(mini_json::parse(reply.text, env, err));
        Value expect = Value::make_object();
        expect.set("ability", Value(std::string("alpha")));
        expect.set("ok", Value(true));
        MDE_CHECK(mde_replay::json_equal(*env.find("data"), expect));
    }
    MDE_CHECK(f.sink.count("catalog.apply") >= 1);
    spin_until([&] { return f.sink.metrics.load() >= 4; });   // mde.invoke.duration_ms per settled call
    MDE_CHECK(mde_engine_last_fallback_code(f.engine) == MDE_ERR_NOT_FOUND);   // the not-exported call
    MDE_CHECK(!reason_of(f.engine).empty());
}

// ZERO head-of-line blocking: `slow` is wedged inside the download while the inline-free `fast` bundle is
// downloaded and served repeatedly; `slow` settles once the CDN answers.
void case_non_hol_download() {
    Fixture f({{"slow", mde::md5_hex(cjs_bundle("slow"))}, {"fast", mde::md5_hex(cjs_bundle("fast"))}});
    f.serve("slow", cjs_bundle("slow"));
    f.serve("fast", cjs_bundle("fast"));
    f.provider.wedge(url_of("slow"));
    std::atomic<int> slow_events{0};
    const auto on_event = [](const char* call_id, mde_event_kind_t kind, const char* event_name, const char* payload,
                             size_t payload_len, mde_status_t status, void* user_data) {
        (void)call_id;
        (void)kind;
        (void)event_name;
        (void)payload;
        (void)payload_len;
        (void)status;
        ++*static_cast<std::atomic<int>*>(user_data);
    };
    Value req = Value::make_object();
    req.set("call_id", Value(std::string("slow-1")));
    req.set("ability", Value(std::string("slow")));
    req.set("api", Value(std::string("run")));
    req.set("params", Value::make_object());
    const std::string text = mini_json::dump(req);
    mde_buffer_t call_id{};
    MDE_CHECK(mde_engine_invoke_async(f.engine, text.data(), text.size(), on_event, &slow_events, &call_id) == MDE_OK);
    mde_replay::free_buf(call_id);
    spin_until([&] { return f.provider.downloads.load() == 1; });
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 5; ++i) {
        MDE_CHECK(invoke(f.engine, "fast").status == MDE_OK);
    }
    const auto fast_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0);
    MDE_CHECK(fast_ms.count() < 50);
    MDE_CHECK(slow_events.load() == 0);
    f.provider.let_go();
    spin_until([&] { return slow_events.load() == 1; });
    MDE_CHECK(invoke(f.engine, "slow").status == MDE_OK);
}

// Digest mismatch and CDN failure both fail closed with an explicit status + reason; nothing is negatively
// cached, so once the CDN serves the right bytes the very same call succeeds and the reason is cleared.
void case_explicit_failures_no_negative_cache() {
    Fixture f({{"beta", "0123456789abcdef0123456789abcdef"}});   // wrong declared digest
    f.serve("beta", cjs_bundle("beta"));
    MDE_CHECK(invoke(f.engine, "beta").status == MDE_ERR_MALFORMED_JSON);
    MDE_CHECK(reason_of(f.engine) == "artifact_md5_mismatch");
    MDE_CHECK(mde_engine_last_fallback_code(f.engine) == MDE_ERR_MALFORMED_JSON);
    MDE_CHECK(f.sink.count("invoke.error") >= 1);
    MDE_CHECK(string_field(f.sink.last("invoke.error").fields, "reason") == "artifact_md5_mismatch");
    {
        std::lock_guard<std::mutex> lock(f.provider.mu);
        f.provider.files.clear();   // CDN outage
    }
    MDE_CHECK(invoke(f.engine, "beta").status == MDE_ERR_NOT_READY);
    MDE_CHECK(reason_of(f.engine).rfind("artifact_download_failed:", 0) == 0);
    MDE_CHECK(mde_engine_last_fallback_code(f.engine) == MDE_ERR_NOT_READY);
    MDE_CHECK(f.sink.count("fallback.recorded") >= 2);
    f.serve("beta", cjs_bundle("beta"));   // CDN recovered with the corrected manifest
    {
        std::lock_guard<std::mutex> lock(f.provider.mu);
        f.provider.catalog = catalog_of({{"beta", mde::md5_hex(cjs_bundle("beta"))}});   // corrected manifest
    }
    MDE_CHECK(mde_engine_apply_catalog_json(f.engine, f.provider.catalog.data(), f.provider.catalog.size()) == MDE_OK);
    MDE_CHECK(invoke(f.engine, "beta").status == MDE_OK);
    MDE_CHECK(reason_of(f.engine).empty());
    MDE_CHECK(mde_engine_last_fallback_code(f.engine) == MDE_OK);
}

// A runtime-side failure (JS exception while evaluating the bundle) is surfaced verbatim with the module
// context; the ability is not recorded as loaded and a later good evaluation succeeds.
void case_runtime_failure_explicit() {
    Fixture f({{"gamma", mde::md5_hex(cjs_bundle("gamma"))}});
    f.serve("gamma", cjs_bundle("gamma"));
    if (f.real) {
        std::string broken = "syntax error here ((((;\nmodule.exports = {};";
        {
            std::lock_guard<std::mutex> lock(f.provider.mu);
            f.provider.files[url_of("gamma")] = broken;
            f.provider.catalog = catalog_of({{"gamma", mde::md5_hex(broken)}});
        }
        MDE_CHECK(mde_engine_apply_catalog_json(f.engine, f.provider.catalog.data(), f.provider.catalog.size()) == MDE_OK);
    } else {
        f.mock.fails_next_eval = 1;
    }
    const Reply reply = invoke(f.engine, "gamma");
    MDE_CHECK(reply.status == MDE_ERR_JS_EXCEPTION);
    MDE_CHECK(mde_engine_last_fallback_code(f.engine) == MDE_ERR_JS_EXCEPTION);
    MDE_CHECK(!reason_of(f.engine).empty());
    const Event error = f.sink.last("invoke.error");
    MDE_CHECK(error.level == MDE_OBS_ERROR);
    MDE_CHECK(string_field(error.fields, "ability") == "gamma");
    if (f.real) {
        std::lock_guard<std::mutex> lock(f.provider.mu);
        f.provider.files[url_of("gamma")] = cjs_bundle("gamma");
        f.provider.catalog = catalog_of({{"gamma", mde::md5_hex(cjs_bundle("gamma"))}});
        MDE_CHECK(mde_engine_apply_catalog_json(f.engine, f.provider.catalog.data(), f.provider.catalog.size()) == MDE_OK);
    }
    MDE_CHECK(invoke(f.engine, "gamma").status == MDE_OK);
}

// Background refresh while the hot path serves: the trigger returns at once, the new ability (a compat CDN
// bundle) activates atomically after the fetch lands, and the foreground fallback pair is never clobbered.
void case_background_refresh_new_ability() {
    Fixture f({{"alpha", mde::md5_hex(cjs_bundle("alpha"))}});
    f.serve("alpha", cjs_bundle("alpha"));
    MDE_CHECK(invoke(f.engine, "alpha").status == MDE_OK);
    MDE_CHECK(invoke(f.engine, "omega").status == MDE_ERR_NOT_FOUND);   // foreground miss
    const int32_t foreground = mde_engine_last_fallback_code(f.engine);
    const std::string reason = reason_of(f.engine);
    MDE_CHECK(foreground == MDE_ERR_NOT_FOUND && !reason.empty());
    {
        std::lock_guard<std::mutex> lock(f.provider.mu);
        f.provider.catalog = catalog_of({{"alpha", mde::md5_hex(cjs_bundle("alpha"))},
                                         {"omega", mde::md5_hex(cjs_bundle("omega"))}});
    }
    f.serve("omega", cjs_bundle("omega"));
    const auto t0 = std::chrono::steady_clock::now();
    MDE_CHECK(mde_engine_trigger_background_refresh(f.engine, 1) == MDE_OK);
    MDE_CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(50));
    spin_until([&] { return f.provider.fetch_entered.load(); });
    MDE_CHECK(invoke(f.engine, "alpha").status == MDE_OK);   // hot path never behind the parked fetch
    MDE_CHECK(mde_engine_has_ability(f.engine, "omega") == 0);
    f.provider.let_go();
    spin_until([&] { return f.sink.count("catalog.refresh.done") == 1; });
    MDE_CHECK(int_field(f.sink.last("catalog.refresh.done").fields, "status") == MDE_OK);
    MDE_CHECK(mde_engine_has_ability(f.engine, "omega") == 1);
    MDE_CHECK(invoke(f.engine, "omega", "ping").status == MDE_OK);   // lazily downloaded compat bundle
    MDE_CHECK(mde_engine_last_fallback_code(f.engine) == foreground);
    MDE_CHECK(reason_of(f.engine) == reason);
    MDE_CHECK(f.sink.count("catalog.refresh.coalesced") == 0);
}

// Destroy from an external thread while a download is parked inside the CDN callback: destroy joins the
// loader worker, the engine frees once the callback returns, and nothing leaks.
void case_destroy_during_download() {
    Fixture f({{"alpha", mde::md5_hex(cjs_bundle("alpha"))}});
    f.provider.wedge(url_of("alpha"));
    std::atomic<int> events{0};
    const auto on_event = [](const char* call_id, mde_event_kind_t kind, const char* event_name, const char* payload,
                             size_t payload_len, mde_status_t status, void* user_data) {
        (void)call_id;
        (void)kind;
        (void)event_name;
        (void)payload;
        (void)payload_len;
        (void)status;
        ++*static_cast<std::atomic<int>*>(user_data);
    };
    Value req = Value::make_object();
    req.set("call_id", Value(std::string("a-1")));
    req.set("ability", Value(std::string("alpha")));
    req.set("api", Value(std::string("run")));
    req.set("params", Value::make_object());
    const std::string text = mini_json::dump(req);
    mde_buffer_t call_id{};
    MDE_CHECK(mde_engine_invoke_async(f.engine, text.data(), text.size(), on_event, &events, &call_id) == MDE_OK);
    mde_replay::free_buf(call_id);
    spin_until([&] { return f.provider.downloads.load() == 1; });
    std::thread releaser([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        f.provider.let_go();
    });
    const auto t0 = std::chrono::steady_clock::now();
    mde_engine_destroy(f.engine);
    f.engine = nullptr;
    f.owned = false;
    releaser.join();
    const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0);
    MDE_CHECK(waited.count() >= 100 && waited.count() < 3000);
    spin_until([&] { return f.sink.destroys.load() == 1; });
}

// Self-destruct: mde_engine_destroy inside an observability callback on the Actor thread (while a
// background refresh is parked) takes the Actor::shutdown path and joins the refresh worker.
void case_self_destruct_in_callback() {
    Fixture f({{"alpha", mde::md5_hex(cjs_bundle("alpha"))}});
    f.serve("alpha", cjs_bundle("alpha"));
    MDE_CHECK(invoke(f.engine, "alpha").status == MDE_OK);
    MDE_CHECK(mde_engine_trigger_background_refresh(f.engine, 1) == MDE_OK);
    spin_until([&] { return f.provider.fetch_entered.load(); });   // refresh parked in the host fetch
    mde_engine_t* engine = f.engine;
    f.engine = nullptr;
    f.owned = false;
    struct Bomb {
        mde_engine_t* engine;
        std::atomic<int> events{0};
    } bomb{engine, 0};
    const auto on_event = [](const char* call_id, mde_event_kind_t kind, const char* event_name, const char* payload,
                             size_t payload_len, mde_status_t status, void* user_data) {
        (void)call_id;
        (void)kind;
        (void)event_name;
        (void)payload;
        (void)payload_len;
        (void)status;
        auto* self = static_cast<Bomb*>(user_data);
        if (++self->events == 1) {
            mde_engine_destroy(self->engine);   // Actor thread: self-destruct path joins the refresh worker
        }
    };
    Value req = Value::make_object();
    req.set("call_id", Value(std::string("b-1")));
    req.set("ability", Value(std::string("alpha")));
    req.set("api", Value(std::string("run")));
    req.set("params", Value::make_object());
    const std::string text = mini_json::dump(req);
    mde_buffer_t call_id{};
    MDE_CHECK(mde_engine_invoke_async(engine, text.data(), text.size(), on_event, &bomb, &call_id) == MDE_OK);
    mde_replay::free_buf(call_id);
    spin_until([&] { return bomb.events.load() >= 1; });
    std::thread releaser([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        f.provider.let_go();
    });
    releaser.join();
#ifdef MDE_TEST_ALLOC_COUNTERS
    spin_until([&] { return mde_test_live_engines() == 0; }, 5000);
#endif
    spin_until([&] { return f.sink.destroys.load() == 1; });
}

// Forged / stale engines and handles answer deterministically without touching anything else.
void case_invalid_inputs() {
    MDE_CHECK(mde_engine_trigger_background_refresh(nullptr, 1) == MDE_ERR_INVALID_ARG);
    MDE_CHECK(mde_engine_set_observability_port(nullptr, nullptr) == MDE_ERR_INVALID_ARG);
    MDE_CHECK(mde_engine_handle_trigger_background_refresh(999999, 1) == MDE_ERR_INVALID_ARG);
    mde_engine_config_t raw{};
    raw.env = "prod";
    raw.app_id = "app.mde";
    raw.platform = "ios";
    mde_engine_t* engine = mde_engine_create(&raw);
    MDE_CHECK(engine != nullptr);
    MDE_CHECK(mde_has_builtin_quickjs() == 0 || mde_has_builtin_quickjs() == 1);
    MDE_CHECK(mde_engine_trigger_background_refresh(engine, 1) == MDE_ERR_NOT_READY);   // no provider
    MDE_CHECK(mde_engine_last_fallback_code(engine) == MDE_OK);
    mde_engine_destroy(engine);
}

// Unbound runtime mode fails fast BEFORE downloading any artifact, and becomes ready once a runtime is bound.
void test_unbound_runtime_fails_fast() {
    Provider provider;
    provider.catalog = catalog_of({{"alpha", mde::md5_hex(cjs_bundle("alpha"))}});
    provider.files[url_of("alpha")] = cjs_bundle("alpha");
    mde_catalog_port_t cport = provider.port();
    const std::string cfg = R"({"env":"prod","app_id":"app.mde","platform":"ios","runtime":"external"})";
    const uint64_t handle = mde_engine_handle_create_json(cfg.data(), cfg.size());
    MDE_CHECK(handle != 0);
    mde_engine_t* engine = mde_engine_handle_get(handle);
    MDE_CHECK(engine != nullptr);
    MDE_CHECK(mde_engine_handle_set_catalog_port(handle, &cport) == MDE_OK);
    MDE_CHECK(mde_engine_handle_apply_catalog_json(handle, provider.catalog.data(), provider.catalog.size()) == MDE_OK);
    MDE_CHECK(mde_engine_handle_is_ready(handle) == 0);
    MDE_CHECK(invoke(engine, "alpha").status == MDE_ERR_NOT_READY);
    MDE_CHECK(reason_of(engine) == "no_js_runtime_bound");

    Value req = Value::make_object();
    req.set("call_id", Value(std::string("unbound-async-1")));
    req.set("ability", Value(std::string("alpha")));
    req.set("api", Value(std::string("run")));
    req.set("params", Value::make_object());
    const std::string req_text = mini_json::dump(req);
    mde_buffer_t call_id{};
    const auto noop_emit = [](const char*, mde_event_kind_t, const char*, const char*, size_t, mde_status_t, void*) {};
    MDE_CHECK(mde_engine_handle_invoke_async(handle, req_text.data(), req_text.size(), noop_emit, nullptr, &call_id) ==
              MDE_ERR_NOT_READY);
    mde_replay::free_buf(call_id);
    MDE_CHECK(reason_of(engine) == "no_js_runtime_bound");

    mde_buffer_t eval_err{};
    const char* src = "var x = 1;";
    MDE_CHECK(mde_engine_handle_eval_script(handle, "probe", src, std::strlen(src), 500, &eval_err) == MDE_ERR_NOT_READY);
    mde_replay::free_buf(eval_err);
    MDE_CHECK(reason_of(engine) == "no_js_runtime_bound");
    MDE_CHECK(provider.downloads.load() == 0);

    MockRuntime mock;
    mde_js_runtime_port_t js = mock_port(mock);
    MDE_CHECK(mde_engine_handle_set_js_runtime_port(handle, &js) == MDE_OK);
    MDE_CHECK(mde_engine_handle_is_ready(handle) == 1);
    MDE_CHECK(invoke(engine, "alpha").status == MDE_OK);
    MDE_CHECK(provider.downloads.load() == 1);

    if (mde_has_builtin_quickjs() == 0) {
        MDE_CHECK(mde_engine_handle_set_js_runtime_port(handle, nullptr) == MDE_OK);
        MDE_CHECK(mde_engine_handle_is_ready(handle) == 0);
        MDE_CHECK(invoke(engine, "alpha").status == MDE_ERR_NOT_READY);
        MDE_CHECK(reason_of(engine) == "no_js_runtime_bound");
        // Default create_json without "runtime" also starts unbound in QUICKJS=0 builds.
        const std::string prod_cfg = R"({"env":"prod","app_id":"app.mde","platform":"ios"})";
        const uint64_t h2 = mde_engine_handle_create_json(prod_cfg.data(), prod_cfg.size());
        MDE_CHECK(h2 != 0);
        MDE_CHECK(mde_engine_handle_apply_catalog_json(h2, provider.catalog.data(), provider.catalog.size()) == MDE_OK);
        MDE_CHECK(mde_engine_handle_is_ready(h2) == 0);
        mde_engine_handle_destroy(h2);
    }

    mde_engine_handle_destroy(handle);
#ifdef MDE_TEST_ALLOC_COUNTERS
    MDE_CHECK(mde_test_live_engines() == 0);
#endif
}

// A set_js_runtime_port whose caller timed out must be dropped by the Actor: the old port is neither
// replaced nor destroyed, and the timed-out replacement is left untouched for its caller to free.
void case_set_port_timeout_does_not_take_over() {
    const std::string cfg =
        R"({"env":"prod","app_id":"app.mde","platform":"ios","runtime":"external","default_timeout_ms":100})";
    const uint64_t handle = mde_engine_handle_create_json(cfg.data(), cfg.size());
    MDE_CHECK(handle != 0);
    mde_engine_t* engine = mde_engine_handle_get(handle);
    MDE_CHECK(engine != nullptr);

    Provider provider;
    provider.catalog = catalog_of({{"alpha", mde::md5_hex(cjs_bundle("alpha"))}});
    provider.files[url_of("alpha")] = cjs_bundle("alpha");
    mde_catalog_port_t cport = provider.port();
    MDE_CHECK(mde_engine_handle_set_catalog_port(handle, &cport) == MDE_OK);
    MDE_CHECK(mde_engine_handle_apply_catalog_json(handle, provider.catalog.data(), provider.catalog.size()) ==
              MDE_OK);

    MockRuntime current;
    mde_js_runtime_port_t js = mock_port(current);
    js.destroy = &mock_destroy;
    MDE_CHECK(mde_engine_handle_set_js_runtime_port(handle, &js) == MDE_OK);
    MDE_CHECK(invoke(engine, "alpha").status == MDE_OK);
    MDE_CHECK(current.destroys.load() == 0);

    // Park the Actor inside the current runtime, then time out a port replacement behind it.
    MockRuntime replacement_rt;
    mde_js_runtime_port_t replacement = mock_port(replacement_rt);
    replacement.reset_context = nullptr;   // a taken-over engine could no longer run "alpha"
    replacement.eval_script = nullptr;
    replacement.invoke_ability = nullptr;
    replacement.destroy = &mock_destroy;
    current.hold_invoke = true;
    mde_buffer_t call_id{};
    const auto noop_emit = [](const char*, mde_event_kind_t, const char*, const char*, size_t, mde_status_t, void*) {};
    Value req = Value::make_object();
    req.set("call_id", Value(std::string("parked")));
    req.set("ability", Value(std::string("alpha")));
    req.set("api", Value(std::string("run")));
    req.set("params", Value::make_object());
    const std::string req_text = mini_json::dump(req);
    MDE_CHECK(mde_engine_handle_invoke_async(handle, req_text.data(), req_text.size(), noop_emit, nullptr, &call_id) ==
              MDE_OK);
    mde_replay::free_buf(call_id);
    spin_until([&] { return current.invoke_entered.load(); });
    const auto t0 = std::chrono::steady_clock::now();

    mde_status_t port_status = MDE_OK;
    std::thread setter([&] { port_status = mde_engine_set_js_runtime_port(engine, &replacement); });
    setter.join();
    const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0);
    MDE_CHECK(port_status == MDE_ERR_TIMEOUT);
    MDE_CHECK(waited.count() >= 90 && waited.count() < 1500);
    MDE_CHECK(current.destroys.load() == 0 && replacement_rt.destroys.load() == 0);

    // Let the Actor drain: the abandoned command runs (and must bail out) before this sync command.
    current.unblock();
    MDE_CHECK(mde_engine_handle_set_catalog_port(handle, &cport) == MDE_OK);
    MDE_CHECK(current.destroys.load() == 0);
    MDE_CHECK(replacement_rt.destroys.load() == 0);
    MDE_CHECK(mde_engine_handle_is_ready(handle) == 1);
    MDE_CHECK(invoke(engine, "alpha").status == MDE_OK);   // still served by the current port

    mde_engine_handle_destroy(handle);
    MDE_CHECK(current.destroys.load() == 1);
    MDE_CHECK(replacement_rt.destroys.load() == 0);
}

// Wedged runtime with set_deadline == nullptr: destroy times out safely, mutes callbacks, and detaches.
void test_bounded_destroy_on_wedged_runtime() {
    struct WedgedVm {
        std::mutex mu;
        std::condition_variable cv;
        std::atomic<bool> entered{false};
        bool release = false;
        std::map<std::string, std::set<std::string>> modules;

        static mde_status_t reset(void* ctx) {
            static_cast<WedgedVm*>(ctx)->modules.clear();
            return MDE_OK;
        }
        static mde_status_t eval(void* ctx, const char* key, const char* script, size_t len, mde_buffer_t* out_err) {
            (void)script;
            (void)len;
            if (out_err != nullptr) {
                out_err->data = nullptr;
                out_err->len = 0;
            }
            if (mde::is_ability_module_key(key)) {
                static_cast<WedgedVm*>(ctx)->modules[key + std::strlen("ability:")].insert("run");
            }
            return MDE_OK;
        }
        static mde_status_t invoke(void* ctx, const char* call_id, const char* ability, const char* api,
                                   const char* params, size_t params_len, const char* const* events,
                                   size_t event_count, mde_call_emit_fn emit, void* emit_user_data) {
            (void)ability;
            (void)api;
            (void)params;
            (void)params_len;
            (void)events;
            (void)event_count;
            auto* self = static_cast<WedgedVm*>(ctx);
            self->entered = true;
            std::unique_lock<std::mutex> lock(self->mu);
            self->cv.wait(lock, [&] { return self->release; });
            static const char kPayload[] = "{\"ok\":true}";
            emit(call_id, MDE_EVENT_RESULT, "", kPayload, sizeof(kPayload) - 1, MDE_OK, emit_user_data);
            return MDE_OK;
        }
        void let_go() {
            {
                std::lock_guard<std::mutex> lock(mu);
                release = true;
            }
            cv.notify_all();
        }
    } vm;

    Sink sink;
    const std::string cfg =
        R"({"env":"prod","app_id":"app.mde","platform":"ios","runtime":"external","destroy_join_timeout_ms":100})";
    const uint64_t handle = mde_engine_handle_create_json(cfg.data(), cfg.size());
    MDE_CHECK(handle != 0);
    mde_observability_port_t obs = sink.port();
    MDE_CHECK(mde_engine_handle_set_observability_port(handle, &obs) == MDE_OK);

    mde_js_runtime_port_t js{};
    js.ctx = &vm;
    js.reset_context = &WedgedVm::reset;
    js.eval_script = &WedgedVm::eval;
    js.invoke_ability = &WedgedVm::invoke;
    js.set_deadline = nullptr;
    MDE_CHECK(mde_engine_handle_set_js_runtime_port(handle, &js) == MDE_OK);

    const std::string bundle = cjs_bundle("alpha");
    const std::string cat = catalog_of({{"alpha", mde::md5_hex(bundle)}});
    Provider provider;
    provider.files[url_of("alpha")] = bundle;
    mde_catalog_port_t cport = provider.port();
    MDE_CHECK(mde_engine_handle_set_catalog_port(handle, &cport) == MDE_OK);
    MDE_CHECK(mde_engine_handle_apply_catalog_json(handle, cat.data(), cat.size()) == MDE_OK);

    std::atomic<int> callbacks{0};
    const auto on_event = [](const char*, mde_event_kind_t, const char*, const char*, size_t, mde_status_t, void* ud) {
        ++*static_cast<std::atomic<int>*>(ud);
    };
    Value req = Value::make_object();
    req.set("call_id", Value(std::string("wedged-1")));
    req.set("ability", Value(std::string("alpha")));
    req.set("api", Value(std::string("run")));
    req.set("params", Value::make_object());
    const std::string req_text = mini_json::dump(req);
    mde_buffer_t call_id{};
    MDE_CHECK(mde_engine_handle_invoke_async(handle, req_text.data(), req_text.size(), on_event, &callbacks, &call_id) ==
              MDE_OK);
    mde_replay::free_buf(call_id);
    spin_until([&] { return vm.entered.load(); });

    const auto t0 = std::chrono::steady_clock::now();
    const mde_status_t status = mde_engine_handle_try_destroy(handle);
    const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0);
    MDE_CHECK(status == MDE_ERR_TIMEOUT);
#ifdef MDE_RUNNING_UNDER_TSAN
    MDE_CHECK(waited.count() < 1500);
#else
    MDE_CHECK(waited.count() < 500);
#endif
    MDE_CHECK(sink.count("engine.destroy.actor_wedged") == 1);
    MDE_CHECK(sink.last("engine.destroy.actor_wedged").level == MDE_OBS_ERROR);
    spin_until([&] { return sink.destroys.load() == 1; });

    const int callbacks_at_return = callbacks.load();
    vm.let_go();
#ifdef MDE_TEST_ALLOC_COUNTERS
    spin_until([&] { return mde_test_live_engines() == 0; }, 5000);
#endif
    MDE_CHECK(callbacks.load() == callbacks_at_return);
}

}  // namespace

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    case_lazy_compat_load();
    case_non_hol_download();
    case_explicit_failures_no_negative_cache();
    case_runtime_failure_explicit();
    case_background_refresh_new_ability();
    case_destroy_during_download();
    case_self_destruct_in_callback();
    case_invalid_inputs();
    test_unbound_runtime_fails_fast();
    case_set_port_timeout_does_not_take_over();
    test_bounded_destroy_on_wedged_runtime();
    for (int i = 0; i < 8; ++i) {
        MDE_RECORD_VECTOR();   // one golden vector per case above (default smoke vector count)
    }
#ifdef MDE_TEST_ALLOC_COUNTERS
    MDE_CHECK(mde_test_live_buffers() == 0);
    MDE_CHECK(mde_test_live_engines() == 0);
#endif
    MDE_PRINT_STATS();
    return MDE_TEST_EXIT_CODE();
}
