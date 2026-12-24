//
//  i_delivery_provider.hpp
//  compat
//
//  原生投放（native_delivery protocol 2）解析结果提供者接口。
//
//  设计约束：
//    - 纯标准库头文件，不依赖 pie / Legacy / 平台头，也不 include 任何 private 头（iOS podspec glob 与 OHOS 构建安全）；
//    - 对齐真实 ElasticDelivery SDK：DeliveryResolvedItem 与其公开对象 NativeResourceItem 同形，
//      不强校验 runtime / runtime_type（SDK 不向端侧透出 runtime），端侧按 page_uuid + resource_type == "file" + ext["role"] 识别 Mega 条目；
//    - 严格 md5 / minBaseVersion 等入表校验统一下沉在 DynamicAbilityManager::sync_from_delivery，provider 只负责透传。
//

#ifdef __cplusplus

#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace compat {

/// 单个投放条目在端侧的解析状态
enum class DeliveryResolveCode {
    kOk = 0,             ///< 已落盘（或缓存命中），primary_local_path 可直接读取
    kNotReady = 1,       ///< 仅目录同步（need_download=false）出现：元数据可用，文件尚未落盘
    kDownloadFailed = 2, ///< 托管下载失败（瞬态）
    kNoDelivery = 3,     ///< 权威判定：无投放 / 已下线 / 当前宿主版本不命中
};

/// 投放索引不可用时（SDK 未就绪、非主进程、索引未就绪、未开启等）的降级信息
struct DeliveryFallbackInfo {
    std::string err_code;  ///< NOT_ENABLED / SDK_NOT_READY / NOT_MAIN_PROCESS / INDEX_NOT_READY ...
    std::string reason;
};

/// 与 ElasticDelivery NativeResourceItem 同形的端侧解析条目
struct DeliveryResolvedItem {
    std::string page_uuid;
    std::string delivery_key;
    DeliveryResolveCode code = DeliveryResolveCode::kNoDelivery;
    std::string resource_id;
    std::string resource_type;  ///< Mega 条目固定为 "file"
    std::string resource_name;
    int64_t resource_version = 0;
    std::string deliver;
    std::string primary_local_path;  ///< code == kOk 时非空；目录同步的 kNotReady 为空
    std::string primary_url;
    std::string primary_md5;         ///< 原样透传，严格校验在 DynamicAbilityManager 入表阶段
    /// 构建 ext 原样透传：role / semver / apis / minBaseVersion / requiredStaticApis ...
    std::map<std::string, std::string> ext;
};

/// 解析结果回调：契约为恰好触发一次。
/// items 与 fallback 互斥：fallback 有值表示索引不可用（onFallback），否则 items 为权威结果（onResult，可为空）。
/// onFallback 可能在 resolve 调用线程内同步就地触发，回调可能在进程级共享协程池上触发。
using DeliveryResolveCallback =
    std::function<void(std::vector<DeliveryResolvedItem>, std::optional<DeliveryFallbackInfo>)>;

/// 投放解析提供者：Android 由 Java 8 桥接注入，测试 / 预发调试由 FullJsonDeliveryProvider 提供，后续鸿蒙 / iOS 直接复用
class IDeliveryProvider {
public:
    virtual ~IDeliveryProvider() = default;

    /// 解析整页（Full 快照）：page_uuid 下全部 Mega 条目，用于目录同步与周期热更
    /// @param need_download false 仅读目录（未落盘条目返回 kNotReady）；true 等待托管下载落盘后返回 kOk / kDownloadFailed
    virtual void resolve_page(const std::string& page_uuid,
                              bool need_download,
                              DeliveryResolveCallback callback) = 0;

    /// 解析单个 delivery_key（底座或某能力）：ensure_loaded 对 kNotReady 条目以 need_download=true 发起
    virtual void resolve(const std::string& page_uuid,
                         const std::string& delivery_key,
                         bool need_download,
                         DeliveryResolveCallback callback) = 0;

    // ---- 可取消扩展（非破坏性：默认实现转发到纯虚接口，既有子类零改动） ----
    // 调用方等待回调超时后会放弃等待；若 provider 在服务端 / 进程级表里为该请求挂起了上下文（闭包、JNI 引用、
    // 下载任务等），应重写下面两个 *_with_token 返回非 0 令牌，并通过重写 cancel_resolve 在超时后立即释放。
    // 返回 0 表示「无需取消」：请求已同步就地回调、未能发出，或 provider 没有任何需要清理的挂起状态。

    /// 带请求令牌的 resolve_page；默认转发到 resolve_page 并返回 0
    virtual uint64_t resolve_page_with_token(const std::string& page_uuid,
                                             bool need_download,
                                             DeliveryResolveCallback callback) {
        resolve_page(page_uuid, need_download, std::move(callback));
        return 0;
    }

    /// 带请求令牌的 resolve；默认转发到 resolve 并返回 0
    virtual uint64_t resolve_with_token(const std::string& page_uuid,
                                        const std::string& delivery_key,
                                        bool need_download,
                                        DeliveryResolveCallback callback) {
        resolve(page_uuid, delivery_key, need_download, std::move(callback));
        return 0;
    }

    /// 调用方已放弃等待（超时）：释放令牌对应的挂起请求。默认无操作；契约仍为恰好触发一次，
    /// 取消后迟到的回调会被调用方忽略，实现不得依赖 cancel_resolve 一定会被调用
    virtual void cancel_resolve(uint64_t /*request_token*/) {}
};

}  // namespace compat

#endif
