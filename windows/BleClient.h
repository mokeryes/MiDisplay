#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "BleHandoff.h"

enum class BleStatus
{
    Stopped,
    Waiting,
    Unavailable,
    PoweredOff,
    PermissionDenied,
    Scanning,
    Connecting,
    Authenticating,
    Ready,
    Retrying,
    AuthFailed,
    InvalidToken,
};

wchar_t const* BleStatusLabel(BleStatus status) noexcept;

struct BleTarget
{
    std::string monitorId;
    std::string token;
    std::string deviceId;   // 可选：8 位大写十六进制短 ID
    std::string bleAddress; // 可选：记住的蓝牙 MAC 地址 AA:BB:CC:DD:EE:FF

    bool operator==(BleTarget const& other) const = default;
};

// 原生 C++/WinRT BLE 管理器：
// - 支持多台显示器并发免配对 GATT 直连、自动 AUTH 鉴权与 STATE 状态同步
// - 支持附近 MonitorSwitchBLE 广播扫描（合并主广播包与 Scan Response 中的 8 位短 ID）
// - 支持断线指数退避重连、rate_limited 30s 锁定退避与命令 RTT 毫秒级测量
// - 懒加载：未启用蓝牙或未开始扫描前不启动任何后台线程或 WinRT 组件
class BleManager
{
public:
    BleManager();
    ~BleManager();

    BleManager(BleManager const&) = delete;
    BleManager& operator=(BleManager const&) = delete;

    void SetTarget(BleTarget const& target);
    void RemoveTarget(std::string const& monitorId);
    // 手动重连：非 Ready 会话立即打破退避；Ready 会话默认不打断（force == true 才强制断开重连）
    void Reconnect(std::string const& monitorId, bool force = false);
    // 系统唤醒：立即唤醒所有非 Ready 会话重连（重置退避与临时黑名单）
    void ReconnectAll();
    void StopAll();

    void Send(
        std::string const& monitorId,
        BleProtocol::Command const& command,
        std::function<void(std::optional<BleProtocol::Response>, std::optional<int>)> completion);

    // Pin the authenticated monitor and GATT session. Invoke the returned
    // synchronous transport only from the handoff worker, never the tray UI.
    BleProtocol::HandoffTransport BindHandoff(std::string const& monitorId,
                                               std::string const& expectedDeviceId) const;

    void Ping(
        std::string const& monitorId,
        std::function<void(std::optional<int>)> completion = {});

    void StartDiscovery();
    void StopDiscovery();

    std::function<void(std::string const& monitorId, BleStatus status, std::optional<int> latencyMs)> OnStatus;
    std::function<void(std::string const& monitorId, std::optional<std::string> const& deviceId, std::string const& bleAddress)> OnIdentify;
    std::function<void(std::string const& monitorId, BleProtocol::Response const& response)> OnState;
    std::function<void(std::vector<BleProtocol::DiscoveredBleDevice> const& devices)> OnDiscoveryUpdate;
    std::function<void(BleStatus centralStatus)> OnCentralStateChange;

private:
    struct Impl;
    std::shared_ptr<Impl> m_impl;
};

// 通过无线 ADB 一键完成显示器端蓝牙服务安装/配对 Token 写入与设备短 ID 读取
namespace BleProvisioner
{
    struct ProvisionOutcome
    {
        bool ok{ false };
        std::string token;
        std::string deviceId;
        std::wstring errorMessage;
    };

    std::optional<std::wstring> BundledApkPath();
    std::string RandomDigitsToken();

    ProvisionOutcome ProvisionViaAdb(
        std::wstring const& rawAdbAddress,
        std::string const& existingToken,
        std::function<void(std::wstring const&)> progress = {});
}
