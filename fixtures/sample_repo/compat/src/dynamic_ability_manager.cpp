#include <dynamic_ability_manager.hpp>

#include "mde_engine_bridge.hpp"
#include "../private/legacy_engine_wrapper.hpp"

#include <mde/mde_c_api.h>
#include <mini_json.hpp>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <iterator>
#include <sstream>
#include <thread>

namespace compat {
namespace {

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

bool is_valid_md5_lower32(const std::string& md5) {
    if (md5.size() != 32) {
        return false;
    }
    return std::all_of(md5.begin(), md5.end(), [](unsigned char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

std::vector<std::string> parse_apis_csv(const std::string& raw) {
    std::vector<std::string> apis;
    if (raw.empty()) {
        return apis;
    }
    // Support JSON array or comma-separated list.
    mini_json::Value parsed;
    std::string err;
    if (mini_json::parse(raw, parsed, err) && parsed.is_array()) {
        for (const auto& item : parsed.as_array()) {
            if (item.is_string() && !item.as_string().empty()) {
                apis.push_back(item.as_string());
            }
        }
        return apis;
    }
    std::stringstream ss(raw);
    std::string tok;
    while (std::getline(ss, tok, ',')) {
        const auto first = tok.find_first_not_of(" \t\r\n");
        const auto last = tok.find_last_not_of(" \t\r\n");
        if (first != std::string::npos && last != std::string::npos) {
            apis.push_back(tok.substr(first, last - first + 1));
        }
    }
    return apis;
}

std::string read_file_bytes(const std::string& path) {
    if (path.empty()) {
        return {};
    }
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        return {};
    }
    return std::string(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
}

std::string synthesize_catalog_json(const std::vector<DeliveryResolvedItem>& items,
                                    const std::string& page_uuid,
                                    bool* out_has_not_ready) {
    if (out_has_not_ready != nullptr) {
        *out_has_not_ready = false;
    }
    const EngineBridgeContext env_ctx;
    mini_json::Value root = mini_json::Value::make_object();
    root.set("schema_version", mini_json::Value(static_cast<int64_t>(2)));

    mini_json::Value scope = mini_json::Value::make_object();
    scope.set("env", mini_json::Value(env_ctx.env));
    scope.set("app_id", mini_json::Value(env_ctx.app_id));
    scope.set("platform", mini_json::Value(env_ctx.platform));
    root.set("scope", scope);

    mini_json::Value resources = mini_json::Value::make_array();
    for (const auto& item : items) {
        if (item.code == DeliveryResolveCode::kNoDelivery) {
            continue;
        }
        if (item.code == DeliveryResolveCode::kNotReady) {
            if (out_has_not_ready != nullptr) {
                *out_has_not_ready = true;
            }
        }
        if (!is_valid_md5_lower32(item.primary_md5) || item.primary_url.empty()) {
            continue;
        }
        const auto role_it = item.ext.find("role");
        const std::string role = (role_it != item.ext.end() && !role_it->second.empty()) ? role_it->second : "ability";
        if (role != "base" && role != "ability") {
            continue;
        }

        mini_json::Value res = mini_json::Value::make_object();
        const std::string p_id = item.page_uuid.empty() ? page_uuid : item.page_uuid;
        const std::string res_id = item.resource_id.empty() ? item.delivery_key : item.resource_id;
        res.set("delivery_key", mini_json::Value(item.delivery_key));
        res.set("resource_id", mini_json::Value(res_id));
        res.set("file_type", mini_json::Value(std::string("js")));
        res.set("priority", mini_json::Value(static_cast<int64_t>(0)));

        mini_json::Value entry = mini_json::Value::make_object();
        const std::string entry_key =
            p_id + ":" + item.delivery_key + ":" + res_id + ":" + env_ctx.env + ":" + env_ctx.app_id + ":" +
            env_ctx.platform;
        entry.set("entry_key", mini_json::Value(entry_key));
        entry.set("version", mini_json::Value(item.resource_version >= 0 ? item.resource_version : int64_t{0}));

        mini_json::Value artifact = mini_json::Value::make_object();
        artifact.set("url", mini_json::Value(item.primary_url));
        artifact.set("md5", mini_json::Value(item.primary_md5));
        if (!item.primary_local_path.empty()) {
            artifact.set("local_path", mini_json::Value(item.primary_local_path));
        }
        artifact.set("need_download", mini_json::Value(item.code == DeliveryResolveCode::kNotReady));
        entry.set("artifact", artifact);

        mini_json::Value meta = mini_json::Value::make_object();
        meta.set("role", mini_json::Value(role));
        meta.set("ability_name", mini_json::Value(item.delivery_key));
        const auto semver_it = item.ext.find("semver");
        if (semver_it != item.ext.end() && !semver_it->second.empty()) {
            meta.set("semver", mini_json::Value(semver_it->second));
        }
        const auto min_base_it = item.ext.find("minBaseVersion");
        if (min_base_it != item.ext.end() && !min_base_it->second.empty()) {
            meta.set("min_base_version", mini_json::Value(min_base_it->second));
        } else if (role == "ability") {
            meta.set("min_base_version", mini_json::Value(std::string("0")));
        }
        const auto apis_it = item.ext.find("apis");
        if (apis_it != item.ext.end()) {
            mini_json::Value arr = mini_json::Value::make_array();
            for (const auto& a : parse_apis_csv(apis_it->second)) {
                arr.as_array().push_back(mini_json::Value(a));
            }
            meta.set("apis", arr);
        }
        entry.set("meta", meta);

        mini_json::Value entries = mini_json::Value::make_array();
        entries.as_array().push_back(entry);
        res.set("entries", entries);
        resources.as_array().push_back(res);
    }

    mini_json::Value page = mini_json::Value::make_object();
    page.set("page_id", mini_json::Value(page_uuid));
    page.set("resources", resources);

    mini_json::Value pages = mini_json::Value::make_array();
    pages.as_array().push_back(page);
    root.set("pages", pages);
    return mini_json::dump(root);
}

struct CatalogPortAdapterCtx {
    std::shared_ptr<IDeliveryProvider> provider;
    std::string page_uuid;
    uint64_t engine_handle = 0;
    std::mutex mu;
    std::unordered_map<std::string, std::string> url_to_local_path;
};

uint64_t catalog_fetch_fn(void* ctx, mde_catalog_done_fn on_done, void* user_data) {
    auto* c = static_cast<CatalogPortAdapterCtx*>(ctx);
    if (c == nullptr || !c->provider || on_done == nullptr) {
        if (on_done != nullptr) {
            on_done(MDE_SYNC_NO_DELIVERY, 1, nullptr, 0, user_data);
        }
        return 0;
    }
    const std::string page_uuid = c->page_uuid;
    const uint64_t h = c->engine_handle;
    return c->provider->resolve_page_with_token(
        page_uuid, false,
        [c, page_uuid, h, on_done, user_data](std::vector<DeliveryResolvedItem> items,
                                               std::optional<DeliveryFallbackInfo> fallback) {
            if (fallback.has_value()) {
                on_done(MDE_SYNC_NOT_READY, 2, nullptr, 0, user_data);
                return;
            }
            {
                std::lock_guard<std::mutex> lock(c->mu);
                for (const auto& item : items) {
                    if (!item.primary_url.empty() && !item.primary_local_path.empty()) {
                        c->url_to_local_path[item.primary_url] = item.primary_local_path;
                    }
                }
            }
            bool has_not_ready = false;
            const std::string json_doc = synthesize_catalog_json(items, page_uuid, &has_not_ready);
            on_done(MDE_SYNC_OK, 0, json_doc.data(), json_doc.size(), user_data);
            if (has_not_ready && h != 0) {
                (void)mde_engine_handle_trigger_background_refresh(h, 0);
            }
        });
}

void catalog_cancel_fn(void* ctx, uint64_t request_id) {
    auto* c = static_cast<CatalogPortAdapterCtx*>(ctx);
    if (c != nullptr && c->provider && request_id != 0) {
        c->provider->cancel_resolve(request_id);
    }
}

mde_status_t catalog_load_artifact_fn(void* ctx, const char* url, const char* /*expected_md5*/,
                                      mde_buffer_t* out_script) {
    auto* c = static_cast<CatalogPortAdapterCtx*>(ctx);
    if (c == nullptr || url == nullptr || out_script == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    std::string local_path;
    {
        std::lock_guard<std::mutex> lock(c->mu);
        auto it = c->url_to_local_path.find(url);
        if (it != c->url_to_local_path.end()) {
            local_path = it->second;
        }
    }
    const std::string bytes = read_file_bytes(local_path);
    if (bytes.empty()) {
        return MDE_ERR_NOT_FOUND;
    }
    return copy_string_to_mde_buffer(bytes, out_script);
}

uint64_t handle_of_engine(const std::shared_ptr<IDynamicEngineImpl>& engine) {
    if (const auto wrapper = std::dynamic_pointer_cast<LegacyEngineWrapper>(engine)) {
        return wrapper->engine_handle();
    }
    return 0;
}

} // namespace

DynamicAbilityManager::DynamicAbilityManager(std::shared_ptr<IDynamicEngineImpl> engine)
    : engine_(std::move(engine)) {}

void DynamicAbilityManager::log(const std::string& msg) const {
    if (log_cb_) {
        log_cb_(msg);
    }
}

bool DynamicAbilityManager::is_ready() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    if (delivery_refresh_due_locked()) {
        lock.unlock();
        request_async_delivery_refresh();
        lock.lock();
    }
    if (config_loaded_) {
        return true;
    }
    const uint64_t h = handle_of_engine(engine_);
    return h != 0 && mde_engine_handle_is_ready(h) != 0;
}

bool DynamicAbilityManager::has_ability(const std::string& ability_name) const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    if (delivery_refresh_due_locked()) {
        lock.unlock();
        request_async_delivery_refresh();
        lock.lock();
    }
    if (registry_.find(ability_name) != registry_.end()) {
        return true;
    }
    const uint64_t h = handle_of_engine(engine_);
    return h != 0 && mde_engine_handle_has_ability(h, ability_name.c_str()) != 0;
}

bool DynamicAbilityManager::can_i_use(const std::string& ability_name, const std::string& api_name) const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    auto it = registry_.find(ability_name);
    if (it != registry_.end()) {
        const auto& apis = it->second.apis;
        return std::find(apis.begin(), apis.end(), api_name) != apis.end();
    }
    const uint64_t h = handle_of_engine(engine_);
    return h != 0 && mde_engine_handle_is_ability_callable(h, ability_name.c_str(), api_name.c_str()) != 0;
}

std::shared_ptr<mega::IDynamicAbilityDispatcher> DynamicAbilityManager::get_dispatcher() const {
    return engine_;
}

bool DynamicAbilityManager::ensure_loaded(const std::string& ability_name) {
    if (!engine_) {
        return false;
    }
    AbilityRecord record;
    DeliverySource source;
    bool already_loaded = false;
    bool base_already_loaded = false;
    {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        auto it = registry_.find(ability_name);
        if (it == registry_.end()) {
            return false;
        }
        record = it->second;
        source = delivery_source_locked();
        already_loaded = loaded_abilities_.find(ability_name) != loaded_abilities_.end();
        base_already_loaded = base_loaded_;
    }
    if (already_loaded) {
        return true;
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(4500);
    if (!base_already_loaded && !record.base_delivery_key.empty()) {
        std::string base_path;
        std::string base_content;
        if (!acquire_bundle(record.base_delivery_key, record, true, source, deadline, base_path, base_content)) {
            return false;
        }
        bool ok = false;
        const bool ran = engine_->run_on_js_thread([&] {
            std::lock_guard<std::mutex> mut(engine_mutation_mutex_);
            ok = engine_->reload_with_js_content(base_content);
            if (ok) {
                std::unique_lock<std::shared_mutex> wlock(mutex_);
                if (config_generation_ == source.generation) {
                    base_loaded_ = true;
                }
            }
        });
        if (!ran || !ok) {
            return false;
        }
    }

    std::string path;
    std::string content;
    if (!acquire_bundle(ability_name, record, false, source, deadline, path, content)) {
        return false;
    }
    bool ok = false;
    const bool ran = engine_->run_on_js_thread([&] {
        std::lock_guard<std::mutex> mut(engine_mutation_mutex_);
        ok = engine_->evaluate_js(content, "ability:" + ability_name);
        if (ok) {
            std::unique_lock<std::shared_mutex> wlock(mutex_);
            if (config_generation_ == source.generation) {
                loaded_abilities_.insert(ability_name);
            }
        }
    });
    return ran && ok;
}

void DynamicAbilityManager::set_delivery_provider(std::shared_ptr<IDeliveryProvider> provider,
                                                  std::string page_uuid) {
    std::vector<std::string> retired;
    uint64_t new_gen = 0;
    {
        std::unique_lock<std::shared_mutex> lock(mutex_);
        for (const auto& name : loaded_abilities_) {
            retired.push_back(name);
        }
        registry_.clear();
        loaded_abilities_.clear();
        config_loaded_ = false;
        base_loaded_ = false;
        last_sync_fallback_ = false;
        last_delivery_fallback_code_.clear();
        last_refresh_attempt_ms_.store(0, std::memory_order_release);
        delivery_provider_ = std::move(provider);
        delivery_page_uuid_ = std::move(page_uuid);
        new_gen = ++config_generation_;
    }

    const uint64_t h = handle_of_engine(engine_);
    if (h != 0) {
        if (delivery_provider_) {
            auto* port_ctx = new CatalogPortAdapterCtx{delivery_provider_, delivery_page_uuid_, h, {}, {}};
            mde_catalog_port_t cport{};
            cport.ctx = port_ctx;
            cport.fetch_catalog = catalog_fetch_fn;
            cport.cancel_request = catalog_cancel_fn;
            cport.load_artifact = catalog_load_artifact_fn;
            (void)mde_engine_handle_set_catalog_port(h, &cport);
        } else {
            (void)mde_engine_handle_clear_catalog(h);
        }
    }
    evict_modules(retired, new_gen);
}

void DynamicAbilityManager::clear_delivery_provider() {
    set_delivery_provider(nullptr, delivery_page_uuid_);
}

bool DynamicAbilityManager::has_delivery_provider() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return delivery_provider_ != nullptr;
}

void DynamicAbilityManager::set_delivery_refresh_intervals_ms(int64_t ready_interval_ms,
                                                              int64_t fallback_interval_ms) {
    ready_refresh_interval_ms_.store(ready_interval_ms, std::memory_order_release);
    fallback_refresh_interval_ms_.store(fallback_interval_ms, std::memory_order_release);
}

void DynamicAbilityManager::set_delivery_resolve_timeout_ms(int64_t timeout_ms) {
    delivery_resolve_timeout_ms_.store(timeout_ms, std::memory_order_release);
}

bool DynamicAbilityManager::sync_from_delivery(int timeout_ms) {
    const int64_t clamped = std::clamp<int64_t>(timeout_ms, 1, 1500);
    return sync_from_delivery_impl(clamped, true);
}

void DynamicAbilityManager::request_async_delivery_refresh() const {
    bool expected = false;
    if (!refresh_in_flight_.compare_exchange_strong(expected, true)) {
        return;
    }
    auto weak_self = weak_from_this();
    if (!weak_self.lock()) {
        refresh_in_flight_.store(false, std::memory_order_release);
        return;
    }
    last_refresh_attempt_ms_.store(now_ms(), std::memory_order_release);
    std::thread([weak_self]() {
        if (auto self = weak_self.lock()) {
            (void)const_cast<DynamicAbilityManager*>(self.get())->sync_from_delivery_impl(1500, false);
            self->refresh_in_flight_.store(false, std::memory_order_release);
        }
    }).detach();
}

std::string DynamicAbilityManager::last_delivery_fallback_code() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return last_delivery_fallback_code_;
}

int64_t DynamicAbilityManager::loaded_resource_version(const std::string& ability_name) const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    if (loaded_abilities_.find(ability_name) == loaded_abilities_.end()) {
        return 0;
    }
    auto it = registry_.find(ability_name);
    return it != registry_.end() ? it->second.resource_version : 0;
}

