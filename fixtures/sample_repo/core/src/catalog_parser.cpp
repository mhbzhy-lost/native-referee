// Versioned catalog document protocol (Spec §4.1): strict semver comparator, 3-valued targeting evaluator and
// whole-document / entry-level validation with deterministic winner selection.
#include "mde_internal.hpp"

#include <algorithm>
#include <map>
#include <string>
#include <vector>

namespace mde {
namespace {

constexpr size_t kNpos = static_cast<size_t>(-1);

bool is_digits(const std::string& s) {
    if (s.empty()) {
        return false;
    }
    return std::all_of(s.begin(), s.end(), [](unsigned char c) { return c >= '0' && c <= '9'; });
}

bool is_lower_hex(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
}

struct VersionParts {
    std::string core;
    std::string pre;
    bool has_pre = false;
};

bool split_version(const std::string& text, VersionParts& out) {
    const size_t dash = text.find('-');
    out.has_pre = dash != kNpos;
    out.core = text.substr(0, dash);
    out.pre = out.has_pre ? text.substr(dash + 1) : std::string();
    if (out.core.empty()) {
        return false;
    }
    if (out.has_pre) {
        if (out.pre.empty()) {
            return false;
        }
        for (const char c : out.pre) {
            const bool alnum = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
            if (!alnum && c != '.' && c != '-') {
                return false;
            }
        }
    }
    size_t start = 0;
    for (;;) {
        const size_t dot = out.core.find('.', start);
        const std::string segment = out.core.substr(start, dot == kNpos ? kNpos : dot - start);
        if (!is_digits(segment)) {
            return false;
        }
        if (dot == kNpos) {
            return true;
        }
        start = dot + 1;
    }
}

// Leading zeros stripped ("007" -> "7", "000" -> "").
std::string strip_zeros(const std::string& digits) {
    size_t i = 0;
    while (i < digits.size() && digits[i] == '0') {
        ++i;
    }
    return digits.substr(i);
}

bool next_segment(const std::string& core, size_t& pos, std::string& out) {
    if (pos > core.size()) {
        return false;
    }
    const size_t dot = core.find('.', pos);
    out = strip_zeros(core.substr(pos, dot == kNpos ? kNpos : dot - pos));
    pos = dot == kNpos ? core.size() + 1 : dot + 1;
    return true;
}

// Length first, then lexicographic: exact for arbitrarily long digit strings.
int compare_digit_strings(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) {
        return a.size() < b.size() ? -1 : 1;
    }
    if (a == b) {
        return 0;
    }
    return a < b ? -1 : 1;
}

bool is_valid_entry_key(const std::string& key) {
    size_t segments = 0;
    size_t start = 0;
    for (;;) {
        const size_t colon = key.find(':', start);
        const size_t end = colon == kNpos ? key.size() : colon;
        if (end == start) {
            return false; /* empty segment */
        }
        ++segments;
        if (colon == kNpos) {
            return segments == 6;
        }
        start = colon + 1;
    }
}

const std::string* context_field(const TargetContext& ctx, const std::string& name) {
    if (name == "env") return &ctx.env;
    if (name == "app_id") return &ctx.app_id;
    if (name == "platform") return &ctx.platform;
    if (name == "app_version") return &ctx.app_version;
    if (name == "os_version") return &ctx.os_version;
    return nullptr;
}

// Leaf operands are strings or integers (compared as their decimal string); anything else is a type mismatch.
bool leaf_operand(const mini_json::Value* v, std::string& out) {
    if (v == nullptr) {
        return false;
    }
    if (v->is_string()) {
        out = v->as_string();
        return true;
    }
    if (v->is_int()) {
        out = std::to_string(v->as_int());
        return true;
    }
    return false;
}

TriBool from_bool(bool value) {
    return value ? TriBool::True : TriBool::False;
}

// Resolves `field` against the context; an unknown field or an empty value is Unknown.
bool resolve_field(const mini_json::Value& expr, const TargetContext& ctx, std::string& out) {
    const mini_json::Value* field = expr.find("field");
    if (field == nullptr || !field->is_string()) {
        return false;
    }
    const std::string* value = context_field(ctx, field->as_string());
    if (value == nullptr || value->empty()) {
        return false;
    }
    out = *value;
    return true;
}

TriBool eval_leaf(const std::string& op, const mini_json::Value& expr, const TargetContext& ctx) {
    std::string field;
    std::string value;
    if (!resolve_field(expr, ctx, field) || !leaf_operand(expr.find("value"), value)) {
        return TriBool::Unknown;
    }
    if (op == "eq") return from_bool(field == value);
    if (op == "neq") return from_bool(field != value);
    /* Phase 2C-0 Option A: all eight ordering operators compare segmented versions; a non-version operand
     * on either side is Unknown (fail-closed skip) instead of ASCII string order. */
    bool valid = false;
    const int cmp = compare_versions(field, value, &valid);
    if (!valid) {
        return TriBool::Unknown;
    }
    if (op == "gte" || op == "semver_gte") return from_bool(cmp >= 0);
    if (op == "gt" || op == "semver_gt") return from_bool(cmp > 0);
    if (op == "lte" || op == "semver_lte") return from_bool(cmp <= 0);
    return from_bool(cmp < 0); /* lt, semver_lt */
}

TriBool eval_in(const mini_json::Value& expr, const TargetContext& ctx) {
    std::string field;
    if (!resolve_field(expr, ctx, field)) {
        return TriBool::Unknown;
    }
    const mini_json::Value* values = expr.find("values");
    if (values == nullptr || !values->is_array()) {
        return TriBool::Unknown;
    }
    bool found = false;
    for (const auto& item : values->as_array()) {
        std::string candidate;
        if (!leaf_operand(&item, candidate)) {
            return TriBool::Unknown;
        }
        found = found || candidate == field;
    }
    return from_bool(found);
}

TriBool tri_and(TriBool a, TriBool b) {
    if (a == TriBool::False || b == TriBool::False) return TriBool::False;
    if (a == TriBool::Unknown || b == TriBool::Unknown) return TriBool::Unknown;
    return TriBool::True;
}

TriBool tri_or(TriBool a, TriBool b) {
    if (a == TriBool::True || b == TriBool::True) return TriBool::True;
    if (a == TriBool::Unknown || b == TriBool::Unknown) return TriBool::Unknown;
    return TriBool::False;
}

std::string string_or_empty(const mini_json::Value* v) {
    return (v != nullptr && v->is_string()) ? v->as_string() : std::string();
}

int64_t int_or_zero(const mini_json::Value* v) {
    return (v != nullptr && v->is_int()) ? v->as_int() : 0;
}

bool is_valid_version(const std::string& text) {
    VersionParts parts;
    return split_version(text, parts);
}

struct ResourceSlot {
    std::string page_id;
    std::string delivery_key;
    std::string resource_id;
    std::string file_type;
    int64_t priority = 0;
};

// Structural entry validation: everything that makes an entry skippable on its own (Spec §4.1 rule 2).
bool parse_entry(const mini_json::Value& entry, const ResourceSlot& slot, const TargetContext& ctx, CatalogEntry& out) {
    if (!entry.is_object()) {
        return false;
    }
    out.entry_key = string_or_empty(entry.find("entry_key"));
    if (!is_valid_entry_key(out.entry_key)) {
        return false;
    }
    const mini_json::Value* version = entry.find("version");
    if (version != nullptr && version->is_string()) {
        out.version = version->as_string();
    } else if (version != nullptr && version->is_int() && version->as_int() >= 0) {
        out.version = std::to_string(version->as_int());
    } else {
        return false;
    }
    if (!is_valid_version(out.version)) {
        return false;
    }
    const mini_json::Value* artifact = entry.find("artifact");
    if (artifact == nullptr || !artifact->is_object()) {
        return false;
    }
    out.url = string_or_empty(artifact->find("url"));
    out.md5 = string_or_empty(artifact->find("md5"));
    if (out.url.empty() || !is_valid_md5_lower32(out.md5)) {
        return false;
    }
    out.size = int_or_zero(artifact->find("size"));
    out.script = string_or_empty(artifact->find("script"));
    // Phase 2C-1 optional delivery fields: a wrong JSON type skips the entry (fail-closed at entry level).
    const mini_json::Value* local_path = artifact->find("local_path");
    if (local_path != nullptr && !local_path->is_null()) {
        if (!local_path->is_string()) {
            return false;
        }
        out.local_path = local_path->as_string();
        out.explicit_delivery_mode = true;
    }
    const mini_json::Value* need_download = artifact->find("need_download");
    if (need_download != nullptr && !need_download->is_null()) {
        if (!need_download->is_bool()) {
            return false;
        }
        out.need_download = need_download->as_bool();
        out.explicit_delivery_mode = true;
    }
    const mini_json::Value* meta = entry.find("meta");
    if (meta == nullptr || !meta->is_object()) {
        return false;
    }
    out.role = string_or_empty(meta->find("role"));
    if (out.role != "base" && out.role != "ability") {
        return false;
    }
    out.ability_name = string_or_empty(meta->find("ability_name"));
    if (out.role == "ability" && out.ability_name.empty()) {
        return false;
    }
    // Strict meta.semver: an explicit value that is neither null nor a valid non-empty version string skips the
    // entry; missing / null / "" fall back to the raw version (Phase 2C-0 Spec §2.3.2).
    const mini_json::Value* semver_val = meta->find("semver");
    if (semver_val != nullptr && !semver_val->is_null() && !semver_val->is_string()) {
        return false;
    }
    const std::string declared_semver = string_or_empty(semver_val);
    if (!declared_semver.empty() && !is_valid_version(declared_semver)) {
        return false;
    }
    out.semver = !declared_semver.empty() ? declared_semver : out.version;
    out.min_base_version = string_or_empty(meta->find("min_base_version")); /* missing / null -> "" */
    const mini_json::Value* apis = meta->find("apis");
    if (apis != nullptr && apis->is_array()) {
        for (const auto& api : apis->as_array()) {
            if (!api.is_string()) {
                out.apis.clear(); /* malformed list degrades to "declares nothing" */
                break;
            }
            out.apis.push_back(api.as_string());
        }
    }
    const mini_json::Value* target = entry.find("target");
    if (target != nullptr && !target->is_null() && eval_target_expr(*target, ctx) != TriBool::True) {
        return false; /* fail-closed: False and Unknown both skip */
    }
    out.page_id = slot.page_id;
    out.delivery_key = slot.delivery_key;
    out.resource_id = slot.resource_id;
    out.file_type = slot.file_type;
    out.priority = slot.priority;
    return true;
}

// Deterministic tie-break (Spec §4.1 rule 3): semver, then resource priority, then greatest entry_key.
bool beats(const CatalogEntry& a, const CatalogEntry& b) {
    bool valid = false;
    const int cmp = compare_versions(a.semver, b.semver, &valid);
    if (!valid) {
        return false;
    }
    if (cmp != 0) {
        return cmp > 0;
    }
    if (a.priority != b.priority) {
        return a.priority > b.priority;
    }
    return a.entry_key > b.entry_key;
}

}  // namespace

