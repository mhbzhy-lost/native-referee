// Phase 2B Task 2: built-in QuickJS runtime lifecycle -- port creation + bounds-checked limits, ES2020 eval
// with module_key as the script name, __mdeRegister, exception capture {name,message,stack}, evict_module +
// JS_RunGC, memory / stack limits without crashing, reset_context, reverse bridge basics and the engine's
// "runtime": "quickjs" wiring. Runtime-adaptive: the OFF build only exercises the MDE_ERR_NOT_READY contract.
#include "mde/mde_c_api.h"
#include "mde_check.h"
#include "mini_json.hpp"

#include "../../core/src/mde_internal.hpp"

#include <cstdint>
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
std::string g_host_calls;  // "sync ability:api:params;" / "async ability:api:params;" transcript of reverse calls
std::string g_sync_reply;  // envelope the mock host answers with
bool g_async_inline = true;
mde_host_reply_fn g_deferred_reply = nullptr;  // mock async host parks its reply here when not inline
void* g_deferred_reply_ud = nullptr;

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

mde_status_t mock_host_sync(void* bridge_user_data, const char* ability, const char* api, const char* params_json,
                            size_t params_len, mde_buffer_t* out_envelope_json) {
    (void)bridge_user_data;
    g_host_calls += "sync " + std::string(ability) + ":" + api + ":" + std::string(params_json, params_len) + ";";
    return mde_buffer_copy_bytes(g_sync_reply.data(), g_sync_reply.size(), out_envelope_json);
}

mde_status_t mock_host_async(void* bridge_user_data, const char* ability, const char* api, const char* params_json,
                             size_t params_len, mde_host_reply_fn on_reply, void* reply_user_data) {
    (void)bridge_user_data;
    g_host_calls += "async " + std::string(ability) + ":" + api + ":" + std::string(params_json, params_len) + ";";
    if (g_async_inline) {
        on_reply(g_sync_reply.data(), g_sync_reply.size(), reply_user_data);
    } else {
        g_deferred_reply = on_reply;
        g_deferred_reply_ud = reply_user_data;
    }
    return MDE_OK;
}

mini_json::Value parse(const std::string& text) {
    mini_json::Value value;
    std::string err;
    MDE_CHECK(mini_json::parse(text, value, err));
    return value;
}

void check_live_buffers_zero() {
#ifdef MDE_TEST_ALLOC_COUNTERS
    MDE_CHECK(mde_test_live_buffers() == 0u);
#endif
}

mde_status_t eval(const mde_js_runtime_port_t& port, const char* key, const std::string& script,
                  std::string* out_error) {
    mde_buffer_t err{};
    const mde_status_t status = port.eval_script(port.ctx, key, script.data(), script.size(), &err);
    if (out_error != nullptr) {
        *out_error = err.data != nullptr ? std::string(err.data, err.len) : std::string();
    }
    mde_buffer_free(&err);
    return status;
}

// Evaluates a script that must throw and returns its {name,message,stack} detail.
mini_json::Value eval_throws(const mde_js_runtime_port_t& port, const char* key, const std::string& script) {
    std::string err;
    MDE_CHECK(eval(port, key, script, &err) == MDE_ERR_JS_EXCEPTION);
    MDE_CHECK(!err.empty());
    const mini_json::Value detail = parse(err);
    MDE_CHECK(detail.is_object() && detail.find("name") != nullptr && detail.find("message") != nullptr &&
              detail.find("stack") != nullptr);
    return detail;
}

mde_status_t invoke(const mde_js_runtime_port_t& port, const char* ability, const char* api, const char* params) {
    g_emitted.clear();
    return port.invoke_ability(port.ctx, "call-1", ability, api, params, std::strlen(params), nullptr, 0,
                               &record_emit, nullptr);
}

mde_quickjs_options_t make_opts(size_t memory, size_t stack, size_t gc, uint32_t microtasks) {
    mde_quickjs_options_t opts{};
    opts.memory_limit_bytes = memory;
    opts.max_stack_size_bytes = stack;
    opts.gc_threshold_bytes = gc;
    opts.max_microtasks = microtasks;
    return opts;
}