bool DynamicAbilityManager::delivery_refresh_due_locked() const {
    if (!delivery_provider_) {
        return false;
    }
    const int64_t last = last_refresh_attempt_ms_.load(std::memory_order_acquire);
    const int64_t interval = (config_loaded_ && !last_sync_fallback_)
                                 ? ready_refresh_interval_ms_.load(std::memory_order_acquire)
                                 : fallback_refresh_interval_ms_.load(std::memory_order_acquire);
    return last == 0 || (now_ms() - last) >= interval;
}

DynamicAbilityManager::DeliverySource DynamicAbilityManager::delivery_source_locked() const {
    return DeliverySource{delivery_provider_, delivery_page_uuid_, config_generation_};
}

bool DynamicAbilityManager::delivery_source_current_locked(const DeliverySource& source) const {
    return delivery_provider_ == source.provider && delivery_page_uuid_ == source.page_uuid &&
           config_generation_ == source.generation;
}

bool DynamicAbilityManager::await_delivery_resolve(const DeliverySource& source,
                                                   const std::string& delivery_key,
                                                   bool need_download,
                                                   int64_t wait_ms,
                                                   std::vector<DeliveryResolvedItem>& out_items,
                                                   std::optional<DeliveryFallbackInfo>& out_fallback) {
    if (!source.provider) {
        return false;
    }
    struct WaitState {
        std::mutex mu;
        std::condition_variable cv;
        bool done = false;
        std::vector<DeliveryResolvedItem> items;
        std::optional<DeliveryFallbackInfo> fallback;
    };
    auto state = std::make_shared<WaitState>();
    auto cb = [state](std::vector<DeliveryResolvedItem> items, std::optional<DeliveryFallbackInfo> fallback) {
        std::lock_guard<std::mutex> lock(state->mu);
        if (!state->done) {
            state->done = true;
            state->items = std::move(items);
            state->fallback = std::move(fallback);
            state->cv.notify_all();
        }
    };

    uint64_t token = 0;
    try {
        if (delivery_key.empty()) {
            token = source.provider->resolve_page_with_token(source.page_uuid, need_download, cb);
        } else {
            token = source.provider->resolve_with_token(source.page_uuid, delivery_key, need_download, cb);
        }
    } catch (...) {
        return false;
    }

    std::unique_lock<std::mutex> lock(state->mu);
    const bool finished =
        state->cv.wait_for(lock, std::chrono::milliseconds(wait_ms), [&] { return state->done; });
    if (!finished) {
        if (token != 0) {
            source.provider->cancel_resolve(token);
        }
        return false;
    }
    if (state->fallback.has_value()) {
        out_fallback = std::move(state->fallback);
        record_delivery_fallback(source, *out_fallback);
        return false;
    }
    out_items = std::move(state->items);
    return true;
}

