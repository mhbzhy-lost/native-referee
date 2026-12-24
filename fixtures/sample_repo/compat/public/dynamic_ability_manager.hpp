//
//  dynamic_ability_manager.hpp
//  compat
//
//  Created by dev on 2026/6/29.
//

#ifdef __cplusplus

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <legacy_core/inject/i_dynamic_ability_registry.hpp>

#include <i_delivery_provider.hpp>
#include <interface/i_dynamic_engine_impl.hpp>

namespace compat {

/// DynamicAbilityManager 的能力元数据记录：纯 原生投放条目（IDeliveryProvider 解析结果入表后的形态）
struct AbilityRecord {
    std::string md5;  ///< 严格 32 位小写 hex（入表阶段校验）
    std::vector<std::string> apis;
    /// 投放托管落盘路径；为空表示目录同步时为 NOT_READY / DOWNLOAD_FAILED，ensure_loaded 时再以 need_download=true 解析
    std::string local_path;
    /// resourceVersion（严格单调递增）
    int64_t resource_version = 0;

    // --- 快照内的底座身份（ext.role == "base" 的条目），同批入表记录一致 ---
    std::string base_md5;
    /// 底座条目的托管落盘路径（为空表示需解析）
    std::string base_local_path;
    /// 底座条目的 delivery_key（通常为 mega_dynamic_base），ensure_loaded 以其发起底座 resolve
    std::string base_delivery_key;
};

/// 动态能力管理器
/// 职责：
///   1. 维护能力元数据 registry（名称 → AbilityRecord），唯一来源是 原生投放（IDeliveryProvider）
///   2. 懒加载能力到 JS 引擎（只依赖 IDynamicEngineImpl 双核抽象，不感知 Legacy / Native JS Engine 具体类）
///   3. 暴露 IDynamicAbilityRegistry 接口供 core 通道查询
///
/// 投放模式：注入 provider（set_delivery_provider）即为投放模式，is_ready() 以「已应用过快照」为准；
/// 未注入 provider 时 registry 恒为空、is_ready() 恒为 false。
///
/// 线程模型：
///   - registry_ / loaded_abilities_ / base_loaded_ 由 mutex_ 保护；
///   - 「引擎变更（评估 / 整包重载 / 驱逐）+ 对应状态标记」是原子单元，整体在引擎的 JS 执行上下文中执行，
///     并以 engine_mutation_mutex_ 串行化。锁序硬规定：先 engine_mutation_mutex_，再按需短锁 mutex_，绝不反序；
///     任何锁都不得跨 run_on_js_thread 的等待持有。
///
/// 实例必须由 std::shared_ptr 持有三端均通过 std::make_shared 构造）：后台节流刷新
/// 经 weak_ptr 守护，非 shared_ptr 持有的实例不会触发后台刷新（其余功能不受影响）。
class DynamicAbilityManager : public ::mega::IDynamicAbilityRegistry,
                              public std::enable_shared_from_this<DynamicAbilityManager> {
public:
    /// 构造管理器，注入 JS 引擎（双核抽象：Legacy / Native JS Engine 均实现 IDynamicEngineImpl）
    explicit DynamicAbilityManager(std::shared_ptr<IDynamicEngineImpl> engine);

    ~DynamicAbilityManager() override = default;

    // --- IDynamicAbilityRegistry 实现 ---
    // 三者均在节流窗口到期时非阻塞投递一次后台 sync_from_delivery（冷启恢复 / 周期热更 / 下线感知）

    bool is_ready() const override;
    bool has_ability(const std::string& ability_name) const override;
    bool can_i_use(const std::string& ability_name,
                   const std::string& api_name) const override;
    std::shared_ptr<mega::IDynamicAbilityDispatcher> get_dispatcher() const override;
    bool ensure_loaded(const std::string& ability_name) override;

    // --- 管理 API ---

    /// 平台日志回调
    using LogCallback = std::function<void(const std::string&)>;
    void set_log_callback(LogCallback cb) { log_cb_ = std::move(cb); }

    // --- 原生投放 ---

    /// 注入投放 provider：清空当前 registry 与已加载状态（旧模块从引擎驱逐），此后的目录同步 / 能力解析均经 provider。
    /// 不立即同步；下一次 is_ready() / has_ability() / ensure_loaded() 按节流窗口自动触发，或显式调用 sync_from_delivery()。
    /// @param page_uuid Mega 投放页，默认 mega_dynamic_ability
    void set_delivery_provider(std::shared_ptr<IDeliveryProvider> provider,
                               std::string page_uuid = "mega_dynamic_ability");

    /// 移除 provider（仅供测试/调试恢复状态）：清空 registry 与已加载状态，is_ready() 回到 false
    void clear_delivery_provider();

    /// 是否处于投放模式（已注入 provider）
    bool has_delivery_provider() const;

    /// 节流窗口：已就绪时的常规重刷间隔（默认 60000ms）、未就绪 / 曾 fallback 时的短间隔（默认 2000ms）
    void set_delivery_refresh_intervals_ms(int64_t ready_interval_ms, int64_t fallback_interval_ms);

    /// ensure_loaded 内单次 resolve(need_download=true) 的等待上限（默认 1500ms；单次 ensure_loaded 总预算 4500ms）
    void set_delivery_resolve_timeout_ms(int64_t timeout_ms);

    /// 目录同步（resolve_page(need_download=false)）并原子替换 registry；timeout_ms 上限 1500ms。
    /// 返回 true 表示 provider 经 onResult 回复（快照已生效，哪怕为空）；超时 / onFallback 返回 false。
    /// 不得在 JS 队列线程上调用：权威 NO_DELIVERY 驱逐需要回到 JS 执行上下文。
    bool sync_from_delivery(int timeout_ms = 1500);

    /// 立即（绕过节流窗口）非阻塞投递一次后台 sync_from_delivery；已有在途刷新时合并。
    /// 供平台在收到投放推送后调用以缩短热更生效延迟。
    void request_async_delivery_refresh() const;

    /// 最近一次 onFallback 的 err_code（从未 fallback、或其后已成功应用新快照则为空）
    std::string last_delivery_fallback_code() const;

    /// 已加载能力的 resourceVersion；未加载 / 不在 registry 恒为 0
    int64_t loaded_resource_version(const std::string& ability_name) const;

private:
    /// 投放快照中的底座身份（ext.role == "base" 的条目）
    struct DeliveryBase {
        std::string delivery_key;
        std::string url;
        std::string md5;
        std::string local_path;  // 目录同步时可能为空（NOT_READY）
        int64_t version = 0;
        bool valid = false;      // 缺失 / NO_DELIVERY / md5 非法 均为 false，此时任何能力都不入表
    };

    /// 一次投放解析的来源快照：provider / page / 配置代际在 await 之前捕获，
    /// 回调落地（onFallback 诊断）与快照提交前逐项复核；期间 clear_delivery_provider() / 替换 provider /
    /// 应用新快照 / 权威下线都会让代际自增，过期结果一律丢弃，绝不后到覆盖新 provider 状态
    struct DeliverySource {
        std::shared_ptr<IDeliveryProvider> provider;
        std::string page_uuid;
        uint64_t generation = 0;
    };

    std::unordered_map<std::string, AbilityRecord> registry_;
    std::unordered_set<std::string> loaded_abilities_;
    const std::shared_ptr<IDynamicEngineImpl> engine_;
    bool config_loaded_ = false;
    bool base_loaded_ = false;
    /// 配置代际：每次替换 registry 就自增。ensure_loaded 在阶段 1 记录快照，
    /// 写 base_loaded_ / loaded_abilities_ 之前校验，防止热更新期间把旧配置的加载结果写进新配置的状态
    uint64_t config_generation_{0};
    mutable std::shared_mutex mutex_;

    /// 引擎变更串行锁：把 ensure_loaded 的「JS 加载 + 标记」与 evict_modules 的「过滤 + 驱逐」做成互斥的原子单元，
    /// 防止锁外推迟的旧驱逐删掉新一代已重新加载的模块。两处单元都整体在引擎的 JS 执行上下文内执行并在此处上锁，
    /// 因此本锁绝不跨 run_on_js_thread 的等待持有（否则会与 JS 上下文形成 AB-BA 死锁）。
    /// 锁序：先 engine_mutation_mutex_，再按需短锁 mutex_；持有 mutex_ 时绝不再申请本锁。
    mutable std::mutex engine_mutation_mutex_;

    LogCallback log_cb_;

    // --- 投放状态（mutex_ 保护，原子量除外）---
    std::shared_ptr<IDeliveryProvider> delivery_provider_;
    std::string delivery_page_uuid_ = "mega_dynamic_ability";
    DeliveryBase delivery_base_;
    /// 最近一次目录同步是否以 onFallback 结束：决定节流窗口取短间隔
    bool last_sync_fallback_ = false;
    std::string last_delivery_fallback_code_;
    /// 串行化目录同步：显式同步等待在途刷新，后台刷新遇在途同步则让位
    std::mutex delivery_sync_mutex_;
    std::atomic<int64_t> ready_refresh_interval_ms_{60000};
    std::atomic<int64_t> fallback_refresh_interval_ms_{2000};
    std::atomic<int64_t> delivery_resolve_timeout_ms_{1500};
    /// 最近一次刷新尝试（显式同步或后台投递）的时刻：节流窗口的基准；0 表示下次查询立即触发
    mutable std::atomic<int64_t> last_refresh_attempt_ms_{0};
    /// 后台刷新在途标记：同一时刻最多一个刷新线程，后续请求合并（防风暴）
    mutable std::atomic<bool> refresh_in_flight_{false};

    void log(const std::string& msg) const;

    /// 投放模式且节流窗口到期：读锁内判定（调用方持 mutex_ 读锁）
    bool delivery_refresh_due_locked() const;

    /// sync_from_delivery 实现：wait_for_peer 为 false 时（后台刷新）遇在途同步直接让位
    bool sync_from_delivery_impl(int64_t timeout_ms, bool wait_for_peer);

    /// 当前投放来源（调用方持 mutex_ 读锁）；无 provider 时 provider 为空
    DeliverySource delivery_source_locked() const;

    /// 来源是否仍为当前（调用方持 mutex_ 读锁或写锁）：provider / page / 代际逐项一致
    bool delivery_source_current_locked(const DeliverySource& source) const;

    /// 以 source.provider 发起解析并等待恰好一次回调（shared_ptr<WaitState>，超时后迟到回调无悬垂）。
    /// delivery_key 为空走 resolve_page，否则走单能力 resolve；发起前复核来源仍为当前，否则直接返回 false。
    /// 超时且 provider 返回了请求令牌时立即 cancel_resolve(token)，杜绝 provider 侧挂起上下文泄漏。
    /// 返回 false 表示来源已过期 / 超时 / provider 异常 / onFallback（后者仅在来源仍为当前时记录 fallback）
    bool await_delivery_resolve(const DeliverySource& source,
                                const std::string& delivery_key,
                                bool need_download,
                                int64_t wait_ms,
                                std::vector<DeliveryResolvedItem>& out_items,
                                std::optional<DeliveryFallbackInfo>& out_fallback);

    /// 记录 onFallback：写锁内复核来源仍为当前（过期的 fallback 不污染诊断与节流口径），只记诊断信息，registry 与 is_ready 保持不变
    void record_delivery_fallback(const DeliverySource& source, const DeliveryFallbackInfo& fallback);

    /// 入表阶段：构建 new_registry 并在单个写锁内原子替换；提交前复核来源（provider / page / 代际）仍为当前，
    /// 过期快照直接丢弃并返回 false（out_retired 为空）。返回 true 表示已提交，out_retired 为需要从引擎模块表
    /// 驱逐的能力名，out_generation 为提交后的代际（调用方必须在释放 mutex_ 与 delivery_sync_mutex_ 之后再驱逐）
    bool apply_delivery_snapshot(const std::vector<DeliveryResolvedItem>& items,
                                 const DeliverySource& source,
                                 std::vector<std::string>& out_retired,
                                 uint64_t& out_generation);

    /// ensure_loaded 途中首次发现权威 NO_DELIVERY：写锁内移除 registry / loaded 并递增代际，
    /// 释放写锁后再清理引擎模块表。代际已变则忽略（陈旧结论）
    void retire_ability_for_delivery(const std::string& ability_name, uint64_t snapshot_gen);

    /// 从引擎模块表驱逐指定能力：整体在引擎的 JS 执行上下文内持 engine_mutation_mutex_ 执行——
    /// 先短持 mutex_ 读锁过滤，仅对当前不在 loaded_abilities_ 中的能力调用 engine_->evict_ability_module，
    /// 锁外推迟的旧驱逐因此不会删掉新一代已重新加载的模块。
    /// expected_gen 为这些能力被下线时的代际，仅用于诊断；调用方不得持有 mutex_ / delivery_sync_mutex_ / engine_mutation_mutex_
    void evict_modules(const std::vector<std::string>& names, uint64_t expected_gen) const;

    /// 获取 bundle 内容到内存：读取投放条目的托管落盘路径，路径为空时先以 need_download=true 解析等待落盘
    /// （受 deadline 预算约束）。文件读取在调用方线程完成，不持任何锁。
    /// source 为 Phase 1 捕获的投放来源（代际即 snapshot_gen）：解析经原 provider 发起，来源过期则不再解析
    bool acquire_bundle(const std::string& ability_name,
                        const AbilityRecord& record,
                        bool is_base,
                        const DeliverySource& source,
                        std::chrono::steady_clock::time_point deadline,
                        std::string& out_path,
                        std::string& out_content);
};

}  // namespace compat

#endif
