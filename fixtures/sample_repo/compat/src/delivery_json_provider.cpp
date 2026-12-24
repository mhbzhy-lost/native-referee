//
//  delivery_json_provider.cpp
//  compat
//
//  以 Full JSON 报文为数据源的 IDeliveryProvider（单测 / 预发调试）。
//
//  校验口径与 投放内核及实施计划一致：
//    - 整包拒收（apply_full_json 返回 false，旧快照保留）：protocol / protocolVersion != 2 / artifactType != full、
//      scope.type != GLOBAL、scope.environment != expected_environment、scope.platform != expected_platform、
//      publishTrack 非 release|gray、ext 含非 string 值、结构缺字段；
//    - 仅弃该条 item：6 段 itemKey 与所在 page / slot / item / scope 不一致、artifacts.primary 缺失、ext 缺失；
//    - md5 不在此处校验（ElasticDelivery 对空 md5 弱校验，严格 32 位小写 hex 由 DynamicAbilityManager 入表阶段兜底）。
//  targeting 按 item 数组顺序首个命中；空 {} 恒真兜底；appVersion / osVersion 逐段比较（纯数字段按任意长度数值、
//  含后缀段按完整段字典序）；节点非法 / 未知维度 / 超深按 Kleene 三值逻辑 fail-closed，NOT 绝不把非法反转为命中。
//

#include <delivery_json_provider.hpp>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <utility>
#include <vector>

// legacy_core 的共享注册表契约同样直接依赖 <pie/json.hpp>；本文件还会在 standalone 单测环境（无 HOST_OS_* 宏）下编译，
// 故不经由按平台宏裁剪的 pie_include_header.h
#include <pie/json.hpp>