void DynamicAbilityManager::record_delivery_fallback(const DeliverySource& source,
                                                     const DeliveryFallbackInfo& fallback) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    if (!delivery_source_current_locked(source)) {
        return;
    }
    last_sync_fallback_ = true;
    last_delivery_fallback_code_ = fallback.err_code;
}

bool DynamicAbilityManager::apply_delivery_snapshot(const std::vector<DeliveryResolvedItem>& items,
                                                    const DeliverySource& source,
                                                    std::vector<std::string>& out_retired,
                                                    uint64_t& out_generation) {
    out_retired.clear();
    DeliveryBase new_base;
    for (const auto& item : items) {
        const auto role_it = item.ext.find("role");
        if (role_it != item.ext.end() && role_it->second == "base" &&
            item.code != DeliveryResolveCode::kNoDelivery && is_valid_md5_lower32(item.primary_md5)) {
            new_base.delivery_key = item.delivery_key;
            new_base.url = item.primary_url;
            new_base.md5 = item.primary_md5;
            new_base.local_path = item.primary_local_path;
            new_base.version = item.resource_version;
            new_base.valid = true;
            break;
        }
    }

    std::unordered_map<std::string, AbilityRecord> new_registry;
    if (new_base.valid) {
        for (const auto& item : items) {
            const auto role_it = item.ext.find("role");
            if (role_it != item.ext.end() && role_it->second == "base") {
                continue;
            }
            if (item.code == DeliveryResolveCode::kNoDelivery || !is_valid_md5_lower32(item.primary_md5)) {
                continue;
            }
            AbilityRecord rec;
            rec.md5 = item.primary_md5;
            rec.local_path = item.primary_local_path;
            rec.resource_version = item.resource_version;
            rec.base_md5 = new_base.md5;
            rec.base_local_path = new_base.local_path;
            rec.base_delivery_key = new_base.delivery_key;
            const auto apis_it = item.ext.find("apis");
            if (apis_it != item.ext.end()) {
                rec.apis = parse_apis_csv(apis_it->second);
            }
            new_registry[item.delivery_key] = std::move(rec);
        }
    }

    bool has_not_ready = false;
    const std::string catalog_json = synthesize_catalog_json(items, source.page_uuid, &has_not_ready);
    const uint64_t h = handle_of_engine(engine_);
    if (h != 0) {
        (void)mde_engine_handle_apply_catalog_json(h, catalog_json.data(), catalog_json.size());
        if (has_not_ready) {
            (void)mde_engine_handle_trigger_background_refresh(h, 0);
        }
    }

    std::unique_lock<std::shared_mutex> lock(mutex_);
    if (!delivery_source_current_locked(source)) {
        return false;
    }
    for (const auto& loaded_name : loaded_abilities_) {
        if (new_registry.find(loaded_name) == new_registry.end()) {
            out_retired.push_back(loaded_name);
        }
    }
    for (const auto& name : out_retired) {
        loaded_abilities_.erase(name);
    }
    registry_ = std::move(new_registry);
    delivery_base_ = std::move(new_base);
    config_loaded_ = true;
    last_sync_fallback_ = false;
    last_delivery_fallback_code_.clear();
    out_generation = ++config_generation_;
    return true;
}

