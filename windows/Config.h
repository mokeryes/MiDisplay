#pragma once

#include <optional>
#include <string>
#include <vector>

#include "BleProtocol.h"

// 多显示器配置与旧版注册表无损迁移。
// 存储在 HKCU\Software\Wuhan\MiDisplay（Monitors JSON + SelectedMonitorId），
// 若新路径为空会自动从旧版 HKCU\Software\Wuhan\MonitorSwitch 无损迁入，
// 同时 100% 向后兼容旧版单一 DeviceAddress / AdbAddress 注册表键值。
namespace Config
{
    struct MonitorProfile
    {
        std::string id;
        std::wstring name{ L"Redmi G Pro 27U" };
        bool bleEnabled{ false };
        std::string bleDeviceId;
        std::string bleToken{ std::string(BleProtocol::kDefaultBleToken) };
        std::string bleAddress;
        bool adbEnabled{ false };
        std::wstring adbAddress;

        std::wstring DisplayName() const;
        std::optional<std::wstring> NormalizedAdbAddress() const;
        bool HasValidBle() const noexcept;
        bool HasValidAdb() const;
        bool HasAnyTransport() const;
        bool HasDualTransport() const;

        BleProtocol::MonitorProfileData ToData() const;
        static MonitorProfile FromData(BleProtocol::MonitorProfileData const& data);

        bool operator==(MonitorProfile const& other) const = default;
    };

    std::string GenerateId();

    std::vector<MonitorProfile> LoadMonitors();
    bool SaveMonitors(std::vector<MonitorProfile> const& monitors);

    std::optional<std::string> SelectedMonitorId();
    bool SetSelectedMonitorId(std::optional<std::string> const& id);
    std::optional<MonitorProfile> SelectedMonitor();
    bool HasConfiguredMonitor();

    // 当蓝牙鉴权成功识别到设备短 ID / 蓝牙地址后自动回写持久化
    bool UpdateMonitorBleIdentity(
        std::string const& monitorId,
        std::optional<std::string> const& deviceId,
        std::optional<std::string> const& bleAddress);

    // 兼容旧版单显示器接口（映射到当前选中显示器的 ADB 地址）
    std::optional<std::wstring> DeviceAddress();
    bool SetDeviceAddress(std::optional<std::wstring> const& address);

    std::optional<bool> CaptureVolumeKeys();
    bool SetCaptureVolumeKeys(bool enabled);

    std::optional<bool> ShowMonitorVolumeOsd();
    bool SetShowMonitorVolumeOsd(bool show);

    // 多屏同步切源（注册表 SyncInputSwitch REG_DWORD，默认 false）
    bool SyncInputSwitch();
    bool SetSyncInputSwitch(bool enabled);

    // 允许输入裸 IP，自动补 :5555；非法输入返回 nullopt
    std::optional<std::wstring> Normalize(std::wstring const& raw);
}
