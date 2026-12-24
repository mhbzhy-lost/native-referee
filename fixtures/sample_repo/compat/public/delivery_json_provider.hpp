//
//  delivery_json_provider.hpp
//  compat
//
//  以 Full JSON 报文（native_delivery / protocolVersion 2 / artifactType full）为数据源的 IDeliveryProvider，
//  供单测与预发调试直接消费共享 Golden Fixture，不依赖真实 ElasticDelivery SDK。
//
//  纯 public 头：不 include 任何 private 头；JSON 解析细节全部隐藏在 .cpp 的 pimpl 中。
//

#ifdef __cplusplus

#pragma once

#include <memory>
#include <optional>
#include <string>

#include <i_delivery_provider.hpp>

namespace compat {

class FullJsonDeliveryProvider final : public IDeliveryProvider {
public:
    /// @param expected_environment 预发固定为 1：scope.environment 不一致整包拒收
    /// @param expected_platform    如 "android"：scope.platform 不一致整包拒收
    /// @param app_version          宿主版本（如 "10.70.20"），用于 targeting 的 appVersion 逐段数值比较
    /// @param os_version           系统版本（如 "16"），用于 targeting 的 osVersion 逐段数值比较
    /// @param cache_dir            落盘根目录：<cache_dir>/<deliveryKey>/<md5>_<url 末段>。
    ///                            本 provider 不托管下载：消费方按该路径预先放置文件；缺失时目录同步返回 kNotReady、
    ///                            need_download=true 返回 kDownloadFailed
    FullJsonDeliveryProvider(int expected_environment,
                               std::string expected_platform,
                               std::string app_version,
                               std::string os_version,
                               std::string cache_dir);
    ~FullJsonDeliveryProvider() override;

    /// 某条目在该 provider 口径下的落盘路径：<cache_dir>/<deliveryKey>/<md5>_<url 末段>（md5 为空取 "nomd5"）。
    /// 本 provider 不托管下载，消费方按此路径预先放置文件即可被 resolve 为 kOk
    static std::string local_path_for(const std::string& cache_dir,
                                      const std::string& delivery_key,
                                      const std::string& md5,
                                      const std::string& url);

    /// 应用一份 Full JSON 报文；通过校验后原子替换当前快照，失败返回 false 且保留旧快照。
    /// 校验口径与 投放内核一致：scope（type=GLOBAL / environment / platform / publishTrack）整包拒收、
    /// ext 含非 string 整包拒收、坏 6 段 itemKey 仅弃该条 item。
    bool apply_full_json(const std::string& full_json);

    /// 最近一次 apply_full_json 失败原因（成功后清空），供诊断
    std::string last_error() const;

    /// 模拟索引不可用：设置后 resolve / resolve_page 均以 onFallback 就地回调；置空恢复
    void set_fallback(std::optional<DeliveryFallbackInfo> fallback);

    void resolve_page(const std::string& page_uuid,
                      bool need_download,
                      DeliveryResolveCallback callback) override;

    void resolve(const std::string& page_uuid,
                 const std::string& delivery_key,
                 bool need_download,
                 DeliveryResolveCallback callback) override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace compat

#endif
