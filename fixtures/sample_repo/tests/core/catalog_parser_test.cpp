// Catalog document protocol (Spec §4.1): strict semver comparator, 3-valued targeting evaluator, and the
// whole-document / entry-level validation + deterministic winner selection rules, frozen by 14 golden vectors.
#include "mde_check.h"
#include "mini_json.hpp"

#include "../../core/src/mde_internal.hpp"

#include <algorithm>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#ifdef MDE_TEST_ALLOC_COUNTERS
extern "C" size_t mde_test_live_buffers(void);
#endif

namespace {

std::string read_file_all(const std::string& path) {
    std::ifstream ifs(path, std::ios::binary);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

bool parse_json(const std::string& text, mini_json::Value& out) {
    std::string err;
    return mini_json::parse(text, out, err);
}

std::string string_or_empty(const mini_json::Value* v) {
    return (v != nullptr && v->is_string()) ? v->as_string() : std::string();
}

bool bool_or_false(const mini_json::Value* v) {
    return (v != nullptr && v->is_bool()) ? v->as_bool() : false;
}

int int_or_zero(const mini_json::Value* v) {
    return (v != nullptr && v->is_int()) ? static_cast<int>(v->as_int()) : 0;
}

std::vector<std::string> string_list(const mini_json::Value* v) {
    std::vector<std::string> out;
    if (v != nullptr && v->is_array()) {
        for (const auto& item : v->as_array()) {
            out.push_back(string_or_empty(&item));
        }
    }
    return out;
}

mde::TargetContext context_from(const mini_json::Value& obj) {
    mde::TargetContext ctx;
    ctx.env = string_or_empty(obj.find("env"));
    ctx.app_id = string_or_empty(obj.find("app_id"));
    ctx.platform = string_or_empty(obj.find("platform"));
    ctx.app_version = string_or_empty(obj.find("app_version"));
    ctx.os_version = string_or_empty(obj.find("os_version"));
    return ctx;
}

mde::TargetContext default_context() {
    mde::TargetContext ctx;
    ctx.env = "prod";
    ctx.app_id = "app.mde";
    ctx.platform = "ios";
    ctx.app_version = "10.5.0";
    ctx.os_version = "17.2";
    return ctx;
}

mde::CatalogParseResult parse_doc(const std::string& json, const mde::TargetContext& ctx) {
    return mde::parse_catalog_json(json.data(), json.size(), ctx);
}

// Derives the expected scope-mismatch flag independently: the document parses, is schema 2, and one of the
// three scope keys disagrees with the context (or is missing).
bool expect_scope_mismatch(const std::string& catalog, const mde::TargetContext& ctx) {
    mini_json::Value root;
    if (!parse_json(catalog, root) || !root.is_object()) {
        return false;
    }
    const mini_json::Value* schema = root.find("schema_version");
    if (schema == nullptr || !schema->is_int() || schema->as_int() != 2) {
        return false;
    }
    const mini_json::Value* scope = root.find("scope");
    if (scope == nullptr || !scope->is_object()) {
        return true;
    }
    return string_or_empty(scope->find("env")) != ctx.env || string_or_empty(scope->find("app_id")) != ctx.app_id ||
           string_or_empty(scope->find("platform")) != ctx.platform;
}

// The bundle_version copied into an accepted snapshot ("" when the document is rejected or omits it).
std::string expected_bundle_version(const std::string& catalog, bool accepted) {
    if (!accepted) {
        return "";
    }
    mini_json::Value root;
    if (!parse_json(catalog, root) || !root.is_object()) {
        return "<unparseable>";
    }
    return string_or_empty(root.find("bundle_version"));
}

const char* kDocPrefix = "{\"schema_version\":2,\"scope\":{\"env\":\"prod\",\"app_id\":\"app.mde\",\"platform\":\"ios\"},"
                         "\"bundle_version\":\"7\",\"pages\":[{\"page_id\":\"pg\",\"biz_id\":\"bz\",\"resources\":[";

std::string doc(const std::string& resources) {
    return std::string(kDocPrefix) + resources + "]}]}";
}

const char* kBaseArtifact = "\"artifact\":{\"url\":\"u\",\"md5\":\"00000000000000000000000000000000\"},\"meta\":{\"role\":\"base\"}}]}";

std::string base_slot(const std::string& version_json) {
    return std::string("{\"delivery_key\":\"b\",\"file_type\":\"js\",\"resource_id\":\"base\",\"priority\":1,"
                       "\"entries\":[{\"entry_key\":\"pg:b:js:base:1.0.0:ios\",\"version\":") +
           version_json + "," + kBaseArtifact;
}

const std::string kBase = base_slot("\"1.0.0\"");

const char* kAbilityPrefix = "{\"delivery_key\":\"m\",\"file_type\":\"js\",\"resource_id\":\"m\",\"priority\":1,"
                             "\"entries\":[{\"entry_key\":\"pg:m:js:m:1.0.0:ios\",\"version\":\"1.0.0\","
                             "\"artifact\":{\"url\":\"u2\",\"md5\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\",\"size\":7},";

void check_version_order(const std::string& a, const std::string& b, int expected_sign) {
    bool valid = false;
    const int cmp = mde::compare_versions(a, b, &valid);
    MDE_CHECK(valid);
    MDE_CHECK(((cmp > 0) - (cmp < 0)) == expected_sign);
    bool reverse_valid = true;
    const int reverse = mde::compare_versions(b, a, &reverse_valid);
    MDE_CHECK(reverse_valid);
    MDE_CHECK(((reverse > 0) - (reverse < 0)) == -expected_sign);
}

void check_eval(const std::string& expr_json, const mde::TargetContext& ctx, mde::TriBool want) {
    mini_json::Value expr;
    const bool parsed = parse_json(expr_json, expr);
    MDE_CHECK(parsed);
    const mde::TriBool got = parsed ? mde::eval_target_expr(expr, ctx) : mde::TriBool::False;
    if (got != want) {
        std::fprintf(stderr, "eval_target_expr(%s) => %d, want %d\n", expr_json.c_str(), static_cast<int>(got),
                     static_cast<int>(want));
    }
    MDE_CHECK(got == want);
}

}  // namespace

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    MDE_SET_VECTOR_FILE("spec/vectors/phase2a_catalog_vectors.json");

