#include <mde/mde_c_api.h>

#include <dynamic_ability_manager.hpp>
#include <i_delivery_provider.hpp>
#include <interface/i_dynamic_engine_delegator.hpp>
#include <platform_injection.hpp>
#include <legacy_engine_wrapper.hpp>

#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace compat;

namespace {

class MockDelegator final : public IDynamicEngineDelegator {
public:
    bool skip_sync_callback = false;

    void sync_call(std::string ability, std::string api, pie::JSON params,
                   std::function<void(pie::JSON)> callback) const override {
        if (skip_sync_callback) {
            return;
        }
        pie::JSON res = pie::JSON::object({
            {"statusCode", 0},
            {"type", "result"},
            {"data", pie::JSON::object({
                         {"ability", ability},
                         {"api", api},
                         {"echo", params.value<std::string>("msg", "")},
                     })},
        });
        if (callback) {
            callback(res);
        }
    }

    void async_call(std::string ability, std::string api, pie::JSON params,
                    std::function<void(pie::JSON)> callback) const override {
        if (!callback) {
            return;
        }
        callback(pie::JSON::object({
            {"statusCode", 0},
            {"type", "result"},
            {"data", pie::JSON::object({
                         {"ability", ability},
                         {"api", api},
                         {"async_echo", params.value<std::string>("msg", "")},
                     })},
            {"code", ""},
            {"msg", ""},
        }));
        callback(pie::JSON::object({
            {"statusCode", 99},
            {"type", "result"},
            {"data", nullptr},
            {"code", ""},
            {"msg", ""},
        }));
    }
};

class MockDeliveryProvider final : public IDeliveryProvider {
public:
    std::string base_path;
    std::string ability_path;
    std::atomic<uint64_t> cancel_count{0};
    bool hang_once = false;

    void resolve_page(const std::string& page_uuid, bool /*need_download*/,
                      DeliveryResolveCallback callback) override {
        std::vector<DeliveryResolvedItem> items;

        DeliveryResolvedItem base;
        base.page_uuid = page_uuid;
        base.delivery_key = "mega_dynamic_base";
        base.code = DeliveryResolveCode::kOk;
        base.resource_id = "res_base";
        base.resource_type = "file";
        base.resource_version = 1;
        base.primary_local_path = base_path;
        base.primary_url = "https://cdn.example.com/base.js";
        base.primary_md5 = "0123456789abcdef0123456789abcdef";
        base.ext["role"] = "base";
        base.ext["semver"] = "1.0.0";
        items.push_back(base);

        DeliveryResolvedItem ab;
        ab.page_uuid = page_uuid;
        ab.delivery_key = "legacy_ab";
        ab.code = DeliveryResolveCode::kOk;
        ab.resource_id = "res_ab";
        ab.resource_type = "file";
        ab.resource_version = 2;
        ab.primary_local_path = ability_path;
        ab.primary_url = "https://cdn.example.com/legacy_ab.js";
        ab.primary_md5 = "fedcba9876543210fedcba9876543210";
        ab.ext["role"] = "ability";
        ab.ext["semver"] = "1.0.0";
        ab.ext["minBaseVersion"] = "1.0.0";
        ab.ext["apis"] = "echo,legacyEcho";
        items.push_back(ab);

        callback(std::move(items), std::nullopt);
    }

    void resolve(const std::string& page_uuid, const std::string& delivery_key, bool need_download,
                 DeliveryResolveCallback callback) override {
        resolve_page(page_uuid, need_download, [delivery_key, callback](auto items, auto fb) {
            std::vector<DeliveryResolvedItem> filtered;
            for (auto& it : items) {
                if (it.delivery_key == delivery_key) {
                    filtered.push_back(std::move(it));
                }
            }
            callback(std::move(filtered), std::move(fb));
        });
    }

