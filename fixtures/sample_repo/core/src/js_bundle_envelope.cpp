// Runtime-agnostic lexical scoping for ability scripts (Phase 2C0). The engine wraps every "ability:*" script
// into a function expression before handing it to the bound mde_js_runtime_port_t, so top-level `var` /
// `function` declarations stay private to the module on every runtime (QuickJS evaluates the wrapper as plain
// JavaScript; the JSON-DSL Test VM unwraps it before parsing). The prefix sits on the script's own first line
// and the suffix is preceded by a newline: line numbers are preserved 1:1 and a trailing line comment without
// newline cannot swallow the closing suffix.
#include "mde_internal.hpp"

#include "mini_json.hpp"

#include <cstring>
#include <string>

namespace mde {
namespace {

constexpr const char* kPrefix = "(function(module,exports){";
constexpr const char* kSuffix = "\n})({exports:{}},{});";
constexpr size_t kPrefixLen = std::char_traits<char>::length(kPrefix);
constexpr size_t kSuffixLen = std::char_traits<char>::length(kSuffix);

// Phase 2C-1 opt-in envelope (compat_bundle_shim): CDN bundles written as CommonJS / UMD / transpiled ESM
// keep their `module.exports === exports` semantics on the first inner line and a trailing registrar installs
// the first function-valued export (or `default`) under __mdeModules[name] unless a native registration already
// exists. No newline in the prefix: line numbers of the bundle are preserved 1:1.
constexpr const char* kCompatPrefix = "(function(m){(function(module,exports){";
constexpr const char* kCompatRegistrarHead = "\n})(m,m.exports);(function(e){if(typeof __mdeModules===\"object\"&&__mdeModules&&"
                                             "!__mdeModules[";
constexpr const char* kCompatRegistrarTail = "]&&e&&typeof e===\"object\"){var t=(e.__esModule&&e.default&&typeof e."
                                             "default===\"object\")?e.default:e;for(var k in t){if(typeof t[k]==="
                                             "\"function\"){__mdeModules[";
constexpr const char* kCompatSuffixEnd = "]=t;break;}}}})(m.exports);})({exports:{}});";
constexpr size_t kCompatPrefixLen = std::char_traits<char>::length(kCompatPrefix);
constexpr size_t kCompatSuffixEndLen = std::char_traits<char>::length(kCompatSuffixEnd);

}  // namespace

bool is_ability_module_key(const char* module_key) {
    return module_key != nullptr && std::strncmp(module_key, kAbilityModulePrefix, std::strlen(kAbilityModulePrefix)) == 0;
}

std::string wrap_ability_script(const std::string& script) {
    std::string wrapped;
    wrapped.reserve(script.size() + kPrefixLen + kSuffixLen);
    wrapped.append(kPrefix, kPrefixLen);
    wrapped.append(script);
    wrapped.append(kSuffix, kSuffixLen);
    return wrapped;
}

std::string wrap_ability_script_compat(const std::string& ability_name, const std::string& script) {
    // JSON string escaping of the name keeps quotes / backslashes / control characters inside one literal.
    const std::string quoted = mini_json::dump(mini_json::Value(ability_name));
    std::string wrapped;
    wrapped.reserve(script.size() + kCompatPrefixLen + quoted.size() * 2 + 320);
    wrapped.append(kCompatPrefix, kCompatPrefixLen);
    wrapped.append(script);
    wrapped.append(kCompatRegistrarHead);
    wrapped.append(quoted);
    wrapped.append(kCompatRegistrarTail);
    wrapped.append(quoted);
    wrapped.append(kCompatSuffixEnd, kCompatSuffixEndLen);
    return wrapped;
}

bool unwrap_ability_script(const char* script, size_t len, const char** out_inner, size_t* out_len) {
    if (out_inner == nullptr || out_len == nullptr) {
        return false;
    }
    const bool wrapped = script != nullptr && len >= kPrefixLen + kSuffixLen &&
                         std::memcmp(script, kPrefix, kPrefixLen) == 0 &&
                         std::memcmp(script + len - kSuffixLen, kSuffix, kSuffixLen) == 0;
    // Compat envelope: fixed prefix, then the LAST registrar head whose remainder ends with the registrar tail
    // (a bundle that itself contains the head text can only do so before the real one).
    const size_t compat = script != nullptr && len >= kCompatPrefixLen + kCompatSuffixEndLen &&
                                  std::memcmp(script, kCompatPrefix, kCompatPrefixLen) == 0
                              ? std::string(script, len).rfind(kCompatRegistrarHead)
                              : std::string::npos;
    if (compat != std::string::npos && compat > kCompatPrefixLen &&
        len >= compat + kCompatSuffixEndLen && compat + kCompatSuffixEndLen <= len &&
        std::memcmp(script + len - kCompatSuffixEndLen, kCompatSuffixEnd, kCompatSuffixEndLen) == 0 &&
        std::memcmp(script + compat, kCompatRegistrarHead, std::strlen(kCompatRegistrarHead)) == 0) {
        *out_inner = script + kCompatPrefixLen;
        *out_len = compat - kCompatPrefixLen;
        return true;
    }
    if (wrapped) {
        *out_inner = script + kPrefixLen;
        *out_len = len - kPrefixLen - kSuffixLen;
    } else {
        *out_inner = script;
        *out_len = len;
    }
    return wrapped;
}

}  // namespace mde