    /* ---- compare_versions: exact digit strings, no int64 / double fallback ---- */
    check_version_order("1.999999999999999999998", "1.999999999999999999999", -1);
    check_version_order("1.2.0-beta", "1.2.0", -1);
    check_version_order("1.2.0-alpha", "1.2.0-beta", -1);
    check_version_order("1.2.0-beta", "1.2.1-alpha", -1);
    check_version_order("1.02.0", "1.2.0", 0);
    check_version_order("1.10.0", "1.9.0", 1);
    check_version_order("2.0", "1.99.99", 1);
    check_version_order("1.0", "1.0.0", 0);
    check_version_order("1.0.0", "1.0.0-rc.1", 1);
    check_version_order("99999999999999999999", "100000000000000000000", -1);
    bool valid = true;
    MDE_CHECK(mde::compare_versions("not-a-ver", "1.0.0", &valid) == 0 && valid == false);
    MDE_CHECK(mde::compare_versions("1.0.0", "", &valid) == 0 && valid == false);
    MDE_CHECK(mde::compare_versions("1..2", "1.0.0", &valid) == 0 && valid == false);
    MDE_CHECK(mde::compare_versions("-1.0", "1.0.0", &valid) == 0 && valid == false);
    MDE_CHECK(mde::compare_versions("1.0.0", "1.0.0", nullptr) == 0);
    MDE_CHECK(mde::compare_versions("1.0.0", "1.0.1", nullptr) < 0);

    /* ---- md5: exact 32 lowercase hex ---- */
    MDE_CHECK(mde::is_valid_md5_lower32("0123456789abcdef0123456789abcdef"));
    MDE_CHECK(mde::is_valid_md5_lower32("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"));
    MDE_CHECK(!mde::is_valid_md5_lower32("ABMDEF0123456789ABMDEF0123456789"));
    MDE_CHECK(!mde::is_valid_md5_lower32("0123456789abcdef0123456789abcde"));
    MDE_CHECK(!mde::is_valid_md5_lower32("0123456789abcdef0123456789abcdef0"));
    MDE_CHECK(!mde::is_valid_md5_lower32("0123456789abcdef0123456789abcdeg"));
    MDE_CHECK(!mde::is_valid_md5_lower32(""));