int compare_versions(const std::string& a, const std::string& b, bool* out_valid) {
    VersionParts pa;
    VersionParts pb;
    const bool valid = split_version(a, pa) && split_version(b, pb);
    if (out_valid != nullptr) {
        *out_valid = valid;
    }
    if (!valid) {
        return 0;
    }
    size_t ia = 0;
    size_t ib = 0;
    for (;;) {
        std::string sa;
        std::string sb;
        const bool has_a = next_segment(pa.core, ia, sa);
        const bool has_b = next_segment(pb.core, ib, sb);
        if (!has_a && !has_b) {
            break;
        }
        const int cmp = compare_digit_strings(has_a ? sa : std::string(), has_b ? sb : std::string());
        if (cmp != 0) {
            return cmp;
        }
    }
    if (!pa.has_pre && !pb.has_pre) {
        return 0;
    }
    if (!pa.has_pre) {
        return 1; /* release > pre-release */
    }
    if (!pb.has_pre) {
        return -1;
    }
    return pa.pre == pb.pre ? 0 : (pa.pre < pb.pre ? -1 : 1);
}

bool is_valid_md5_lower32(const std::string& s) {
    return s.size() == 32 && std::all_of(s.begin(), s.end(), [](unsigned char c) { return is_lower_hex(static_cast<char>(c)); });
}

