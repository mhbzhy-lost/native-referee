// Phase 2C-1 Task 2: opt-in CDN-bundle compatibility shim. Replays spec/vectors/phase2c_compat_vectors.json
// against the built-in QuickJS runtime when this build embeds it and against a pattern-reading mock external
// runtime otherwise (the branch is taken at runtime through mde_has_builtin_quickjs()). Also pins the envelope
// round trip (compat prefix + variable-length registrar unwrapped losslessly, 1-based lines preserved, special
// characters in the ability name) and that compat_bundle_shim == false leaves `module.exports` unregistered.
#include "mde/mde_c_api.h"
#include "mde_check.h"
#include "mini_json.hpp"
#include "../shims/phase2a_replay.hpp"

#include "../../core/src/mde_internal.hpp"

#include <algorithm>
#include <cctype>
#include <map>
#include <cstdio>
#include <cstring>
#include <cstdio>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#ifdef MDE_TEST_ALLOC_COUNTERS
extern "C" size_t mde_test_live_buffers(void);
extern "C" size_t mde_test_live_engines(void);
#endif

namespace {

using mini_json::Value;

struct MockRuntime;

std::string g_dir;          // directory of the vector file (derived from argv[1])
MockRuntime* g_mock = nullptr;

struct Vector {
    std::string name;
    std::string ability;
    std::string script;
    std::vector<std::string> apis;
    std::vector<std::string> not_exported;
    bool strict_first_line = false;
    int syntax_error_line = 0;
    std::vector<std::pair<std::string, Value>> expects;   // api -> {"params","result"}
};

bool read_file(const std::string& path, std::string& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return false;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    out = ss.str();
    return true;
}

std::vector<std::string> strings_of(const Value* list) {
    std::vector<std::string> out;
    if (list != nullptr && list->is_array()) {
        for (const Value& item : list->as_array()) {
            if (item.is_string()) {
                out.push_back(item.as_string());
            }
        }
    }
    return out;
}

std::vector<Vector> load_vectors(const std::string& path) {
    std::string text;
    MDE_CHECK(read_file(path, text));
    Value doc;
    std::string err;
    MDE_CHECK(mini_json::parse(text, doc, err) && doc.is_array());
    std::vector<Vector> out;
    for (const Value& item : doc.as_array()) {
        Vector v;
        v.name = item.find("name") != nullptr ? item.find("name")->as_string() : "";
        v.ability = item.find("ability") != nullptr ? item.find("ability")->as_string() : "";
        v.script = item.find("script") != nullptr ? item.find("script")->as_string() : "";
        v.apis = strings_of(item.find("apis"));
        v.not_exported = strings_of(item.find("not_exported"));
        if (const Value* s = item.find("strict_first_line")) {
            v.strict_first_line = s->is_bool() && s->as_bool();
        }
        if (const Value* l = item.find("syntax_error_line")) {
            v.syntax_error_line = l->is_int() ? static_cast<int>(l->as_int()) : 0;
        }
        if (const Value* e = item.find("expect")) {
            for (const auto& member : e->as_object()) {
                v.expects.emplace_back(member.first, member.second);
            }
        }
        out.push_back(v);
    }
    return out;
}

// One catalog carrying the reference base plus one inline ability per vector.
std::string catalog_with(const std::vector<Vector>& vectors) {
    Value doc;
    std::string err;
    std::string text = mde_replay::make_catalog("1.0.0", "0123456789abcdef0123456789abcdef", "", "", "");
    if (mde_has_builtin_quickjs() != 0) {   // a real runtime needs plain JS for the reference base
        const std::string dsl = "\\\"kind\\\":\\\"base\\\",\\\"version\\\":\\\"1.0.0\\\"";
        MDE_CHECK(text.find(dsl) != std::string::npos);
        text = text.replace(text.find(dsl), dsl.size(), "/* reference base */");
    }
    MDE_CHECK(mini_json::parse(text, doc, err));
    Value pages = *doc.find("pages");
    Value page = pages.as_array()[0];
    Value resources = *page.find("resources");
    for (const Vector& v : vectors) {
        Value res = Value::make_object();
        res.set("delivery_key", Value(v.ability));
        res.set("file_type", Value(std::string("js")));
        res.set("resource_id", Value(v.ability));
        res.set("priority", Value(int64_t(1)));
        Value entry = Value::make_object();
        entry.set("entry_key", Value("p1:" + v.ability + ":js:" + v.ability + ":1.0.0:ios"));
        entry.set("version", Value(std::string("1.0.0")));
        Value artifact = Value::make_object();
        artifact.set("url", Value("https://cdn.mde/" + v.name + ".js"));
        artifact.set("md5", Value(std::string("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa")));
        artifact.set("size", Value(int64_t(10)));
        artifact.set("script", Value(v.script));
        entry.set("artifact", artifact);
        Value meta = Value::make_object();
        meta.set("role", Value(std::string("ability")));
        meta.set("ability_name", Value(v.ability));
        meta.set("semver", Value(std::string("1.0.0")));
        meta.set("min_base_version", Value(std::string("1.0.0")));
        Value api_list = Value::make_array();
        for (const std::string& api : v.apis) {
            api_list.as_array().push_back(Value(api));
        }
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

// ---- Mock external runtime (builds without the embedded runtime): pattern-reads the unwrapped bundle ----

// Top-level keys of the object literal whose '{' sits at `pos`.
std::set<std::string> literal_keys(const std::string& src, size_t pos) {
    std::set<std::string> keys;
    int depth = 0;
    size_t i = pos;
    for (; i < src.size(); ++i) {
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
                keys.insert(src.substr(i, j - i));
            }
            i = j;
        }
    }
    return keys;
}

std::set<std::string> mock_exports(const std::string& src) {
    std::set<std::string> out;
    const size_t native = src.find("__mdeModules[");
    if (native != std::string::npos) {
        const size_t brace = src.find('{', native);
        return brace == std::string::npos ? out : literal_keys(src, brace);   // native wins, nothing else registers
    }
    const size_t cjs = src.find("module.exports = {");
    const size_t ret = src.find("return {");
    size_t literal = cjs != std::string::npos ? cjs + 16 : (ret != std::string::npos ? ret + 7 : std::string::npos);
    if (literal != std::string::npos) {
        std::set<std::string> keys = literal_keys(src, literal);
        if (keys.count("default") != 0 && src.find("__esModule") != std::string::npos) {
            const size_t d = src.find("default", literal);
            const size_t brace = src.find('{', d);
            return brace == std::string::npos ? out : literal_keys(src, brace);
        }
        return keys;
    }
    for (size_t p = src.find("exports."); p != std::string::npos && p < src.size(); p = src.find("exports.", p + 1)) {
        size_t j = p + 8;
        size_t k = j;
        while (k < src.size() && (std::isalnum(static_cast<unsigned char>(src[k])) || src[k] == '_')) {
            ++k;
        }
        if (k > j && k < src.size() && src.compare(k, 3, " = ") == 0) {
            out.insert(src.substr(j, k - j));
        }
    }
    (void)literal;
    return out;
}

struct MockRuntime {
    std::map<std::string, std::set<std::string>> modules;
    std::vector<std::string> evals;
};

mde_status_t mock_reset(void* ctx) {
    static_cast<MockRuntime*>(ctx)->modules.clear();
    return MDE_OK;
}

// Pattern-level syntax probe: non-zero when the bundle's brackets do not balance (string literals skipped).
int bracket_balance(const std::string& src) {
    int depth = 0;
    char quote = 0;
    for (size_t i = 0; i < src.size(); ++i) {
        const char c = src[i];
        if (quote != 0) {
            if (c == '\\') {
                ++i;
            } else if (c == quote) {
                quote = 0;
            }
            continue;
        }
        if (c == '\'' || c == '"' || c == '`') {
            quote = c;
        } else if (c == '(' || c == '{' || c == '[') {
            ++depth;
        } else if (c == ')' || c == '}' || c == ']') {
            --depth;
        }
    }
    return depth;
}

mde_status_t mock_eval(void* ctx, const char* module_key, const char* script, size_t len, mde_buffer_t* out_error) {
    auto* self = static_cast<MockRuntime*>(ctx);
    self->evals.push_back(module_key);
    if (out_error != nullptr) {
        out_error->data = nullptr;
        out_error->len = 0;
    }
    if (!mde::is_ability_module_key(module_key)) {
        return MDE_OK;   // reference base DSL: the mock ignores it
    }
    const char* inner = nullptr;
    size_t inner_len = 0;
    mde::unwrap_ability_script(script, len, &inner, &inner_len);
    const std::string source(inner, inner_len);
    if (bracket_balance(source) != 0) {
        static const char kError[] = "{\"name\":\"SyntaxError\",\"message\":\"mock: unbalanced bundle\"}";
        if (out_error != nullptr) {
            mde_buffer_copy_bytes(kError, sizeof(kError) - 1, out_error);
        }
        return MDE_ERR_JS_EXCEPTION;   // explicit failure: never registered, never cached
    }
    const std::string ability = module_key + std::strlen("ability:");
    self->modules[ability] = mock_exports(source);
    return MDE_OK;
}

mde_status_t mock_invoke(void* ctx, const char* call_id, const char* ability, const char* api, const char* params,
                         size_t params_len, const char* const* events, size_t event_count, mde_call_emit_fn emit,
                         void* emit_user_data) {
    (void)events;
    (void)event_count;
    auto* self = static_cast<MockRuntime*>(ctx);
    const auto it = self->modules.find(ability);
    if (it == self->modules.end() || it->second.count(api) == 0) {
        return MDE_ERR_NOT_FOUND;
    }
    if (params_len > 0 && std::strchr(params, '{') == nullptr) {
        return MDE_ERR_MALFORMED_JSON;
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
    port.evict_module = nullptr;
    port.invoke_ability = &mock_invoke;
    port.destroy = nullptr;
    return port;
}

// ---- Driving helpers ----

struct Reply {
    mde_status_t status;
    std::string text;
};

Reply invoke(mde_engine_t* engine, const std::string& ability, const std::string& api, const Value& params) {
    Value req = Value::make_object();
    req.set("call_id", Value("c-" + ability + "-" + api));
    req.set("ability", Value(ability));
    req.set("api", Value(api));
    req.set("params", params);
    const std::string text = mini_json::dump(req);
    mde_buffer_t response{};
    Reply reply{MDE_ERR_INTERNAL, ""};
    reply.status = mde_engine_invoke_sync(engine, text.data(), text.size(), 1000, &response);
    if (response.data != nullptr) {
        reply.text.assign(response.data, response.len);
    }
    mde_replay::free_buf(response);
    return reply;
}

mde_engine_t* make_engine(bool compat, const std::vector<Vector>& vectors) {
    const std::string catalog = catalog_with(vectors);
    mde_engine_t* engine = nullptr;
    MockRuntime* runtime = new MockRuntime();
    if (mde_has_builtin_quickjs() != 0) {
        Value cfg = Value::make_object();
        cfg.set("env", Value(std::string("prod")));
        cfg.set("app_id", Value(std::string("app.mde")));
        cfg.set("platform", Value(std::string("ios")));
        cfg.set("default_timeout_ms", Value(int64_t(1000)));
        cfg.set("runtime", Value(std::string("quickjs")));
        cfg.set("compat_bundle_shim", Value(compat));
        const std::string text = mini_json::dump(cfg);
        engine = mde_engine_create_json(text.data(), text.size());
        delete runtime;
    } else {
        mde_js_runtime_port_t js = mock_port(*runtime);
        mde_engine_config_t raw{};
        raw.env = "prod";
        raw.app_id = "app.mde";
        raw.platform = "ios";
        raw.default_timeout_ms = 1000;
        raw.js_runtime = &js;
        raw.compat_bundle_shim = compat ? 1 : 0;
        engine = mde_engine_create(&raw);
        g_mock = runtime;
    }
    MDE_CHECK(engine != nullptr);
    MDE_CHECK(mde_engine_apply_catalog_json(engine, catalog.data(), catalog.size()) == MDE_OK);
    return engine;
}

void replay(bool compat, bool record) {
    const std::string path = g_dir + "/phase2c_compat_vectors.json";
    const std::vector<Vector> vectors = load_vectors(path);
    mde_engine_t* engine = make_engine(compat, vectors);
    const bool real = mde_has_builtin_quickjs() != 0;
    for (const Vector& v : vectors) {
        // Envelope round trip: lossless inner source, exact compatibility flag, 1-based first line preserved.
        const std::string wrapped = mde::wrap_ability_script_compat(v.ability, v.script);
        MDE_CHECK(wrapped.compare(0, std::strlen("(function(m){(function(module,exports){"),
                                   "(function(m){(function(module,exports){") == 0);
        const char* inner = nullptr;
        size_t inner_len = 0;
        MDE_CHECK(mde::unwrap_ability_script(wrapped.data(), wrapped.size(), &inner, &inner_len));
        MDE_CHECK(inner_len == v.script.size() && std::string(inner, inner_len) == v.script);
        MDE_CHECK(wrapped.find('\n') > std::strlen("(function(m){(function(module,exports){"));   // no newline in prefix
        const std::string classic = mde::wrap_ability_script(v.script);
        MDE_CHECK(mde::unwrap_ability_script(classic.data(), classic.size(), &inner, &inner_len) &&
                  std::string(inner, inner_len) == v.script);
        if (v.strict_first_line) {
            MDE_CHECK(std::string(inner, inner_len).compare(0, 13, "\"use strict\";") == 0);
        }
        if (v.syntax_error_line != 0) {
            const Reply reply = invoke(engine, v.ability, v.apis.empty() ? "ping" : v.apis[0], Value::make_object());
            MDE_CHECK(reply.status == MDE_ERR_JS_EXCEPTION);
            if (real) {   // the probe re-parses the unwrapped source: the module's own 1-based line
                const std::string needle = ":" + std::to_string(v.syntax_error_line) + ":";
                MDE_CHECK(reply.text.find("SyntaxError") != std::string::npos);
                MDE_CHECK(reply.text.find(needle) != std::string::npos);
            }
            if (record) MDE_RECORD_VECTOR();
            continue;
        }
        if (compat) {
            for (const auto& expect : v.expects) {
                const Reply reply = invoke(engine, v.ability, expect.first, *expect.second.find("params"));
                MDE_CHECK(reply.status == MDE_OK);
                if (real) {
                    Value env;
                    std::string err;
                    MDE_CHECK(mini_json::parse(reply.text, env, err));
                    MDE_CHECK(mde_replay::json_equal(*env.find("data"), *expect.second.find("result")));
                }
            }
            for (const std::string& api : v.not_exported) {
                MDE_CHECK(invoke(engine, v.ability, api, Value::make_object()).status != MDE_OK);
            }
        } else if (real) {
            // compat_bundle_shim == false: the classic envelope keeps `module.exports` private, so only an explicit
            // native __mdeModules registration registers anything.
            if (v.script.find("__mdeModules[") != std::string::npos) {
                if (record) MDE_RECORD_VECTOR();
                continue;
            }
            for (const std::string& api : v.apis) {
                MDE_CHECK(invoke(engine, v.ability, api, Value::make_object()).status != MDE_OK);
            }
        }
        if (record) MDE_RECORD_VECTOR();
    }
    mde_engine_destroy(engine);
    if (g_mock != nullptr) {
        delete g_mock;
        g_mock = nullptr;
    }
}

}  // namespace

int main(int argc, char** argv) {
    MDE_SET_VECTOR_FILE("spec/vectors/phase2c_compat_vectors.json");
    g_dir = argc > 1 ? std::string(argv[1]) : std::string("spec/vectors/chassis_smoke_vectors.json");
    g_dir = g_dir.substr(0, g_dir.find_last_of('/'));
    replay(true, true);    // one golden vector consumed per entry
    replay(false, false);  // shim disabled: CJS stays private (no vector, same table)
#ifdef MDE_TEST_ALLOC_COUNTERS
    MDE_CHECK(mde_test_live_buffers() == 0);
    MDE_CHECK(mde_test_live_engines() == 0);
#endif
    MDE_PRINT_STATS();
    return MDE_TEST_EXIT_CODE();
}