    /* ---- eval_target_expr: three-valued, fail-closed ---- */
    mde::TargetContext ctx = default_context();
    ctx.os_version = ""; /* an empty context field is Unknown, never "" */
    check_eval("{\"op\":\"eq\",\"field\":\"os_version\",\"value\":\"17.0\"}", ctx, mde::TriBool::Unknown);
    check_eval("{\"op\":\"eq\",\"field\":\"nope\",\"value\":\"x\"}", ctx, mde::TriBool::Unknown);
    check_eval("{\"op\":\"not\",\"arg\":{\"op\":\"eq\",\"field\":\"os_version\",\"value\":\"17.0\"}}", ctx, mde::TriBool::Unknown);
    check_eval("{\"op\":\"not\",\"arg\":{\"op\":\"eq\",\"field\":\"platform\",\"value\":\"ios\"}}", ctx, mde::TriBool::False);
    check_eval("{\"op\":\"and\",\"args\":[{\"op\":\"eq\",\"field\":\"platform\",\"value\":\"android\"},"
               "{\"op\":\"eq\",\"field\":\"os_version\",\"value\":\"17.0\"}]}",
               ctx, mde::TriBool::False);
    check_eval("{\"op\":\"and\",\"args\":[{\"op\":\"eq\",\"field\":\"platform\",\"value\":\"ios\"},"
               "{\"op\":\"eq\",\"field\":\"os_version\",\"value\":\"17.0\"}]}",
               ctx, mde::TriBool::Unknown);
    check_eval("{\"op\":\"or\",\"args\":[{\"op\":\"eq\",\"field\":\"platform\",\"value\":\"ios\"},"
               "{\"op\":\"eq\",\"field\":\"os_version\",\"value\":\"17.0\"}]}",
               ctx, mde::TriBool::True);
    check_eval("{\"op\":\"and\",\"args\":[]}", ctx, mde::TriBool::True);
    check_eval("{\"op\":\"or\",\"args\":[]}", ctx, mde::TriBool::False);
    check_eval("{\"op\":\"xor\",\"arg\":{\"op\":\"eq\",\"field\":\"platform\",\"value\":\"ios\"}}", ctx, mde::TriBool::Unknown);
    check_eval("\"not-an-object\"", ctx, mde::TriBool::Unknown);
    check_eval("{\"op\":\"eq\",\"field\":\"platform\",\"value\":{\"x\":1}}", ctx, mde::TriBool::Unknown);
    check_eval("{\"op\":\"eq\",\"field\":5,\"value\":\"ios\"}", ctx, mde::TriBool::Unknown);
    check_eval("{\"op\":\"and\",\"args\":\"nope\"}", ctx, mde::TriBool::Unknown);
    check_eval("{\"op\":\"in\",\"field\":\"platform\",\"values\":[\"ios\",\"android\"]}", ctx, mde::TriBool::True);
    check_eval("{\"op\":\"in\",\"field\":\"platform\",\"values\":[\"android\"]}", ctx, mde::TriBool::False);
    check_eval("{\"op\":\"in\",\"field\":\"platform\",\"values\":[{\"a\":1}]}", ctx, mde::TriBool::Unknown);
    check_eval("{\"op\":\"in\",\"field\":\"os_version\",\"values\":[\"17.0\"]}", ctx, mde::TriBool::Unknown);
    check_eval("{\"op\":\"semver_gte\",\"field\":\"app_version\",\"value\":\"10.0.0\"}", ctx, mde::TriBool::True);
    check_eval("{\"op\":\"semver_gte\",\"field\":\"app_version\",\"value\":\"11.0.0\"}", ctx, mde::TriBool::False);
    check_eval("{\"op\":\"semver_lt\",\"field\":\"app_version\",\"value\":\"11.0.0\"}", ctx, mde::TriBool::True);
    check_eval("{\"op\":\"semver_gte\",\"field\":\"app_version\",\"value\":\"bad\"}", ctx, mde::TriBool::Unknown);
    check_eval("{\"op\":\"semver_gte\",\"field\":\"os_version\",\"value\":\"1.0.0\"}", ctx, mde::TriBool::Unknown);
    check_eval("{\"op\":\"gte\",\"field\":\"app_version\",\"value\":\"10.5.0\"}", ctx, mde::TriBool::True);
    check_eval("{\"op\":\"lte\",\"field\":\"app_version\",\"value\":\"10.5.0\"}", ctx, mde::TriBool::True);
    check_eval("{\"op\":\"neq\",\"field\":\"platform\",\"value\":\"android\"}", ctx, mde::TriBool::True);
    mde::TargetContext int_ctx = default_context();
    int_ctx.app_version = "10";
    check_eval("{\"op\":\"eq\",\"field\":\"app_version\",\"value\":10}", int_ctx, mde::TriBool::True); /* int == decimal string */
    check_eval("{\"op\":\"in\",\"field\":\"app_version\",\"values\":[9,10]}", int_ctx, mde::TriBool::True);

