#ifdef __cplusplus

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

#include <pie_include_header.h>
#include <interface/i_dynamic_engine_delegator.hpp>
#include <interface/i_dynamic_engine_impl.hpp>
#include <protocols.hpp>
#include <serial_queue.hpp>
#include <uuid.hpp>

using json = pie::JSON;

namespace compat {

uint32_t last_runtime_leaked_objects();

/// 1:1 drop-in LegacyEngineWrapper backed by compat's handle table (mde_engine_handle_*).
/// Exposes the exact legacy public surface expected by iOS/Android/HarmonyOS facades and DynamicAbilityManager.
class LegacyEngineWrapper : public IDynamicEngineImpl,
                           public std::enable_shared_from_this<LegacyEngineWrapper> {
public:
    LegacyEngineWrapper();
    ~LegacyEngineWrapper() override;

    std::string uuid();

    void set_delegator(std::shared_ptr<IDynamicEngineDelegator> delegator) override;
    const IDynamicEngineDelegator* get_delegator() const override;
    std::shared_ptr<IDynamicEngineDelegator> delegator() const;

    void set_js_queue(std::weak_ptr<SerialQueue> queue);

    void dispatch(mega::DynamicAbilityCall call) override;
    void ability_call(AbilityEntryProps props) override;

    bool reload_with_js_content(std::string js_str, std::string js_file_path);
    bool reload_with_js_content(const std::string& js_content) override;
    bool evaluate_js(const std::string& js_str, const std::string& js_file_path) override;
    bool evict_ability_module(const std::string& ability_name) override;
    void reset();

    template <typename F>
    bool run_on_js_thread(F&& fn) {
        return run_on_js_thread(std::function<void()>(std::forward<F>(fn)));
    }
    bool run_on_js_thread(std::function<void()> task) override;

    size_t pending_calls() const;
    uint64_t engine_handle() const;
    void set_engine_handle(uint64_t handle);
    bool is_in_actor_callback() const;

    // Legacy compatibility hooks kept for source compatibility with older call sites.
    void drain_pending_jobs();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

std::shared_ptr<LegacyEngineWrapper> get_legacy_wrapper();

} // namespace compat

#endif // __cplusplus