namespace compat {

using json = pie::JSON;

namespace {

constexpr int64_t kSupportedProtocolVersion = 2;
constexpr int kMaxTargetingDepth = 32;
constexpr size_t kMaxFileNameLength = 128;

void logf(const char* fmt, const std::string& a, const std::string& b = {}) {
    printf("[FullJsonDeliveryProvider] ");
    printf(fmt, a.c_str(), b.c_str());
    printf("\n");
}

// ---------------- 版本比较（逐段） ----------------

std::vector<std::string> split_version(const std::string& version) {
    std::vector<std::string> segments;
    std::string current;
    for (const char c : version) {
        if (c == '.') {
            segments.push_back(current);
            current.clear();
        } else {
            current.push_back(c);
        }
    }
    segments.push_back(current);
    return segments;
}

/// 整段非空且全部为 ASCII 数字（0-9）：任何空白、正负号、字母后缀都算非数字
bool is_numeric_segment(const std::string& segment) {
    if (segment.empty()) return false;
    for (const unsigned char c : segment) {
        if (c < '0' || c > '9') return false;
    }
    return true;
}

/// 任意长度无符号数值比较：去前导 '0' 后先比长度再比字典序。
/// 不做定点 / 浮点转换，任意长度都不溢出、不饱和（1.1000000000000001 与 1.1000000000000002 不会碰撞）
int compare_numeric_segments(const std::string& a, const std::string& b) {
    auto significant = [](const std::string& s) {
        size_t i = 0;
        while (i + 1 < s.size() && s[i] == '0') {
            ++i;
        }
        return s.substr(i);
    };
    const std::string x = significant(a);
    const std::string y = significant(b);
    if (x.size() != y.size()) {
        return x.size() < y.size() ? -1 : 1;
    }
    return x.compare(y);
}

/// 逐段比较（缺段按 "0"）：两侧均为纯数字段按任意长度数值比较；任一侧含非数字字符（如 0a / 1-beta / 空白）
/// 则按完整段字典序比较，后缀绝不静默丢弃（1.0.0a != 1.0.0b）
int compare_versions(const std::string& lhs, const std::string& rhs) {
    const auto left = split_version(lhs);
    const auto right = split_version(rhs);
    const size_t count = std::max(left.size(), right.size());
    for (size_t i = 0; i < count; ++i) {
        const std::string a = i < left.size() ? left[i] : std::string("0");
        const std::string b = i < right.size() ? right[i] : std::string("0");
        int cmp = 0;
        if (is_numeric_segment(a) && is_numeric_segment(b)) {
            cmp = compare_numeric_segments(a, b);
        } else {
            cmp = a.compare(b);
        }
        if (cmp != 0) {
            return cmp;
        }
    }
    return 0;
}

/// targeting 三值判定（Kleene 三值逻辑）：kInvalid 表示节点非法 / 维度未知 / 不支持的 op / 超深，
/// fail-closed 视为不命中；NOT 只翻转 kMatch / kNoMatch，kInvalid 原样传递，绝不反转为命中
enum class MatchResult { kMatch, kNoMatch, kInvalid };

MatchResult negate(MatchResult result) {
    switch (result) {
        case MatchResult::kMatch:
            return MatchResult::kNoMatch;
        case MatchResult::kNoMatch:
            return MatchResult::kMatch;
        case MatchResult::kInvalid:
        default:
            return MatchResult::kInvalid;
    }
}

MatchResult compare_leaf(const std::string& key,
                         const std::string& op,
                         const std::string& expected,
                         const std::string& app_version,
                         const std::string& os_version) {
    std::string actual;
    if (key == "appVersion") {
        actual = app_version;
    } else if (key == "osVersion") {
        actual = os_version;
    } else {
        // 未知维度永不命中（保守：不静默放行）；按 kInvalid 传递，NOT 也不能把它翻成命中
        return MatchResult::kInvalid;
    }
    const int cmp = compare_versions(actual, expected);
    auto verdict = [](bool matched) { return matched ? MatchResult::kMatch : MatchResult::kNoMatch; };
    if (op == ">=") return verdict(cmp >= 0);
    if (op == "<=") return verdict(cmp <= 0);
    if (op == ">") return verdict(cmp > 0);
    if (op == "<") return verdict(cmp < 0);
    if (op == "==" || op == "=") return verdict(cmp == 0);
    if (op == "!=" || op == "<>") return verdict(cmp != 0);
    // 不支持的 op：非法而非不命中
    return MatchResult::kInvalid;
}

/// 表达式树：节点字段名严格为 op（非 operator）；AND / OR + children，NOT + child；叶子 { key, op, value }；空 {} 恒真。
/// 三值口径（Kleene）：
///   AND：任一 kNoMatch → kNoMatch，否则任一 kInvalid → kInvalid，否则 kMatch
///   OR ：任一 kMatch → kMatch，否则任一 kInvalid → kInvalid，否则 kNoMatch
///   NOT：kMatch ↔ kNoMatch，kInvalid → kInvalid
MatchResult match_targeting(const json& node,
                            const std::string& app_version,
                            const std::string& os_version,
                            int depth) {
    if (!node.is_object()) {
        return MatchResult::kInvalid;
    }
    if (depth > kMaxTargetingDepth) {
        // 超深子树：整体非法（防止恶意 / 畸形报文撑爆递归栈）
        return MatchResult::kInvalid;
    }
    if (node.empty()) {
        return MatchResult::kMatch;
    }
    const auto op_it = node.find("op");
    const std::string op = (op_it != node.end() && op_it->is_string()) ? op_it->get<std::string>() : "";
    if (op == "AND" || op == "OR") {
        const auto children = node.find("children");
        if (children == node.end() || !children->is_array()) {
            return MatchResult::kInvalid;
        }
        bool has_invalid = false;
        for (const auto& child : *children) {
            const MatchResult verdict = match_targeting(child, app_version, os_version, depth + 1);
            if (op == "AND" && verdict == MatchResult::kNoMatch) {
                return MatchResult::kNoMatch;
            }
            if (op == "OR" && verdict == MatchResult::kMatch) {
                return MatchResult::kMatch;
            }
            if (verdict == MatchResult::kInvalid) {
                has_invalid = true;
            }
        }
        if (has_invalid) {
            return MatchResult::kInvalid;
        }
        return op == "AND" ? MatchResult::kMatch : MatchResult::kNoMatch;
    }
    if (op == "NOT") {
        const auto child = node.find("child");
        if (child != node.end() && child->is_object()) {
            return negate(match_targeting(*child, app_version, os_version, depth + 1));
        }
        const auto children = node.find("children");
        if (children != node.end() && children->is_array() && !children->empty()) {
            return negate(match_targeting(children->front(), app_version, os_version, depth + 1));
        }
        // 畸形 NOT（无 child / children）：非法，而不是「空 NOT 恒真」
        return MatchResult::kInvalid;
    }
    const auto key = node.find("key");
    const auto value = node.find("value");
    if (key == node.end() || !key->is_string() || op.empty() || value == node.end()) {
        return MatchResult::kInvalid;
    }
    if (value->is_string()) {
        return compare_leaf(key->get<std::string>(), op, value->get<std::string>(), app_version, os_version);
    }
    if (value->is_number()) {
        return compare_leaf(key->get<std::string>(), op, value->dump(), app_version, os_version);
    }
    return MatchResult::kInvalid;
}

// ---------------- 报文模型 ----------------

struct Item {
    int64_t resource_version = 0;
    std::string primary_url;
    std::string primary_md5;
    json targeting;
    std::map<std::string, std::string> ext;
};

struct Slot {
    std::string delivery_key;
    std::string resource_type;
    std::string resource_id;
    std::string resource_name;
    std::vector<Item> items;
};

struct Page {
    std::string page_uuid;
    std::vector<Slot> slots;
};

struct Document {
    std::string platform;
    std::vector<Page> pages;
    size_t dropped_items = 0;