    /* ---- Phase 2C-0 Option A: symmetric ordering operators use segmented version comparison ---- */
    mde::TargetContext os9 = default_context();
    os9.os_version = "9";
    check_eval("{\"op\":\"gte\",\"field\":\"os_version\",\"value\":14}", os9, mde::TriBool::False); /* ASCII "9" >= "14" is wrong */
    check_eval("{\"op\":\"lte\",\"field\":\"os_version\",\"value\":\"9\"}", os9, mde::TriBool::True);
    mde::TargetContext os14 = default_context();
    os14.os_version = "14";
    check_eval("{\"op\":\"gte\",\"field\":\"os_version\",\"value\":14}", os14, mde::TriBool::True);
    check_eval("{\"op\":\"gt\",\"field\":\"os_version\",\"value\":\"9\"}", os14, mde::TriBool::True);
    check_eval("{\"op\":\"lt\",\"field\":\"os_version\",\"value\":\"9\"}", os14, mde::TriBool::False);
    check_eval("{\"op\":\"lte\",\"field\":\"os_version\",\"value\":\"9\"}", os14, mde::TriBool::False);
    mde::TargetContext os15 = default_context();
    os15.os_version = "15";
    check_eval("{\"op\":\"gte\",\"field\":\"os_version\",\"value\":14}", os15, mde::TriBool::True);
    mde::TargetContext os81 = default_context();
    os81.os_version = "8.1";
    check_eval("{\"op\":\"lte\",\"field\":\"os_version\",\"value\":\"9\"}", os81, mde::TriBool::True);
    mde::TargetContext app95 = default_context();
    app95.app_version = "9.5.0";
    check_eval("{\"op\":\"gte\",\"field\":\"app_version\",\"value\":\"10.0.0\"}", app95, mde::TriBool::False); /* ASCII "9.5.0" >= "10.0.0" is wrong */
    check_eval("{\"op\":\"lt\",\"field\":\"app_version\",\"value\":\"10.0.0\"}", app95, mde::TriBool::True);
    check_eval("{\"op\":\"gt\",\"field\":\"app_version\",\"value\":\"10.0.0\"}", app95, mde::TriBool::False);
    mde::TargetContext app10 = default_context();
    app10.app_version = "10.0.0";
    check_eval("{\"op\":\"gte\",\"field\":\"app_version\",\"value\":\"10.0.0\"}", app10, mde::TriBool::True);
    check_eval("{\"op\":\"gt\",\"field\":\"app_version\",\"value\":\"10.0.0\"}", app10, mde::TriBool::False);
    check_eval("{\"op\":\"lte\",\"field\":\"app_version\",\"value\":\"10.0.0\"}", app10, mde::TriBool::True);
    check_eval("{\"op\":\"semver_gt\",\"field\":\"app_version\",\"value\":\"9.5.0\"}", app10, mde::TriBool::True);
    check_eval("{\"op\":\"semver_lte\",\"field\":\"app_version\",\"value\":\"9.5.0\"}", app10, mde::TriBool::False);
    check_eval("{\"op\":\"semver_gt\",\"field\":\"app_version\",\"value\":\"10.0.0\"}", app10, mde::TriBool::False);
    mde::TargetContext pre = default_context();
    pre.app_version = "1.2.0-beta";
    check_eval("{\"op\":\"semver_lte\",\"field\":\"app_version\",\"value\":\"1.2.0\"}", pre, mde::TriBool::True); /* pre-release < release */
    check_eval("{\"op\":\"semver_gt\",\"field\":\"app_version\",\"value\":\"1.2.0\"}", pre, mde::TriBool::False);
    mde::TargetContext lead = default_context();
    lead.os_version = "007";
    check_eval("{\"op\":\"gte\",\"field\":\"os_version\",\"value\":\"7\"}", lead, mde::TriBool::True); /* leading zeros stripped */
    /* Non-version operands under an ordering operator are Unknown (fail-closed skip), never ASCII order. */
    check_eval("{\"op\":\"gte\",\"field\":\"env\",\"value\":\"prod\"}", default_context(), mde::TriBool::Unknown);
    check_eval("{\"op\":\"lte\",\"field\":\"env\",\"value\":\"zzz\"}", default_context(), mde::TriBool::Unknown);
    check_eval("{\"op\":\"gt\",\"field\":\"app_version\",\"value\":\"not-a-ver\"}", default_context(), mde::TriBool::Unknown);
    check_eval("{\"op\":\"lt\",\"field\":\"os_version\",\"value\":\"2026.06.04\"}", default_context(), mde::TriBool::True); /* "17.2" < "2026.06.04" */