bool DynamicAbilityManager::sync_from_delivery_impl(int64_t timeout_ms, bool wait_for_peer) {
    std::unique_lock<std::mutex> sync_lock(delivery_sync_mutex_, std::defer_lock);
    if (wait_for_peer) {
        sync_lock.lock();
    } else if (!sync_lock.try_lock()) {
        return false;
    }

    DeliverySource source;
    {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        source = delivery_source_locked();
    }
    if (!source.provider) {
        return false;
    }
    last_refresh_attempt_ms_.store(now_ms(), std::memory_order_release);

    std::vector<DeliveryResolvedItem> items;
    std::optional<DeliveryFallbackInfo> fallback;
    if (!await_delivery_resolve(source, {}, false, timeout_ms, items, fallback)) {
        return false;
    }
    std::vector<std::string> retired;
    uint64_t new_gen = 0;
    const bool committed = apply_delivery_snapshot(items, source, retired, new_gen);
    sync_lock.unlock();
    if (committed && !retired.empty()) {
        evict_modules(retired, new_gen);
    }
    return committed;
}

void DynamicAbilityManager::retire_ability_for_delivery(const std::string& ability_name, uint64_t snapshot_gen) {
    std::vector<std::string> retired;
    uint64_t new_gen = snapshot_gen;
    {
        std::unique_lock<std::shared_mutex> lock(mutex_);
        if (config_generation_ != snapshot_gen) {
            return;
        }
        registry_.erase(ability_name);
        if (loaded_abilities_.erase(ability_name) > 0) {
            retired.push_back(ability_name);
        }
        new_gen = ++config_generation_;
    }
    if (!retired.empty()) {
        evict_modules(retired, new_gen);
    }
}