    const Page* find_page(const std::string& page_uuid) const {
        for (const auto& page : pages) {
            if (page.page_uuid == page_uuid) {
                return &page;
            }
        }
        return nullptr;
    }
};

// ---------------- 解析辅助 ----------------

bool read_string(const json& object, const char* key, std::string& out) {
    if (!object.is_object() || !object.contains(key) || !object.at(key).is_string()) {
        return false;
    }
    out = object.at(key).get<std::string>();
    return true;
}

bool read_int64(const json& object, const char* key, int64_t& out) {
    if (!object.is_object() || !object.contains(key)) {
        return false;
    }
    const auto& value = object.at(key);
    if (value.is_number_integer()) {
        out = value.get<int64_t>();
        return true;
    }
    return false;
}

/// 解析 ext：全部 value 必须为 string，否则返回 false（整包拒收）
bool read_ext(const json& ext, std::map<std::string, std::string>& out) {
    if (!ext.is_object()) {
        return false;
    }
    for (auto it = ext.begin(); it != ext.end(); ++it) {
        if (!it.value().is_string()) {
            return false;
        }
        out.emplace(it.key(), it.value().get<std::string>());
    }
    return true;
}

std::vector<std::string> split_item_key(const std::string& item_key) {
    std::vector<std::string> segments;
    std::string current;
    for (const char c : item_key) {
        if (c == ':') {
            segments.push_back(current);
            current.clear();
        } else {
            current.push_back(c);
        }
    }
    segments.push_back(current);
    return segments;
}

/// itemKey 6 段硬校验：{pageUuid}:{deliveryKey}:{resourceType}:{resourceId}:{resourceVersion}:{platform}
bool item_key_matches(const std::string& item_key,
                      const std::string& page_uuid,
                      const Slot& slot,
                      int64_t resource_version,
                      const std::string& platform) {
    const auto segments = split_item_key(item_key);
    if (segments.size() != 6) {
        return false;
    }
    return segments[0] == page_uuid && segments[1] == slot.delivery_key && segments[2] == slot.resource_type &&
           segments[3] == slot.resource_id && segments[4] == std::to_string(resource_version) &&
           segments[5] == platform;
}

/// 文件名 / 目录名净化：仅保留 [A-Za-z0-9._-]，其余替换为 _，并限制长度
std::string sanitize_component(std::string name) {
    if (name.size() > kMaxFileNameLength) {
        name = name.substr(0, kMaxFileNameLength);
    }
    for (char& c : name) {
        const bool keep = std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '_' || c == '-';
        if (!keep) {
            c = '_';
        }
    }
    if (name.empty() || name == "." || name == "..") {
        name = "_";
    }
    return name;
}

/// url 末段即端侧落盘文件名（含 query / fragment 时截断）
std::string url_file_name(const std::string& url) {
    size_t end = url.size();
    const auto query = url.find_first_of("?#");
    if (query != std::string::npos) {
        end = query;
    }
    const auto slash = url.rfind('/', end == 0 ? std::string::npos : end - 1);
    const std::string name =
        slash == std::string::npos || slash >= end ? url.substr(0, end) : url.substr(slash + 1, end - slash - 1);
    return sanitize_component(name);
}

/// 解析并校验整份报文；失败时 error 非空。ext 含非 string 的校验先于逐条 item 校验（整包拒收优先）
Document parse_document(const std::string& full_json, int expected_environment,
                        const std::string& expected_platform, std::string& error) {
    Document doc;
    auto fail = [&error](const std::string& reason) {
        error = reason;
        return Document{};
    };
    const json root = json::parse(full_json);

    std::string protocol;
    if (!read_string(root, "protocol", protocol) || protocol != "native_delivery") {
        return fail("protocol must be native_delivery");
    }
    int64_t protocol_version = 0;
    if (!read_int64(root, "protocolVersion", protocol_version) || protocol_version != kSupportedProtocolVersion) {
        return fail("protocolVersion must be " + std::to_string(kSupportedProtocolVersion));
    }
    std::string artifact_type;
    if (!read_string(root, "artifactType", artifact_type) || artifact_type != "full") {
        return fail("artifactType must be full");
    }
    if (!root.contains("scope") || !root.at("scope").is_object()) {
        return fail("scope missing");
    }
    const json& scope = root.at("scope");
    std::string scope_type;
    if (!read_string(scope, "type", scope_type) || scope_type != "GLOBAL") {
        return fail("scope.type must be GLOBAL");
    }
    int64_t environment = 0;
    if (!read_int64(scope, "environment", environment)) {
        return fail("scope.environment missing");
    }
    if (environment != expected_environment) {
        return fail("scope.environment " + std::to_string(environment) + " != expected " +
                    std::to_string(expected_environment));
    }
    std::string platform;
    if (!read_string(scope, "platform", platform) || platform != expected_platform) {
        return fail("scope.platform mismatch, expected " + expected_platform);
    }
    std::string track;
    if (!read_string(scope, "publishTrack", track) || (track != "release" && track != "gray")) {
        return fail("scope.publishTrack must be release or gray");
    }
    doc.platform = platform;

    if (!root.contains("pages") || !root.at("pages").is_array()) {
        return fail("pages missing");
    }
    for (const auto& page_json : root.at("pages")) {
        Page page;
        if (!read_string(page_json, "pageUuid", page.page_uuid) || page.page_uuid.empty()) {
            return fail("page.pageUuid missing");
        }
        if (!page_json.contains("resources") || !page_json.at("resources").is_array()) {
            return fail("page.resources missing: " + page.page_uuid);
        }
        for (const auto& slot_json : page_json.at("resources")) {
            Slot slot;
            if (!read_string(slot_json, "deliveryKey", slot.delivery_key) || slot.delivery_key.empty()) {
                return fail("resource.deliveryKey missing in page " + page.page_uuid);
            }
            if (!read_string(slot_json, "resourceType", slot.resource_type) || slot.resource_type.empty()) {
                return fail("resource.resourceType missing: " + slot.delivery_key);
            }
            slot.resource_id = slot.delivery_key;
            read_string(slot_json, "resourceId", slot.resource_id);
            slot.resource_name = slot.delivery_key;
            read_string(slot_json, "resourceName", slot.resource_name);
            if (!slot_json.contains("items") || !slot_json.at("items").is_array()) {
                return fail("resource.items missing: " + slot.delivery_key);
            }
            for (const auto& item_json : slot_json.at("items")) {
                // ext 全部 value 必须为 string：否则整包拒收（与 投放内核 E_INDEX_PARSE_FAIL 一致）
                if (!item_json.contains("ext") || !item_json.at("ext").is_object()) {
                    ++doc.dropped_items;
                    logf("item dropped (ext missing or not an object): %s %s", slot.delivery_key, page.page_uuid);
                    continue;
                }
                Item item;
                if (!read_ext(item_json.at("ext"), item.ext)) {
                    return fail("item ext contains a non-string value: " + slot.delivery_key);
                }
                std::string item_key;
                const bool has_primary = item_json.contains("artifacts") && item_json.at("artifacts").is_object() &&
                                         item_json.at("artifacts").contains("primary") &&
                                         item_json.at("artifacts").at("primary").is_object();
                const bool item_ok = has_primary &&
                                     read_string(item_json.at("artifacts").at("primary"), "url", item.primary_url) &&
                                     !item.primary_url.empty() &&
                                     read_string(item_json.at("artifacts").at("primary"), "md5", item.primary_md5) &&
                                     read_int64(item_json, "resourceVersion", item.resource_version) &&
                                     read_string(item_json, "itemKey", item_key) &&
                                     item_key_matches(item_key, page.page_uuid, slot, item.resource_version, platform);
                if (!item_ok) {
                    ++doc.dropped_items;
                    logf("item dropped (itemKey / artifacts / resourceVersion invalid): %s %s", slot.delivery_key,
                         item_key.empty() ? "<no itemKey>" : item_key);
                    continue;
                }
                if (item_json.contains("targeting") && !item_json.at("targeting").is_null()) {
                    if (!item_json.at("targeting").is_object()) {
                        ++doc.dropped_items;
                        logf("item dropped (targeting is not an object): %s %s", slot.delivery_key, item_key);
                        continue;
                    }
                    item.targeting = item_json.at("targeting");
                }
                slot.items.push_back(std::move(item));
            }
            page.slots.push_back(std::move(slot));
        }
        doc.pages.push_back(std::move(page));
    }
    return doc;
}

struct SlotSelection {
    const Slot* slot = nullptr;
    const Item* item = nullptr;  // 为空表示 targeting 全部不命中 → kNoDelivery
};

/// 按 item 数组顺序首个命中（高版本 / 特化区间排前，空 {} 兜底排后）。
/// 只有 kMatch 才命中：kInvalid（未知维度 / 非法节点 / 超深）与 kNoDelivery 一样 fail-closed
SlotSelection select_slot_item(const Slot& slot, const std::string& app_version, const std::string& os_version) {
    for (const auto& item : slot.items) {
        const MatchResult verdict = match_targeting(item.targeting, app_version, os_version, 0);
        if (verdict == MatchResult::kMatch) {
            return SlotSelection{&slot, &item};
        }
        if (verdict == MatchResult::kInvalid && !item.targeting.is_null()) {
            // 缺省 targeting（从未声明）沿用既有口径「不命中」，不当作畸形报文刷日志；超深子树的 dump 截断后再打
            std::string targeting = item.targeting.dump();
            if (targeting.size() > 256) {
                targeting.resize(256);
                targeting += "...";
            }
            logf("item targeting is invalid (fail-closed, treated as no match): %s %s", slot.delivery_key, targeting);
        }
    }
    return SlotSelection{&slot, nullptr};
}

}  // namespace

// ---------------- Impl ----------------

struct FullJsonDeliveryProvider::Impl {
    mutable std::mutex mutex;
    std::shared_ptr<const Document> document;
    std::optional<DeliveryFallbackInfo> fallback;
    std::string last_error;