    /* ---- 14 golden vectors ---- */
    const std::string raw = read_file_all("spec/vectors/phase2a_catalog_vectors.json");
    MDE_CHECK(!raw.empty());
    mini_json::Value vectors;
    MDE_CHECK(parse_json(raw, vectors));
    if (vectors.is_array()) {
        for (const auto& item : vectors.as_array()) {
            MDE_RECORD_VECTOR();
            const mde::TargetContext vctx = context_from(*item.find("context"));
            const std::string catalog = string_or_empty(item.find("catalog_raw"));
            const mini_json::Value* expected = item.find("expected");
            MDE_CHECK(expected != nullptr && expected->is_object());
            if (expected == nullptr || !expected->is_object()) {
                continue;
            }
            const mde::CatalogParseResult r = parse_doc(catalog, vctx);
            const bool want_accepted = bool_or_false(expected->find("accepted"));
            MDE_CHECK(r.accepted == want_accepted);
            MDE_CHECK(r.snapshot.accepted == want_accepted);
            MDE_CHECK(r.snapshot.has_base == bool_or_false(expected->find("has_base")));
            MDE_CHECK(r.snapshot.bundle_version == expected_bundle_version(catalog, want_accepted));
            MDE_CHECK(r.scope_mismatch == expect_scope_mismatch(catalog, vctx));
            if (want_accepted) {
                MDE_CHECK(r.error.empty());
                MDE_CHECK(!r.snapshot.has_base || r.snapshot.base.version == string_or_empty(expected->find("base_version")));
                MDE_CHECK(!r.snapshot.has_base || r.snapshot.base.role == "base");
            } else {
                MDE_CHECK(!r.error.empty());
                MDE_CHECK(r.snapshot.abilities.empty());
            }
            std::vector<std::string> got_abilities;
            for (const auto& ability : r.snapshot.abilities) {
                got_abilities.push_back(ability.ability_name);
                MDE_CHECK(ability.role == "ability");
            }
            MDE_CHECK(got_abilities == string_list(expected->find("abilities")));
            MDE_CHECK(std::is_sorted(got_abilities.begin(), got_abilities.end()));
            MDE_CHECK(std::adjacent_find(got_abilities.begin(), got_abilities.end()) == got_abilities.end());
            const mini_json::Value* checks = expected->find("callable_checks");
            if (checks != nullptr && checks->is_array()) {
                for (const auto& check : checks->as_array()) {
                    const std::string ability = string_or_empty(check.find("ability"));
                    const std::string api = string_or_empty(check.find("api"));
                    MDE_CHECK(r.snapshot.is_callable(ability, api) == bool_or_false(check.find("callable")));
                }
            }
            MDE_CHECK(r.skipped_entries == int_or_zero(expected->find("skipped_entries")));
        }
    }

