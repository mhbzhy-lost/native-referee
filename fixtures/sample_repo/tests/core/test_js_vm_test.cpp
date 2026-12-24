#include "mde/mde_c_api.h"
#include "mde_check.h"
#include "mini_json.hpp"

#include "../../core/src/mde_internal.hpp"

#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#ifdef MDE_TEST_ALLOC_COUNTERS
extern "C" size_t mde_test_live_buffers(void);
#endif

namespace {

struct Emitted {
    mde_event_kind_t kind;
    std::string name;
    std::string payload;
    mde_status_t status;
};

std::vector<Emitted> g_emitted;
std::string g_host_calls;  // "ability:api:params;" transcript of reverse calls
std::string g_host_sync_reply;
std::vector<std::string> g_async_replies;
bool g_async_inline = true;
mde_host_reply_fn g_saved_reply = nullptr;
void* g_saved_reply_ud = nullptr;
int g_reenter_calls = 0;

void record_emit(const char* call_id, mde_event_kind_t kind, const char* event_name, const char* payload_json,
                 size_t payload_len, mde_status_t status, void* user_data) {
    (void)call_id;
    (void)user_data;
    Emitted item;
    item.kind = kind;
    item.name = (event_name != nullptr) ? event_name : "";
    item.payload = (payload_json != nullptr) ? std::string(payload_json, payload_len) : "";
    item.status = status;
    g_emitted.push_back(item);
}

void note_host_call(const char* ability, const char* api, const char* params_json, size_t params_len) {
    g_host_calls += std::string(ability) + ":" + api + ":" + std::string(params_json, params_len) + ";";
}

mde_status_t mock_host_sync(void* bridge_user_data, const char* ability, const char* api, const char* params_json,
                            size_t params_len, mde_buffer_t* out_envelope_json) {
    (void)bridge_user_data;
    note_host_call(ability, api, params_json, params_len);
    return mde_buffer_copy_bytes(g_host_sync_reply.data(), g_host_sync_reply.size(), out_envelope_json);
}

mde_status_t mock_host_async(void* bridge_user_data, const char* ability, const char* api, const char* params_json,
                             size_t params_len, mde_host_reply_fn on_reply, void* reply_user_data) {
    (void)bridge_user_data;
    note_host_call(ability, api, params_json, params_len);
    if (g_async_inline) {
        for (const auto& reply : g_async_replies) {
            on_reply(reply.data(), reply.size(), reply_user_data);
        }
    } else {
        g_saved_reply = on_reply;
        g_saved_reply_ud = reply_user_data;
    }
    return MDE_OK;
}

void reenter_fn(void* user_data) {
    (void)user_data;
    ++g_reenter_calls;
}

mini_json::Value parse(const std::string& text) {
    mini_json::Value value;
    std::string err;
    MDE_CHECK(mini_json::parse(text, value, err));
    return value;
}

mde_status_t eval(mde_js_runtime_port_t& vm, const std::string& key, const std::string& script, std::string* error) {
    mde_buffer_t err{};
    const mde_status_t st = vm.eval_script(vm.ctx, key.c_str(), script.data(), script.size(), &err);
    if (error != nullptr && err.data != nullptr) {
        *error = std::string(err.data, err.len);
    }
    mde_buffer_free(&err);
    return st;
}

mde_status_t invoke(mde_js_runtime_port_t& vm, const char* ability, const char* api, const char* params,
                    const char* const* events, size_t event_count) {
    return vm.invoke_ability(vm.ctx, "cid-vm", ability, api, params, std::strlen(params), events, event_count,
                             &record_emit, nullptr);
}

const char* kBase = "{\"kind\":\"base\",\"version\":\"1.0.0\"}";
const char* kBaseFail = "{\"kind\":\"base\",\"version\":\"1.0.0\",\"fail\":true}";
const char* kAbility =
    "{\"kind\":\"ability\",\"ability\":\"demo\",\"handlers\":{"
    "\"echo\":{\"mode\":\"sync_result\",\"result\":{\"echo\":\"$params\"}},"
    "\"stream\":{\"mode\":\"async_stream\",\"events\":[{\"name\":\"progress\",\"data\":{\"pct\":50}},"
    "{\"name\":\"custom_tick\",\"data\":{\"k\":1}},{\"name\":\"then\",\"data\":{\"bad\":1}}],"
    "\"result\":{\"done\":true},\"duplicate_result\":true,\"late_event\":{\"name\":\"progress\",\"data\":{\"pct\":99}}},"
    "\"throw_err\":{\"mode\":\"throw\",\"code\":500,\"message\":\"boom\",\"detail\":{\"nested\":{\"reason\":\"x\"}}},"
    "\"cyclic\":{\"mode\":\"non_serializable\"},"
    "\"call_host_sync\":{\"mode\":\"reverse_sync\",\"target_ability\":\"storage\",\"target_api\":\"get\"},"
    "\"call_host_async\":{\"mode\":\"reverse_async\",\"target_ability\":\"net\",\"target_api\":\"watch\"},"
    "\"reenter\":{\"mode\":\"reenter_hook\"}}}";

std::string read_file_all(const std::string& path) {
    std::ifstream ifs(path, std::ios::binary);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

void check_live_buffers_zero() {
#ifdef MDE_TEST_ALLOC_COUNTERS
    MDE_CHECK(mde_test_live_buffers() == 0u);
#endif
}

// The runtime-agnostic envelope helpers: only "ability:*" keys are wrapped, the wrapper text is exact (prefix on
// the script's first line so line numbers survive, newline before the suffix so a trailing comment cannot swallow
// it) and unwrapping is an inverse that passes non-wrapped scripts through untouched.
void check_ability_envelope_helpers() {
    MDE_CHECK(mde::is_ability_module_key("ability:demo"));
    MDE_CHECK(mde::is_ability_module_key("ability:"));
    MDE_CHECK(!mde::is_ability_module_key("base:demo"));
    MDE_CHECK(!mde::is_ability_module_key("helper:demo"));
    MDE_CHECK(!mde::is_ability_module_key("Ability:demo"));
    MDE_CHECK(!mde::is_ability_module_key(nullptr));
    MDE_CHECK(!mde::is_ability_module_key("ability"));

    const std::string script = "var a = 1;\n// tail";
    MDE_CHECK(mde::wrap_ability_script(script) == "(function(module,exports){var a = 1;\n// tail\n})({exports:{}},{});");
    MDE_CHECK(mde::wrap_ability_script("") == "(function(module,exports){\n})({exports:{}},{});");

    const char* inner = nullptr;
    size_t inner_len = 0;
    const std::string wrapped = mde::wrap_ability_script(script);
    MDE_CHECK(mde::unwrap_ability_script(wrapped.data(), wrapped.size(), &inner, &inner_len));
    MDE_CHECK(inner != nullptr && std::string(inner, inner_len) == script);
    MDE_CHECK(!mde::unwrap_ability_script(script.data(), script.size(), &inner, &inner_len));
    MDE_CHECK(inner == script.data() && inner_len == script.size());  // pass-through span, byte-identical
    MDE_CHECK(!mde::unwrap_ability_script(nullptr, 0, &inner, &inner_len) && inner == nullptr && inner_len == 0);
    MDE_CHECK(!mde::unwrap_ability_script(wrapped.data(), wrapped.size() - 1, &inner, &inner_len));  // torn suffix
    MDE_CHECK(!mde::unwrap_ability_script(wrapped.data(), wrapped.size(), nullptr, &inner_len));
}

}  // namespace

// Pins the built-in test VM contract (Spec §4.5): declarative base / ability scripts, every handler
// mode, host-bridge plumbing, microtask draining, eviction safety and the live-callback counter.
int main(int argc, char** argv) {
    std::string vectors_path = "spec/vectors/chassis_smoke_vectors.json";
    if (argc > 1) {
        vectors_path = argv[1];
    }

    mde_js_runtime_port_t vm = mde::make_default_test_vm_port();
    MDE_CHECK(vm.ctx != nullptr && vm.live_callbacks(vm.ctx) == 0u);

    /* ---- eviction before base load is a safe no-op; ability eval requires the base ---- */
    MDE_CHECK(vm.evict_module(vm.ctx, "demo") == MDE_OK);
    std::string error;
    MDE_CHECK(eval(vm, "ability:demo", kAbility, &error) == MDE_ERR_NOT_READY);
    MDE_CHECK(!error.empty());
    MDE_CHECK(eval(vm, "base:b1", "{not json", &error) == MDE_ERR_MALFORMED_JSON);
    check_live_buffers_zero();

    /* ---- failing base leaves the context clean and retryable ---- */
    MDE_CHECK(eval(vm, "base:b1", kBaseFail, &error) == MDE_ERR_JS_EXCEPTION);
    MDE_CHECK(error.find("fail") != std::string::npos);
    MDE_CHECK(eval(vm, "ability:demo", kAbility, &error) == MDE_ERR_NOT_READY);
    MDE_CHECK(eval(vm, "base:b1", kBase, &error) == MDE_OK);
    check_live_buffers_zero();

    /* ---- ability eval + sync_result with "$params" substitution (UTF-8 / emoji safe) ---- */
    MDE_CHECK(eval(vm, "ability:demo", kAbility, &error) == MDE_OK);
    MDE_CHECK(eval(vm, "ability:demo", "{\"kind\":\"ability\",\"handlers\":{}}", &error) != MDE_OK);
    MDE_CHECK(eval(vm, "ability:demo", "{\"kind\":\"widget\"}", &error) != MDE_OK);
    g_emitted.clear();
    MDE_CHECK(invoke(vm, "demo", "echo", "{\"text\":\"hi \\ud83d\\ude80\"}", nullptr, 0) == MDE_OK);
    MDE_CHECK(g_emitted.size() == 1u);
    MDE_CHECK(g_emitted[0].kind == MDE_EVENT_RESULT && g_emitted[0].status == MDE_OK);
    MDE_CHECK(parse(g_emitted[0].payload).as_object()[0].first == "echo");
    MDE_CHECK(parse(g_emitted[0].payload).find("echo")->find("text")->as_string() == "hi \xF0\x9F\x9A\x80");
    MDE_CHECK(vm.live_callbacks(vm.ctx) == 0u);
    MDE_CHECK(invoke(vm, "demo", "no_such_api", "{}", nullptr, 0) == MDE_ERR_NOT_FOUND);
    MDE_CHECK(invoke(vm, "ghost", "echo", "{}", nullptr, 0) == MDE_ERR_NOT_FOUND);
    MDE_CHECK(invoke(vm, "demo", "echo", "{bad", nullptr, 0) == MDE_ERR_MALFORMED_JSON);

    /* ---- async_stream queues microtasks; draining emits in order incl. duplicate result + late event ---- */
    g_emitted.clear();
    const char* explicit_events[] = {"progress"};
    MDE_CHECK(invoke(vm, "demo", "stream", "{}", explicit_events, 1) == MDE_OK);
    MDE_CHECK(g_emitted.empty());
    MDE_CHECK(vm.live_callbacks(vm.ctx) == 6u); /* 3 events + result + duplicate result + late event */
    vm.drain_microtasks(vm.ctx);
    MDE_CHECK(vm.live_callbacks(vm.ctx) == 0u);
    MDE_CHECK(g_emitted.size() == 6u);
    MDE_CHECK(g_emitted[0].kind == MDE_EVENT_NAMED && g_emitted[0].name == "progress");
    MDE_CHECK(g_emitted[1].name == "custom_tick" && g_emitted[2].name == "then");
    MDE_CHECK(g_emitted[3].kind == MDE_EVENT_RESULT && parse(g_emitted[3].payload).find("done")->as_bool());
    MDE_CHECK(g_emitted[4].kind == MDE_EVENT_RESULT);  /* duplicate terminal: bridge must filter */
    MDE_CHECK(g_emitted[5].kind == MDE_EVENT_NAMED && g_emitted[5].name == "progress");
    MDE_CHECK(parse(g_emitted[5].payload).find("pct")->as_int() == 99);

    /* ---- throw / non_serializable ---- */
    g_emitted.clear();
    MDE_CHECK(invoke(vm, "demo", "throw_err", "{}", nullptr, 0) == MDE_OK);
    MDE_CHECK(g_emitted.size() == 1u && g_emitted[0].kind == MDE_EVENT_ERROR);
    MDE_CHECK(g_emitted[0].status == MDE_ERR_JS_EXCEPTION && g_emitted[0].name.empty());
    const mini_json::Value thrown = parse(g_emitted[0].payload);
    MDE_CHECK(thrown.find("code")->as_int() == 500 && thrown.find("message")->as_string() == "boom");
    MDE_CHECK(thrown.find("detail")->find("nested")->find("reason")->as_string() == "x");
    g_emitted.clear();
    MDE_CHECK(invoke(vm, "demo", "cyclic", "{}", nullptr, 0) == MDE_OK);
    MDE_CHECK(g_emitted.size() == 1u && g_emitted[0].kind == MDE_EVENT_RESULT && g_emitted[0].payload == "null");

    /* ---- reverse sync / async: missing bridge -> HOST_BRIDGE; wired bridge -> host envelope wrapped ---- */
    g_emitted.clear();
    MDE_CHECK(invoke(vm, "demo", "call_host_sync", "{\"key\":\"k1\"}", nullptr, 0) == MDE_OK);
    MDE_CHECK(g_emitted.size() == 1u && g_emitted[0].kind == MDE_EVENT_ERROR);
    MDE_CHECK(g_emitted[0].status == MDE_ERR_HOST_BRIDGE);
    g_emitted.clear();
    MDE_CHECK(invoke(vm, "demo", "call_host_async", "{}", nullptr, 0) == MDE_OK);
    MDE_CHECK(g_emitted.size() == 1u && g_emitted[0].kind == MDE_EVENT_ERROR && g_emitted[0].status == MDE_ERR_HOST_BRIDGE);
    MDE_CHECK(vm.live_callbacks(vm.ctx) == 0u);

    vm.set_host_bridge(vm.ctx, &mock_host_sync, &mock_host_async, nullptr);
    g_emitted.clear();
    g_host_sync_reply = "{\"ok\":true,\"data\":{\"val\":\"ok-42\"}}";
    MDE_CHECK(invoke(vm, "demo", "call_host_sync", "{\"key\":\"k1\"}", nullptr, 0) == MDE_OK);
    MDE_CHECK(g_emitted.size() == 1u && g_emitted[0].kind == MDE_EVENT_RESULT);
    MDE_CHECK(parse(g_emitted[0].payload).find("host")->find("ok")->as_bool());
    MDE_CHECK(parse(g_emitted[0].payload).find("host")->find("data")->find("val")->as_string() == "ok-42");
    g_host_sync_reply = "not json";
    g_emitted.clear();
    MDE_CHECK(invoke(vm, "demo", "call_host_sync", "{\"key\":\"k2\"}", nullptr, 0) == MDE_OK);
    MDE_CHECK(g_emitted.size() == 1u && g_emitted[0].kind == MDE_EVENT_RESULT); /* failure travels as data */
    const mini_json::Value bad_host = *parse(g_emitted[0].payload).find("host");
    MDE_CHECK(bad_host.find("ok")->as_bool() == false && bad_host.find("code")->as_int() == 12);
    MDE_CHECK(g_host_calls == "storage:get:{\"key\":\"k1\"};storage:get:{\"key\":\"k2\"};");

    /* ---- reverse async with inline replies: nested data.status_code is not a lifecycle signal ---- */
    g_async_replies = {"{\"status_code\":1,\"type\":\"result\",\"data\":{\"status_code\":99,\"step\":1}}",
                       "{\"status_code\":1,\"type\":\"tick\",\"data\":{\"step\":2}}",
                       "{\"status_code\":99,\"type\":\"finish\",\"data\":null}",
                       "{\"status_code\":1,\"type\":\"late\",\"data\":{\"step\":3}}"};
    g_emitted.clear();
    MDE_CHECK(invoke(vm, "demo", "call_host_async", "{}", nullptr, 0) == MDE_OK);
    MDE_CHECK(g_emitted.size() == 1u && g_emitted[0].kind == MDE_EVENT_RESULT);
    const mini_json::Value received = parse(g_emitted[0].payload);
    MDE_CHECK(received.find("finished")->as_bool() && received.find("received")->as_array().size() == 2u);
    MDE_CHECK(received.find("received")->as_array()[0].find("type")->as_string() == "result");
    MDE_CHECK(received.find("received")->as_array()[1].find("data")->find("step")->as_int() == 2);
    MDE_CHECK(vm.live_callbacks(vm.ctx) == 0u);

    /* ---- reverse async with detached replies: pending callback stays live until FINISH ---- */
    g_async_inline = false;
    g_emitted.clear();
    MDE_CHECK(invoke(vm, "demo", "call_host_async", "{}", nullptr, 0) == MDE_OK);
    MDE_CHECK(g_emitted.empty() && vm.live_callbacks(vm.ctx) == 1u);
    g_saved_reply(g_async_replies[0].data(), g_async_replies[0].size(), g_saved_reply_ud);
    g_saved_reply(g_async_replies[1].data(), g_async_replies[1].size(), g_saved_reply_ud);
    MDE_CHECK(g_emitted.empty() && vm.live_callbacks(vm.ctx) == 1u);
    g_saved_reply(g_async_replies[2].data(), g_async_replies[2].size(), g_saved_reply_ud);
    MDE_CHECK(g_emitted.size() == 1u && g_emitted[0].kind == MDE_EVENT_RESULT && vm.live_callbacks(vm.ctx) == 0u);
    g_saved_reply(g_async_replies[3].data(), g_async_replies[3].size(), g_saved_reply_ud); /* stale: ignored */
    MDE_CHECK(g_emitted.size() == 1u && vm.live_callbacks(vm.ctx) == 0u);
    g_async_inline = true;
    g_async_replies = {"{\"status_code\":0,\"type\":\"none\",\"data\":null}",
                       "{\"status_code\":500,\"type\":\"error\",\"data\":null,\"error_code\":7,\"message\":\"boom\"}"};
    g_emitted.clear();
    MDE_CHECK(invoke(vm, "demo", "call_host_async", "{}", nullptr, 0) == MDE_OK);
    MDE_CHECK(g_emitted.size() == 1u && g_emitted[0].kind == MDE_EVENT_ERROR && g_emitted[0].status == MDE_ERR_HOST_BRIDGE);
    MDE_CHECK(parse(g_emitted[0].payload).find("code")->as_int() == 7 && vm.live_callbacks(vm.ctx) == 0u);

    /* ---- reenter hook ---- */
    mde::test_vm_set_reenter_callback(&vm, &reenter_fn, nullptr);
    g_emitted.clear();
    MDE_CHECK(invoke(vm, "demo", "reenter", "{}", nullptr, 0) == MDE_OK);
    MDE_CHECK(g_reenter_calls == 1 && g_emitted.size() == 1u && g_emitted[0].kind == MDE_EVENT_RESULT);
    MDE_CHECK(parse(g_emitted[0].payload).find("ok")->as_bool());

    /* ---- injection-like ability names are raw strings; eviction removes the module ---- */
    const std::string evil = "a';drop();";
    const std::string evil_script = "{\"kind\":\"ability\",\"ability\":\"" + evil +
                                    "\",\"handlers\":{\"run\":{\"mode\":\"sync_result\",\"result\":{\"ok\":1}}}}";
    MDE_CHECK(eval(vm, "ability:" + evil, evil_script, &error) == MDE_OK);
    g_emitted.clear();
    MDE_CHECK(invoke(vm, evil.c_str(), "run", "{}", nullptr, 0) == MDE_OK && g_emitted.size() == 1u);
    MDE_CHECK(vm.evict_module(vm.ctx, evil.c_str()) == MDE_OK);
    MDE_CHECK(invoke(vm, evil.c_str(), "run", "{}", nullptr, 0) == MDE_ERR_NOT_FOUND);
    MDE_CHECK(vm.evict_module(vm.ctx, "never-loaded") == MDE_OK);

    /* ---- reset_context drops modules, queued microtasks and pending reverse callbacks ---- */
    g_async_inline = false;
    g_emitted.clear();
    MDE_CHECK(invoke(vm, "demo", "call_host_async", "{}", nullptr, 0) == MDE_OK);
    MDE_CHECK(invoke(vm, "demo", "stream", "{}", nullptr, 0) == MDE_OK);
    MDE_CHECK(vm.live_callbacks(vm.ctx) == 7u); /* 1 pending reverse callback + 6 queued microtasks */
    MDE_CHECK(vm.reset_context(vm.ctx) == MDE_OK);
    MDE_CHECK(vm.live_callbacks(vm.ctx) == 0u);
    MDE_CHECK(invoke(vm, "demo", "echo", "{}", nullptr, 0) == MDE_ERR_NOT_FOUND); /* modules gone */
    MDE_CHECK(eval(vm, "ability:demo", kAbility, &error) == MDE_ERR_NOT_READY); /* base gone */
    g_async_inline = true;
    g_saved_reply(g_async_replies[1].data(), g_async_replies[1].size(), g_saved_reply_ud); /* stale after reset */
    MDE_CHECK(g_emitted.empty());
    vm.drain_microtasks(vm.ctx);
    MDE_CHECK(g_emitted.empty());
    check_live_buffers_zero();
    vm.destroy(vm.ctx);
    check_live_buffers_zero();
    MDE_CHECK(mde_test_live_engines() == 0u);

    /* ---- one fresh VM lifecycle per smoke vector ---- */
    std::string raw = read_file_all(vectors_path);
    MDE_CHECK(!raw.empty());
    mini_json::Value root;
    std::string err;
    MDE_CHECK(mini_json::parse(raw, root, err));
    MDE_CHECK(root.is_array());
    if (root.is_array()) {
        for (const auto& item : root.as_array()) {
            (void)item;
            MDE_RECORD_VECTOR();
            mde_js_runtime_port_t fresh = mde::make_default_test_vm_port();
            MDE_CHECK(eval(fresh, "base:b", kBase, nullptr) == MDE_OK);
            MDE_CHECK(eval(fresh, "ability:demo", kAbility, nullptr) == MDE_OK);
            g_emitted.clear();
            MDE_CHECK(invoke(fresh, "demo", "echo", "{\"n\":1}", nullptr, 0) == MDE_OK);
            MDE_CHECK(g_emitted.size() == 1u && g_emitted[0].kind == MDE_EVENT_RESULT);
            MDE_CHECK(invoke(fresh, "demo", "stream", "{}", nullptr, 0) == MDE_OK);
            MDE_CHECK(fresh.live_callbacks(fresh.ctx) == 6u);
            fresh.drain_microtasks(fresh.ctx);
            MDE_CHECK(fresh.live_callbacks(fresh.ctx) == 0u && g_emitted.size() == 7u);
            fresh.destroy(fresh.ctx);
        }
    }
    check_live_buffers_zero();
    check_ability_envelope_helpers();

    MDE_PRINT_STATS();
    return MDE_TEST_EXIT_CODE();
}
