#import <Foundation/Foundation.h>

#include "mde_jsc_runtime.h"
#include "mde/mde_c_api.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <unistd.h>

#ifdef MDE_TEST_ALLOC_COUNTERS
extern "C" size_t mde_test_live_buffers(void);
extern "C" size_t mde_test_live_engines(void);
#endif

namespace {

void check(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "[JSC-SMOKE] FAIL: %s\n", msg);
        std::exit(1);
    }
}

std::string json_escape(const std::string& raw) {
    NSString* ns = [NSString stringWithUTF8String:raw.c_str()] ?: @"";
    NSData* data = [NSJSONSerialization dataWithJSONObject:@[ns] options:0 error:nullptr];
    std::string arr(static_cast<const char*>(data.bytes), data.length);
    return arr.substr(1, arr.size() - 2);
}

std::string make_catalog(const std::string& ability_script, const std::string& apis_json) {
    const std::string base = "/* jsc base */";
    return std::string("{\"schema_version\":2,\"scope\":{\"env\":\"prod\",\"app_id\":\"app.jsc\",\"platform\":\"ios\"},") +
           "\"bundle_version\":\"1\",\"pages\":[{\"page_id\":\"p1\",\"resources\":[" +
           "{\"delivery_key\":\"base\",\"file_type\":\"js\",\"resource_id\":\"base\",\"priority\":1,\"entries\":[{"
           "\"entry_key\":\"p1:base:js:base:1.0.0:ios\",\"version\":\"1.0.0\","
           "\"artifact\":{\"url\":\"https://cdn.mde/base.js\",\"script\":" + json_escape(base) +
           ",\"md5\":\"0123456789abcdef0123456789abcdef\",\"size\":14},"
           "\"meta\":{\"role\":\"base\",\"semver\":\"1.0.0\"}}]},"
           "{\"delivery_key\":\"calc\",\"file_type\":\"js\",\"resource_id\":\"calc\",\"priority\":1,\"entries\":[{"
           "\"entry_key\":\"p1:calc:js:calc:1.0.0:ios\",\"version\":\"1.0.0\","
           "\"artifact\":{\"url\":\"https://cdn.mde/calc.js\",\"script\":" + json_escape(ability_script) +
           ",\"md5\":\"fedcba9876543210fedcba9876543210\",\"size\":100},"
           "\"meta\":{\"role\":\"ability\",\"ability_name\":\"calc\",\"semver\":\"1.0.0\","
           "\"min_base_version\":\"1.0.0\",\"apis\":" + apis_json + "}}]}]}]}";
}

std::string last_reason(uint64_t handle) {
    mde_buffer_t buf{};
    check(mde_engine_handle_last_fallback_reason(handle, &buf) == MDE_OK, "last_fallback_reason status");
    std::string out = buf.data != nullptr ? std::string(buf.data, buf.len) : "";
    mde_buffer_free(&buf);
    return out;
}

