#pragma once

// Pure C++20 header-only P4c M6 (Audio) & M7 (System / Settings / Updates / Diagnostics)
// models, deterministic state machines, and validators for MiDisplay (Windows & cross-platform test host).
// ZERO <windows.h>, ZERO WinRT/WinUI/XAML, ZERO wcscpy_s.
// Compiles cleanly under:
//   - Clang: clang++ -std=c++20 -Wall -Wextra -Werror -I windows
//   - MSVC:  /std:c++20 /EHsc /permissive- /utf-8 /W4

#include "BrightnessScreenOff.h"
#include "HotkeyConfig.h"
#include "TrayProtocol.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace UIP4AudioSettings
{
    // =========================================================================
    // 0. Platform Constants & Pure Cross-Platform Text Helpers
    // =========================================================================

    inline constexpr double kHorizontalDragThresholdDip = 4.0;
    inline constexpr uint32_t kSoftKvmModCtrl = 0x01u;
    inline constexpr uint32_t kSoftKvmModAlt = 0x02u;
    inline constexpr uint32_t kSoftKvmModShift = 0x04u;
    inline constexpr uint32_t kSoftKvmModWin = 0x08u;

    inline constexpr std::wstring_view kFallbackReleasesUrl =
        L"https://github.com/mokeryes/MiDisplay/releases";

    namespace Detail
    {
        inline void AppendCodePoint(std::wstring& out, uint32_t cp)
        {
            if (cp <= 0xFFFFu)
            {
                out.push_back(static_cast<wchar_t>(cp));
                return;
            }
            if constexpr (sizeof(wchar_t) == 2)
            {
                uint32_t const adjusted = cp - 0x10000u;
                out.push_back(static_cast<wchar_t>(0xD800u + ((adjusted >> 10) & 0x3FFu)));
                out.push_back(static_cast<wchar_t>(0xDC00u + (adjusted & 0x3FFu)));
            }
            else
            {
                out.push_back(static_cast<wchar_t>(cp));
            }
        }

        inline std::string AsciiFromBuffer(char const* data, size_t maxLen)
        {
            if (!data || maxLen == 0) return {};
            size_t len = 0;
            while (len < maxLen && data[len] != '\0') ++len;
            return std::string(data, len);
        }

        template <size_t N>
        inline std::string StringFromBuffer(char const (&buf)[N])
        {
            return AsciiFromBuffer(buf, N);
        }

        template <size_t N>
        inline std::wstring WideFromBuffer(wchar_t const (&buf)[N])
        {
            auto const end = std::find(buf, buf + N, L'\0');
            return std::wstring(buf, end);
        }

        inline std::wstring Utf8ToWide(std::string_view input)
        {
            std::wstring out;
            out.reserve(input.size());
            size_t i = 0;
            while (i < input.size())
            {
                uint8_t const b0 = static_cast<uint8_t>(input[i]);
                if (b0 < 0x80u)
                {
                    out.push_back(static_cast<wchar_t>(b0));
                    ++i;
                }
                else if ((b0 & 0xE0u) == 0xC0u && i + 1 < input.size())
                {
                    uint8_t const b1 = static_cast<uint8_t>(input[i + 1]);
                    if ((b1 & 0xC0u) == 0x80u)
                    {
                        AppendCodePoint(out, ((static_cast<uint32_t>(b0 & 0x1Fu)) << 6) | (b1 & 0x3Fu));
                        i += 2;
                    }
                    else
                    {
                        out.push_back(L'\uFFFD');
                        ++i;
                    }
                }
                else if ((b0 & 0xF0u) == 0xE0u && i + 2 < input.size())
                {
                    uint8_t const b1 = static_cast<uint8_t>(input[i + 1]);
                    uint8_t const b2 = static_cast<uint8_t>(input[i + 2]);
                    if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u)
                    {
                        uint32_t const cp = (static_cast<uint32_t>(b0 & 0x0Fu) << 12) |
                                            (static_cast<uint32_t>(b1 & 0x3Fu) << 6) |
                                            static_cast<uint32_t>(b2 & 0x3Fu);
                        AppendCodePoint(out, cp);
                        i += 3;
                    }
                    else
                    {
                        out.push_back(L'\uFFFD');
                        ++i;
                    }
                }
                else if ((b0 & 0xF8u) == 0xF0u && i + 3 < input.size())
                {
                    uint8_t const b1 = static_cast<uint8_t>(input[i + 1]);
                    uint8_t const b2 = static_cast<uint8_t>(input[i + 2]);
                    uint8_t const b3 = static_cast<uint8_t>(input[i + 3]);
                    if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u && (b3 & 0xC0u) == 0x80u)
                    {
                        uint32_t const cp = (static_cast<uint32_t>(b0 & 0x07u) << 18) |
                                            (static_cast<uint32_t>(b1 & 0x3Fu) << 12) |
                                            (static_cast<uint32_t>(b2 & 0x3Fu) << 6) |
                                            static_cast<uint32_t>(b3 & 0x3Fu);
                        AppendCodePoint(out, cp);
                        i += 4;
                    }
                    else
                    {
                        out.push_back(L'\uFFFD');
                        ++i;
                    }
                }
                else
                {
                    out.push_back(L'\uFFFD');
                    ++i;
                }
            }
            return out;
        }

        template <size_t N>
        inline bool CopyBoundedAscii(char (&dst)[N], std::string_view src) noexcept
        {
            if (src.empty() || src.size() >= N) return false;
            if (src.find('\0') != std::string_view::npos) return false;
            std::memcpy(dst, src.data(), src.size());
            dst[src.size()] = '\0';
            return true;
        }

        inline constexpr int ClampPercent(int value) noexcept
        {
            return (value < 0) ? 0 : ((value > 100) ? 100 : value);
        }

        inline constexpr bool IsSystemReservedHotkeyMod(uint32_t mods, uint32_t vk) noexcept
        {
            uint32_t const m = mods & Hotkeys::kAllowedModifiersMask;
            // Alt+F4, Alt+Tab, Alt+Shift+Tab, Alt+Esc
            if (m == Hotkeys::kModAlt &&
                (vk == Hotkeys::kVkF1 + 3u || vk == Hotkeys::kVkTab || vk == Hotkeys::kVkEscape))
            {
                return true;
            }
            if (m == (Hotkeys::kModAlt | Hotkeys::kModShift) && vk == Hotkeys::kVkTab)
            {
                return true;
            }
            // Ctrl+Alt+Del, Ctrl+Shift+Esc, Ctrl+Esc
            if (m == (Hotkeys::kModControl | Hotkeys::kModAlt) && vk == Hotkeys::kVkDelete)
            {
                return true;
            }
            if (m == (Hotkeys::kModControl | Hotkeys::kModShift) && vk == Hotkeys::kVkEscape)
            {
                return true;
            }
            if (m == Hotkeys::kModControl && vk == Hotkeys::kVkEscape)
            {
                return true;
            }
            // Win+L, Win+D, Win+R, Win+Tab, Win+Space
            if (m == Hotkeys::kModWin &&
                (vk == 'L' || vk == 'D' || vk == 'R' || vk == Hotkeys::kVkTab || vk == Hotkeys::kVkSpace))
            {
                return true;
            }
            return false;
        }

        inline bool EqualRectPod(RECT const& a, RECT const& b) noexcept
        {
            return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
        }
    } // namespace Detail

    // Convert SoftKvmProtocol modifier bits (0x01=Ctrl, 0x02=Alt, 0x04=Shift, 0x08=Win)
    // to Win32 RegisterHotKey / Hotkeys modifier bits (0x01=Alt, 0x02=Ctrl, 0x04=Shift, 0x08=Win).
    inline constexpr uint32_t ConvertSoftKvmModToHotkeyMod(uint32_t softKvmMod) noexcept
    {
        uint32_t out = 0u;
        if ((softKvmMod & kSoftKvmModCtrl) != 0u) out |= Hotkeys::kModControl;
        if ((softKvmMod & kSoftKvmModAlt) != 0u) out |= Hotkeys::kModAlt;
        if ((softKvmMod & kSoftKvmModShift) != 0u) out |= Hotkeys::kModShift;
        if ((softKvmMod & kSoftKvmModWin) != 0u) out |= Hotkeys::kModWin;
        return out;
    }

    // =========================================================================
    // A. M6 Audio Routing & Mixer Models (Audio-01..Audio-09, A01-A15, D14)
    // =========================================================================

    // Audio-01 (A01 <-> D05 mutual exclusion): hiding the audio mixer card
    // restores the hardware DDC volume slider in Display-02 and NEVER stops audio.
    enum class QuickAudioTabState : uint8_t
    {
        HiddenCardRecovery = 0,
        NoDevices,
        ActiveDeck
    };

    struct AudioDeckVisibilityPolicy
    {
        static constexpr bool ShouldShowDisplayHardwareVolume(
            bool showAudioMixerInPanel,
            bool monitorSupportsAudio) noexcept
        {
            return !showAudioMixerInPanel && monitorSupportsAudio;
        }

        static constexpr bool HidingCardStopsAudio() noexcept
        {
            return false;
        }

        static constexpr QuickAudioTabState ResolveQuickAudioTabState(
            bool showAudioMixerInPanel,
            int onlineOutputCount) noexcept
        {
            if (!showAudioMixerInPanel) return QuickAudioTabState::HiddenCardRecovery;
            if (onlineOutputCount <= 0) return QuickAudioTabState::NoDevices;
            return QuickAudioTabState::ActiveDeck;
        }

        static QuickAudioTabState ResolveQuickAudioTabState(TrayProtocol::Snapshot const& snap) noexcept
        {
            int onlineOutputs = 0;
            int const count = std::clamp(snap.audioOutputCount, 0, TrayProtocol::MaxAudioOutputs);
            for (int i = 0; i < count; ++i)
            {
                auto const& out = snap.audioOutputs[i];
                if (out.online && !out.suspendedByDisconnect && out.globalId[0] != '\0')
                {
                    ++onlineOutputs;
                }
            }
            return ResolveQuickAudioTabState(snap.showAudioMixerInPanel, onlineOutputs);
        }
    };

    // Audio-03: 4 DIP horizontal drag gesture state machine (COMPONENTS.md §4.2 / §4.3).
    // - < 4.0 DIP release -> ToggleMute
    // - >= 4.0 DIP enters Dragging; even dragging back to start and releasing NEVER emits ToggleMute
    // - Cancel() / OnCaptureLost() -> resets Idle and returns Cancelled (never emits ToggleMute)
    // - Scroll wheel is strictly disabled on mixer tiles
    class AudioMixerGestureMachine
    {
    public:
        static constexpr double kHorizontalDragThresholdDip = UIP4AudioSettings::kHorizontalDragThresholdDip;

        enum class Phase : uint8_t
        {
            Idle = 0,
            Pressing,
            Dragging
        };

        enum class Outcome : uint8_t
        {
            None = 0,
            StartedDrag,
            UpdatedDrag,
            EndedDrag,
            ToggleMute,
            Cancelled
        };

        static constexpr bool AllowsScrollWheel() noexcept { return false; }

        static constexpr int ComputeDraggedVolume(
            int startVolume,
            double dxDip,
            double trackWidthDip) noexcept
        {
            int const base = Detail::ClampPercent(startVolume);
            if (!(trackWidthDip > 0.0)) return base;
            double const deltaPct = (dxDip / trackWidthDip) * 100.0;
            return Detail::ClampPercent(static_cast<int>(std::lround(static_cast<double>(base) + deltaPct)));
        }

        bool Begin(
            uint32_t pointerId,
            std::string targetId,
            double startXDip,
            double startYDip,
            int startVolume)
        {
            if (phase_ != Phase::Idle || targetId.empty()) return false;
            phase_ = Phase::Pressing;
            pointerId_ = pointerId;
            targetId_ = std::move(targetId);
            startXDip_ = startXDip;
            startYDip_ = startYDip;
            currentXDip_ = startXDip;
            startVolume_ = Detail::ClampPercent(startVolume);
            currentVolume_ = startVolume_;
            hasCrossedThreshold_ = false;
            return true;
        }

        Outcome Move(
            uint32_t pointerId,
            double currentXDip,
            double /*currentYDip*/,
            double trackWidthDip = 100.0) noexcept
        {
            if (phase_ == Phase::Idle || pointerId != pointerId_) return Outcome::None;
            currentXDip_ = currentXDip;
            double const dx = currentXDip - startXDip_;

            if (phase_ == Phase::Pressing)
            {
                if (std::fabs(dx) < kHorizontalDragThresholdDip)
                {
                    return Outcome::None;
                }
                phase_ = Phase::Dragging;
                hasCrossedThreshold_ = true;
                currentVolume_ = ComputeDraggedVolume(startVolume_, dx, trackWidthDip);
                return Outcome::StartedDrag;
            }

            currentVolume_ = ComputeDraggedVolume(startVolume_, dx, trackWidthDip);
            return Outcome::UpdatedDrag;
        }

        Outcome Release(uint32_t pointerId) noexcept
        {
            if (phase_ == Phase::Idle || pointerId != pointerId_) return Outcome::None;
            bool const wasDrag = (phase_ == Phase::Dragging) || hasCrossedThreshold_;
            Reset();
            return wasDrag ? Outcome::EndedDrag : Outcome::ToggleMute;
        }

        Outcome Cancel() noexcept
        {
            if (phase_ == Phase::Idle) return Outcome::None;
            Reset();
            return Outcome::Cancelled;
        }

        Outcome OnCaptureLost() noexcept
        {
            return Cancel();
        }

        constexpr bool ShouldDeferDestructiveRebuild() const noexcept
        {
            return phase_ == Phase::Pressing || phase_ == Phase::Dragging;
        }

        constexpr Phase CurrentPhase() const noexcept { return phase_; }
        constexpr uint32_t ActivePointerId() const noexcept { return pointerId_; }
        std::string const& TargetId() const noexcept { return targetId_; }
        constexpr int StartVolume() const noexcept { return startVolume_; }
        constexpr int CurrentVolume() const noexcept { return currentVolume_; }
        constexpr bool HasCrossedThreshold() const noexcept { return hasCrossedThreshold_; }
        constexpr double LastXDip() const noexcept { return currentXDip_; }

    private:
        void Reset() noexcept
        {
            phase_ = Phase::Idle;
            pointerId_ = 0;
            targetId_.clear();
            startXDip_ = 0.0;
            startYDip_ = 0.0;
            currentXDip_ = 0.0;
            startVolume_ = 0;
            currentVolume_ = 0;
            hasCrossedThreshold_ = false;
        }

        Phase phase_{Phase::Idle};
        uint32_t pointerId_{0};
        std::string targetId_{};
        double startXDip_{0.0};
        double startYDip_{0.0};
        double currentXDip_{0.0};
        int startVolume_{0};
        int currentVolume_{0};
        bool hasCrossedThreshold_{false};
    };

    // Audio volume object taxonomy (A08 / A09 / A10 / D05)
    enum class AudioVolumeKind : uint8_t
    {
        MasterOutput = 0,
        MonitorHardwareDdc,
        HostSourceRatio,
        OutputDeviceVolume,
        MicrophoneGain,
        EffectiveOutputLevelReadOnly
    };

    inline constexpr bool IsWritable(AudioVolumeKind kind) noexcept
    {
        return kind != AudioVolumeKind::EffectiveOutputLevelReadOnly;
    }

    inline constexpr bool AllowsScrollWheel(AudioVolumeKind kind) noexcept
    {
        return kind == AudioVolumeKind::MonitorHardwareDdc;
    }

    inline constexpr std::wstring_view AudioVolumeKindLabel(AudioVolumeKind kind) noexcept
    {
        switch (kind)
        {
        case AudioVolumeKind::MasterOutput:
            return L"\u4E3B\u8F93\u51FA\u97F3\u91CF"; // 主输出音量
        case AudioVolumeKind::MonitorHardwareDdc:
            return L"\u663E\u793A\u5668\u786C\u4EF6\u97F3\u91CF"; // 显示器硬件音量
        case AudioVolumeKind::HostSourceRatio:
            return L"\u4E3B\u673A\u97F3\u6E90\u6BD4\u4F8B"; // 主机音源比例
        case AudioVolumeKind::OutputDeviceVolume:
            return L"\u8F93\u51FA\u8BBE\u5907\u97F3\u91CF"; // 输出设备音量
        case AudioVolumeKind::MicrophoneGain:
            return L"\u9EA6\u514B\u98CE\u8F93\u5165\u589E\u76CA"; // 麦克风输入增益
        case AudioVolumeKind::EffectiveOutputLevelReadOnly:
            return L"\u5B9E\u9645\u8F93\u51FA\u7535\u5E73\uFF08\u53EA\u8BFB\uFF09"; // 实际输出电平（只读）
        }
        return L"\u672A\u77E5";
    }

    // Audio-02 view mode & independent theme boundary
    enum class AudioViewMode : uint8_t
    {
        Tape = 0,
        Matrix = 1,
        Dial = 2
    };

    inline constexpr AudioViewMode FromProtocolViewMode(TrayProtocol::AudioRouterViewMode mode) noexcept
    {
        switch (mode)
        {
        case TrayProtocol::AudioRouterViewMode::Matrix: return AudioViewMode::Matrix;
        case TrayProtocol::AudioRouterViewMode::Dial:   return AudioViewMode::Dial;
        case TrayProtocol::AudioRouterViewMode::Tape:   return AudioViewMode::Tape;
        }
        return AudioViewMode::Tape;
    }

    inline constexpr TrayProtocol::AudioRouterViewMode ToProtocolViewMode(AudioViewMode mode) noexcept
    {
        switch (mode)
        {
        case AudioViewMode::Matrix: return TrayProtocol::AudioRouterViewMode::Matrix;
        case AudioViewMode::Dial:   return TrayProtocol::AudioRouterViewMode::Dial;
        case AudioViewMode::Tape:   return TrayProtocol::AudioRouterViewMode::Tape;
        }
        return TrayProtocol::AudioRouterViewMode::Tape;
    }

    struct ViewModeSwitchPlan
    {
        AudioViewMode fromMode{AudioViewMode::Tape};
        AudioViewMode toMode{AudioViewMode::Tape};
        bool emitsRoutingMutations{false};
        bool emitsVolumeOrMuteMutations{false};
        bool rebuildsAudioSession{false};
        bool couplesToGlobalTheme{false};
        std::string preservedFocusedOutputId{};

        static ViewModeSwitchPlan Plan(
            AudioViewMode from,
            AudioViewMode to,
            std::string focusedOutputId = {})
        {
            ViewModeSwitchPlan plan{};
            plan.fromMode = from;
            plan.toMode = to;
            plan.emitsRoutingMutations = false;
            plan.emitsVolumeOrMuteMutations = false;
            plan.rebuildsAudioSession = false;
            plan.couplesToGlobalTheme = false;
            plan.preservedFocusedOutputId = std::move(focusedOutputId);
            return plan;
        }

        bool operator==(ViewModeSwitchPlan const&) const = default;
    };

    // Stable route identity (NEVER row/column indices)
    struct AudioRouteIdentity
    {
        std::string hostId;
        std::string outputEndpointId;

        bool IsValid() const noexcept
        {
            return !hostId.empty() && !outputEndpointId.empty();
        }

        bool operator==(AudioRouteIdentity const&) const = default;
    };

    // AudioMixerCommandPayload builders strictly keyed by stable IDs (reject empty/oversized IDs).
    inline std::optional<TrayProtocol::AudioMixerCommandPayload> MakeSetOutputHostRouteCommand(
        AudioRouteIdentity const& id,
        bool enabled) noexcept
    {
        if (!id.IsValid()) return std::nullopt;
        TrayProtocol::AudioMixerCommandPayload payload{};
        payload.op = TrayProtocol::AudioUiOp::SetOutputHostRoute;
        payload.value = enabled ? 1 : 0;
        if (!Detail::CopyBoundedAscii(payload.targetId, id.outputEndpointId) ||
            !Detail::CopyBoundedAscii(payload.secondaryId, id.hostId))
        {
            return std::nullopt;
        }
        return payload;
    }

    inline std::optional<TrayProtocol::AudioMixerCommandPayload> MakeToggleOutputHostRouteCommand(
        AudioRouteIdentity const& id) noexcept
    {
        if (!id.IsValid()) return std::nullopt;
        TrayProtocol::AudioMixerCommandPayload payload{};
        payload.op = TrayProtocol::AudioUiOp::ToggleOutputHostRoute;
        if (!Detail::CopyBoundedAscii(payload.targetId, id.outputEndpointId) ||
            !Detail::CopyBoundedAscii(payload.secondaryId, id.hostId))
        {
            return std::nullopt;
        }
        return payload;
    }

    inline std::optional<TrayProtocol::AudioMixerCommandPayload> MakeDisconnectAllOutputRoutesCommand(
        std::string_view outputEndpointId) noexcept
    {
        TrayProtocol::AudioMixerCommandPayload payload{};
        payload.op = TrayProtocol::AudioUiOp::DisconnectAllOutputRoutes;
        if (!Detail::CopyBoundedAscii(payload.targetId, outputEndpointId)) return std::nullopt;
        return payload;
    }

    inline std::optional<TrayProtocol::AudioMixerCommandPayload> MakeSetOutputVolumeCommand(
        std::string_view outputEndpointId,
        int volume,
        bool isPreview = false) noexcept
    {
        TrayProtocol::AudioMixerCommandPayload payload{};
        payload.op = TrayProtocol::AudioUiOp::SetOutputVolume;
        payload.value = Detail::ClampPercent(volume);
        payload.isPreview = isPreview;
        if (!Detail::CopyBoundedAscii(payload.targetId, outputEndpointId)) return std::nullopt;
        return payload;
    }

    inline std::optional<TrayProtocol::AudioMixerCommandPayload> MakeToggleOutputMuteCommand(
        std::string_view outputEndpointId) noexcept
    {
        TrayProtocol::AudioMixerCommandPayload payload{};
        payload.op = TrayProtocol::AudioUiOp::ToggleOutputMute;
        if (!Detail::CopyBoundedAscii(payload.targetId, outputEndpointId)) return std::nullopt;
        return payload;
    }

    inline std::optional<TrayProtocol::AudioMixerCommandPayload> MakeSelectFocusedOutputCommand(
        std::string_view outputEndpointId) noexcept
    {
        TrayProtocol::AudioMixerCommandPayload payload{};
        payload.op = TrayProtocol::AudioUiOp::SelectFocusedOutput;
        if (!Detail::CopyBoundedAscii(payload.targetId, outputEndpointId)) return std::nullopt;
        return payload;
    }

    inline std::optional<TrayProtocol::AudioMixerCommandPayload> MakeSetHostVolumeCommand(
        std::string_view hostId,
        int volume,
        bool isPreview = false) noexcept
    {
        TrayProtocol::AudioMixerCommandPayload payload{};
        payload.op = TrayProtocol::AudioUiOp::SetHostVolume;
        payload.value = Detail::ClampPercent(volume);
        payload.isPreview = isPreview;
        if (!Detail::CopyBoundedAscii(payload.targetId, hostId)) return std::nullopt;
        return payload;
    }

    inline std::optional<TrayProtocol::AudioMixerCommandPayload> MakeToggleHostMuteCommand(
        std::string_view hostId) noexcept
    {
        TrayProtocol::AudioMixerCommandPayload payload{};
        payload.op = TrayProtocol::AudioUiOp::ToggleHostMute;
        if (!Detail::CopyBoundedAscii(payload.targetId, hostId)) return std::nullopt;
        return payload;
    }

    inline std::optional<TrayProtocol::AudioMixerCommandPayload> MakeSelectActiveMicCommand(
        std::string_view micGlobalId) noexcept
    {
        TrayProtocol::AudioMixerCommandPayload payload{};
        payload.op = TrayProtocol::AudioUiOp::SelectActiveMic;
        if (!Detail::CopyBoundedAscii(payload.targetId, micGlobalId)) return std::nullopt;
        return payload;
    }

    inline std::optional<TrayProtocol::AudioMixerCommandPayload> MakeSetMicVolumeCommand(
        std::string_view micGlobalId,
        int volume,
        bool isPreview = false) noexcept
    {
        TrayProtocol::AudioMixerCommandPayload payload{};
        payload.op = TrayProtocol::AudioUiOp::SetMicVolume;
        payload.value = Detail::ClampPercent(volume);
        payload.isPreview = isPreview;
        if (!Detail::CopyBoundedAscii(payload.targetId, micGlobalId)) return std::nullopt;
        return payload;
    }

    inline std::optional<TrayProtocol::AudioMixerCommandPayload> MakeToggleMicMuteCommand(
        std::string_view micGlobalId) noexcept
    {
        TrayProtocol::AudioMixerCommandPayload payload{};
        payload.op = TrayProtocol::AudioUiOp::ToggleMicMute;
        if (!Detail::CopyBoundedAscii(payload.targetId, micGlobalId)) return std::nullopt;
        return payload;
    }

    inline std::optional<TrayProtocol::AudioMixerCommandPayload> MakeToggleMicReceiverCommand(
        std::string_view hostId) noexcept
    {
        TrayProtocol::AudioMixerCommandPayload payload{};
        payload.op = TrayProtocol::AudioUiOp::ToggleMicReceiver;
        if (!Detail::CopyBoundedAscii(payload.targetId, hostId)) return std::nullopt;
        return payload;
    }

    inline TrayProtocol::AudioMixerCommandPayload MakeSetMasterOutputVolumeCommand(
        int volume,
        bool isPreview = false) noexcept
    {
        TrayProtocol::AudioMixerCommandPayload payload{};
        payload.op = TrayProtocol::AudioUiOp::SetMasterOutputVolume;
        payload.value = Detail::ClampPercent(volume);
        payload.isPreview = isPreview;
        return payload;
    }

    inline TrayProtocol::AudioMixerCommandPayload MakeToggleMasterOutputMuteCommand() noexcept
    {
        TrayProtocol::AudioMixerCommandPayload payload{};
        payload.op = TrayProtocol::AudioUiOp::ToggleMasterOutputMute;
        return payload;
    }

    // Audio-05: Matrix cell state & accessibility labels
    enum class MatrixCellState : uint8_t
    {
        Disconnected = 0,
        Connected,
        ConnectedMuted,
        Pending
    };

    inline constexpr std::wstring_view MatrixCellStateLabel(MatrixCellState state) noexcept
    {
        switch (state)
        {
        case MatrixCellState::Disconnected:   return L"\u672A\u8FDE\u63A5";                 // 未连接
        case MatrixCellState::Connected:      return L"\u5DF2\u63A5\u901A";                 // 已接通
        case MatrixCellState::ConnectedMuted: return L"\u5DF2\u63A5\u901A\uFF08\u9759\u97F3\uFF09"; // 已接通（静音）
        case MatrixCellState::Pending:        return L"\u5F85\u786E\u8BA4";                 // 待确认
        }
        return L"\u672A\u8FDE\u63A5";
    }

    inline constexpr MatrixCellState ResolveMatrixCellState(
        bool isRouted,
        bool hostMuted,
        bool outputMuted,
        bool hostOnline,
        bool outputOnline,
        bool outputSuspended,
        bool isPending = false) noexcept
    {
        if (isPending) return MatrixCellState::Pending;
        if (!isRouted) return MatrixCellState::Disconnected;
        if (hostMuted || outputMuted || !hostOnline || !outputOnline || outputSuspended)
        {
            return MatrixCellState::ConnectedMuted;
        }
        return MatrixCellState::Connected;
    }

    struct MatrixCellView
    {
        AudioRouteIdentity identity{};
        MatrixCellState state{MatrixCellState::Disconnected};
        std::wstring hostDisplayName{};
        std::wstring outputDisplayName{};
        std::wstring accessibilityLabel{};
        bool isPending{false};

        static MatrixCellView Build(
            AudioRouteIdentity id,
            std::wstring hostName,
            std::wstring outputName,
            MatrixCellState state)
        {
            MatrixCellView cell{};
            cell.identity = std::move(id);
            cell.state = state;
            cell.hostDisplayName = std::move(hostName);
            cell.outputDisplayName = std::move(outputName);
            cell.isPending = (state == MatrixCellState::Pending);
            cell.accessibilityLabel =
                cell.hostDisplayName + L" \u2192 " + cell.outputDisplayName +
                L"\uFF1A" + std::wstring(MatrixCellStateLabel(state));
            return cell;
        }

        bool operator==(MatrixCellView const&) const = default;
    };

    // Audio-06 / G10: Independent dial instance identity & ±1% fine stepping (scroll wheel forbidden)
    struct DialInstanceKey
    {
        std::string windowId;
        std::string outputEndpointId;
        std::string part;

        bool IsValid() const noexcept
        {
            return !windowId.empty() && !outputEndpointId.empty() && !part.empty();
        }

        std::string CanonicalKey() const
        {
            return windowId + "\x1F" + outputEndpointId + "\x1F" + part;
        }

        bool operator==(DialInstanceKey const&) const = default;
    };

    inline constexpr int StepDialVolume(int current, int delta) noexcept
    {
        return Detail::ClampPercent(current + delta);
    }

    inline constexpr bool AllowsDialScrollWheel() noexcept
    {
        return false;
    }

    // Audio-08 (A13): Virtual microphone driver 3-state
    enum class VirtualMicDriverState : uint8_t
    {
        Unchecked = 0,
        Missing,
        Ready
    };

    // Audio-08 (A14 Windows): Volume key takeover separates desired preference,
    // actual taken-over state, and failure feedback (never reports active after failure).
    struct VolumeKeyTakeoverState
    {
        bool desiredEnabled{false};
        bool actualTakenOver{false};
        bool isPending{false};
        bool lastOperationFailed{false};
        std::wstring errorMessage{};

        void RequestSet(bool desired) noexcept
        {
            desiredEnabled = desired;
            isPending = true;
            lastOperationFailed = false;
            errorMessage.clear();
        }

        void ApplyConfirmed(bool actualState) noexcept
        {
            actualTakenOver = actualState;
            desiredEnabled = actualState;
            isPending = false;
            lastOperationFailed = false;
            errorMessage.clear();
        }

        void ApplyFailure(bool realActualState, std::wstring error)
        {
            actualTakenOver = realActualState;
            isPending = false;
            lastOperationFailed = true;
            errorMessage = std::move(error);
        }

        void ClearError() noexcept
        {
            lastOperationFailed = false;
            errorMessage.clear();
        }

        constexpr bool ShowsActiveTakeover() const noexcept
        {
            return actualTakenOver;
        }

        bool operator==(VolumeKeyTakeoverState const&) const = default;
    };

    // D14 forward-looking slot for latency offset / BT calibration / solo sync metadata.
    // Must stay hidden when all optional fields are std::nullopt.
    enum class BluetoothCalibrationState : uint8_t
    {
        Idle = 0,
        Measuring,
        Calibrated,
        Failed
    };

    enum class SoloSyncMode : uint8_t
    {
        Off = 0,
        SoloOutput,
        SyncGroup
    };

    struct AudioD14SyncSlot
    {
        std::optional<int> latencyOffsetMs{};
        std::optional<BluetoothCalibrationState> btCalibration{};
        std::optional<SoloSyncMode> syncMode{};

        constexpr bool HasVisibleMetadata() const noexcept
        {
            return latencyOffsetMs.has_value() ||
                   btCalibration.has_value() ||
                   syncMode.has_value();
        }

        bool operator==(AudioD14SyncSlot const&) const = default;
    };

    // Projected audio entities
    struct AudioMicView
    {
        std::string globalId;
        std::string hostId;
        std::wstring name;
        std::wstring displayName;
        std::wstring hostShortName;
        int kind{0};
        int volume{0};
        bool isSelected{false};
        bool isActivelyCapturing{false};
        bool muted{false};
        bool online{false};
        bool isDuplicateName{false};

        bool operator==(AudioMicView const&) const = default;
    };

    struct AudioHostView
    {
        std::string hostId;
        std::wstring name;
        std::wstring shortName;
        std::wstring osLabel;
        int volume{0};
        bool muted{false};
        bool receivesActiveMic{false};
        bool hasVirtualMicSink{false};
        bool isLocal{false};
        bool online{false};
        int slotIndex{-1};

        bool operator==(AudioHostView const&) const = default;
    };

    struct AudioOutputView
    {
        std::string globalId;
        std::string hostId;
        std::wstring name;
        std::wstring displayName;
        std::wstring hostShortName;
        int kind{0};
        int gainMode{0};
        int volume{0};
        bool muted{false};
        bool online{false};
        bool suspendedByDisconnect{false};
        std::vector<std::string> routedHostIds{};
        bool isDefaultSystemOutput{false};
        bool isFocused{false};
        bool isDuplicateName{false};
        int effectiveOutputLevelReadOnly{0};

        bool operator==(AudioOutputView const&) const = default;
    };

    struct AudioStateView
    {
        bool showAudioMixerInPanel{true};
        bool audioRouterExpanded{false};
        bool audioMicExpanded{true};
        AudioViewMode viewMode{AudioViewMode::Tape};
        int expandedColumn{0};
        std::string focusedOutputId{};
        std::string activeMicId{};
        std::string capturingMicId{};
        int masterVolume{0};
        bool masterMuted{false};
        bool hasOnlineOutput{false};
        bool autoSpeakerAecEnabled{true};
        bool aecCurrentlyActive{false};
        VirtualMicDriverState virtualMicState{VirtualMicDriverState::Unchecked};
        std::wstring virtualMicName{};
        VolumeKeyTakeoverState volumeKeyTakeover{};
        std::vector<AudioHostView> hosts{};
        std::vector<AudioOutputView> outputs{};
        std::vector<AudioMicView> mics{};
        std::vector<AudioRouteIdentity> activeRoutes{};
        std::vector<MatrixCellView> matrixCells{};
        AudioD14SyncSlot d14SyncSlot{};

        AudioHostView const* FindHost(std::string_view id) const noexcept
        {
            for (auto const& h : hosts)
            {
                if (h.hostId == id) return &h;
            }
            return nullptr;
        }

        AudioOutputView const* FindOutput(std::string_view id) const noexcept
        {
            for (auto const& o : outputs)
            {
                if (o.globalId == id) return &o;
            }
            return nullptr;
        }

        AudioMicView const* FindMic(std::string_view id) const noexcept
        {
            for (auto const& m : mics)
            {
                if (m.globalId == id) return &m;
            }
            return nullptr;
        }

        bool IsRouteActive(AudioRouteIdentity const& id) const noexcept
        {
            if (!id.IsValid()) return false;
            for (auto const& route : activeRoutes)
            {
                if (route == id) return true;
            }
            return false;
        }

        MatrixCellView const* FindMatrixCell(AudioRouteIdentity const& id) const noexcept
        {
            for (auto const& cell : matrixCells)
            {
                if (cell.identity == id) return &cell;
            }
            return nullptr;
        }

        bool operator==(AudioStateView const&) const = default;
    };

    inline AudioStateView ProjectAudioSnapshot(
        TrayProtocol::Snapshot const& snap,
        bool virtualMicChecked = false,
        std::optional<VolumeKeyTakeoverState> volumeKeysOverride = std::nullopt,
        std::vector<AudioRouteIdentity> const& pendingRoutes = {},
        AudioD14SyncSlot const& d14Slot = {})
    {
        AudioStateView view{};
        view.showAudioMixerInPanel = snap.showAudioMixerInPanel;
        view.audioRouterExpanded = snap.audioRouterExpanded;
        view.audioMicExpanded = snap.audioMicExpanded;
        view.viewMode = FromProtocolViewMode(snap.audioViewMode);
        view.expandedColumn = snap.audioExpandedColumn;
        view.autoSpeakerAecEnabled = snap.autoSpeakerAecEnabled;
        view.aecCurrentlyActive = snap.aecCurrentlyActive;
        view.d14SyncSlot = d14Slot;

        // Virtual mic driver 3-state (A13)
        std::string const rawVmicName = Detail::StringFromBuffer(snap.localVirtualMicName);
        if (!rawVmicName.empty())
        {
            view.virtualMicState = VirtualMicDriverState::Ready;
            view.virtualMicName = Detail::Utf8ToWide(rawVmicName);
        }
        else
        {
            view.virtualMicState = virtualMicChecked
                ? VirtualMicDriverState::Missing
                : VirtualMicDriverState::Unchecked;
        }

        // Volume key takeover state (A14)
        if (volumeKeysOverride.has_value())
        {
            view.volumeKeyTakeover = *volumeKeysOverride;
        }
        else if (snap.monitorCount > 0 &&
                 snap.selectedMonitor >= 0 &&
                 snap.selectedMonitor < std::clamp(snap.monitorCount, 0, TrayProtocol::MaxMonitors))
        {
            bool const captured = snap.monitors[snap.selectedMonitor].captureVolumeKeys;
            view.volumeKeyTakeover.desiredEnabled = captured;
            view.volumeKeyTakeover.actualTakenOver = captured;
        }

        // Hosts
        int const hostCount = std::clamp(snap.audioHostCount, 0, TrayProtocol::MaxAudioHosts);
        std::unordered_map<std::string, std::wstring> hostLabelById;
        view.hosts.reserve(static_cast<size_t>(hostCount));
        for (int i = 0; i < hostCount; ++i)
        {
            auto const& slot = snap.audioHosts[i];
            std::string hostId = Detail::StringFromBuffer(slot.hostId);
            if (hostId.empty()) continue;

            AudioHostView h{};
            h.hostId = hostId;
            h.name = Detail::Utf8ToWide(Detail::StringFromBuffer(slot.name));
            h.shortName = Detail::Utf8ToWide(Detail::StringFromBuffer(slot.shortName));
            h.osLabel = Detail::Utf8ToWide(Detail::StringFromBuffer(slot.osLabel));
            h.volume = Detail::ClampPercent(slot.volume);
            h.muted = slot.muted;
            h.receivesActiveMic = slot.receivesActiveMic;
            h.hasVirtualMicSink = slot.hasVirtualMicSink;
            h.isLocal = slot.isLocal;
            h.online = slot.online;
            h.slotIndex = i;

            std::wstring const fallbackLabel = !h.shortName.empty()
                ? h.shortName
                : (!h.name.empty() ? h.name : Detail::Utf8ToWide(h.hostId));
            hostLabelById[h.hostId] = fallbackLabel;
            view.hosts.push_back(std::move(h));
        }

        // Mics (with duplicate-name disambiguation by owning host)
        int const micCount = std::clamp(snap.audioMicCount, 0, TrayProtocol::MaxAudioMics);
        std::unordered_map<std::wstring, int> micNameCounts;
        view.mics.reserve(static_cast<size_t>(micCount));
        for (int i = 0; i < micCount; ++i)
        {
            auto const& slot = snap.audioMics[i];
            std::string globalId = Detail::StringFromBuffer(slot.globalId);
            if (globalId.empty()) continue;

            AudioMicView m{};
            m.globalId = std::move(globalId);
            m.hostId = Detail::StringFromBuffer(slot.hostId);
            m.name = Detail::Utf8ToWide(Detail::StringFromBuffer(slot.name));
            m.hostShortName = Detail::Utf8ToWide(Detail::StringFromBuffer(slot.hostShortName));
            m.kind = slot.kind;
            m.volume = Detail::ClampPercent(slot.volume);
            m.isSelected = slot.isActive;
            m.muted = slot.muted;
            m.online = slot.online;
            m.isActivelyCapturing = slot.isActive && slot.online && !slot.muted;
            ++micNameCounts[m.name];

            if (m.isSelected && view.activeMicId.empty())
            {
                view.activeMicId = m.globalId;
            }
            if (m.isActivelyCapturing && view.capturingMicId.empty())
            {
                view.capturingMicId = m.globalId;
            }
            view.mics.push_back(std::move(m));
        }
        for (auto& m : view.mics)
        {
            if (micNameCounts[m.name] > 1)
            {
                m.isDuplicateName = true;
                std::wstring owner = m.hostShortName;
                if (owner.empty())
                {
                    if (auto it = hostLabelById.find(m.hostId); it != hostLabelById.end()) owner = it->second;
                    else owner = Detail::Utf8ToWide(m.hostId);
                }
                m.displayName = owner.empty() ? m.name : (m.name + L" \u00B7 " + owner);
            }
            else
            {
                m.displayName = m.name;
            }
        }

        // Outputs (with duplicate-name disambiguation & stable routedHostIds)
        std::string const rawFocused = Detail::StringFromBuffer(snap.audioFocusedOutputId);
        int const outCount = std::clamp(snap.audioOutputCount, 0, TrayProtocol::MaxAudioOutputs);
        std::unordered_map<std::wstring, int> outNameCounts;
        std::vector<uint32_t> rawRoutedMasks;
        view.outputs.reserve(static_cast<size_t>(outCount));
        rawRoutedMasks.reserve(static_cast<size_t>(outCount));

        for (int i = 0; i < outCount; ++i)
        {
            auto const& slot = snap.audioOutputs[i];
            std::string globalId = Detail::StringFromBuffer(slot.globalId);
            if (globalId.empty()) continue;

            AudioOutputView o{};
            o.globalId = std::move(globalId);
            o.hostId = Detail::StringFromBuffer(slot.hostId);
            o.name = Detail::Utf8ToWide(Detail::StringFromBuffer(slot.name));
            o.hostShortName = Detail::Utf8ToWide(Detail::StringFromBuffer(slot.hostShortName));
            o.kind = slot.kind;
            o.gainMode = slot.gainMode;
            o.volume = Detail::ClampPercent(slot.volume);
            o.muted = slot.muted;
            o.online = slot.online;
            o.suspendedByDisconnect = slot.suspendedByDisconnect;
            o.isDefaultSystemOutput = slot.isDefaultSystemOutput;
            o.isFocused = (!rawFocused.empty() && o.globalId == rawFocused);
            if (o.isFocused) view.focusedOutputId = o.globalId;
            if (o.online && !o.suspendedByDisconnect) view.hasOnlineOutput = true;

            int const outGain = (o.online && !o.muted && !o.suspendedByDisconnect) ? o.volume : 0;
            int maxEffective = 0;
            for (auto const& h : view.hosts)
            {
                if (h.slotIndex < 0 || h.slotIndex >= 32) continue;
                uint32_t const bit = 1u << static_cast<uint32_t>(h.slotIndex);
                if ((slot.routedHostsMask & bit) == 0u) continue;
                o.routedHostIds.push_back(h.hostId);
                view.activeRoutes.push_back(AudioRouteIdentity{h.hostId, o.globalId});
                if (h.online && !h.muted && outGain > 0)
                {
                    int const eff = Detail::ClampPercent(
                        static_cast<int>(std::lround(static_cast<double>(h.volume * outGain) / 100.0)));
                    if (eff > maxEffective) maxEffective = eff;
                }
            }
            o.effectiveOutputLevelReadOnly = maxEffective;
            ++outNameCounts[o.name];
            rawRoutedMasks.push_back(slot.routedHostsMask);
            view.outputs.push_back(std::move(o));
        }

        for (auto& o : view.outputs)
        {
            if (outNameCounts[o.name] > 1)
            {
                o.isDuplicateName = true;
                std::wstring owner = o.hostShortName;
                if (owner.empty())
                {
                    if (auto it = hostLabelById.find(o.hostId); it != hostLabelById.end()) owner = it->second;
                    else owner = Detail::Utf8ToWide(o.hostId);
                }
                o.displayName = owner.empty() ? o.name : (o.name + L" \u00B7 " + owner);
            }
            else
            {
                o.displayName = o.name;
            }
        }

        // Resolve master volume readback from focused output, else first online routed output, else first online output
        AudioOutputView const* masterTarget = nullptr;
        if (!view.focusedOutputId.empty())
        {
            masterTarget = view.FindOutput(view.focusedOutputId);
        }
        if (!masterTarget)
        {
            for (auto const& o : view.outputs)
            {
                if (o.online && !o.suspendedByDisconnect && !o.routedHostIds.empty())
                {
                    masterTarget = &o;
                    break;
                }
            }
        }
        if (!masterTarget)
        {
            for (auto const& o : view.outputs)
            {
                if (o.online && !o.suspendedByDisconnect)
                {
                    masterTarget = &o;
                    break;
                }
            }
        }
        if (masterTarget)
        {
            view.masterVolume = masterTarget->volume;
            view.masterMuted = masterTarget->muted;
            if (view.focusedOutputId.empty()) view.focusedOutputId = masterTarget->globalId;
        }

        // Build full matrix cells keyed by stable (hostId, outputEndpointId)
        auto isPendingRoute = [&pendingRoutes](std::string_view hostId, std::string_view outId) noexcept {
            for (auto const& p : pendingRoutes)
            {
                if (p.hostId == hostId && p.outputEndpointId == outId) return true;
            }
            return false;
        };

        view.matrixCells.reserve(view.outputs.size() * view.hosts.size());
        for (size_t oi = 0; oi < view.outputs.size(); ++oi)
        {
            auto const& o = view.outputs[oi];
            uint32_t const mask = rawRoutedMasks[oi];
            for (auto const& h : view.hosts)
            {
                bool const isRouted = (h.slotIndex >= 0 && h.slotIndex < 32) &&
                                      ((mask & (1u << static_cast<uint32_t>(h.slotIndex))) != 0u);
                bool const pending = isPendingRoute(h.hostId, o.globalId);
                MatrixCellState const state = ResolveMatrixCellState(
                    isRouted, h.muted, o.muted, h.online, o.online, o.suspendedByDisconnect, pending);
                std::wstring const hLabel = !h.shortName.empty()
                    ? h.shortName
                    : (!h.name.empty() ? h.name : Detail::Utf8ToWide(h.hostId));
                view.matrixCells.push_back(MatrixCellView::Build(
                    AudioRouteIdentity{h.hostId, o.globalId},
                    hLabel,
                    o.displayName,
                    state));
            }
        }

        return view;
    }

    // Audio-07 (G03): Microphone selection & hostId-bound receiver dispatch policy.
    // Offline authorized hosts stop receiving immediately; a replacement or new host
    // occupying the same list position with a different hostId NEVER inherits authorization.
    class AudioMicDispatchPolicy
    {
    public:
        void SelectMic(std::string micId, bool isOnline, bool isMuted)
        {
            selectedMicId_ = std::move(micId);
            if (!selectedMicId_.empty() && isOnline && !isMuted)
            {
                capturingMicId_ = selectedMicId_;
            }
            else
            {
                capturingMicId_.clear();
            }
        }

        bool SetReceiverAuthorized(std::string const& hostId, bool authorized)
        {
            if (hostId.empty()) return false;
            auto it = std::find(authorizedReceivers_.begin(), authorizedReceivers_.end(), hostId);
            if (authorized)
            {
                if (it == authorizedReceivers_.end()) authorizedReceivers_.push_back(hostId);
            }
            else
            {
                if (it != authorizedReceivers_.end()) authorizedReceivers_.erase(it);
            }
            return true;
        }

        void ReconcileReceivers(
            std::vector<AudioHostView> const& currentHosts,
            bool requireVirtualMicSink = false)
        {
            activeSendingHosts_.clear();
            offlineAuthorizedHosts_.clear();

            for (auto const& authorizedId : authorizedReceivers_)
            {
                bool isDeliverable = false;
                for (auto const& host : currentHosts)
                {
                    if (host.hostId != authorizedId) continue;
                    isDeliverable = host.online && (!requireVirtualMicSink || host.hasVirtualMicSink);
                    break;
                }
                if (isDeliverable)
                {
                    activeSendingHosts_.push_back(authorizedId);
                }
                else
                {
                    offlineAuthorizedHosts_.push_back(authorizedId);
                }
            }
        }

        void ReconcileFromSnapshot(
            TrayProtocol::Snapshot const& snap,
            bool requireVirtualMicSink = false)
        {
            auto const view = ProjectAudioSnapshot(snap);
            if (auto const* activeMic = view.FindMic(view.activeMicId))
            {
                SelectMic(activeMic->globalId, activeMic->online, activeMic->muted);
            }
            else
            {
                SelectMic({}, false, false);
            }
            ReconcileReceivers(view.hosts, requireVirtualMicSink);
        }

        bool IsAuthorized(std::string_view hostId) const noexcept
        {
            for (auto const& id : authorizedReceivers_)
            {
                if (id == hostId) return true;
            }
            return false;
        }

        bool CanSendToHost(std::string_view hostId) const noexcept
        {
            if (capturingMicId_.empty()) return false;
            for (auto const& id : activeSendingHosts_)
            {
                if (id == hostId) return true;
            }
            return false;
        }

        std::string const& SelectedMicId() const noexcept { return selectedMicId_; }
        std::string const& CapturingMicId() const noexcept { return capturingMicId_; }
        std::vector<std::string> const& AuthorizedReceivers() const noexcept { return authorizedReceivers_; }
        std::vector<std::string> const& ActiveSendingHosts() const noexcept { return activeSendingHosts_; }
        std::vector<std::string> const& OfflineAuthorizedHosts() const noexcept { return offlineAuthorizedHosts_; }
        bool HasPartialOfflineReceivers() const noexcept
        {
            return !activeSendingHosts_.empty() && !offlineAuthorizedHosts_.empty();
        }

    private:
        std::string selectedMicId_{};
        std::string capturingMicId_{};
        std::vector<std::string> authorizedReceivers_{};
        std::vector<std::string> activeSendingHosts_{};
        std::vector<std::string> offlineAuthorizedHosts_{};
    };

    // Audio-09 (A15 / S06 / S07): Read-only HUD projection & anti-speaker-blast protection guard.
    enum class AudioHudKind : uint8_t
    {
        Volume = 0,
        Brightness,
        HoldToScreenOff,
        InputSwitch,
        DisplayIdentify,
        DisplayIdentifyAll,
        HeadphoneDisconnectProtection
    };

    struct AudioHudView
    {
        AudioHudKind kind{AudioHudKind::Volume};
        int value{0};
        int maxValue{100};
        bool muted{false};
        int remainingSec{0};
        int progressPermille{0};
        int screenIndex{1};
        bool isPortrait{false};
        bool hasTargetRect{false};
        RECT targetRect{};
        std::wstring headline{};
        std::wstring subtitle{};
        std::wstring badge{};
        bool protectionActive{false};

        static constexpr bool CanEmitUnmuteCommand() noexcept { return false; }
        static constexpr bool CanMutateDisplayTopology() noexcept { return false; }
        static constexpr bool TakesKeyboardFocus() noexcept { return false; }

        bool operator==(AudioHudView const& other) const noexcept
        {
            return kind == other.kind &&
                   value == other.value &&
                   maxValue == other.maxValue &&
                   muted == other.muted &&
                   remainingSec == other.remainingSec &&
                   progressPermille == other.progressPermille &&
                   screenIndex == other.screenIndex &&
                   isPortrait == other.isPortrait &&
                   hasTargetRect == other.hasTargetRect &&
                   Detail::EqualRectPod(targetRect, other.targetRect) &&
                   headline == other.headline &&
                   subtitle == other.subtitle &&
                   badge == other.badge &&
                   protectionActive == other.protectionActive;
        }
    };

    class HeadphoneProtectionGuard
    {
    public:
        void Activate(std::wstring reason = L"\u8033\u673A\u5DF2\u65AD\u5F00\uFF0C\u5DF2\u9759\u97F3\u9632\u5916\u653E")
        {
            active_ = true;
            reason_ = std::move(reason);
        }

        // Page switches, redraws, and theme updates MUST NEVER disarm protection (A15).
        void OnPageSwitched() noexcept {}
        void OnRedraw() noexcept {}
        void OnThemeChanged() noexcept {}

        void DismissAfterUserConfirm() noexcept
        {
            active_ = false;
            reason_.clear();
        }

        void OnHeadphoneReconnected(bool autoClear) noexcept
        {
            if (autoClear)
            {
                active_ = false;
                reason_.clear();
            }
        }

        constexpr bool IsActive() const noexcept { return active_; }
        std::wstring const& Reason() const noexcept { return reason_; }

    private:
        bool active_{false};
        std::wstring reason_{};
    };

    inline AudioHudView ProjectAudioHud(
        TrayProtocol::Snapshot const& snap,
        HeadphoneProtectionGuard const& protection = {})
    {
        AudioHudView view{};
        switch (snap.hudMode)
        {
        case TrayProtocol::HudMode::Volume:             view.kind = AudioHudKind::Volume; break;
        case TrayProtocol::HudMode::Brightness:         view.kind = AudioHudKind::Brightness; break;
        case TrayProtocol::HudMode::HoldToScreenOff:    view.kind = AudioHudKind::HoldToScreenOff; break;
        case TrayProtocol::HudMode::InputSwitch:        view.kind = AudioHudKind::InputSwitch; break;
        case TrayProtocol::HudMode::DisplayIdentify:    view.kind = AudioHudKind::DisplayIdentify; break;
        case TrayProtocol::HudMode::DisplayIdentifyAll: view.kind = AudioHudKind::DisplayIdentifyAll; break;
        }
        view.maxValue = (snap.hudMax > 0) ? snap.hudMax : 100;
        view.value = std::clamp(snap.hudValue, 0, view.maxValue);
        view.muted = snap.hudMuted;
        view.remainingSec = (snap.hudRemainingSec > 0) ? snap.hudRemainingSec : 0;
        view.progressPermille = std::clamp(snap.hudProgressPermille, 0, 1000);
        view.screenIndex = snap.hudScreenIndex;
        view.isPortrait = snap.hudIsPortrait;
        view.hasTargetRect = snap.hudHasTargetRect;
        view.targetRect = snap.hudTargetRect;
        view.headline = Detail::WideFromBuffer(snap.hudHeadline);
        view.subtitle = Detail::WideFromBuffer(snap.hudSubtitle);
        view.badge = Detail::WideFromBuffer(snap.hudBadge);

        if (protection.IsActive())
        {
            view.kind = AudioHudKind::HeadphoneDisconnectProtection;
            view.protectionActive = true;
            view.muted = true;
            if (view.subtitle.empty())
            {
                view.subtitle = protection.Reason();
            }
        }
        return view;
    }

    // =========================================================================
    // B. M7 System / Settings / Permissions / Updates / Diagnostics Models
    //    (System-01..System-05, S01-S11)
    // =========================================================================

    // System-01 (G04): Unified Windows permissions projection (N08 Firewall + K06 Input Service)
    enum class FirewallPermissionStatus : uint8_t
    {
        NotAllowed = 0,
        Busy,
        Allowed,
        DeniedOrFailed
    };

    enum class InputServicePermissionStatus : uint8_t
    {
        NotInstalled = 0,
        InstalledStopped,
        RunningDisconnected,
        Busy,
        Ready,
        UpdateAvailable,
        UpdateRequired,
        UipiBlocked,
        DeniedOrFailed
    };

    struct WindowsPermissionsView
    {
        FirewallPermissionStatus firewallStatus{FirewallPermissionStatus::NotAllowed};
        bool firewallAllowed{false};
        bool firewallBusy{false};
        std::wstring firewallPortsLabel{L"UDP 49527 / TCP 49528-49529 / UDP 49530"};

        InputServicePermissionStatus inputServiceStatus{InputServicePermissionStatus::NotInstalled};
        bool inputServiceInstalled{false};
        bool inputServiceRunning{false};
        bool inputServiceConnected{false};
        bool inputServiceUiAccess{false};
        uint8_t inputServiceUpdateState{0};
        bool inputServiceBusy{false};
        bool uipiBlockedHint{false};
        bool processElevated{false};

        bool lastActionCancelledOrDenied{false};
        std::wstring errorMessage{};
        bool reportSuccess{false};

        static constexpr bool EmulatesMacOnboarding() noexcept { return false; }
        static constexpr bool RequestsAllPermissionsOnColdStart() noexcept { return false; }

        bool operator==(WindowsPermissionsView const&) const = default;
    };

    inline WindowsPermissionsView ProjectWindowsPermissions(
        TrayProtocol::Snapshot const& snap,
        bool firewallCancelledOrDenied = false,
        bool inputServiceCancelledOrDenied = false,
        std::wstring errorMessage = {})
    {
        WindowsPermissionsView view{};
        view.firewallAllowed = snap.kvmFirewallAllowed;
        view.firewallBusy = snap.kvmFirewallBusy;
        if (snap.kvmFirewallBusy)
        {
            view.firewallStatus = FirewallPermissionStatus::Busy;
        }
        else if (firewallCancelledOrDenied)
        {
            view.firewallStatus = FirewallPermissionStatus::DeniedOrFailed;
        }
        else if (snap.kvmFirewallAllowed)
        {
            view.firewallStatus = FirewallPermissionStatus::Allowed;
        }
        else
        {
            view.firewallStatus = FirewallPermissionStatus::NotAllowed;
        }

        view.inputServiceInstalled = snap.kvmInputServiceInstalled;
        view.inputServiceRunning = snap.kvmInputServiceRunning;
        view.inputServiceConnected = snap.kvmInputServiceConnected;
        view.inputServiceUiAccess = snap.kvmInputServiceUiAccess;
        view.inputServiceUpdateState = snap.kvmInputServiceUpdateState;
        view.inputServiceBusy = snap.kvmInputServiceBusy;
        view.uipiBlockedHint = snap.kvmUipiBlockedHint;
        view.processElevated = snap.kvmProcessElevated;

        if (snap.kvmInputServiceBusy)
        {
            view.inputServiceStatus = InputServicePermissionStatus::Busy;
        }
        else if (inputServiceCancelledOrDenied)
        {
            view.inputServiceStatus = InputServicePermissionStatus::DeniedOrFailed;
        }
        else if (snap.kvmInputServiceUpdateState == 3u)
        {
            view.inputServiceStatus = InputServicePermissionStatus::UpdateRequired;
        }
        else if (snap.kvmUipiBlockedHint)
        {
            view.inputServiceStatus = InputServicePermissionStatus::UipiBlocked;
        }
        else if (!snap.kvmInputServiceInstalled)
        {
            view.inputServiceStatus = InputServicePermissionStatus::NotInstalled;
        }
        else if (!snap.kvmInputServiceRunning)
        {
            view.inputServiceStatus = InputServicePermissionStatus::InstalledStopped;
        }
        else if (!snap.kvmInputServiceConnected)
        {
            view.inputServiceStatus = InputServicePermissionStatus::RunningDisconnected;
        }
        else if (snap.kvmInputServiceUpdateState == 2u)
        {
            view.inputServiceStatus = InputServicePermissionStatus::UpdateAvailable;
        }
        else
        {
            view.inputServiceStatus = InputServicePermissionStatus::Ready;
        }

        view.lastActionCancelledOrDenied = firewallCancelledOrDenied || inputServiceCancelledOrDenied;
        view.errorMessage = std::move(errorMessage);
        bool const inputServiceUsable =
            view.inputServiceStatus == InputServicePermissionStatus::Ready ||
            view.inputServiceStatus == InputServicePermissionStatus::UpdateAvailable;
        view.reportSuccess =
            !view.lastActionCancelledOrDenied &&
            view.firewallStatus == FirewallPermissionStatus::Allowed &&
            inputServiceUsable;
        return view;
    }

    // System-02 (S02 / S03): Launch at login (OS readback authoritative) & elevated task.
    // Windows explicitly hides macOS Dock visibility preference (S03).
    struct WindowsStartupPrefsModel
    {
        bool launchAtLoginConfirmed{false};
        bool launchAtLoginPending{false};
        bool elevatedTaskInstalled{false};
        bool elevatedTaskPending{false};
        bool lastWriteFailed{false};
        std::wstring errorMessage{};

        static constexpr bool ShowsMacDockPreference() noexcept { return false; }
        static constexpr bool SupportsElevatedStartupTask() noexcept { return true; }

        void SyncFromSystem(bool osLaunchAtLogin, TrayProtocol::Snapshot const& snap) noexcept
        {
            launchAtLoginConfirmed = osLaunchAtLogin;
            launchAtLoginPending = false;
            elevatedTaskInstalled = snap.kvmElevatedTaskInstalled;
            elevatedTaskPending = false;
        }

        void SyncFromSystem(bool osLaunchAtLogin, bool osElevatedTaskInstalled) noexcept
        {
            launchAtLoginConfirmed = osLaunchAtLogin;
            launchAtLoginPending = false;
            elevatedTaskInstalled = osElevatedTaskInstalled;
            elevatedTaskPending = false;
        }

        void RequestLaunchAtLogin(bool /*desired*/) noexcept
        {
            launchAtLoginPending = true;
            lastWriteFailed = false;
            errorMessage.clear();
        }

        void ApplyLaunchAtLoginResult(bool succeeded, bool osReadback, std::wstring error = {})
        {
            launchAtLoginPending = false;
            launchAtLoginConfirmed = osReadback;
            lastWriteFailed = !succeeded;
            errorMessage = succeeded ? std::wstring{} : std::move(error);
        }

        void RequestElevatedTask(bool /*desired*/) noexcept
        {
            elevatedTaskPending = true;
            lastWriteFailed = false;
            errorMessage.clear();
        }

        void ApplyElevatedTaskResult(bool succeeded, bool osReadback, std::wstring error = {})
        {
            elevatedTaskPending = false;
            elevatedTaskInstalled = osReadback;
            lastWriteFailed = !succeeded;
            errorMessage = succeeded ? std::wstring{} : std::move(error);
        }

        bool operator==(WindowsStartupPrefsModel const&) const = default;
    };

    // System-03 (S04 / S05 / S06): Brightness target mode, isolated brightness hotkey recorder,
    // and 3000ms hold-to-screen-off constraint verification.
    inline constexpr std::wstring_view BrightnessTargetModeLabel(Hotkeys::ControlTargetMode mode) noexcept
    {
        switch (mode)
        {
        case Hotkeys::ControlTargetMode::CursorScreen:    return L"\u8DDF\u968F\u9F20\u6807";       // 跟随鼠标
        case Hotkeys::ControlTargetMode::SelectedMonitor: return L"\u9762\u677F\u5F53\u524D\u9009\u4E2D"; // 面板当前选中
        case Hotkeys::ControlTargetMode::AllOnline:       return L"\u5168\u90E8\u540C\u6B65";       // 全部同步
        case Hotkeys::ControlTargetMode::FixedMonitor:    return L"\u56FA\u5B9A\u663E\u793A\u5668"; // 固定显示器
        }
        return L"\u8DDF\u968F\u9F20\u6807";
    }

    struct BrightnessTargetResolution
    {
        Hotkeys::ControlTargetMode mode{Hotkeys::ControlTargetMode::CursorScreen};
        std::string configuredMonitorId{};
        bool isTargetOffline{false};
        bool preservesSavedTarget{true};
        bool blocksSilentFallback{true};

        bool operator==(BrightnessTargetResolution const&) const = default;
    };

    inline BrightnessTargetResolution ResolveBrightnessTarget(
        Hotkeys::ControlTargetConfig const& cfg,
        std::vector<std::string> const& onlineMonitorIds)
    {
        BrightnessTargetResolution res{};
        res.mode = cfg.mode;
        res.configuredMonitorId = cfg.fixedMonitorId;
        res.preservesSavedTarget = true;
        res.blocksSilentFallback = true;
        if (cfg.mode == Hotkeys::ControlTargetMode::FixedMonitor)
        {
            bool found = false;
            for (auto const& id : onlineMonitorIds)
            {
                if (!cfg.fixedMonitorId.empty() && id == cfg.fixedMonitorId)
                {
                    found = true;
                    break;
                }
            }
            res.isTargetOffline = !found;
        }
        return res;
    }

    enum class BrightnessHotkeyError : uint8_t
    {
        None = 0,
        NotBrightnessAction,
        InvalidKey,
        SystemReserved,
        ConflictWithBrightnessKey,
        ConflictWithInputSwitchKey,
        ConflictWithKvmHotkey,
        ConflictWithReservedKey,
        RegistrationFailed
    };

    enum class BrightnessRecorderEscapeResult : uint8_t
    {
        Ignored = 0,
        CancelledRecordingKeepOld,
        PassthroughTripleEscReclaim
    };

    // S05 Windows-only: strictly isolated from K02 KVM hotkey recorder.
    class BrightnessHotkeyRecorderGuard
    {
    public:
        explicit BrightnessHotkeyRecorderGuard(Hotkeys::HotkeyConfig initial = {})
            : config_(std::move(initial))
        {}

        static constexpr bool IsIsolatedFromKvmRecorder() noexcept { return true; }

        bool BeginRecording(Hotkeys::HotkeyAction action) noexcept
        {
            if (!Hotkeys::IsBrightnessAction(action))
            {
                lastError_ = BrightnessHotkeyError::NotBrightnessAction;
                errorMessage_ = L"\u4EC5\u652F\u6301\u5F55\u5236\u4EAE\u5EA6\u52A0\u6216\u4EAE\u5EA6\u51CF\u5FEB\u6377\u952E";
                return false;
            }
            activeAction_ = action;
            isRecording_ = true;
            lastError_ = BrightnessHotkeyError::None;
            errorMessage_.clear();
            return true;
        }

        BrightnessHotkeyError CommitCandidate(
            std::optional<Hotkeys::HotkeyBinding> candidate,
            uint32_t kvmToggleSoftKvmModMask,
            uint16_t kvmToggleVk,
            std::vector<Hotkeys::HotkeyBinding> const& extraReserved = {})
        {
            if (!isRecording_ || !activeAction_.has_value())
            {
                lastError_ = BrightnessHotkeyError::NotBrightnessAction;
                return lastError_;
            }

            Hotkeys::HotkeyAction const targetAction = *activeAction_;
            if (!candidate.has_value())
            {
                config_.ClearBinding(targetAction);
                isRecording_ = false;
                activeAction_.reset();
                lastError_ = BrightnessHotkeyError::None;
                errorMessage_.clear();
                registrationFailed_ = false;
                return BrightnessHotkeyError::None;
            }

            Hotkeys::HotkeyBinding const normalized(candidate->vk, candidate->modifiers);
            if (!normalized.IsValid())
            {
                lastError_ = BrightnessHotkeyError::InvalidKey;
                errorMessage_ = L"\u5FEB\u6377\u952E\u65E0\u6548\uFF0C\u8BF7\u5305\u542B Ctrl / Alt / Win \u6216\u4F7F\u7528 F1\u2013F24";
                return lastError_;
            }

            if (Detail::IsSystemReservedHotkeyMod(normalized.modifiers, normalized.vk))
            {
                lastError_ = BrightnessHotkeyError::SystemReserved;
                errorMessage_ = L"\u8BE5\u7EC4\u5408\u952E\u4E3A\u7CFB\u7EDF\u4FDD\u7559\u5FEB\u6377\u952E";
                return lastError_;
            }

            if (kvmToggleVk != 0u)
            {
                Hotkeys::HotkeyBinding const kvmNorm(
                    kvmToggleVk,
                    ConvertSoftKvmModToHotkeyMod(kvmToggleSoftKvmModMask));
                if (normalized == kvmNorm)
                {
                    lastError_ = BrightnessHotkeyError::ConflictWithKvmHotkey;
                    errorMessage_ = L"\u4E0E\u8DE8\u5C4F\u952E\u9F20\u5207\u6362\u5FEB\u6377\u952E (K02) \u51B2\u7A81";
                    return lastError_;
                }
            }

            for (auto const action : Hotkeys::kAllHotkeyActions)
            {
                if (action == targetAction) continue;
                auto const existing = config_.Binding(action);
                if (existing.has_value() && *existing == normalized)
                {
                    if (Hotkeys::IsBrightnessAction(action))
                    {
                        lastError_ = BrightnessHotkeyError::ConflictWithBrightnessKey;
                        errorMessage_ = L"\u4E0E\u53E6\u4E00\u4EAE\u5EA6\u5FEB\u6377\u952E\u51B2\u7A81";
                    }
                    else
                    {
                        lastError_ = BrightnessHotkeyError::ConflictWithInputSwitchKey;
                        errorMessage_ = L"\u4E0E\u4FE1\u53F7\u6E90\u5207\u6362\u5FEB\u6377\u952E\u51B2\u7A81";
                    }
                    return lastError_;
                }
            }

            for (auto const& reserved : extraReserved)
            {
                if (Hotkeys::HotkeyBinding(reserved.vk, reserved.modifiers) == normalized)
                {
                    lastError_ = BrightnessHotkeyError::ConflictWithReservedKey;
                    errorMessage_ = L"\u4E0E\u73B0\u6709\u5FEB\u6377\u952E\u51B2\u7A81";
                    return lastError_;
                }
            }

            config_.SetBinding(targetAction, normalized);
            isRecording_ = false;
            activeAction_.reset();
            lastError_ = BrightnessHotkeyError::None;
            errorMessage_.clear();
            registrationFailed_ = false;
            return BrightnessHotkeyError::None;
        }

        // Single Esc cancels recording while keeping old binding; 800ms 3xEsc MUST pass through.
        BrightnessRecorderEscapeResult HandleEscape(bool isTripleEscReclaim) noexcept
        {
            if (isTripleEscReclaim)
            {
                if (isRecording_)
                {
                    isRecording_ = false;
                    activeAction_.reset();
                    lastError_ = BrightnessHotkeyError::None;
                    errorMessage_.clear();
                }
                return BrightnessRecorderEscapeResult::PassthroughTripleEscReclaim;
            }
            if (isRecording_)
            {
                isRecording_ = false;
                activeAction_.reset();
                lastError_ = BrightnessHotkeyError::None;
                errorMessage_.clear();
                return BrightnessRecorderEscapeResult::CancelledRecordingKeepOld;
            }
            return BrightnessRecorderEscapeResult::Ignored;
        }

        void RecordRegistrationFailure(Hotkeys::HotkeyAction action, std::wstring error)
        {
            if (!Hotkeys::IsBrightnessAction(action)) return;
            registrationFailed_ = true;
            failedAction_ = action;
            lastError_ = BrightnessHotkeyError::RegistrationFailed;
            errorMessage_ = std::move(error);
        }

        void ClearRegistrationFailure() noexcept
        {
            registrationFailed_ = false;
            failedAction_.reset();
            if (lastError_ == BrightnessHotkeyError::RegistrationFailed)
            {
                lastError_ = BrightnessHotkeyError::None;
                errorMessage_.clear();
            }
        }

        Hotkeys::HotkeyConfig const& Config() const noexcept { return config_; }
        constexpr bool IsRecording() const noexcept { return isRecording_; }
        std::optional<Hotkeys::HotkeyAction> ActiveAction() const noexcept { return activeAction_; }
        constexpr BrightnessHotkeyError LastError() const noexcept { return lastError_; }
        constexpr bool HasRegistrationFailure() const noexcept { return registrationFailed_; }
        std::optional<Hotkeys::HotkeyAction> FailedAction() const noexcept { return failedAction_; }
        std::wstring const& ErrorMessage() const noexcept { return errorMessage_; }

    private:
        Hotkeys::HotkeyConfig config_{};
        std::optional<Hotkeys::HotkeyAction> activeAction_{};
        bool isRecording_{false};
        BrightnessHotkeyError lastError_{BrightnessHotkeyError::None};
        bool registrationFailed_{false};
        std::optional<Hotkeys::HotkeyAction> failedAction_{};
        std::wstring errorMessage_{};
    };

    // S06: Hold-to-screen-off constraints & deterministic verification helper
    struct ScreenOffConstraintSpec
    {
        int dimFloorPercent{1};
        int holdDurationMs{Brightness::kDefaultHoldDurationMs};
        int wakePercent{Brightness::kWakeBacklightLevel};
        std::wstring_view summary{
            L"\u8FDE\u964D\u505C\u5728 1%\uFF0C\u677E\u624B\u540E\u518D\u957F\u6309 3000ms \u8FDB\u5165 0% \u8F6F\u7184\u5C4F\uFF0C\u4EFB\u610F\u4EAE\u5EA6\u952E\u5524\u9192\u81F3 10%\u3002"
        };
    };

    struct ScreenOffVerificationResult
    {
        bool stopsAtOneOnContinuousDim{false};
        bool requiresReleaseBeforeCountdown{false};
        bool earlyReleaseCancelsAtOne{false};
        bool entersOffAtThreeSeconds{false};
        bool wakesToTenOnUpKey{false};
        bool wakesToTenOnDownKey{false};

        constexpr bool AllPassed() const noexcept
        {
            return stopsAtOneOnContinuousDim &&
                   requiresReleaseBeforeCountdown &&
                   earlyReleaseCancelsAtOne &&
                   entersOffAtThreeSeconds &&
                   wakesToTenOnUpKey &&
                   wakesToTenOnDownKey;
        }
    };

    inline ScreenOffVerificationResult VerifyScreenOffConstraints()
    {
        ScreenOffVerificationResult res{};
        Brightness::BrightnessScreenOffStateMachine sm(Brightness::kDefaultHoldDurationMs);

        // 1. Continuous dim from 10% stops strictly at 1% without entering countdown
        auto const a1 = sm.HandleDownPressed(false, 10);
        auto const a2 = sm.HandleDownPressed(true, 5);
        auto const a3 = sm.HandleDownPressed(true, 1);
        res.stopsAtOneOnContinuousDim =
            (a1.kind == Brightness::ScreenOffActionKind::SetBacklight && a1.backlight == 5) &&
            (a2.kind == Brightness::ScreenOffActionKind::SetBacklight && a2.backlight == 1) &&
            (a3.kind == Brightness::ScreenOffActionKind::SetBacklight && a3.backlight == 1) &&
            !sm.IsHoldingForScreenOff() && !sm.IsScreenOff();
        res.requiresReleaseBeforeCountdown = !sm.IsHoldingForScreenOff();

        // 2. Release at 1%, press again -> 3000ms countdown; early release at 2999ms cancels at 1%
        sm.HandleDownReleased();
        auto const startHold = sm.HandleDownPressed(false, 1);
        auto const tickBefore = sm.Tick(2999);
        auto const cancelEarly = sm.HandleDownReleased();
        res.earlyReleaseCancelsAtOne =
            (startHold.kind == Brightness::ScreenOffActionKind::StartHoldCountdown && startHold.durationMs == 3000) &&
            (tickBefore.kind == Brightness::ScreenOffActionKind::UpdateHoldCountdown && tickBefore.remainingSeconds == 1) &&
            (cancelEarly.kind == Brightness::ScreenOffActionKind::CancelHoldCountdown && cancelEarly.restoreHudAtOne) &&
            !sm.IsScreenOff();

        // 3. Hold full 3000ms -> EnterScreenOff (0%)
        auto const startHold2 = sm.HandleDownPressed(false, 1);
        auto const enterOff = sm.Tick(3000);
        sm.HandleDownReleased();
        res.entersOffAtThreeSeconds =
            (startHold2.kind == Brightness::ScreenOffActionKind::StartHoldCountdown) &&
            (enterOff.kind == Brightness::ScreenOffActionKind::EnterScreenOff && enterOff.backlight == 0) &&
            sm.IsScreenOff();

        // 4. Wake to 10% via BrightnessUp
        auto const wakeUp = sm.HandleUpPressed(false, 0);
        sm.HandleUpReleased();
        res.wakesToTenOnUpKey =
            (wakeUp.kind == Brightness::ScreenOffActionKind::SetBacklight && wakeUp.backlight == 10) &&
            !sm.IsScreenOff();

        // 5. Re-enter off and wake to 10% via BrightnessDown
        sm.HandleDownPressed(false, 1);
        sm.Tick(3000);
        sm.HandleDownReleased();
        auto const wakeDown = sm.HandleDownPressed(false, 0);
        sm.HandleDownReleased();
        res.wakesToTenOnDownKey =
            (wakeDown.kind == Brightness::ScreenOffActionKind::SetBacklight && wakeDown.backlight == 10) &&
            !sm.IsScreenOff();

        return res;
    }

    // System-04 (S08 / S09 / S10): Windows update flow state machine.
    // S10 macOS signature degradation confirmation is strictly disabled on Windows.
    enum class UpdatePhase : uint8_t
    {
        Idle = 0,
        Checking,
        UpToDate,
        Available,
        Downloading,
        Verifying,
        Installing,
        Failed
    };

    class WindowsUpdateFlowModel
    {
    public:
        static constexpr bool ShowsMacSignatureDegradationAlert() noexcept { return false; }

        explicit WindowsUpdateFlowModel(std::wstring currentVersion = {})
            : currentVersion_(std::move(currentVersion)),
              manualDownloadUrl_(kFallbackReleasesUrl)
        {}

        void BeginCheck() noexcept
        {
            phase_ = UpdatePhase::Checking;
            canCancel_ = false;
            isVerified_ = false;
            installerLaunchFailed_ = false;
            downloadProgressPermille_ = 0;
            errorMessage_.clear();
        }

        void FinishUpToDate() noexcept
        {
            phase_ = UpdatePhase::UpToDate;
            canCancel_ = false;
            isVerified_ = false;
            installerLaunchFailed_ = false;
            downloadProgressPermille_ = 0;
            errorMessage_.clear();
        }

        void FinishAvailable(
            std::wstring version,
            std::wstring releaseNotes = {},
            std::wstring manualUrl = {})
        {
            phase_ = UpdatePhase::Available;
            availableVersion_ = std::move(version);
            releaseNotes_ = std::move(releaseNotes);
            if (!manualUrl.empty()) manualDownloadUrl_ = std::move(manualUrl);
            else manualDownloadUrl_ = std::wstring(kFallbackReleasesUrl);
            canCancel_ = false;
            isVerified_ = false;
            installerLaunchFailed_ = false;
            downloadProgressPermille_ = 0;
            errorMessage_.clear();
        }

        bool BeginDownload() noexcept
        {
            if (phase_ != UpdatePhase::Available && phase_ != UpdatePhase::Failed) return false;
            phase_ = UpdatePhase::Downloading;
            canCancel_ = true;
            isVerified_ = false;
            installerLaunchFailed_ = false;
            downloadProgressPermille_ = 0;
            errorMessage_.clear();
            return true;
        }

        // Even at 1000 permille (100%), isVerified MUST remain false until verification completes.
        void UpdateDownloadProgress(int permille) noexcept
        {
            if (phase_ != UpdatePhase::Downloading) return;
            downloadProgressPermille_ = std::clamp(permille, 0, 1000);
            isVerified_ = false;
        }

        bool BeginVerifying() noexcept
        {
            if (phase_ != UpdatePhase::Downloading) return false;
            phase_ = UpdatePhase::Verifying;
            downloadProgressPermille_ = 1000;
            canCancel_ = false;
            isVerified_ = false;
            return true;
        }

        bool BeginInstalling() noexcept
        {
            if (phase_ != UpdatePhase::Verifying) return false;
            phase_ = UpdatePhase::Installing;
            canCancel_ = false;
            isVerified_ = true;
            installerLaunchFailed_ = false;
            return true;
        }

        bool CancelDownload() noexcept
        {
            if (phase_ != UpdatePhase::Downloading || !canCancel_) return false;
            phase_ = availableVersion_.empty() ? UpdatePhase::Idle : UpdatePhase::Available;
            canCancel_ = false;
            isVerified_ = false;
            downloadProgressPermille_ = 0;
            return true;
        }

        void Fail(std::wstring error, bool isInstallerLaunchFailure = false)
        {
            phase_ = UpdatePhase::Failed;
            canCancel_ = false;
            isVerified_ = false;
            installerLaunchFailed_ = isInstallerLaunchFailure;
            errorMessage_ = std::move(error);
            if (manualDownloadUrl_.empty()) manualDownloadUrl_ = std::wstring(kFallbackReleasesUrl);
        }

        constexpr UpdatePhase Phase() const noexcept { return phase_; }
        std::wstring const& CurrentVersion() const noexcept { return currentVersion_; }
        std::wstring const& AvailableVersion() const noexcept { return availableVersion_; }
        std::wstring const& ReleaseNotes() const noexcept { return releaseNotes_; }
        std::wstring const& ManualDownloadUrl() const noexcept { return manualDownloadUrl_; }
        constexpr int DownloadProgressPermille() const noexcept { return downloadProgressPermille_; }
        constexpr bool CanCancel() const noexcept { return canCancel_; }
        constexpr bool HidesCancelButton() const noexcept { return !canCancel_; }
        constexpr bool IsVerified() const noexcept { return isVerified_; }
        constexpr bool InstallerLaunchFailed() const noexcept { return installerLaunchFailed_; }
        std::wstring const& ErrorMessage() const noexcept { return errorMessage_; }
        bool ShowsManualDownloadLink() const noexcept
        {
            return phase_ == UpdatePhase::Failed && !manualDownloadUrl_.empty();
        }

    private:
        UpdatePhase phase_{UpdatePhase::Idle};
        std::wstring currentVersion_{};
        std::wstring availableVersion_{};
        std::wstring releaseNotes_{};
        std::wstring manualDownloadUrl_{};
        int downloadProgressPermille_{0};
        bool canCancel_{false};
        bool isVerified_{false};
        bool installerLaunchFailed_{false};
        std::wstring errorMessage_{};
    };

    // System-05 (S11 vs D27): Diagnostics & logs state model.
    // Strictly separated from D27 compatibility report (Display-11).
    enum class DiagnosticActionKind : uint8_t
    {
        ToggleVerboseLogging = 0,
        OpenLogDirectory,
        ExportLogs,
        RequestClearLogs,
        ConfirmClearLogs,
        CancelClearLogs,
        CopyCompatibilityReportD27,
        ExportCompatibilityReportD27
    };

    inline constexpr bool IsCompatibilityReportAction(DiagnosticActionKind kind) noexcept
    {
        return kind == DiagnosticActionKind::CopyCompatibilityReportD27 ||
               kind == DiagnosticActionKind::ExportCompatibilityReportD27;
    }

    enum class LogExportOutcome : uint8_t
    {
        None = 0,
        Cancelled,
        Failed,
        Exported
    };

    enum class ClearLogsState : uint8_t
    {
        Idle = 0,
        AwaitingConfirmation,
        Cleared,
        Cancelled
    };

    inline std::wstring FormatLogSize(uint64_t bytes)
    {
        constexpr uint64_t kOneKb = 1024ull;
        constexpr uint64_t kOneMb = 1024ull * 1024ull;
        if (bytes == 0ull) return L"0 KB";
        if (bytes < kOneMb)
        {
            uint64_t const kb = std::max<uint64_t>(1ull, (bytes + kOneKb - 1ull) / kOneKb);
            return std::to_wstring(kb) + L" KB";
        }
        uint64_t const tenths = (bytes * 10ull + (kOneMb / 2ull)) / kOneMb;
        return std::to_wstring(tenths / 10ull) + L"." + std::to_wstring(tenths % 10ull) + L" MB";
    }

    class WindowsDiagnosticsModel
    {
    public:
        explicit WindowsDiagnosticsModel(uint64_t initialBytes = 0ull, bool verbose = false) noexcept
            : totalLogBytes_(initialBytes),
              verboseLoggingEnabled_(verbose)
        {}

        void SetLogBytes(uint64_t bytes) noexcept { totalLogBytes_ = bytes; }
        void SetVerboseLogging(bool enabled) noexcept { verboseLoggingEnabled_ = enabled; }

        void RequestOpenLogDirectory() noexcept
        {
            ++openDirectoryCount_;
        }

        void RecordExportCancelled() noexcept
        {
            lastExportOutcome_ = LogExportOutcome::Cancelled;
            lastExportError_.clear();
        }

        void RecordExportFailed(std::wstring error)
        {
            lastExportOutcome_ = LogExportOutcome::Failed;
            lastExportError_ = std::move(error);
        }

        void RecordExported(std::wstring path)
        {
            lastExportOutcome_ = LogExportOutcome::Exported;
            lastExportPath_ = std::move(path);
            lastExportError_.clear();
        }

        void RequestClearLogs() noexcept
        {
            clearState_ = ClearLogsState::AwaitingConfirmation;
        }

        void CancelClearLogs() noexcept
        {
            if (clearState_ == ClearLogsState::AwaitingConfirmation)
            {
                clearState_ = ClearLogsState::Cancelled;
            }
        }

        bool ConfirmClearLogs() noexcept
        {
            if (clearState_ != ClearLogsState::AwaitingConfirmation) return false;
            clearState_ = ClearLogsState::Cleared;
            totalLogBytes_ = 0ull;
            ++clearExecutionCount_;
            return true;
        }

        bool RecordCompatibilityReportD27(
            DiagnosticActionKind action,
            bool succeeded,
            std::wstring statusMessage)
        {
            if (!IsCompatibilityReportAction(action)) return false;
            lastCompatReportAction_ = action;
            lastCompatReportSucceeded_ = succeeded;
            lastCompatReportStatus_ = std::move(statusMessage);
            return true;
        }

        constexpr uint64_t TotalLogBytes() const noexcept { return totalLogBytes_; }
        std::wstring FormattedLogSize() const { return FormatLogSize(totalLogBytes_); }
        constexpr bool VerboseLoggingEnabled() const noexcept { return verboseLoggingEnabled_; }
        constexpr uint32_t OpenDirectoryCount() const noexcept { return openDirectoryCount_; }
        constexpr LogExportOutcome LastExportOutcome() const noexcept { return lastExportOutcome_; }
        std::wstring const& LastExportPath() const noexcept { return lastExportPath_; }
        std::wstring const& LastExportError() const noexcept { return lastExportError_; }
        constexpr ClearLogsState CurrentClearState() const noexcept { return clearState_; }
        constexpr uint32_t ClearExecutionCount() const noexcept { return clearExecutionCount_; }
        std::optional<DiagnosticActionKind> LastCompatReportAction() const noexcept { return lastCompatReportAction_; }
        constexpr bool LastCompatReportSucceeded() const noexcept { return lastCompatReportSucceeded_; }
        std::wstring const& LastCompatReportStatus() const noexcept { return lastCompatReportStatus_; }

    private:
        uint64_t totalLogBytes_{0ull};
        bool verboseLoggingEnabled_{false};
        uint32_t openDirectoryCount_{0u};
        LogExportOutcome lastExportOutcome_{LogExportOutcome::None};
        std::wstring lastExportPath_{};
        std::wstring lastExportError_{};
        ClearLogsState clearState_{ClearLogsState::Idle};
        uint32_t clearExecutionCount_{0u};
        std::optional<DiagnosticActionKind> lastCompatReportAction_{};
        bool lastCompatReportSucceeded_{false};
        std::wstring lastCompatReportStatus_{};
    };
} // namespace UIP4AudioSettings