    const int expected_environment;
    const std::string expected_platform;
    const std::string app_version;
    const std::string os_version;
    const std::string cache_dir;

    Impl(int env, std::string platform, std::string app, std::string os, std::string cache)
        : expected_environment(env),
          expected_platform(std::move(platform)),
          app_version(std::move(app)),
          os_version(std::move(os)),
          cache_dir(std::move(cache)) {}

    /// 本 provider 不托管下载：消费方（单测 / 预发调试）须按 FullJsonDeliveryProvider::local_path_for
    /// 的口径预先放置文件，语义与 ElasticDelivery 托管落盘后的目录一致；
    /// 文件缺失按目录同步（kNotReady）/ 下载失败（kDownloadFailed）落定
    std::string local_path_for(const Slot& slot, const Item& item) const {
        return FullJsonDeliveryProvider::local_path_for(cache_dir, slot.delivery_key, item.primary_md5,
                                                          item.primary_url);
    }

    static DeliveryResolvedItem no_delivery_item(const std::string& page_uuid, const std::string& key) {
        DeliveryResolvedItem item;
        item.page_uuid = page_uuid;
        item.delivery_key = key;
        item.resource_id = key;
        item.resource_type = "file";
        item.code = DeliveryResolveCode::kNoDelivery;
        return item;
    }