    uint64_t resolve_page_with_token(const std::string& page_uuid, bool need_download,
                                     DeliveryResolveCallback callback) override {
        if (hang_once) {
            hang_once = false;
            return 42;
        }
        resolve_page(page_uuid, need_download, std::move(callback));
        return 0;
    }

    void cancel_resolve(uint64_t request_token) override {
        if (request_token == 42) {
            cancel_count.fetch_add(1, std::memory_order_acq_rel);
        }
    }
};

struct WaitResult {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    bool ok = false;
    std::string payload;

    void wait_or_fail(const char* label) {
        std::unique_lock<std::mutex> lock(mu);
        const bool hit = cv.wait_for(lock, std::chrono::seconds(5), [&] { return done; });
        if (!hit) {
            std::fprintf(stderr, "[COMPAT-SMOKE] TIMEOUT waiting for %s\n", label);
            std::exit(1);
        }
    }
};

void write_text(const std::filesystem::path& p, const std::string& s) {
    std::ofstream ofs(p, std::ios::binary);
    ofs << s;
}

} // namespace

int main() {
    std::printf("[COMPAT-SMOKE] start\n");

    // Verify built-in QuickJS is disabled in MDE core.
    assert(mde_has_builtin_quickjs() == 0);

    auto wrapper = std::make_shared<LegacyEngineWrapper>();
    auto delegator = std::make_shared<MockDelegator>();
    wrapper->set_delegator(delegator);
    PlatformInjection::instance().set_engine(wrapper);

    // 1. Test legacy dual-contract JS shim:
    //    - globalThis.__dynamicAbilityModules
    //    - window.__legacy_bridge__.syncCall (3-arg & 4-arg) & asyncCall
    //    - AbilityEntry.call / onResult / onError
    const std::string legacy_base_js = R"JS(
        globalThis.__dynamicAbilityModules['legacy_ab'] = {
            syncBridgeEcho: function(params, events) {
                var r = window.__legacy_bridge__.syncCall('hostAb', 'ping', { msg: params.msg });
                var d = (r && r.data !== undefined) ? r.data : r;
                return { fromBridge: d.echo, mode: 'legacy_sync' };
            },
            syncBridgeCb: function(params, events) {
                events.defer();
                window.__legacy_bridge__.syncCall('hostAb', 'ping', { msg: params.msg }, function(r) {
                    var d = (r && r.data !== undefined) ? r.data : r;
                    events.result({ fromBridgeCb: d.echo });
                });
            },
            asyncBridgeEcho: function(params, events) {
                events.defer();
                window.__legacy_bridge__.asyncCall('hostAb', 'aping', { msg: params.msg }, function(env) {
                    if (env.statusCode === 0 || env.status_code === 0) {
                        var d = (env && env.data !== undefined) ? env.data : env;
                        events.result({ fromAsyncBridge: d.async_echo });
                    }
                });
            }
        };
        globalThis.__mdeRegister('mde_ab', {
            hello: function(params, events) {
                return { greeting: 'hi:' + params.name };
            }
        });
    )JS";
    assert(wrapper->reload_with_js_content(legacy_base_js, "base.iife.js"));
    const std::string test_catalog = R"JSON({
      "schema_version": 2,
      "scope": {"env": "prod", "app_id": "example", "platform": "host"},
      "pages": [{
        "page_id": "mega_dynamic_ability",
        "resources": [
          {
            "delivery_key": "mega_dynamic_base",
            "resource_id": "res_base",
            "file_type": "js",
            "priority": 0,
            "entries": [{
              "entry_key": "mega_dynamic_ability:mega_dynamic_base:res_base:prod:example:host",
              "version": 1,
              "artifact": {
                "url": "https://cdn.example.com/base.js",
                "md5": "4cca137ef45354da4bd8f63d0776f8eb",
                "script": "globalThis.__dynamicAbilityModules=globalThis.__dynamicAbilityModules||{};"
              },
              "meta": {"role": "base", "ability_name": "mega_dynamic_base", "semver": "1.0.0"}
            }]
          },
          {
            "delivery_key": "mde_ab",
            "resource_id": "res_mde_ab",
            "file_type": "js",
            "priority": 0,
            "entries": [{
              "entry_key": "mega_dynamic_ability:mde_ab:res_mde_ab:prod:example:host",
              "version": 1,
              "artifact": {
                "url": "https://cdn.example.com/mde_ab.js",
                "md5": "348718b2a1b215fde03bf08f7c69e2ea",
                "script": "globalThis.__mdeRegister(\"mde_ab\",{hello:function(p){return {greeting:\"hi:\"+p.name};}});"
              },
              "meta": {"role": "ability", "ability_name": "mde_ab", "semver": "1.0.0", "min_base_version": "1.0.0", "apis": ["hello"]}
            }]
          },
          {
            "delivery_key": "legacy_ab",
            "resource_id": "res_legacy_ab",
            "file_type": "js",
            "priority": 0,
            "entries": [{
              "entry_key": "mega_dynamic_ability:legacy_ab:res_legacy_ab:prod:example:host",
              "version": 1,
              "artifact": {
                "url": "https://cdn.example.com/legacy_ab.js",
                "md5": "aadc8989db495e3b088d3d36e67fd5cb",
                "script": "globalThis.__dynamicAbilityModules[\"legacy_ab\"]={syncBridgeEcho:function(p){var r=window.__legacy_bridge__.syncCall(\"hostAb\",\"ping\",{msg:p.msg});var d=(r&&r.data!==undefined)?r.data:r;return {fromBridge:d.echo,mode:\"legacy_sync\"};},syncBridgeCb:function(p,e){e.defer();window.__legacy_bridge__.syncCall(\"hostAb\",\"ping\",{msg:p.msg},function(r){var d=(r&&r.data!==undefined)?r.data:r;e.result({fromBridgeCb:d.echo});});},asyncBridgeEcho:function(p,e){e.defer();window.__legacy_bridge__.asyncCall(\"hostAb\",\"aping\",{msg:p.msg},function(env){if(env.statusCode===0||env.status_code===0){var d=(env&&env.data!==undefined)?env.data:env;e.result({fromAsyncBridge:d.async_echo});}});}};"
              },
              "meta": {"role": "ability", "ability_name": "legacy_ab", "semver": "1.0.0", "min_base_version": "1.0.0", "apis": ["syncBridgeEcho", "syncBridgeCb", "asyncBridgeEcho"]}
            }]
          }
        ]
      }]
    })JSON";
    assert(mde_engine_handle_apply_catalog_json(wrapper->engine_handle(), test_catalog.data(), test_catalog.size()) == MDE_OK);

    // 1a. MDE native contract
    {
        auto w = std::make_shared<WaitResult>();
        AbilityEntryProps props;
        props.uuid = "call-1";
        props.ability = "mde_ab";
        props.api = "hello";
        props.params = pie::JSON::object({{"name", "mde"}});
        props.on_result = std::make_shared<ResultCallback>([w](pie::JSON res) {
            std::lock_guard<std::mutex> lock(w->mu);
            w->ok = true;
            w->payload = res.dump();
            w->done = true;
            w->cv.notify_all();
        });
        props.on_error = std::make_shared<AbilityErrorCallback>([w](pie::JSON err) {
            std::lock_guard<std::mutex> lock(w->mu);
            w->ok = false;
            w->payload = err.dump();
            w->done = true;
            w->cv.notify_all();
        });
        wrapper->ability_call(props);
        w->wait_or_fail("mde_ab.hello");
        if (!w->ok || w->payload.find("hi:mde") == std::string::npos) {
            std::fprintf(stderr, "[COMPAT-SMOKE] 1a FAILED ok=%d payload=%s\n", w->ok ? 1 : 0, w->payload.c_str());
            return 1;
        }
        std::printf("[COMPAT-SMOKE] 1a mde_ab.hello OK: %s\n", w->payload.c_str());
    }

    // 1b. Legacy __dynamicAbilityModules + window.__legacy_bridge__.syncCall (3-arg)
    {
        auto w = std::make_shared<WaitResult>();
        AbilityEntryProps props;
        props.uuid = "call-2";
        props.ability = "legacy_ab";
        props.api = "syncBridgeEcho";
        props.params = pie::JSON::object({{"msg", "pong"}});
        props.on_result = std::make_shared<ResultCallback>([w](pie::JSON res) {
            std::lock_guard<std::mutex> lock(w->mu);
            w->ok = true;
            w->payload = res.dump();
            w->done = true;
            w->cv.notify_all();
        });
        props.on_error = std::make_shared<AbilityErrorCallback>([w](pie::JSON err) {
            std::lock_guard<std::mutex> lock(w->mu);
            w->ok = false;
            w->payload = err.dump();
            w->done = true;
            w->cv.notify_all();
        });
        wrapper->ability_call(props);
        w->wait_or_fail("legacy_ab.syncBridgeEcho");
        if (!w->ok || w->payload.find("pong") == std::string::npos) {
            std::fprintf(stderr, "[COMPAT-SMOKE] 1b FAILED ok=%d payload=%s\n", w->ok ? 1 : 0, w->payload.c_str());
            return 1;
        }
        std::printf("[COMPAT-SMOKE] 1b legacy syncBridgeEcho OK: %s\n", w->payload.c_str());
    }

    // 1c. Legacy window.__legacy_bridge__.syncCall (4-arg callback)
    {
        auto w = std::make_shared<WaitResult>();
        AbilityEntryProps props;
        props.uuid = "call-3";
        props.ability = "legacy_ab";
        props.api = "syncBridgeCb";
        props.params = pie::JSON::object({{"msg", "cb-pong"}});
        props.on_result = std::make_shared<ResultCallback>([w](pie::JSON res) {
            std::lock_guard<std::mutex> lock(w->mu);
            w->ok = true;
            w->payload = res.dump();
            w->done = true;
            w->cv.notify_all();
        });
        wrapper->ability_call(props);
        w->wait_or_fail("legacy_ab.syncBridgeCb");
        assert(w->ok && w->payload.find("cb-pong") != std::string::npos);
        std::printf("[COMPAT-SMOKE] 1c legacy syncBridgeCb OK: %s\n", w->payload.c_str());
    }

    // 1d. Legacy window.__legacy_bridge__.asyncCall
    {
        auto w = std::make_shared<WaitResult>();
        AbilityEntryProps props;
        props.uuid = "call-4";
        props.ability = "legacy_ab";
        props.api = "asyncBridgeEcho";
        props.params = pie::JSON::object({{"msg", "async-pong"}});
        props.on_result = std::make_shared<ResultCallback>([w](pie::JSON res) {
            std::lock_guard<std::mutex> lock(w->mu);
            w->ok = true;
            w->payload = res.dump();
            w->done = true;
            w->cv.notify_all();
        });
        props.on_error = std::make_shared<AbilityErrorCallback>([w](pie::JSON err) {
            std::lock_guard<std::mutex> lock(w->mu);
            w->ok = false;
            w->payload = err.dump();
            w->done = true;
            w->cv.notify_all();
        });
        wrapper->ability_call(props);
        w->wait_or_fail("legacy_ab.asyncBridgeEcho");
        if (!w->ok || w->payload.find("async-pong") == std::string::npos) {
            std::fprintf(stderr, "[COMPAT-SMOKE] 1d FAILED ok=%d payload=%s\n", w->ok ? 1 : 0, w->payload.c_str());
            return 1;
        }
        std::printf("[COMPAT-SMOKE] 1d legacy asyncBridgeEcho OK: %s\n", w->payload.c_str());
    }

    // 2. Test IDynamicEngineDelegator::sync_call missing callback -> MDE_ERR_HOST_BRIDGE error envelope
    {
        delegator->skip_sync_callback = true;
        auto w = std::make_shared<WaitResult>();
        AbilityEntryProps props;
        props.uuid = "call-5";
        props.ability = "legacy_ab";
        props.api = "syncBridgeEcho";
        props.params = pie::JSON::object({{"msg", "nope"}});
        props.on_result = std::make_shared<ResultCallback>([w](pie::JSON res) {
            std::lock_guard<std::mutex> lock(w->mu);
            w->ok = true;
            w->payload = res.dump();
            w->done = true;
            w->cv.notify_all();
        });
        props.on_error = std::make_shared<AbilityErrorCallback>([w](pie::JSON err) {
            std::lock_guard<std::mutex> lock(w->mu);
            w->ok = false;
            w->payload = err.dump();
            w->done = true;
            w->cv.notify_all();
        });
        wrapper->ability_call(props);
        w->wait_or_fail("missing sync callback");
        delegator->skip_sync_callback = false;
        assert(!w->ok || w->payload.find("null") != std::string::npos);
        std::printf("[COMPAT-SMOKE] 2 missing sync callback handled OK\n");
    }

    // 3. Test evict_ability_module removes from __dynamicAbilityModules
    assert(wrapper->evict_ability_module("legacy_ab"));
    {
        auto w = std::make_shared<WaitResult>();
        AbilityEntryProps props;
        props.uuid = "call-6";
        props.ability = "legacy_ab";
        props.api = "syncBridgeEcho";
        props.params = pie::JSON::object();
        props.on_error = std::make_shared<AbilityErrorCallback>([w](pie::JSON err) {
            std::lock_guard<std::mutex> lock(w->mu);
            w->ok = false;
            w->payload = err.dump();
            w->done = true;
            w->cv.notify_all();
        });
        wrapper->ability_call(props);
        w->wait_or_fail("evicted legacy_ab");
        assert(!w->ok);
        std::printf("[COMPAT-SMOKE] 3 evict_ability_module OK\n");
    }

    // 4. Test DynamicAbilityManager + IDeliveryProvider -> mde_catalog_port_t & cancel_resolve
    const auto tmp_dir = std::filesystem::temp_directory_path() / "mde_compat_smoke";
    std::filesystem::create_directories(tmp_dir);
    const auto base_file = tmp_dir / "base.js";
    const auto ab_file = tmp_dir / "legacy_ab.js";
    write_text(base_file, "globalThis.__dynamicAbilityModules = globalThis.__dynamicAbilityModules || {};");
    write_text(ab_file, "globalThis.__dynamicAbilityModules['legacy_ab'] = { echo: function(p){ return {ok:true, p:p}; } };");

    auto provider = std::make_shared<MockDeliveryProvider>();
    provider->base_path = base_file.string();
    provider->ability_path = ab_file.string();

    auto mgr = std::make_shared<DynamicAbilityManager>(wrapper);
    mgr->set_delivery_provider(provider, "mega_dynamic_ability");

    // 4a. Timeout triggers cancel_resolve(42)
    provider->hang_once = true;
    assert(!mgr->sync_from_delivery(50));
    assert(provider->cancel_count.load() == 1);

    // 4b. Normal sync + ensure_loaded
    assert(mgr->sync_from_delivery(1500));
    assert(mgr->is_ready());
    assert(mgr->has_ability("legacy_ab"));
    assert(mgr->can_i_use("legacy_ab", "echo"));
    assert(mgr->ensure_loaded("legacy_ab"));
    assert(mgr->loaded_resource_version("legacy_ab") == 2);
    std::printf("[COMPAT-SMOKE] 4 delivery provider + cancel_resolve OK\n");

    std::filesystem::remove_all(tmp_dir);
    std::printf("[COMPAT-SMOKE] PASS\n");
    return 0;
}
