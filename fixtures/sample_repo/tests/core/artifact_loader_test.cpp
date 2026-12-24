// Phase 2C-1 Task 3: MD5 known answers, local disk cache, non-head-of-line-blocking lazy artifact loading.
// A gated `slow` download never delays `fast` calls; one load serves four concurrent callers; the pool never
// exceeds max_concurrent_downloads; transient timeouts retry, the watchdog settles a wedged provider, terminal
// errors never retry, failures are never negatively cached; cancel / destroy / self-destruct during a download
// all join cleanly.
#include "mde/mde_c_api.h"
#include "mde_check.h"
#include "mini_json.hpp"
#include "../shims/phase2a_replay.hpp"

#include "../../core/src/engine_internal.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#ifdef MDE_TEST_ALLOC_COUNTERS
extern "C" size_t mde_test_live_buffers(void);
extern "C" size_t mde_test_live_engines(void);
#endif

namespace {

using mini_json::Value;

constexpr const char* kBaseMd5 = "ff45c1d05c73528e7495abecac0ea040";   // real digest of the reference base DSL

std::string handler(const std::string& ability) {
    return "{\"kind\":\"ability\",\"ability\":\"" + ability +
           "\",\"handlers\":{\"run\":{\"mode\":\"sync_result\",\"result\":{\"ability\":\"" + ability + "\"}}}}";
}

struct Remote {
    std::string ability;
    std::string script;        // inline when non-empty
    std::string local_path;    // "" when unused
    bool need_download = true;
    bool explicit_mode = false;
};

std::string md5_or_placeholder(const std::string& text) {
    return text.empty() ? std::string("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa") : mde::md5_hex(text);
}

// Catalog with the reference base plus one ability per `Remote`; md5 is the real digest of `script` (or of
// the bytes a test will serve) only when the test says so.
std::string catalog_of(const std::vector<Remote>& remotes, const std::map<std::string, std::string>& digests) {
    Value doc;
    std::string err;
    MDE_CHECK(mini_json::parse(mde_replay::make_catalog("1.0.0", kBaseMd5, "", "", ""), doc, err));
    Value pages = *doc.find("pages");
    Value page = pages.as_array()[0];
    Value resources = *page.find("resources");
    for (const Remote& r : remotes) {
        const std::string md5 = digests.count(r.ability) != 0 ? digests.at(r.ability) : md5_or_placeholder(r.script);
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
        artifact.set("md5", Value(md5));
        artifact.set("size", Value(int64_t(10)));
        if (!r.script.empty()) {
            artifact.set("script", Value(r.script));
        }
        if (!r.local_path.empty()) {
            artifact.set("local_path", Value(r.local_path));
            artifact.set("need_download", Value(r.need_download));
        } else if (r.explicit_mode) {
            artifact.set("need_download", Value(false));
        }
        entry.set("artifact", artifact);
        Value meta = Value::make_object();
        meta.set("role", Value(std::string("ability")));
        meta.set("ability_name", Value(r.ability));
        meta.set("semver", Value(std::string("1.0.0")));
        meta.set("min_base_version", Value(std::string("1.0.0")));
        Value api_list = Value::make_array();
        api_list.as_array().push_back(Value(std::string("run")));
        meta.set("apis", api_list);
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

// ---- Mock remote provider -------------------------------------------------------------------------------

struct Provider {
    std::mutex mu;
    std::condition_variable cv;
    std::map<std::string, std::string> files;     // url -> served script ("" -> NOT_READY)
    std::set<std::string> wedged;                  // urls whose load never returns until `release`
    std::map<std::string, int> timeouts_left;      // url -> remaining transient timeouts
    std::map<std::string, mde_status_t> failures;  // url -> terminal status
    std::atomic<int> in_flight{0};
    std::atomic<int> peak{0};
    std::atomic<int> calls{0};
    bool release = false;

    mde_status_t load(const std::string& url, mde_buffer_t* out) {
        ++calls;
        const int now = ++in_flight;
        int peak_now = peak.load();
        while (now > peak_now && !peak.compare_exchange_weak(peak_now, now)) {
        }
        std::unique_lock<std::mutex> lock(mu);
        if (timeouts_left[url] > 0) {
            --timeouts_left[url];
            --in_flight;
            return MDE_ERR_TIMEOUT;
        }
        if (failures.count(url) != 0) {
            --in_flight;
            return failures[url];
        }
        if (wedged.count(url) != 0) {
            cv.wait(lock, [&] { return release; });
        }
        const std::string script = files.count(url) != 0 ? files[url] : "";
        --in_flight;
        if (script.empty()) {
            return MDE_ERR_NOT_READY;
        }
        mde_buffer_copy_bytes(script.data(), script.size(), out);
        return MDE_OK;
    }
    static mde_status_t load_thunk(void* ctx, const char* url, const char* expected_md5, mde_buffer_t* out_script) {
        (void)expected_md5;
        if (out_script == nullptr) {
            return MDE_ERR_INVALID_ARG;
        }
        return static_cast<Provider*>(ctx)->load(url, out_script);
    }
    mde_catalog_port_t port() {
        mde_catalog_port_t out{};
        out.ctx = this;
        out.load_artifact = &load_thunk;
        return out;
    }
};

std::atomic<int> g_events{0};

void collect(const char* call_id, mde_event_kind_t kind, const char* event_name, const char* payload_json,
             size_t payload_len, mde_status_t status, void* user_data) {
    (void)call_id;
    (void)event_name;
    (void)payload_json;
    (void)payload_len;
    (void)status;
    ++*static_cast<std::atomic<int>*>(user_data);
    (void)kind;
}

struct Reply {
    mde_status_t status;
    std::string text;
};

Reply invoke(mde_engine_t* engine, const std::string& ability, uint32_t timeout_ms = 3000) {
    const std::string req = "{\"call_id\":\"c-" + ability + "-" + std::to_string(++g_events) +
                            "\",\"ability\":\"" + ability + "\",\"api\":\"run\",\"params\":{}}";
    mde_buffer_t response{};
    Reply reply{MDE_ERR_INTERNAL, ""};
    reply.status = mde_engine_invoke_sync(engine, req.data(), req.size(), timeout_ms, &response);
    if (response.data != nullptr) {
        reply.text.assign(response.data, response.len);
    }
    mde_replay::free_buf(response);
    return reply;
}

mde_engine_t* make_engine(Provider& provider, const std::vector<Remote>& remotes,
                          const std::map<std::string, std::string>& digests, uint32_t concurrency = 4,
                          uint32_t timeout_ms = 1000, uint32_t retries = 0, bool verify_md5 = false) {
    mde_catalog_port_t port = provider.port();
    mde_engine_config_t raw{};
    raw.env = "prod";
    raw.app_id = "app.mde";
    raw.platform = "ios";
    raw.default_timeout_ms = 3000;
    raw.catalog_port = &port;
    raw.max_concurrent_downloads = concurrency;
    raw.artifact_download_timeout_ms = timeout_ms;
    raw.artifact_max_retries = retries;
    raw.verify_artifact_md5 = verify_md5 ? 1 : 0;
    mde_js_runtime_port_t vm = mde::make_default_test_vm_port();
    raw.js_runtime = &vm;
    mde_engine_t* engine = mde_engine_create(&raw);
    MDE_CHECK(engine != nullptr);
    const std::string catalog = catalog_of(remotes, digests);
    MDE_CHECK(mde_engine_apply_catalog_json(engine, catalog.data(), catalog.size()) == MDE_OK);
    return engine;
}

std::string reason_of(mde_engine_t* engine) {
    mde_buffer_t out{};
    MDE_CHECK(mde_engine_last_fallback_reason(engine, &out) == MDE_OK);
    std::string text = out.data != nullptr ? std::string(out.data, out.len) : "";
    mde_replay::free_buf(out);
    return text;
}

void spin_until(const char* what, const std::function<bool()>& pred, int ms = 3000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (!pred() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    MDE_CHECK(pred());
    (void)what;
}

// ---- Cases ----------------------------------------------------------------------------------------------

void case_md5_known_answers() {
    MDE_CHECK(mde::md5_hex("", 0) == "d41d8cd98f00b204e9800998ecf8427e");
    MDE_CHECK(mde::md5_hex("abc", 3) == "900150983cd24fb0d6963f7d28e17f72");
    MDE_CHECK(mde::md5_hex("message digest", 14) == "f96b697d7cb7938d525a2f31aaf161d0");
    MDE_CHECK(mde::md5_hex(std::string(55, 'a')) == "ef1772b6dff9a122358552954ad0df65");   // 55: one padded block
    MDE_CHECK(mde::md5_hex(std::string(56, 'a')) == "3b0c8ac703f828b04c6c197006d17218");   // 56: two tail blocks
    MDE_CHECK(mde::md5_hex(std::string(64, 'a')) == "014842d480b571495a4a0363793f7367");
}

void case_local_disk_hit_and_md5() {
    const std::string good = handler("local");
    const std::string path = "/tmp/mde_phase2c1_local_good.js";
    { std::ofstream out(path, std::ios::binary); out << good; }
    const std::string bad = "/tmp/mde_phase2c1_local_bad.js";
    { std::ofstream out(bad, std::ios::binary); out << (good + "// tampered"); }
    // Hit: readable + digest matches; the remote provider is never consulted (loaded strictly from disk).
    {
        Provider provider;
        Remote r;
        r.ability = "local";
        r.local_path = path;
        r.need_download = false;
        mde_engine_t* engine = make_engine(provider, {r}, {{"local", mde::md5_hex(good)}}, 4, 1000, 0, true);
        const Reply reply = invoke(engine, "local");
        MDE_CHECK(reply.status == MDE_OK && provider.calls.load() == 0);
        mde_engine_destroy(engine);
    }
    // Derived explicit_delivery_mode (Spec §2.2.1): even with verify_artifact_md5 == false, explicit local_path
    // enforces MD5 integrity fail-closed.
    {
        Provider provider;
        Remote r;
        r.ability = "local";
        r.local_path = bad;
        r.need_download = false;
        mde_engine_t* engine = make_engine(provider, {r}, {{"local", mde::md5_hex(good)}}, 4, 1000, 0, false);
        const Reply reply = invoke(engine, "local");
        MDE_CHECK(reply.status == MDE_ERR_MALFORMED_JSON && provider.calls.load() == 0);
        MDE_CHECK(reason_of(engine) == "artifact_md5_mismatch");
        mde_engine_destroy(engine);
    }
    // Digest mismatch on disk, need_download == false: fail closed, zero eval, explicit reason.
    {
        Provider provider;
        Remote r;
        r.ability = "local";
        r.local_path = bad;
        r.need_download = false;
        mde_engine_t* engine = make_engine(provider, {r}, {{"local", mde::md5_hex(good)}}, 4, 1000, 0, true);
        const Reply reply = invoke(engine, "local");
        MDE_CHECK(reply.status == MDE_ERR_MALFORMED_JSON && provider.calls.load() == 0);
        MDE_CHECK(reason_of(engine) == "artifact_md5_mismatch");
        mde_engine_destroy(engine);
    }
    // Missing file, need_download == false: NOT_READY, explicit reason, zero eval.
    {
        Provider provider;
        Remote r;
        r.ability = "local";
        r.local_path = "/tmp/mde_phase2c1_missing_file.js";
        r.need_download = false;
        mde_engine_t* engine = make_engine(provider, {r}, {{"local", mde::md5_hex(good)}}, 4, 1000, 0, true);
        const Reply missing = invoke(engine, "local");
        MDE_CHECK(missing.status == MDE_ERR_NOT_READY && provider.calls.load() == 0);
        MDE_CHECK(reason_of(engine) == "artifact_local_unreadable");
        mde_engine_destroy(engine);
    }
    // Missing file, need_download == true: falls back to the remote source and succeeds.
    {
        Provider provider;
        provider.files["https://cdn.mde/local.js"] = good;
        Remote r;
        r.ability = "local";
        r.local_path = "/tmp/mde_phase2c1_missing_file.js";
        mde_engine_t* engine = make_engine(provider, {r}, {{"local", mde::md5_hex(good)}}, 4, 1000, 0, true);
        MDE_CHECK(invoke(engine, "local").status == MDE_OK && provider.calls.load() == 1);
        mde_engine_destroy(engine);
    }
    // Inline script with a wrong declared digest (explicit delivery mode): never evaluated.
    {
        Provider provider;
        Remote r;
        r.ability = "local";
        r.script = good;
        r.explicit_mode = true;
        mde_engine_t* engine = make_engine(provider, {r}, {{"local", std::string(32, '0')}}, 4, 1000, 0, false);
        MDE_CHECK(invoke(engine, "local").status == MDE_ERR_MALFORMED_JSON);
        MDE_CHECK(reason_of(engine) == "artifact_md5_mismatch");
        mde_engine_destroy(engine);
    }
    std::remove(path.c_str());
    std::remove(bad.c_str());
    // Wrong JSON types for the optional delivery fields skip the entry (fail-closed at entry level).
    struct BadField {
        std::string original;
        std::string replacement;
        bool declared;   // expected: the entry survives only when every field keeps its type
    };
    const std::string lp = "\"local_path\":\"" + path + "\"";
    const BadField bad_fields[] = {
        {lp, "\"local_path\":5", false},                                  // number instead of string
        {"\"need_download\":true", "\"need_download\":\"yes\"", false},        // string instead of bool
        {"\"need_download\":true", "\"need_download\":false", true},           // control: valid bool
    };
    for (const BadField& bad : bad_fields) {
        Provider provider;
        Remote r;
        r.ability = "local";
        r.local_path = path;
        r.explicit_mode = true;
        mde_catalog_port_t port = provider.port();
        mde_engine_config_t raw{};
        raw.env = "prod";
        raw.app_id = "app.mde";
        raw.platform = "ios";
        raw.default_timeout_ms = 3000;
        raw.catalog_port = &port;
        mde_js_runtime_port_t vm = mde::make_default_test_vm_port();
        raw.js_runtime = &vm;
        mde_engine_t* engine = mde_engine_create(&raw);
        MDE_CHECK(engine != nullptr);
        std::string catalog = catalog_of({r}, {});
        const size_t at = catalog.find(bad.original);
        MDE_CHECK(at != std::string::npos);
        catalog.replace(at, std::string(bad.original).size(), bad.replacement);
        const mde_status_t applied = mde_engine_apply_catalog_json(engine, catalog.data(), catalog.size());
        MDE_CHECK(applied == MDE_OK);
        MDE_CHECK(mde_engine_has_ability(engine, "local") == (bad.declared ? 1 : 0));
        mde_engine_destroy(engine);
    }
}

// ZERO head-of-line blocking: `slow` is wedged inside load_artifact while `fast` is served repeatedly.
void case_non_hol_blocking() {
    Provider provider;
    Remote slow;
    slow.ability = "slow";
    Remote fast;
    fast.ability = "fast";
    mde_engine_t* engine = make_engine(provider, {slow, fast}, {});
    provider.files["https://cdn.mde/slow.js"] = handler("slow");
    provider.files["https://cdn.mde/fast.js"] = handler("fast");
    {
        std::lock_guard<std::mutex> lock(provider.mu);
        provider.wedged.insert("https://cdn.mde/slow.js");
    }
    std::atomic<int> slow_events{0};
    mde_buffer_t call_id{};
    const std::string req = "{\"call_id\":\"slow-1\",\"ability\":\"slow\",\"api\":\"run\",\"params\":{}}";
    MDE_CHECK(mde_engine_invoke_async(engine, req.data(), req.size(), &collect, &slow_events, &call_id) == MDE_OK);
    mde_replay::free_buf(call_id);
    spin_until("slow download started", [&] { return provider.in_flight.load() == 1; });
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 5; ++i) {
        MDE_CHECK(invoke(engine, "fast").status == MDE_OK);
    }
    const auto fast_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    MDE_CHECK(fast_ms < 50);
    MDE_CHECK(slow_events.load() == 0);   // still parked behind the gated download
    {
        std::lock_guard<std::mutex> lock(provider.mu);
        provider.release = true;
    }
    provider.cv.notify_all();
    spin_until("slow settled", [&] { return slow_events.load() == 1; });
    mde_engine_destroy(engine);
}

// Four concurrent callers, one uncached ability: exactly one load_artifact, all four succeed.
void case_single_flight() {
    Provider provider;
    Remote shared;
    shared.ability = "shared";
    mde_engine_t* engine = make_engine(provider, {shared}, {});
    provider.files["https://cdn.mde/shared.js"] = handler("shared");
    {
        std::lock_guard<std::mutex> lock(provider.mu);
        provider.wedged.insert("https://cdn.mde/shared.js");
    }
    std::vector<std::thread> callers;
    std::vector<Reply> replies(4);
    for (int i = 0; i < 4; ++i) {
        callers.emplace_back([&, i] { replies[i] = invoke(engine, "shared"); });
    }
    spin_until("download started", [&] { return provider.calls.load() == 1; });
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    MDE_CHECK(provider.calls.load() == 1);
    {
        std::lock_guard<std::mutex> lock(provider.mu);
        provider.release = true;
    }
    provider.cv.notify_all();
    for (std::thread& caller : callers) {
        caller.join();
    }
    for (const Reply& reply : replies) {
        MDE_CHECK(reply.status == MDE_OK);
    }
    MDE_CHECK(provider.calls.load() == 1 && provider.in_flight.load() == 0);
    mde_engine_destroy(engine);
}

// Six uncached abilities, two workers: never more than two loads in flight, all succeed.
void case_concurrency_bound() {
    Provider provider;
    std::vector<Remote> remotes;
    for (int i = 0; i < 6; ++i) {
        Remote r;
        r.ability = "ab" + std::to_string(i);
        remotes.push_back(r);
        provider.files["https://cdn.mde/" + r.ability + ".js"] = handler(r.ability);
    }
    mde_engine_t* engine = make_engine(provider, remotes, {}, 2);
    std::vector<std::thread> callers;
    std::atomic<int> failures{0};
    for (const Remote& r : remotes) {
        callers.emplace_back([&, r] {
            if (invoke(engine, r.ability).status != MDE_OK) {
                ++failures;
            }
        });
    }
    for (std::thread& caller : callers) {
        caller.join();
    }
    MDE_CHECK(failures.load() == 0);
    MDE_CHECK(provider.peak.load() <= 2 && provider.peak.load() >= 1);
    MDE_CHECK(provider.calls.load() == 6);
    mde_engine_destroy(engine);
}

// Transient timeouts consume the retry budget and then succeed; terminal errors never retry; nothing failed
// or empty is negatively cached; the watchdog settles a provider that never answers.
void case_retry_watchdog_and_caching() {
    const std::string script = handler("retry");
    Provider provider;
    Remote r;
    r.ability = "retry";
    Remote once;
    once.ability = "once";
    Remote bridge;
    bridge.ability = "bridge";
    Remote empty;
    empty.ability = "empty";
    Remote stuck;
    stuck.ability = "stuck";
    mde_engine_t* engine = make_engine(provider, {r, once, bridge, empty, stuck}, {}, 4, 150, 2);
    provider.files["https://cdn.mde/retry.js"] = script;
    provider.files["https://cdn.mde/once.js"] = handler("once");
    provider.failures["https://cdn.mde/bridge.js"] = MDE_ERR_HOST_BRIDGE;
    {
        std::lock_guard<std::mutex> lock(provider.mu);
        provider.timeouts_left["https://cdn.mde/retry.js"] = 2;   // within the budget of 2 retries
        provider.timeouts_left["https://cdn.mde/once.js"] = 5;    // exhausts it
        provider.wedged.insert("https://cdn.mde/stuck.js");
    }
    MDE_CHECK(invoke(engine, "retry").status == MDE_OK);   // 3 attempts: timeout, timeout, ok
    MDE_CHECK(reason_of(engine).empty());
    MDE_CHECK(invoke(engine, "once").status == MDE_ERR_TIMEOUT);
    MDE_CHECK(reason_of(engine) == "artifact_download_timeout");
    {
        std::lock_guard<std::mutex> lock(provider.mu);
        provider.files["https://cdn.mde/once.js"] = handler("once");   // no negative cache: the next call retries fresh
    }
    MDE_CHECK(invoke(engine, "once").status == MDE_OK);    const int before_bridge = provider.calls.load();
    MDE_CHECK(invoke(engine, "bridge").status == MDE_ERR_HOST_BRIDGE);   // terminal: exactly one attempt
    MDE_CHECK(provider.calls.load() == before_bridge + 1);
    MDE_CHECK(invoke(engine, "empty").status == MDE_ERR_NOT_READY);   // empty result: never cached
    provider.files["https://cdn.mde/empty.js"] = handler("empty");
    MDE_CHECK(invoke(engine, "empty").status == MDE_OK);    const int before_stuck = provider.calls.load();
    const Reply stuck_reply = invoke(engine, "stuck", 3000);
    MDE_CHECK(stuck_reply.status == MDE_ERR_TIMEOUT);
    MDE_CHECK(provider.calls.load() == before_stuck + 1 && reason_of(engine) == "artifact_download_timeout");
    {
        std::lock_guard<std::mutex> lock(provider.mu);
        provider.release = true;
    }
    provider.cv.notify_all();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    MDE_CHECK(engine->loader->in_flight() == 0);   // the late real completion was dropped
    mde_engine_destroy(engine);
}

// cancel_call settles the cancelled waiter immediately; its sibling on the same single-flight load succeeds.
void case_cancel_sibling() {
    Provider provider;
    Remote shared;
    shared.ability = "shared";
    mde_engine_t* engine = make_engine(provider, {shared}, {});
    provider.files["https://cdn.mde/shared.js"] = handler("shared");
    {
        std::lock_guard<std::mutex> lock(provider.mu);
        provider.wedged.insert("https://cdn.mde/shared.js");
    }
    std::atomic<int> a_events{0};
    std::atomic<int> b_events{0};
    for (const char* id : {"a", "b"}) {
        const std::string req = std::string("{\"call_id\":\"") + id + "\",\"ability\":\"shared\",\"api\":\"run\",\"params\":{}}";
        mde_buffer_t call_id{};
        MDE_CHECK(mde_engine_invoke_async(engine, req.data(), req.size(), &collect, id[0] == 'a' ? &a_events : &b_events,
                                          &call_id) == MDE_OK);
        mde_replay::free_buf(call_id);
    }
    spin_until("download started", [&] { return provider.in_flight.load() == 1; });
    MDE_CHECK(mde_engine_cancel_call(engine, "a") == MDE_OK);
    spin_until("a settled", [&] { return a_events.load() == 1; });
    MDE_CHECK(b_events.load() == 0 && provider.in_flight.load() == 1);   // the shared download keeps going
    {
        std::lock_guard<std::mutex> lock(provider.mu);
        provider.release = true;
    }
    provider.cv.notify_all();
    spin_until("b settled", [&] { return b_events.load() == 1; });
    mde_engine_destroy(engine);
}

// destroy while a download is wedged, and destroy from inside on_event (self-destruct): both join cleanly.
void case_destroy_during_download() {
    for (int variant = 0; variant < 2; ++variant) {
        Provider provider;
        Remote ability;
        ability.ability = variant == 0 ? "wedged" : "selfdestruct";
        mde_engine_t* engine = make_engine(provider, {ability}, {});
        provider.files["https://cdn.mde/" + ability.ability + ".js"] = handler(ability.ability);
        {
            std::lock_guard<std::mutex> lock(provider.mu);
            if (variant == 0) {
                provider.wedged.insert("https://cdn.mde/wedged.js");
            }
        }
        std::atomic<int> events{0};
        struct Self {
            mde_engine_t* engine;
            std::atomic<int>* events;
        } self{engine, &events};
        const std::string req = "{\"call_id\":\"x\",\"ability\":\"" + ability.ability + "\",\"api\":\"run\",\"params\":{}}";
        mde_buffer_t call_id{};
        const auto on_event = [](const char* call_id, mde_event_kind_t kind, const char* event_name, const char* payload_json,
                                 size_t payload_len, mde_status_t status, void* user_data) {
            auto* s = static_cast<Self*>(user_data);
            ++*s->events;
            (void)call_id;
            (void)kind;
            (void)event_name;
            (void)payload_json;
            (void)payload_len;
            if (s->engine != nullptr) {
                mde_engine_destroy(s->engine);   // from inside on_event: the Actor joins itself
                s->engine = nullptr;
            }
            (void)status;
        };
        MDE_CHECK(mde_engine_invoke_async(engine, req.data(), req.size(), on_event, &self, &call_id) == MDE_OK);
        mde_replay::free_buf(call_id);
        if (variant == 0) {
            spin_until("download started", [&] { return provider.in_flight.load() == 1; });
            std::thread destroyer([&] { mde_engine_destroy(engine); });
            destroyer.detach();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            {
                std::lock_guard<std::mutex> lock(provider.mu);
                provider.release = true;
            }
            provider.cv.notify_all();
            spin_until("destroy joined", [&] { return mde_test_live_engines() == 0; }, 5000);
        } else {
            spin_until("self-destructed", [&] { return mde_test_live_engines() == 0 && events.load() == 1; }, 5000);
        }
    }
    // Variant 2: destroy called from inside load_artifact (running on a loader worker thread) must not
    // self-join or leak the engine.
    {
        struct SelfDestroyProvider {
            std::atomic<mde_engine_t*> engine{nullptr};
            std::atomic<int> called{0};
            static mde_status_t load(void* ctx, const char*, const char*, mde_buffer_t*) {
                auto* self = static_cast<SelfDestroyProvider*>(ctx);
                ++self->called;
                mde_engine_t* e = self->engine.exchange(nullptr);
                if (e != nullptr) {
                    mde_engine_destroy(e);
                }
                return MDE_ERR_NOT_READY;
            }
        } sdp;
        mde_catalog_port_t cport{};
        cport.ctx = &sdp;
        cport.load_artifact = &SelfDestroyProvider::load;
        mde_engine_config_t cfg{};
        cfg.env = "prod";
        cfg.app_id = "app.mde";
        cfg.platform = "ios";
        cfg.app_version = "1.0.0";
        cfg.os_version = "1.0.0";
        cfg.default_timeout_ms = 2000;
        cfg.catalog_port = &cport;
        cfg.max_concurrent_downloads = 2;
        mde_js_runtime_port_t vm = mde::make_default_test_vm_port();
        cfg.js_runtime = &vm;
        mde_engine_t* engine = mde_engine_create(&cfg);
        MDE_CHECK(engine != nullptr);
        sdp.engine.store(engine);
        Remote r;
        r.ability = "boom";
        const std::string cat = catalog_of({r}, {});
        MDE_CHECK(mde_engine_apply_catalog_json(engine, cat.data(), cat.size()) == MDE_OK);
        const std::string req = R"({"call_id":"sd-loader","ability":"boom","api":"run","params":{}})";
        mde_buffer_t cid{};
        const auto noop_emit = [](const char*, mde_event_kind_t, const char*, const char*, size_t, mde_status_t, void*) {};
        MDE_CHECK(mde_engine_invoke_async(engine, req.data(), req.size(), noop_emit, nullptr, &cid) == MDE_OK);
        mde_replay::free_buf(cid);
        spin_until("loader self-destroy completed", [&] { return sdp.called.load() >= 1 && mde_test_live_engines() == 0; }, 5000);
        MDE_CHECK(mde_test_live_engines() == 0);
    }
}

}  // namespace

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    case_md5_known_answers();
    case_local_disk_hit_and_md5();
    case_non_hol_blocking();
    case_single_flight();
    case_concurrency_bound();
    case_retry_watchdog_and_caching();
    case_cancel_sibling();
    case_destroy_during_download();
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