std::string read_file_all(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

mde_engine_t* create_engine(const char* config_json) {
    return mde_engine_create_json(config_json, std::strlen(config_json));
}

// ---- ON build cases --------------------------------------------------------------------------

void case_port_creation_and_limits() {
    MDE_CHECK(mde_has_builtin_quickjs() == 1);
    mde_js_runtime_port_t port{};
    MDE_CHECK(mde_make_quickjs_runtime_port(nullptr, nullptr) == MDE_ERR_INVALID_ARG);

    /* Out-of-bounds overrides are rejected and leave the port zero-filled (sentinel bytes are cleared). */
    const mde_quickjs_options_t bad[] = {
        make_opts(1, 0, 0, 0),                     /* memory_limit_bytes below the boot minimum */
        make_opts(1ull << 40, 0, 0, 0),            /* memory_limit_bytes above the cap */
        make_opts(0, 1, 0, 0),                     /* max_stack_size_bytes below the minimum */
        make_opts(0, 1ull << 40, 0, 0),            /* max_stack_size_bytes above the cap */
        make_opts(0, 0, 1, 0),                     /* gc_threshold_bytes below the minimum */
        make_opts(0, 0, 1ull << 40, 0),            /* gc_threshold_bytes above the cap */
        make_opts(0, 0, 0, 0xFFFFFFFFu),           /* max_microtasks above the cap */
    };
    const mde_js_runtime_port_t zero{};
    for (const mde_quickjs_options_t& opts : bad) {
        std::memset(&port, 0xA5, sizeof(port));
        MDE_CHECK(mde_make_quickjs_runtime_port(&opts, &port) == MDE_ERR_INVALID_ARG);
        MDE_CHECK(std::memcmp(&port, &zero, sizeof(port)) == 0);
    }
    check_live_buffers_zero();

    /* Default limits (opts == NULL) and every hook populated. */
    MDE_CHECK(mde_make_quickjs_runtime_port(nullptr, &port) == MDE_OK);
    MDE_CHECK(port.ctx != nullptr);
    MDE_CHECK(port.reset_context != nullptr && port.eval_script != nullptr && port.evict_module != nullptr &&
              port.invoke_ability != nullptr && port.set_host_bridge != nullptr && port.drain_microtasks != nullptr &&
              port.live_callbacks != nullptr && port.destroy != nullptr);
    MDE_CHECK(port.live_callbacks(port.ctx) == 0u);

    /* Argument contract. */
    MDE_CHECK(port.eval_script(port.ctx, nullptr, "1", 1, nullptr) == MDE_ERR_INVALID_ARG);
    MDE_CHECK(port.eval_script(port.ctx, "k", nullptr, 3, nullptr) == MDE_ERR_INVALID_ARG);
    mde_buffer_t err{};
    MDE_CHECK(port.eval_script(port.ctx, "k", nullptr, 0, &err) == MDE_OK && err.data == nullptr && err.len == 0);
    MDE_CHECK(port.evict_module(port.ctx, nullptr) == MDE_ERR_INVALID_ARG);
    MDE_CHECK(port.evict_module(port.ctx, "never-loaded") == MDE_OK);  /* eviction of an unknown module is a no-op */
    MDE_CHECK(port.invoke_ability(port.ctx, nullptr, "a", "b", "{}", 2, nullptr, 0, &record_emit, nullptr) ==
              MDE_ERR_INVALID_ARG);
    MDE_CHECK(port.invoke_ability(port.ctx, "c", nullptr, "b", "{}", 2, nullptr, 0, &record_emit, nullptr) ==
              MDE_ERR_INVALID_ARG);
    MDE_CHECK(port.invoke_ability(port.ctx, "c", "a", nullptr, "{}", 2, nullptr, 0, &record_emit, nullptr) ==
              MDE_ERR_INVALID_ARG);
    MDE_CHECK(port.invoke_ability(port.ctx, "c", "a", "b", "{}", 2, nullptr, 0, nullptr, nullptr) ==
              MDE_ERR_INVALID_ARG);
    port.drain_microtasks(port.ctx);  /* no jobs pending: no-op */
    MDE_CHECK(invoke(port, "ghost", "x", "{}") == MDE_ERR_NOT_FOUND && g_emitted.empty());
    port.destroy(port.ctx);
    check_live_buffers_zero();

    /* Vector-shaped overrides (the values the engine accepts too). */
    const mde_quickjs_options_t opts = make_opts(2u << 20, 256u << 10, 256u << 10, 16);
    mde_js_runtime_port_t limited{};
    MDE_CHECK(mde_make_quickjs_runtime_port(&opts, &limited) == MDE_OK);
    MDE_CHECK(eval(limited, "probe", "globalThis.ok = 1;", nullptr) == MDE_OK);
    limited.destroy(limited.ctx);
    check_live_buffers_zero();
}

void case_es2020_eval() {
    mde_js_runtime_port_t port{};
    MDE_CHECK(mde_make_quickjs_runtime_port(nullptr, &port) == MDE_OK);
    /* Optional chaining, nullish coalescing, BigInt, private class fields, async generators + for await,
     * matchAll, fromEntries, spread, flat: the ES2020 surface the module scripts rely on. */
    const std::string es2020 =
        "class Counter {\n"
        "  #n = 0;\n"
        "  bump(by = 1) { this.#n += by; return this.#n; }\n"
        "  get n() { return this.#n; }\n"
        "  static async *gen() { yield* [1, 2]; }\n"
        "}\n"
        "const pick = (o, k, d) => o?.[k] ?? d;\n"
        "globalThis.__probe = {\n"
        "  pick: pick({}, 'x', 'dflt'),\n"
        "  n: new Counter().bump(2),\n"
        "  big: (2n ** 64n).toString(),\n"
        "  all: Object.fromEntries([['a', 1], ...Object.entries({ b: 2 })]),\n"
        "  matched: [...'a1b2'.matchAll(/[a-z](\\d)/g)].map(m => m[0]).join(','),\n"
        "  settled: typeof Promise.allSettled,\n"
        "  asyncIter: typeof Symbol.asyncIterator,\n"
        "  flat: [1, [2, [3]]].flat(Infinity).length,\n"
        "};\n"
        "(async () => { globalThis.__iterations = 0; for await (const v of Counter.gen()) globalThis.__iterations += v; })();\n";
    MDE_CHECK(eval(port, "ability:es2020", es2020, nullptr) == MDE_OK);
    MDE_CHECK(eval(port, "ability:es2020-check", R"JS(
if (__probe.pick !== 'dflt' || __probe.n !== 2 || __probe.big !== '18446744073709551616' ||
    __probe.all.b !== 2 || __probe.matched !== 'a1,b2' || __probe.settled !== 'function' ||
    __probe.asyncIter !== 'symbol' || __probe.flat !== 3) {
  throw new Error('probe mismatch: ' + JSON.stringify(__probe));
}
globalThis.__es2020 = true;
)JS", nullptr) == MDE_OK);
    /* The for-await loop is a chain of microtask jobs: drain_microtasks runs it to completion. */
    port.drain_microtasks(port.ctx);
    MDE_CHECK(eval(port, "ability:es2020-drain",
                   "if (globalThis.__iterations !== 3) throw new Error('iterations=' + globalThis.__iterations);",
                   nullptr) == MDE_OK);

    /* module_key is the script name in backtraces. */
    const mini_json::Value detail = eval_throws(port, "helper:missing", "notDefined + 1;\n");
    MDE_CHECK(detail.find("stack")->as_string().find("(helper:missing:1:1)") != std::string::npos);
    /* out_error may be omitted. */
    MDE_CHECK(eval(port, "helper:missing", "notDefined + 1;", nullptr) == MDE_ERR_JS_EXCEPTION);
    MDE_CHECK(eval(port, "ability:after", "globalThis.__after = 1;", nullptr) == MDE_OK);
    port.destroy(port.ctx);
    check_live_buffers_zero();
}

void case_register_and_invoke() {
    mde_js_runtime_port_t port{};
    MDE_CHECK(mde_make_quickjs_runtime_port(nullptr, &port) == MDE_OK);
    MDE_CHECK(eval(port, "ability:demo", R"JS(
__mdeRegister('demo', {
  echo: (params, events) => ({ echo: params.text }),
  stream: (params, events) => { events.emit('progress', { n: params.n }); events.emit('done', null); return { done: true }; },
  fail: () => { throw new RangeError('boom'); },
  badEmit: (params, events) => { events.emit(42, {}); },
  deferred: () => Promise.resolve(1),
});
if (Object.getPrototypeOf(__mdeModules) !== null || Object.getPrototypeOf(__mdeModules.demo) !== null) {
  throw new Error('registry must stay null-prototype');
}
if (Object.keys(__mdeModules.demo).join(',') !== 'echo,stream,fail,badEmit,deferred') {
  throw new Error('handlers not registered: ' + Object.keys(__mdeModules.demo).join(','));
}
)JS", nullptr) == MDE_OK);

    /* Sync handler: returned value is the RESULT payload (UTF-8 safe). */
    MDE_CHECK(invoke(port, "demo", "echo", "{\"text\":\"h\\u00e9llo \\ud83d\\ude80\"}") == MDE_OK);
    MDE_CHECK(g_emitted.size() == 1u && g_emitted[0].kind == MDE_EVENT_RESULT && g_emitted[0].status == MDE_OK);
    MDE_CHECK(g_emitted[0].name.empty());
    MDE_CHECK(parse(g_emitted[0].payload).find("echo")->as_string() == "h\xC3\xA9llo \xF0\x9F\x9A\x80");

    /* events.emit -> named events in order, before the RESULT. */
    MDE_CHECK(invoke(port, "demo", "stream", "{\"n\":1}") == MDE_OK);
    MDE_CHECK(g_emitted.size() == 3u);
    MDE_CHECK(g_emitted[0].kind == MDE_EVENT_NAMED && g_emitted[0].name == "progress" && g_emitted[0].payload == "{\"n\":1}");
    MDE_CHECK(g_emitted[1].kind == MDE_EVENT_NAMED && g_emitted[1].name == "done" && g_emitted[1].payload == "null");
    MDE_CHECK(g_emitted[2].kind == MDE_EVENT_RESULT && g_emitted[2].payload == "{\"done\":true}");

    /* Thrown Error -> ERROR event {code,message,detail}. */
    MDE_CHECK(invoke(port, "demo", "fail", "{}") == MDE_OK);
    MDE_CHECK(g_emitted.size() == 1u && g_emitted[0].kind == MDE_EVENT_ERROR && g_emitted[0].status == MDE_ERR_JS_EXCEPTION);
    mini_json::Value error = parse(g_emitted[0].payload);
    MDE_CHECK(error.find("code")->as_int() == 10 && error.find("message")->as_string() == "JS exception");
    MDE_CHECK(error.find("detail")->find("name")->as_string() == "RangeError");
    MDE_CHECK(error.find("detail")->find("message")->as_string() == "boom");
    MDE_CHECK(error.find("detail")->find("stack")->as_string().find("(ability:demo:") != std::string::npos);

    /* events.emit argument errors surface as a TypeError on the call. */
    MDE_CHECK(invoke(port, "demo", "badEmit", "{}") == MDE_OK);
    MDE_CHECK(g_emitted.size() == 1u && g_emitted[0].kind == MDE_EVENT_ERROR);
    error = parse(g_emitted[0].payload);
    MDE_CHECK(error.find("detail")->find("name")->as_string() == "TypeError");

    /* Promise results settle inside the bounded drain that follows invoke_ability (Task 3). */
    MDE_CHECK(invoke(port, "demo", "deferred", "{}") == MDE_OK && g_emitted.empty());
    port.drain_microtasks(port.ctx);
    MDE_CHECK(g_emitted.size() == 1u && g_emitted[0].kind == MDE_EVENT_RESULT && g_emitted[0].payload == "1");

    /* Lookup / argument failures answer with a status and emit nothing. */
    MDE_CHECK(invoke(port, "demo", "missing", "{}") == MDE_ERR_NOT_FOUND && g_emitted.empty());
    MDE_CHECK(invoke(port, "ghost", "echo", "{}") == MDE_ERR_NOT_FOUND && g_emitted.empty());
    MDE_CHECK(invoke(port, "demo", "echo", "{bad") == MDE_ERR_MALFORMED_JSON && g_emitted.empty());
    MDE_CHECK(port.live_callbacks(port.ctx) == 0u);

    /* __mdeRegister argument contract. */
    MDE_CHECK(eval_throws(port, "k", "__mdeRegister(42, {});").find("name")->as_string() == "TypeError");
    MDE_CHECK(eval_throws(port, "k", "__mdeRegister('x');").find("name")->as_string() == "TypeError");
    MDE_CHECK(eval_throws(port, "k", "__mdeRegister('x', null);").find("name")->as_string() == "TypeError");

    /* Direct registry assignment works too. */
    MDE_CHECK(eval(port, "ability:direct", "__mdeModules['direct'] = { ping: () => 'pong' };", nullptr) == MDE_OK);
    MDE_CHECK(invoke(port, "direct", "ping", "{}") == MDE_OK && g_emitted[0].kind == MDE_EVENT_RESULT && g_emitted[0].payload == "\"pong\"");
    port.destroy(port.ctx);
    check_live_buffers_zero();
}

void case_exception_capture() {
    mde_js_runtime_port_t port{};
    MDE_CHECK(mde_make_quickjs_runtime_port(nullptr, &port) == MDE_OK);
    /* Frozen Phase 2B shapes (qjs_exception_capture): SyntaxError from the parser, ReferenceError at run time. */
    mini_json::Value detail = eval_throws(port, "helper:broken", "const = ;\n");
    MDE_CHECK(detail.find("name")->as_string() == "SyntaxError");
    MDE_CHECK(detail.find("message")->as_string() == "variable name expected");
    MDE_CHECK(detail.find("stack")->as_string() == "    at helper:broken:1:7\n");
    detail = eval_throws(port, "helper:missing", "notDefined + 1;\n");
    MDE_CHECK(detail.find("name")->as_string() == "ReferenceError");
    MDE_CHECK(detail.find("message")->as_string() == "'notDefined' is not defined");
    MDE_CHECK(detail.find("stack")->as_string() == "    at <eval> (helper:missing:1:1)\n");

    /* Handler exceptions carry the handler frame; non-Error throws are wrapped as "Throw" with a null stack. */
    MDE_CHECK(eval(port, "ability:exc", R"JS(__mdeModules["exc"] = {
  type: (params, events) => {
    const obj = null;
    return obj.prop;
  },
  custom: (params, events) => {
    throw new RangeError("out of range");
  },
  plain: (params, events) => {
    throw { code: 42, reason: "plain" };
  },
};
)JS", nullptr) == MDE_OK);
    MDE_CHECK(invoke(port, "exc", "type", "{}") == MDE_OK);
    MDE_CHECK(g_emitted.size() == 1u && g_emitted[0].kind == MDE_EVENT_ERROR);
    detail = *parse(g_emitted[0].payload).find("detail");
    MDE_CHECK(detail.find("name")->as_string() == "TypeError");
    MDE_CHECK(detail.find("message")->as_string() == "cannot read property 'prop' of null");
    MDE_CHECK(detail.find("stack")->as_string() == "    at type (ability:exc:4:15)\n");
    MDE_CHECK(invoke(port, "exc", "custom", "{}") == MDE_OK);
    detail = *parse(g_emitted[0].payload).find("detail");
    MDE_CHECK(detail.find("name")->as_string() == "RangeError" && detail.find("message")->as_string() == "out of range");
    MDE_CHECK(detail.find("stack")->as_string().find("at custom (ability:exc:7:") != std::string::npos);
    MDE_CHECK(invoke(port, "exc", "plain", "{}") == MDE_OK);
    MDE_CHECK(g_emitted[0].kind == MDE_EVENT_ERROR);
    detail = *parse(g_emitted[0].payload).find("detail");
    MDE_CHECK(mini_json::dump(detail) == "{\"name\":\"Throw\",\"message\":{\"code\":42,\"reason\":\"plain\"},\"stack\":null}");

    /* Every kind of thrown value is serialised (or nulled) without crashing. */
    detail = eval_throws(port, "k", "throw 'str';");
    MDE_CHECK(mini_json::dump(detail) == "{\"name\":\"Throw\",\"message\":\"str\",\"stack\":null}");
    detail = eval_throws(port, "k", "throw 42;");
    MDE_CHECK(mini_json::dump(detail) == "{\"name\":\"Throw\",\"message\":42,\"stack\":null}");
    detail = eval_throws(port, "k", "throw [1, { a: 2 }];");
    MDE_CHECK(mini_json::dump(detail) == "{\"name\":\"Throw\",\"message\":[1,{\"a\":2}],\"stack\":null}");
    detail = eval_throws(port, "k", "throw undefined;");
    MDE_CHECK(mini_json::dump(detail) == "{\"name\":\"Throw\",\"message\":null,\"stack\":null}");
    detail = eval_throws(port, "k", "throw 1n;");  /* BigInt is not JSON serialisable */
    MDE_CHECK(mini_json::dump(detail) == "{\"name\":\"Throw\",\"message\":null,\"stack\":null}");
    detail = eval_throws(port, "k", "{ const c = {}; c.self = c; throw c; }");  /* circular */
    MDE_CHECK(mini_json::dump(detail) == "{\"name\":\"Throw\",\"message\":null,\"stack\":null}");

    /* Error subclasses keep their name; overridden name / message / stack properties win. */
    detail = eval_throws(port, "k", "throw new TypeError('t');");
    MDE_CHECK(detail.find("name")->as_string() == "TypeError" && detail.find("message")->as_string() == "t");
    detail = eval_throws(port, "k", "throw new EvalError('e');");
    MDE_CHECK(detail.find("name")->as_string() == "EvalError");
    detail = eval_throws(port, "k", "{ const e = new Error('m'); e.name = 'Custom'; e.stack = 'S'; throw e; }");
    MDE_CHECK(detail.find("name")->as_string() == "Custom" && detail.find("message")->as_string() == "m" &&
              detail.find("stack")->as_string() == "S");
    detail = eval_throws(port, "k", "{ const e = new Error('m'); e.stack = 42; throw e; }");  /* non-string stack -> null */
    MDE_CHECK(detail.find("stack")->is_null());
    /* out_error receives the exact JSON and the context keeps working afterwards. */
    std::string err;
    MDE_CHECK(eval(port, "helper:missing", "notDefined + 1;\n", &err) == MDE_ERR_JS_EXCEPTION);
    std::string parse_error;
    MDE_CHECK(mini_json::parse(err, detail, parse_error) && parse_error.empty());
    MDE_CHECK(detail.find("name")->as_string() == "ReferenceError");
    MDE_CHECK(eval(port, "k", "globalThis.__still_alive = 1;", nullptr) == MDE_OK);
    port.destroy(port.ctx);
    check_live_buffers_zero();
}

void case_evict_and_gc() {
    mde_js_runtime_port_t port{};
    MDE_CHECK(mde_make_quickjs_runtime_port(nullptr, &port) == MDE_OK);
    /* The module keeps its state alive through a closure + self reference; a WeakRef observes collection. */
    MDE_CHECK(eval(port, "ability:counter", R"JS(
(() => {
  const state = { hits: 0 };
  const mod = { hits: () => { state.hits += 1; return state.hits; } };
  mod.self = state;
  __mdeModules['counter'] = mod;
  globalThis.__old = new WeakRef(state);
})();
)JS", nullptr) == MDE_OK);
    MDE_CHECK(invoke(port, "counter", "hits", "{}") == MDE_OK && g_emitted[0].payload == "1");
    MDE_CHECK(invoke(port, "counter", "hits", "{}") == MDE_OK && g_emitted[0].payload == "2");
    /* evict_module = JS_NewAtom + JS_DeleteProperty + JS_RunGC. */
    MDE_CHECK(port.evict_module(port.ctx, "counter") == MDE_OK);
    MDE_CHECK(invoke(port, "counter", "hits", "{}") == MDE_ERR_NOT_FOUND);
    MDE_CHECK(eval(port, "ability:counter-gc", R"JS(
if ('counter' in __mdeModules) throw new Error('module still registered');
if (Object.keys(__mdeModules).length !== 0) throw new Error('registry not empty');
if (__old.deref() !== undefined) throw new Error('evicted module survived GC');
)JS", nullptr) == MDE_OK);
    /* Other modules are untouched by an eviction; a reload starts from fresh state. */
    MDE_CHECK(eval(port, "ability:other", "__mdeModules['other'] = { v: () => 7 };", nullptr) == MDE_OK);
    MDE_CHECK(eval(port, "ability:counter", R"JS(
(() => {
  const state = { hits: 0 };
  __mdeModules['counter'] = { hits: () => { state.hits += 1; return state.hits; } };
})();
)JS", nullptr) == MDE_OK);
    MDE_CHECK(port.evict_module(port.ctx, "missing") == MDE_OK);
    MDE_CHECK(invoke(port, "counter", "hits", "{}") == MDE_OK && g_emitted[0].payload == "1");
    MDE_CHECK(invoke(port, "other", "v", "{}") == MDE_OK && g_emitted[0].payload == "7");
    /* Evicting every module and churning GC leaves the context usable. */
    MDE_CHECK(port.evict_module(port.ctx, "counter") == MDE_OK && port.evict_module(port.ctx, "other") == MDE_OK);
    MDE_CHECK(eval(port, "ability:churn", "for (let i = 0; i < 50; i++) { const junk = []; for (let j = 0; j < 2000; j++) junk.push({ j, s: 'x' + j }); } globalThis.__churned = 1;", nullptr) == MDE_OK);
    MDE_CHECK(eval(port, "ability:churn-check", "if (__churned !== 1 || Object.keys(__mdeModules).length !== 0) throw new Error('post-GC state');", nullptr) == MDE_OK);
    port.destroy(port.ctx);
    check_live_buffers_zero();
}

void case_limits_no_crash() {
    const std::string recursion = "function recurse(n) { return n <= 0 ? 0 : 1 + recurse(n - 1); }\nglobalThis.__depth = recurse(1e6);\n";
    const std::string allocation = "const parts = [];\nfor (;;) parts.push('x'.repeat(1 << 16));\n";

    mde_quickjs_options_t opts = make_opts(2u << 20, 256u << 10, 256u << 10, 64);
    mde_js_runtime_port_t port{};
    MDE_CHECK(mde_make_quickjs_runtime_port(&opts, &port) == MDE_OK);
    /* JS_SetMaxStackSize: runaway recursion becomes InternalError instead of a native stack overflow. */
    mini_json::Value detail = eval_throws(port, "ability:limits", recursion);
    MDE_CHECK(detail.find("name")->as_string() == "InternalError" && detail.find("message")->as_string() == "stack overflow");
    MDE_CHECK(detail.find("stack")->as_string().find("recurse (ability:limits:1:") != std::string::npos);
    /* JS_SetGCThreshold + JS_SetMemoryLimit: unbounded allocation becomes InternalError. */
    detail = eval_throws(port, "ability:limits", allocation);
    MDE_CHECK(detail.find("name")->as_string() == "InternalError" && detail.find("message")->as_string() == "out of memory");
    /* No crash: the context keeps answering after both limits fired. */
    MDE_CHECK(eval(port, "ability:limits-after", "if (typeof __depth !== 'undefined') throw new Error('recursion completed');\nglobalThis.__after = [1, 2, 3].map(x => x * 2).join('-');", nullptr) == MDE_OK);
    MDE_CHECK(eval(port, "ability:limits-check", "if (__after !== '2-4-6') throw new Error('__after=' + __after);", nullptr) == MDE_OK);
    MDE_CHECK(invoke(port, "limits", "x", "{}") == MDE_ERR_NOT_FOUND);
    MDE_CHECK(port.reset_context(port.ctx) == MDE_OK);
    MDE_CHECK(eval(port, "ability:fresh", "globalThis.__fresh = 1;", nullptr) == MDE_OK);
    port.destroy(port.ctx);
    check_live_buffers_zero();

    /* Defaults protect as well: 512 KiB of JS stack is far below the main thread's 8 MiB. */
    MDE_CHECK(mde_make_quickjs_runtime_port(nullptr, &port) == MDE_OK);
    detail = eval_throws(port, "ability:default-limits", recursion);
    MDE_CHECK(detail.find("name")->as_string() == "InternalError" && detail.find("message")->as_string() == "stack overflow");
    port.destroy(port.ctx);
    /* The minimum stack limit still allows ordinary nested calls. */
    opts = make_opts(0, 128u << 10, 0, 0);
    mde_js_runtime_port_t tiny{};
    MDE_CHECK(mde_make_quickjs_runtime_port(&opts, &tiny) == MDE_OK);
    MDE_CHECK(eval(tiny, "k", "const f = (n) => n <= 0 ? 0 : 1 + f(n - 1); if (f(50) !== 50) throw new Error('nested calls broke');", nullptr) == MDE_OK);
    tiny.destroy(tiny.ctx);
    /* The boot minimum memory limit still hosts a context with intrinsics. */
    opts = make_opts(512u << 10, 0, 0, 0);
    mde_js_runtime_port_t lean{};
    MDE_CHECK(mde_make_quickjs_runtime_port(&opts, &lean) == MDE_OK);
    MDE_CHECK(eval(lean, "k", "if (JSON.stringify([1, 2, 3]) !== '[1,2,3]') throw new Error('intrinsics broken');", nullptr) == MDE_OK);
    detail = eval_throws(lean, "k", allocation);
    MDE_CHECK(detail.find("message")->as_string() == "out of memory");
    lean.destroy(lean.ctx);
    check_live_buffers_zero();
}

// ---- native stack headroom clamp (F-4daac5ab75d9 / F-cc3110548c62) ---------------------------

extern "C" int64_t mde_test_quickjs_stack_headroom(void);
extern "C" size_t mde_test_quickjs_clamp_stack(size_t configured, int64_t headroom);

// Headroom measured after `depth` native frames of 8 KiB each. The frame address escapes into a volatile
// global and into a non-inlined callee, so the optimizer cannot flatten the recursion into a loop.
volatile char* g_frame_marker = nullptr;

#if defined(__clang__) || defined(__GNUC__)
__attribute__((noinline))
#endif
void touch_frame(volatile char* pad, int depth) {
    pad[depth & 7] = static_cast<char>(depth);
}

int64_t headroom_at_depth(int depth) {
    if (depth <= 0) {
        return mde_test_quickjs_stack_headroom();
    }
    volatile char pad[8192];
    pad[0] = static_cast<char>(depth);
    g_frame_marker = pad;
    const int64_t below = headroom_at_depth(depth - 1);
    touch_frame(pad, depth);
    return below + (pad[depth & 7] == 0 ? 1 : 0);
}

void case_stack_headroom_clamp() {
    constexpr size_t kConfigured = 512u << 10;
    constexpr size_t kReserve = 64u << 10;  // kNativeStackReserveBytes
    constexpr size_t kFloor = 32u << 10;     // kMinClampedStackBytes
    /* Unknown layout (-1): the configured limit is kept untouched. */
    MDE_CHECK(mde_test_quickjs_clamp_stack(kConfigured, -1) == kConfigured);
    /* Below the reserve the limit shrinks with the headroom (half of it, capped at the floor): monotonic in
     * the headroom, never above it, and continuous across the reserve (F-ce104f77f5bf). */
    MDE_CHECK(mde_test_quickjs_clamp_stack(kConfigured, 0) == 0);
    MDE_CHECK(mde_test_quickjs_clamp_stack(kConfigured, 1) == 0);
    MDE_CHECK(mde_test_quickjs_clamp_stack(kConfigured, static_cast<int64_t>(kReserve) / 2) == kReserve / 4);
    MDE_CHECK(mde_test_quickjs_clamp_stack(kConfigured, static_cast<int64_t>(kReserve) - 1) == kFloor - 1);
    MDE_CHECK(mde_test_quickjs_clamp_stack(kConfigured, static_cast<int64_t>(kReserve)) == kFloor);
    MDE_CHECK(mde_test_quickjs_clamp_stack(kConfigured, static_cast<int64_t>(kReserve) + 1) == kFloor);
    /* A configured limit that already sits below the clamped value is kept. */
    MDE_CHECK(mde_test_quickjs_clamp_stack(8u << 10, 1) == 0);
    MDE_CHECK(mde_test_quickjs_clamp_stack(8u << 10, static_cast<int64_t>(kReserve)) == (8u << 10));
    /* Above the reserve the reserve is subtracted; a limit that already fits is kept. */
    MDE_CHECK(mde_test_quickjs_clamp_stack(kConfigured, 100u << 10) == (36u << 10));
    MDE_CHECK(mde_test_quickjs_clamp_stack(kConfigured, static_cast<int64_t>(8u << 20)) == kConfigured);
    /* The live probe: a known layout reports most of the main thread stack as unused, and the measured
     * headroom shrinks as native frames are added (the old Apple branch reported the bytes *used* instead). */
    const int64_t top = headroom_at_depth(0);
    if (top >= 0) {
        MDE_CHECK(top > static_cast<int64_t>(kReserve));
        MDE_CHECK(mde_test_quickjs_clamp_stack(kConfigured, top) == kConfigured);
        const int64_t deep = headroom_at_depth(8);
        MDE_CHECK(deep >= 0 && deep < top);
        MDE_CHECK(top - deep >= 8 * 8192);
    }
    /* A real port anchored on a thread with a tiny native stack keeps the floor instead of the configured
     * limit, so runaway recursion still fails as a JS exception. */
    mde_quickjs_options_t opts = make_opts(2u << 20, kConfigured, 256u << 10, 64);
    mde_js_runtime_port_t port{};
    MDE_CHECK(mde_make_quickjs_runtime_port(&opts, &port) == MDE_OK);
    MDE_CHECK(eval_throws(port, "ability:clamped", "function f(n) { return n <= 0 ? 0 : 1 + f(n - 1); }\nf(1e6);\n").find("name")->as_string() == "InternalError");
    MDE_CHECK(eval(port, "ability:clamped-after", "if ([1, 2, 3].map(x => x * 2).join('-') !== '2-4-6') throw new Error('context broken');", nullptr) == MDE_OK);
    port.destroy(port.ctx);
    check_live_buffers_zero();
}

void case_reset_context() {
    mde_js_runtime_port_t port{};
    MDE_CHECK(mde_make_quickjs_runtime_port(nullptr, &port) == MDE_OK);
    MDE_CHECK(eval(port, "ability:demo", "globalThis.__x = 1; __mdeRegister('demo', { echo: () => 1 });", nullptr) == MDE_OK);
    MDE_CHECK(eval_throws(port, "helper:broken", "const = ;").find("name")->as_string() == "SyntaxError");
    MDE_CHECK(port.reset_context(port.ctx) == MDE_OK);
    /* Fresh registry + __mdeRegister, no leaked globals, no bridge until set_host_bridge. */
    MDE_CHECK(eval(port, "ability:after-reset", R"JS(
if (typeof __mdeModules !== 'object' || Object.getPrototypeOf(__mdeModules) !== null || Object.keys(__mdeModules).length !== 0) {
  throw new Error('registry not fresh');
}
if (typeof __mdeRegister !== 'function') throw new Error('__mdeRegister missing');
if (__mdeHost.syncCall('a', 'b', {}).code !== 12) throw new Error('__mdeHost must answer code 12 without a bridge');
if (typeof __x !== 'undefined') throw new Error('globals leaked across reset');
globalThis.__fresh = true;
)JS", nullptr) == MDE_OK);
    MDE_CHECK(invoke(port, "demo", "echo", "{}") == MDE_ERR_NOT_FOUND);
    MDE_CHECK(port.live_callbacks(port.ctx) == 0u);

    /* Stale microtask jobs never run against the new context. */
    MDE_CHECK(eval(port, "ability:stale", "globalThis.__ran = 0; Promise.resolve().then(() => { globalThis.__ran = 1; });", nullptr) == MDE_OK);
    MDE_CHECK(port.reset_context(port.ctx) == MDE_OK);
    port.drain_microtasks(port.ctx);
    MDE_CHECK(eval(port, "ability:stale-check", "if (typeof __ran !== 'undefined') throw new Error('stale job ran');", nullptr) == MDE_OK);

    /* __mdeHost follows the bridge across resets. */
    port.set_host_bridge(port.ctx, &mock_host_sync, &mock_host_async, nullptr);
    MDE_CHECK(eval(port, "k", "if (typeof __mdeHost.syncCall !== 'function' || typeof __mdeHost.asyncCall !== 'function') throw new Error('__mdeHost missing');", nullptr) == MDE_OK);
    MDE_CHECK(port.reset_context(port.ctx) == MDE_OK);
    MDE_CHECK(eval(port, "k", "if (typeof __mdeHost.syncCall !== 'function' || typeof __mdeHost.asyncCall !== 'function') throw new Error('__mdeHost not re-installed');", nullptr) == MDE_OK);
    port.set_host_bridge(port.ctx, nullptr, nullptr, nullptr);
    MDE_CHECK(eval(port, "k", "if (__mdeHost.syncCall('a', 'b', {}).code !== 12) throw new Error('bridge still active');", nullptr) == MDE_OK);
    port.destroy(port.ctx);
    check_live_buffers_zero();
}

void case_reverse_bridge() {
    mde_js_runtime_port_t port{};
    MDE_CHECK(mde_make_quickjs_runtime_port(nullptr, &port) == MDE_OK);
    MDE_CHECK(eval(port, "ability:rev", R"JS(__mdeModules['rev'] = {
  read: (params, events) => {
    const r = __mdeHost.syncCall('rev', 'read', { id: params.id });
    if (r.ok) return { value: r.data.value };
    if (r.code === 12) { events.emit('bridgeError', r); return { failed: r.code }; }
    events.emit('hostStatus', { code: r.original_status_code, error_code: r.error_code });
    return { failed: r.original_status_code };
  },
  pull: (params, events) => {
    const r = __mdeHost.asyncCall('rev', 'pull', { id: params.id }, (reply) => { events.emit('pulled', reply); });
    if (r !== undefined) throw new Error('asyncCall must return undefined');
    return { requested: true };
  },
  pullQuiet: (params) => {
    __mdeHost.asyncCall('rev', 'pull', { id: params.id }, (reply) => { globalThis.__pulled = reply; });
    return { requested: true };
  },
};
)JS", nullptr) == MDE_OK);

    /* Without a bridge the host functions answer {ok:false,code:12}. */
    g_host_calls.clear();
    MDE_CHECK(invoke(port, "rev", "read", "{\"id\":\"i0\"}") == MDE_OK);
    MDE_CHECK(g_host_calls.empty());
    MDE_CHECK(g_emitted.size() == 2u && g_emitted[0].kind == MDE_EVENT_NAMED && g_emitted[0].name == "bridgeError");
    MDE_CHECK(g_emitted[0].payload == "{\"ok\":false,\"code\":12}");
    MDE_CHECK(g_emitted[1].payload == "{\"failed\":12}");
    MDE_CHECK(invoke(port, "rev", "pullQuiet", "{\"id\":\"p0\"}") == MDE_OK);
    /* An asyncCall the bridge cannot take is answered inline with the raw 112 / HOST_BRIDGE envelope. */
    MDE_CHECK(eval(port, "k", "if (__pulled.status_code !== 112 || __pulled.error_code !== 12 || __pulled.data !== null) throw new Error('__pulled=' + JSON.stringify(__pulled));", nullptr) == MDE_OK);

    port.set_host_bridge(port.ctx, &mock_host_sync, &mock_host_async, nullptr);
    /* Envelope mapping (qjs_reverse_sync_call). */
    g_host_calls.clear();
    g_sync_reply = R"({"status_code":0,"data":{"value":"v1"}})";
    MDE_CHECK(invoke(port, "rev", "read", "{\"id\":\"i1\"}") == MDE_OK);
    MDE_CHECK(g_emitted.size() == 1u && g_emitted[0].kind == MDE_EVENT_RESULT && g_emitted[0].payload == "{\"value\":\"v1\"}");
    MDE_CHECK(g_host_calls == "sync rev:read:{\"id\":\"i1\"};");
    g_sync_reply = R"({"status_code":112,"error_code":7,"message":"denied"})";
    MDE_CHECK(invoke(port, "rev", "read", "{\"id\":\"i3\"}") == MDE_OK);
    MDE_CHECK(g_emitted.size() == 2u && g_emitted[0].name == "hostStatus" && g_emitted[0].payload == "{\"code\":112,\"error_code\":7}");
    MDE_CHECK(g_emitted[1].payload == "{\"failed\":112}");
    g_sync_reply = R"({"status_code":0})";
    MDE_CHECK(invoke(port, "rev", "read", "{\"id\":\"i5\"}") == MDE_OK);
    MDE_CHECK(g_emitted.size() == 2u && g_emitted[0].name == "hostStatus" && g_emitted[0].payload == "{\"code\":0}");
    MDE_CHECK(g_emitted[1].payload == "{\"failed\":0}");
    g_sync_reply = R"({"status_code":-1})";
    MDE_CHECK(invoke(port, "rev", "read", "{\"id\":\"i4\"}") == MDE_OK);
    MDE_CHECK(g_emitted.size() == 2u && g_emitted[0].name == "bridgeError");
    MDE_CHECK(g_emitted[0].payload == "{\"ok\":false,\"code\":12,\"message\":\"reverse sync: host returned a negative status_code\"}");
    MDE_CHECK(g_emitted[1].payload == "{\"failed\":12}");
    g_sync_reply = "{bad";
    MDE_CHECK(invoke(port, "rev", "read", "{\"id\":\"i6\"}") == MDE_OK);
    MDE_CHECK(g_emitted[0].name == "bridgeError" && g_emitted[0].payload == "{\"ok\":false,\"code\":12,\"message\":\"reverse sync: malformed host envelope\"}");

    /* asyncCall with an inline reply: FINISH (99) carries the final payload, the continuation runs inside the handler
     * and sees the raw host envelope. */
    g_host_calls.clear();
    g_async_inline = true;
    g_sync_reply = R"({"status_code":99,"data":{"chunk":"c1"}})";
    MDE_CHECK(invoke(port, "rev", "pull", "{\"id\":\"p1\"}") == MDE_OK);
    MDE_CHECK(g_host_calls == "async rev:pull:{\"id\":\"p1\"};");
    MDE_CHECK(g_emitted.size() == 2u && g_emitted[0].name == "pulled" && g_emitted[0].payload == "{\"status_code\":99,\"data\":{\"chunk\":\"c1\"}}");
    MDE_CHECK(g_emitted[1].kind == MDE_EVENT_RESULT && g_emitted[1].payload == "{\"requested\":true}");
    MDE_CHECK(port.live_callbacks(port.ctx) == 0u);

    /* asyncCall with a deferred reply: the callback stays pinned until the host answers. */
    g_async_inline = false;
    MDE_CHECK(invoke(port, "rev", "pullQuiet", "{\"id\":\"p2\"}") == MDE_OK);
    MDE_CHECK(g_emitted.size() == 1u && g_emitted[0].kind == MDE_EVENT_RESULT);
    MDE_CHECK(port.live_callbacks(port.ctx) == 1u);
    /* NONE (0) is a progress frame, not a terminal reply: it must neither fire nor unpin the callback. */
    const char* kProgress = R"({"status_code":0,"data":{"chunk":"c0"}})";
    g_deferred_reply(kProgress, std::strlen(kProgress), g_deferred_reply_ud);
    MDE_CHECK(port.live_callbacks(port.ctx) == 1u);
    MDE_CHECK(eval(port, "k", "if (__pulled.status_code !== 112) throw new Error('NONE frame fired the callback');", nullptr) == MDE_OK);
    MDE_CHECK(eval(port, "ability:churn", "for (let i = 0; i < 20; i++) { const junk = []; for (let j = 0; j < 2000; j++) junk.push({ j }); } 1;", nullptr) == MDE_OK);
    MDE_CHECK(port.live_callbacks(port.ctx) == 1u);  /* forced GC churn must not collect the pinned closure */
    const char* kReply = R"({"status_code":99,"data":{"chunk":"c2"}})";
    g_deferred_reply(kReply, std::strlen(kReply), g_deferred_reply_ud);
    MDE_CHECK(port.live_callbacks(port.ctx) == 0u);
    MDE_CHECK(eval(port, "k", "if (JSON.stringify(__pulled) !== '{\"status_code\":99,\"data\":{\"chunk\":\"c2\"}}') throw new Error('__pulled=' + JSON.stringify(__pulled));", nullptr) == MDE_OK);
    g_deferred_reply = nullptr;

    /* reset_context releases a callback whose reply never comes; the late reply is dropped. */
    MDE_CHECK(invoke(port, "rev", "pullQuiet", "{\"id\":\"p3\"}") == MDE_OK);
    MDE_CHECK(port.live_callbacks(port.ctx) == 1u);
    MDE_CHECK(port.reset_context(port.ctx) == MDE_OK);
    MDE_CHECK(port.live_callbacks(port.ctx) == 0u);
    kReply = R"({"status_code":99,"data":{}})";
    g_deferred_reply(kReply, std::strlen(kReply), g_deferred_reply_ud);
    g_deferred_reply = nullptr;
    MDE_CHECK(eval(port, "k", "if (typeof __pulled !== 'undefined') throw new Error('late reply delivered');", nullptr) == MDE_OK);

    /* Argument contract. */
    MDE_CHECK(eval_throws(port, "k", "__mdeHost.syncCall('a');").find("name")->as_string() == "TypeError");
    MDE_CHECK(eval_throws(port, "k", "__mdeHost.asyncCall('a', 'b', {}, 42);").find("name")->as_string() == "TypeError");
    /* Sync-only bridge: asyncCall answers the 112 envelope inline without touching the host. */
    port.set_host_bridge(port.ctx, &mock_host_sync, nullptr, nullptr);
    MDE_CHECK(eval(port, "ability:rev", "__mdeModules['rev'] = { pull: (p) => { __mdeHost.asyncCall('rev', 'pull', { id: p.id }, (r) => { globalThis.__pulled = r; }); return 1; } };", nullptr) == MDE_OK);
    g_host_calls.clear();
    MDE_CHECK(invoke(port, "rev", "pull", "{\"id\":\"p4\"}") == MDE_OK && g_host_calls.empty());
    MDE_CHECK(eval(port, "k", "if (__pulled.status_code !== 112 || __pulled.error_code !== 12) throw new Error('__pulled=' + JSON.stringify(__pulled));", nullptr) == MDE_OK);
    MDE_CHECK(port.live_callbacks(port.ctx) == 0u);
    port.destroy(port.ctx);
    check_live_buffers_zero();
}

void case_engine_quickjs_runtime() {
    const char* kQuick = R"({"env":"prod","app_id":"app.mde","platform":"ios","app_version":"10.5.0","os_version":"17.2","default_timeout_ms":500,"runtime":"quickjs","memory_limit_bytes":2097152,"max_stack_size_bytes":262144,"gc_threshold_bytes":262144,"max_microtasks":64})";
    mde_engine_t* engine = create_engine(kQuick);
    MDE_CHECK(engine != nullptr);
    mde_buffer_t err{};
    const char* kProbe = "if (typeof __mdeModules !== 'object' || typeof __mdeRegister !== 'function') throw new Error('globals missing');\nglobalThis.__probe = 1;\n";
    MDE_CHECK(mde_engine_eval_script(engine, "ability:probe", kProbe, std::strlen(kProbe), 1000, &err) == MDE_OK);
    MDE_CHECK(err.data == nullptr && err.len == 0);
    /* The Actor thread (a 512 KiB std::thread stack) anchors + clamps the JS limit: recursion fails as a JS
     * exception with the frozen {name,message,stack} detail instead of crashing the process. */
    const char* kDeep = "function f(n) { return n <= 0 ? 0 : 1 + f(n - 1); }\nf(1e6);\n";
    MDE_CHECK(mde_engine_eval_script(engine, "ability:deep", kDeep, std::strlen(kDeep), 1000, &err) == MDE_ERR_JS_EXCEPTION);
    MDE_CHECK(err.data != nullptr);
    mini_json::Value detail = parse(std::string(err.data, err.len));
    mde_buffer_free(&err);
    MDE_CHECK(detail.find("name")->as_string() == "InternalError" && detail.find("message")->as_string() == "stack overflow");
    MDE_CHECK(detail.find("stack")->as_string().find("f (ability:deep:1:") != std::string::npos);
    /* The JSON DSL of the test_vm is a syntax error under QuickJS. */
    const char* kBase = "{\"kind\":\"base\",\"version\":\"1.0.0\"}";
    MDE_CHECK(mde_engine_eval_script(engine, "base:b", kBase, std::strlen(kBase), 1000, &err) == MDE_ERR_JS_EXCEPTION);
    detail = parse(std::string(err.data, err.len));
    mde_buffer_free(&err);
    MDE_CHECK(detail.find("name")->as_string() == "SyntaxError");
    const char* kProbe2 = "if (globalThis.__probe !== 1) throw new Error('state lost');";
    MDE_CHECK(mde_engine_eval_script(engine, "ability:probe2", kProbe2, std::strlen(kProbe2), 1000, &err) == MDE_OK);
    MDE_CHECK(mde_engine_is_ready(engine) == 0);  /* no catalog loaded: the runtime alone does not make it ready */
    mde_engine_destroy(engine);
    MDE_CHECK(mde_test_live_engines() == 0u);
    check_live_buffers_zero();

    /* Phase 2A contract: "runtime" defaults to test_vm (JSON DSL accepted); explicit "test_vm" is identical. */
    for (const char* config : {"{}", "{\"env\":\"prod\",\"runtime\":\"test_vm\"}"}) {
        engine = create_engine(config);
        MDE_CHECK(engine != nullptr);
        MDE_CHECK(mde_engine_eval_script(engine, "base:b", kBase, std::strlen(kBase), 1000, &err) == MDE_OK);
        MDE_CHECK(err.data == nullptr);
        mde_engine_destroy(engine);
    }
    /* Null limits select the defaults; the explicit defaults build an engine like the omitted form. */
    engine = create_engine(R"({"runtime":"quickjs","memory_limit_bytes":null,"max_stack_size_bytes":null,"gc_threshold_bytes":null,"max_microtasks":null})");
    MDE_CHECK(engine != nullptr);
    MDE_CHECK(mde_engine_eval_script(engine, "ability:probe", kProbe, std::strlen(kProbe), 1000, &err) == MDE_OK);
    mde_engine_destroy(engine);
    /* Rejected: unknown / non-string runtime, malformed or out-of-range limits. */
    const char* bad[] = {
        "{\"runtime\":\"v8\"}",
        "{\"runtime\":\"QUICKJS\"}",
        "{\"runtime\":123}",
        "{\"runtime\":true}",
        "{\"runtime\":[\"quickjs\"]}",
        "{\"runtime\":\"quickjs\",\"memory_limit_bytes\":1}",
        "{\"runtime\":\"quickjs\",\"memory_limit_bytes\":\"2MiB\"}",
        "{\"runtime\":\"quickjs\",\"memory_limit_bytes\":2.5}",
        "{\"runtime\":\"quickjs\",\"memory_limit_bytes\":-1}",
        "{\"runtime\":\"quickjs\",\"max_stack_size_bytes\":1}",
        "{\"runtime\":\"quickjs\",\"max_stack_size_bytes\":-1}",
        "{\"runtime\":\"quickjs\",\"gc_threshold_bytes\":1.5}",
        "{\"runtime\":\"quickjs\",\"max_microtasks\":4294967296}",
    };
    for (const char* config : bad) {
        MDE_CHECK(create_engine(config) == nullptr);
    }
    /* Limits are ignored for the default runtime (Phase 2A configs keep working unchanged). */
    engine = create_engine("{\"memory_limit_bytes\":1}");
    MDE_CHECK(engine != nullptr);
    mde_engine_destroy(engine);
    MDE_CHECK(mde_test_live_engines() == 0u);
    check_live_buffers_zero();
}

// ---- OFF build case -------------------------------------------------------------------------

void case_quickjs_off_build() {
    MDE_CHECK(mde_has_builtin_quickjs() == 0);
    mde_js_runtime_port_t port{};
    port.ctx = &port;
    MDE_CHECK(mde_make_quickjs_runtime_port(nullptr, &port) == MDE_ERR_NOT_READY && port.ctx == nullptr);
    MDE_CHECK(create_engine("{\"runtime\":\"quickjs\"}") == nullptr);
}

}  // namespace

int main(int argc, char** argv) {
    std::string vectors_path = "spec/vectors/chassis_smoke_vectors.json";
    if (argc > 1) {
        vectors_path = argv[1];
    }
    if (mde_has_builtin_quickjs()) {
        case_port_creation_and_limits();
        case_es2020_eval();
        case_register_and_invoke();
        case_exception_capture();
        case_evict_and_gc();
        case_limits_no_crash();
        case_stack_headroom_clamp();
        case_reset_context();
        case_reverse_bridge();
        case_engine_quickjs_runtime();
    } else {
        case_quickjs_off_build();
    }

    /* ---- one fresh QuickJS lifecycle per smoke vector ---- */
    const std::string raw = read_file_all(vectors_path);
    MDE_CHECK(!raw.empty());
    mini_json::Value root;
    std::string err;
    MDE_CHECK(mini_json::parse(raw, root, err));
    MDE_CHECK(root.is_array());
    if (root.is_array()) {
        for (const auto& item : root.as_array()) {
            (void)item;
            MDE_RECORD_VECTOR();
            if (mde_has_builtin_quickjs()) {
                mde_js_runtime_port_t fresh{};
                MDE_CHECK(mde_make_quickjs_runtime_port(nullptr, &fresh) == MDE_OK);
                MDE_CHECK(eval(fresh, "ability:vec", "globalThis.__v = 0;\n__mdeModules['vec'] = { ping: () => { globalThis.__v += 1; return { pong: globalThis.__v }; } };\n", nullptr) == MDE_OK);
                MDE_CHECK(invoke(fresh, "vec", "ping", "{}") == MDE_OK && g_emitted.size() == 1u && g_emitted[0].payload == "{\"pong\":1}");
                MDE_CHECK(invoke(fresh, "vec", "ping", "{}") == MDE_OK && g_emitted[0].payload == "{\"pong\":2}");
                MDE_CHECK(fresh.evict_module(fresh.ctx, "vec") == MDE_OK);
                MDE_CHECK(invoke(fresh, "vec", "ping", "{}") == MDE_ERR_NOT_FOUND);
                MDE_CHECK(fresh.reset_context(fresh.ctx) == MDE_OK);
                MDE_CHECK(eval(fresh, "ability:vec", "if (typeof __v !== 'undefined') throw new Error('state leaked');", nullptr) == MDE_OK);
                MDE_CHECK(fresh.live_callbacks(fresh.ctx) == 0u);
                fresh.destroy(fresh.ctx);
            }
            check_live_buffers_zero();
        }
    }
    MDE_CHECK(mde_test_live_engines() == 0u);
    check_live_buffers_zero();
    MDE_PRINT_STATS();
    return MDE_TEST_EXIT_CODE();
}