    /// 解析（可选只取某个 delivery_key）。回调解锁后同步触发恰好一次；仅检查落盘文件是否存在
    void resolve(const std::string& page_uuid, const std::string* only_key, bool need_download,
                 DeliveryResolveCallback callback) {
        if (!callback) {
            return;
        }
        std::shared_ptr<const Document> doc;
        std::optional<DeliveryFallbackInfo> fb;
        {
            std::lock_guard<std::mutex> lock(mutex);
            fb = fallback;
            if (!fb) {
                doc = document;
            }
        }
        if (fb) {
            callback({}, fb);
            return;
        }
        if (!doc) {
            callback({}, DeliveryFallbackInfo{"INDEX_NOT_READY", "no full json applied yet"});
            return;
        }
        const Page* page = doc->find_page(page_uuid);
        if (!page) {
            callback(only_key ? std::vector<DeliveryResolvedItem>{no_delivery_item(page_uuid, *only_key)}
                              : std::vector<DeliveryResolvedItem>{},
                      std::nullopt);
            return;
        }

        std::vector<SlotSelection> selections;
        for (const auto& slot : page->slots) {
            if (only_key && slot.delivery_key != *only_key) {
                continue;
            }
            if (slot.resource_type != "file") {
                // Mega 引擎只消费 file 类型；其余 slot 不属于本引擎
                continue;
            }
            selections.push_back(select_slot_item(slot, app_version, os_version));
        }
        if (selections.empty()) {
            // Full 快照里没有该 slot：权威判定无投放
            callback(only_key ? std::vector<DeliveryResolvedItem>{no_delivery_item(page_uuid, *only_key)}
                              : std::vector<DeliveryResolvedItem>{},
                      std::nullopt);
            return;
        }

        std::vector<DeliveryResolvedItem> items;
        for (const auto& selection : selections) {
            if (!selection.item) {
                items.push_back(no_delivery_item(page_uuid, selection.slot->delivery_key));
                continue;
            }
            DeliveryResolvedItem item;
            item.page_uuid = page_uuid;
            item.delivery_key = selection.slot->delivery_key;
            item.resource_id = selection.slot->resource_id;
            item.resource_type = selection.slot->resource_type;
            item.resource_name = selection.slot->resource_name;
            item.deliver = "file";
            item.resource_version = selection.item->resource_version;
            item.primary_url = selection.item->primary_url;
            item.primary_md5 = selection.item->primary_md5;
            item.ext = selection.item->ext;
            item.primary_local_path = local_path_for(*selection.slot, *selection.item);
            std::error_code ec;
            if (std::filesystem::exists(item.primary_local_path, ec) && !ec) {
                // 已落盘（消费方预先放置）：SDK 口径下不复校 md5，严格校验在 DynamicAbilityManager 入表阶段
                item.code = DeliveryResolveCode::kOk;
            } else if (!need_download) {
                // 目录同步：元数据即可，文件留待 ensure_loaded 以 need_download=true 解析
                item.code = DeliveryResolveCode::kNotReady;
                item.primary_local_path.clear();
            } else {
                // 本 provider 不托管下载：need_download=true 而文件未预置，按下载失败落定（瞬态），
                // 消费方需按 local_path_for 口径预先放置文件后重试
                item.code = DeliveryResolveCode::kDownloadFailed;
                item.primary_local_path.clear();
            }
            items.push_back(std::move(item));
        }

        callback(std::move(items), std::nullopt);
    }
};

// ---------------- 公开 API ----------------

std::string FullJsonDeliveryProvider::local_path_for(const std::string& cache_dir,
                                                       const std::string& delivery_key,
                                                       const std::string& md5,
                                                       const std::string& url) {
    std::string dir = cache_dir;
    while (!dir.empty() && dir.back() == '/') {
        dir.pop_back();
    }
    std::string file = sanitize_component(md5.empty() ? "nomd5" : md5);
    file += "_";
    file += url_file_name(url);
    return dir + "/" + sanitize_component(delivery_key) + "/" + file;
}

FullJsonDeliveryProvider::FullJsonDeliveryProvider(int expected_environment,
                                                       std::string expected_platform,
                                                       std::string app_version,
                                                       std::string os_version,
                                                       std::string cache_dir)
    : impl_(std::make_unique<Impl>(expected_environment, std::move(expected_platform), std::move(app_version),
                                   std::move(os_version), std::move(cache_dir))) {}

FullJsonDeliveryProvider::~FullJsonDeliveryProvider() = default;

void FullJsonDeliveryProvider::set_fallback(std::optional<DeliveryFallbackInfo> fallback) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->fallback = std::move(fallback);
}