TriBool eval_target_expr(const mini_json::Value& expr, const TargetContext& ctx) {
    if (!expr.is_object()) {
        return TriBool::Unknown;
    }
    const mini_json::Value* op = expr.find("op");
    if (op == nullptr || !op->is_string()) {
        return TriBool::Unknown;
    }
    const std::string name = op->as_string();
    if (name == "not") {
        const mini_json::Value* arg = expr.find("arg");
        if (arg == nullptr || !arg->is_object()) {
            return TriBool::Unknown;
        }
        const TriBool value = eval_target_expr(*arg, ctx);
        if (value == TriBool::Unknown) return TriBool::Unknown;
        return value == TriBool::True ? TriBool::False : TriBool::True;
    }
    if (name == "and" || name == "or") {
        const mini_json::Value* args = expr.find("args");
        if (args == nullptr || !args->is_array()) {
            return TriBool::Unknown;
        }
        TriBool acc = name == "and" ? TriBool::True : TriBool::False;
        for (const auto& item : args->as_array()) {
            const TriBool value = eval_target_expr(item, ctx);
            acc = name == "and" ? tri_and(acc, value) : tri_or(acc, value);
        }
        return acc;
    }
    if (name == "in") {
        return eval_in(expr, ctx);
    }
    if (name == "eq" || name == "neq" || name == "gte" || name == "gt" || name == "lte" || name == "lt" ||
        name == "semver_gte" || name == "semver_gt" || name == "semver_lte" || name == "semver_lt") {
        return eval_leaf(name, expr, ctx);
    }
    return TriBool::Unknown;
}