    /* ---- normalization of missing / null optional fields + integer versions (synthetic document) ---- */
    const std::string normalized = base_slot("3") + ",{\"delivery_key\":\"m\",\"file_type\":\"js\",\"resource_id\":\"m\","
        "\"priority\":1,\"min_runtime_version\":null,\"entries\":[{\"entry_key\":\"pg:m:js:m:1.0.0:ios\",\"version\":3,"
        "\"target\":null,\"artifact\":{\"url\":\"u2\",\"md5\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\",\"size\":7},"
        "\"meta\":{\"role\":\"ability\",\"ability_name\":\"m\",\"min_base_version\":\"3\",\"apis\":{\"oops\":1}}}]}";
    mde::CatalogParseResult nr = parse_doc(doc(normalized), default_context());
    MDE_CHECK(nr.accepted && nr.snapshot.has_base && nr.error.empty());
    MDE_CHECK(nr.snapshot.base.version == "3" && nr.snapshot.base.semver == "3" && nr.snapshot.base.size == 0);
    MDE_CHECK(nr.snapshot.abilities.size() == 1u);
    if (nr.snapshot.abilities.size() == 1u) {
        const mde::CatalogEntry& m = nr.snapshot.abilities[0];
        MDE_CHECK(m.ability_name == "m" && m.version == "3" && m.semver == "3" && m.size == 7);
        MDE_CHECK(m.min_base_version == "3" && m.apis.empty() && m.url == "u2");
        MDE_CHECK(m.page_id == "pg" && m.delivery_key == "m" && m.resource_id == "m" && m.file_type == "js");
        MDE_CHECK(m.priority == 1 && m.script.empty());
    }
    MDE_CHECK(nr.snapshot.is_callable("m", "x") == false);
    MDE_CHECK(nr.snapshot.find_ability("m") != nullptr && nr.snapshot.find_ability("base") == nullptr);
    MDE_CHECK(nr.skipped_entries == 0); /* explicit min_base_version "3" is satisfied by the integer base 3 */

    // The same ability with an explicit min_base_version above the base is skipped instead.
    const std::string too_high = kBase + "," + std::string(kAbilityPrefix) +
        "\"meta\":{\"role\":\"ability\",\"ability_name\":\"m\",\"min_base_version\":\"1.0.1\",\"apis\":[\"x\"]}}]}";
    mde::CatalogParseResult th = parse_doc(doc(too_high), default_context());
    MDE_CHECK(th.accepted && th.snapshot.has_base && th.snapshot.abilities.empty() && th.skipped_entries == 1);

