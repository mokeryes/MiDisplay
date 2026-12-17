#pragma once

#include <optional>
#include <string>
#include <vector>

#include "BleProtocol.h"
#include "DdcProtocol.h"
#include "HotkeyConfig.h"
#include "PeerProtocol.h"
#include "SoftKvmProtocol.h"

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
        // 持久化绑定的物理屏幕 stableKey（EDID monitorDevicePath 或 GDI 名）；空 = 未显式绑定，走智能匹配
        std::wstring linkedDisplayKey;
        // 用户显式「互换对应」标记：为 true 时自动自愈不得撤销
        bool manualDisplayOverride{ false };
        // 最近一次在本机物理活跃时锁定的合法物理输入端口（23/24/29/30）；缺省为 nullopt
        std::optional<int> lastKnownLocalPort;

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

    // 本机持久 8 位大写十六进制主机 ID（用于多主机端口 OS 租约同步，持久化于 HKCU\Software\Wuhan\MiDisplay\HostId）
    std::string HostId();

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

    // 原语义保持不变：注册表无值时返回 false（旧 SettingsWindow / StartupTests 依赖）
    std::optional<bool> CaptureVolumeKeys();
    bool SetCaptureVolumeKeys(bool enabled);
    // 注册表是否曾写入过 CaptureVolumeKeys（用于区分"全新安装"与"用户显式关闭"）
    bool HasCaptureVolumeKeysPreference();
    // 全新安装默认 true；老用户显式写过 0 则尊重 false
    bool EffectiveCaptureVolumeKeys();

    std::optional<bool> ShowMonitorVolumeOsd();
    bool SetShowMonitorVolumeOsd(bool show);

    // 多屏同步切源（注册表 SyncInputSwitch REG_DWORD，默认 false）
    bool SyncInputSwitch();
    bool SetSyncInputSwitch(bool enabled);

    // 全局快捷键配置（注册表 HotkeysJson 字符串值；缺省 / 损坏时返回默认空配置）
    Hotkeys::HotkeyConfig LoadHotkeys();
    bool SaveHotkeys(Hotkeys::HotkeyConfig const& config);

    // 音量键控制目标（持久化于 HotkeysJson 的 volumeTarget）
    Hotkeys::ControlTargetMode VolumeTargetMode();
    bool SetVolumeTargetMode(Hotkeys::ControlTargetMode mode);
    std::string VolumeFixedMonitorId();
    bool SetVolumeFixedMonitorId(std::string const& monitorId);

    // 面板模块可见性（供右键模块浮层定制，缺省均为 true）
    bool ShowPictureControlsInPanel();
    bool SetShowPictureControlsInPanel(bool show);
    bool ShowDisplayCardInPanel();
    bool SetShowDisplayCardInPanel(bool show);

    // 诊断日志开关（缺省 false；读取 / 写入时同步 AppLogger::Shared().SetDebugEnabled）
    bool DebugLoggingEnabled();
    bool SetDebugLoggingEnabled(bool enabled);

    // 异机分屏自动软断开拓扑开关（注册表 OffHostAutoDisconnectEnabled REG_DWORD，缺省 true）
    bool OffHostAutoDisconnectEnabled();
    bool SetOffHostAutoDisconnectEnabled(bool enabled);

    // 非智能外接显示器（DDC/CI 与 SoftwareGamma）持久化偏好（注册表 ExternalDisplaysJson）
    std::vector<DdcProtocol::ExternalDisplayPref> LoadExternalDisplayPrefs();
    bool SaveExternalDisplayPrefs(std::vector<DdcProtocol::ExternalDisplayPref> const& prefs);
    DdcProtocol::ExternalDisplayPref LoadExternalDisplayPref(
        std::wstring const& displayKey,
        std::wstring const& edidHardwareId = {});
    bool UpsertExternalDisplayPref(DdcProtocol::ExternalDisplayPref const& pref);

    // Peer Link 双机协同持久化配置（本机 hostId / 已信主机 / 全局多屏物理毫米布局）
    PeerProtocol::PeerLinkConfig LoadPeerLinkConfig();
    bool SavePeerLinkConfig(PeerProtocol::PeerLinkConfig const& config);
    bool SavePeerSharedLayout(PeerProtocol::SharedPeerLayout const& layout);
    bool SavePeerUnifiedLayout(PeerProtocol::UnifiedWorkspaceLayout const& layout);
    std::string LocalComputerNameUtf8();

    // 剪贴板与跨机文件粘贴同步偏好（默认开启，默认目录 %USERPROFILE%\Downloads\MiDisplay）
    bool ClipboardSyncEnabled();
    bool SetClipboardSyncEnabled(bool enabled);
    std::wstring DefaultPasteDirectory();
    bool SetDefaultPasteDirectory(std::wstring const& directory);

    // 跨屏键鼠共享 (Soft KVM Hold-to-Cross) 偏好（注册表 SoftKvmJson）
    SoftKvm::SoftKvmConfig LoadSoftKvmConfig();
    bool SaveSoftKvmConfig(SoftKvm::SoftKvmConfig const& config);

    // 允许输入裸 IP，自动补 :5555；非法输入返回 nullopt
    std::optional<std::wstring> Normalize(std::wstring const& raw);
}