CatalogParseResult parse_catalog_json(const char* json, size_t len, const TargetContext& ctx) {
    CatalogParseResult result;
    if (json == nullptr || len == 0) {
        result.error = "empty catalog document";
        return result;
    }
    mini_json::Value root;
    std::string parse_error;
    if (!mini_json::parse(json, len, root, parse_error)) {
        result.error = "malformed catalog json: " + parse_error;
        return result;
    }
    if (!root.is_object()) {
        result.error = "catalog root is not an object";
        return result;
    }
    const mini_json::Value* schema = root.find("schema_version");
    if (schema == nullptr || !schema->is_int() || schema->as_int() != 2) {
        result.error = "unsupported schema_version";
        return result;
    }
    const mini_json::Value* scope = root.find("scope");
    if (scope == nullptr || !scope->is_object()) {
        result.scope_mismatch = true;
        result.error = "catalog scope missing";
        return result;
    }
    const std::string scope_env = string_or_empty(scope->find("env"));
    const std::string scope_app = string_or_empty(scope->find("app_id"));
    const std::string scope_platform = string_or_empty(scope->find("platform"));
    if (scope_env.empty() || scope_env != ctx.env || scope_app.empty() || scope_app != ctx.app_id ||
        scope_platform.empty() || scope_platform != ctx.platform) {
        result.scope_mismatch = true;
        result.error = "catalog scope does not match the engine context";
        return result;
    }
    const mini_json::Value* pages = root.find("pages");
    if (pages == nullptr || !pages->is_array()) {
        result.error = "catalog pages is not an array";
        return result;
    }

    CatalogSnapshot& snapshot = result.snapshot;
    snapshot.bundle_version = string_or_empty(root.find("bundle_version"));
    std::vector<CatalogEntry> bases;
    std::vector<CatalogEntry> ability_candidates;
    for (const auto& page : pages->as_array()) {
        if (!page.is_object()) {
            continue;
        }
        const std::string page_id = string_or_empty(page.find("page_id"));
        const mini_json::Value* resources = page.find("resources");
        if (resources == nullptr || !resources->is_array()) {
            continue;
        }
        for (const auto& resource : resources->as_array()) {
            if (!resource.is_object()) {
                continue;
            }
            ResourceSlot slot;
            slot.page_id = page_id;
            slot.delivery_key = string_or_empty(resource.find("delivery_key"));
            slot.resource_id = string_or_empty(resource.find("resource_id"));
            slot.file_type = string_or_empty(resource.find("file_type"));
            slot.priority = int_or_zero(resource.find("priority"));
            const mini_json::Value* entries = resource.find("entries");
            if (entries == nullptr || !entries->is_array()) {
                continue;
            }
            for (const auto& entry : entries->as_array()) {
                CatalogEntry parsed;
                if (slot.file_type != "js" || !parse_entry(entry, slot, ctx, parsed)) {
                    ++result.skipped_entries;
                    continue;
                }
                if (parsed.role == "base") {
                    bases.push_back(parsed);
                } else {
                    ability_candidates.push_back(parsed);
                }
            }
        }
    }

    if (bases.empty()) {
        result.skipped_entries += static_cast<int>(ability_candidates.size()); /* no base: every ability is skipped */
        result.accepted = true;
        snapshot.accepted = true;
        return result;
    }
    const CatalogEntry* winner = &bases[0];
    for (const CatalogEntry& candidate : bases) {
        if (beats(candidate, *winner)) {
            winner = &candidate;
        }
    }
    snapshot.base = *winner;
    snapshot.has_base = true;
    // Spec §4.1 rule 3: every ability must declare a valid min_base_version <= base.semver. A missing,
    // empty or malformed value is invalid and skips the entry -- there is no exemption. The gate runs BEFORE
    // the same-ability winner selection so an incompatible higher version can never shadow a compatible
    // lower one (Phase 2A-Fix #1); tie-break losers among compatible candidates are not skipped entries.
    std::map<std::string, CatalogEntry> abilities;
    for (const CatalogEntry& candidate : ability_candidates) {
        bool valid = false;
        const int cmp = compare_versions(candidate.min_base_version, snapshot.base.semver, &valid);
        if (!valid || cmp > 0) {
            ++result.skipped_entries;
            continue;
        }
        auto it = abilities.find(candidate.ability_name);
        if (it == abilities.end()) {
            abilities.emplace(candidate.ability_name, candidate);
        } else if (beats(candidate, it->second)) {
            it->second = candidate;
        }
    }
    for (auto& [name, ability] : abilities) {
        snapshot.abilities.push_back(ability);
    }
    std::sort(snapshot.abilities.begin(), snapshot.abilities.end(),
              [](const CatalogEntry& a, const CatalogEntry& b) { return a.ability_name < b.ability_name; });
    result.accepted = true;
    snapshot.accepted = true;
    return result;
}

}  // namespace mde