    /* Phase 2A-Fix #1 (Spec §4.1 rule 3 ordering): the min_base_version gate must run before the
     * same-ability winner selection -- otherwise an incompatible higher version shadows the compatible
     * lower one and the ability disappears altogether. */
    const auto demo_version = [](const char* version, const char* min_base, const char* md5) {
        return std::string(",{\"delivery_key\":\"m\",\"file_type\":\"js\",\"resource_id\":\"m\",\"priority\":1,\"entries\":[{"
                           "\"entry_key\":\"pg:m:js:m:") + version + ":ios\",\"version\":\"" + version + "\","
                           "\"artifact\":{\"url\":\"u2\",\"md5\":\"" + md5 + "\",\"size\":7},"
                           "\"meta\":{\"role\":\"ability\",\"ability_name\":\"demo\",\"min_base_version\":\"" + min_base +
                           "\",\"apis\":[\"x\"]}}]}";
    };
    mde::CatalogParseResult shadowed = parse_doc(
        doc(kBase + demo_version("2.0.0", "2.0.0", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa") +
            demo_version("1.0.0", "1.0.0", "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb")),
        default_context());
    MDE_CHECK(shadowed.accepted && shadowed.snapshot.has_base && shadowed.error.empty());
    MDE_CHECK(shadowed.snapshot.abilities.size() == 1u);
    if (shadowed.snapshot.abilities.size() == 1u) {
        MDE_CHECK(shadowed.snapshot.abilities[0].ability_name == "demo");
        MDE_CHECK(shadowed.snapshot.abilities[0].version == "1.0.0" && shadowed.snapshot.abilities[0].url == "u2");
    }
    MDE_CHECK(shadowed.skipped_entries == 1); /* only the incompatible 2.0.0 candidate is a skipped entry */
    MDE_CHECK(shadowed.snapshot.is_callable("demo", "x"));

    /* Stage ③ #7 (Spec §4.1 rule 3): every ability needs a valid min_base_version <= base.semver -- a
     * missing, empty, null or malformed one skips the entry instead of being waved through. */
    const auto ability_with_min_base = [](const std::string& min_base_json) {
        return kBase + "," + std::string(kAbilityPrefix) + "\"meta\":{\"role\":\"ability\",\"ability_name\":\"m\"," +
               (min_base_json.empty() ? std::string() : "\"min_base_version\":" + min_base_json + ",") +
               "\"apis\":[\"x\"]}}]}";
    };
    for (const std::string& min_base : {std::string(), std::string("\"\""), std::string("null"), std::string("\"nope\"")}) {
        mde::CatalogParseResult r = parse_doc(doc(ability_with_min_base(min_base)), default_context());
        MDE_CHECK(r.accepted && r.snapshot.has_base && r.error.empty());
        MDE_CHECK(r.snapshot.abilities.empty() && r.skipped_entries == 1 && !r.snapshot.is_callable("m", "x"));
    }

    /* ---- strict meta.semver: explicit non-string / non-null or invalid values skip the entry ---- */
    const auto ability_with_semver = [](const std::string& semver_json) {
        return kBase + "," + std::string(kAbilityPrefix) + "\"meta\":{\"role\":\"ability\",\"ability_name\":\"m\"," +
               (semver_json.empty() ? std::string() : "\"semver\":" + semver_json + ",") +
               "\"min_base_version\":\"1.0.0\",\"apis\":[\"x\"]}}]}";
    };
    for (const std::string& semver : {std::string("\"not-a-ver\""), std::string("2"), std::string("true"), std::string("[]")}) {
        mde::CatalogParseResult r = parse_doc(doc(ability_with_semver(semver)), default_context());
        MDE_CHECK(r.accepted && r.snapshot.has_base && r.error.empty());
        MDE_CHECK(r.snapshot.abilities.empty() && r.skipped_entries == 1 && !r.snapshot.is_callable("m", "x"));
    }
    for (const std::string& semver : {std::string(), std::string("null"), std::string("\"\"")}) {
        mde::CatalogParseResult r = parse_doc(doc(ability_with_semver(semver)), default_context());
        MDE_CHECK(r.accepted && r.snapshot.has_base && r.error.empty() && r.skipped_entries == 0);
        MDE_CHECK(r.snapshot.abilities.size() == 1u);
        if (r.snapshot.abilities.size() == 1u) {
            MDE_CHECK(r.snapshot.abilities[0].semver == "1.0.0" && r.snapshot.abilities[0].version == "1.0.0");
        }
    }
    mde::CatalogParseResult explicit_semver = parse_doc(doc(ability_with_semver("\"2.3.0\"")), default_context());
    MDE_CHECK(explicit_semver.accepted && explicit_semver.skipped_entries == 0 && explicit_semver.snapshot.abilities.size() == 1u);
    if (explicit_semver.snapshot.abilities.size() == 1u) {
        MDE_CHECK(explicit_semver.snapshot.abilities[0].semver == "2.3.0"); /* a valid declared semver wins over version */
    }

    /* ---- deterministic winner selection rules (2) priority then (3) greatest entry_key ---- */
    const auto base_with = [](const std::string& key, int priority) {
        return "{\"delivery_key\":\"b" + key + "\",\"file_type\":\"js\",\"resource_id\":\"base\",\"priority\":" +
               std::to_string(priority) + ",\"entries\":[{\"entry_key\":\"pg:" + key + ":js:base:1.0.0:ios\","
               "\"version\":\"1.0.0\",\"artifact\":{\"url\":\"u\",\"md5\":\"00000000000000000000000000000001\"},"
               "\"meta\":{\"role\":\"base\"}}]}";
    };
    mde::CatalogParseResult by_priority = parse_doc(doc(base_with("z", 1) + "," + base_with("a", 2) + "," + base_with("m", 1)),
                                                     default_context());
    MDE_CHECK(by_priority.accepted && by_priority.snapshot.has_base && by_priority.snapshot.base.entry_key == "pg:a:js:base:1.0.0:ios");
    MDE_CHECK(by_priority.skipped_entries == 0); /* tie-break losers are not skipped entries */
    mde::CatalogParseResult by_key = parse_doc(doc(base_with("aaa", 1) + "," + base_with("zzz", 1)), default_context());
    MDE_CHECK(by_key.accepted && by_key.snapshot.base.entry_key == "pg:zzz:js:base:1.0.0:ios");

    /* ---- entry-level skips poison neither siblings nor the document ---- */
    const std::string skips = kBase +
        ",{\"delivery_key\":\"w\",\"file_type\":\"wasm\",\"resource_id\":\"w\",\"priority\":1,\"entries\":[{\"entry_key\":"
        "\"pg:w:js:w:1.0.0:ios\",\"version\":\"1.0.0\",\"artifact\":{\"url\":\"u\",\"md5\":\"00000000000000000000000000000002\"},"
        "\"meta\":{\"role\":\"ability\",\"ability_name\":\"w\",\"apis\":[\"x\"]}}]}"
        ",{\"delivery_key\":\"s\",\"file_type\":\"js\",\"resource_id\":\"s\",\"priority\":1,\"entries\":["
        "{\"entry_key\":\"pg:s:js:worker:1.0.0:ios\",\"version\":\"1.0.0\",\"artifact\":{\"url\":\"u\",\"md5\":"
        "\"00000000000000000000000000000003\"},\"meta\":{\"role\":\"worker\"}},"
        "{\"entry_key\":\"pg:s:js:nourl:1.0.0:ios\",\"version\":\"1.0.0\",\"artifact\":{\"md5\":\"00000000000000000000000000000003\"},"
        "\"meta\":{\"role\":\"ability\",\"ability_name\":\"nourl\"}},"
        "{\"entry_key\":\"pg:s:js:neg:1.0.0:ios\",\"version\":-1,\"artifact\":{\"url\":\"u\",\"md5\":\"00000000000000000000000000000003\"},"
        "\"meta\":{\"role\":\"ability\",\"ability_name\":\"neg\"}},"
        "{\"entry_key\":\"pg:s:js:abc:1.0.0:ios\",\"version\":\"abc\",\"artifact\":{\"url\":\"u\",\"md5\":"
        "\"00000000000000000000000000000003\"},\"meta\":{\"role\":\"ability\",\"ability_name\":\"abc\"}},"
        "{\"entry_key\":\"pg:s:js:nometa:1.0.0:ios\",\"version\":\"1.0.0\",\"artifact\":{\"url\":\"u\",\"md5\":"
        "\"00000000000000000000000000000003\"}},"
        "{\"entry_key\":\"pg:s:js:ok:1.0.0:ios\",\"version\":\"1.0.0\",\"artifact\":{\"url\":\"u\",\"md5\":"
        "\"00000000000000000000000000000004\"},\"meta\":{\"role\":\"ability\",\"ability_name\":\"ok\",\"min_base_version\":\"1.0.0\",\"apis\":[\"run\"]}}]}";
    mde::CatalogParseResult sr = parse_doc(doc(skips), default_context());
    MDE_CHECK(sr.accepted && sr.snapshot.has_base && sr.error.empty());
    MDE_CHECK(sr.skipped_entries == 6);
    MDE_CHECK(sr.snapshot.abilities.size() == 1u && sr.snapshot.is_callable("ok", "run"));

    /* ---- whole-document rejections ---- */
    MDE_CHECK(!parse_doc("{\"schema_version\":1,\"scope\":{},\"pages\":[]}", default_context()).accepted);
    MDE_CHECK(!parse_doc("{\"schema_version\":2,\"scope\":{\"env\":\"prod\",\"app_id\":\"app.mde\",\"platform\":\"ios\"},\"pages\":{}}",
                         default_context()).accepted);
    MDE_CHECK(!parse_doc("{\"schema_version\":2,\"scope\":{\"env\":\"prod\",\"app_id\":\"app.mde\",\"platform\":\"ios\"}}",
                         default_context()).accepted);
    MDE_CHECK(!parse_doc("[]", default_context()).accepted);
    mde::TargetContext empty_ctx = default_context();
    empty_ctx.platform = "";
    MDE_CHECK(parse_doc(doc(kBase), default_context()).scope_mismatch == false);
    MDE_CHECK(parse_doc(doc(kBase), empty_ctx).scope_mismatch == true);
    mde::CatalogParseResult null_doc = mde::parse_catalog_json(nullptr, 0, default_context());
    MDE_CHECK(!null_doc.accepted && !null_doc.error.empty());
    mde::CatalogParseResult bad_ctx_doc =
        mde::parse_catalog_json("{\"schema_version\"", 17, default_context());
    MDE_CHECK(!bad_ctx_doc.accepted && bad_ctx_doc.scope_mismatch == false); /* schema_version missing, not a scope issue */
    const char kNoScope[] = "{\"schema_version\":2}";
    mde::CatalogParseResult no_scope_doc = mde::parse_catalog_json(kNoScope, sizeof(kNoScope) - 1, default_context());
    MDE_CHECK(!no_scope_doc.accepted && no_scope_doc.scope_mismatch);

#ifdef MDE_TEST_ALLOC_COUNTERS
    MDE_CHECK(mde_test_live_buffers() == 0u);
#endif
    MDE_CHECK(mde_test_live_engines() == 0u);

    MDE_PRINT_STATS();
    return MDE_TEST_EXIT_CODE();
}