void run_normal() {
    check(mde_has_builtin_quickjs() == 0, "MDE_WITH_BUILTIN_QUICKJS must be 0");

    // 1. Unbound engine fail-fast (omitted "runtime" under QUICKJS=0).
    const char* cfg =
        R"({"env":"prod","app_id":"app.jsc","platform":"ios","compat_bundle_shim":true,"destroy_join_timeout_ms":2000})";
    const uint64_t handle = mde_engine_handle_create_json(cfg, std::strlen(cfg));
    check(handle != 0, "create unbound engine");

    const std::string cjs =
        "module.exports = {\n"
        "  syncEcho: function(p) { return { sum: p.a + p.b, engine: 'jsc' }; },\n"
        "  asyncPromise: function(p) { return Promise.resolve({ doubled: p.n * 2 }); },\n"
        "  hostCall: function(p) { var h = __mde_host_sync('storage', 'get', p); return { fromHost: h }; }\n"
        "};";
    const std::string cat = make_catalog(cjs, "[\"syncEcho\",\"asyncPromise\",\"hostCall\"]");
    check(mde_engine_handle_apply_catalog_json(handle, cat.data(), cat.size()) == MDE_OK, "apply catalog");
    check(mde_engine_handle_is_ready(handle) == 0, "unbound engine is_ready == 0");

    const char* req_sync = R"({"call_id":"s0","ability":"calc","api":"syncEcho","params":{"a":2,"b":5}})";
    mde_buffer_t resp{};
    check(mde_engine_handle_invoke_sync(handle, req_sync, std::strlen(req_sync), 1000, &resp) == MDE_ERR_NOT_READY,
          "unbound invoke_sync fails with MDE_ERR_NOT_READY");
    mde_buffer_free(&resp);
    check(last_reason(handle) == "no_js_runtime_bound", "unbound reason == no_js_runtime_bound");

    // 2. Bind real JavaScriptCore runtime + enable observability pump + execute CJS, Promise .then, reverse host.
    mde_js_runtime_port_t jsc{};
    check(mde_make_jsc_runtime_port(&jsc) == MDE_OK, "create real JSC runtime port");
    check(jsc.set_deadline == nullptr, "JSC port declares set_deadline == nullptr");
    check(mde_engine_handle_set_js_runtime_port(handle, &jsc) == MDE_OK, "bind JSC runtime port");
    check(mde_engine_handle_is_ready(handle) == 1, "engine ready after binding JSC");
    check(mde_engine_handle_pump_enable_observability(handle, 1) == MDE_OK, "enable observability pump");
    check(mde_engine_handle_pump_enable(handle, 1, 0) == MDE_OK, "enable host pump");

    // Trigger one observability event via re-apply.
    check(mde_engine_handle_apply_catalog_json(handle, cat.data(), cat.size()) == MDE_OK, "re-apply catalog");

    // Sync CJS call
    const char* req1 = R"({"call_id":"s1","ability":"calc","api":"syncEcho","params":{"a":17,"b":25}})";
    check(mde_engine_handle_invoke_sync(handle, req1, std::strlen(req1), 1000, &resp) == MDE_OK, "JSC syncEcho OK");
    std::string body1(resp.data, resp.len);
    mde_buffer_free(&resp);
    check(body1.find("\"sum\":42") != std::string::npos && body1.find("\"engine\":\"jsc\"") != std::string::npos,
          "JSC syncEcho computed {sum:42,engine:jsc}");

    // Promise .then call (async via invoke_sync waits for emit from .then)
    const char* req2 = R"({"call_id":"p1","ability":"calc","api":"asyncPromise","params":{"n":21}})";
    check(mde_engine_handle_invoke_sync(handle, req2, std::strlen(req2), 2000, &resp) == MDE_OK,
          "JSC asyncPromise OK");
    std::string body2(resp.data, resp.len);
    mde_buffer_free(&resp);
    check(body2.find("\"doubled\":42") != std::string::npos, "JSC Promise.then settled with {doubled:42}");
    check(jsc.live_callbacks != nullptr && jsc.live_callbacks(jsc.ctx) == 0,
          "Promise settled: live_callbacks == 0 (no leaked onFulfilled/onRejected binding)");

    // Reverse JS -> Host call via Core Duplex Pump
    std::atomic<bool> stop_pump{false};
    std::atomic<bool> saw_obs{false};
    std::atomic<bool> saw_host_sync{false};
    std::thread pumper([&] {
        while (!stop_pump.load()) {
            mde_pump_message_kind_t kind = MDE_PUMP_NONE;
            uint64_t req_id = 0;
            mde_buffer_t payload{};
            if (mde_engine_handle_pump_poll(handle, 20, &kind, &req_id, &payload) != MDE_OK) {
                mde_buffer_free(&payload);
                break;
            }
            std::string text = payload.data != nullptr ? std::string(payload.data, payload.len) : "";
            mde_buffer_free(&payload);
            if (kind == MDE_PUMP_OBSERVABILITY && text.find("catalog.apply") != std::string::npos) {
                saw_obs.store(true);
            } else if (kind == MDE_PUMP_HOST_SYNC) {
                saw_host_sync.store(true);
                const char* reply = R"({"status_code":1,"type":"result","data":{"value":"jsc-host-ok"}})";
                mde_engine_handle_pump_reply_host(handle, req_id, MDE_OK, reply, std::strlen(reply));
            } else if (kind == MDE_PUMP_SHUTDOWN) {
                break;
            }
        }
    });

    const char* req3 = R"({"call_id":"h1","ability":"calc","api":"hostCall","params":{"k":"hello"}})";
    check(mde_engine_handle_invoke_sync(handle, req3, std::strlen(req3), 2000, &resp) == MDE_OK, "JSC hostCall OK");
    std::string body3(resp.data, resp.len);
    mde_buffer_free(&resp);
    check(body3.find("jsc-host-ok") != std::string::npos, "JSC reverse __mde_host_sync round-trip succeeded");

    for (int i = 0; i < 100 && !saw_obs.load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    stop_pump.store(true);
    pumper.join();
    check(saw_host_sync.load(), "saw MDE_PUMP_HOST_SYNC");
    check(saw_obs.load(), "saw MDE_PUMP_OBSERVABILITY catalog.apply");

    // 3. Clean destroy + zero leaks
    check(mde_engine_handle_try_destroy(handle) == MDE_OK, "clean destroy returns MDE_OK");
#ifdef MDE_TEST_ALLOC_COUNTERS
    check(mde_test_live_buffers() == 0, "live_buffers == 0");
    check(mde_test_live_engines() == 0, "live_engines == 0");
#endif
    std::printf("[JSC-SMOKE] PASS normal (unbound fail-fast + CJS + Promise.then + pump host + obs)\n");
}

void run_wedged() {
    const char* cfg =
        R"({"env":"prod","app_id":"app.jsc","platform":"ios","compat_bundle_shim":true,"destroy_join_timeout_ms":200})";
    const uint64_t handle = mde_engine_handle_create_json(cfg, std::strlen(cfg));
    check(handle != 0, "create wedged engine");
    mde_js_runtime_port_t jsc{};
    check(mde_make_jsc_runtime_port(&jsc) == MDE_OK, "create JSC runtime for wedged test");
    check(mde_engine_handle_set_js_runtime_port(handle, &jsc) == MDE_OK, "bind JSC runtime");

    const std::string cjs = "module.exports = { spin: function() { while (true) {} } };";
    const std::string cat = make_catalog(cjs, "[\"spin\"]");
    check(mde_engine_handle_apply_catalog_json(handle, cat.data(), cat.size()) == MDE_OK, "apply wedged catalog");

    const auto noop_emit = [](const char*, mde_event_kind_t, const char*, const char*, size_t, mde_status_t, void*) {};
    const char* req = R"({"call_id":"spin1","ability":"calc","api":"spin","params":{}})";
    mde_buffer_t call_id{};
    check(mde_engine_handle_invoke_async(handle, req, std::strlen(req), noop_emit, nullptr, &call_id) == MDE_OK,
          "start infinite loop");
    mde_buffer_free(&call_id);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    const auto t0 = std::chrono::steady_clock::now();
    const mde_status_t status = mde_engine_handle_try_destroy(handle);
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    check(status == MDE_ERR_TIMEOUT, "wedged JSC destroy returns MDE_ERR_TIMEOUT");
    check(elapsed < 1000, "wedged JSC destroy returns within budget");
    std::printf("[JSC-SMOKE] PASS wedged (MDE_ERR_TIMEOUT in %lldms)\n", static_cast<long long>(elapsed));
    std::fflush(stdout);
    _exit(0);  // Detached infinite-loop JSC thread cannot be interrupted externally.
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "wedged") == 0) {
        run_wedged();
        return 0;
    }
    run_normal();
    return 0;
}
