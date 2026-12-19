#pragma once

// Pure C++20 header-only P4a M1/M2 models, deterministic state machines, and validators
// for MiDisplay (Windows & cross-platform test host).
// ZERO <windows.h>, ZERO WinRT/XAML, ZERO wcscpy_s.
// Compiles cleanly under:
//   - Clang: clang++ -std=c++20 -Wall -Wextra -Werror -I windows
//   - MSVC:  /std:c++20 /EHsc /permissive- /utf-8 /W4

#include "UIP3ShellModel.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace UIP4DisplayLayout
{
    // =========================================================================
    // 0. Platform Capability Markers (Windows N/A gates)
    // =========================================================================

    inline constexpr bool kSupportsTopologyRebuild = false;       // D11: macOS-only
    inline constexpr bool kSupportsExternalUrlProvision = false;  // D22: macOS-only

    namespace Detail
    {
        inline bool IsAsciiWhitespace(wchar_t ch) noexcept
        {
            return ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n';
        }

        inline std::wstring_view TrimWide(std::wstring_view input) noexcept
        {
            while (!input.empty() && IsAsciiWhitespace(input.front()))
            {
                input.remove_prefix(1);
            }
            while (!input.empty() && IsAsciiWhitespace(input.back()))
            {
                input.remove_suffix(1);
            }
            return input;
        }

        inline wchar_t ToLowerAscii(wchar_t ch) noexcept
        {
            if (ch >= L'A' && ch <= L'Z') return static_cast<wchar_t>(ch + (L'a' - L'A'));
            return ch;
        }

        inline bool StartsWithCaseInsensitive(std::wstring_view haystack, size_t pos, std::wstring_view needle) noexcept
        {
            if (pos + needle.size() > haystack.size()) return false;
            for (size_t i = 0; i < needle.size(); ++i)
            {
                if (ToLowerAscii(haystack[pos + i]) != ToLowerAscii(needle[i])) return false;
            }
            return true;
        }

        inline bool IsWordBoundaryBefore(std::wstring_view s, size_t pos) noexcept
        {
            if (pos == 0) return true;
            wchar_t const prev = s[pos - 1];
            bool const isAlnum = (prev >= L'0' && prev <= L'9') ||
                                 (prev >= L'a' && prev <= L'z') ||
                                 (prev >= L'A' && prev <= L'Z') ||
                                 prev == L'_';
            return !isAlnum;
        }

        inline std::wstring AsciiToWide(char const* data, size_t maxLen)
        {
            std::wstring out;
            if (!data) return out;
            size_t len = 0;
            while (len < maxLen && data[len] != '\0') ++len;
            out.reserve(len);
            for (size_t i = 0; i < len; ++i)
            {
                out.push_back(static_cast<wchar_t>(static_cast<unsigned char>(data[i])));
            }
            return out;
        }

        inline std::wstring MakeStableIdFromMonitorTab(TrayProtocol::MonitorTabItem const& tab)
        {
            if (tab.backend == TrayProtocol::DisplayBackend::Smart)
            {
                auto end = std::find(std::begin(tab.id), std::end(tab.id), '\0');
                if (end != std::begin(tab.id) && end < std::end(tab.id) - 1)
                {
                    return L"smart:" + AsciiToWide(tab.id, static_cast<size_t>(end - std::begin(tab.id)));
                }
                return {};
            }
            auto key = UITransition::Text(tab.stableKey);
            if (!key.empty() && key.size() < std::size(tab.stableKey) - 1)
            {
                return L"external:" + key;
            }
            return {};
        }

        inline bool IsValidIpv4(std::wstring_view host) noexcept
        {
            if (host.empty()) return false;
            int octets = 0;
            size_t i = 0;
            while (i < host.size())
            {
                if (octets >= 4) return false;
                size_t start = i;
                unsigned value = 0;
                while (i < host.size() && host[i] != L'.')
                {
                    wchar_t const ch = host[i];
                    if (ch < L'0' || ch > L'9') return false;
                    value = value * 10u + static_cast<unsigned>(ch - L'0');
                    if (value > 255u) return false;
                    ++i;
                }
                size_t const len = i - start;
                if (len == 0 || (len > 1 && host[start] == L'0')) return false;
                ++octets;
                if (i < host.size())
                {
                    if (host[i] != L'.') return false;
                    ++i;
                    if (i == host.size()) return false; // trailing dot
                }
            }
            return octets == 4;
        }

        inline bool LooksNumericDotOnly(std::wstring_view host) noexcept
        {
            if (host.empty()) return false;
            bool hasDigit = false;
            for (wchar_t ch : host)
            {
                if (ch >= L'0' && ch <= L'9') hasDigit = true;
                else if (ch != L'.') return false;
            }
            return hasDigit;
        }

        inline bool IsValidHostname(std::wstring_view host) noexcept
        {
            if (host.empty() || host.size() > 253) return false;
            if (LooksNumericDotOnly(host)) return false;
            size_t i = 0;
            while (i < host.size())
            {
                size_t labelLen = 0;
                wchar_t first = 0;
                wchar_t last = 0;
                while (i < host.size() && host[i] != L'.')
                {
                    wchar_t const ch = host[i];
                    bool const validChar = (ch >= L'a' && ch <= L'z') ||
                                           (ch >= L'A' && ch <= L'Z') ||
                                           (ch >= L'0' && ch <= L'9') ||
                                           ch == L'-';
                    if (!validChar) return false;
                    if (labelLen == 0) first = ch;
                    last = ch;
                    ++labelLen;
                    if (labelLen > 63) return false;
                    ++i;
                }
                if (labelLen == 0 || first == L'-' || last == L'-') return false;
                if (i < host.size())
                {
                    ++i;
                    if (i == host.size()) return false; // trailing dot
                }
            }
            return true;
        }

        inline int NormalizeRotationDegrees(int degrees) noexcept
        {
            int r = ((degrees % 360) + 360) % 360;
            if (r >= 45 && r < 135) return 90;
            if (r >= 135 && r < 225) return 180;
            if (r >= 225 && r < 315) return 270;
            return 0;
        }

        inline bool ContainsWideKey(std::vector<std::wstring> const& keys, std::wstring_view target) noexcept
        {
            for (auto const& k : keys)
            {
                if (k == target) return true;
            }
            return false;
        }
    } // namespace Detail

    // =========================================================================
    // 1. M1 Display Projection & Adjustment (D01-D06, D13-D15, D23-D24)
    // =========================================================================

    enum class DisplayIdentityKind : uint8_t
    {
        Smart = 0,
        ExternalDdc,
        SoftwareGamma,
        AlphaOverlay,
        BuiltinWmi,
        PeerOccupied,
        Offline
    };

    struct DisplayIdentityItem
    {
        std::wstring stableKey;
        std::wstring displayName;
        std::wstring subtitle;
        DisplayIdentityKind kind{DisplayIdentityKind::Offline};
        bool isPrimary{false};
        bool isOnline{false};
        bool isSleeping{false};
        bool isReadOnlyInSettings{false}; // Builtin and PeerOccupied rows are read-only on Windows (D02/D14).

        bool operator==(DisplayIdentityItem const&) const = default;
    };

    inline DisplayIdentityKind ClassifyMonitorTab(TrayProtocol::MonitorTabItem const& tab) noexcept
    {
        if (tab.isAutoSoftDisconnected) return DisplayIdentityKind::PeerOccupied;
        if (!tab.online || tab.isManualSoftDisconnected) return DisplayIdentityKind::Offline;
        if (tab.backend == TrayProtocol::DisplayBackend::Smart) return DisplayIdentityKind::Smart;
        if (tab.controlTier == TrayProtocol::DisplayControlTier::Tier4AlphaOverlay || tab.forceAlphaOverlay)
        {
            return DisplayIdentityKind::AlphaOverlay;
        }
        if (tab.controlTier == TrayProtocol::DisplayControlTier::Tier3SoftwareGamma ||
            tab.backend == TrayProtocol::DisplayBackend::SoftwareGamma)
        {
            return DisplayIdentityKind::SoftwareGamma;
        }
        return DisplayIdentityKind::ExternalDdc;
    }

    inline std::wstring_view DisplayIdentitySubtitle(DisplayIdentityKind kind) noexcept
    {
        switch (kind)
        {
        case DisplayIdentityKind::Smart:         return L"\u667A\u80FD\u663E\u793A\u5668";       // 智能显示器
        case DisplayIdentityKind::ExternalDdc:   return L"DDC/CI \u5916\u63A5\u5C4F";             // DDC/CI 外接屏
        case DisplayIdentityKind::SoftwareGamma: return L"\u8F6F\u4EF6 Gamma \u8C03\u5149";       // 软件 Gamma 调光
        case DisplayIdentityKind::AlphaOverlay:  return L"Alpha \u906E\u7F69\u8C03\u5149";        // Alpha 遮罩调光
        case DisplayIdentityKind::BuiltinWmi:    return L"\u5185\u7F6E\u5C4F\uFF08\u53EA\u8BFB\uFF09"; // 内置屏（只读）
        case DisplayIdentityKind::PeerOccupied:  return L"\u5F02\u673A\u5360\u7528";               // 异机占用
        case DisplayIdentityKind::Offline:       return L"\u5DF2\u79BB\u7EBF";                     // 已离线
        }
        return L"\u5DF2\u79BB\u7EBF";
    }

    inline std::vector<DisplayIdentityItem> BuildDisplayIdentityList(TrayProtocol::Snapshot const& snap)
    {
        std::vector<DisplayIdentityItem> items;
        int const count = std::clamp(snap.monitorCount, 0, TrayProtocol::MaxMonitors);
        int const physCount = std::clamp(snap.physicalDisplayCount, 0, TrayProtocol::MaxMonitors);

        for (int i = 0; i < count; ++i)
        {
            auto const& tab = snap.monitors[i];
            std::wstring const stableId = Detail::MakeStableIdFromMonitorTab(tab);
            DisplayIdentityKind const kind = ClassifyMonitorTab(tab);
            bool const isOnline = tab.online && !tab.isAutoSoftDisconnected && !tab.isManualSoftDisconnected;
            bool const isSleeping = (i == snap.selectedMonitor) && snap.isScreenOff;
            bool isPrimary = false;
            std::wstring const tabKey = UITransition::Text(tab.stableKey);
            if (!tabKey.empty())
            {
                for (int p = 0; p < physCount; ++p)
                {
                    if (UITransition::Text(snap.physicalDisplays[p].stableKey) == tabKey)
                    {
                        isPrimary = snap.physicalDisplays[p].isPrimary;
                        break;
                    }
                }
            }
            DisplayIdentityItem item{};
            item.stableKey = stableId;
            item.displayName = UITransition::Text(tab.name);
            item.subtitle = std::wstring(DisplayIdentitySubtitle(kind));
            item.kind = kind;
            item.isPrimary = isPrimary;
            item.isOnline = isOnline;
            item.isSleeping = isSleeping;
            item.isReadOnlyInSettings = (kind == DisplayIdentityKind::PeerOccupied);
            items.push_back(std::move(item));
        }

        if (snap.hasBuiltinDisplay)
        {
            DisplayIdentityItem builtin{};
            builtin.stableKey = L"builtin:";
            builtin.displayName = UITransition::Text(snap.builtinDisplayName);
            builtin.kind = DisplayIdentityKind::BuiltinWmi;
            builtin.subtitle = std::wstring(DisplayIdentitySubtitle(DisplayIdentityKind::BuiltinWmi));
            builtin.isOnline = true;
            builtin.isReadOnlyInSettings = true;
            for (int p = 0; p < physCount; ++p)
            {
                auto const& slot = snap.physicalDisplays[p];
                if (!slot.isBuiltin) continue;
                auto key = UITransition::Text(slot.stableKey);
                if (!key.empty() && key.size() < std::size(slot.stableKey) - 1)
                {
                    builtin.stableKey = L"builtin:" + key;
                }
                builtin.isPrimary = slot.isPrimary;
                builtin.isOnline = !slot.isSoftDisconnected;
                break;
            }
            items.push_back(std::move(builtin));
        }

        return items;
    }

    struct BuiltinBrightnessState
    {
        bool supported{false};
        std::optional<int> value; // 0..100
        bool readOnlyInSettingsList{true}; // D02/D14: Settings row is read-only on Windows.
        bool showInQuickPanel{false};

        static constexpr std::optional<int> ClampValue(int raw) noexcept
        {
            return std::clamp(raw, 0, 100);
        }

        bool operator==(BuiltinBrightnessState const&) const = default;
    };

    struct ExternalBrightnessState
    {
        static constexpr int kMinWriteValue = 1;
        static constexpr int kMaxWriteValue = 100;

        bool supported{false};
        std::optional<int> value; // 1..100 when known & awake; std::nullopt when unknown (e.g. raw 0).
        bool sleeping{false};
        bool online{false};
        bool isSoftwareDimming{false};
        bool isAlphaOverlay{false};

        bool canWrite() const noexcept
        {
            return supported && online && !sleeping && value.has_value();
        }

        std::optional<int> ClampWrite(int raw) const noexcept
        {
            if (!canWrite()) return std::nullopt;
            return std::clamp(raw, kMinWriteValue, kMaxWriteValue);
        }

        bool operator==(ExternalBrightnessState const&) const = default;
    };

    struct ContrastState
    {
        bool supported{false};
        std::optional<int> value; // 0..100; cleared on display switch.

        bool visible() const noexcept { return supported; }

        void ClearOnDisplaySwitch() noexcept { value.reset(); }

        std::optional<int> ClampWrite(int raw) const noexcept
        {
            if (!supported) return std::nullopt;
            return std::clamp(raw, 0, 100);
        }

        bool operator==(ContrastState const&) const = default;
    };

    struct MonitorVolumeState
    {
        bool supported{false};
        bool audioMixerVisible{false};
        bool visibleInQuickPanel{false}; // D05: strictly supported && !audioMixerVisible.
        int value{0};
        int maxValue{100};
        bool muted{false};

        static MonitorVolumeState Create(
            bool supported,
            bool audioMixerVisible,
            int value,
            int maxValue,
            bool muted) noexcept
        {
            int const safeMax = (std::max)(1, maxValue);
            return MonitorVolumeState{
                supported,
                audioMixerVisible,
                supported && !audioMixerVisible,
                std::clamp(value, 0, safeMax),
                safeMax,
                muted
            };
        }

        bool operator==(MonitorVolumeState const&) const = default;
    };

    struct PictureControlsState
    {
        bool isSmartDisplay{false}; // D06: never true for generic DDC.
        bool online{false};
        bool hdrActive{false};
        bool showModule{true};
        int pictureMode{-1};   // -1=Unknown, 0=标准, 1=游戏, 2=电影
        int localDimming{-1};  // -1=Unknown, 0=关, 1=低, 2=中, 3=高
        std::wstring summary;

        bool visible() const noexcept { return isSmartDisplay && showModule; }
        bool pictureModeEditable() const noexcept { return isSmartDisplay && online && !hdrActive; }
        bool localDimmingEditable() const noexcept { return isSmartDisplay && online && !hdrActive; }
        bool hdrBadgeVisible() const noexcept { return isSmartDisplay && online && hdrActive; }

        bool operator==(PictureControlsState const&) const = default;
    };

    struct DisplayAdjustmentProjection
    {
        std::wstring selectedStableKey;
        BuiltinBrightnessState builtin{};
        ExternalBrightnessState externalBrightness{};
        ContrastState contrast{};
        MonitorVolumeState volume{};
        PictureControlsState picture{};

        void OnDisplaySwitched(std::wstring newStableKey)
        {
            if (newStableKey != selectedStableKey)
            {
                contrast.ClearOnDisplaySwitch();
                selectedStableKey = std::move(newStableKey);
            }
        }

        static DisplayAdjustmentProjection FromSnapshot(
            TrayProtocol::Snapshot const& snap,
            std::optional<bool> audioMixerVisibleOverride = std::nullopt,
            std::optional<bool> showPictureControlsOverride = std::nullopt)
        {
            DisplayAdjustmentProjection proj{};
            bool const audioMixerVisible = audioMixerVisibleOverride.value_or(snap.showAudioMixerInPanel);
            bool const showPictureControls = showPictureControlsOverride.value_or(snap.showPictureControls);

            int const physCount = std::clamp(snap.physicalDisplayCount, 0, TrayProtocol::MaxMonitors);
            bool builtinOnline = snap.hasBuiltinDisplay;
            for (int p = 0; p < physCount; ++p)
            {
                if (snap.physicalDisplays[p].isBuiltin)
                {
                    builtinOnline = !snap.physicalDisplays[p].isSoftDisconnected;
                    break;
                }
            }
            proj.builtin.supported = snap.hasBuiltinDisplay && snap.builtinBrightnessSupported;
            proj.builtin.readOnlyInSettingsList = true;
            proj.builtin.showInQuickPanel = proj.builtin.supported && builtinOnline;
            if (proj.builtin.supported && builtinOnline &&
                snap.builtinBrightness >= 0 && snap.builtinBrightness <= 100)
            {
                proj.builtin.value = snap.builtinBrightness;
            }

            int const monCount = std::clamp(snap.monitorCount, 0, TrayProtocol::MaxMonitors);
            if (snap.selectedMonitor >= 0 && snap.selectedMonitor < monCount)
            {
                auto const& tab = snap.monitors[snap.selectedMonitor];
                proj.selectedStableKey = Detail::MakeStableIdFromMonitorTab(tab);
                bool const isSmart = (tab.backend == TrayProtocol::DisplayBackend::Smart);
                bool const isOnline = tab.online && !tab.isAutoSoftDisconnected && !tab.isManualSoftDisconnected;
                bool const isSleeping = snap.isScreenOff;

                proj.externalBrightness.online = isOnline;
                proj.externalBrightness.sleeping = isSleeping;
                proj.externalBrightness.isAlphaOverlay =
                    snap.selectedAlphaOverlayActive ||
                    snap.selectedTier == TrayProtocol::DisplayControlTier::Tier4AlphaOverlay;
                proj.externalBrightness.isSoftwareDimming =
                    proj.externalBrightness.isAlphaOverlay ||
                    snap.selectedTier == TrayProtocol::DisplayControlTier::Tier3SoftwareGamma ||
                    snap.selectedBackend == TrayProtocol::DisplayBackend::SoftwareGamma;
                proj.externalBrightness.supported =
                    isOnline && snap.backlightAvailability != TrayProtocol::BacklightAvailability::Unsupported;

                // D03: write floor is 1..100; unknown / raw 0 while awake maps to std::nullopt.
                if (isOnline && !isSleeping)
                {
                    proj.externalBrightness.value = UITransition::NormalizeScreenBrightness(
                        proj.selectedStableKey.empty() ? std::wstring_view(L"external:") : std::wstring_view(proj.selectedStableKey),
                        isOnline,
                        isSleeping,
                        snap.backlight,
                        snap.backlightAvailability);
                }

                // D04: contrast is only shown when supported.
                proj.contrast.supported = isOnline && snap.selectedSupportsContrast && !isSmart;
                if (proj.contrast.supported && snap.selectedContrast >= 0 && snap.selectedContrast <= 100)
                {
                    proj.contrast.value = snap.selectedContrast;
                }

                // D05: monitor volume in Quick Panel hidden when audio mixer is visible.
                bool const volSupported = isOnline && snap.selectedSupportsVolume;
                proj.volume = MonitorVolumeState::Create(
                    volSupported, audioMixerVisible, snap.volume, snap.maximum, snap.muted);

                // D06: picture & local dimming are strictly Smart-only (never generic DDC).
                proj.picture.isSmartDisplay = isSmart;
                proj.picture.online = isOnline;
                proj.picture.hdrActive = isSmart && (snap.isHdr || snap.selectedHdrActive);
                proj.picture.showModule = showPictureControls;
                if (isSmart)
                {
                    proj.picture.pictureMode = snap.pictureMode;
                    proj.picture.localDimming = snap.localDimming;
                    proj.picture.summary = UITransition::Text(snap.pictureSummary);
                }
            }
            else
            {
                proj.volume = MonitorVolumeState::Create(false, audioMixerVisible, 0, 100, false);
            }
            return proj;
        }
    };

    // D23 / D24: 3-state capability probe (Unknown MUST NEVER render as Supported).
    enum class CapabilitySupport : uint8_t
    {
        Unknown = 0,
        Supported = 1,
        Unsupported = 2
    };

    inline constexpr bool IsConfirmedSupported(CapabilitySupport support) noexcept
    {
        return support == CapabilitySupport::Supported;
    }

    struct CapabilitySet
    {
        CapabilitySupport brightness{CapabilitySupport::Unknown};
        CapabilitySupport brightnessReadback{CapabilitySupport::Unknown};
        CapabilitySupport contrast{CapabilitySupport::Unknown};
        CapabilitySupport volume{CapabilitySupport::Unknown};
        CapabilitySupport inputSwitch{CapabilitySupport::Unknown};
        CapabilitySupport pictureMode{CapabilitySupport::Unknown};
        CapabilitySupport localDimming{CapabilitySupport::Unknown};

        bool operator==(CapabilitySet const&) const = default;
    };

    class CapabilityProbeState
    {
    public:
        void SetSelectedDisplay(
            std::wstring stableKey,
            TrayProtocol::DisplayControlTier tier,
            CapabilitySet const& initialCaps,
            bool forceAlphaOverlay,
            bool hdrActive,
            std::wstring softwareDimmingReason = {})
        {
            if (stableKey != stableKey_)
            {
                stableKey_ = std::move(stableKey);
                probing_ = false;
                current_ = initialCaps;
                lastKnown_ = initialCaps;
                blindWriteBrightness_ = false;
            }
            tier_ = tier;
            forceAlphaOverlay_ = forceAlphaOverlay;
            hdrActive_ = hdrActive;
            softwareDimmingReason_ = std::move(softwareDimmingReason);
        }

        bool BeginProbe(std::wstring const& stableKey)
        {
            if (stableKey.empty()) return false;
            if (stableKey != stableKey_)
            {
                stableKey_ = stableKey;
                current_ = {};
                lastKnown_ = {};
                blindWriteBrightness_ = false;
            }
            // Retain lastKnown_ untouched while probing so UI never flickers.
            probing_ = true;
            return true;
        }

        bool CompleteProbe(
            std::wstring const& stableKey,
            TrayProtocol::DisplayControlTier tier,
            CapabilitySet const& probed,
            bool blindWriteBrightness,
            bool hdrActive,
            bool forceAlphaOverlay,
            std::wstring softwareDimmingReason = {})
        {
            if (stableKey != stableKey_) return false; // Ignore stale completion for another display.
            probing_ = false;
            tier_ = tier;
            current_ = probed;
            MergeKnown(probed);
            blindWriteBrightness_ = blindWriteBrightness;
            hdrActive_ = hdrActive;
            forceAlphaOverlay_ = forceAlphaOverlay;
            softwareDimmingReason_ = std::move(softwareDimmingReason);
            return true;
        }

        bool FailProbe(std::wstring const& stableKey)
        {
            if (stableKey != stableKey_) return false;
            probing_ = false;
            // Retain lastKnown_ without ever promoting Unknown -> Supported.
            return true;
        }

        // Keeps Quick Panel and Settings Detail synchronized for shared D24 flags.
        void SyncFromQuickPanelOrDetail(bool forceAlphaOverlay, bool hdrActive, std::wstring softwareDimmingReason = {})
        {
            forceAlphaOverlay_ = forceAlphaOverlay;
            hdrActive_ = hdrActive;
            if (!softwareDimmingReason.empty() || !forceAlphaOverlay_)
            {
                softwareDimmingReason_ = std::move(softwareDimmingReason);
            }
        }

        std::wstring const& StableKey() const noexcept { return stableKey_; }
        TrayProtocol::DisplayControlTier Tier() const noexcept { return tier_; }
        bool IsProbing() const noexcept { return probing_; }
        bool ForceAlphaOverlay() const noexcept { return forceAlphaOverlay_; }
        bool HdrActive() const noexcept { return hdrActive_; }
        bool BlindWriteBrightness() const noexcept { return blindWriteBrightness_; }
        std::wstring const& SoftwareDimmingReason() const noexcept { return softwareDimmingReason_; }

        CapabilitySet const& EffectiveCapabilities() const noexcept
        {
            return probing_ ? lastKnown_ : current_;
        }

        CapabilitySet const& LastKnownCapabilities() const noexcept { return lastKnown_; }

        bool CanShowBrightness() const noexcept { return IsConfirmedSupported(EffectiveCapabilities().brightness); }
        bool CanShowContrast() const noexcept { return IsConfirmedSupported(EffectiveCapabilities().contrast); }
        bool CanShowVolume() const noexcept { return IsConfirmedSupported(EffectiveCapabilities().volume); }
        bool CanShowInputSwitch() const noexcept { return IsConfirmedSupported(EffectiveCapabilities().inputSwitch); }
        bool CanShowPictureMode() const noexcept { return IsConfirmedSupported(EffectiveCapabilities().pictureMode); }
        bool CanShowLocalDimming() const noexcept { return IsConfirmedSupported(EffectiveCapabilities().localDimming); }

    private:
        void MergeKnown(CapabilitySet const& probed) noexcept
        {
            auto merge = [](CapabilitySupport& dst, CapabilitySupport src) noexcept {
                if (src != CapabilitySupport::Unknown) dst = src;
            };
            merge(lastKnown_.brightness, probed.brightness);
            merge(lastKnown_.brightnessReadback, probed.brightnessReadback);
            merge(lastKnown_.contrast, probed.contrast);
            merge(lastKnown_.volume, probed.volume);
            merge(lastKnown_.inputSwitch, probed.inputSwitch);
            merge(lastKnown_.pictureMode, probed.pictureMode);
            merge(lastKnown_.localDimming, probed.localDimming);
        }

        std::wstring stableKey_{};
        TrayProtocol::DisplayControlTier tier_{TrayProtocol::DisplayControlTier::Tier2Ddc};
        bool probing_{false};
        bool forceAlphaOverlay_{false};
        bool hdrActive_{false};
        bool blindWriteBrightness_{false};
        CapabilitySet current_{};
        CapabilitySet lastKnown_{};
        std::wstring softwareDimmingReason_{};
    };

    // =========================================================================
    // 2. M1 Wireless Discovery, Binding, ADB/BLE & Compat Report (D13-D21, D27)
    // =========================================================================

    enum class BindingTargetKind : uint8_t
    {
        ExternalSmart = 0,
        ExternalDdc,
        Builtin,
        PeerOccupied,
        OfflineConfig
    };

    struct BindingEndpoint
    {
        std::wstring stableKey;
        std::wstring displayName;
        BindingTargetKind kind{BindingTargetKind::ExternalDdc};
        double layoutXMm{0.0};
        double layoutYMm{0.0};
        bool isBound{false};
        std::wstring boundConfigId;

        bool IsReadOnly() const noexcept
        {
            return kind == BindingTargetKind::Builtin || kind == BindingTargetKind::PeerOccupied;
        }

        bool operator==(BindingEndpoint const&) const = default;
    };

    enum class BindingActionKind : uint8_t
    {
        Bind = 0,
        Swap,
        Transfer,
        Unbind
    };

    enum class BindingRejection : uint8_t
    {
        None = 0,
        SameTarget,
        SourceReadOnly,
        TargetReadOnly,
        BuiltinProtected,
        PeerOccupiedProtected,
        MissingTargetKey
    };

    struct BindingValidationResult
    {
        bool allowed{false};
        BindingRejection reason{BindingRejection::None};
        BindingActionKind action{BindingActionKind::Bind};
        std::wstring message;

        bool operator==(BindingValidationResult const&) const = default;
    };

    struct KeyboardBindingOption
    {
        std::wstring targetStableKey;
        std::wstring label;
        BindingActionKind action{BindingActionKind::Bind};
        bool enabled{false};
        BindingRejection disabledReason{BindingRejection::None};

        bool operator==(KeyboardBindingOption const&) const = default;
    };

    struct BindingSwapResult
    {
        bool applied{false};
        BindingRejection reason{BindingRejection::None};
        BindingEndpoint first;
        BindingEndpoint second;

        bool operator==(BindingSwapResult const&) const = default;
    };

    struct BindingTransferValidator
    {
        static BindingValidationResult Validate(BindingEndpoint const& source, BindingEndpoint const& target)
        {
            if (source.stableKey.empty() || target.stableKey.empty())
            {
                return {false, BindingRejection::MissingTargetKey, BindingActionKind::Bind,
                        L"\u7F3A\u5C11\u6709\u6548\u7684\u5C4F\u5E55\u6807\u8BC6"}; // 缺少有效的屏幕标识
            }
            if (source.stableKey == target.stableKey)
            {
                return {false, BindingRejection::SameTarget, BindingActionKind::Bind,
                        L"\u4E0D\u80FD\u7ED1\u5B9A\u5230\u540C\u4E00\u5757\u5C4F\u5E55"}; // 不能绑定到同一块屏幕
            }
            if (source.kind == BindingTargetKind::Builtin)
            {
                return {false, BindingRejection::BuiltinProtected, BindingActionKind::Bind,
                        L"\u5185\u7F6E\u5C4F\u53EA\u8BFB\uFF0C\u4E0D\u652F\u6301\u7ED1\u5B9A\u8F6C\u79FB"}; // 内置屏只读，不支持绑定转移
            }
            if (source.kind == BindingTargetKind::PeerOccupied)
            {
                return {false, BindingRejection::PeerOccupiedProtected, BindingActionKind::Bind,
                        L"\u5F02\u673A\u5360\u7528\u5C4F\u53EA\u8BFB\uFF0C\u4E0D\u652F\u6301\u7ED1\u5B9A\u8F6C\u79FB"}; // 异机占用屏只读，不支持绑定转移
            }
            if (target.kind == BindingTargetKind::Builtin)
            {
                return {false, BindingRejection::BuiltinProtected, BindingActionKind::Bind,
                        L"\u4E0D\u80FD\u7ED1\u5B9A\u5230\u53EA\u8BFB\u5185\u7F6E\u5C4F"}; // 不能绑定到只读内置屏
            }
            if (target.kind == BindingTargetKind::PeerOccupied)
            {
                return {false, BindingRejection::PeerOccupiedProtected, BindingActionKind::Bind,
                        L"\u4E0D\u80FD\u7ED1\u5B9A\u5230\u5F02\u673A\u5360\u7528\u5C4F"}; // 不能绑定到异机占用屏
            }
            if (source.isBound && target.isBound)
            {
                return {true, BindingRejection::None, BindingActionKind::Swap,
                        L"\u4E92\u6362\u4E24\u53F0\u5C4F\u5E55\u7684\u914D\u7F6E\u7ED1\u5B9A"}; // 互换两台屏幕的配置绑定
            }
            if (source.isBound && !target.isBound)
            {
                return {true, BindingRejection::None, BindingActionKind::Transfer,
                        L"\u8F6C\u79FB\u914D\u7F6E\u7ED1\u5B9A\u5230\u76EE\u6807\u5C4F\u5E55"}; // 转移配置绑定到目标屏幕
            }
            return {true, BindingRejection::None, BindingActionKind::Bind,
                    L"\u7ED1\u5B9A\u914D\u7F6E\u5230\u76EE\u6807\u5C4F\u5E55"}; // 绑定配置到目标屏幕
        }

        // Keyboard-accessible equivalent to drag-drop / click-bind (D17).
        static std::vector<KeyboardBindingOption> BuildKeyboardOptions(
            BindingEndpoint const& source,
            std::vector<BindingEndpoint> const& candidates)
        {
            std::vector<KeyboardBindingOption> options;
            options.reserve(candidates.size());
            for (auto const& target : candidates)
            {
                if (target.stableKey == source.stableKey) continue;
                auto const check = Validate(source, target);
                options.push_back(KeyboardBindingOption{
                    target.stableKey,
                    target.displayName.empty() ? target.stableKey : target.displayName,
                    check.action,
                    check.allowed,
                    check.reason
                });
            }
            return options;
        }

        // Swaps/transfers ONLY boundConfigId & isBound; NEVER alters layoutXMm / layoutYMm.
        static BindingSwapResult ApplyConfigBindingSwap(BindingEndpoint first, BindingEndpoint second)
        {
            auto const check = Validate(first, second);
            if (!check.allowed)
            {
                return {false, check.reason, std::move(first), std::move(second)};
            }
            std::swap(first.isBound, second.isBound);
            std::swap(first.boundConfigId, second.boundConfigId);
            return {true, BindingRejection::None, std::move(first), std::move(second)};
        }

        static bool CanSwapPair(std::vector<BindingEndpoint> const& endpoints) noexcept
        {
            int writable = 0;
            for (auto const& ep : endpoints)
            {
                if (!ep.IsReadOnly() && !ep.stableKey.empty())
                {
                    ++writable;
                    if (writable >= 2) return true;
                }
            }
            return false;
        }
    };

    // D18: Wireless ADB draft vs committed address validator.
    struct AdbAddress
    {
        std::wstring host;
        uint16_t port{5555};
        bool hasExplicitPort{false};

        std::wstring Format() const
        {
            if (host.empty()) return {};
            if (hasExplicitPort) return host + L":" + std::to_wstring(port);
            return host;
        }

        bool operator==(AdbAddress const&) const = default;
    };

    enum class AdbAddressError : uint8_t
    {
        None = 0,
        Empty,
        InvalidHost,
        InvalidPort,
        PortOutOfRange
    };

    struct AdbValidationResult
    {
        bool valid{false};
        AdbAddressError error{AdbAddressError::None};
        AdbAddress parsed{};
        std::wstring normalized;
        std::wstring message;

        bool operator==(AdbValidationResult const&) const = default;
    };

    class AdbDraftValidator
    {
    public:
        static AdbValidationResult Validate(std::wstring_view rawInput)
        {
            std::wstring_view const trimmed = Detail::TrimWide(rawInput);
            if (trimmed.empty())
            {
                return {false, AdbAddressError::Empty, {}, {},
                        L"ADB \u5730\u5740\u4E0D\u80FD\u4E3A\u7A7A"}; // ADB 地址不能为空
            }
            for (wchar_t ch : trimmed)
            {
                if (ch <= 0x1F || ch == 0x7F || Detail::IsAsciiWhitespace(ch) || ch == L'/' || ch == L'\\')
                {
                    return {false, AdbAddressError::InvalidHost, {}, {},
                            L"ADB \u5730\u5740\u5305\u542B\u975E\u6CD5\u5B57\u7B26"}; // ADB 地址包含非法字符
                }
            }

            std::wstring_view hostPart = trimmed;
            std::wstring_view portPart{};
            bool hasExplicitPort = false;
            size_t const colonPos = trimmed.find(L':');
            if (colonPos != std::wstring_view::npos)
            {
                if (trimmed.find(L':', colonPos + 1) != std::wstring_view::npos)
                {
                    return {false, AdbAddressError::InvalidHost, {}, {},
                            L"ADB \u4E3B\u673A\u5730\u5740\u683C\u5F0F\u65E0\u6548"}; // ADB 主机地址格式无效
                }
                hostPart = trimmed.substr(0, colonPos);
                portPart = trimmed.substr(colonPos + 1);
                hasExplicitPort = true;
            }

            if (!Detail::IsValidIpv4(hostPart) && !Detail::IsValidHostname(hostPart))
            {
                return {false, AdbAddressError::InvalidHost, {}, {},
                        L"\u8BF7\u8F93\u5165\u6709\u6548\u7684 IPv4 \u6216\u4E3B\u673A\u540D"}; // 请输入有效的 IPv4 或主机名
            }

            uint16_t port = 5555;
            if (hasExplicitPort)
            {
                if (portPart.empty())
                {
                    return {false, AdbAddressError::InvalidPort, {}, {},
                            L"\u7AEF\u53E3\u53F7\u4E0D\u80FD\u4E3A\u7A7A"}; // 端口号不能为空
                }
                uint32_t acc = 0;
                for (wchar_t ch : portPart)
                {
                    if (ch < L'0' || ch > L'9')
                    {
                        return {false, AdbAddressError::InvalidPort, {}, {},
                                L"\u7AEF\u53E3\u53F7\u5FC5\u987B\u4E3A\u6570\u5B57"}; // 端口号必须为数字
                    }
                    acc = acc * 10u + static_cast<uint32_t>(ch - L'0');
                    if (acc > 65535u)
                    {
                        return {false, AdbAddressError::PortOutOfRange, {}, {},
                                L"\u7AEF\u53E3\u53F7\u987B\u5728 1-65535 \u8303\u56F4\u5185"}; // 端口号须在 1-65535 范围内
                    }
                }
                if (acc == 0u)
                {
                    return {false, AdbAddressError::PortOutOfRange, {}, {},
                            L"\u7AEF\u53E3\u53F7\u987B\u5728 1-65535 \u8303\u56F4\u5185"}; // 端口号须在 1-65535 范围内
                }
                port = static_cast<uint16_t>(acc);
            }

            AdbAddress parsed{std::wstring(hostPart), port, hasExplicitPort};
            std::wstring normalized = parsed.Format();
            return {true, AdbAddressError::None, std::move(parsed), std::move(normalized), {}};
        }

        void SetDraft(std::wstring draft) { draftText_ = std::move(draft); }
        std::wstring const& DraftText() const noexcept { return draftText_; }
        std::optional<AdbAddress> const& Committed() const noexcept { return committed_; }

        AdbValidationResult ValidateDraft() const { return Validate(draftText_); }

        // Only updates committed address on explicit Connect/Test/Save when valid.
        AdbValidationResult CommitDraft()
        {
            auto res = Validate(draftText_);
            if (res.valid)
            {
                committed_ = res.parsed;
                draftText_ = res.normalized;
            }
            return res;
        }

        void DiscardDraft()
        {
            draftText_ = committed_.has_value() ? committed_->Format() : std::wstring{};
        }

        bool HasUncommittedChanges() const
        {
            std::wstring const committedStr = committed_.has_value() ? committed_->Format() : std::wstring{};
            return Detail::TrimWide(draftText_) != committedStr;
        }

    private:
        std::wstring draftText_{};
        std::optional<AdbAddress> committed_{};
    };

    // D19 / D20 / D21: BLE auto-deploy preconditions, token redaction & auth-failure repair banner.
    enum class DeployPhase : uint8_t
    {
        Idle = 0,
        Deploying,
        Succeeded,
        Failed
    };

    enum class DeployRejection : uint8_t
    {
        None = 0,
        MissingOrInvalidAdbIp,
        AlreadyDeploying,
        UndoNotSupported
    };

    struct DeployActionResult
    {
        bool accepted{false};
        DeployRejection rejection{DeployRejection::None};
        DeployPhase phase{DeployPhase::Idle};
        std::wstring banner;
    };

    class BlePairingGuard
    {
    public:
        static std::wstring RedactSensitiveToken(
            std::wstring_view rawInput,
            std::wstring_view secretToken = {})
        {
            std::wstring out(rawInput);

            // First redact exact explicit secret token occurrences anywhere in the text.
            if (!secretToken.empty())
            {
                size_t pos = 0;
                while ((pos = out.find(secretToken, pos)) != std::wstring::npos)
                {
                    out.replace(pos, secretToken.size(), L"[REDACTED]");
                    pos += 10;
                }
            }

            // Second redact common key=value / key:value credential fields (case-insensitive).
            static constexpr std::array<std::wstring_view, 12> kKeys = {
                L"pairing_token", L"pairingtoken", L"ble_token", L"bletoken",
                L"auth_token", L"authtoken", L"api_key", L"apikey",
                L"credential", L"password", L"secret", L"token"
            };

            size_t i = 0;
            while (i < out.size())
            {
                bool matched = false;
                if (Detail::IsWordBoundaryBefore(out, i))
                {
                    for (auto const key : kKeys)
                    {
                        if (!Detail::StartsWithCaseInsensitive(out, i, key)) continue;
                        size_t sep = i + key.size();
                        while (sep < out.size() && (out[sep] == L' ' || out[sep] == L'\t')) ++sep;
                        if (sep < out.size() && (out[sep] == L'=' || out[sep] == L':'))
                        {
                            size_t valStart = sep + 1;
                            while (valStart < out.size() && (out[valStart] == L' ' || out[valStart] == L'\t')) ++valStart;
                            if (valStart < out.size())
                            {
                                size_t valEnd = valStart;
                                if (out[valStart] == L'"' || out[valStart] == L'\'')
                                {
                                    wchar_t const quote = out[valStart];
                                    ++valStart;
                                    valEnd = valStart;
                                    while (valEnd < out.size() && out[valEnd] != quote) ++valEnd;
                                }
                                else
                                {
                                    while (valEnd < out.size() &&
                                           !Detail::IsAsciiWhitespace(out[valEnd]) &&
                                           out[valEnd] != L',' &&
                                           out[valEnd] != L';' &&
                                           out[valEnd] != L')' &&
                                           out[valEnd] != L']' &&
                                           out[valEnd] != L'}')
                                    {
                                        ++valEnd;
                                    }
                                }
                                if (valEnd > valStart)
                                {
                                    out.replace(valStart, valEnd - valStart, L"[REDACTED]");
                                    i = valStart + 10;
                                    matched = true;
                                    break;
                                }
                            }
                        }
                    }
                }
                if (!matched) ++i;
            }

            return out;
        }

        static std::wstring FormatSafePreview(
            std::wstring_view deviceId,
            std::wstring_view address,
            std::wstring_view token)
        {
            std::wstring const safeToken = token.empty()
                ? std::wstring(L"\u672A\u586B\u5199")    // 未填写
                : std::wstring(L"[REDACTED]");
            std::wstring out;
            out.append(L"ID: ");
            out.append(RedactSensitiveToken(deviceId, token));
            out.append(L" | Addr: ");
            out.append(RedactSensitiveToken(address, token));
            out.append(L" | Token: ");
            out.append(safeToken);
            return out;
        }

        // D19: auto-deploy precondition check; forbids duplicate deploy.
        DeployActionResult BeginAutoDeploy(std::optional<AdbAddress> const& committedAdb, bool adbAddressValid)
        {
            if (deployPhase_ == DeployPhase::Deploying)
            {
                return {false, DeployRejection::AlreadyDeploying, deployPhase_,
                        L"\u6B63\u5728\u90E8\u7F72\u4E2D\uFF0C\u8BF7\u52FF\u91CD\u590D\u64CD\u4F5C"}; // 正在部署中，请勿重复操作
            }
            if (!adbAddressValid || !committedAdb.has_value() || committedAdb->host.empty())
            {
                return {false, DeployRejection::MissingOrInvalidAdbIp, deployPhase_,
                        L"\u8BF7\u5148\u4FDD\u5B58\u6709\u6548\u7684\u65E0\u7EBF ADB \u5730\u5740"}; // 请先保存有效的无线 ADB 地址
            }
            deployPhase_ = DeployPhase::Deploying;
            deployBanner_ = L"\u6B63\u5728\u901A\u8FC7 ADB \u81EA\u52A8\u90E8\u7F72"; // 正在通过 ADB 自动部署
            return {true, DeployRejection::None, deployPhase_, deployBanner_};
        }

        // D19: fake undo while deploying is explicitly disallowed.
        DeployActionResult RequestUndoDeploy() const
        {
            if (deployPhase_ == DeployPhase::Deploying)
            {
                return {false, DeployRejection::UndoNotSupported, deployPhase_,
                        L"\u90E8\u7F72\u8FDB\u884C\u4E2D\u4E0D\u652F\u6301\u64A4\u9500"}; // 部署进行中不支持撤销
            }
            return {false, DeployRejection::UndoNotSupported, deployPhase_, {}};
        }

        void CompleteAutoDeploy(
            bool success,
            std::wstring_view rawMessage = {},
            std::wstring_view sensitiveToken = {})
        {
            deployPhase_ = success ? DeployPhase::Succeeded : DeployPhase::Failed;
            deployBanner_ = RedactSensitiveToken(rawMessage, sensitiveToken);
        }

        // D21: auth failure repair banner targeting affected smart display stableKey.
        void ReportAuthFailure(
            std::wstring targetStableKey,
            bool canRepairViaAdb,
            std::wstring_view rawMessage = {},
            std::wstring_view sensitiveToken = {})
        {
            authFailed_ = true;
            authFailureTargetKey_ = std::move(targetStableKey);
            canRepairViaAdb_ = canRepairViaAdb;
            repairing_ = false;
            repairBanner_ = RedactSensitiveToken(rawMessage, sensitiveToken);
        }

        bool BeginAuthRepair(std::wstring const& targetStableKey)
        {
            if (!authFailed_ || !canRepairViaAdb_ || repairing_ || targetStableKey != authFailureTargetKey_)
            {
                return false;
            }
            repairing_ = true;
            return true;
        }

        void CompleteAuthRepair(
            std::wstring const& targetStableKey,
            bool success,
            std::wstring_view rawMessage = {},
            std::wstring_view sensitiveToken = {})
        {
            if (targetStableKey != authFailureTargetKey_) return;
            repairing_ = false;
            if (success)
            {
                authFailed_ = false;
                authFailureTargetKey_.clear();
                canRepairViaAdb_ = false;
                repairBanner_.clear();
            }
            else
            {
                repairBanner_ = RedactSensitiveToken(rawMessage, sensitiveToken);
            }
        }

        DeployPhase Phase() const noexcept { return deployPhase_; }
        std::wstring const& DeployBanner() const noexcept { return deployBanner_; }
        bool HasAuthFailure() const noexcept { return authFailed_; }
        std::wstring const& AuthFailureTargetKey() const noexcept { return authFailureTargetKey_; }
        bool CanRepairViaAdb() const noexcept { return canRepairViaAdb_; }
        bool IsRepairing() const noexcept { return repairing_; }
        std::wstring const& RepairBanner() const noexcept { return repairBanner_; }

    private:
        DeployPhase deployPhase_{DeployPhase::Idle};
        std::wstring deployBanner_{};
        bool authFailed_{false};
        std::wstring authFailureTargetKey_{};
        bool canRepairViaAdb_{false};
        bool repairing_{false};
        std::wstring repairBanner_{};
    };

    // D27: Compatibility report state (distinct from Diagnostic Logs).
    inline constexpr std::wstring_view kCompatReportLabel = L"\u517C\u5BB9\u62A5\u544A";        // 兼容报告
    inline constexpr std::wstring_view kDiagnosticLogsLabel = L"\u8BCA\u65AD\u4E0E\u65E5\u5FD7"; // 诊断与日志

    enum class ExportMode : uint8_t
    {
        Clipboard = 0,
        MarkdownFile = 1
    };

    enum class ExportStatus : uint8_t
    {
        Idle = 0,
        Generating,
        Succeeded,
        Failed,
        Canceled
    };

    class CompatReportState
    {
    public:
        static constexpr std::wstring_view Label() noexcept { return kCompatReportLabel; }

        bool BeginExport(ExportMode mode)
        {
            if (status_ == ExportStatus::Generating) return false;
            activeMode_ = mode;
            status_ = ExportStatus::Generating;
            message_.clear();
            return true;
        }

        bool CompleteSuccess(std::wstring message = {})
        {
            if (status_ != ExportStatus::Generating) return false;
            status_ = ExportStatus::Succeeded;
            message_ = std::move(message);
            return true;
        }

        bool CompleteFailure(std::wstring errorMessage)
        {
            if (status_ != ExportStatus::Generating) return false;
            status_ = ExportStatus::Failed;
            message_ = std::move(errorMessage);
            return true;
        }

        bool Cancel()
        {
            if (status_ != ExportStatus::Generating) return false;
            status_ = ExportStatus::Canceled;
            message_.clear();
            return true;
        }

        void Reset()
        {
            status_ = ExportStatus::Idle;
            message_.clear();
        }

        ExportMode ActiveMode() const noexcept { return activeMode_; }
        ExportStatus Status() const noexcept { return status_; }
        std::wstring const& Message() const noexcept { return message_; }

    private:
        ExportMode activeMode_{ExportMode::Clipboard};
        ExportStatus status_{ExportStatus::Idle};
        std::wstring message_{};
    };

    // =========================================================================
    // 3. M1 Input Switching, Sync, Safe Port Learning (G01) & Soft-Disconnect
    //    (D07-D10, D12, D25-D26)
    // =========================================================================

    struct SmartInputState
    {
        int currentSource{-1};
        std::optional<int> pendingTargetSource;
        std::optional<int> actualConfirmedSource;
        std::wstring hostTag;

        bool isSwitching() const noexcept { return pendingTargetSource.has_value(); }

        void BeginSwitch(int targetSource) noexcept { pendingTargetSource = targetSource; }

        void ConfirmSwitch(int confirmedSource) noexcept
        {
            actualConfirmedSource = confirmedSource;
            currentSource = confirmedSource;
            pendingTargetSource.reset();
        }

        void CancelOrFailSwitch() noexcept { pendingTargetSource.reset(); }

        bool operator==(SmartInputState const&) const = default;
    };

    struct SyncScreenTarget
    {
        std::wstring stableKey;
        std::wstring displayName;
        bool online{false};
        bool supportsInputSwitch{false};
    };

    struct SyncScreenOutcome
    {
        std::wstring stableKey;
        std::wstring displayName;
        bool succeeded{false};
        std::wstring detail;

        bool operator==(SyncScreenOutcome const&) const = default;
    };

    struct SyncSwitchPlan
    {
        bool eligible{false}; // Requires >= 2 online switchable screens.
        int targetCode{0};
        std::vector<std::wstring> confirmedTargetKeys;
        std::vector<SyncScreenOutcome> outcomes;

        static SyncSwitchPlan Build(std::vector<SyncScreenTarget> const& candidates, int targetCode)
        {
            SyncSwitchPlan plan{};
            plan.targetCode = targetCode;
            for (auto const& c : candidates)
            {
                if (!c.online || !c.supportsInputSwitch || c.stableKey.empty()) continue;
                plan.confirmedTargetKeys.push_back(c.stableKey);
            }
            plan.eligible = plan.confirmedTargetKeys.size() >= 2;
            return plan;
        }
    };

    struct DdcPortSpec
    {
        std::wstring label;
        uint8_t vcpOpcode{0x60};
        uint16_t code{0}; // Supports 8/16-bit & proprietary opcodes (e.g. LG 0xF4).
        bool isCustom{false};
        bool isLocalAnchored{false};
        bool isPeerAnchored{false};

        bool isOneWayWarning() const noexcept { return !isLocalAnchored; }
        bool showPeerRelayBadge() const noexcept { return isPeerAnchored; }

        int EncodeCommandParam() const noexcept
        {
            return TrayProtocol::EncodeDdcInputCommandParam(vcpOpcode, code);
        }

        bool operator==(DdcPortSpec const&) const = default;
    };

    struct InputSwitchPlan
    {
        SmartInputState smart{};
        SyncSwitchPlan sync{};
        std::vector<DdcPortSpec> ddcPorts;
        uint8_t anchoredLocalOpcode{0x60};
        uint16_t anchoredLocalCode{0};
    };

    // D25 / D26 — G01 HARD INVARIANT: Safe Port Learning Controller
    class SafePortLearningController
    {
    public:
        static constexpr int kDefaultTimeoutSeconds = 10;
        static constexpr size_t kMaxPortLabelLength = 23; // Matches TrayProtocol::DdcInputItem::label[24].

        enum class TrialPhase : uint8_t
        {
            Idle = 0,
            AwaitingSingleScreenRiskConfirm,
            TrialActive,
            AwaitingExplicitSave,
            Saved,
            Aborted
        };

        enum class AbortReason : uint8_t
        {
            None = 0,
            UserCanceledBeforeConfirm,
            UserCanceledTrial,
            TimeoutExpired,
            TargetDisconnected,
            AnchoredPortProtected,
            ValidationFailed
        };

        struct PortValidationResult
        {
            bool valid{false};
            std::wstring normalizedLabel;
            std::wstring message;
        };

        struct TrialBinding
        {
            uint64_t requestId{0};
            std::wstring screenStableKey;
            uint8_t vcpOpcode{0x60};
            uint16_t code{0};
            std::wstring label;
            bool syncInputSwitchIgnored{true}; // G01: trial ALWAYS ignores syncInputSwitch.

            bool operator==(TrialBinding const&) const = default;
        };

        struct TrialActionResult
        {
            bool accepted{false};
            bool emitsHardwareCommand{false};
            TrialPhase phase{TrialPhase::Idle};
            AbortReason abortReason{AbortReason::None};
            std::optional<TrialBinding> binding;
            int remainingSeconds{0};
            std::wstring message;
        };

        explicit SafePortLearningController(int timeoutSeconds = kDefaultTimeoutSeconds) noexcept
            : defaultTimeoutSeconds_((std::max)(1, timeoutSeconds))
        {
        }

        static PortValidationResult ValidatePortSpec(
            std::wstring_view rawLabel,
            uint8_t vcpOpcode,
            uint16_t code)
        {
            std::wstring_view const trimmed = Detail::TrimWide(rawLabel);
            if (trimmed.empty())
            {
                return {false, {}, L"\u7AEF\u53E3\u540D\u79F0\u4E0D\u80FD\u4E3A\u7A7A"}; // 端口名称不能为空
            }
            if (trimmed.size() > kMaxPortLabelLength)
            {
                return {false, {}, L"\u7AEF\u53E3\u540D\u79F0\u8FC7\u957F"}; // 端口名称过长
            }
            for (wchar_t ch : trimmed)
            {
                if (ch <= 0x1F || ch == 0x7F)
                {
                    return {false, {}, L"\u7AEF\u53E3\u540D\u79F0\u5305\u542B\u975E\u6CD5\u5B57\u7B26"}; // 端口名称包含非法字符
                }
            }
            if (vcpOpcode == 0u)
            {
                return {false, {}, L"VCP Opcode \u4E0D\u80FD\u4E3A 0x00"}; // VCP Opcode 不能为 0x00
            }
            if (code == 0u)
            {
                return {false, {}, L"\u7AEF\u53E3\u503C\u4E0D\u80FD\u4E3A 0"}; // 端口值不能为 0
            }
            return {true, std::wstring(trimmed), {}};
        }

        static bool MatchesPort(uint8_t opA, uint16_t codeA, uint8_t opB, uint16_t codeB) noexcept
        {
            uint8_t const normA = (opA == 0u) ? uint8_t(0x60u) : opA;
            uint8_t const normB = (opB == 0u) ? uint8_t(0x60u) : opB;
            return normA == normB && codeA == codeB;
        }

        static bool CanRemovePort(DdcPortSpec const& port, uint8_t anchoredOpcode, uint16_t anchoredCode) noexcept
        {
            if (port.isLocalAnchored) return false;
            if (anchoredCode != 0u && MatchesPort(port.vcpOpcode, port.code, anchoredOpcode, anchoredCode))
            {
                return false;
            }
            return true;
        }

        static std::vector<DdcPortSpec> FilterLearningCandidates(
            std::vector<DdcPortSpec> const& candidates,
            uint8_t anchoredOpcode,
            uint16_t anchoredCode)
        {
            std::vector<DdcPortSpec> filtered;
            filtered.reserve(candidates.size());
            for (auto const& c : candidates)
            {
                if (c.isLocalAnchored) continue;
                if (anchoredCode != 0u && MatchesPort(c.vcpOpcode, c.code, anchoredOpcode, anchoredCode))
                {
                    continue;
                }
                filtered.push_back(c);
            }
            return filtered;
        }

        // Step 1: Enter risk-confirmation gate. NEVER emits a hardware command.
        TrialActionResult RequestTrial(
            std::wstring const& screenStableKey,
            std::wstring_view rawLabel,
            uint8_t vcpOpcode,
            uint16_t code,
            bool /*syncInputSwitchIgnored*/,
            uint8_t anchoredOpcode,
            uint16_t anchoredCode)
        {
            if (IsInFlight())
            {
                return {false, false, phase_, abortReason_, activeBinding_, remainingSeconds_,
                        L"\u5DF2\u6709\u8FDB\u884C\u4E2D\u7684\u8BD5\u5207\u4F1A\u8BDD"}; // 已有进行中的试切会话
            }
            if (screenStableKey.empty())
            {
                return {false, false, TrialPhase::Idle, AbortReason::ValidationFailed, std::nullopt, 0,
                        L"\u76EE\u6807\u5C4F\u5E55\u6807\u8BC6\u4E0D\u80FD\u4E3A\u7A7A"}; // 目标屏幕标识不能为空
            }
            auto const validation = ValidatePortSpec(rawLabel, vcpOpcode, code);
            if (!validation.valid)
            {
                return {false, false, TrialPhase::Idle, AbortReason::ValidationFailed, std::nullopt, 0,
                        validation.message};
            }
            if (anchoredCode != 0u && MatchesPort(vcpOpcode, code, anchoredOpcode, anchoredCode))
            {
                return {false, false, TrialPhase::Idle, AbortReason::AnchoredPortProtected, std::nullopt, 0,
                        L"\u672C\u673A\u951A\u5B9A\u7AEF\u53E3\u53D7\u4FDD\u62A4\uFF0C\u4E0D\u53EF\u8BD5\u5207"}; // 本机锚定端口受保护，不可试切
            }

            TrialBinding binding{};
            binding.requestId = ++nextRequestId_;
            binding.screenStableKey = screenStableKey;
            binding.vcpOpcode = vcpOpcode;
            binding.code = code;
            binding.label = validation.normalizedLabel;
            binding.syncInputSwitchIgnored = true;

            activeBinding_ = binding;
            phase_ = TrialPhase::AwaitingSingleScreenRiskConfirm;
            abortReason_ = AbortReason::None;
            remainingSeconds_ = defaultTimeoutSeconds_;

            return {true, false, phase_, abortReason_, activeBinding_, remainingSeconds_, {}};
        }

        // Cancel before confirming risk -> strictly zero hardware commands emitted.
        TrialActionResult CancelBeforeConfirm()
        {
            if (phase_ != TrialPhase::AwaitingSingleScreenRiskConfirm)
            {
                return {false, false, phase_, abortReason_, activeBinding_, remainingSeconds_, {}};
            }
            activeBinding_.reset();
            phase_ = TrialPhase::Aborted;
            abortReason_ = AbortReason::UserCanceledBeforeConfirm;
            remainingSeconds_ = 0;
            return {true, false, phase_, abortReason_, std::nullopt, 0, {}};
        }

        // Step 2: Explicit single-screen risk confirmation. Ignores syncInputSwitch.
        TrialActionResult ConfirmRiskAndStartTrial(
            uint64_t requestId,
            std::wstring const& screenStableKey,
            uint8_t vcpOpcode,
            uint16_t code,
            bool /*syncInputSwitchIgnored*/ = false)
        {
            if (phase_ != TrialPhase::AwaitingSingleScreenRiskConfirm || !MatchesActive(requestId, screenStableKey, vcpOpcode, code))
            {
                return {false, false, phase_, abortReason_, std::nullopt, remainingSeconds_, {}};
            }
            activeBinding_->syncInputSwitchIgnored = true;
            phase_ = TrialPhase::TrialActive;
            remainingSeconds_ = defaultTimeoutSeconds_;
            return {true, true, phase_, AbortReason::None, activeBinding_, remainingSeconds_, {}};
        }

        bool MarkTrialReadyToSave(uint64_t requestId)
        {
            if (phase_ != TrialPhase::TrialActive || !activeBinding_.has_value() || activeBinding_->requestId != requestId)
            {
                return false;
            }
            phase_ = TrialPhase::AwaitingExplicitSave;
            return true;
        }

        // Cancel during trial -> strictly zero hardware commands emitted.
        TrialActionResult CancelTrial()
        {
            if (!IsInFlight())
            {
                return {false, false, phase_, abortReason_, std::nullopt, 0, {}};
            }
            AbortReason const reason = (phase_ == TrialPhase::AwaitingSingleScreenRiskConfirm)
                ? AbortReason::UserCanceledBeforeConfirm
                : AbortReason::UserCanceledTrial;
            activeBinding_.reset();
            phase_ = TrialPhase::Aborted;
            abortReason_ = reason;
            remainingSeconds_ = 0;
            return {true, false, phase_, abortReason_, std::nullopt, 0, {}};
        }

        // Countdown tick while waiting for trial confirmation/save.
        TrialActionResult Tick(int elapsedSeconds)
        {
            if (phase_ != TrialPhase::TrialActive && phase_ != TrialPhase::AwaitingExplicitSave)
            {
                return {false, false, phase_, abortReason_, activeBinding_, remainingSeconds_, {}};
            }
            if (elapsedSeconds <= 0)
            {
                return {true, false, phase_, AbortReason::None, activeBinding_, remainingSeconds_, {}};
            }
            remainingSeconds_ = (std::max)(0, remainingSeconds_ - elapsedSeconds);
            if (remainingSeconds_ == 0)
            {
                activeBinding_.reset();
                phase_ = TrialPhase::Aborted;
                abortReason_ = AbortReason::TimeoutExpired;
                return {true, false, phase_, abortReason_, std::nullopt, 0,
                        L"\u8BD5\u5207\u5DF2\u8D85\u65F6\u53D6\u6D88"}; // 试切已超时取消
            }
            return {true, false, phase_, AbortReason::None, activeBinding_, remainingSeconds_, {}};
        }

        // G01: Unplugging the bound target immediately aborts; NEVER reassigns to another screen.
        TrialActionResult HandleTopologyChange(std::vector<std::wstring> const& activeScreenKeys)
        {
            if (!IsInFlight() || !activeBinding_.has_value())
            {
                return {true, false, phase_, abortReason_, std::nullopt, remainingSeconds_, {}};
            }
            if (!Detail::ContainsWideKey(activeScreenKeys, activeBinding_->screenStableKey))
            {
                activeBinding_.reset();
                phase_ = TrialPhase::Aborted;
                abortReason_ = AbortReason::TargetDisconnected;
                remainingSeconds_ = 0;
                return {true, false, phase_, abortReason_, std::nullopt, 0,
                        L"\u76EE\u6807\u5C4F\u5E55\u5DF2\u65AD\u5F00\uFF0C\u8BD5\u5207\u5DF2\u4E2D\u6B62"}; // 目标屏幕已断开，试切已中止
            }
            return {true, false, phase_, AbortReason::None, activeBinding_, remainingSeconds_, {}};
        }

        // Step 3: Separate explicit save requiring exact (requestId, screenStableKey, vcpOpcode, code).
        TrialActionResult ConfirmAndSave(
            uint64_t requestId,
            std::wstring const& screenStableKey,
            uint8_t vcpOpcode,
            uint16_t code)
        {
            if ((phase_ != TrialPhase::TrialActive && phase_ != TrialPhase::AwaitingExplicitSave) ||
                !MatchesActive(requestId, screenStableKey, vcpOpcode, code))
            {
                return {false, false, phase_, abortReason_, std::nullopt, remainingSeconds_, {}};
            }
            savedPort_ = DdcPortSpec{
                activeBinding_->label,
                activeBinding_->vcpOpcode,
                activeBinding_->code,
                true,
                false,
                false
            };
            activeBinding_.reset();
            phase_ = TrialPhase::Saved;
            abortReason_ = AbortReason::None;
            remainingSeconds_ = 0;
            return {true, false, phase_, AbortReason::None, std::nullopt, 0, {}};
        }

        void Reset() noexcept
        {
            activeBinding_.reset();
            phase_ = TrialPhase::Idle;
            abortReason_ = AbortReason::None;
            remainingSeconds_ = 0;
        }

        TrialPhase Phase() const noexcept { return phase_; }
        AbortReason LastAbortReason() const noexcept { return abortReason_; }
        std::optional<TrialBinding> const& ActiveBinding() const noexcept { return activeBinding_; }
        int RemainingSeconds() const noexcept { return remainingSeconds_; }
        int DefaultTimeoutSeconds() const noexcept { return defaultTimeoutSeconds_; }
        std::optional<DdcPortSpec> const& SavedPort() const noexcept { return savedPort_; }

    private:
        bool IsInFlight() const noexcept
        {
            return phase_ == TrialPhase::AwaitingSingleScreenRiskConfirm ||
                   phase_ == TrialPhase::TrialActive ||
                   phase_ == TrialPhase::AwaitingExplicitSave;
        }

        bool MatchesActive(
            uint64_t requestId,
            std::wstring const& screenStableKey,
            uint8_t vcpOpcode,
            uint16_t code) const noexcept
        {
            if (!activeBinding_.has_value()) return false;
            return activeBinding_->requestId == requestId &&
                   activeBinding_->screenStableKey == screenStableKey &&
                   activeBinding_->vcpOpcode == vcpOpcode &&
                   activeBinding_->code == code;
        }

        int defaultTimeoutSeconds_{kDefaultTimeoutSeconds};
        uint64_t nextRequestId_{0};
        TrialPhase phase_{TrialPhase::Idle};
        AbortReason abortReason_{AbortReason::None};
        std::optional<TrialBinding> activeBinding_{};
        int remainingSeconds_{0};
        std::optional<DdcPortSpec> savedPort_{};
    };

    // D10 / D12: Distinct screen-dark causes, last-active-screen protection & CCD exit/crash cleanup.
    enum class DisplayOffReason : uint8_t
    {
        None = 0,
        SoftDisconnected,
        ZeroBrightness,
        InputSwitched
    };

    struct ScreenPowerEntry
    {
        std::wstring stableKey;
        DisplayOffReason offReason{DisplayOffReason::None};
        bool softDisconnected{false};
        bool restorePendingOnExit{false};

        bool operator==(ScreenPowerEntry const&) const = default;
    };

    class DisplayPowerRecoveryState
    {
    public:
        static bool CanSoftDisconnect(
            std::wstring const& stableKey,
            std::vector<std::wstring> const& activeScreenKeys) noexcept
        {
            if (stableKey.empty() || activeScreenKeys.size() <= 1) return false;
            return Detail::ContainsWideKey(activeScreenKeys, stableKey);
        }

        bool ApplySoftDisconnect(
            std::wstring const& stableKey,
            std::vector<std::wstring> const& activeScreenKeys)
        {
            if (!CanSoftDisconnect(stableKey, activeScreenKeys)) return false;
            auto& entry = FindOrCreate(stableKey);
            entry.softDisconnected = true;
            entry.restorePendingOnExit = true;
            entry.offReason = DisplayOffReason::SoftDisconnected;
            return true;
        }

        void SetOffReason(std::wstring const& stableKey, DisplayOffReason reason)
        {
            if (stableKey.empty()) return;
            auto& entry = FindOrCreate(stableKey);
            entry.offReason = reason;
            if (reason == DisplayOffReason::SoftDisconnected)
            {
                entry.softDisconnected = true;
                entry.restorePendingOnExit = true;
            }
            else if (reason == DisplayOffReason::None && entry.softDisconnected)
            {
                entry.softDisconnected = false;
                entry.restorePendingOnExit = false;
            }
        }

        bool RestoreScreen(std::wstring const& stableKey)
        {
            auto* entry = FindMutable(stableKey);
            if (!entry) return false;
            bool const changed = entry->softDisconnected || entry->offReason == DisplayOffReason::SoftDisconnected;
            entry->softDisconnected = false;
            entry->restorePendingOnExit = false;
            if (entry->offReason == DisplayOffReason::SoftDisconnected)
            {
                entry->offReason = DisplayOffReason::None;
            }
            return changed;
        }

        std::vector<std::wstring> PendingExitCleanupKeys() const
        {
            std::vector<std::wstring> keys;
            for (auto const& entry : entries_)
            {
                if (entry.softDisconnected && entry.restorePendingOnExit)
                {
                    keys.push_back(entry.stableKey);
                }
            }
            return keys;
        }

        // Restores all CCD soft-disconnected displays during exit / crash cleanup.
        std::vector<std::wstring> RestoreAllOnExitOrCrash()
        {
            std::vector<std::wstring> restored;
            for (auto& entry : entries_)
            {
                if (entry.softDisconnected && entry.restorePendingOnExit)
                {
                    restored.push_back(entry.stableKey);
                    entry.softDisconnected = false;
                    entry.restorePendingOnExit = false;
                    if (entry.offReason == DisplayOffReason::SoftDisconnected)
                    {
                        entry.offReason = DisplayOffReason::None;
                    }
                }
            }
            return restored;
        }

        ScreenPowerEntry const* Find(std::wstring_view stableKey) const noexcept
        {
            for (auto const& e : entries_)
            {
                if (e.stableKey == stableKey) return &e;
            }
            return nullptr;
        }

        std::vector<ScreenPowerEntry> const& Entries() const noexcept { return entries_; }

    private:
        ScreenPowerEntry* FindMutable(std::wstring_view stableKey) noexcept
        {
            for (auto& e : entries_)
            {
                if (e.stableKey == stableKey) return &e;
            }
            return nullptr;
        }

        ScreenPowerEntry& FindOrCreate(std::wstring const& stableKey)
        {
            if (auto* existing = FindMutable(stableKey)) return *existing;
            entries_.push_back(ScreenPowerEntry{stableKey});
            return entries_.back();
        }

        std::vector<ScreenPowerEntry> entries_{};
    };

    // =========================================================================
    // 4. M2 Layout Canvas, Physical Size, Identify & Calibration (L01-L09)
    // =========================================================================

    inline constexpr double kMagneticSnapThresholdMm = 12.0;

    struct CanvasRect
    {
        double x{0.0};
        double y{0.0};
        double width{0.0};
        double height{0.0};

        bool operator==(CanvasRect const&) const = default;
    };

    struct CanvasDisplayItem
    {
        std::wstring key;
        std::wstring hostId;
        std::wstring title;
        double xMm{0.0};
        double yMm{0.0};
        double widthMm{597.0};
        double heightMm{336.0};
        double logicalW{1920.0};
        double logicalH{1080.0};
        int rotationDegrees{0};
        double dpiScale{1.0};
        bool isLocal{true};
        bool isPrimary{false};
        bool isBuiltin{false};
        bool dimensionsAlreadyOriented{true};

        bool IsQuarterTurn() const noexcept
        {
            int const r = Detail::NormalizeRotationDegrees(rotationDegrees);
            return r == 90 || r == 270;
        }

        double EffectiveWidthMm() const noexcept
        {
            double const w = dimensionsAlreadyOriented ? widthMm : (IsQuarterTurn() ? heightMm : widthMm);
            return (std::max)(1.0, w);
        }

        double EffectiveHeightMm() const noexcept
        {
            double const h = dimensionsAlreadyOriented ? heightMm : (IsQuarterTurn() ? widthMm : heightMm);
            return (std::max)(1.0, h);
        }

        static CanvasDisplayItem FromUnifiedDisplay(TrayProtocol::UnifiedDisplayItem const& src, double dpiScale = 1.0)
        {
            CanvasDisplayItem item{};
            item.key = Detail::AsciiToWide(src.displayKey, std::size(src.displayKey));
            item.hostId = Detail::AsciiToWide(src.hostId, std::size(src.hostId));
            item.title = UITransition::Text(src.title);
            item.xMm = src.xMm;
            item.yMm = src.yMm;
            item.widthMm = src.widthMm;
            item.heightMm = src.heightMm;
            item.logicalW = src.logicalW;
            item.logicalH = src.logicalH;
            item.rotationDegrees = Detail::NormalizeRotationDegrees(src.rotationDegrees);
            item.dpiScale = (std::max)(0.5, dpiScale);
            item.isLocal = src.isLocal;
            item.isPrimary = src.isPrimary;
            item.isBuiltin = src.isBuiltin;
            item.dimensionsAlreadyOriented = true;
            return item;
        }

        bool operator==(CanvasDisplayItem const&) const = default;
    };

    struct ProjectedDisplay
    {
        std::wstring key;
        std::wstring title;
        CanvasRect rect{};
        bool isLocal{true};
        bool isPrimary{false};
        bool isRotated{false};
        double dpiScale{1.0};

        bool operator==(ProjectedDisplay const&) const = default;
    };

    struct CanvasProjection
    {
        double scale{1.0}; // Uniform px/mm scale across all displays.
        double offsetX{0.0};
        double offsetY{0.0};
        std::vector<ProjectedDisplay> displays;

        bool isEmpty() const noexcept { return displays.empty(); }
    };

    class LayoutCanvasEngine
    {
    public:
        explicit LayoutCanvasEngine(bool readOnly = false) noexcept
            : readOnly_(readOnly)
        {
        }

        bool IsReadOnly() const noexcept { return readOnly_; }
        void SetReadOnly(bool readOnly) noexcept
        {
            readOnly_ = readOnly;
            if (readOnly_ && isDragging_)
            {
                CancelDrag();
            }
        }

        void SetDisplays(std::vector<CanvasDisplayItem> items)
        {
            isDragging_ = false;
            draggingKey_.reset();
            draggingIndex_.reset();
            preDragDisplays_.clear();
            displays_ = std::move(items);
        }

        std::vector<CanvasDisplayItem> const& Displays() const noexcept { return displays_; }

        CanvasDisplayItem const* FindDisplay(std::wstring_view key) const noexcept
        {
            for (auto const& d : displays_)
            {
                if (d.key == key) return &d;
            }
            return nullptr;
        }

        static bool Overlaps(CanvasDisplayItem const& a, CanvasDisplayItem const& b, double epsilonMm = 0.01) noexcept
        {
            double const ox = (std::min)(a.xMm + a.EffectiveWidthMm(), b.xMm + b.EffectiveWidthMm()) -
                              (std::max)(a.xMm, b.xMm);
            double const oy = (std::min)(a.yMm + a.EffectiveHeightMm(), b.yMm + b.EffectiveHeightMm()) -
                              (std::max)(a.yMm, b.yMm);
            return ox > epsilonMm && oy > epsilonMm;
        }

        CanvasProjection Project(double canvasWidth, double canvasHeight, double padding = 16.0) const
        {
            CanvasProjection proj{};
            if (displays_.empty() || canvasWidth <= 0.0 || canvasHeight <= 0.0)
            {
                return proj;
            }

            double minX = displays_[0].xMm;
            double minY = displays_[0].yMm;
            double maxX = displays_[0].xMm + displays_[0].EffectiveWidthMm();
            double maxY = displays_[0].yMm + displays_[0].EffectiveHeightMm();

            for (size_t i = 1; i < displays_.size(); ++i)
            {
                auto const& d = displays_[i];
                minX = (std::min)(minX, d.xMm);
                minY = (std::min)(minY, d.yMm);
                maxX = (std::max)(maxX, d.xMm + d.EffectiveWidthMm());
                maxY = (std::max)(maxY, d.yMm + d.EffectiveHeightMm());
            }

            double const totalW = (std::max)(1.0, maxX - minX);
            double const totalH = (std::max)(1.0, maxY - minY);
            double const safePad = (std::max)(0.0, padding);
            double const availW = (std::max)(1.0, canvasWidth - safePad * 2.0);
            double const availH = (std::max)(1.0, canvasHeight - safePad * 2.0);

            proj.scale = (std::min)(availW / totalW, availH / totalH);
            proj.offsetX = safePad + (availW - totalW * proj.scale) * 0.5 - minX * proj.scale;
            proj.offsetY = safePad + (availH - totalH * proj.scale) * 0.5 - minY * proj.scale;

            proj.displays.reserve(displays_.size());
            for (auto const& d : displays_)
            {
                proj.displays.push_back(ProjectedDisplay{
                    d.key,
                    d.title,
                    CanvasRect{
                        d.xMm * proj.scale + proj.offsetX,
                        d.yMm * proj.scale + proj.offsetY,
                        d.EffectiveWidthMm() * proj.scale,
                        d.EffectiveHeightMm() * proj.scale
                    },
                    d.isLocal,
                    d.isPrimary,
                    d.IsQuarterTurn(),
                    d.dpiScale
                });
            }
            return proj;
        }

        bool BeginDrag(std::wstring const& displayKey)
        {
            if (readOnly_ || isDragging_) return false;
            auto const idx = FindIndex(displayKey);
            if (!idx.has_value()) return false;
            preDragDisplays_ = displays_;
            draggingIndex_ = *idx;
            draggingKey_ = displayKey;
            dragStartX_ = displays_[*idx].xMm;
            dragStartY_ = displays_[*idx].yMm;
            isDragging_ = true;
            return true;
        }

        bool PreviewDrag(double dxMm, double dyMm, double snapThresholdMm = kMagneticSnapThresholdMm)
        {
            if (readOnly_ || !isDragging_ || !draggingIndex_.has_value()) return false;
            auto& active = displays_[*draggingIndex_];
            double candidateX = dragStartX_ + dxMm;
            double candidateY = dragStartY_ + dyMm;
            ApplyMagneticSnap(*draggingIndex_, candidateX, candidateY, snapThresholdMm);
            active.xMm = candidateX;
            active.yMm = candidateY;
            return true;
        }

        bool KeyboardNudge(std::wstring const& displayKey, double dxMm, double dyMm, double stepMm = 1.0)
        {
            if (readOnly_ || isDragging_) return false;
            auto const idx = FindIndex(displayKey);
            if (!idx.has_value()) return false;
            displays_[*idx].xMm += dxMm * stepMm;
            displays_[*idx].yMm += dyMm * stepMm;
            ResolveOverlaps(*idx);
            return true;
        }

        bool CommitDrag()
        {
            if (readOnly_ || !isDragging_ || !draggingIndex_.has_value()) return false;
            ResolveOverlaps(*draggingIndex_);
            isDragging_ = false;
            draggingKey_.reset();
            draggingIndex_.reset();
            preDragDisplays_.clear();
            return true;
        }

        bool CancelDrag()
        {
            if (!isDragging_) return false;
            displays_ = std::move(preDragDisplays_);
            preDragDisplays_.clear();
            isDragging_ = false;
            draggingKey_.reset();
            draggingIndex_.reset();
            return true;
        }

        bool IsDragging() const noexcept { return isDragging_; }
        std::optional<std::wstring> const& DraggingKey() const noexcept { return draggingKey_; }

    private:
        std::optional<size_t> FindIndex(std::wstring_view key) const noexcept
        {
            for (size_t i = 0; i < displays_.size(); ++i)
            {
                if (displays_[i].key == key) return i;
            }
            return std::nullopt;
        }

        void ApplyMagneticSnap(size_t activeIdx, double& x, double& y, double threshold) const noexcept
        {
            if (threshold <= 0.0) return;
            double const w = displays_[activeIdx].EffectiveWidthMm();
            double const h = displays_[activeIdx].EffectiveHeightMm();

            double bestDx = threshold + 1.0;
            double bestDy = threshold + 1.0;

            auto consider = [](double delta, double& best, double limit) noexcept {
                if (std::fabs(delta) <= limit && std::fabs(delta) < std::fabs(best))
                {
                    best = delta;
                }
            };

            for (size_t i = 0; i < displays_.size(); ++i)
            {
                if (i == activeIdx) continue;
                auto const& s = displays_[i];
                double const sw = s.EffectiveWidthMm();
                double const sh = s.EffectiveHeightMm();

                // Horizontal edge & center alignment
                consider(s.xMm - x, bestDx, threshold);
                consider((s.xMm + sw) - x, bestDx, threshold);
                consider(s.xMm - (x + w), bestDx, threshold);
                consider((s.xMm + sw) - (x + w), bestDx, threshold);
                consider((s.xMm + sw * 0.5) - (x + w * 0.5), bestDx, threshold);

                // Vertical edge & center alignment
                consider(s.yMm - y, bestDy, threshold);
                consider((s.yMm + sh) - y, bestDy, threshold);
                consider(s.yMm - (y + h), bestDy, threshold);
                consider((s.yMm + sh) - (y + h), bestDy, threshold);
                consider((s.yMm + sh * 0.5) - (y + h * 0.5), bestDy, threshold);
            }

            if (std::fabs(bestDx) <= threshold) x += bestDx;
            if (std::fabs(bestDy) <= threshold) y += bestDy;
        }

        void ResolveOverlaps(size_t activeIdx) noexcept
        {
            if (displays_.size() <= 1) return;
            auto& active = displays_[activeIdx];
            double const aw = active.EffectiveWidthMm();
            double const ah = active.EffectiveHeightMm();

            size_t const maxPasses = displays_.size() * 4;
            bool resolved = false;
            for (size_t pass = 0; pass < maxPasses; ++pass)
            {
                bool anyOverlap = false;
                for (size_t i = 0; i < displays_.size(); ++i)
                {
                    if (i == activeIdx) continue;
                    auto const& s = displays_[i];
                    if (!Overlaps(active, s)) continue;
                    anyOverlap = true;
                    double const sw = s.EffectiveWidthMm();
                    double const sh = s.EffectiveHeightMm();

                    std::array<std::pair<double, double>, 4> const candidates = {{
                        {s.xMm - aw - active.xMm, 0.0},
                        {(s.xMm + sw) - active.xMm, 0.0},
                        {0.0, s.yMm - ah - active.yMm},
                        {0.0, (s.yMm + sh) - active.yMm}
                    }};

                    size_t bestIdx = 0;
                    double bestDist = std::fabs(candidates[0].first) + std::fabs(candidates[0].second);
                    for (size_t c = 1; c < candidates.size(); ++c)
                    {
                        double const dist = std::fabs(candidates[c].first) + std::fabs(candidates[c].second);
                        if (dist < bestDist)
                        {
                            bestDist = dist;
                            bestIdx = c;
                        }
                    }
                    active.xMm += candidates[bestIdx].first;
                    active.yMm += candidates[bestIdx].second;
                }
                if (!anyOverlap)
                {
                    resolved = true;
                    break;
                }
            }

            if (!resolved)
            {
                double maxRight = displays_[activeIdx == 0 ? 1 : 0].xMm;
                for (size_t i = 0; i < displays_.size(); ++i)
                {
                    if (i == activeIdx) continue;
                    maxRight = (std::max)(maxRight, displays_[i].xMm + displays_[i].EffectiveWidthMm());
                }
                active.xMm = maxRight;
            }
        }

        bool readOnly_{false};
        std::vector<CanvasDisplayItem> displays_{};
        bool isDragging_{false};
        std::optional<size_t> draggingIndex_{};
        std::optional<std::wstring> draggingKey_{};
        double dragStartX_{0.0};
        double dragStartY_{0.0};
        std::vector<CanvasDisplayItem> preDragDisplays_{};
    };

    // L03 / L04: Physical diagonal validation & independent local seam warp state.
    struct PhysicalSizeResult
    {
        bool valid{false};
        bool isManualOverride{false};
        double diagonalInches{0.0};
        double orientedWidthMm{0.0};
        double orientedHeightMm{0.0};
        std::wstring message;

        bool operator==(PhysicalSizeResult const&) const = default;
    };

    struct PhysicalSizeValidator
    {
        static constexpr double kMinDiagonalInches = 5.0;
        static constexpr double kMaxDiagonalInches = 200.0;
        static constexpr double kMmPerInch = 25.4;

        static PhysicalSizeResult ValidateAndApplyDiagonal(
            double diagonalInches,
            double pixelWidth,
            double pixelHeight,
            int rotationDegrees = 0,
            bool pixelsAlreadyOriented = true)
        {
            if (!std::isfinite(diagonalInches) || diagonalInches < kMinDiagonalInches || diagonalInches > kMaxDiagonalInches)
            {
                return {false, false, 0.0, 0.0, 0.0,
                        L"\u5BF9\u89D2\u7EBF\u5C3A\u5BF8\u987B\u5728 5.0-200.0 \u82F1\u5BF8\u4E4B\u95F4"}; // 对角线尺寸须在 5.0-200.0 英寸之间
            }
            if (!std::isfinite(pixelWidth) || !std::isfinite(pixelHeight) || pixelWidth <= 0.0 || pixelHeight <= 0.0)
            {
                return {false, false, 0.0, 0.0, 0.0,
                        L"\u5206\u8FA8\u7387\u5C3A\u5BF8\u65E0\u6548"}; // 分辨率尺寸无效
            }

            int const rot = Detail::NormalizeRotationDegrees(rotationDegrees);
            bool const swapAxes = !pixelsAlreadyOriented && (rot == 90 || rot == 270);
            double const effW = swapAxes ? pixelHeight : pixelWidth;
            double const effH = swapAxes ? pixelWidth : pixelHeight;
            double const diagPx = std::hypot(effW, effH);
            double const diagMm = diagonalInches * kMmPerInch;
            return {true, true, diagonalInches, diagMm * (effW / diagPx), diagMm * (effH / diagPx), {}};
        }

        static PhysicalSizeResult RestoreEdid(double edidOrientedWidthMm, double edidOrientedHeightMm)
        {
            if (!std::isfinite(edidOrientedWidthMm) || !std::isfinite(edidOrientedHeightMm) ||
                edidOrientedWidthMm <= 0.0 || edidOrientedHeightMm <= 0.0)
            {
                return {false, false, 0.0, 0.0, 0.0,
                        L"EDID \u7269\u7406\u5C3A\u5BF8\u4E0D\u53EF\u7528"}; // EDID 物理尺寸不可用
            }
            double const diagInches = std::hypot(edidOrientedWidthMm, edidOrientedHeightMm) / kMmPerInch;
            return {true, false, diagInches, edidOrientedWidthMm, edidOrientedHeightMm, {}};
        }
    };

    struct LocalSeamWarpState
    {
        bool enabled{false};
        bool recommended{false};
        double ppiDeltaPercent{0.0};
        bool remoteKvmEnabled{false}; // L04: strictly decoupled from local seam warp toggle.

        static double ComputePpiDeltaPercent(double ppiA, double ppiB) noexcept
        {
            if (!std::isfinite(ppiA) || !std::isfinite(ppiB) || ppiA <= 0.0 || ppiB <= 0.0) return 0.0;
            double const lo = (std::min)(ppiA, ppiB);
            return (std::fabs(ppiA - ppiB) / lo) * 100.0;
        }

        static bool IsRecommended(double deltaPercent, double thresholdPercent = 15.0) noexcept
        {
            return std::isfinite(deltaPercent) && deltaPercent >= thresholdPercent;
        }

        void SetEnabled(bool value) noexcept { enabled = value; }
        void SetRemoteKvmEnabled(bool value) noexcept { remoteKvmEnabled = value; } // Never alters `enabled`.
        void UpdatePpiMetrics(double ppiA, double ppiB, double thresholdPercent = 15.0) noexcept
        {
            ppiDeltaPercent = ComputePpiDeltaPercent(ppiA, ppiB);
            recommended = IsRecommended(ppiDeltaPercent, thresholdPercent);
        }

        bool operator==(LocalSeamWarpState const&) const = default;
    };

    // L05: Screen identify click-through overlay descriptors matching selector titles/indices.
    struct IdentifyOverlayDescriptor
    {
        std::wstring displayKey;
        std::wstring title;
        int selectorIndex{0};
        int displayNumber{1};
        bool isPortrait{false};
        bool clickThrough{true};
        CanvasRect logicalRect{};

        bool operator==(IdentifyOverlayDescriptor const&) const = default;
    };

    struct ScreenIdentifyProjection
    {
        static std::vector<IdentifyOverlayDescriptor> BuildDescriptors(
            std::vector<CanvasDisplayItem> const& displays,
            std::optional<std::wstring> const& onlyDisplayKey = std::nullopt)
        {
            std::vector<IdentifyOverlayDescriptor> out;
            for (size_t i = 0; i < displays.size(); ++i)
            {
                auto const& d = displays[i];
                if (onlyDisplayKey.has_value() && d.key != *onlyDisplayKey) continue;
                bool const portrait = d.EffectiveHeightMm() > d.EffectiveWidthMm();
                out.push_back(IdentifyOverlayDescriptor{
                    d.key,
                    d.title,
                    static_cast<int>(i),
                    static_cast<int>(i + 1),
                    portrait,
                    true, // Hard invariant: always click-through.
                    CanvasRect{0.0, 0.0, (std::max)(1.0, d.logicalW), (std::max)(1.0, d.logicalH)}
                });
            }
            return out;
        }
    };

    // L06 / L07 / L08 (T05): Calibration entry gate & single-Esc draft-only cancel model.
    enum class CalibrationAvailability : uint8_t
    {
        InsufficientScreens = 0,
        Ready,
        LocalActive,
        PeerOccupied
    };

    struct CalibrationEntryState
    {
        CalibrationAvailability availability{CalibrationAvailability::InsufficientScreens};
        int totalActiveScreenCount{0};

        bool canStart() const noexcept { return availability == CalibrationAvailability::Ready; }
        bool canFinish() const noexcept { return availability == CalibrationAvailability::LocalActive; }

        static CalibrationEntryState Resolve(
            int totalActiveScreenCount,
            bool localSessionActive,
            bool peerSessionOccupied) noexcept
        {
            CalibrationAvailability avail = CalibrationAvailability::InsufficientScreens;
            if (localSessionActive)
            {
                avail = CalibrationAvailability::LocalActive;
            }
            else if (peerSessionOccupied)
            {
                avail = CalibrationAvailability::PeerOccupied;
            }
            else if (totalActiveScreenCount >= 2)
            {
                avail = CalibrationAvailability::Ready;
            }
            return CalibrationEntryState{avail, (std::max)(0, totalActiveScreenCount)};
        }

        bool operator==(CalibrationEntryState const&) const = default;
    };

    enum class CalibrationInterruptReason : uint8_t
    {
        None = 0,
        SingleEscape,
        Hotplug,
        PeerDisconnect,
        TripleEscape,
        SystemSuspend
    };

    struct SeamPosition
    {
        std::wstring seamKey;
        double offsetMm{0.0};

        bool operator==(SeamPosition const&) const = default;
    };

    class CalibrationSessionModel
    {
    public:
        bool TryStart(
            int totalActiveScreenCount,
            bool peerSessionOccupied,
            std::vector<SeamPosition> initialCommitted = {})
        {
            auto const entry = CalibrationEntryState::Resolve(totalActiveScreenCount, active_, peerSessionOccupied);
            if (!entry.canStart()) return false;
            active_ = true;
            capturingPointer_ = false;
            committed_ = std::move(initialCommitted);
            draft_.reset();
            lastInterrupt_ = CalibrationInterruptReason::None;
            return true;
        }

        bool BeginSeamDrag(std::wstring seamKey, double initialOffsetMm)
        {
            if (!active_ || seamKey.empty()) return false;
            draft_ = SeamPosition{std::move(seamKey), initialOffsetMm};
            capturingPointer_ = true;
            return true;
        }

        bool UpdateSeamDraft(double offsetMm)
        {
            if (!active_ || !draft_.has_value()) return false;
            draft_->offsetMm = offsetMm;
            return true;
        }

        bool CommitSeamDrag()
        {
            if (!active_ || !draft_.has_value()) return false;
            UpsertCommitted(*draft_);
            draft_.reset();
            capturingPointer_ = false;
            return true;
        }

        // L08 / T05 hard invariant: discards ONLY uncommitted draft, preserves ALL committed
        // seam positions, releases pointer capture, and exits calibration.
        bool HandleSingleEscape() noexcept
        {
            return HandleInterrupt(CalibrationInterruptReason::SingleEscape);
        }

        bool HandleInterrupt(CalibrationInterruptReason reason) noexcept
        {
            if (!active_) return false;
            draft_.reset();
            capturingPointer_ = false;
            active_ = false;
            lastInterrupt_ = reason;
            return true;
        }

        bool FinishSession() noexcept
        {
            if (!active_) return false;
            draft_.reset();
            capturingPointer_ = false;
            active_ = false;
            lastInterrupt_ = CalibrationInterruptReason::None;
            return true;
        }

        bool IsActive() const noexcept { return active_; }
        bool IsCapturingPointer() const noexcept { return capturingPointer_; }
        std::vector<SeamPosition> const& CommittedPositions() const noexcept { return committed_; }
        std::optional<SeamPosition> const& DraftPosition() const noexcept { return draft_; }
        CalibrationInterruptReason LastInterruptReason() const noexcept { return lastInterrupt_; }

        std::optional<double> FindCommitted(std::wstring_view seamKey) const noexcept
        {
            for (auto const& pos : committed_)
            {
                if (pos.seamKey == seamKey) return pos.offsetMm;
            }
            return std::nullopt;
        }

    private:
        void UpsertCommitted(SeamPosition const& value)
        {
            for (auto& existing : committed_)
            {
                if (existing.seamKey == value.seamKey)
                {
                    existing.offsetMm = value.offsetMm;
                    return;
                }
            }
            committed_.push_back(value);
        }

        bool active_{false};
        bool capturingPointer_{false};
        std::vector<SeamPosition> committed_{};
        std::optional<SeamPosition> draft_{};
        CalibrationInterruptReason lastInterrupt_{CalibrationInterruptReason::None};
    };
} // namespace UIP4DisplayLayout