void DynamicAbilityManager::evict_modules(const std::vector<std::string>& names, uint64_t /*expected_gen*/) const {
    if (!engine_ || names.empty()) {
        return;
    }
    (void)engine_->run_on_js_thread([&] {
        std::lock_guard<std::mutex> mut(engine_mutation_mutex_);
        std::vector<std::string> to_evict;
        {
            std::shared_lock<std::shared_mutex> lock(mutex_);
            for (const auto& name : names) {
                if (loaded_abilities_.find(name) == loaded_abilities_.end()) {
                    to_evict.push_back(name);
                }
            }
        }
        for (const auto& name : to_evict) {
            (void)engine_->evict_ability_module(name);
        }
    });
}

bool DynamicAbilityManager::acquire_bundle(const std::string& ability_name,
                                           const AbilityRecord& record,
                                           bool is_base,
                                           const DeliverySource& source,
                                           std::chrono::steady_clock::time_point deadline,
                                           std::string& out_path,
                                           std::string& out_content) {
    out_path = is_base ? record.base_local_path : record.local_path;
    if (out_path.empty() && source.provider) {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   deadline - std::chrono::steady_clock::now())
                                   .count();
        const int64_t wait_ms = std::min<int64_t>(std::max<int64_t>(remaining, 1),
                                                  delivery_resolve_timeout_ms_.load(std::memory_order_acquire));
        std::vector<DeliveryResolvedItem> items;
        std::optional<DeliveryFallbackInfo> fallback;
        if (!await_delivery_resolve(source, ability_name, true, wait_ms, items, fallback) || items.empty()) {
            return false;
        }
        const auto& first = items.front();
        if (first.code == DeliveryResolveCode::kNoDelivery) {
            if (!is_base) {
                retire_ability_for_delivery(ability_name, source.generation);
            }
            return false;
        }
        if (first.code != DeliveryResolveCode::kOk || first.primary_local_path.empty()) {
            return false;
        }
        out_path = first.primary_local_path;
    }
    out_content = read_file_bytes(out_path);
    return !out_content.empty();
}

} // namespace compat
