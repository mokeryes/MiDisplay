#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "AudioOutputMonitor.h"
#include "BleProtocol.h"
#include "DdcProtocol.h"
#include "HotkeyConfig.h"
#include "PeerProtocol.h"
#include "SoftKvmProtocol.h"

struct MdControlHost;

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
    // 权威写入：用户/权威来源确认的布局；upsert 活跃屏物理常量，合并组兄弟共享槽位同步（永不抹除），
    // 并 LWW 合并 canonicalOrigins。topology 缺省时回退到已持久化的 physicalTopology。
    bool SavePeerAuthoritativeLayout(
        PeerProtocol::UnifiedWorkspaceLayout const& layout,
        std::unordered_map<std::string, PeerProtocol::UnifiedDisplayOriginMm> const* canonicalOrigins = nullptr,
        PeerProtocol::PhysicalTopologyConfig const* topology = nullptr);
    // 运行期只读写入：仅持久化 unifiedLayout 快照，并仅为从未记录的新 key 播种初始常量，
    // 绝不覆盖任何已记录 key 的坐标 / 尺寸 / 旋转 / 时间戳。
    bool SavePeerRuntimeLayout(
        PeerProtocol::UnifiedWorkspaceLayout const& layout,
        std::unordered_map<std::string, PeerProtocol::UnifiedDisplayOriginMm> const* canonicalOrigins = nullptr,
        PeerProtocol::PhysicalTopologyConfig const* topology = nullptr);
    std::string LocalComputerNameUtf8();

    // 剪贴板与跨机文件粘贴同步偏好（默认开启，默认目录 %USERPROFILE%\Downloads\MiDisplay）
    bool ClipboardSyncEnabled();
    bool SetClipboardSyncEnabled(bool enabled);
    std::wstring DefaultPasteDirectory();
    bool SetDefaultPasteDirectory(std::wstring const& directory);

    // 跨屏键鼠共享 (Soft KVM Symmetric v2) 偏好（注册表 SoftKvmJson；旧 role/controllerHostId/roleUpdatedAtMs 向后兼容忽略）
    SoftKvm::SoftKvmConfig LoadSoftKvmConfig();
    bool SaveSoftKvmConfig(SoftKvm::SoftKvmConfig const& config);
    PeerProtocol::CrossMouseSpeed LoadCrossMouseSpeed(std::string const& localId, std::string const& peerId);
    bool SaveCrossMouseSpeed(std::string const& localId, std::string const& peerId, PeerProtocol::CrossMouseSpeed const& speed);

    // 首次启动系统授权提示标记（注册表 FirstRunSystemAuthPrompted REG_DWORD，默认 false）
    bool FirstRunSystemAuthPrompted();
    bool SetFirstRunSystemAuthPrompted(bool prompted);

    // 允许输入裸 IP，自动补 :5555；非法输入返回 nullopt
    std::optional<std::wstring> Normalize(std::wstring const& raw);

    // =========================================================================
    // P1 扩展配置持久化（纯内联注册表读写，与 Config.cpp 共享 HKCU\Software\Wuhan\MiDisplay）
    // =========================================================================

    struct TrustedPeerSlot
    {
        std::string hostId;
        std::string hostName;
        std::string os;
        std::string lastIp;

        bool operator==(TrustedPeerSlot const&) const = default;
    };

    namespace DetailP1
    {
        inline constexpr wchar_t kP1RegPath[] = L"Software\\Wuhan\\MiDisplay";
        inline constexpr wchar_t kAudioRoutingModeVal[] = L"AudioVolumeRoutingMode";
        inline constexpr wchar_t kLocalSeamWarpVal[] = L"LocalSeamWarpEnabled";
        inline constexpr wchar_t kManualDiagMapVal[] = L"ManualDiagonalInchesMap";
        inline constexpr wchar_t kForceAlphaSetVal[] = L"ForceAlphaOverlayKeys";
        inline constexpr wchar_t kTrustedPeerSlotsVal[] = L"TrustedPeerSlots";
        inline constexpr wchar_t kAudioExpandedColumnVal[] = L"AudioExpandedColumn";
        inline constexpr wchar_t kAudioRouterViewModeVal[] = L"AudioRouterViewMode";
        inline constexpr wchar_t kAudioRouterExpandedVal[] = L"AudioRouterExpanded";
        inline constexpr wchar_t kAudioMicExpandedVal[] = L"AudioMicExpanded";
        inline constexpr wchar_t kAudioFocusedOutputIdVal[] = L"AudioFocusedOutputId";
        inline constexpr wchar_t kShowAudioMixerInPanelVal[] = L"ShowAudioMixerInPanel";
        inline constexpr wchar_t kAutoSpeakerAecVal[] = L"AutoSpeakerAec";
        inline constexpr wchar_t kAudioMuteRecoveryVal[] = L"AudioMuteRecovery";
        inline constexpr wchar_t kAudioSessionMuteRecoveryVal[] = L"AudioSessionMuteRecovery";
        inline constexpr wchar_t kAudioDefaultRenderRecoveryUidVal[] = L"AudioDefaultRenderRecoveryUid";
        inline constexpr wchar_t kAudioEndpointAcousticOffsetsVal[] = L"AudioEndpointAcousticOffsets";

#ifndef _WIN32
        inline std::mutex& MockAudioStoreMutex() noexcept
        {
            static std::mutex mtx;
            return mtx;
        }

        inline std::unordered_map<std::wstring, std::wstring>& MockAudioWideStore()
        {
            static std::unordered_map<std::wstring, std::wstring> store;
            return store;
        }

        inline std::optional<std::wstring> ReadMockWide(wchar_t const* valueName)
        {
            if (valueName == nullptr) return std::nullopt;
            std::lock_guard<std::mutex> lock(MockAudioStoreMutex());
            auto const& store = MockAudioWideStore();
            auto it = store.find(valueName);
            if (it == store.end() || it->second.empty())
            {
                return std::nullopt;
            }
            return it->second;
        }

        inline bool WriteMockWide(wchar_t const* valueName, std::wstring const& text)
        {
            if (valueName == nullptr) return false;
            std::lock_guard<std::mutex> lock(MockAudioStoreMutex());
            auto& store = MockAudioWideStore();
            if (text.empty())
            {
                store.erase(valueName);
            }
            else
            {
                store[valueName] = text;
            }
            return true;
        }
#endif

        inline bool HasConfigDirEnvOverride() noexcept
        {
#ifdef _WIN32
            return ::GetEnvironmentVariableW(L"MIDISPLAY_CONFIG_DIR", nullptr, 0) > 0;
#else
            return false;
#endif
        }

        inline std::optional<uint32_t> ReadDword(wchar_t const* valueName) noexcept
        {
#ifdef _WIN32
            if (HasConfigDirEnvOverride()) return std::nullopt;
            DWORD val = 0;
            DWORD sz = sizeof(val);
            if (::RegGetValueW(HKEY_CURRENT_USER, kP1RegPath, valueName, RRF_RT_REG_DWORD, nullptr, &val, &sz) == ERROR_SUCCESS)
            {
                return static_cast<uint32_t>(val);
            }
#else
            (void)valueName;
#endif
            return std::nullopt;
        }

        inline bool WriteDword(wchar_t const* valueName, uint32_t val) noexcept
        {
#ifdef _WIN32
            if (HasConfigDirEnvOverride()) return true;
            HKEY key = nullptr;
            if (::RegCreateKeyExW(HKEY_CURRENT_USER, kP1RegPath, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS)
            {
                return false;
            }
            DWORD dw = static_cast<DWORD>(val);
            LSTATUS st = ::RegSetValueExW(key, valueName, 0, REG_DWORD, reinterpret_cast<BYTE const*>(&dw), sizeof(dw));
            ::RegCloseKey(key);
            return st == ERROR_SUCCESS;
#else
            (void)valueName;
            (void)val;
            return false;
#endif
        }

        inline std::optional<std::wstring> ReadWide(wchar_t const* valueName)
        {
#ifdef _WIN32
            if (HasConfigDirEnvOverride()) return std::nullopt;
            DWORD sz = 0;
            DWORD type = 0;
            if (::RegGetValueW(HKEY_CURRENT_USER, kP1RegPath, valueName, RRF_RT_REG_SZ, &type, nullptr, &sz) != ERROR_SUCCESS || sz < sizeof(wchar_t))
            {
                return std::nullopt;
            }
            std::wstring buf(sz / sizeof(wchar_t), L'\0');
            if (::RegGetValueW(HKEY_CURRENT_USER, kP1RegPath, valueName, RRF_RT_REG_SZ, &type, buf.data(), &sz) != ERROR_SUCCESS)
            {
                return std::nullopt;
            }
            buf.resize(sz / sizeof(wchar_t));
            while (!buf.empty() && buf.back() == L'\0') buf.pop_back();
            return buf.empty() ? std::nullopt : std::optional<std::wstring>(std::move(buf));
#else
            (void)valueName;
            return std::nullopt;
#endif
        }

        inline bool WriteWide(wchar_t const* valueName, std::wstring const& text)
        {
#ifdef _WIN32
            if (HasConfigDirEnvOverride()) return true;
            HKEY key = nullptr;
            if (::RegCreateKeyExW(HKEY_CURRENT_USER, kP1RegPath, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS)
            {
                return false;
            }
            LSTATUS st = ERROR_SUCCESS;
            if (!text.empty())
            {
                st = ::RegSetValueExW(
                    key, valueName, 0, REG_SZ,
                    reinterpret_cast<BYTE const*>(text.c_str()),
                    static_cast<DWORD>((text.size() + 1) * sizeof(wchar_t)));
            }
            else
            {
                st = ::RegDeleteValueW(key, valueName);
                if (st == ERROR_FILE_NOT_FOUND) st = ERROR_SUCCESS;
            }
            ::RegCloseKey(key);
            return st == ERROR_SUCCESS;
#else
            (void)valueName;
            (void)text;
            return false;
#endif
        }

        inline std::string WideToUtf8Inline(std::wstring const& w)
        {
#ifdef _WIN32
            if (w.empty()) return {};
            int len = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
            if (len <= 0) return {};
            std::string out(static_cast<size_t>(len), '\0');
            ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), len, nullptr, nullptr);
            return out;
#else
            std::string out;
            for (wchar_t ch : w) out.push_back(static_cast<char>(ch & 0x7F));
            return out;
#endif
        }

        inline std::wstring Utf8ToWideInline(std::string const& s)
        {
#ifdef _WIN32
            if (s.empty()) return {};
            int len = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
            if (len <= 0) return {};
            std::wstring out(static_cast<size_t>(len), L'\0');
            ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
            return out;
#else
            std::wstring out;
            for (unsigned char ch : s) out.push_back(static_cast<wchar_t>(ch));
            return out;
#endif
        }

        inline std::wstring SanitizeField(std::wstring s)
        {
            for (auto& ch : s)
            {
                if (ch == L'\r' || ch == L'\n' || ch == L'\t') ch = L' ';
            }
            return s;
        }
    } // namespace DetailP1

    // 智能音频路由模式（默认 FollowActiveOutputDevice）
    inline AudioVolumeRoutingMode GetAudioVolumeRoutingMode() noexcept
    {
        auto raw = DetailP1::ReadDword(DetailP1::kAudioRoutingModeVal);
        if (raw.has_value() && *raw == static_cast<uint32_t>(AudioVolumeRoutingMode::AlwaysControlCursorMonitor))
        {
            return AudioVolumeRoutingMode::AlwaysControlCursorMonitor;
        }
        return AudioVolumeRoutingMode::FollowActiveOutputDevice;
    }

    inline bool SetAudioVolumeRoutingMode(AudioVolumeRoutingMode mode) noexcept
    {
        return DetailP1::WriteDword(DetailP1::kAudioRoutingModeVal, static_cast<uint32_t>(mode));
    }

    // 单机异构 PPI 接缝重映射开关（默认 false）
    inline bool LocalSeamWarpEnabled() noexcept
    {
        return DetailP1::ReadDword(DetailP1::kLocalSeamWarpVal).value_or(0u) != 0u;
    }

    inline bool SetLocalSeamWarpEnabled(bool enabled) noexcept
    {
        return DetailP1::WriteDword(DetailP1::kLocalSeamWarpVal, enabled ? 1u : 0u);
    }

    // 每屏手动对角线英寸校准表（displayKey -> inches，0 表示使用 EDID 自动值）
    inline std::unordered_map<std::wstring, double> LoadManualDiagonalInchesMap()
    {
        std::unordered_map<std::wstring, double> out;
        auto raw = DetailP1::ReadWide(DetailP1::kManualDiagMapVal);
        if (!raw) return out;
        size_t pos = 0;
        while (pos < raw->size())
        {
            size_t nl = raw->find(L'\n', pos);
            std::wstring line = (nl == std::wstring::npos) ? raw->substr(pos) : raw->substr(pos, nl - pos);
            pos = (nl == std::wstring::npos) ? raw->size() : nl + 1;
            size_t tab = line.find(L'\t');
            if (tab == std::wstring::npos || tab == 0) continue;
            std::wstring key = line.substr(0, tab);
            if (PeerProtocol::IsInvalidDisplayKey(DetailP1::WideToUtf8Inline(key))) continue;
            std::wstring valStr = line.substr(tab + 1);
            try
            {
                double inches = std::stod(valStr);
                if (std::isfinite(inches) && inches >= 5.0 && inches <= 200.0)
                {
                    out[std::move(key)] = inches;
                }
            }
            catch (...)
            {
            }
        }
        return out;
    }

    inline double GetManualDiagonalInches(std::wstring const& displayKey)
    {
        if (displayKey.empty()) return 0.0;
        auto map = LoadManualDiagonalInchesMap();
        auto it = map.find(displayKey);
        return it != map.end() ? it->second : 0.0;
    }

    inline bool SetManualDiagonalInches(std::wstring const& displayKey, double inches)
    {
        if (PeerProtocol::IsInvalidDisplayKey(DetailP1::WideToUtf8Inline(displayKey))) return false;
        auto map = LoadManualDiagonalInchesMap();
        if (std::isfinite(inches) && inches >= 5.0 && inches <= 200.0)
        {
            map[DetailP1::SanitizeField(displayKey)] = inches;
        }
        else
        {
            map.erase(displayKey);
        }
        std::wostringstream oss;
        bool first = true;
        for (auto const& [k, v] : map)
        {
            if (!first) oss << L'\n';
            first = false;
            oss << DetailP1::SanitizeField(k) << L'\t' << v;
        }
        return DetailP1::WriteWide(DetailP1::kManualDiagMapVal, oss.str());
    }

    inline bool RawPeerLinkConfigHasInvalidDisplayKeys()
    {
        auto raw = DetailP1::ReadWide(L"PeerLinkJson");
        if (!raw.has_value()) return false;
        return PeerProtocol::HasInvalidDisplayKeysInPeerLinkConfigJson(DetailP1::WideToUtf8Inline(*raw));
    }

    // 每屏强制启用 Tier 4 Alpha 遮罩调光集合
    inline std::unordered_set<std::wstring> LoadForceAlphaOverlaySet()
    {
        std::unordered_set<std::wstring> out;
        auto raw = DetailP1::ReadWide(DetailP1::kForceAlphaSetVal);
        if (!raw) return out;
        size_t pos = 0;
        while (pos < raw->size())
        {
            size_t nl = raw->find(L'\n', pos);
            std::wstring line = (nl == std::wstring::npos) ? raw->substr(pos) : raw->substr(pos, nl - pos);
            pos = (nl == std::wstring::npos) ? raw->size() : nl + 1;
            if (!line.empty()) out.insert(std::move(line));
        }
        return out;
    }

    inline bool GetForceAlphaOverlay(std::wstring const& displayKey)
    {
        if (displayKey.empty()) return false;
        auto set = LoadForceAlphaOverlaySet();
        return set.contains(displayKey);
    }

    inline bool SetForceAlphaOverlay(std::wstring const& displayKey, bool enabled)
    {
        if (displayKey.empty()) return false;
        auto set = LoadForceAlphaOverlaySet();
        std::wstring cleanKey = DetailP1::SanitizeField(displayKey);
        if (enabled) set.insert(cleanKey);
        else set.erase(cleanKey);
        std::wstring joined;
        for (auto const& k : set)
        {
            if (!joined.empty()) joined.push_back(L'\n');
            joined += k;
        }
        return DetailP1::WriteWide(DetailP1::kForceAlphaSetVal, joined);
    }

    // 多信任设备快速切换槽持久化（最多 6 台历史互信主机）
    inline std::vector<TrustedPeerSlot> LoadTrustedPeerSlots()
    {
        std::vector<TrustedPeerSlot> out;
        auto raw = DetailP1::ReadWide(DetailP1::kTrustedPeerSlotsVal);
        if (!raw) return out;
        size_t pos = 0;
        while (pos < raw->size())
        {
            size_t nl = raw->find(L'\n', pos);
            std::wstring line = (nl == std::wstring::npos) ? raw->substr(pos) : raw->substr(pos, nl - pos);
            pos = (nl == std::wstring::npos) ? raw->size() : nl + 1;
            if (line.empty()) continue;

            std::vector<std::wstring> cols;
            size_t cPos = 0;
            while (cPos <= line.size())
            {
                size_t tab = line.find(L'\t', cPos);
                if (tab == std::wstring::npos)
                {
                    cols.push_back(line.substr(cPos));
                    break;
                }
                cols.push_back(line.substr(cPos, tab - cPos));
                cPos = tab + 1;
            }
            if (cols.size() >= 3 && !cols[0].empty())
            {
                TrustedPeerSlot slot{};
                slot.hostId = DetailP1::WideToUtf8Inline(cols[0]);
                slot.hostName = DetailP1::WideToUtf8Inline(cols[1]);
                slot.os = DetailP1::WideToUtf8Inline(cols[2]);
                if (cols.size() >= 4) slot.lastIp = DetailP1::WideToUtf8Inline(cols[3]);
                out.push_back(std::move(slot));
            }
        }
        return out;
    }

    inline bool SaveTrustedPeerSlots(std::vector<TrustedPeerSlot> const& slots)
    {
        std::wstring joined;
        size_t const limit = std::min<size_t>(slots.size(), 6u);
        for (size_t i = 0; i < limit; ++i)
        {
            if (slots[i].hostId.empty()) continue;
            if (!joined.empty()) joined.push_back(L'\n');
            joined += DetailP1::SanitizeField(DetailP1::Utf8ToWideInline(slots[i].hostId));
            joined.push_back(L'\t');
            joined += DetailP1::SanitizeField(DetailP1::Utf8ToWideInline(slots[i].hostName));
            joined.push_back(L'\t');
            joined += DetailP1::SanitizeField(DetailP1::Utf8ToWideInline(slots[i].os));
            joined.push_back(L'\t');
            joined += DetailP1::SanitizeField(DetailP1::Utf8ToWideInline(slots[i].lastIp));
        }
        return DetailP1::WriteWide(DetailP1::kTrustedPeerSlotsVal, joined);
    }

    inline bool UpsertTrustedPeerSlot(TrustedPeerSlot const& slot)
    {
        if (slot.hostId.empty()) return false;
        auto slots = LoadTrustedPeerSlots();
        bool updated = false;
        for (auto& existing : slots)
        {
            if (existing.hostId == slot.hostId)
            {
                if (!slot.hostName.empty()) existing.hostName = slot.hostName;
                if (!slot.os.empty()) existing.os = slot.os;
                if (!slot.lastIp.empty()) existing.lastIp = slot.lastIp;
                updated = true;
                break;
            }
        }
        if (!updated)
        {
            slots.insert(slots.begin(), slot);
            if (slots.size() > 6u) slots.resize(6u);
        }
        return SaveTrustedPeerSlots(slots);
    }

    inline bool RemoveTrustedPeerSlot(std::string const& hostId)
    {
        if (hostId.empty()) return false;
        auto slots = LoadTrustedPeerSlots();
        auto prevSize = slots.size();
        slots.erase(
            std::remove_if(slots.begin(), slots.end(), [&](TrustedPeerSlot const& s) {
                return s.hostId == hostId;
            }),
            slots.end());
        if (slots.size() == prevSize) return true;
        return SaveTrustedPeerSlots(slots);
    }

    // =========================================================================
    // Phase 5 跨设备音频混合器持久化（跨平台可单测，共享 HKCU\Software\Wuhan\MiDisplay）
    // =========================================================================

    struct AudioMuteRecoveryRecord
    {
        std::wstring endpointId;
        bool originalMuted{ false };

        bool operator==(AudioMuteRecoveryRecord const&) const = default;
    };

    inline std::wstring EncodeAudioMuteRecovery(std::wstring const& endpointId, bool originalMuted)
    {
        std::wstring cleanId = DetailP1::SanitizeField(endpointId);
        // 去除首尾空白，避免空端点写入脏恢复记录
        while (!cleanId.empty() && cleanId.front() == L' ') cleanId.erase(cleanId.begin());
        while (!cleanId.empty() && cleanId.back() == L' ') cleanId.pop_back();
        if (cleanId.empty())
        {
            return {};
        }
        cleanId.push_back(L'\t');
        cleanId.push_back(originalMuted ? L'1' : L'0');
        return cleanId;
    }

    inline std::optional<AudioMuteRecoveryRecord> ParseAudioMuteRecovery(std::wstring_view raw)
    {
        size_t const tab = raw.find(L'\t');
        if (tab == std::wstring_view::npos || tab == 0u || tab + 1u >= raw.size())
        {
            return std::nullopt;
        }
        // 拒绝多余分隔符
        if (raw.find(L'\t', tab + 1u) != std::wstring_view::npos)
        {
            return std::nullopt;
        }

        std::wstring_view const idPart = raw.substr(0u, tab);
        std::wstring_view const flagPart = raw.substr(tab + 1u);
        if (flagPart != L"0" && flagPart != L"1")
        {
            return std::nullopt;
        }

        bool hasNonSpace = false;
        for (wchar_t ch : idPart)
        {
            if (ch == L'\r' || ch == L'\n')
            {
                return std::nullopt;
            }
            if (ch != L' ')
            {
                hasNonSpace = true;
            }
        }
        if (!hasNonSpace)
        {
            return std::nullopt;
        }

        AudioMuteRecoveryRecord rec{};
        rec.endpointId.assign(idPart);
        rec.originalMuted = (flagPart == L"1");
        return rec;
    }

    struct AudioSessionMuteRecoveryEntry
    {
        std::wstring endpointId;
        std::wstring sessionId;

        bool operator==(AudioSessionMuteRecoveryEntry const&) const = default;
    };

    inline constexpr size_t kMaxAudioSessionMuteRecoveryEntries = 64u;

    inline std::wstring EncodeAudioSessionMuteRecovery(
        std::vector<AudioSessionMuteRecoveryEntry> const& entries)
    {
        auto cleanField = [](std::wstring raw) -> std::wstring {
            std::wstring s = DetailP1::SanitizeField(std::move(raw));
            while (!s.empty() && s.front() == L' ') s.erase(s.begin());
            while (!s.empty() && s.back() == L' ') s.pop_back();
            return s;
        };

        std::vector<AudioSessionMuteRecoveryEntry> deduped;
        deduped.reserve(std::min<size_t>(entries.size(), kMaxAudioSessionMuteRecoveryEntries));
        for (auto const& e : entries)
        {
            if (deduped.size() >= kMaxAudioSessionMuteRecoveryEntries)
            {
                break;
            }
            std::wstring cleanEp = cleanField(e.endpointId);
            std::wstring cleanSess = cleanField(e.sessionId);
            if (cleanEp.empty() || cleanSess.empty())
            {
                continue;
            }
            AudioSessionMuteRecoveryEntry normalized{ std::move(cleanEp), std::move(cleanSess) };
            if (std::find(deduped.begin(), deduped.end(), normalized) == deduped.end())
            {
                deduped.push_back(std::move(normalized));
            }
        }

        std::wstring out;
        for (size_t i = 0; i < deduped.size(); ++i)
        {
            if (i > 0u) out.push_back(L'\n');
            out += deduped[i].endpointId;
            out.push_back(L'\t');
            out += deduped[i].sessionId;
        }
        return out;
    }

    inline std::vector<AudioSessionMuteRecoveryEntry> ParseAudioSessionMuteRecovery(std::wstring_view raw)
    {
        std::vector<AudioSessionMuteRecoveryEntry> out;
        size_t pos = 0u;
        while (pos < raw.size() && out.size() < kMaxAudioSessionMuteRecoveryEntries)
        {
            size_t const nl = raw.find(L'\n', pos);
            std::wstring_view line = (nl == std::wstring_view::npos)
                ? raw.substr(pos)
                : raw.substr(pos, nl - pos);
            pos = (nl == std::wstring_view::npos) ? raw.size() : (nl + 1u);
            if (line.empty())
            {
                continue;
            }

            size_t const tab = line.find(L'\t');
            if (tab == std::wstring_view::npos || tab == 0u || tab + 1u >= line.size())
            {
                continue;
            }
            if (line.find(L'\t', tab + 1u) != std::wstring_view::npos)
            {
                continue;
            }

            std::wstring_view const epPart = line.substr(0u, tab);
            std::wstring_view const sessPart = line.substr(tab + 1u);

            auto validatePart = [](std::wstring_view part) noexcept -> bool {
                bool hasNonSpace = false;
                for (wchar_t ch : part)
                {
                    if (ch == L'\r' || ch == L'\n')
                    {
                        return false;
                    }
                    if (ch != L' ')
                    {
                        hasNonSpace = true;
                    }
                }
                return hasNonSpace;
            };

            if (!validatePart(epPart) || !validatePart(sessPart))
            {
                continue;
            }

            AudioSessionMuteRecoveryEntry entry{};
            entry.endpointId.assign(epPart);
            entry.sessionId.assign(sessPart);
            if (std::find(out.begin(), out.end(), entry) == out.end())
            {
                out.push_back(std::move(entry));
            }
        }
        return out;
    }

    // 音频混合器三栏展开列（-1=none, 0=mic, 1=hosts, 2=outputs，默认 0）
    inline int GetAudioExpandedColumn() noexcept
    {
        auto raw = DetailP1::ReadDword(DetailP1::kAudioExpandedColumnVal);
        if (!raw.has_value())
        {
            return 0;
        }
        int const col = static_cast<int>(static_cast<int32_t>(*raw));
        if (col < -1 || col > 2)
        {
            return 0;
        }
        return col;
    }

    inline bool SetAudioExpandedColumn(int column) noexcept
    {
        int const clamped = std::clamp(column, -1, 2);
        return DetailP1::WriteDword(
            DetailP1::kAudioExpandedColumnVal,
            static_cast<uint32_t>(static_cast<int32_t>(clamped)));
    }

    // 跨机音频路由视图模式合法值规范化（0=Tape, 1=Matrix, 2=Dial，非法值回退 0=Tape）
    inline constexpr int ClampAudioRouterViewMode(int rawMode) noexcept
    {
        return (rawMode >= 0 && rawMode <= 2) ? rawMode : 0;
    }

    inline std::string SanitizeAudioFocusedOutputId(std::string_view rawId)
    {
        size_t start = 0u;
        size_t end = rawId.size();
        while (start < end
            && (rawId[start] == ' ' || rawId[start] == '\t' || rawId[start] == '\r' || rawId[start] == '\n'))
        {
            ++start;
        }
        while (end > start
            && (rawId[end - 1u] == ' ' || rawId[end - 1u] == '\t' || rawId[end - 1u] == '\r' || rawId[end - 1u] == '\n'))
        {
            --end;
        }
        std::string out;
        out.reserve(end - start);
        for (size_t i = start; i < end; ++i)
        {
            char const ch = rawId[i];
            if (ch == '\r' || ch == '\n' || ch == '\t' || ch == '\0')
            {
                continue;
            }
            out.push_back(ch);
            if (out.size() >= 127u)
            {
                break;
            }
        }
        return out;
    }

    // 音频路由托盘视图模式（0=Tape, 1=Matrix, 2=Dial，默认 0=Tape）
    inline int GetAudioRouterViewMode() noexcept
    {
        auto raw = DetailP1::ReadDword(DetailP1::kAudioRouterViewModeVal);
        if (!raw.has_value())
        {
            return 0;
        }
        return ClampAudioRouterViewMode(static_cast<int>(static_cast<int32_t>(*raw)));
    }

    inline bool SetAudioRouterViewMode(int mode) noexcept
    {
        int const normalized = ClampAudioRouterViewMode(mode);
        return DetailP1::WriteDword(
            DetailP1::kAudioRouterViewModeVal,
            static_cast<uint32_t>(normalized));
    }

    // 托盘音频路由折叠/展开态（默认 false = 折叠，仅展示经典主音量条与麦/喇叭设备点阵）
    inline bool GetAudioRouterExpanded() noexcept
    {
        return DetailP1::ReadDword(DetailP1::kAudioRouterExpandedVal).value_or(0u) != 0u;
    }

    inline bool SetAudioRouterExpanded(bool expanded) noexcept
    {
        return DetailP1::WriteDword(DetailP1::kAudioRouterExpandedVal, expanded ? 1u : 0u);
    }

    // 托盘音频路由底部麦克风模块展开态（默认 true）
    inline bool GetAudioMicExpanded() noexcept
    {
        return DetailP1::ReadDword(DetailP1::kAudioMicExpandedVal).value_or(1u) != 0u;
    }

    inline bool SetAudioMicExpanded(bool expanded) noexcept
    {
        return DetailP1::WriteDword(DetailP1::kAudioMicExpandedVal, expanded ? 1u : 0u);
    }

    // 音频路由当前聚焦的输出设备 globalId（默认 ""）
    inline std::string GetAudioFocusedOutputId()
    {
        auto raw = DetailP1::ReadWide(DetailP1::kAudioFocusedOutputIdVal);
        if (!raw.has_value())
        {
            return {};
        }
        return SanitizeAudioFocusedOutputId(DetailP1::WideToUtf8Inline(*raw));
    }

    inline bool SetAudioFocusedOutputId(std::string const& outputGlobalId)
    {
        std::string const clean = SanitizeAudioFocusedOutputId(outputGlobalId);
        return DetailP1::WriteWide(DetailP1::kAudioFocusedOutputIdVal, DetailP1::Utf8ToWideInline(clean));
    }

    // 面板是否显示三栏音频混合器卡片（默认 true）
    inline bool ShowAudioMixerInPanel() noexcept
    {
        return DetailP1::ReadDword(DetailP1::kShowAudioMixerInPanelVal).value_or(1u) != 0u;
    }

    inline bool SetShowAudioMixerInPanel(bool show) noexcept
    {
        return DetailP1::WriteDword(DetailP1::kShowAudioMixerInPanelVal, show ? 1u : 0u);
    }

    // 外放时自动消除麦克风回声（WebRTC AEC3，默认 true）
    inline bool AutoSpeakerAecEnabled() noexcept
    {
        return DetailP1::ReadDword(DetailP1::kAutoSpeakerAecVal).value_or(1u) != 0u;
    }

    inline bool SetAutoSpeakerAecEnabled(bool enabled) noexcept
    {
        return DetailP1::WriteDword(DetailP1::kAutoSpeakerAecVal, enabled ? 1u : 0u);
    }

    // 第一级本机闭嘴崩溃恢复记录（"<endpointId>\t<0|1>"）
    inline std::optional<AudioMuteRecoveryRecord> GetAudioMuteRecovery()
    {
        auto raw = DetailP1::ReadWide(DetailP1::kAudioMuteRecoveryVal);
        if (!raw.has_value())
        {
            return std::nullopt;
        }
        return ParseAudioMuteRecovery(*raw);
    }

    inline bool SetAudioMuteRecovery(std::wstring const& endpointId, bool originalMuted)
    {
        std::wstring encoded = EncodeAudioMuteRecovery(endpointId, originalMuted);
        if (encoded.empty())
        {
            return false;
        }
        return DetailP1::WriteWide(DetailP1::kAudioMuteRecoveryVal, encoded);
    }

    inline bool ClearAudioMuteRecovery()
    {
        return DetailP1::WriteWide(DetailP1::kAudioMuteRecoveryVal, L"");
    }

    // 默认输出端非本进程音频会话临时静音崩溃恢复表（换行分隔 "<endpointId>\t<sessionId>"，最多 64 条）
    inline std::vector<AudioSessionMuteRecoveryEntry> GetAudioSessionMuteRecovery()
    {
        auto raw = DetailP1::ReadWide(DetailP1::kAudioSessionMuteRecoveryVal);
        if (!raw.has_value())
        {
            return {};
        }
        return ParseAudioSessionMuteRecovery(*raw);
    }

    inline bool SetAudioSessionMuteRecovery(std::vector<AudioSessionMuteRecoveryEntry> const& entries)
    {
        std::wstring const encoded = EncodeAudioSessionMuteRecovery(entries);
        return DetailP1::WriteWide(DetailP1::kAudioSessionMuteRecoveryVal, encoded);
    }

    inline bool ClearAudioSessionMuteRecovery()
    {
        return DetailP1::WriteWide(DetailP1::kAudioSessionMuteRecoveryVal, L"");
    }

    // Level-3 虚拟汇流默认播放设备接管崩溃恢复 WAL（保存原用户物理默认渲染端点 UID）
    inline std::wstring EncodeAudioDefaultRenderRecoveryUid(std::wstring const& endpointId)
    {
        std::wstring clean = DetailP1::SanitizeField(endpointId);
        while (!clean.empty() && clean.front() == L' ') clean.erase(clean.begin());
        while (!clean.empty() && clean.back() == L' ') clean.pop_back();
        return clean;
    }

    inline std::optional<std::wstring> ParseAudioDefaultRenderRecoveryUid(std::wstring_view raw)
    {
        size_t start = 0u;
        size_t end = raw.size();
        while (start < end && (raw[start] == L' ' || raw[start] == L'\t' || raw[start] == L'\r' || raw[start] == L'\n'))
        {
            ++start;
        }
        while (end > start && (raw[end - 1u] == L' ' || raw[end - 1u] == L'\t' || raw[end - 1u] == L'\r' || raw[end - 1u] == L'\n'))
        {
            --end;
        }
        if (start >= end)
        {
            return std::nullopt;
        }
        for (size_t i = start; i < end; ++i)
        {
            if (raw[i] == L'\r' || raw[i] == L'\n' || raw[i] == L'\t')
            {
                return std::nullopt;
            }
        }
        return std::wstring(raw.substr(start, end - start));
    }

    inline std::optional<std::wstring> GetAudioDefaultRenderRecoveryUid()
    {
#ifdef _WIN32
        auto raw = DetailP1::ReadWide(DetailP1::kAudioDefaultRenderRecoveryUidVal);
#else
        auto raw = DetailP1::ReadMockWide(DetailP1::kAudioDefaultRenderRecoveryUidVal);
#endif
        if (!raw.has_value())
        {
            return std::nullopt;
        }
        return ParseAudioDefaultRenderRecoveryUid(*raw);
    }

    inline bool SetAudioDefaultRenderRecoveryUid(std::wstring const& endpointId)
    {
        std::wstring const encoded = EncodeAudioDefaultRenderRecoveryUid(endpointId);
        if (encoded.empty())
        {
            return false;
        }
#ifdef _WIN32
        return DetailP1::WriteWide(DetailP1::kAudioDefaultRenderRecoveryUidVal, encoded);
#else
        return DetailP1::WriteMockWide(DetailP1::kAudioDefaultRenderRecoveryUidVal, encoded);
#endif
    }

    inline bool ClearAudioDefaultRenderRecoveryUid()
    {
#ifdef _WIN32
        return DetailP1::WriteWide(DetailP1::kAudioDefaultRenderRecoveryUidVal, L"");
#else
        return DetailP1::WriteMockWide(DetailP1::kAudioDefaultRenderRecoveryUidVal, L"");
#endif
    }

    inline std::optional<std::string> GetAudioDefaultRenderRecoveryUidUtf8()
    {
        auto raw = GetAudioDefaultRenderRecoveryUid();
        if (!raw.has_value())
        {
            return std::nullopt;
        }
        std::string utf8 = DetailP1::WideToUtf8Inline(*raw);
        return utf8.empty() ? std::nullopt : std::optional<std::string>(std::move(utf8));
    }

    inline bool SetAudioDefaultRenderRecoveryUidUtf8(std::string const& endpointId)
    {
        return SetAudioDefaultRenderRecoveryUid(DetailP1::Utf8ToWideInline(endpointId));
    }

    // 每输出端声学校准偏移持久化表（AudioEndpointAcousticOffsets，换行分隔 "<endpointId>\t<offsetMs>"，范围 [-250, 250] ms）
    inline constexpr size_t kMaxAudioEndpointAcousticOffsetEntries = 64u;
    inline constexpr double kMaxAudioEndpointAcousticOffsetMs = 250.0;

    inline std::wstring EncodeAudioEndpointAcousticOffsets(
        std::unordered_map<std::string, double> const& offsets)
    {
        std::vector<std::pair<std::wstring, double>> items;
        items.reserve(std::min<size_t>(offsets.size(), kMaxAudioEndpointAcousticOffsetEntries));
        for (auto const& [rawKey, rawMs] : offsets)
        {
            if (!std::isfinite(rawMs))
            {
                continue;
            }
            std::wstring key = DetailP1::SanitizeField(DetailP1::Utf8ToWideInline(rawKey));
            while (!key.empty() && key.front() == L' ') key.erase(key.begin());
            while (!key.empty() && key.back() == L' ') key.pop_back();
            if (key.empty())
            {
                continue;
            }
            double const clamped = std::clamp(rawMs, -kMaxAudioEndpointAcousticOffsetMs, kMaxAudioEndpointAcousticOffsetMs);
            items.emplace_back(std::move(key), clamped);
        }
        std::sort(items.begin(), items.end(), [](auto const& a, auto const& b) {
            return a.first < b.first;
        });
        if (items.size() > kMaxAudioEndpointAcousticOffsetEntries)
        {
            items.resize(kMaxAudioEndpointAcousticOffsetEntries);
        }
        std::wostringstream oss;
        for (size_t i = 0u; i < items.size(); ++i)
        {
            if (i > 0u) oss << L'\n';
            oss << items[i].first << L'\t' << items[i].second;
        }
        return oss.str();
    }

    inline std::unordered_map<std::string, double> ParseAudioEndpointAcousticOffsets(std::wstring_view raw)
    {
        std::unordered_map<std::string, double> out;
        size_t pos = 0u;
        while (pos < raw.size() && out.size() < kMaxAudioEndpointAcousticOffsetEntries)
        {
            size_t const nl = raw.find(L'\n', pos);
            std::wstring_view line = (nl == std::wstring_view::npos)
                ? raw.substr(pos)
                : raw.substr(pos, nl - pos);
            pos = (nl == std::wstring_view::npos) ? raw.size() : (nl + 1u);
            if (line.empty()) continue;

            size_t const tab = line.find(L'\t');
            if (tab == std::wstring_view::npos || tab == 0u || tab + 1u >= line.size()) continue;
            if (line.find(L'\t', tab + 1u) != std::wstring_view::npos) continue;

            std::wstring keyW(line.substr(0u, tab));
            while (!keyW.empty() && keyW.front() == L' ') keyW.erase(keyW.begin());
            while (!keyW.empty() && keyW.back() == L' ') keyW.pop_back();
            if (keyW.empty()) continue;

            std::wstring valW(line.substr(tab + 1u));
            try
            {
                double const ms = std::stod(valW);
                if (std::isfinite(ms)
                    && ms >= -kMaxAudioEndpointAcousticOffsetMs
                    && ms <= kMaxAudioEndpointAcousticOffsetMs)
                {
                    std::string keyUtf8 = DetailP1::WideToUtf8Inline(keyW);
                    if (!keyUtf8.empty())
                    {
                        out[std::move(keyUtf8)] = ms;
                    }
                }
            }
            catch (...)
            {
            }
        }
        return out;
    }

    inline std::unordered_map<std::string, double> LoadAudioEndpointAcousticOffsets()
    {
#ifdef _WIN32
        auto raw = DetailP1::ReadWide(DetailP1::kAudioEndpointAcousticOffsetsVal);
#else
        auto raw = DetailP1::ReadMockWide(DetailP1::kAudioEndpointAcousticOffsetsVal);
#endif
        if (!raw.has_value())
        {
            return {};
        }
        return ParseAudioEndpointAcousticOffsets(*raw);
    }

    inline bool SaveAudioEndpointAcousticOffsets(
        std::unordered_map<std::string, double> const& offsets)
    {
        std::wstring const encoded = EncodeAudioEndpointAcousticOffsets(offsets);
#ifdef _WIN32
        return DetailP1::WriteWide(DetailP1::kAudioEndpointAcousticOffsetsVal, encoded);
#else
        return DetailP1::WriteMockWide(DetailP1::kAudioEndpointAcousticOffsetsVal, encoded);
#endif
    }

    inline std::optional<double> GetAudioEndpointAcousticOffsetMs(std::string const& endpointId)
    {
        if (endpointId.empty()) return std::nullopt;
        auto const map = LoadAudioEndpointAcousticOffsets();
        auto it = map.find(endpointId);
        return (it != map.end()) ? std::optional<double>(it->second) : std::nullopt;
    }

    inline bool SetAudioEndpointAcousticOffsetMs(std::string const& endpointId, double offsetMs)
    {
        if (endpointId.empty() || !std::isfinite(offsetMs)) return false;
        auto map = LoadAudioEndpointAcousticOffsets();
        map[endpointId] = std::clamp(offsetMs, -kMaxAudioEndpointAcousticOffsetMs, kMaxAudioEndpointAcousticOffsetMs);
        return SaveAudioEndpointAcousticOffsets(map);
    }

    inline bool ClearAudioEndpointAcousticOffset(std::string const& endpointId)
    {
        if (endpointId.empty()) return false;
        auto map = LoadAudioEndpointAcousticOffsets();
        if (map.erase(endpointId) == 0u) return true;
        return SaveAudioEndpointAcousticOffsets(map);
    }

    // 端口主机归属用户覆盖表（HKCU\Software\Wuhan\MiDisplay\PortHostOverridesJson）
    // stableKey -> (portCode -> host: 0 = Win, 1 = Mac)
    std::unordered_map<std::string, std::unordered_map<uint32_t, int>> LoadPortHostOverrides();
    bool SavePortHostOverrides(
        std::unordered_map<std::string, std::unordered_map<uint32_t, int>> const& overrides);

    // 非智能外接屏 / 内置屏自定义显示名称覆盖表（HKCU\Software\Wuhan\MiDisplay\DisplayAliasesJson）
    // stableKey -> UTF-8 显示名称
    std::unordered_map<std::string, std::string> LoadDisplayAliases();
    bool SaveDisplayAliases(std::unordered_map<std::string, std::string> const& aliases);

    // =========================================================================
    // Phase 1 三层配置路径、隔离目录覆写、只读注册表导出与 GpuiPreferences 短期镜像
    // =========================================================================

    struct GpuiPreferencesBits;

    // 进程级配置目录覆写（对应 --config-dir <dir> / MIDISPLAY_CONFIG_DIR）
    void SetConfigDirOverride(std::wstring const& directory);
    std::optional<std::wstring> ConfigDirOverride();
    bool IsIsolatedConfigDir();

    // 三层存储目标路径（默认 %APPDATA%\MiDisplay\config.toml 与 %LOCALAPPDATA%\MiDisplay\{state,secrets}.json）
    std::wstring ConfigTomlPath();
    std::wstring StateJsonPath();
    std::wstring SecretsJsonPath();

    // 严格只读导出 HKCU\Software\Wuhan\MiDisplay 全量 §2.5 旧配置为 UTF-8 JSON（绝不修改/删除注册表）
    std::string ExportLegacyRegistryJson(bool includeSecrets = true);
    bool HasLegacyRegistryData();

    // Phase 1 短期镜像 GpuiPreferences（供现有 MiDisplayUI.exe 无缝读取；隔离模式下自动禁用）
    std::optional<uint32_t> ReadRawGpuiPreferences();
    bool MirrorGpuiPreferences(GpuiPreferencesBits const& bits);

    // Phase 1 Step B: 绑定 / 解绑 Rust `MdControlHost*`（三层 config.toml / state.json / DPAPI secrets.json 单一真相源）
    void AttachControlHost(MdControlHost* host) noexcept;
    MdControlHost* AttachedControlHost() noexcept;
    bool MigrateLegacyRegistryViaControlHost(
        bool checkOnly = false,
        bool force = false,
        std::string* outReportJson = nullptr);
}