std::string FullJsonDeliveryProvider::last_error() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->last_error;
}

bool FullJsonDeliveryProvider::apply_full_json(const std::string& full_json) {
    std::string error;
    std::shared_ptr<const Document> parsed;
    try {
        parsed = std::make_shared<Document>(
            parse_document(full_json, impl_->expected_environment, impl_->expected_platform, error));
    } catch (const std::exception& e) {
        error = std::string("full json parse error: ") + e.what();
    } catch (...) {
        error = "full json parse error: unknown exception";
    }
    if (!error.empty()) {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->last_error = error;
        logf("document rejected: %s", error);
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->document = parsed;
        impl_->last_error.clear();
    }
    if (parsed->dropped_items > 0) {
        printf("[FullJsonDeliveryProvider] applied: %zu page(s), %zu item(s) dropped\n", parsed->pages.size(),
               parsed->dropped_items);
    }
    return true;
}

void FullJsonDeliveryProvider::resolve_page(const std::string& page_uuid, bool need_download,
                                              DeliveryResolveCallback callback) {
    impl_->resolve(page_uuid, nullptr, need_download, std::move(callback));
}

void FullJsonDeliveryProvider::resolve(const std::string& page_uuid, const std::string& delivery_key,
                                         bool need_download, DeliveryResolveCallback callback) {
    impl_->resolve(page_uuid, &delivery_key, need_download, std::move(callback));
}

}  // namespace compat
