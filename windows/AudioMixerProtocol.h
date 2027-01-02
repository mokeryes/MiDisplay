#pragma once

// MiDisplay 跨设备三栏音频混合器 — 纯 C++20 跨平台领域模型、0x40..0x46 JSON 编解码与 MDA1 UDP 媒体帧。
// 零 Win32 强依赖，可在 macOS clang++ -std=c++20 -Wall -Wextra -Werror 与 Windows MSVC /std:c++20 /W4 下零警告编译。

#include "LanScanner.h"
#include "PeerProtocol.h"
#include "PhysicalTopology.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace AudioMixer
{
    // =========================================================================
    // 1. 常量与领域枚举（与 macOS AudioMixerModels.swift 100% 镜像）
    // =========================================================================

    inline constexpr size_t kUdpHeaderBytes = 32;
    inline constexpr size_t kSessionKeyBytes = 16;
    inline constexpr size_t kMaxUnfragmentedUdpBytes = 1280;
    inline constexpr uint8_t kAudioMediaVersion = 1;
    inline constexpr uint32_t kDefaultSampleRateHz = 48000;
    inline constexpr uint16_t kDefaultFrameSamples5ms = 240;
    inline constexpr uint16_t kDefaultFrameSamples10ms = 480;

    // The 0x35 clock uses QPC on Windows and continuous time on macOS.
    // Use the existing canonical axis on the wire, and local time for the
    // Rust renderer. Only translate before sealing or after authentication.
    inline std::optional<int64_t> MediaClockOffset(
        std::string_view localId, std::string_view peerId, std::string_view peerOs,
        bool synchronized, int64_t peerMinusLocalUs) noexcept
    {
        if (peerOs.empty() || peerId.empty()) return std::nullopt;
        if (PeerProtocol::PeerClockSync::IsLocalCanonicalTimelineAnchor(
                "windows", peerOs, localId, peerId)) return 0;
        if (!synchronized) return std::nullopt;
        return peerMinusLocalUs;
    }

    inline void MapMediaTimestamp(uint8_t* packet, std::optional<int64_t> offset,
                                  bool outbound, int64_t arrivalUs = 0) noexcept
    {
        // No common clock yet. Disable absolute PTS priming until warmup.
        if (!offset)
        {
            PeerProtocol::WriteBe32(packet + 24, 0);
            if (!outbound) PeerProtocol::WriteBeInt64(packet + 16, arrivalUs);
            return;
        }
        auto const ts = PeerProtocol::ReadBe64(packet + 16);
        auto const delta = static_cast<uint64_t>(*offset);
        PeerProtocol::WriteBe64(packet + 16, outbound ? ts + delta : ts - delta);
    }

    inline constexpr int kDefaultMicRestoreVolume = 70;
    inline constexpr int kDefaultHostRestoreVolume = 60;
    inline constexpr int kDefaultOutputRestoreVolume = 40;

    enum class AudioEndpointKind : int
    {
        BuiltInMic = 0,
        HeadsetMic = 1,
        ExternalMic = 2,
        BuiltInSpeaker = 3,
        Headphones = 4,
        ExternalSpeaker = 5,
        DisplaySpeaker = 6,
    };

    inline constexpr std::string_view ToString(AudioEndpointKind kind) noexcept
    {
        switch (kind)
        {
        case AudioEndpointKind::BuiltInMic: return "builtInMic";
        case AudioEndpointKind::HeadsetMic: return "headsetMic";
        case AudioEndpointKind::ExternalMic: return "externalMic";
        case AudioEndpointKind::BuiltInSpeaker: return "builtInSpeaker";
        case AudioEndpointKind::Headphones: return "headphones";
        case AudioEndpointKind::ExternalSpeaker: return "externalSpeaker";
        case AudioEndpointKind::DisplaySpeaker: return "displaySpeaker";
        }
        return "builtInSpeaker";
    }

    inline std::optional<AudioEndpointKind> ParseAudioEndpointKind(std::string_view s) noexcept
    {
        if (s == "builtInMic") return AudioEndpointKind::BuiltInMic;
        if (s == "headsetMic") return AudioEndpointKind::HeadsetMic;
        if (s == "externalMic") return AudioEndpointKind::ExternalMic;
        if (s == "builtInSpeaker") return AudioEndpointKind::BuiltInSpeaker;
        if (s == "headphones") return AudioEndpointKind::Headphones;
        if (s == "externalSpeaker") return AudioEndpointKind::ExternalSpeaker;
        if (s == "displaySpeaker") return AudioEndpointKind::DisplaySpeaker;
        return std::nullopt;
    }

    inline constexpr bool IsPersonalHeadphoneOutput(AudioEndpointKind kind) noexcept
    {
        return kind == AudioEndpointKind::Headphones;
    }

    inline constexpr bool IsLoudspeakerOutput(AudioEndpointKind kind) noexcept
    {
        return kind == AudioEndpointKind::BuiltInSpeaker
            || kind == AudioEndpointKind::ExternalSpeaker
            || kind == AudioEndpointKind::DisplaySpeaker;
    }

    // 统一收音接收开关默认值：缺失键一律返回 false（显式点击麦 + 才开启收音，防止空载误开麦/拉起 HFP）
    inline bool ResolveMicReceiveEnabled(
        std::map<std::string, bool> const& micReceivers,
        std::string const& hostId)
    {
        auto const it = micReceivers.find(hostId);
        return (it != micReceivers.end()) ? it->second : false;
    }

    // 固定物理归属分组排序：发声设备种类固定优先级（完全不依赖 muted/volume/isActive）
    inline constexpr int OutputKindSortRank(AudioEndpointKind kind) noexcept
    {
        switch (kind)
        {
        case AudioEndpointKind::BuiltInSpeaker:  return 0;
        case AudioEndpointKind::Headphones:      return 1;
        case AudioEndpointKind::DisplaySpeaker:  return 2;
        case AudioEndpointKind::ExternalSpeaker: return 3;
        case AudioEndpointKind::BuiltInMic:
        case AudioEndpointKind::HeadsetMic:
        case AudioEndpointKind::ExternalMic:
            return 4;
        }
        return 5;
    }

    inline int CompareAsciiCaseInsensitive(std::string_view a, std::string_view b) noexcept
    {
        size_t const n = (std::min)(a.size(), b.size());
        for (size_t i = 0; i < n; ++i)
        {
            unsigned char ca = static_cast<unsigned char>(a[i]);
            unsigned char cb = static_cast<unsigned char>(b[i]);
            if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca - 'A' + 'a');
            if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb - 'A' + 'a');
            if (ca != cb)
            {
                return (ca < cb) ? -1 : 1;
            }
        }
        if (a.size() != b.size())
        {
            return (a.size() < b.size()) ? -1 : 1;
        }
        return 0;
    }

    enum class OutputGainControlMode : int
    {
        OsEndpointHardware = 0,
        SmartMonitorBleAdb = 1,
        DdcHardwareVcp62 = 2,
        PureSoftwareDigital = 3,
    };

    inline constexpr std::string_view ToString(OutputGainControlMode mode) noexcept
    {
        switch (mode)
        {
        case OutputGainControlMode::OsEndpointHardware: return "osEndpointHardware";
        case OutputGainControlMode::SmartMonitorBleAdb: return "smartMonitorBleAdb";
        case OutputGainControlMode::DdcHardwareVcp62: return "ddcHardwareVcp62";
        case OutputGainControlMode::PureSoftwareDigital: return "pureSoftwareDigital";
        }
        return "osEndpointHardware";
    }

    inline std::optional<OutputGainControlMode> ParseOutputGainControlMode(std::string_view s) noexcept
    {
        if (s == "osEndpointHardware") return OutputGainControlMode::OsEndpointHardware;
        if (s == "smartMonitorBleAdb") return OutputGainControlMode::SmartMonitorBleAdb;
        if (s == "ddcHardwareVcp62") return OutputGainControlMode::DdcHardwareVcp62;
        if (s == "pureSoftwareDigital") return OutputGainControlMode::PureSoftwareDigital;
        return std::nullopt;
    }

    enum class AudioStreamKind : uint8_t
    {
        HostSystemAudio = 0x01,
        GlobalActiveMic = 0x02,
    };

    enum class AudioCodecKind : uint8_t
    {
        Pcm16Le48k = 0,
        Opus48k = 1,
        Pcm24Reserved = 2,
    };

    // =========================================================================
    // 2. 核心领域结构体
    // =========================================================================

    inline std::string MakeDeviceGlobalId(std::string_view hostId, std::string_view platformUid)
    {
        std::string out;
        out.reserve(hostId.size() + 2 + platformUid.size());
        out.append(hostId);
        out.append("::");
        out.append(platformUid);
        return out;
    }

    // FNV-1a 32-bit 非零短主机 ID（0 时回退为 1）
    inline constexpr uint32_t DeriveHostShortId(std::string_view hostId) noexcept
    {
        uint32_t hash = 2166136261u;
        for (char c : hostId)
        {
            hash ^= static_cast<uint8_t>(c);
            hash *= 16777619u;
        }
        return hash == 0u ? 1u : hash;
    }

    struct AudioEndpointDescriptor
    {
        std::string globalId;
        std::string hostId;
        std::string hostShortName;
        std::string platformUid;
        std::string displayName;
        bool isInput{ false };
        AudioEndpointKind kind{ AudioEndpointKind::BuiltInSpeaker };
        OutputGainControlMode gainMode{ OutputGainControlMode::OsEndpointHardware };
        std::optional<std::string> linkedDisplayKey;
        std::optional<std::string> physicalDisplayKey; // 规范物理拓扑 PeerDisplayDescriptor.displayKey
        bool isOnline{ true };
        bool isSuspendedByDisconnect{ false };

        bool operator==(AudioEndpointDescriptor const&) const = default;
    };

    // 按物理连接归属主机固定分组与稳定排序（完全不依赖 muted / volume / isActive）
    // - 主机分组：本机（hostId == localHostId）排第 0 组；对端主机按 hostShortName（ASCII 忽略大小写）-> hostId 升序
    // - 发声设备组内：OutputKindSortRank(kind) -> displayName（ASCII 忽略大小写）-> platformUid -> globalId
    // - 麦克风组内：displayName（ASCII 忽略大小写）-> platformUid -> globalId
    inline bool CompareEndpointsByHostAndKind(
        AudioEndpointDescriptor const& a,
        AudioEndpointDescriptor const& b,
        std::string_view localHostId) noexcept
    {
        bool const aLocal = (!localHostId.empty() && a.hostId == localHostId);
        bool const bLocal = (!localHostId.empty() && b.hostId == localHostId);
        if (aLocal != bLocal)
        {
            return aLocal;
        }
        if (!aLocal && a.hostId != b.hostId)
        {
            int const hostNameCmp = CompareAsciiCaseInsensitive(a.hostShortName, b.hostShortName);
            if (hostNameCmp != 0)
            {
                return hostNameCmp < 0;
            }
            return a.hostId < b.hostId;
        }

        if (!a.isInput && !b.isInput)
        {
            int const rankA = OutputKindSortRank(a.kind);
            int const rankB = OutputKindSortRank(b.kind);
            if (rankA != rankB)
            {
                return rankA < rankB;
            }
        }
        else if (a.isInput != b.isInput)
        {
            return a.isInput;
        }

        int const nameCmp = CompareAsciiCaseInsensitive(a.displayName, b.displayName);
        if (nameCmp != 0)
        {
            return nameCmp < 0;
        }
        if (a.platformUid != b.platformUid)
        {
            return a.platformUid < b.platformUid;
        }
        return a.globalId < b.globalId;
    }

    inline void SortEndpointsByPhysicalHostStable(
        std::vector<AudioEndpointDescriptor>& endpoints,
        std::string_view localHostId)
    {
        std::stable_sort(
            endpoints.begin(),
            endpoints.end(),
            [localHostId](AudioEndpointDescriptor const& a, AudioEndpointDescriptor const& b) noexcept {
                return CompareEndpointsByHostAndKind(a, b, localHostId);
            });
    }

    struct EntityVersionStamp
    {
        uint64_t lamportSeq{ 0 };
        std::string writerHostId;

        bool operator==(EntityVersionStamp const&) const = default;

        bool operator<(EntityVersionStamp const& rhs) const noexcept
        {
            if (lamportSeq != rhs.lamportSeq)
            {
                return lamportSeq < rhs.lamportSeq;
            }
            return writerHostId < rhs.writerHostId;
        }

        bool operator>(EntityVersionStamp const& rhs) const noexcept { return rhs < *this; }
        bool operator<=(EntityVersionStamp const& rhs) const noexcept { return !(rhs < *this); }
        bool operator>=(EntityVersionStamp const& rhs) const noexcept { return !(*this < rhs); }
    };

    using LamportStamp = EntityVersionStamp;

    struct VolumeMuteState
    {
        int volume{ 50 };
        int preMuteVolume{ 50 };
        bool muted{ false };
        EntityVersionStamp stamp{};

        bool operator==(VolumeMuteState const&) const = default;
    };

    inline void NormalizeHostSourceState(VolumeMuteState& st) noexcept
    {
        int const vol = std::clamp(st.volume, 0, 100);
        int const pre = std::clamp(st.preMuteVolume, 0, 100);
        int effective = vol > 0 ? vol : (pre > 0 ? pre : kDefaultHostRestoreVolume);
        effective = std::clamp(effective, 1, 100);
        st.volume = effective;
        st.preMuteVolume = effective;
        st.muted = false;
    }

    struct DistributedAudioMixerState
    {
        std::optional<std::string> activeMicGlobalId;
        EntityVersionStamp activeMicSelectionStamp{};
        std::map<std::string, VolumeMuteState> micStates;
        std::map<std::string, bool> micReceivers;
        std::map<std::string, EntityVersionStamp> micReceiverStamps;
        std::map<std::string, VolumeMuteState> hostSources;
        std::map<std::string, VolumeMuteState> outputDevices;
        std::map<std::string, std::vector<std::string>> outputRoutes;
        std::map<std::string, EntityVersionStamp> outputRouteStamps;
        std::vector<std::string> lastActiveOutputSet;
        std::map<std::string, std::vector<std::string>> lastActiveOutputSetByHost;

        bool operator==(DistributedAudioMixerState const&) const = default;
    };

    using MixerState = DistributedAudioMixerState;

    inline constexpr std::string_view TrimAsciiWhitespaceView(std::string_view raw) noexcept
    {
        size_t start = 0u;
        size_t end = raw.size();
        while (start < end
            && (raw[start] == ' ' || raw[start] == '\t' || raw[start] == '\r'
                || raw[start] == '\n' || raw[start] == '\v' || raw[start] == '\f'))
        {
            ++start;
        }
        while (end > start
            && (raw[end - 1u] == ' ' || raw[end - 1u] == '\t' || raw[end - 1u] == '\r'
                || raw[end - 1u] == '\n' || raw[end - 1u] == '\v' || raw[end - 1u] == '\f'))
        {
            --end;
        }
        return raw.substr(start, end - start);
    }

    inline std::string TrimAsciiWhitespace(std::string_view raw)
    {
        auto const v = TrimAsciiWhitespaceView(raw);
        return std::string(v.data(), v.size());
    }

    // 规范化单台输出设备接入的主机 ID 列表：去首尾空白、过滤空串、去重、ASCII 升序
    inline std::vector<std::string> NormalizeRoutedHostIds(std::vector<std::string> const& rawHostIds)
    {
        std::vector<std::string> out;
        out.reserve(rawHostIds.size());
        for (auto const& raw : rawHostIds)
        {
            std::string trimmed = TrimAsciiWhitespace(raw);
            if (!trimmed.empty())
            {
                out.push_back(std::move(trimmed));
            }
        }
        std::sort(out.begin(), out.end());
        out.erase(std::unique(out.begin(), out.end()), out.end());
        return out;
    }

    // =========================================================================
    // 3. 乘法级联防双重衰减拆分算子、液态手势数学与状态机
    // =========================================================================

    struct CascadeGainSplit
    {
        float digitalStreamMultiplier{ 0.0f };
        int hardwareTargetPercent{ 100 };
        bool hardwareMuted{ false };
        float effectiveAcousticPercent{ 0.0f };
    };

    inline CascadeGainSplit ComputeCascadeGainSplit(
        int hostVol,
        bool hostMuted,
        int outputVol,
        bool outputMuted,
        OutputGainControlMode gainMode) noexcept
    {
        int const clampedHost = std::clamp(hostVol, 0, 100);
        int const clampedOut = std::clamp(outputVol, 0, 100);
        float const hostRatio = hostMuted ? 0.0f : static_cast<float>(clampedHost) / 100.0f;
        float const outRatio = outputMuted ? 0.0f : static_cast<float>(clampedOut) / 100.0f;

        CascadeGainSplit res{};
        res.effectiveAcousticPercent = hostRatio * outRatio * 100.0f;
        res.hardwareMuted = outputMuted;

        if (gainMode == OutputGainControlMode::PureSoftwareDigital)
        {
            res.hardwareTargetPercent = 100;
            res.digitalStreamMultiplier = hostRatio * outRatio;
        }
        else
        {
            res.hardwareTargetPercent = clampedOut;
            res.digitalStreamMultiplier = outputMuted ? 0.0f : hostRatio;
        }
        return res;
    }

    struct LiquidScrubMath
    {
        static constexpr double kDragThresholdPt = 5.0;

        struct ScrubSample
        {
            bool isDragging{ false };
            int nextVolume{ 0 };
            bool muted{ false };
        };

        static ScrubSample ComputeMove(
            double deltaX,
            double tileWidth,
            int startVolume,
            bool wasDragging) noexcept
        {
            int const clampedStart = std::clamp(startVolume, 0, 100);
            bool const dragging = wasDragging || (std::fabs(deltaX) >= kDragThresholdPt);
            if (!dragging)
            {
                return ScrubSample{ false, clampedStart, clampedStart <= 0 };
            }
            double const span = std::max(100.0, 0.85 * tileWidth);
            double const raw = static_cast<double>(clampedStart) + (deltaX / span) * 100.0;
            int const nextVol = std::clamp(static_cast<int>(std::llround(raw)), 0, 100);
            return ScrubSample{ true, nextVol, nextVol == 0 };
        }

        static constexpr bool IsTapOnPointerUp(bool wasDragging) noexcept
        {
            return !wasDragging;
        }
    };

    // =========================================================================
    // 4. 0x40..0x46 控制面 JSON 报文结构与编解码
    // =========================================================================

    struct AudioSessionHelloPacket
    {
        int v{ 1 };
        std::string hostId;
        uint32_t hostShortId{ 0 };
        uint16_t udpMediaPort{ PeerProtocol::kUdpAudioMediaPort };
        std::string sessionKeyHex;
        std::vector<std::string> capabilities;
        std::string osVersion;
        // 可选单向回握请求标记（旧版自动忽略）：对端缺失本端会话时置 true，收到后回发一次本端 0x40（requestReply=false），严格 1-RTT 收敛零循环
        bool requestReply{ false };

        bool operator==(AudioSessionHelloPacket const&) const = default;
    };

    struct PeerAudioHelloFingerprint
    {
        std::string sessionKeyHex;
        uint16_t udpMediaPort{ 0 };
        uint32_t hostShortId{ 0 };

        bool operator==(PeerAudioHelloFingerprint const&) const = default;
    };

    inline constexpr uint64_t kAudioHelloSelfHealCooldownMs = 3000u;

    // 收到对端 0x40 AudioSessionHello 时，判定是否应回发一次本端既有密钥 0x40（requestReply=false）
    inline bool ShouldReplyToAudioSessionHello(
        std::optional<PeerAudioHelloFingerprint> const& previous,
        PeerAudioHelloFingerprint const& incoming,
        bool incomingRequestReply) noexcept
    {
        if (incomingRequestReply)
        {
            return true;
        }
        if (!previous.has_value())
        {
            return true;
        }
        return *previous != incoming;
    }

    // 缺失对端音频会话时的运行期自愈限频门控（默认 3000ms 冷却）
    inline bool ShouldSendSelfHealAudioHello(
        uint64_t nowMs,
        uint64_t lastAttemptMs,
        uint64_t cooldownMs = kAudioHelloSelfHealCooldownMs) noexcept
    {
        if (lastAttemptMs == 0u)
        {
            return true;
        }
        return nowMs >= lastAttemptMs && (nowMs - lastAttemptMs) >= cooldownMs;
    }

    struct AudioCatalogSyncPacket
    {
        std::string hostId;
        uint64_t catalogRev{ 0 };
        bool hasVirtualMicSink{ false };
        std::string virtualMicName;
        std::vector<AudioEndpointDescriptor> mics;
        std::vector<AudioEndpointDescriptor> outputs;

        bool operator==(AudioCatalogSyncPacket const&) const = default;
    };

    struct AudioMixerStateSyncPacket
    {
        uint64_t stateEpoch{ 0 };
        std::string writerHostId;
        std::optional<std::string> activeMicId;
        EntityVersionStamp activeMicSelectionStamp{};
        bool micMuted{ false };
        int micVolume{ kDefaultMicRestoreVolume };
        std::map<std::string, VolumeMuteState> micStates;
        std::vector<std::string> micReceiverHostIds;
        std::map<std::string, bool> micReceivers;
        std::map<std::string, EntityVersionStamp> micReceiverStamps;
        std::map<std::string, VolumeMuteState> hostStates;
        std::map<std::string, VolumeMuteState> outputStates;
        std::map<std::string, std::vector<std::string>> outputRoutes;
        std::map<std::string, EntityVersionStamp> outputRouteStamps;
        bool hasExplicitOutputRoutes{ false };

        bool operator==(AudioMixerStateSyncPacket const&) const = default;
    };

    // 计算 0x42 全量状态同步包中所有实体版本戳的最大 lamportSeq（修复 XPLAT-P0-1，含 outputRouteStamps）
    inline uint64_t MaxEntityLamportSeq(AudioMixerStateSyncPacket const& packet) noexcept
    {
        uint64_t maxSeq = packet.activeMicSelectionStamp.lamportSeq;
        for (auto const& [id, st] : packet.micStates)
        {
            (void)id;
            if (st.stamp.lamportSeq > maxSeq) maxSeq = st.stamp.lamportSeq;
        }
        for (auto const& [id, stamp] : packet.micReceiverStamps)
        {
            (void)id;
            if (stamp.lamportSeq > maxSeq) maxSeq = stamp.lamportSeq;
        }
        for (auto const& [id, st] : packet.hostStates)
        {
            (void)id;
            if (st.stamp.lamportSeq > maxSeq) maxSeq = st.stamp.lamportSeq;
        }
        for (auto const& [id, st] : packet.outputStates)
        {
            (void)id;
            if (st.stamp.lamportSeq > maxSeq) maxSeq = st.stamp.lamportSeq;
        }
        for (auto const& [id, stamp] : packet.outputRouteStamps)
        {
            (void)id;
            if (stamp.lamportSeq > maxSeq) maxSeq = stamp.lamportSeq;
        }
        return maxSeq;
    }

    // 0x44 AudioGlobalVolumeStep 跨平台滑窗去重器（保留最近 64 个非零 eventId）
    class AudioEventDedupWindow
    {
    public:
        static constexpr size_t kCapacity = 64u;

        void Reset() noexcept
        {
            m_ring.fill(0u);
            m_count = 0u;
            m_cursor = 0u;
        }

        // 返回 true 表示未见过该 eventId 并已登记；false 表示重复事件应丢弃
        bool Accept(uint64_t eventId) noexcept
        {
            if (eventId == 0u)
            {
                return true;
            }
            for (size_t i = 0u; i < m_count; ++i)
            {
                if (m_ring[i] == eventId)
                {
                    return false;
                }
            }
            m_ring[m_cursor] = eventId;
            m_cursor = (m_cursor + 1u) % kCapacity;
            if (m_count < kCapacity)
            {
                ++m_count;
            }
            return true;
        }

    private:
        std::array<uint64_t, kCapacity> m_ring{};
        size_t m_count{ 0u };
        size_t m_cursor{ 0u };
    };

    // =========================================================================
    // 3.5 RC-1 IPv6 Link-Local scope 格式化/校验与 RC-2 Windows 默认输出策略（纯 C++20 可单测）
    // =========================================================================

    inline std::string FormatScopedUdpTarget(std::string_view ip, uint32_t scopeId)
    {
        auto const split = LanScanner::SplitScopedIP(ip);
        if (split.address.empty())
        {
            return {};
        }
        if (LanScanner::IsIPv6LinkLocal(split.address))
        {
            if (!split.scope.empty())
            {
                return split.address + "%" + split.scope;
            }
            if (scopeId != 0u)
            {
                return split.address + "%" + std::to_string(scopeId);
            }
            return split.address;
        }
        return split.address;
    }

    inline bool ValidateUdpTargetAddress(std::string_view ip) noexcept
    {
        if (ip.empty())
        {
            return false;
        }
        if (LanScanner::ParseIPv4(ip).has_value())
        {
            return true;
        }
        if (!LanScanner::IsValidIPv6Address(ip))
        {
            return false;
        }
        if (LanScanner::IsIPv6LinkLocal(ip))
        {
            size_t const pct = ip.find('%');
            if (pct == std::string_view::npos)
            {
                return false;
            }
            std::string_view const scope = ip.substr(pct + 1u);
            if (scope.empty())
            {
                return false;
            }
            bool allDigits = true;
            uint64_t numericVal = 0u;
            for (char ch : scope)
            {
                if (ch < '0' || ch > '9')
                {
                    allDigits = false;
                    break;
                }
                numericVal = numericVal * 10u + static_cast<uint64_t>(ch - '0');
            }
            if (allDigits && numericVal == 0u)
            {
                return false;
            }
        }
        return true;
    }

    struct WindowsDefaultOutputRoutingDecision
    {
        bool defaultSlotUsesLocalLoopback{ false };
        bool needDefaultRenderSlot{ false };
        bool needLocalAecRefFromDefault{ false };
        bool needLoopback{ false };
        bool shouldSilenceDefault{ false };
        bool armLoopbackProbe{ false };
        bool shouldSuppressNonSelfDefaultSessions{ false };

        bool operator==(WindowsDefaultOutputRoutingDecision const&) const = default;
    };

    inline WindowsDefaultOutputRoutingDecision ComputeWindowsDefaultOutputPolicy(
        bool bypass,
        bool defaultOutputRoutedLocal,
        bool defaultOutputHasActiveRemote,
        bool otherLocalOutputsNeedLoopback,
        bool remoteSubscribesLocalSys,
        bool localHostMuted,
        bool wantAec,
        bool defaultIsLoudspeaker) noexcept
    {
        WindowsDefaultOutputRoutingDecision d{};
        d.defaultSlotUsesLocalLoopback = false;
        d.needDefaultRenderSlot = !bypass && defaultOutputHasActiveRemote;
        d.needLocalAecRefFromDefault = wantAec
            && defaultOutputRoutedLocal
            && !localHostMuted
            && defaultIsLoudspeaker
            && !defaultOutputHasActiveRemote;
        d.needLoopback = !bypass && !localHostMuted
            && (remoteSubscribesLocalSys
                || otherLocalOutputsNeedLoopback
                || (wantAec && defaultOutputRoutedLocal && defaultIsLoudspeaker));
        d.shouldSilenceDefault = !defaultOutputHasActiveRemote
            && (!defaultOutputRoutedLocal || localHostMuted);
        d.armLoopbackProbe = d.shouldSilenceDefault && d.needLoopback;
        d.shouldSuppressNonSelfDefaultSessions = !bypass
            && defaultOutputHasActiveRemote
            && (!defaultOutputRoutedLocal || localHostMuted)
            && !d.needLoopback;
        return d;
    }

    // 对 ComputeWindowsDefaultOutputPolicy 结果叠加 Rust 同步组与 Level-3 虚拟汇流接管策略：
    // 1) 硬不变量：只要 needLoopback == true，严禁将 shouldSuppressNonSelfDefaultSessions 设为 true；
    // 2) 当 hasVirtualSilentSink == true（Level-3 虚拟汇流接管已就绪）且 rustLocalSyncTakeover == true 且默认输出路由本机时：
    //    系统默认播放已切往虚拟汇流设备并对其做 Render Loopback 采集，原物理默认扬声器走
    //    defaultSlotUsesLocalLoopback = true, needDefaultRenderSlot = true, shouldSilenceDefault = false，
    //    与其它物理输出一并经 LocalSyncDelayLine 对齐统一 D_group；
    // 3) 无 Level-3 虚拟汇流设备时保持 defaultSlotUsesLocalLoopback = false 安全直出，绝不空建默认槽位重复播本机音。
    inline WindowsDefaultOutputRoutingDecision ResolveWindowsDefaultOutputPolicyWithRustTakeover(
        bool bypass,
        bool defaultOutputRoutedLocal,
        bool defaultOutputHasActiveRemote,
        bool otherLocalOutputsNeedLoopback,
        bool remoteSubscribesLocalSys,
        bool localHostMuted,
        bool wantAec,
        bool defaultIsLoudspeaker,
        bool rustLocalSyncTakeover,
        bool hasVirtualSilentSink = false) noexcept
    {
        auto d = ComputeWindowsDefaultOutputPolicy(
            bypass,
            defaultOutputRoutedLocal,
            defaultOutputHasActiveRemote,
            otherLocalOutputsNeedLoopback,
            remoteSubscribesLocalSys,
            localHostMuted,
            wantAec,
            defaultIsLoudspeaker);

        if (rustLocalSyncTakeover)
        {
            if (hasVirtualSilentSink && !bypass && defaultOutputRoutedLocal && !localHostMuted)
            {
                d.defaultSlotUsesLocalLoopback = true;
                d.needDefaultRenderSlot = true;
                d.needLocalAecRefFromDefault = false;
                d.needLoopback = true;
                d.shouldSilenceDefault = false;
                d.armLoopbackProbe = false;
                d.shouldSuppressNonSelfDefaultSessions = false;
            }
            else
            {
                d.defaultSlotUsesLocalLoopback = false;
                d.needDefaultRenderSlot = !bypass && defaultOutputHasActiveRemote;
                d.shouldSilenceDefault = false;
                d.armLoopbackProbe = false;
                d.shouldSuppressNonSelfDefaultSessions = false;
            }
        }

        if (d.needLoopback)
        {
            d.shouldSuppressNonSelfDefaultSessions = false;
        }
        return d;
    }

    // =========================================================================
    // 3.6 虚拟声卡职责隔离（虚拟麦桥接 vs Level-3 虚拟汇流防串音回环，跨平台可单测）
    // =========================================================================

    struct VirtualRenderEndpointCandidate
    {
        std::string platformUid;
        std::string friendlyName;
        std::string containerId;      // 原始或规范化 ContainerID GUID（主键去重）
        std::string driverInstanceId; // 可选驱动实例 ID（无 ContainerID 时的兜底去重键）
        int virtualMicPriority{ 0 };  // >0 表示可作为虚拟麦桥接（越小越优先），0 表示不可用
        int level3BusPriority{ 0 };   // >0 表示可作为 Level-3 虚拟汇流（越小越优先），0 表示不可用

        bool operator==(VirtualRenderEndpointCandidate const&) const = default;
    };

    struct VirtualAudioRoleAllocation
    {
        std::string virtualMicRenderUid;
        std::string virtualMicName;
        std::string level3BusRenderUid;
        std::string level3BusName;
        size_t distinctVirtualDeviceCount{ 0u };
        bool level3UnavailableHint{ false };

        bool operator==(VirtualAudioRoleAllocation const&) const = default;
    };

    // 前向声明：规范化 UTF-8 ContainerID GUID（定义于下方 §3.7）
    inline std::string NormalizeContainerIdUtf8(std::string_view raw);

    inline VirtualAudioRoleAllocation AllocateVirtualAudioRoles(
        std::vector<VirtualRenderEndpointCandidate> const& candidates,
        bool needVirtualMicRender,
        bool wantLevel3Bus = true)
    {
        VirtualAudioRoleAllocation out{};
        if (candidates.empty())
        {
            out.level3UnavailableHint = wantLevel3Bus;
            return out;
        }

        auto toLowerAscii = [](std::string_view input) {
            std::string res;
            res.reserve(input.size());
            for (unsigned char ch : input)
            {
                res.push_back((ch >= 'A' && ch <= 'Z')
                    ? static_cast<char>(ch - 'A' + 'a')
                    : static_cast<char>(ch));
            }
            return res;
        };

        auto makeDedupKey = [&](VirtualRenderEndpointCandidate const& c) -> std::string {
            std::string const normCid = NormalizeContainerIdUtf8(c.containerId);
            if (!normCid.empty())
            {
                return "cid:" + normCid;
            }
            std::string const normDrv = toLowerAscii(c.driverInstanceId);
            if (!normDrv.empty())
            {
                return "drv:" + normDrv;
            }
            return "uid:" + c.platformUid;
        };

        // 按驱动实例 / containerId 去重，每张独立虚拟声卡保留各自在虚拟麦与 Level-3 汇流上最优端点
        struct CardEntry
        {
            std::string dedupKey;
            VirtualRenderEndpointCandidate bestMic{};
            bool hasMic{ false };
            VirtualRenderEndpointCandidate bestBus{};
            bool hasBus{ false };
        };

        std::map<std::string, CardEntry> cardsByKey;
        for (auto const& c : candidates)
        {
            if (c.platformUid.empty()) continue;
            if (c.virtualMicPriority <= 0 && c.level3BusPriority <= 0) continue;

            std::string const key = makeDedupKey(c);
            auto& card = cardsByKey[key];
            if (card.dedupKey.empty())
            {
                card.dedupKey = key;
            }
            if (c.virtualMicPriority > 0)
            {
                if (!card.hasMic
                    || c.virtualMicPriority < card.bestMic.virtualMicPriority
                    || (c.virtualMicPriority == card.bestMic.virtualMicPriority
                        && c.platformUid < card.bestMic.platformUid))
                {
                    card.bestMic = c;
                    card.hasMic = true;
                }
            }
            if (c.level3BusPriority > 0)
            {
                if (!card.hasBus
                    || c.level3BusPriority < card.bestBus.level3BusPriority
                    || (c.level3BusPriority == card.bestBus.level3BusPriority
                        && c.platformUid < card.bestBus.platformUid))
                {
                    card.bestBus = c;
                    card.hasBus = true;
                }
            }
        }

        std::vector<CardEntry const*> cards;
        cards.reserve(cardsByKey.size());
        for (auto const& [k, card] : cardsByKey)
        {
            (void)k;
            cards.push_back(&card);
        }
        out.distinctVirtualDeviceCount = cards.size();
        if (cards.empty())
        {
            out.level3UnavailableHint = wantLevel3Bus;
            return out;
        }

        // 优先尝试为虚拟麦与 Level-3 汇流寻找两张互不冲突的独立虚拟声卡
        CardEntry const* bestPairMic = nullptr;
        CardEntry const* bestPairBus = nullptr;
        for (auto const* micCard : cards)
        {
            if (!micCard->hasMic) continue;
            for (auto const* busCard : cards)
            {
                if (!busCard->hasBus || busCard->dedupKey == micCard->dedupKey) continue;
                if (bestPairMic == nullptr
                    || micCard->bestMic.virtualMicPriority < bestPairMic->bestMic.virtualMicPriority
                    || (micCard->bestMic.virtualMicPriority == bestPairMic->bestMic.virtualMicPriority
                        && busCard->bestBus.level3BusPriority < bestPairBus->bestBus.level3BusPriority)
                    || (micCard->bestMic.virtualMicPriority == bestPairMic->bestMic.virtualMicPriority
                        && busCard->bestBus.level3BusPriority == bestPairBus->bestBus.level3BusPriority
                        && micCard->bestMic.platformUid < bestPairMic->bestMic.platformUid))
                {
                    bestPairMic = micCard;
                    bestPairBus = busCard;
                }
            }
        }

        if (bestPairMic != nullptr && bestPairBus != nullptr)
        {
            out.virtualMicRenderUid = bestPairMic->bestMic.platformUid;
            out.virtualMicName = bestPairMic->bestMic.friendlyName;
            out.level3BusRenderUid = bestPairBus->bestBus.platformUid;
            out.level3BusName = bestPairBus->bestBus.friendlyName;
            out.level3UnavailableHint = false;
            return out;
        }

        // 无法构成互不冲突的双卡对（例如仅安装 1 张虚拟声卡，或仅存在只支持单一角色的卡）
        CardEntry const* bestSingleMic = nullptr;
        CardEntry const* bestSingleBus = nullptr;
        for (auto const* card : cards)
        {
            if (card->hasMic)
            {
                if (bestSingleMic == nullptr
                    || card->bestMic.virtualMicPriority < bestSingleMic->bestMic.virtualMicPriority
                    || (card->bestMic.virtualMicPriority == bestSingleMic->bestMic.virtualMicPriority
                        && card->bestMic.platformUid < bestSingleMic->bestMic.platformUid))
                {
                    bestSingleMic = card;
                }
            }
            if (card->hasBus)
            {
                if (bestSingleBus == nullptr
                    || card->bestBus.level3BusPriority < bestSingleBus->bestBus.level3BusPriority
                    || (card->bestBus.level3BusPriority == bestSingleBus->bestBus.level3BusPriority
                        && card->bestBus.platformUid < bestSingleBus->bestBus.platformUid))
                {
                    bestSingleBus = card;
                }
            }
        }

        if (bestSingleMic != nullptr)
        {
            out.virtualMicRenderUid = bestSingleMic->bestMic.platformUid;
            out.virtualMicName = bestSingleMic->bestMic.friendlyName;
        }

        if (bestSingleBus != nullptr)
        {
            bool const collidesWithMic = (bestSingleMic != nullptr)
                && (bestSingleBus->dedupKey == bestSingleMic->dedupKey);
            if (!collidesWithMic || !needVirtualMicRender)
            {
                out.level3BusRenderUid = bestSingleBus->bestBus.platformUid;
                out.level3BusName = bestSingleBus->bestBus.friendlyName;
                out.level3UnavailableHint = false;
            }
            else
            {
                // 单虚拟声卡且虚拟麦正在使用：虚拟麦优先，严禁同卡充当系统默认总线（防串音自激回环）
                out.level3BusRenderUid.clear();
                out.level3BusName.clear();
                out.level3UnavailableHint = wantLevel3Bus;
            }
        }
        else
        {
            out.level3UnavailableHint = wantLevel3Bus;
        }

        return out;
    }

    // 计算 Windows 系统默认渲染端点的 OS 硬件音量目标值（防 localHostVol² 二次衰减）：
    // - 在 Windows 上，AudioDG 原生支持对 HDMI/DP 端点（PureSoftwareDigital）应用 IAudioEndpointVolume 标量音量：
    //   当默认输出未走 MiDisplay/Rust 软件本地增益（!defaultLocalUsesSoftwareGain）时，
    //   PureSoftwareDigital 按 OsEndpointHardware 语义由 OS 端点控制音量（纯本机时 round(localHostVol * outVol / 100)，
    //   混入远端时为 outVol）；
    // - 仅当软件/Rust 实际接管了默认输出本地源增益（defaultLocalUsesSoftwareGain == true）时，
    //   才避免把 localHostVol 重复乘进 OS 硬件目标（PureSoftwareDigital 此时保持 100%，其余保持 split.hardwareTargetPercent）。
    inline int ComputeWindowsDefaultHardwareTargetPercent(
        int localHostVol,
        bool localHostMuted,
        int outputVol,
        bool outputMuted,
        OutputGainControlMode gainMode,
        bool routesLocal,
        bool hasActiveRemoteOnOut,
        bool defaultLocalUsesSoftwareGain) noexcept
    {
        auto const effectiveMode =
            (gainMode == OutputGainControlMode::PureSoftwareDigital && !defaultLocalUsesSoftwareGain)
            ? OutputGainControlMode::OsEndpointHardware
            : gainMode;
        auto const split = ComputeCascadeGainSplit(localHostVol, localHostMuted, outputVol, outputMuted, effectiveMode);
        bool const applyCascadeInHardware = !outputMuted
            && routesLocal
            && !hasActiveRemoteOnOut
            && !localHostMuted
            && (effectiveMode != OutputGainControlMode::PureSoftwareDigital)
            && !defaultLocalUsesSoftwareGain;
        if (!applyCascadeInHardware)
        {
            return split.hardwareTargetPercent;
        }
        return std::clamp(
            static_cast<int>(std::lround(
                static_cast<double>(std::clamp(localHostVol, 0, 100))
                * static_cast<double>(std::clamp(outputVol, 0, 100)) / 100.0)),
            0, 100);
    }

    struct WindowsMicPipelineDecision
    {
        bool needMicCapture{ false };
        bool needVirtualMicRender{ false };

        bool operator==(WindowsMicPipelineDecision const&) const = default;
    };

    // Windows 物理麦采集与虚拟麦渲染管线门控策略：
    // 在 bypass == true 且无远端麦克风订阅/接收、无入站远端主麦、无显式跨机/AEC 本地共享需求且未在声学校准时，
    // 彻底停用物理麦采集与虚拟麦渲染（杜绝 24/7 vmicNonZero 空转耗电与常亮系统麦克风指示灯）。
    inline WindowsMicPipelineDecision ComputeWindowsMicPipelinePolicy(
        bool bypass,
        bool hasLocalMicUid,
        bool micMutedNow,
        bool calibrating,
        bool hasRemoteMicSub,
        bool hasRemoteMicReceiver,
        bool hasIncomingRemoteMic,
        bool explicitLocalMicSharingNeeded,
        bool localRecvMic,
        bool hasVirtualMicSink,
        bool hasActiveMicGlobalId) noexcept
    {
        bool const allowMicPipelines = !bypass
            || calibrating
            || hasRemoteMicSub
            || hasRemoteMicReceiver
            || hasIncomingRemoteMic
            || explicitLocalMicSharingNeeded;

        WindowsMicPipelineDecision out{};
        out.needMicCapture = allowMicPipelines
            && hasLocalMicUid
            && (!micMutedNow || calibrating)
            && (hasRemoteMicSub
                || (localRecvMic && hasVirtualMicSink)
                || calibrating);
        out.needVirtualMicRender = allowMicPipelines
            && hasVirtualMicSink
            && localRecvMic
            && hasActiveMicGlobalId;
        return out;
    }

    // 折叠态经典主音量条多输出等比联动算法（与 macOS 100% 对称，纯 C++20 可单测）：
    // 以拖拽起始（或当前）各活跃输出音量为基准，按 targetMasterVolume 与均值之差同步平移并夹紧至 [0, 100]，零漂移。
    inline std::vector<int> ComputeProportionalMasterTargets(
        std::vector<int> const& baselineVolumes,
        int targetMasterVolume)
    {
        std::vector<int> out;
        out.reserve(baselineVolumes.size());
        if (baselineVolumes.empty())
        {
            return out;
        }
        int const clampedTarget = std::clamp(targetMasterVolume, 0, 100);
        double sum = 0.0;
        for (int v : baselineVolumes)
        {
            sum += static_cast<double>(std::clamp(v, 0, 100));
        }
        double const avg = sum / static_cast<double>(baselineVolumes.size());
        double const delta = static_cast<double>(clampedTarget) - avg;
        for (int v : baselineVolumes)
        {
            double const shifted = static_cast<double>(std::clamp(v, 0, 100)) + delta;
            out.push_back(std::clamp(static_cast<int>(std::lround(shifted)), 0, 100));
        }
        return out;
    }

    // 监听转盘真实圆周极角数学辅助（双端 100% 对称：280° 映射 0..100%，2.8°/1%，过 ±180° 连续解缠绕，端点即时夹紧无死区）
    inline constexpr double kRotaryDialSpanDeg = 280.0;
    inline constexpr double kRotaryDialDegPerPercent = kRotaryDialSpanDeg / 100.0;

    inline double UnwrapAngleDeltaDeg(double curAngleDeg, double lastAngleDeg) noexcept
    {
        if (!std::isfinite(curAngleDeg) || !std::isfinite(lastAngleDeg))
        {
            return 0.0;
        }
        double dAngle = curAngleDeg - lastAngleDeg;
        while (dAngle > 180.0)
        {
            dAngle -= 360.0;
        }
        while (dAngle <= -180.0)
        {
            dAngle += 360.0;
        }
        return dAngle;
    }

    inline double ComputeRotaryDialDeltaVolume(double currentExactVol, double deltaAngleDeg) noexcept
    {
        double const baseVol = std::isfinite(currentExactVol) ? std::clamp(currentExactVol, 0.0, 100.0) : 0.0;
        if (!std::isfinite(deltaAngleDeg))
        {
            return baseVol;
        }
        double const unwrapped = UnwrapAngleDeltaDeg(deltaAngleDeg, 0.0);
        return std::clamp(baseVol + unwrapped / kRotaryDialDegPerPercent, 0.0, 100.0);
    }

    // MiDisplay 渲染音频会话专用 GUID（与默认空会话隔离，严防多进程同 exe 误静音）
    inline constexpr wchar_t kMiDisplayRenderAudioSessionGuidLowerW[] = L"9b3a1e44-7f2c-4e18-b862-6d4e5f9a21c0";

    // 判断 WASAPI SessionIdentifier / SessionInstanceIdentifier 是否属于 MiDisplay 自身渲染会话或同可执行文件子进程
    inline bool IsOwnMiDisplaySessionIdentifier(
        std::wstring_view sessionId,
        std::wstring_view selfExeBasename = L"midisplayd.exe") noexcept
    {
        if (sessionId.empty())
        {
            return false;
        }
        auto toLowerAsciiW = [](std::wstring_view input) {
            std::wstring out;
            out.reserve(input.size());
            for (wchar_t ch : input)
            {
                if (ch >= L'A' && ch <= L'Z')
                {
                    out.push_back(static_cast<wchar_t>(ch - L'A' + L'a'));
                }
                else
                {
                    out.push_back(ch);
                }
            }
            return out;
        };

        std::wstring const sidLower = toLowerAsciiW(sessionId);
        if (sidLower.find(kMiDisplayRenderAudioSessionGuidLowerW) != std::wstring::npos)
        {
            return true;
        }

        auto matchesExeBasename = [&](std::wstring_view exeName) -> bool {
            if (exeName.empty()) return false;
            std::wstring const exeLower = toLowerAsciiW(exeName);
            size_t pos = 0u;
            while ((pos = sidLower.find(exeLower, pos)) != std::wstring::npos)
            {
                bool const leftOk = (pos == 0u) || (sidLower[pos - 1u] == L'\\') || (sidLower[pos - 1u] == L'/') || (sidLower[pos - 1u] == L'|');
                size_t const endPos = pos + exeLower.size();
                bool const rightOk = (endPos == sidLower.size()) || (sidLower[endPos] == L'%') || (sidLower[endPos] == L'|');
                if (leftOk && rightOk)
                {
                    return true;
                }
                pos += exeLower.size();
            }
            return false;
        };

        if (matchesExeBasename(selfExeBasename))
        {
            return true;
        }
        return matchesExeBasename(L"midisplayd.exe")
            || matchesExeBasename(L"midisplay.exe")
            || matchesExeBasename(L"monitorswitch.exe");
    }

    // RC-4 / M5-1.2: 彻底废除对物理麦克风写 OS 级硬件静音（统一返回 false，闭麦仅走纯软件零帧门控）
    inline constexpr bool ComputeMicHardwareMutePolicy(
        bool /*micMuted*/,
        bool /*localReceivesMic*/,
        bool /*remoteWantsActiveMic*/) noexcept
    {
        return false;
    }

    inline constexpr float kMaxSupportedMicHwVolumeStepDb = 3.5f;

    // 校验物理麦克风 IAudioEndpointVolume::GetVolumeRange 步进粒度：
    // 失败、非法区间或步进粗于 3.5 dB（如 BT HFP 16 级 AT+VGM）一律禁用硬件写音量，全走纯软件浮点增益
    inline bool IsMicHardwareVolumeRangeUsable(
        bool getRangeOk,
        float minDb,
        float maxDb,
        float stepDb) noexcept
    {
        return getRangeOk
            && std::isfinite(minDb)
            && std::isfinite(maxDb)
            && std::isfinite(stepDb)
            && (maxDb > minDb)
            && (stepDb > 0.0f)
            && (stepDb <= kMaxSupportedMicHwVolumeStepDb);
    }

    inline constexpr float ComputeMicSoftwareCaptureGain(
        int micVolume0To100,
        bool micMuted,
        bool hardwareInputVolumeApplied) noexcept
    {
        if (micMuted)
        {
            return 0.0f;
        }
        if (hardwareInputVolumeApplied)
        {
            return 1.0f;
        }
        int const clamped = (micVolume0To100 < 0) ? 0 : ((micVolume0To100 > 100) ? 100 : micVolume0To100);
        return static_cast<float>(clamped) / 100.0f;
    }

    // =========================================================================
    // 3.6.5 蓝牙耳机 A2DP/HFP 编组、开麦断连抑制与透明故障转移状态机（M5-1.5，跨平台可单测）
    // =========================================================================

    inline bool ContainsAsciiCaseInsensitive(std::string_view haystack, std::string_view needle) noexcept
    {
        if (needle.empty())
        {
            return true;
        }
        if (haystack.size() < needle.size())
        {
            return false;
        }
        auto const toLowerAscii = [](unsigned char ch) noexcept -> unsigned char {
            return (ch >= 'A' && ch <= 'Z') ? static_cast<unsigned char>(ch - 'A' + 'a') : ch;
        };
        size_t const maxStart = haystack.size() - needle.size();
        for (size_t i = 0u; i <= maxStart; ++i)
        {
            bool matched = true;
            for (size_t j = 0u; j < needle.size(); ++j)
            {
                if (toLowerAscii(static_cast<unsigned char>(haystack[i + j]))
                    != toLowerAscii(static_cast<unsigned char>(needle[j])))
                {
                    matched = false;
                    break;
                }
            }
            if (matched)
            {
                return true;
            }
        }
        return false;
    }

    inline bool IsBluetoothHandsFreeName(std::string_view friendlyName) noexcept
    {
        static constexpr std::array<std::string_view, 7> kHfpKeywords = {
            "hands-free ag audio",
            "hands-free",
            "ag audio",
            "bthhfenum",
            "hfp",
            "headset earphone",
            "headset microphone"
        };
        for (std::string_view kw : kHfpKeywords)
        {
            if (ContainsAsciiCaseInsensitive(friendlyName, kw))
            {
                return true;
            }
        }
        return false;
    }

    inline bool IsBluetoothAudioEndpointName(std::string_view friendlyName) noexcept
    {
        if (IsBluetoothHandsFreeName(friendlyName))
        {
            return true;
        }
        // 注意：严禁将裸 "stereo" 列为蓝牙关键词，避免有线/USB/HDMI/Stereo Mix 被误判为蓝牙 A2DP 并强加 120ms 延迟下限；
        // 未知品牌 "Foo Stereo" 可在 BluetoothHeadsetGroupTable Pass 1 中通过同机 "Foo Hands-Free AG Audio" 的底名关联编组。
        static constexpr std::array<std::string_view, 13> kBtKeywords = {
            "bluetooth",
            "airpods",
            "bth ",
            "le audio",
            "a2dp",
            "wh-",
            "wf-",
            "earbuds",
            "buds",
            "beats",
            "bose qc",
            "freebuds",
            "galaxy buds"
        };
        for (std::string_view kw : kBtKeywords)
        {
            if (ContainsAsciiCaseInsensitive(friendlyName, kw))
            {
                return true;
            }
        }
        return false;
    }

    // 剥离 Windows 端点前缀（Headphones/Headset/...）及 "Hands-Free AG Audio" / "Hands-Free" / "Stereo" 等后缀，
    // 产出规范化蓝牙设备底名作为无 ContainerID 时的编组兜底键
    inline std::string NormalizeBluetoothHeadsetBaseName(std::string_view friendlyName)
    {
        std::string s;
        s.reserve(friendlyName.size());
        for (unsigned char ch : friendlyName)
        {
            s.push_back((ch >= 'A' && ch <= 'Z')
                ? static_cast<char>(ch - 'A' + 'a')
                : static_cast<char>(ch));
        }

        auto trimWhitespace = [](std::string& str) {
            auto isWs = [](unsigned char ch) noexcept {
                return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
            };
            size_t b = 0u;
            size_t e = str.size();
            while (b < e && isWs(static_cast<unsigned char>(str[b]))) ++b;
            while (e > b && isWs(static_cast<unsigned char>(str[e - 1u]))) --e;
            str = str.substr(b, e - b);
        };

        auto trimEdges = [](std::string& str) {
            auto isEdge = [](unsigned char ch) noexcept {
                return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n'
                    || ch == '-' || ch == '_' || ch == '(' || ch == ')';
            };
            size_t b = 0u;
            size_t e = str.size();
            while (b < e && isEdge(static_cast<unsigned char>(str[b]))) ++b;
            while (e > b && isEdge(static_cast<unsigned char>(str[e - 1u]))) --e;
            str = str.substr(b, e - b);
        };

        trimWhitespace(s);

        // 剥离常见 Windows 端点包装前缀，如 "headphones (airpods pro stereo)" -> "airpods pro stereo"
        static constexpr std::array<std::string_view, 12> kOuterPrefixes = {
            "headset microphone",
            "headset earphone",
            "headphones",
            "headset",
            "microphone",
            "speakers",
            "\xe5\xa4\xb4\xe6\x88\xb4\xe5\xbc\x8f\xe8\x80\xb3\xe6\x9c\xba\xe9\xba\xa6\xe5\x85\x8b\xe9\xa3\x8e", // 头戴式耳机麦克风
            "\xe5\xa4\xb4\xe6\x88\xb4\xe5\xbc\x8f\xe8\x80\xb3\xe6\x9c\xba",                                     // 头戴式耳机
            "\xe8\x80\xb3\xe6\x9c\xba",                                                                         // 耳机
            "\xe8\x80\xb3\xe9\xba\xa6",                                                                         // 耳麦
            "\xe9\xba\xa6\xe5\x85\x8b\xe9\xa3\x8e",                                                             // 麦克风
            "\xe6\x89\xac\xe5\xa3\xb0\xe5\x99\xa8"                                                              // 扬声器
        };
        size_t const openParen = s.find('(');
        if (openParen != std::string::npos && !s.empty() && s.back() == ')')
        {
            std::string prefix = s.substr(0u, openParen);
            trimWhitespace(prefix);
            for (std::string_view known : kOuterPrefixes)
            {
                if (prefix == known)
                {
                    s = s.substr(openParen + 1u, s.size() - openParen - 2u);
                    break;
                }
            }
        }

        // 剥离蓝牙 Profile 标签（从长到短依次剔除）
        static constexpr std::array<std::string_view, 8> kProfileTags = {
            "hands-free ag audio",
            "hands-free audio",
            "hands-free",
            "ag audio",
            "le audio",
            "stereo",
            "a2dp",
            "hfp"
        };
        for (std::string_view tag : kProfileTags)
        {
            size_t pos = 0u;
            while ((pos = s.find(tag, pos)) != std::string::npos)
            {
                bool const leftBoundary = (pos == 0u)
                    || s[pos - 1u] == ' ' || s[pos - 1u] == '-' || s[pos - 1u] == '_'
                    || s[pos - 1u] == '(' || s[pos - 1u] == ')';
                size_t const endPos = pos + tag.size();
                bool const rightBoundary = (endPos == s.size())
                    || s[endPos] == ' ' || s[endPos] == '-' || s[endPos] == '_'
                    || s[endPos] == '(' || s[endPos] == ')';
                if (leftBoundary && rightBoundary)
                {
                    s.erase(pos, tag.size());
                }
                else
                {
                    pos += tag.size();
                }
            }
        }

        // 清理残留空括号与多余空白
        for (;;)
        {
            size_t const emptyParen = s.find("()");
            if (emptyParen == std::string::npos) break;
            s.erase(emptyParen, 2u);
        }
        trimEdges(s);

        std::string collapsed;
        collapsed.reserve(s.size());
        bool prevSpace = false;
        for (char ch : s)
        {
            if (ch == ' ' || ch == '\t')
            {
                if (!prevSpace)
                {
                    collapsed.push_back(' ');
                    prevSpace = true;
                }
            }
            else
            {
                collapsed.push_back(ch);
                prevSpace = false;
            }
        }
        trimEdges(collapsed);
        return collapsed;
    }

    struct BluetoothHeadsetEndpointInfo
    {
        std::string platformUid;
        std::string friendlyName;
        std::string containerId;
        bool isInput{ false };
        bool isOnline{ true };
        AudioEndpointKind kind{ AudioEndpointKind::Headphones };
    };

    struct BluetoothHeadsetGroup
    {
        std::string groupKey;
        std::string containerId;
        std::string normalizedName;
        std::string a2dpRenderUid;
        std::string hfpRenderUid;
        std::string hfpCaptureUid;
        bool a2dpRenderOnline{ false };
        bool hfpRenderOnline{ false };
        bool hfpCaptureOnline{ false };
        bool hfpCaptureActive{ false };
        uint64_t guardWindowUntilMs{ 0u };
        bool usingHfpRenderFallback{ false };
        uint64_t nextA2dpRecheckAtMs{ 0u };
        uint32_t a2dpRecheckAttempt{ 0u };
        uint64_t lastSeenMs{ 0u };
    };

    struct BluetoothHeadsetRenderTarget
    {
        std::string logicalUid;
        std::string effectiveWasapiUid;
        bool isHfpFallback{ false };
        bool switchedBackToA2dp{ false };

        bool operator==(BluetoothHeadsetRenderTarget const&) const = default;
    };

    class BluetoothHeadsetGroupTable
    {
    public:
        static constexpr uint64_t kHfpGuardWindowMs = 3000u;
        static constexpr uint64_t kA2dpRecheckMinMs = 400u;
        static constexpr uint64_t kA2dpRecheckMaxMs = 1500u;
        static constexpr uint64_t kStaleGroupPruneMs = 60000u;

        void Clear()
        {
            m_groups.clear();
        }

        size_t GroupCount() const noexcept
        {
            return m_groups.size();
        }

        std::vector<BluetoothHeadsetGroup> const& Groups() const noexcept
        {
            return m_groups;
        }

        void UpdateCatalog(std::vector<BluetoothHeadsetEndpointInfo> const& endpoints, uint64_t nowMs)
        {
            // 先标记既有组的在线位为 false（保留 UID 与运行态，防止 A2DP 瞬断时丢失同组映射）
            for (auto& g : m_groups)
            {
                g.a2dpRenderOnline = false;
                g.hfpRenderOnline = false;
                g.hfpCaptureOnline = false;
            }

            // Pass 1：识别包含任意蓝牙/HFP 特征端点的 ContainerID 及规范化蓝牙底名
            // （使无 ContainerID 的未知品牌 "Foo Stereo" 可通过同机 "Foo Hands-Free AG Audio" 关联编组，
            //  同时彻底避免独立有线/USB/HDMI "Stereo" 设备被误判为蓝牙）
            std::unordered_set<std::string> btContainerIds;
            std::unordered_set<std::string> btNormalizedNames;
            for (auto const& ep : endpoints)
            {
                if (ep.platformUid.empty() || !ep.isOnline) continue;
                if (!IsBluetoothAudioEndpointName(ep.friendlyName)) continue;
                std::string const cid = NormalizeContainerIdUtf8(ep.containerId);
                if (!cid.empty())
                {
                    btContainerIds.insert(cid);
                }
                std::string const norm = NormalizeBluetoothHeadsetBaseName(ep.friendlyName);
                if (!norm.empty())
                {
                    btNormalizedNames.insert(norm);
                }
            }

            // Pass 2：编组归属（ContainerID 为主键，规范化蓝牙设备名为兜底）
            for (auto const& ep : endpoints)
            {
                if (ep.platformUid.empty() || !ep.isOnline) continue;
                std::string const cid = NormalizeContainerIdUtf8(ep.containerId);
                std::string const normName = NormalizeBluetoothHeadsetBaseName(ep.friendlyName);
                bool const isBtByCid = !cid.empty() && btContainerIds.contains(cid);
                bool const isBtByName = IsBluetoothAudioEndpointName(ep.friendlyName);
                bool const isBtByPeerNormName = !normName.empty() && btNormalizedNames.contains(normName);
                if (!isBtByCid && !isBtByName && !isBtByPeerNormName)
                {
                    continue;
                }

                BluetoothHeadsetGroup* grp = FindGroupByUidMutable(ep.platformUid);
                if (!grp && !cid.empty())
                {
                    for (auto& g : m_groups)
                    {
                        if (!g.containerId.empty() && g.containerId == cid)
                        {
                            grp = &g;
                            break;
                        }
                    }
                }
                if (!grp && !normName.empty())
                {
                    for (auto& g : m_groups)
                    {
                        if (!g.normalizedName.empty() && g.normalizedName == normName)
                        {
                            // 若双方均有非空且不等的 ContainerID，则不属于同一副耳机
                            if (!cid.empty() && !g.containerId.empty() && cid != g.containerId)
                            {
                                continue;
                            }
                            grp = &g;
                            break;
                        }
                    }
                }
                if (!grp)
                {
                    BluetoothHeadsetGroup created{};
                    created.groupKey = !cid.empty() ? ("cid:" + cid) : ("btname:" + normName);
                    created.containerId = cid;
                    created.normalizedName = normName;
                    m_groups.push_back(std::move(created));
                    grp = &m_groups.back();
                }

                if (grp->containerId.empty() && !cid.empty())
                {
                    grp->containerId = cid;
                    grp->groupKey = "cid:" + cid;
                }
                if (grp->normalizedName.empty() && !normName.empty())
                {
                    grp->normalizedName = normName;
                }
                grp->lastSeenMs = nowMs;

                if (ep.isInput)
                {
                    grp->hfpCaptureUid = ep.platformUid;
                    grp->hfpCaptureOnline = true;
                }
                else if (IsBluetoothHandsFreeName(ep.friendlyName))
                {
                    grp->hfpRenderUid = ep.platformUid;
                    grp->hfpRenderOnline = true;
                }
                else
                {
                    grp->a2dpRenderUid = ep.platformUid;
                    grp->a2dpRenderOnline = true;
                }
            }

            // 清理全部端点离线且已过保护窗的陈旧组
            m_groups.erase(
                std::remove_if(m_groups.begin(), m_groups.end(), [nowMs](BluetoothHeadsetGroup const& g) {
                    bool const anyOnline = g.a2dpRenderOnline || g.hfpRenderOnline || g.hfpCaptureOnline;
                    if (anyOnline || g.hfpCaptureActive || nowMs <= g.guardWindowUntilMs)
                    {
                        return false;
                    }
                    return nowMs > g.lastSeenMs && (nowMs - g.lastSeenMs) >= kStaleGroupPruneMs;
                }),
                m_groups.end());
        }

        void NotifyMicCaptureStarted(std::string const& captureUid, uint64_t nowMs)
        {
            if (captureUid.empty()) return;
            for (auto& g : m_groups)
            {
                if (g.hfpCaptureUid == captureUid)
                {
                    g.hfpCaptureActive = true;
                    g.guardWindowUntilMs = (std::max)(g.guardWindowUntilMs, nowMs + kHfpGuardWindowMs);
                    g.nextA2dpRecheckAtMs = 0u;
                    g.a2dpRecheckAttempt = 0u;
                    break;
                }
            }
        }

        void NotifyMicCaptureStopped(std::string const& captureUid, uint64_t nowMs)
        {
            for (auto& g : m_groups)
            {
                if (captureUid.empty() || g.hfpCaptureUid == captureUid)
                {
                    if (g.hfpCaptureActive)
                    {
                        g.hfpCaptureActive = false;
                        g.guardWindowUntilMs = (std::max)(g.guardWindowUntilMs, nowMs + kHfpGuardWindowMs);
                    }
                    if (g.usingHfpRenderFallback)
                    {
                        g.a2dpRecheckAttempt = 0u;
                        g.nextA2dpRecheckAtMs = nowMs + kA2dpRecheckMinMs;
                    }
                }
            }
        }

        void MarkA2dpTemporarilyUnavailable(std::string const& a2dpRenderUid, uint64_t nowMs)
        {
            if (a2dpRenderUid.empty()) return;
            for (auto& g : m_groups)
            {
                if (g.a2dpRenderUid == a2dpRenderUid)
                {
                    g.a2dpRenderOnline = false;
                    if (g.hfpCaptureActive || nowMs <= g.guardWindowUntilMs)
                    {
                        g.guardWindowUntilMs = (std::max)(g.guardWindowUntilMs, nowMs + kHfpGuardWindowMs);
                    }
                    break;
                }
            }
        }

        void MarkA2dpOnline(std::string const& a2dpRenderUid, uint64_t nowMs)
        {
            if (a2dpRenderUid.empty()) return;
            for (auto& g : m_groups)
            {
                if (g.a2dpRenderUid == a2dpRenderUid)
                {
                    g.a2dpRenderOnline = true;
                    g.lastSeenMs = nowMs;
                    break;
                }
            }
        }

        bool AreInSameGroup(std::string const& uidA, std::string const& uidB) const noexcept
        {
            if (uidA.empty() || uidB.empty()) return false;
            BluetoothHeadsetGroup const* ga = FindGroupByUid(uidA);
            if (!ga) return false;
            return ga == FindGroupByUid(uidB);
        }

        BluetoothHeadsetGroup const* FindGroupByUid(std::string const& uid) const noexcept
        {
            if (uid.empty()) return nullptr;
            for (auto const& g : m_groups)
            {
                if (g.a2dpRenderUid == uid || g.hfpRenderUid == uid || g.hfpCaptureUid == uid)
                {
                    return &g;
                }
            }
            return nullptr;
        }

        // 激活态及启停 3000ms 保护窗内抑制同组断连/降级回调（阻断误杀防外放静音）
        bool ShouldSuppressDisconnectOrDegraded(std::string const& renderUid, uint64_t nowMs) const noexcept
        {
            BluetoothHeadsetGroup const* g = FindGroupByUid(renderUid);
            if (!g) return false;
            if (g->a2dpRenderUid != renderUid && g->hfpRenderUid != renderUid)
            {
                return false;
            }
            return g->hfpCaptureActive || (nowMs <= g->guardWindowUntilMs);
        }

        // 判定蓝牙耳机某渲染端点是否属于 A2DP 或 HFP（供延迟估计与路由使用）
        bool IsA2dpRenderUid(std::string const& uid) const noexcept
        {
            BluetoothHeadsetGroup const* g = FindGroupByUid(uid);
            return g != nullptr && !uid.empty() && g->a2dpRenderUid == uid;
        }

        bool IsHfpRenderUid(std::string const& uid) const noexcept
        {
            BluetoothHeadsetGroup const* g = FindGroupByUid(uid);
            return g != nullptr && !uid.empty() && g->hfpRenderUid == uid;
        }

        // 解析底层 WASAPI 实际目标端点：
        // - 保持上层 logicalUid（A2DP globalId）路由不变；
        // - 当 hfpCapture 激活或在 3000ms 保护窗内且 A2DP 暂不可用而同组 HFP Render 在线时透明切往 hfpRenderUid；
        // - 当停麦且 A2DP 恢复 ACTIVE 后自动无缝切回 a2dpRenderUid。
        BluetoothHeadsetRenderTarget ResolveEffectiveRenderTarget(
            std::string const& logicalRenderUid,
            bool logicalEndpointActiveNow,
            uint64_t nowMs)
        {
            BluetoothHeadsetRenderTarget res{ logicalRenderUid, logicalRenderUid, false, false };
            BluetoothHeadsetGroup* g = FindGroupByUidMutable(logicalRenderUid);
            if (!g || g->a2dpRenderUid != logicalRenderUid)
            {
                return res;
            }

            bool const a2dpReady = logicalEndpointActiveNow && g->a2dpRenderOnline;
            bool const inHfpWindow = g->hfpCaptureActive || (nowMs <= g->guardWindowUntilMs);

            if (g->usingHfpRenderFallback)
            {
                if (!g->hfpCaptureActive && a2dpReady)
                {
                    g->usingHfpRenderFallback = false;
                    g->nextA2dpRecheckAtMs = 0u;
                    g->a2dpRecheckAttempt = 0u;
                    res.effectiveWasapiUid = g->a2dpRenderUid;
                    res.isHfpFallback = false;
                    res.switchedBackToA2dp = true;
                    return res;
                }
                if (!g->hfpRenderUid.empty() && g->hfpRenderOnline)
                {
                    res.effectiveWasapiUid = g->hfpRenderUid;
                    res.isHfpFallback = true;
                    if (!g->hfpCaptureActive && g->nextA2dpRecheckAtMs == 0u)
                    {
                        g->nextA2dpRecheckAtMs = nowMs + kA2dpRecheckMinMs;
                    }
                    return res;
                }
                // HFP 渲染也离线，退回原 UID
                g->usingHfpRenderFallback = false;
                return res;
            }

            if (inHfpWindow && !a2dpReady && !g->hfpRenderUid.empty() && g->hfpRenderOnline)
            {
                g->usingHfpRenderFallback = true;
                if (!g->hfpCaptureActive)
                {
                    g->a2dpRecheckAttempt = 0u;
                    g->nextA2dpRecheckAtMs = nowMs + kA2dpRecheckMinMs;
                }
                res.effectiveWasapiUid = g->hfpRenderUid;
                res.isHfpFallback = true;
                return res;
            }

            return res;
        }

        // 停麦后处于 HFP 降级态时，返回距离下次探测 A2DP 恢复的退避毫秒数（400ms..1500ms）
        std::optional<uint64_t> NextA2dpRecheckDelayMs(uint64_t nowMs) const noexcept
        {
            std::optional<uint64_t> best;
            for (auto const& g : m_groups)
            {
                if (!g.usingHfpRenderFallback || g.hfpCaptureActive || g.a2dpRenderUid.empty())
                {
                    continue;
                }
                uint64_t const rem = (g.nextA2dpRecheckAtMs > nowMs)
                    ? (g.nextA2dpRecheckAtMs - nowMs)
                    : 0u;
                if (!best.has_value() || rem < *best)
                {
                    best = rem;
                }
            }
            return best;
        }

        // 返回当前到期需要探测 DEVICE_STATE_ACTIVE 的 A2DP 端点列表，并推进退避（400ms -> 800ms -> 1500ms）
        std::vector<std::string> CollectDueA2dpRecheckUids(uint64_t nowMs)
        {
            std::vector<std::string> due;
            for (auto& g : m_groups)
            {
                if (!g.usingHfpRenderFallback || g.hfpCaptureActive || g.a2dpRenderUid.empty())
                {
                    continue;
                }
                if (g.nextA2dpRecheckAtMs == 0u || nowMs >= g.nextA2dpRecheckAtMs)
                {
                    due.push_back(g.a2dpRenderUid);
                    uint64_t const nextInterval = (g.a2dpRecheckAttempt == 0u)
                        ? kA2dpRecheckMinMs
                        : ((g.a2dpRecheckAttempt == 1u) ? 800u : kA2dpRecheckMaxMs);
                    ++g.a2dpRecheckAttempt;
                    g.nextA2dpRecheckAtMs = nowMs + std::clamp(nextInterval, kA2dpRecheckMinMs, kA2dpRecheckMaxMs);
                }
            }
            return due;
        }

    private:
        BluetoothHeadsetGroup* FindGroupByUidMutable(std::string const& uid) noexcept
        {
            if (uid.empty()) return nullptr;
            for (auto& g : m_groups)
            {
                if (g.a2dpRenderUid == uid || g.hfpRenderUid == uid || g.hfpCaptureUid == uid)
                {
                    return &g;
                }
            }
            return nullptr;
        }

        std::vector<BluetoothHeadsetGroup> m_groups;
    };

    // =========================================================================
    // 3.6.6 实时收音电平无锁包络算法（M5-1.7，与 macOS 100% 数学一致）
    // =========================================================================

    class MicLevelEnvelopeFollower
    {
    public:
        static constexpr double kNoiseGateRms = 0.002;
        static constexpr double kDbOffset = 48.0;
        static constexpr double kDbSpan = 45.0; // [-48 dBFS, -3 dBFS] -> [0, 1]
        static constexpr double kFrameMs = 10.0;
        static constexpr double kAttackTauMs = 30.0;
        static constexpr double kReleaseTauMs = 180.0;

        static double AttackAlpha() noexcept
        {
            return 1.0 - std::exp(-kFrameMs / kAttackTauMs); // ~0.283469
        }

        static double ReleaseAlpha() noexcept
        {
            return 1.0 - std::exp(-kFrameMs / kReleaseTauMs); // ~0.054041
        }

        static double ComputeTargetGain(float const* monoSamples, size_t count) noexcept
        {
            if (monoSamples == nullptr || count == 0u)
            {
                return 0.0;
            }
            double sumSq = 0.0;
            for (size_t i = 0u; i < count; ++i)
            {
                double const s = static_cast<double>(monoSamples[i]);
                sumSq += s * s;
            }
            double const rms = std::sqrt(sumSq / static_cast<double>(count));
            if (!std::isfinite(rms) || rms < kNoiseGateRms)
            {
                return 0.0;
            }
            double const db = 20.0 * std::log10(rms);
            return std::clamp((db + kDbOffset) / kDbSpan, 0.0, 1.0);
        }

        uint16_t ProcessFrame(float const* monoSamples, size_t count) noexcept
        {
            double const target = ComputeTargetGain(monoSamples, count);
            double const alpha = (target > m_smoothed) ? AttackAlpha() : ReleaseAlpha();
            m_smoothed += alpha * (target - m_smoothed);
            if (!std::isfinite(m_smoothed) || m_smoothed < 1e-4)
            {
                m_smoothed = 0.0;
            }
            else if (m_smoothed > 1.0)
            {
                m_smoothed = 1.0;
            }
            return static_cast<uint16_t>(
                std::clamp<long long>(std::llround(m_smoothed * 1000.0), 0LL, 1000LL));
        }

        void Reset() noexcept { m_smoothed = 0.0; }
        double SmoothedLevel() const noexcept { return m_smoothed; }

    private:
        double m_smoothed{ 0.0 };
    };

    // =========================================================================
    // 3.6.7 稳态 postBufferHwLatencyUs 与精确 DAC 输出时间计算（M5-2.3 防锯齿震荡）
    // =========================================================================

    inline constexpr uint32_t kBluetoothA2dpMinPostBufferLatencyUs = 120000u; // 120 ms 蓝牙 A2DP 保守传输基线下限
    inline constexpr uint32_t kBluetoothHfpMinPostBufferLatencyUs = 45000u;   // 45 ms 蓝牙 HFP 保守传输基线下限
    inline constexpr uint32_t kWindowsDefaultPostBufferHwLatencyUs = 20000u;  // 20 ms Windows WASAPI 渲染槽冷启动初始硬件延迟估值
    inline constexpr uint32_t kWindowsWasapiLocalSyncMarginUs = 48000u;       // 48 ms Windows WASAPI 本机回环->双缓冲渲染安全余量

    inline uint32_t ComputeStablePostBufferHwLatencyUs(
        uint32_t streamLatencyUs,
        uint32_t enginePeriodUs,
        uint32_t bufferDurationUs,
        bool isBluetoothA2dpOutput = false,
        bool isBluetoothHfpOutput = false) noexcept
    {
        uint32_t const effectivePeriodUs = (enginePeriodUs > 0u)
            ? enginePeriodUs
            : ((bufferDurationUs > 0u) ? (bufferDurationUs / 2u) : 10000u);
        uint32_t const baseLatencyUs = (streamLatencyUs > 0u) ? streamLatencyUs : effectivePeriodUs;
        uint32_t postBufferUs = baseLatencyUs + effectivePeriodUs;
        if (isBluetoothA2dpOutput)
        {
            postBufferUs = (std::max)(postBufferUs, kBluetoothA2dpMinPostBufferLatencyUs);
        }
        else if (isBluetoothHfpOutput)
        {
            postBufferUs = (std::max)(postBufferUs, kBluetoothHfpMinPostBufferLatencyUs);
        }
        return postBufferUs;
    }

    inline int64_t ComputeDacOutputMonoUs(
        int64_t nowQpcUs,
        uint32_t paddingFrames,
        uint32_t sampleRateHz,
        uint32_t postBufferHwLatencyUs) noexcept
    {
        uint32_t const safeRate = (sampleRateHz > 0u) ? sampleRateHz : kDefaultSampleRateHz;
        uint64_t const paddingUs = (static_cast<uint64_t>(paddingFrames) * 1000000ULL)
            / static_cast<uint64_t>(safeRate);
        return nowQpcUs + static_cast<int64_t>(paddingUs) + static_cast<int64_t>(postBufferHwLatencyUs);
    }

    // 规范化 UTF-8 ContainerID GUID（去空白与大括号、统一小写、过滤全零 GUID）
    inline std::string NormalizeContainerIdUtf8(std::string_view raw)
    {
        auto isTrim = [](char ch) noexcept {
            return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '\0';
        };
        size_t begin = 0u;
        size_t end = raw.size();
        while (begin < end && isTrim(raw[begin])) ++begin;
        while (end > begin && isTrim(raw[end - 1u])) --end;
        if (begin < end && raw[begin] == '{') ++begin;
        if (end > begin && raw[end - 1u] == '}') --end;
        while (begin < end && isTrim(raw[begin])) ++begin;
        while (end > begin && isTrim(raw[end - 1u])) --end;
        if (begin >= end)
        {
            return {};
        }

        std::string out;
        out.reserve(end - begin);
        bool hasNonZero = false;
        for (size_t i = begin; i < end; ++i)
        {
            char ch = raw[i];
            if (ch >= 'A' && ch <= 'Z')
            {
                ch = static_cast<char>(ch - 'A' + 'a');
            }
            if (ch != '0' && ch != '-')
            {
                hasNonZero = true;
            }
            out.push_back(ch);
        }
        if (!hasNonZero || out == "00000000-0000-0000-ffff-ffffffffffff")
        {
            return {};
        }
        return out;
    }

    inline constexpr uint16_t ByteSwap16(uint16_t v) noexcept
    {
        return static_cast<uint16_t>((v >> 8) | (v << 8));
    }

    inline constexpr bool AreEdidIdsCompatible(
        uint16_t epManuf,
        uint16_t epProd,
        uint16_t targetManuf,
        uint16_t targetProd) noexcept
    {
        if (epManuf == 0u || epProd == 0u || targetManuf == 0u || targetProd == 0u)
        {
            return false;
        }
        if (epProd != targetProd)
        {
            return false;
        }
        return (epManuf == targetManuf) || (ByteSwap16(epManuf) == targetManuf);
    }

    class AudioTopoDiagDeduper
    {
    public:
        bool ShouldEmitAndRecord(std::string_view nextSig)
        {
            if (m_hasEmitted && m_lastSig == nextSig)
            {
                return false;
            }
            m_lastSig.assign(nextSig);
            m_hasEmitted = true;
            return true;
        }

        void Reset() noexcept
        {
            m_lastSig.clear();
            m_hasEmitted = false;
        }

        bool HasEmitted() const noexcept { return m_hasEmitted; }
        std::string const& LastSignature() const noexcept { return m_lastSig; }

    private:
        std::string m_lastSig;
        bool m_hasEmitted{ false };
    };

    inline std::string FormatPackedLuidDiag(uint64_t packedLuid)
    {
        if (packedLuid == 0u)
        {
            return "-";
        }
        int32_t const highPart = static_cast<int32_t>(static_cast<uint32_t>(packedLuid >> 32));
        uint32_t const lowPart = static_cast<uint32_t>(packedLuid & 0xFFFFFFFFULL);
        char buf[40]{};
        std::snprintf(
            buf,
            sizeof(buf),
            "%d:0x%08x",
            static_cast<int>(highPart),
            static_cast<unsigned int>(lowPart));
        return std::string(buf);
    }

    inline std::string FormatEdidIdsDiag(uint16_t manufId, uint16_t prodId)
    {
        if (manufId == 0u && prodId == 0u)
        {
            return "-";
        }
        auto tryDecode3Letters = [](uint16_t beVal, char (&letters)[4]) noexcept -> bool {
            if ((beVal & 0x8000u) != 0u)
            {
                return false;
            }
            uint16_t const c0 = static_cast<uint16_t>((beVal >> 10) & 0x1Fu);
            uint16_t const c1 = static_cast<uint16_t>((beVal >> 5) & 0x1Fu);
            uint16_t const c2 = static_cast<uint16_t>(beVal & 0x1Fu);
            if (c0 < 1u || c0 > 26u || c1 < 1u || c1 > 26u || c2 < 1u || c2 > 26u)
            {
                return false;
            }
            letters[0] = static_cast<char>('A' + (c0 - 1u));
            letters[1] = static_cast<char>('A' + (c1 - 1u));
            letters[2] = static_cast<char>('A' + (c2 - 1u));
            letters[3] = '\0';
            return true;
        };

        char buf[48]{};
        char letters[4]{};
        if (manufId != 0u && prodId != 0u
            && (tryDecode3Letters(ByteSwap16(manufId), letters) || tryDecode3Letters(manufId, letters)))
        {
            std::snprintf(
                buf,
                sizeof(buf),
                "%s%04X(0x%04x:0x%04x)",
                letters,
                static_cast<unsigned int>(prodId),
                static_cast<unsigned int>(manufId),
                static_cast<unsigned int>(prodId));
            return std::string(buf);
        }
        std::snprintf(
            buf,
            sizeof(buf),
            "0x%04x:0x%04x",
            static_cast<unsigned int>(manufId),
            static_cast<unsigned int>(prodId));
        return std::string(buf);
    }

    inline std::string NormalizeAudioTransportFamily(std::string_view raw)
    {
        std::string lower;
        lower.reserve(raw.size());
        for (unsigned char ch : raw)
        {
            if (ch >= 'A' && ch <= 'Z')
            {
                lower.push_back(static_cast<char>(ch - 'A' + 'a'));
            }
            else if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n')
            {
                lower.push_back(static_cast<char>(ch));
            }
        }
        if (lower == "hdmi") return "hdmi";
        if (lower == "dp" || lower == "displayport") return "dp";
        if (lower == "usbc" || lower == "usb-c" || lower == "type-c" || lower == "typec") return "usbc";
        return {};
    }

    // 仅限本机 WASAPI 枚举期携带的显示器硬件关联提示（绝不序列化进 0x41 网络 JSON）
    struct LocalSpeakerHardwareHint
    {
        std::string containerId;
        std::string transportFamily;      // "hdmi" | "dp" | "usbc" | ""
        std::string deviceDesc;
        std::string jackConnType;         // IKsJackSinkInformation 原始值: "hdmi" | "dp" | ""
        std::string sinkDescription;      // KSJACK_SINK_INFORMATION::SinkDescription（独立字段）
        std::string adapterFriendlyName;  // PKEY_DeviceInterface_FriendlyName（仅诊断）
        std::string pnpInstanceId;        // KS 连接设备 ID 或 PKEY_Device_InstanceId（仅诊断）
        uint64_t sinkPortLuid{ 0 };       // KSJACK_SINK_INFORMATION::PortId (HighPart<<32 | LowPart)
        uint16_t edidManufacturerId{ 0 }; // KSJACK_SINK_INFORMATION::ManufacturerId
        uint16_t edidProductCodeId{ 0 };  // KSJACK_SINK_INFORMATION::ProductId
        uint32_t jackConnectionType{ 0 }; // KSJACK_DESCRIPTION::ConnectionType（仅诊断）
        uint32_t jackGeoLocation{ 0 };    // KSJACK_DESCRIPTION::GeoLocation（仅诊断）
        bool hasJackSinkInfo{ false };

        bool operator==(LocalSpeakerHardwareHint const&) const = default;
    };

    struct OnlineDisplaySpeakerTarget
    {
        std::string displayId;
        std::string friendlyName;
        bool supportsBleOrAdb{ false };
        bool supportsDdc{ false };
        bool hasPhysicalDisplay{ true };
        std::string containerId;        // 规范化小写 GUID
        std::string transportFamily;    // "hdmi" | "dp" | "usbc" | ""
        std::string physicalDisplayKey; // 规范物理拓扑 displayKey（\\?\DISPLAY#...）
        bool isInactive{ false };       // 软断开非活跃物理屏目标（用于保留 physicalDisplayKey 供拓扑过滤）
        uint64_t adapterLuid{ 0 };
        uint32_t vidpnTargetId{ 0 };
        bool hasVidpnTargetId{ false };
        uint32_t connectorInstance{ 0 };
        uint16_t edidManufacturerId{ 0 };
        uint16_t edidProductCodeId{ 0 };
        uint32_t edidSerialNumber{ 0 };
    };

    namespace CatalogMatchDetail
    {
        inline std::string ToAsciiLower(std::string_view input)
        {
            std::string out;
            out.reserve(input.size());
            for (unsigned char ch : input)
            {
                if (ch >= 'A' && ch <= 'Z')
                {
                    out.push_back(static_cast<char>(ch - 'A' + 'a'));
                }
                else
                {
                    out.push_back(static_cast<char>(ch));
                }
            }
            return out;
        }

        inline std::string ToAsciiUpper(std::string_view input)
        {
            std::string out;
            out.reserve(input.size());
            for (unsigned char ch : input)
            {
                if (ch >= 'a' && ch <= 'z')
                {
                    out.push_back(static_cast<char>(ch - 'a' + 'A'));
                }
                else
                {
                    out.push_back(static_cast<char>(ch));
                }
            }
            return out;
        }

        // 从 Windows PnP physicalDisplayKey（如 \\?\DISPLAY#XMI27B3#...）提取规范化 7 位 EDID 硬件 ID
        inline std::string ExtractEdidHardwareIdUtf8(std::string_view stableKey)
        {
            static constexpr std::string_view kDisplay = "DISPLAY";
            std::string const upper = ToAsciiUpper(stableKey);
            size_t const n = upper.size();
            for (size_t i = 0u; i + kDisplay.size() + 2u <= n; ++i)
            {
                if (i > 0u)
                {
                    char const prev = upper[i - 1u];
                    if (prev != '\\' && prev != '/' && prev != '?' && prev != '#') continue;
                }
                if (upper.compare(i, kDisplay.size(), kDisplay) != 0) continue;
                char const sep = upper[i + kDisplay.size()];
                if (sep != '#' && sep != '\\') continue;

                size_t const hwStart = i + kDisplay.size() + 1u;
                size_t hwEnd = hwStart;
                while (hwEnd < n && upper[hwEnd] != '#' && upper[hwEnd] != '\\') ++hwEnd;
                if (hwEnd - hwStart != 7u) continue;

                bool valid = true;
                for (size_t k = 0u; k < 3u; ++k)
                {
                    char const ch = upper[hwStart + k];
                    if (ch < 'A' || ch > 'Z') { valid = false; break; }
                }
                for (size_t k = 3u; valid && k < 7u; ++k)
                {
                    char const ch = upper[hwStart + k];
                    if (!((ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'F')))
                    {
                        valid = false;
                        break;
                    }
                }
                if (valid)
                {
                    return upper.substr(hwStart, 7u);
                }
            }
            return {};
        }

        inline bool TryEncodeEdidHardwareIdUtf8(
            std::string_view hwId,
            uint16_t& outManufId,
            uint16_t& outProdId) noexcept
        {
            outManufId = 0u;
            outProdId = 0u;
            if (hwId.size() != 7u) return false;
            uint16_t c[3]{};
            for (size_t i = 0u; i < 3u; ++i)
            {
                char ch = hwId[i];
                if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
                if (ch < 'A' || ch > 'Z') return false;
                c[i] = static_cast<uint16_t>(ch - 'A' + 1);
            }
            uint16_t prod = 0u;
            for (size_t i = 3u; i < 7u; ++i)
            {
                char const ch = hwId[i];
                uint16_t nibble = 0u;
                if (ch >= '0' && ch <= '9') nibble = static_cast<uint16_t>(ch - '0');
                else if (ch >= 'A' && ch <= 'F') nibble = static_cast<uint16_t>(ch - 'A' + 10);
                else if (ch >= 'a' && ch <= 'f') nibble = static_cast<uint16_t>(ch - 'a' + 10);
                else return false;
                prod = static_cast<uint16_t>((prod << 4) | nibble);
            }
            uint16_t const manufBe = static_cast<uint16_t>((c[0] << 10) | (c[1] << 5) | c[2]);
            outManufId = ByteSwap16(manufBe);
            outProdId = prod;
            return true;
        }

        inline bool ContainsRedmiKeyword(std::string_view lowerName) noexcept
        {
            static constexpr std::array<std::string_view, 6> kKeywords = {
                "redmi", "g pro", "27u", "xiaomi", "mi monitor", "xmi"
            };
            for (std::string_view kw : kKeywords)
            {
                if (lowerName.find(kw) != std::string_view::npos)
                {
                    return true;
                }
            }
            return false;
        }
        inline std::string ExtractDisplayInterfaceTag(std::string_view rawName)
        {
            std::string const lower = ToAsciiLower(rawName);
            if (lower.find("thunderbolt") != std::string::npos)
            {
                return "TB";
            }
            if (lower.find("usb-c") != std::string::npos || lower.find("type-c") != std::string::npos)
            {
                return "USB-C";
            }
            if (lower.find("displayport") != std::string::npos
                || lower.find("dp audio") != std::string::npos
                || lower.find("(dp") != std::string::npos
                || lower.find(" dp)") != std::string::npos
                || lower.find("-dp") != std::string::npos
                || lower.find("_dp") != std::string::npos)
            {
                return "DP";
            }
            if (lower.find("hdmi") != std::string::npos)
            {
                return "HDMI";
            }
            return {};
        }

        inline std::string InterfaceTagFromTransportFamily(std::string_view transportFamily)
        {
            std::string const norm = NormalizeAudioTransportFamily(transportFamily);
            if (norm == "hdmi") return "HDMI";
            if (norm == "dp") return "DP";
            if (norm == "usbc") return "USB-C";
            return {};
        }

        inline void DisambiguateDuplicateDisplaySpeakerNames(
            std::vector<AudioEndpointDescriptor>& localOutputs,
            std::vector<std::string> const& originalNames,
            std::map<std::string, LocalSpeakerHardwareHint> const& hardwareHintsByUid = {})
        {
            std::map<std::string, std::vector<size_t>> groupsByLowerName;
            for (size_t i = 0u; i < localOutputs.size(); ++i)
            {
                auto const& ep = localOutputs[i];
                if (ep.isInput || ep.kind != AudioEndpointKind::DisplaySpeaker || ep.displayName.empty())
                {
                    continue;
                }
                groupsByLowerName[ToAsciiLower(ep.displayName)].push_back(i);
            }

            for (auto& [lowerKey, indices] : groupsByLowerName)
            {
                (void)lowerKey;
                if (indices.size() < 2u)
                {
                    continue;
                }

                // 尝试使用简洁接口标签（HDMI / DP / USB-C / TB）区分；仅当全部非空且两两唯一时采用
                std::vector<std::string> tags;
                tags.reserve(indices.size());
                bool allTagsDistinct = true;
                for (size_t idx : indices)
                {
                    std::string tag = (idx < originalNames.size())
                        ? ExtractDisplayInterfaceTag(originalNames[idx])
                        : std::string{};
                    if (tag.empty())
                    {
                        auto hIt = hardwareHintsByUid.find(localOutputs[idx].platformUid);
                        if (hIt == hardwareHintsByUid.end())
                        {
                            hIt = hardwareHintsByUid.find(localOutputs[idx].globalId);
                        }
                        if (hIt != hardwareHintsByUid.end())
                        {
                            tag = InterfaceTagFromTransportFamily(hIt->second.jackConnType);
                            if (tag.empty())
                            {
                                tag = InterfaceTagFromTransportFamily(hIt->second.transportFamily);
                            }
                            if (tag.empty())
                            {
                                tag = ExtractDisplayInterfaceTag(hIt->second.sinkDescription);
                            }
                            if (tag.empty())
                            {
                                tag = ExtractDisplayInterfaceTag(hIt->second.deviceDesc);
                            }
                        }
                    }
                    if (tag.empty() && localOutputs[idx].linkedDisplayKey.has_value())
                    {
                        tag = ExtractDisplayInterfaceTag(*localOutputs[idx].linkedDisplayKey);
                    }
                    if (tag.empty())
                    {
                        allTagsDistinct = false;
                        break;
                    }
                    if (std::find(tags.begin(), tags.end(), tag) != tags.end())
                    {
                        allTagsDistinct = false;
                        break;
                    }
                    tags.push_back(std::move(tag));
                }

                if (allTagsDistinct)
                {
                    for (size_t k = 0u; k < indices.size(); ++k)
                    {
                        localOutputs[indices[k]].displayName += " (" + tags[k] + ")";
                    }
                    continue;
                }

                // 否则按稳定标识排序附加极简序号 #1 / #2 ...（严格单色纯文本，无 Emoji）
                std::sort(indices.begin(), indices.end(), [&](size_t a, size_t b) noexcept {
                    auto const& ea = localOutputs[a];
                    auto const& eb = localOutputs[b];
                    std::string_view const ka = ea.physicalDisplayKey.has_value()
                        ? std::string_view(*ea.physicalDisplayKey)
                        : (ea.linkedDisplayKey.has_value()
                            ? std::string_view(*ea.linkedDisplayKey)
                            : std::string_view{});
                    std::string_view const kb = eb.physicalDisplayKey.has_value()
                        ? std::string_view(*eb.physicalDisplayKey)
                        : (eb.linkedDisplayKey.has_value()
                            ? std::string_view(*eb.linkedDisplayKey)
                            : std::string_view{});
                    if (ka != kb) return ka < kb;
                    if (ea.platformUid != eb.platformUid) return ea.platformUid < eb.platformUid;
                    return ea.globalId < eb.globalId;
                });
                for (size_t k = 0u; k < indices.size(); ++k)
                {
                    localOutputs[indices[k]].displayName += " #" + std::to_string(k + 1u);
                }
            }
        }
    } // namespace CatalogMatchDetail

    // 原地将真实本地 WASAPI .DisplaySpeaker 端点与在线/软断开外接屏配对（对齐 macOS AudioMixerCoordinator）：
    // 两阶段全局分层匹配（Two-Phase Global Tiered Matching）：
    //   Phase 1（isInactive == false 活跃物理屏）完整跑完 Pass A..F，确保软断开屏绝不抢占活跃屏；
    //   Phase 2（isInactive == true 软断开物理屏）仅在 Phase 1 后仍有未绑定 DisplaySpeaker 端点时执行。
    // 始终写入 physicalDisplayKey，同时保留 linkedDisplayKey 与 gainMode 原有语义（软断开目标降级 PureSoftwareDigital）。
    inline size_t BindDisplaySpeakersInPlace(
        std::vector<AudioEndpointDescriptor>& localOutputs,
        std::vector<OnlineDisplaySpeakerTarget> const& onlineDisplays,
        std::map<std::string, LocalSpeakerHardwareHint> const& hardwareHintsByUid = {})
    {
        if (localOutputs.empty())
        {
            return 0u;
        }

        std::vector<std::string> originalNames;
        originalNames.reserve(localOutputs.size());
        for (auto const& ep : localOutputs)
        {
            originalNames.push_back(ep.displayName);
        }

        if (onlineDisplays.empty())
        {
            CatalogMatchDetail::DisambiguateDuplicateDisplaySpeakerNames(
                localOutputs, originalNames, hardwareHintsByUid);
            return 0u;
        }

        size_t totalPhysicalCount = 0u;
        std::vector<std::string> lowerDisplayNames;
        std::vector<std::string> targetContainerIds;
        std::vector<std::string> targetTransports;
        std::vector<std::string> targetPnpIds;
        std::vector<uint16_t> targetManufIds;
        std::vector<uint16_t> targetProdIds;
        std::unordered_set<uint64_t> distinctTargetAdapterLuids;
        lowerDisplayNames.reserve(onlineDisplays.size());
        targetContainerIds.reserve(onlineDisplays.size());
        targetTransports.reserve(onlineDisplays.size());
        targetPnpIds.reserve(onlineDisplays.size());
        targetManufIds.reserve(onlineDisplays.size());
        targetProdIds.reserve(onlineDisplays.size());
        for (size_t i = 0u; i < onlineDisplays.size(); ++i)
        {
            auto const& disp = onlineDisplays[i];
            lowerDisplayNames.push_back(CatalogMatchDetail::ToAsciiLower(disp.friendlyName));
            targetContainerIds.push_back(NormalizeContainerIdUtf8(disp.containerId));
            targetTransports.push_back(NormalizeAudioTransportFamily(disp.transportFamily));

            std::string pnpId = CatalogMatchDetail::ExtractEdidHardwareIdUtf8(disp.physicalDisplayKey);
            uint16_t manufId = disp.edidManufacturerId;
            uint16_t prodId = disp.edidProductCodeId;
            if ((manufId == 0u || prodId == 0u) && !pnpId.empty())
            {
                uint16_t encManuf = 0u;
                uint16_t encProd = 0u;
                if (CatalogMatchDetail::TryEncodeEdidHardwareIdUtf8(pnpId, encManuf, encProd))
                {
                    manufId = encManuf;
                    prodId = encProd;
                }
            }
            targetPnpIds.push_back(std::move(pnpId));
            targetManufIds.push_back(manufId);
            targetProdIds.push_back(prodId);

            if (disp.hasPhysicalDisplay)
            {
                ++totalPhysicalCount;
                if (disp.adapterLuid != 0u)
                {
                    distinctTargetAdapterLuids.insert(disp.adapterLuid);
                }
            }
        }
        if (totalPhysicalCount == 0u)
        {
            CatalogMatchDetail::DisambiguateDuplicateDisplaySpeakerNames(
                localOutputs, originalNames, hardwareHintsByUid);
            return 0u;
        }
        bool const multiGpuAvailable = (distinctTargetAdapterLuids.size() >= 2u);

        auto findHintFor = [&](AudioEndpointDescriptor const& ep) -> LocalSpeakerHardwareHint const* {
            if (auto it = hardwareHintsByUid.find(ep.platformUid); it != hardwareHintsByUid.end())
            {
                return &it->second;
            }
            if (auto it = hardwareHintsByUid.find(ep.globalId); it != hardwareHintsByUid.end())
            {
                return &it->second;
            }
            return nullptr;
        };

        struct DisplaySpeakerEpInfo
        {
            size_t outIdx{ 0u };
            std::string epLower;
            std::string epContainerId;
            std::string epDescLower;
            std::string epSinkLower;
            std::string epTransport;
            uint64_t epPortLuid{ 0 };
            uint16_t epManufId{ 0 };
            uint16_t epProdId{ 0 };
            bool epHasRedmi{ false };
            std::optional<size_t> matchedTargetIdx;
        };

        std::vector<DisplaySpeakerEpInfo> epInfos;
        epInfos.reserve(localOutputs.size());
        for (size_t i = 0u; i < localOutputs.size(); ++i)
        {
            auto& ep = localOutputs[i];
            if (ep.isInput || ep.kind != AudioEndpointKind::DisplaySpeaker)
            {
                continue;
            }
            // 清除参与本轮重配对的陈旧显示绑定，防止历史错绑残留
            ep.physicalDisplayKey.reset();
            ep.linkedDisplayKey.reset();

            LocalSpeakerHardwareHint const* hint = findHintFor(ep);
            DisplaySpeakerEpInfo info{};
            info.outIdx = i;
            info.epLower = CatalogMatchDetail::ToAsciiLower(ep.displayName);
            info.epContainerId = hint ? NormalizeContainerIdUtf8(hint->containerId) : std::string{};
            info.epDescLower = hint ? CatalogMatchDetail::ToAsciiLower(hint->deviceDesc) : std::string{};
            info.epSinkLower = hint ? CatalogMatchDetail::ToAsciiLower(hint->sinkDescription) : std::string{};
            if (hint != nullptr)
            {
                info.epPortLuid = hint->sinkPortLuid;
                info.epManufId = hint->edidManufacturerId;
                info.epProdId = hint->edidProductCodeId;
                info.epTransport = NormalizeAudioTransportFamily(hint->jackConnType);
                if (info.epTransport.empty())
                {
                    info.epTransport = NormalizeAudioTransportFamily(hint->transportFamily);
                }
            }
            if (info.epTransport.empty())
            {
                info.epTransport = NormalizeAudioTransportFamily(
                    CatalogMatchDetail::ExtractDisplayInterfaceTag(ep.displayName));
            }
            if (info.epTransport.empty() && hint != nullptr && !hint->sinkDescription.empty())
            {
                info.epTransport = NormalizeAudioTransportFamily(
                    CatalogMatchDetail::ExtractDisplayInterfaceTag(hint->sinkDescription));
            }
            if (info.epTransport.empty() && hint != nullptr && !hint->deviceDesc.empty())
            {
                info.epTransport = NormalizeAudioTransportFamily(
                    CatalogMatchDetail::ExtractDisplayInterfaceTag(hint->deviceDesc));
            }
            info.epHasRedmi = CatalogMatchDetail::ContainsRedmiKeyword(info.epLower)
                || CatalogMatchDetail::ContainsRedmiKeyword(info.epSinkLower)
                || CatalogMatchDetail::ContainsRedmiKeyword(info.epDescLower);
            epInfos.push_back(std::move(info));
        }

        bool anyEpMatchesTargetAdapterLuid = false;
        if (multiGpuAvailable)
        {
            for (auto const& epInfo : epInfos)
            {
                if (epInfo.epPortLuid != 0u && distinctTargetAdapterLuids.contains(epInfo.epPortLuid))
                {
                    anyEpMatchesTargetAdapterLuid = true;
                    break;
                }
            }
        }

        // 全局（跨 active + inactive）统计 ContainerID 出现次数，识别经证实的 1:1 跨子系统物理容器锁
        auto hasExplicitTransportConflict = [&](DisplaySpeakerEpInfo const& info, size_t targetIdx) noexcept -> bool {
            return !info.epTransport.empty()
                && !targetTransports[targetIdx].empty()
                && info.epTransport != targetTransports[targetIdx];
        };

        std::unordered_map<std::string, size_t> epCidCounts;
        std::unordered_map<std::string, size_t> epCidUniqueIndex;
        for (size_t ei = 0u; ei < epInfos.size(); ++ei)
        {
            std::string const& cid = epInfos[ei].epContainerId;
            if (!cid.empty())
            {
                ++epCidCounts[cid];
                epCidUniqueIndex[cid] = ei;
            }
        }
        std::unordered_map<std::string, size_t> targetCidCounts;
        std::unordered_map<std::string, size_t> targetCidUniqueIndex;
        for (size_t ti = 0u; ti < onlineDisplays.size(); ++ti)
        {
            if (!onlineDisplays[ti].hasPhysicalDisplay) continue;
            std::string const& cid = targetContainerIds[ti];
            if (!cid.empty())
            {
                ++targetCidCounts[cid];
                targetCidUniqueIndex[cid] = ti;
            }
        }

        std::unordered_set<std::string> validUniquePairedCids;
        for (auto const& [cid, epCnt] : epCidCounts)
        {
            if (epCnt != 1u) continue;
            auto tIt = targetCidCounts.find(cid);
            if (tIt == targetCidCounts.end() || tIt->second != 1u) continue;
            size_t const ei = epCidUniqueIndex[cid];
            size_t const ti = targetCidUniqueIndex[cid];
            if (!hasExplicitTransportConflict(epInfos[ei], ti))
            {
                validUniquePairedCids.insert(cid);
            }
        }

        std::vector<bool> displayBound(onlineDisplays.size(), false);

        auto sinkNameMatches = [&](DisplaySpeakerEpInfo const& info, size_t targetIdx) -> bool {
            std::string const& dn = lowerDisplayNames[targetIdx];
            if (dn.empty() || info.epSinkLower.empty()) return false;
            return info.epSinkLower.find(dn) != std::string::npos
                || dn.find(info.epSinkLower) != std::string::npos;
        };

        auto nameMatches = [&](DisplaySpeakerEpInfo const& info, size_t targetIdx) -> bool {
            std::string const& dn = lowerDisplayNames[targetIdx];
            if (dn.empty()) return false;
            if (!info.epLower.empty()
                && (info.epLower.find(dn) != std::string::npos || dn.find(info.epLower) != std::string::npos))
            {
                return true;
            }
            if (!info.epSinkLower.empty()
                && (info.epSinkLower.find(dn) != std::string::npos || dn.find(info.epSinkLower) != std::string::npos))
            {
                return true;
            }
            if (!info.epDescLower.empty()
                && (info.epDescLower.find(dn) != std::string::npos || dn.find(info.epDescLower) != std::string::npos))
            {
                return true;
            }
            return false;
        };

        auto adapterLuidMatches = [&](DisplaySpeakerEpInfo const& info, size_t targetIdx) noexcept -> bool {
            return multiGpuAvailable
                && info.epPortLuid != 0u
                && distinctTargetAdapterLuids.contains(info.epPortLuid)
                && onlineDisplays[targetIdx].adapterLuid == info.epPortLuid;
        };

        auto hasExplicitHardwareConflict = [&](DisplaySpeakerEpInfo const& info, size_t targetIdx) -> bool {
            // 1. 显式传输协议族硬冲突（如 hdmi vs dp / usbc）：全 Pass 绝对禁止跨口错绑
            if (hasExplicitTransportConflict(info, targetIdx))
            {
                return true;
            }
            // 2. 经全局证实的 1:1 配对 ContainerID 排他锁：
            //    绝不错杀未配对的孤立 GPU/Dock ContainerID 或共享非唯一 ContainerID
            if (!info.epContainerId.empty()
                && validUniquePairedCids.contains(info.epContainerId)
                && targetContainerIds[targetIdx] != info.epContainerId)
            {
                return true;
            }
            if (!targetContainerIds[targetIdx].empty()
                && validUniquePairedCids.contains(targetContainerIds[targetIdx])
                && info.epContainerId != targetContainerIds[targetIdx])
            {
                return true;
            }
            // 3. 多显卡精确归属 GPU 亲和门禁：仅当本机存在 >=2 张显卡且该端点 PortId 精确命中本机显卡 LUID 集合时，
            //    禁止跨显卡错绑到另一张已知不同 adapterLuid 的显示器（epPortLuid==0 或私有编码 100% 零误杀）
            if (multiGpuAvailable
                && info.epPortLuid != 0u
                && distinctTargetAdapterLuids.contains(info.epPortLuid)
                && onlineDisplays[targetIdx].adapterLuid != 0u
                && onlineDisplays[targetIdx].adapterLuid != info.epPortLuid)
            {
                return true;
            }
            return false;
        };

        // 判断两块物理显示器是否为硬件不可区分的同质孪生屏（防跨 Phase 盲绑导致误隐藏）
        auto areDisplayTwins = [&](size_t a, size_t b) -> bool {
            if (a == b) return false;
            if (!onlineDisplays[a].hasPhysicalDisplay || !onlineDisplays[b].hasPhysicalDisplay) return false;
            if (!targetContainerIds[a].empty() && validUniquePairedCids.contains(targetContainerIds[a])) return false;
            if (!targetContainerIds[b].empty() && validUniquePairedCids.contains(targetContainerIds[b])) return false;

            bool const transportCompatible = targetTransports[a].empty()
                || targetTransports[b].empty()
                || (targetTransports[a] == targetTransports[b]);
            if (!transportCompatible) return false;

            if (multiGpuAvailable
                && anyEpMatchesTargetAdapterLuid
                && onlineDisplays[a].adapterLuid != 0u
                && onlineDisplays[b].adapterLuid != 0u
                && onlineDisplays[a].adapterLuid != onlineDisplays[b].adapterLuid)
            {
                return false;
            }

            bool const bothHaveEdid = (targetManufIds[a] != 0u && targetProdIds[a] != 0u
                && targetManufIds[b] != 0u && targetProdIds[b] != 0u);
            if (bothHaveEdid)
            {
                return AreEdidIdsCompatible(
                    targetManufIds[a], targetProdIds[a], targetManufIds[b], targetProdIds[b]);
            }
            if (!targetPnpIds[a].empty() && !targetPnpIds[b].empty())
            {
                return targetPnpIds[a] == targetPnpIds[b];
            }
            return !lowerDisplayNames[a].empty() && lowerDisplayNames[a] == lowerDisplayNames[b];
        };

        auto hasCrossPhaseTwinAmbiguity = [&](size_t targetIdx, bool matchInactive) -> bool {
            if (!matchInactive)
            {
                // Phase 1：若存在未绑定的非活跃孪生屏且当前与 targetIdx 无冲突的未绑定端点数 >= 2，则存在跨阶段盲猜风险
                bool hasUnboundInactiveTwin = false;
                for (size_t j = 0u; j < onlineDisplays.size(); ++j)
                {
                    if (onlineDisplays[j].isInactive && !displayBound[j] && areDisplayTwins(targetIdx, j))
                    {
                        hasUnboundInactiveTwin = true;
                        break;
                    }
                }
                if (!hasUnboundInactiveTwin) return false;
                size_t compatibleUnboundEps = 0u;
                for (auto const& epInfo : epInfos)
                {
                    if (!epInfo.matchedTargetIdx.has_value() && !hasExplicitHardwareConflict(epInfo, targetIdx))
                    {
                        ++compatibleUnboundEps;
                    }
                }
                return compatibleUnboundEps >= 2u;
            }
            else
            {
                // Phase 2：若存在仍未绑定的活跃孪生屏，严禁单边绑定到非活跃屏导致误隐藏
                for (size_t j = 0u; j < onlineDisplays.size(); ++j)
                {
                    if (!onlineDisplays[j].isInactive && !displayBound[j] && areDisplayTwins(targetIdx, j))
                    {
                        return true;
                    }
                }
                return false;
            }
        };

        auto runTieredPhase = [&](bool matchInactive) {
            auto isCandidate = [&](size_t i) -> bool {
                return onlineDisplays[i].hasPhysicalDisplay
                    && !displayBound[i]
                    && (onlineDisplays[i].isInactive == matchInactive);
            };
            auto bindPair = [&](size_t epIdx, size_t targetIdx) {
                epInfos[epIdx].matchedTargetIdx = targetIdx;
                displayBound[targetIdx] = true;
            };

            // 通用严格双侧 1:1 唯一匹配执行器：批处理提交（枚举顺序无关）+ 迭代确定性消元
            auto runUniquePass = [&](auto&& predicate, bool isContainerIdPass) {
                bool progressed = true;
                while (progressed)
                {
                    progressed = false;
                    std::vector<std::vector<size_t>> candTargetsByEp(epInfos.size());
                    std::vector<std::vector<size_t>> candEpsByTarget(onlineDisplays.size());

                    for (size_t ei = 0u; ei < epInfos.size(); ++ei)
                    {
                        if (epInfos[ei].matchedTargetIdx.has_value()) continue;
                        for (size_t ti = 0u; ti < onlineDisplays.size(); ++ti)
                        {
                            if (!isCandidate(ti)) continue;
                            if (hasExplicitHardwareConflict(epInfos[ei], ti)) continue;
                            if (!predicate(epInfos[ei], ti)) continue;
                            candTargetsByEp[ei].push_back(ti);
                            candEpsByTarget[ti].push_back(ei);
                        }
                    }

                    std::vector<std::pair<size_t, size_t>> toCommit;
                    for (size_t ei = 0u; ei < epInfos.size(); ++ei)
                    {
                        if (candTargetsByEp[ei].size() != 1u) continue;
                        size_t const ti = candTargetsByEp[ei][0];
                        if (candEpsByTarget[ti].size() != 1u) continue;
                        if (!isContainerIdPass && hasCrossPhaseTwinAmbiguity(ti, matchInactive))
                        {
                            continue;
                        }
                        toCommit.emplace_back(ei, ti);
                    }

                    for (auto const& [ei, ti] : toCommit)
                    {
                        if (!epInfos[ei].matchedTargetIdx.has_value() && !displayBound[ti])
                        {
                            bindPair(ei, ti);
                            progressed = true;
                        }
                    }
                }
            };

            // Pass A (Tier 1a — 全局双侧 1:1 唯一 ContainerID 精确匹配)
            runUniquePass([&](DisplaySpeakerEpInfo const& info, size_t i) -> bool {
                return !info.epContainerId.empty()
                    && validUniquePairedCids.contains(info.epContainerId)
                    && targetContainerIds[i] == info.epContainerId;
            }, true);

            // Pass A2 (Tier 1b — 硬件线索 1:1 精确锁定：EDID / SinkDescription / 多显卡 AdapterLuid)
            // A2-1: 同 transportFamily + EDID 兼容 +（多显卡且端点报告有效 GPU LUID 时约束同 GPU）
            runUniquePass([&](DisplaySpeakerEpInfo const& info, size_t i) -> bool {
                if (info.epTransport.empty() || targetTransports[i] != info.epTransport) return false;
                if (!AreEdidIdsCompatible(info.epManufId, info.epProdId, targetManufIds[i], targetProdIds[i]))
                {
                    return false;
                }
                if (multiGpuAvailable
                    && info.epPortLuid != 0u
                    && distinctTargetAdapterLuids.contains(info.epPortLuid))
                {
                    return onlineDisplays[i].adapterLuid == info.epPortLuid;
                }
                return true;
            }, false);

            // A2-2: 同 transportFamily + ELD SinkDescription 名称匹配
            runUniquePass([&](DisplaySpeakerEpInfo const& info, size_t i) -> bool {
                return !info.epTransport.empty()
                    && targetTransports[i] == info.epTransport
                    && sinkNameMatches(info, i);
            }, false);

            // A2-3: EDID 厂商+产品 ID 1:1 唯一匹配
            runUniquePass([&](DisplaySpeakerEpInfo const& info, size_t i) -> bool {
                return AreEdidIdsCompatible(info.epManufId, info.epProdId, targetManufIds[i], targetProdIds[i]);
            }, false);

            // A2-4: 多显卡 AdapterLuid 1:1 唯一匹配
            runUniquePass([&](DisplaySpeakerEpInfo const& info, size_t i) -> bool {
                return adapterLuidMatches(info, i);
            }, false);

            // Pass B (Tier 2a — 明确 transportFamily + 型号名称 / Redmi 关键字 1:1 唯一匹配)
            runUniquePass([&](DisplaySpeakerEpInfo const& info, size_t i) -> bool {
                if (info.epTransport.empty() || targetTransports[i] != info.epTransport) return false;
                return nameMatches(info, i)
                    || (info.epHasRedmi && CatalogMatchDetail::ContainsRedmiKeyword(lowerDisplayNames[i]));
            }, false);

            // Pass C (Tier 2b — 唯一未绑定同明确 transportFamily)
            runUniquePass([&](DisplaySpeakerEpInfo const& info, size_t i) -> bool {
                return !info.epTransport.empty() && targetTransports[i] == info.epTransport;
            }, false);

            // Pass D (Tier 3a — 型号名称 1:1 唯一匹配，严守无硬件冲突)
            runUniquePass([&](DisplaySpeakerEpInfo const& info, size_t i) -> bool {
                return nameMatches(info, i);
            }, false);

            // Pass E (Tier 3b — Redmi / Xiaomi 关键字 1:1 唯一匹配，严守无硬件冲突)
            bool const isOnlyPhysicalTarget = (totalPhysicalCount == 1u);
            runUniquePass([&](DisplaySpeakerEpInfo const& info, size_t i) -> bool {
                return info.epHasRedmi
                    && (CatalogMatchDetail::ContainsRedmiKeyword(lowerDisplayNames[i]) || isOnlyPhysicalTarget);
            }, false);

            // Pass F (Tier 3c — 唯一剩余无冲突目标与唯一剩余无冲突端点 1:1 兜底，严禁越过硬件冲突)
            runUniquePass([&](DisplaySpeakerEpInfo const&, size_t) -> bool {
                return true;
            }, false);

            // 全机仅 1 台物理屏且仍有多个无冲突未绑定端点（如单屏双音频流）时，允许绑定首个无冲突端点
            if (totalPhysicalCount == 1u)
            {
                std::optional<size_t> onlyTargetIdx;
                size_t unboundTargets = 0u;
                for (size_t i = 0u; i < onlineDisplays.size(); ++i)
                {
                    if (isCandidate(i))
                    {
                        onlyTargetIdx = i;
                        ++unboundTargets;
                    }
                }
                if (unboundTargets == 1u
                    && onlyTargetIdx.has_value()
                    && !hasCrossPhaseTwinAmbiguity(*onlyTargetIdx, matchInactive))
                {
                    for (size_t ei = 0u; ei < epInfos.size(); ++ei)
                    {
                        if (epInfos[ei].matchedTargetIdx.has_value()) continue;
                        if (!hasExplicitHardwareConflict(epInfos[ei], *onlyTargetIdx))
                        {
                            bindPair(ei, *onlyTargetIdx);
                            break;
                        }
                    }
                }
            }
        };

        // 铁律：先完整执行 Phase 1（仅活跃物理屏），仅当仍有未绑定 DisplaySpeaker 端点时才进入 Phase 2（软断开物理屏）
        runTieredPhase(false);
        bool hasUnboundEndpoint = false;
        for (auto const& epInfo : epInfos)
        {
            if (!epInfo.matchedTargetIdx.has_value())
            {
                hasUnboundEndpoint = true;
                break;
            }
        }
        if (hasUnboundEndpoint)
        {
            runTieredPhase(true);
        }

        // Legacy 非物理拓扑合成目标兼容兜底：
        // 仅当全部剩余未绑定物理目标均无 physicalDisplayKey 且为活跃目标时执行（无任何 PhysicalTopology 隐藏风险），
        // 且依然 100% 严守 !hasExplicitHardwareConflict。
        bool hasUnboundAfterPhases = false;
        for (auto const& epInfo : epInfos)
        {
            if (!epInfo.matchedTargetIdx.has_value())
            {
                hasUnboundAfterPhases = true;
                break;
            }
        }
        if (hasUnboundAfterPhases)
        {
            bool hasLegacyTargets = false;
            bool allRemainingAreLegacySynthetic = true;
            for (size_t ti = 0u; ti < onlineDisplays.size(); ++ti)
            {
                if (!onlineDisplays[ti].hasPhysicalDisplay || displayBound[ti]) continue;
                if (!onlineDisplays[ti].physicalDisplayKey.empty() || onlineDisplays[ti].isInactive)
                {
                    allRemainingAreLegacySynthetic = false;
                    break;
                }
                hasLegacyTargets = true;
            }
            if (hasLegacyTargets && allRemainingAreLegacySynthetic)
            {
                // 第一轮：优先名称匹配
                for (size_t ei = 0u; ei < epInfos.size(); ++ei)
                {
                    if (epInfos[ei].matchedTargetIdx.has_value()) continue;
                    for (size_t ti = 0u; ti < onlineDisplays.size(); ++ti)
                    {
                        if (!onlineDisplays[ti].hasPhysicalDisplay || displayBound[ti]) continue;
                        if (hasExplicitHardwareConflict(epInfos[ei], ti)) continue;
                        if (nameMatches(epInfos[ei], ti))
                        {
                            epInfos[ei].matchedTargetIdx = ti;
                            displayBound[ti] = true;
                            break;
                        }
                    }
                }
                // 第二轮：顺序兜底无冲突合成目标
                for (size_t ei = 0u; ei < epInfos.size(); ++ei)
                {
                    if (epInfos[ei].matchedTargetIdx.has_value()) continue;
                    for (size_t ti = 0u; ti < onlineDisplays.size(); ++ti)
                    {
                        if (!onlineDisplays[ti].hasPhysicalDisplay || displayBound[ti]) continue;
                        if (hasExplicitHardwareConflict(epInfos[ei], ti)) continue;
                        epInfos[ei].matchedTargetIdx = ti;
                        displayBound[ti] = true;
                        break;
                    }
                }
            }
        }

        size_t boundCount = 0u;
        for (auto const& epInfo : epInfos)
        {
            if (!epInfo.matchedTargetIdx.has_value())
            {
                continue;
            }
            auto& ep = localOutputs[epInfo.outIdx];
            auto const& target = onlineDisplays[*epInfo.matchedTargetIdx];
            if (!target.physicalDisplayKey.empty())
            {
                ep.physicalDisplayKey = target.physicalDisplayKey;
            }
            if (!target.displayId.empty())
            {
                ep.linkedDisplayKey = target.displayId;
            }
            if (!target.isInactive && target.supportsBleOrAdb)
            {
                ep.gainMode = OutputGainControlMode::SmartMonitorBleAdb;
            }
            else if (!target.isInactive && target.supportsDdc)
            {
                ep.gainMode = OutputGainControlMode::DdcHardwareVcp62;
            }
            else
            {
                ep.gainMode = OutputGainControlMode::PureSoftwareDigital;
            }
            if (!target.friendlyName.empty())
            {
                ep.displayName = target.friendlyName;
            }
            ++boundCount;
        }
        CatalogMatchDetail::DisambiguateDuplicateDisplaySpeakerNames(
            localOutputs, originalNames, hardwareHintsByUid);
        return boundCount;
    }

    // =========================================================================
    // 3.8 物理拓扑驱动的音频动态归一、禁静音共享功放保护与 10s 路由承接（与 macOS 对称）
    // =========================================================================

    inline std::string NormalizeTopologyEndpointKey(std::string_view endpointKey)
    {
        auto parsed = PhysicalTopology::ParseEndpointKey(endpointKey);
        if (!parsed.has_value())
        {
            return CatalogMatchDetail::ToAsciiLower(endpointKey);
        }
        return PhysicalTopology::MakeEndpointKey(
            parsed->first,
            CatalogMatchDetail::ToAsciiLower(parsed->second));
    }

    struct PhysicalTopologyAudioEndpointDecision
    {
        bool isVisible{ true };
        bool isInactiveSharedOrOffDisplay{ false };
        bool belongsToSharedPhysicalMonitor{ false };
        std::string projectedDisplayName;
        std::string monitorStableKey;
        std::string endpointKey;
        std::string activePortKind;

        bool operator==(PhysicalTopologyAudioEndpointDecision const&) const = default;
    };

    struct PhysicalTopologyAudioProjection
    {
        std::map<std::string, PhysicalTopologyAudioEndpointDecision> byGlobalId;
        std::map<std::string, std::string> activeEndpointKeyByMonitor;
        std::map<std::string, std::string> monitorKeyByNormalizedEndpointKey;

        bool IsEndpointVisible(std::string const& globalId) const noexcept
        {
            auto it = byGlobalId.find(globalId);
            return (it == byGlobalId.end()) ? true : it->second.isVisible;
        }

        bool IsEndpointInactive(std::string const& globalId) const noexcept
        {
            auto it = byGlobalId.find(globalId);
            return (it != byGlobalId.end()) && it->second.isInactiveSharedOrOffDisplay;
        }

        // 铁律：共享物理显示器的非活跃（已切走）音频端点严禁触发 BLE/ADB 或 DDC 硬件静音，避免把对端正在听的共享功放静音！
        bool ShouldBlockDisplayHardwareMute(std::string const& globalId) const noexcept
        {
            auto it = byGlobalId.find(globalId);
            if (it == byGlobalId.end()) return false;
            return it->second.belongsToSharedPhysicalMonitor && it->second.isInactiveSharedOrOffDisplay;
        }

        std::string ProjectedNameFor(AudioEndpointDescriptor const& ep) const
        {
            auto it = byGlobalId.find(ep.globalId);
            if (it != byGlobalId.end() && !it->second.projectedDisplayName.empty())
            {
                return it->second.projectedDisplayName;
            }
            return ep.displayName;
        }
    };

    // 纯函数守卫：AudioMixerEngine Level-2 显示器功放静音必须避开被切走的共享物理显示器
    inline constexpr bool ShouldAllowLevel2DisplayHardwareMute(
        AudioEndpointKind defaultRenderKind,
        bool hasDisplayMuteCallback,
        bool isBlockedSharedDisplay) noexcept
    {
        return defaultRenderKind == AudioEndpointKind::DisplaySpeaker
            && hasDisplayMuteCallback
            && !isBlockedSharedDisplay;
    }

    // 纯状态门控（RC-1A）：仅在非 Level-3 接管态且 Level-1 端点静音激活时拦截默认物理端点的队列硬件写请求
    inline bool ShouldBlockHardwareVolumeWriteByLevel1Silence(
        bool level3BusEngaged,
        bool level1MuteEngaged,
        std::string_view targetUid,
        std::string_view defaultUid) noexcept
    {
        return !level3BusEngaged
            && level1MuteEngaged
            && !defaultUid.empty()
            && (targetUid == defaultUid);
    }

    inline PhysicalTopologyAudioProjection ResolvePhysicalTopologyAudioVisibility(
        std::vector<AudioEndpointDescriptor> const& catalog,
        PhysicalTopology::ResolvedPhysicalTopology const& topology)
    {
        PhysicalTopologyAudioProjection proj{};

        std::unordered_set<std::string> onlineDisplaySpeakerNormEps;
        onlineDisplaySpeakerNormEps.reserve(catalog.size());
        for (auto const& ep : catalog)
        {
            if (ep.isInput || !ep.isOnline || ep.kind != AudioEndpointKind::DisplaySpeaker) continue;
            if (!ep.physicalDisplayKey.has_value() || ep.physicalDisplayKey->empty()) continue;
            onlineDisplaySpeakerNormEps.insert(
                NormalizeTopologyEndpointKey(PhysicalTopology::MakeEndpointKey(ep.hostId, *ep.physicalDisplayKey)));
        }

        struct MonitorAudioInfo
        {
            PhysicalTopology::ResolvedPhysicalMonitor const* monitor{ nullptr };
            std::string activeNormEpKey;
            std::string activeRawEpKey;
            std::string activePortKind;
        };

        std::vector<MonitorAudioInfo> monInfos;
        monInfos.reserve(topology.monitors.size());
        std::unordered_map<std::string, size_t> monitorInfoIndexByNormEp;

        for (auto const& mon : topology.monitors)
        {
            MonitorAudioInfo info{};
            info.monitor = &mon;

            if (mon.merged)
            {
                // 1. 明确 active 端口优先
                for (auto const& p : mon.ports)
                {
                    if (p.active && p.endpointKey.has_value() && !p.endpointKey->empty())
                    {
                        info.activeRawEpKey = *p.endpointKey;
                        info.activeNormEpKey = NormalizeTopologyEndpointKey(*p.endpointKey);
                        info.activePortKind = p.kind;
                        break;
                    }
                }
                // 2. needsActiveChoice（双端同时在线尚未择主）时，确定性选择唯一有效活跃端口，杜绝重复与全隐
                if (info.activeNormEpKey.empty() && mon.needsActiveChoice)
                {
                    PhysicalTopology::ResolvedPhysicalPort const* best = nullptr;
                    bool bestOnlineInCatalog = false;
                    for (auto const& p : mon.ports)
                    {
                        if (p.host < 0 || !p.endpointKey.has_value() || p.endpointKey->empty()) continue;
                        std::string const normEp = NormalizeTopologyEndpointKey(*p.endpointKey);
                        bool const inCat = onlineDisplaySpeakerNormEps.contains(normEp);
                        if (!best)
                        {
                            best = &p;
                            bestOnlineInCatalog = inCat;
                            continue;
                        }
                        if (inCat != bestOnlineInCatalog)
                        {
                            if (inCat) { best = &p; bestOnlineInCatalog = true; }
                            continue;
                        }
                        if (p.confirmed != best->confirmed)
                        {
                            if (p.confirmed) { best = &p; bestOnlineInCatalog = inCat; }
                            continue;
                        }
                        if (p.host != best->host)
                        {
                            if (p.host < best->host) { best = &p; bestOnlineInCatalog = inCat; }
                            continue;
                        }
                        if (*p.endpointKey < *best->endpointKey)
                        {
                            best = &p;
                            bestOnlineInCatalog = inCat;
                        }
                    }
                    if (best != nullptr && best->endpointKey.has_value())
                    {
                        info.activeRawEpKey = *best->endpointKey;
                        info.activeNormEpKey = NormalizeTopologyEndpointKey(*best->endpointKey);
                        info.activePortKind = best->kind;
                    }
                }
            }
            else if (!mon.off)
            {
                for (auto const& p : mon.ports)
                {
                    if (p.active && p.endpointKey.has_value() && !p.endpointKey->empty())
                    {
                        info.activeRawEpKey = *p.endpointKey;
                        info.activeNormEpKey = NormalizeTopologyEndpointKey(*p.endpointKey);
                        info.activePortKind = p.kind;
                        break;
                    }
                }
                if (info.activeNormEpKey.empty() && !mon.endpointKeys.empty())
                {
                    info.activeRawEpKey = mon.endpointKeys.front();
                    info.activeNormEpKey = NormalizeTopologyEndpointKey(info.activeRawEpKey);
                    if (!mon.ports.empty())
                    {
                        info.activePortKind = mon.ports.front().kind;
                    }
                }
            }

            size_t const infoIdx = monInfos.size();
            if (!info.activeRawEpKey.empty())
            {
                proj.activeEndpointKeyByMonitor[mon.stableKey] = info.activeRawEpKey;
            }
            for (auto const& epKey : mon.endpointKeys)
            {
                std::string const normEp = NormalizeTopologyEndpointKey(epKey);
                monitorInfoIndexByNormEp.emplace(normEp, infoIdx);
                proj.monitorKeyByNormalizedEndpointKey.emplace(normEp, mon.stableKey);
            }
            for (auto const& p : mon.ports)
            {
                if (p.endpointKey.has_value() && !p.endpointKey->empty())
                {
                    std::string const normEp = NormalizeTopologyEndpointKey(*p.endpointKey);
                    monitorInfoIndexByNormEp.emplace(normEp, infoIdx);
                    proj.monitorKeyByNormalizedEndpointKey.emplace(normEp, mon.stableKey);
                }
            }
            monInfos.push_back(std::move(info));
        }

        // 逐端点判定可见性与物理显示器名称投影
        std::map<std::string, std::vector<std::string>> visibleDisplaySpeakerGlobalIdsByLowerName;
        for (auto const& ep : catalog)
        {
            if (ep.isInput) continue;
            PhysicalTopologyAudioEndpointDecision dec{};
            dec.isVisible = true;
            dec.isInactiveSharedOrOffDisplay = false;
            dec.belongsToSharedPhysicalMonitor = false;
            dec.projectedDisplayName = ep.displayName;

            if (ep.kind == AudioEndpointKind::DisplaySpeaker
                && ep.physicalDisplayKey.has_value()
                && !ep.physicalDisplayKey->empty())
            {
                std::string const epKey = PhysicalTopology::MakeEndpointKey(ep.hostId, *ep.physicalDisplayKey);
                std::string const normEpKey = NormalizeTopologyEndpointKey(epKey);
                dec.endpointKey = epKey;
                if (auto it = monitorInfoIndexByNormEp.find(normEpKey); it != monitorInfoIndexByNormEp.end())
                {
                    auto const& info = monInfos[it->second];
                    auto const& mon = *info.monitor;
                    dec.monitorStableKey = mon.stableKey;
                    dec.belongsToSharedPhysicalMonitor = mon.merged;
                    bool const isActive = !info.activeNormEpKey.empty() && (normEpKey == info.activeNormEpKey);
                    dec.isVisible = isActive;
                    dec.isInactiveSharedOrOffDisplay = !isActive;
                    dec.activePortKind = info.activePortKind;
                    if (!mon.name.empty())
                    {
                        dec.projectedDisplayName = mon.name;
                    }
                    if (isActive && ep.isOnline)
                    {
                        visibleDisplaySpeakerGlobalIdsByLowerName[CatalogMatchDetail::ToAsciiLower(dec.projectedDisplayName)]
                            .push_back(ep.globalId);
                    }
                }
            }
            proj.byGlobalId[ep.globalId] = std::move(dec);
        }

        // 仅当两台不同活跃物理显示器投影名完全重名时，追加简短接口/序号后缀
        for (auto& [lowerName, globalIds] : visibleDisplaySpeakerGlobalIdsByLowerName)
        {
            (void)lowerName;
            if (globalIds.size() < 2u) continue;
            std::unordered_set<std::string> distinctMonitors;
            for (auto const& gid : globalIds)
            {
                distinctMonitors.insert(proj.byGlobalId[gid].monitorStableKey);
            }
            if (distinctMonitors.size() < 2u) continue;

            std::vector<std::string> tags;
            tags.reserve(globalIds.size());
            bool allTagsDistinct = true;
            for (auto const& gid : globalIds)
            {
                std::string tag = CatalogMatchDetail::InterfaceTagFromTransportFamily(
                    proj.byGlobalId[gid].activePortKind);
                if (tag.empty() || std::find(tags.begin(), tags.end(), tag) != tags.end())
                {
                    allTagsDistinct = false;
                    break;
                }
                tags.push_back(std::move(tag));
            }
            if (allTagsDistinct)
            {
                for (size_t i = 0u; i < globalIds.size(); ++i)
                {
                    proj.byGlobalId[globalIds[i]].projectedDisplayName += " (" + tags[i] + ")";
                }
            }
            else
            {
                std::sort(globalIds.begin(), globalIds.end(), [&](std::string const& a, std::string const& b) {
                    auto const& da = proj.byGlobalId[a];
                    auto const& db = proj.byGlobalId[b];
                    if (da.monitorStableKey != db.monitorStableKey)
                    {
                        return da.monitorStableKey < db.monitorStableKey;
                    }
                    return a < b;
                });
                for (size_t i = 0u; i < globalIds.size(); ++i)
                {
                    proj.byGlobalId[globalIds[i]].projectedDisplayName += " #" + std::to_string(i + 1u);
                }
            }
        }

        return proj;
    }

    inline constexpr uint64_t kMonitorAudioTransferWindowMs = 10000u;

    struct AudioTileMutationPacket
    {
        std::string entityKind; // "mic" | "host" | "output" | "micReceiver" | "activeMic" | "outputRoute"
        std::string entityId;
        int volume{ 0 };
        int preMuteVolume{ 50 };
        bool muted{ false };
        std::optional<bool> enabled;
        std::optional<std::vector<std::string>> routedHostIds;
        uint64_t lamportSeq{ 0 };
        std::string writerHostId;

        bool operator==(AudioTileMutationPacket const&) const = default;
    };

    struct PendingMonitorAudioTransfer
    {
        std::string monitorStableKey;
        std::string targetEndpointKey;      // 规范化 "<localHostId>|<lowerDisplayKey>"
        std::vector<std::string> routedHostIds; // 已归一化（可为空，表示原端点无路由，防止默认播种误开）
        bool wasFocused{ false };
        uint64_t expiresAtMs{ 0u };

        bool operator==(PendingMonitorAudioTransfer const&) const = default;
    };

    struct MonitorAudioTransferConsumeResult
    {
        std::vector<AudioTileMutationPacket> mutations;
        std::optional<std::string> newFocusedOutputId;
        size_t consumedCount{ 0u };
    };

    // 10s 热插拔单写者路由承接管理器（覆盖默认路由播种，空路由不误开，超时自动放弃）
    class MonitorAudioTransferManager
    {
    public:
        void Register(
            std::string monitorStableKey,
            std::string_view targetEndpointKey,
            std::vector<std::string> const& routedHostIds,
            bool wasFocused,
            uint64_t nowMs,
            uint64_t windowMs = kMonitorAudioTransferWindowMs)
        {
            std::string const normTarget = NormalizeTopologyEndpointKey(targetEndpointKey);
            if (normTarget.empty()) return;

            PruneExpired(nowMs);
            m_pending.erase(
                std::remove_if(
                    m_pending.begin(),
                    m_pending.end(),
                    [&](PendingMonitorAudioTransfer const& p) {
                        return p.targetEndpointKey == normTarget
                            || (!monitorStableKey.empty() && p.monitorStableKey == monitorStableKey);
                    }),
                m_pending.end());

            PendingMonitorAudioTransfer entry{};
            entry.monitorStableKey = std::move(monitorStableKey);
            entry.targetEndpointKey = normTarget;
            entry.routedHostIds = NormalizeRoutedHostIds(routedHostIds);
            entry.wasFocused = wasFocused;
            entry.expiresAtMs = nowMs + windowMs;
            m_pending.push_back(std::move(entry));
        }

        void PruneExpired(uint64_t nowMs)
        {
            m_pending.erase(
                std::remove_if(
                    m_pending.begin(),
                    m_pending.end(),
                    [nowMs](PendingMonitorAudioTransfer const& p) {
                        return nowMs > p.expiresAtMs;
                    }),
                m_pending.end());
        }

        bool HasPendingForEndpointKey(std::string_view endpointKey, uint64_t nowMs) const
        {
            std::string const norm = NormalizeTopologyEndpointKey(endpointKey);
            for (auto const& p : m_pending)
            {
                if (nowMs <= p.expiresAtMs && p.targetEndpointKey == norm)
                {
                    return true;
                }
            }
            return false;
        }

        size_t PendingCount() const noexcept { return m_pending.size(); }

        void Clear() { m_pending.clear(); }

        template <typename NextStampFn>
        MonitorAudioTransferConsumeResult TryConsumeForCatalog(
            DistributedAudioMixerState& state,
            std::vector<AudioEndpointDescriptor> const& catalog,
            std::string_view localHostId,
            uint64_t nowMs,
            NextStampFn&& nextStamp)
        {
            MonitorAudioTransferConsumeResult result{};
            PruneExpired(nowMs);
            if (m_pending.empty() || localHostId.empty())
            {
                return result;
            }

            for (auto const& ep : catalog)
            {
                if (ep.isInput
                    || !ep.isOnline
                    || ep.kind != AudioEndpointKind::DisplaySpeaker
                    || ep.hostId != localHostId
                    || !ep.physicalDisplayKey.has_value()
                    || ep.physicalDisplayKey->empty())
                {
                    continue;
                }

                std::string const normEp = NormalizeTopologyEndpointKey(
                    PhysicalTopology::MakeEndpointKey(ep.hostId, *ep.physicalDisplayKey));
                auto it = std::find_if(
                    m_pending.begin(),
                    m_pending.end(),
                    [&](PendingMonitorAudioTransfer const& p) {
                        return p.targetEndpointKey == normEp && nowMs <= p.expiresAtMs;
                    });
                if (it == m_pending.end())
                {
                    continue;
                }

                PendingMonitorAudioTransfer transfer = std::move(*it);
                m_pending.erase(it);

                auto const normalizedRoutes = NormalizeRoutedHostIds(transfer.routedHostIds);
                auto const stamp = nextStamp();
                state.outputRoutes[ep.globalId] = normalizedRoutes;
                state.outputRouteStamps[ep.globalId] = stamp;

                AudioTileMutationPacket mut{};
                mut.entityKind = "outputRoute";
                mut.entityId = ep.globalId;
                mut.routedHostIds = normalizedRoutes;
                mut.lamportSeq = stamp.lamportSeq;
                mut.writerHostId = stamp.writerHostId;
                result.mutations.push_back(std::move(mut));

                if (transfer.wasFocused)
                {
                    result.newFocusedOutputId = ep.globalId;
                }
                ++result.consumedCount;
            }
            return result;
        }

    private:
        std::vector<PendingMonitorAudioTransfer> m_pending;
    };

    struct AudioGlobalVolumeStepPacket
    {
        std::string senderHostId;
        std::string action; // "up" | "down" | "mute"
        int deltaPct{ 0 };
        uint64_t eventId{ 0 };
        std::string targetHostId{}; // 可选目标主机（空串表示 Legacy 全量路由模式）

        bool operator==(AudioGlobalVolumeStepPacket const&) const = default;
    };

    // 校验 0x44 全局音量步进包：拦截本机回环并按 eventId 滑窗去重
    inline bool ShouldAcceptGlobalVolumeStep(
        AudioGlobalVolumeStepPacket const& packet,
        std::string_view localHostId,
        AudioEventDedupWindow& dedupWindow) noexcept
    {
        if (!localHostId.empty() && packet.senderHostId == localHostId)
        {
            return false;
        }
        return dedupWindow.Accept(packet.eventId);
    }

    inline constexpr uint32_t kMaxSyncGroupRemoteBudgetUs = 350000u;
    inline constexpr uint32_t kHwLatencyQuantizeStepUs = 5000u;

    // 5ms 向上量化活跃硬件延迟并 clamp 至 350ms，避免 WASAPI 抖动触发 0x45 频繁重发
    inline uint32_t QuantizeHwLatencyUs(uint32_t rawUs) noexcept
    {
        if (rawUs == 0u)
        {
            return 0u;
        }
        uint64_t const step = static_cast<uint64_t>(kHwLatencyQuantizeStepUs);
        uint64_t const quantized = ((static_cast<uint64_t>(rawUs) + (step - 1ull)) / step) * step;
        return static_cast<uint32_t>(std::min<uint64_t>(kMaxSyncGroupRemoteBudgetUs, quantized));
    }

    // 动态计算跨机 SyncGroup 远端延迟预算（Solo 返回 0；多输出时计入对端实测硬件延迟并 clamp 至 350ms）
    inline uint32_t ComputeRemoteSyncGroupBudgetUs(
        bool hasRemoteInSharedSyncGroup,
        uint32_t maxOutputsPerSource,
        bool isWired,
        uint32_t peerMaxActiveHwLatencyUs) noexcept
    {
        if (maxOutputsPerSource < 2u || !hasRemoteInSharedSyncGroup)
        {
            return 0u;
        }
        uint64_t const base = isWired ? 55000ull : 75000ull;
        uint64_t const margin = isWired ? 35000ull : 50000ull;
        uint64_t const dyn = (peerMaxActiveHwLatencyUs > 0u)
            ? (static_cast<uint64_t>(peerMaxActiveHwLatencyUs) + margin)
            : base;
        return static_cast<uint32_t>(std::min<uint64_t>(kMaxSyncGroupRemoteBudgetUs, std::max(base, dyn)));
    }

    struct AudioStreamSubscriptionPacket
    {
        std::string subscriberHostId;
        bool wantSystemAudio{ false };
        bool wantActiveMic{ false };
        uint16_t targetUdpPort{ PeerProtocol::kUdpAudioMediaPort };
        uint32_t maxActiveHwLatencyUs{ 0u };
        bool forAecOnly{ false };

        bool operator==(AudioStreamSubscriptionPacket const&) const = default;
    };

    struct AudioDiagnosticStatsPacket
    {
        std::string hostId;
        double jitterMs{ 0.0 };
        int packetLossPermille{ 0 };
        double asrcRatioPpm{ 0.0 };
        double ringLevelMs{ 0.0 };
        int aecDelayMs{ 0 };
        double aecErleDb{ 0.0 };
        std::optional<uint16_t> activeMicLevelPermille;

        bool operator==(AudioDiagnosticStatsPacket const&) const = default;
    };

    namespace JsonDetail
    {
        using PeerProtocol::Json::Array;
        using PeerProtocol::Json::Object;
        using PeerProtocol::Json::Value;

        inline Value EncodeStamp(EntityVersionStamp const& s)
        {
            Object obj;
            obj["lamportSeq"] = Value(s.lamportSeq);
            obj["writerHostId"] = Value(s.writerHostId);
            return Value(std::move(obj));
        }

        inline EntityVersionStamp DecodeStamp(Value const* v)
        {
            EntityVersionStamp s{};
            if (!v || !v->IsObject()) return s;
            if (auto const* seq = v->Get("lamportSeq")) s.lamportSeq = static_cast<uint64_t>(std::max<int64_t>(0, seq->AsInt64(0)));
            if (auto const* w = v->Get("writerHostId")) s.writerHostId = w->AsString();
            return s;
        }

        inline Value EncodeVolumeMuteState(VolumeMuteState const& st)
        {
            Object obj;
            obj["volume"] = Value(st.volume);
            obj["preMuteVolume"] = Value(st.preMuteVolume);
            obj["muted"] = Value(st.muted);
            obj["stamp"] = EncodeStamp(st.stamp);
            return Value(std::move(obj));
        }

        inline VolumeMuteState DecodeVolumeMuteState(Value const* v)
        {
            VolumeMuteState st{};
            if (!v || !v->IsObject()) return st;
            if (auto const* vol = v->Get("volume")) st.volume = std::clamp(static_cast<int>(vol->AsInt64(50)), 0, 100);
            if (auto const* pre = v->Get("preMuteVolume")) st.preMuteVolume = std::clamp(static_cast<int>(pre->AsInt64(50)), 0, 100);
            if (auto const* m = v->Get("muted")) st.muted = m->AsBool(false);
            st.stamp = DecodeStamp(v->Get("stamp"));
            return st;
        }

        inline Value EncodeEndpoint(AudioEndpointDescriptor const& d)
        {
            Object obj;
            obj["globalId"] = Value(d.globalId);
            obj["hostId"] = Value(d.hostId);
            obj["hostShortName"] = Value(d.hostShortName);
            obj["platformUid"] = Value(d.platformUid);
            obj["displayName"] = Value(d.displayName);
            obj["isInput"] = Value(d.isInput);
            obj["kind"] = Value(std::string(ToString(d.kind)));
            obj["gainMode"] = Value(std::string(ToString(d.gainMode)));
            if (d.linkedDisplayKey.has_value())
            {
                obj["linkedDisplayKey"] = Value(*d.linkedDisplayKey);
            }
            else
            {
                obj["linkedDisplayKey"] = Value(nullptr);
            }
            if (d.physicalDisplayKey.has_value())
            {
                obj["physicalDisplayKey"] = Value(*d.physicalDisplayKey);
            }
            else
            {
                obj["physicalDisplayKey"] = Value(nullptr);
            }
            obj["isOnline"] = Value(d.isOnline);
            obj["isSuspendedByDisconnect"] = Value(d.isSuspendedByDisconnect);
            return Value(std::move(obj));
        }

        inline std::optional<AudioEndpointDescriptor> DecodeEndpoint(Value const* v)
        {
            if (!v || !v->IsObject()) return std::nullopt;
            AudioEndpointDescriptor d{};
            if (auto const* f = v->Get("globalId")) d.globalId = f->AsString();
            if (auto const* f = v->Get("hostId")) d.hostId = f->AsString();
            if (auto const* f = v->Get("hostShortName")) d.hostShortName = f->AsString();
            if (auto const* f = v->Get("platformUid")) d.platformUid = f->AsString();
            if (auto const* f = v->Get("displayName")) d.displayName = f->AsString();
            if (auto const* f = v->Get("isInput")) d.isInput = f->AsBool(false);
            if (auto const* f = v->Get("kind"))
            {
                if (auto parsed = ParseAudioEndpointKind(f->AsString()))
                {
                    d.kind = *parsed;
                }
            }
            if (auto const* f = v->Get("gainMode"))
            {
                if (auto parsed = ParseOutputGainControlMode(f->AsString()))
                {
                    d.gainMode = *parsed;
                }
            }
            if (auto const* f = v->Get("linkedDisplayKey"); f && f->IsString())
            {
                d.linkedDisplayKey = f->AsString();
            }
            if (auto const* f = v->Get("physicalDisplayKey"); f && f->IsString() && !f->AsString().empty())
            {
                d.physicalDisplayKey = f->AsString();
            }
            if (auto const* f = v->Get("isOnline")) d.isOnline = f->AsBool(true);
            if (auto const* f = v->Get("isSuspendedByDisconnect")) d.isSuspendedByDisconnect = f->AsBool(false);
            if (d.globalId.empty() && !d.hostId.empty() && !d.platformUid.empty())
            {
                d.globalId = MakeDeviceGlobalId(d.hostId, d.platformUid);
            }
            return d;
        }
    } // namespace JsonDetail

    // 0x40 AudioSessionHello
    inline std::string SerializeAudioSessionHello(AudioSessionHelloPacket const& pkt)
    {
        using namespace PeerProtocol::Json;
        Object obj;
        obj["v"] = Value(pkt.v);
        obj["hostId"] = Value(pkt.hostId);
        obj["hostShortId"] = Value(static_cast<uint64_t>(pkt.hostShortId));
        obj["udpMediaPort"] = Value(static_cast<int>(pkt.udpMediaPort));
        obj["sessionKeyHex"] = Value(pkt.sessionKeyHex);
        Array caps;
        caps.reserve(pkt.capabilities.size());
        for (auto const& c : pkt.capabilities) caps.push_back(Value(c));
        obj["capabilities"] = Value(std::move(caps));
        obj["osVersion"] = Value(pkt.osVersion);
        if (pkt.requestReply)
        {
            obj["requestReply"] = Value(true);
        }
        return Stringify(Value(std::move(obj)));
    }

    inline std::optional<AudioSessionHelloPacket> ParseAudioSessionHello(std::string_view json)
    {
        auto root = PeerProtocol::Json::Parse(json);
        if (!root || !root->IsObject()) return std::nullopt;
        AudioSessionHelloPacket pkt{};
        if (auto const* f = root->Get("v")) pkt.v = static_cast<int>(f->AsInt64(1));
        if (auto const* f = root->Get("hostId")) pkt.hostId = f->AsString();
        if (pkt.hostId.empty()) return std::nullopt;
        if (auto const* f = root->Get("hostShortId")) pkt.hostShortId = static_cast<uint32_t>(f->AsInt64(0));
        if (auto const* f = root->Get("udpMediaPort")) pkt.udpMediaPort = static_cast<uint16_t>(std::clamp<int64_t>(f->AsInt64(PeerProtocol::kUdpAudioMediaPort), 1, 65535));
        if (auto const* f = root->Get("sessionKeyHex")) pkt.sessionKeyHex = f->AsString();
        if (auto const* f = root->Get("capabilities"); f && f->IsArray())
        {
            for (auto const& item : *f->AsArray())
            {
                if (item.IsString()) pkt.capabilities.push_back(item.AsString());
            }
        }
        if (auto const* f = root->Get("osVersion")) pkt.osVersion = f->AsString();
        if (auto const* f = root->Get("requestReply")) pkt.requestReply = f->AsBool(false);
        return pkt;
    }

    // 0x41 AudioCatalogSync
    inline std::string SerializeAudioCatalogSync(AudioCatalogSyncPacket const& pkt)
    {
        using namespace PeerProtocol::Json;
        Object obj;
        obj["hostId"] = Value(pkt.hostId);
        obj["catalogRev"] = Value(pkt.catalogRev);
        obj["hasVirtualMicSink"] = Value(pkt.hasVirtualMicSink);
        obj["virtualMicName"] = Value(pkt.virtualMicName);
        Array mics;
        mics.reserve(pkt.mics.size());
        for (auto const& m : pkt.mics) mics.push_back(JsonDetail::EncodeEndpoint(m));
        obj["mics"] = Value(std::move(mics));
        Array outputs;
        outputs.reserve(pkt.outputs.size());
        for (auto const& o : pkt.outputs) outputs.push_back(JsonDetail::EncodeEndpoint(o));
        obj["outputs"] = Value(std::move(outputs));
        return Stringify(Value(std::move(obj)));
    }

    inline std::optional<AudioCatalogSyncPacket> ParseAudioCatalogSync(std::string_view json)
    {
        auto root = PeerProtocol::Json::Parse(json);
        if (!root || !root->IsObject()) return std::nullopt;
        AudioCatalogSyncPacket pkt{};
        if (auto const* f = root->Get("hostId")) pkt.hostId = f->AsString();
        if (pkt.hostId.empty()) return std::nullopt;
        if (auto const* f = root->Get("catalogRev")) pkt.catalogRev = static_cast<uint64_t>(std::max<int64_t>(0, f->AsInt64(0)));
        if (auto const* f = root->Get("hasVirtualMicSink")) pkt.hasVirtualMicSink = f->AsBool(false);
        if (auto const* f = root->Get("virtualMicName")) pkt.virtualMicName = f->AsString();
        if (auto const* f = root->Get("mics"); f && f->IsArray())
        {
            for (auto const& item : *f->AsArray())
            {
                if (auto d = JsonDetail::DecodeEndpoint(&item)) pkt.mics.push_back(std::move(*d));
            }
        }
        if (auto const* f = root->Get("outputs"); f && f->IsArray())
        {
            for (auto const& item : *f->AsArray())
            {
                if (auto d = JsonDetail::DecodeEndpoint(&item)) pkt.outputs.push_back(std::move(*d));
            }
        }
        return pkt;
    }

    // 0x42 AudioMixerStateSync
    inline std::string SerializeAudioMixerStateSync(AudioMixerStateSyncPacket const& pkt)
    {
        using namespace PeerProtocol::Json;
        Object obj;
        obj["stateEpoch"] = Value(pkt.stateEpoch);
        obj["writerHostId"] = Value(pkt.writerHostId);
        if (pkt.activeMicId.has_value())
        {
            obj["activeMicId"] = Value(*pkt.activeMicId);
        }
        else
        {
            obj["activeMicId"] = Value(nullptr);
        }
        obj["activeMicSelectionStamp"] = JsonDetail::EncodeStamp(pkt.activeMicSelectionStamp);
        obj["micMuted"] = Value(pkt.micMuted);
        obj["micVolume"] = Value(pkt.micVolume);

        Object micStatesObj;
        for (auto const& [k, v] : pkt.micStates) micStatesObj[k] = JsonDetail::EncodeVolumeMuteState(v);
        obj["micStates"] = Value(std::move(micStatesObj));

        Array recvIds;
        recvIds.reserve(pkt.micReceiverHostIds.size());
        for (auto const& id : pkt.micReceiverHostIds) recvIds.push_back(Value(id));
        obj["micReceiverHostIds"] = Value(std::move(recvIds));

        Object recvObj;
        for (auto const& [k, v] : pkt.micReceivers) recvObj[k] = Value(v);
        obj["micReceivers"] = Value(std::move(recvObj));

        Object recvStampsObj;
        for (auto const& [k, v] : pkt.micReceiverStamps) recvStampsObj[k] = JsonDetail::EncodeStamp(v);
        obj["micReceiverStamps"] = Value(std::move(recvStampsObj));

        Object hostStatesObj;
        for (auto const& [k, v] : pkt.hostStates) hostStatesObj[k] = JsonDetail::EncodeVolumeMuteState(v);
        obj["hostStates"] = Value(std::move(hostStatesObj));

        Object outStatesObj;
        for (auto const& [k, v] : pkt.outputStates) outStatesObj[k] = JsonDetail::EncodeVolumeMuteState(v);
        obj["outputStates"] = Value(std::move(outStatesObj));

        Object outRoutesObj;
        for (auto const& [k, hosts] : pkt.outputRoutes)
        {
            auto const normalized = NormalizeRoutedHostIds(hosts);
            Array arr;
            arr.reserve(normalized.size());
            for (auto const& h : normalized) arr.push_back(Value(h));
            outRoutesObj[k] = Value(std::move(arr));
        }
        obj["outputRoutes"] = Value(std::move(outRoutesObj));

        Object outRouteStampsObj;
        for (auto const& [k, stamp] : pkt.outputRouteStamps)
        {
            outRouteStampsObj[k] = JsonDetail::EncodeStamp(stamp);
        }
        obj["outputRouteStamps"] = Value(std::move(outRouteStampsObj));

        return Stringify(Value(std::move(obj)));
    }

    inline std::optional<AudioMixerStateSyncPacket> ParseAudioMixerStateSync(std::string_view json)
    {
        auto root = PeerProtocol::Json::Parse(json);
        if (!root || !root->IsObject()) return std::nullopt;
        AudioMixerStateSyncPacket pkt{};
        if (auto const* f = root->Get("stateEpoch")) pkt.stateEpoch = static_cast<uint64_t>(std::max<int64_t>(0, f->AsInt64(0)));
        if (auto const* f = root->Get("writerHostId")) pkt.writerHostId = f->AsString();
        if (auto const* f = root->Get("activeMicId"); f && f->IsString()) pkt.activeMicId = f->AsString();
        pkt.activeMicSelectionStamp = JsonDetail::DecodeStamp(root->Get("activeMicSelectionStamp"));
        if (auto const* f = root->Get("micMuted")) pkt.micMuted = f->AsBool(false);
        if (auto const* f = root->Get("micVolume")) pkt.micVolume = std::clamp(static_cast<int>(f->AsInt64(kDefaultMicRestoreVolume)), 0, 100);
        if (auto const* f = root->Get("micStates"); f && f->IsObject())
        {
            for (auto const& [k, v] : *f->AsObject()) pkt.micStates[k] = JsonDetail::DecodeVolumeMuteState(&v);
        }
        if (auto const* f = root->Get("micReceiverHostIds"); f && f->IsArray())
        {
            for (auto const& item : *f->AsArray())
            {
                if (item.IsString()) pkt.micReceiverHostIds.push_back(item.AsString());
            }
        }
        if (auto const* f = root->Get("micReceivers"); f && f->IsObject())
        {
            for (auto const& [k, v] : *f->AsObject()) pkt.micReceivers[k] = v.AsBool(false);
        }
        if (auto const* f = root->Get("micReceiverStamps"); f && f->IsObject())
        {
            for (auto const& [k, v] : *f->AsObject()) pkt.micReceiverStamps[k] = JsonDetail::DecodeStamp(&v);
        }
        if (auto const* f = root->Get("hostStates"); f && f->IsObject())
        {
            for (auto const& [k, v] : *f->AsObject()) pkt.hostStates[k] = JsonDetail::DecodeVolumeMuteState(&v);
        }
        if (auto const* f = root->Get("outputStates"); f && f->IsObject())
        {
            for (auto const& [k, v] : *f->AsObject()) pkt.outputStates[k] = JsonDetail::DecodeVolumeMuteState(&v);
        }
        bool hasExplicitRoutes = false;
        if (auto const* f = root->Get("outputRoutes"); f && f->IsObject())
        {
            hasExplicitRoutes = true;
            for (auto const& [k, v] : *f->AsObject())
            {
                std::vector<std::string> rawHosts;
                if (v.IsArray())
                {
                    for (auto const& item : *v.AsArray())
                    {
                        if (item.IsString()) rawHosts.push_back(item.AsString());
                    }
                }
                pkt.outputRoutes[k] = NormalizeRoutedHostIds(rawHosts);
            }
        }
        if (auto const* f = root->Get("outputRouteStamps"); f && f->IsObject())
        {
            hasExplicitRoutes = true;
            for (auto const& [k, v] : *f->AsObject())
            {
                pkt.outputRouteStamps[k] = JsonDetail::DecodeStamp(&v);
            }
        }
        pkt.hasExplicitOutputRoutes = hasExplicitRoutes;
        return pkt;
    }

    // 0x43 AudioTileMutation
    inline std::string SerializeAudioTileMutation(AudioTileMutationPacket const& pkt)
    {
        using namespace PeerProtocol::Json;
        Object obj;
        obj["entityKind"] = Value(pkt.entityKind);
        obj["entityId"] = Value(pkt.entityId);
        obj["volume"] = Value(pkt.volume);
        obj["preMuteVolume"] = Value(pkt.preMuteVolume);
        obj["muted"] = Value(pkt.muted);
        if (pkt.enabled.has_value())
        {
            obj["enabled"] = Value(*pkt.enabled);
        }
        else
        {
            obj["enabled"] = Value(nullptr);
        }
        if (pkt.routedHostIds.has_value())
        {
            auto const normalized = NormalizeRoutedHostIds(*pkt.routedHostIds);
            Array arr;
            arr.reserve(normalized.size());
            for (auto const& h : normalized) arr.push_back(Value(h));
            obj["routedHostIds"] = Value(std::move(arr));
        }
        obj["lamportSeq"] = Value(pkt.lamportSeq);
        obj["writerHostId"] = Value(pkt.writerHostId);
        return Stringify(Value(std::move(obj)));
    }

    inline std::optional<AudioTileMutationPacket> ParseAudioTileMutation(std::string_view json)
    {
        auto root = PeerProtocol::Json::Parse(json);
        if (!root || !root->IsObject()) return std::nullopt;
        AudioTileMutationPacket pkt{};
        if (auto const* f = root->Get("entityKind")) pkt.entityKind = f->AsString();
        if (auto const* f = root->Get("entityId")) pkt.entityId = f->AsString();
        if (pkt.entityKind.empty() || pkt.entityId.empty()) return std::nullopt;
        if (auto const* f = root->Get("volume")) pkt.volume = std::clamp(static_cast<int>(f->AsInt64(0)), 0, 100);
        if (auto const* f = root->Get("preMuteVolume")) pkt.preMuteVolume = std::clamp(static_cast<int>(f->AsInt64(50)), 0, 100);
        if (auto const* f = root->Get("muted")) pkt.muted = f->AsBool(false);
        if (auto const* f = root->Get("enabled"); f && f->IsBool()) pkt.enabled = f->AsBool(false);
        if (auto const* f = root->Get("routedHostIds"); f && f->IsArray())
        {
            std::vector<std::string> rawHosts;
            for (auto const& item : *f->AsArray())
            {
                if (item.IsString()) rawHosts.push_back(item.AsString());
            }
            pkt.routedHostIds = NormalizeRoutedHostIds(rawHosts);
        }
        if (auto const* f = root->Get("lamportSeq")) pkt.lamportSeq = static_cast<uint64_t>(std::max<int64_t>(0, f->AsInt64(0)));
        if (auto const* f = root->Get("writerHostId")) pkt.writerHostId = f->AsString();
        return pkt;
    }

    // 0x44 AudioGlobalVolumeStep
    inline std::string SerializeAudioGlobalVolumeStep(AudioGlobalVolumeStepPacket const& pkt)
    {
        using namespace PeerProtocol::Json;
        Object obj;
        obj["senderHostId"] = Value(pkt.senderHostId);
        obj["action"] = Value(pkt.action);
        obj["deltaPct"] = Value(pkt.deltaPct);
        obj["eventId"] = Value(pkt.eventId);
        std::string const cleanTarget = TrimAsciiWhitespace(pkt.targetHostId);
        if (!cleanTarget.empty())
        {
            obj["targetHostId"] = Value(cleanTarget);
        }
        return Stringify(Value(std::move(obj)));
    }

    inline std::optional<AudioGlobalVolumeStepPacket> ParseAudioGlobalVolumeStep(std::string_view json)
    {
        auto root = PeerProtocol::Json::Parse(json);
        if (!root || !root->IsObject()) return std::nullopt;
        AudioGlobalVolumeStepPacket pkt{};
        if (auto const* f = root->Get("senderHostId")) pkt.senderHostId = f->AsString();
        if (auto const* f = root->Get("action")) pkt.action = f->AsString();
        if (pkt.senderHostId.empty() || pkt.action.empty()) return std::nullopt;
        if (auto const* f = root->Get("deltaPct")) pkt.deltaPct = static_cast<int>(f->AsInt64(0));
        if (auto const* f = root->Get("eventId")) pkt.eventId = static_cast<uint64_t>(std::max<int64_t>(0, f->AsInt64(0)));
        if (auto const* f = root->Get("targetHostId"); f && f->IsString())
        {
            pkt.targetHostId = TrimAsciiWhitespace(f->AsString());
        }
        return pkt;
    }

    // 0x45 AudioStreamSubscription
    inline std::string SerializeAudioStreamSubscription(AudioStreamSubscriptionPacket const& pkt)
    {
        using namespace PeerProtocol::Json;
        Object obj;
        obj["subscriberHostId"] = Value(pkt.subscriberHostId);
        obj["wantSystemAudio"] = Value(pkt.wantSystemAudio);
        obj["wantActiveMic"] = Value(pkt.wantActiveMic);
        obj["targetUdpPort"] = Value(static_cast<int>(pkt.targetUdpPort));
        if (pkt.maxActiveHwLatencyUs > 0u)
        {
            obj["maxActiveHwLatencyUs"] = Value(static_cast<uint64_t>(pkt.maxActiveHwLatencyUs));
        }
        if (pkt.forAecOnly)
        {
            obj["forAecOnly"] = Value(true);
        }
        return Stringify(Value(std::move(obj)));
    }

    inline std::optional<AudioStreamSubscriptionPacket> ParseAudioStreamSubscription(std::string_view json)
    {
        auto root = PeerProtocol::Json::Parse(json);
        if (!root || !root->IsObject()) return std::nullopt;
        AudioStreamSubscriptionPacket pkt{};
        if (auto const* f = root->Get("subscriberHostId")) pkt.subscriberHostId = f->AsString();
        if (pkt.subscriberHostId.empty()) return std::nullopt;
        if (auto const* f = root->Get("wantSystemAudio")) pkt.wantSystemAudio = f->AsBool(false);
        if (auto const* f = root->Get("wantActiveMic")) pkt.wantActiveMic = f->AsBool(false);
        if (auto const* f = root->Get("targetUdpPort")) pkt.targetUdpPort = static_cast<uint16_t>(std::clamp<int64_t>(f->AsInt64(PeerProtocol::kUdpAudioMediaPort), 1, 65535));
        if (auto const* f = root->Get("forAecOnly")) pkt.forAecOnly = f->AsBool(false);
        if (auto const* f = root->Get("maxActiveHwLatencyUs"); f && f->IsNumber())
        {
            int64_t raw = 0;
            if (f->IsInt())
            {
                raw = f->AsInt64(0);
            }
            else
            {
                double const d = f->AsDouble(0.0);
                if (std::isfinite(d) && d > 0.0)
                {
                    raw = (d >= static_cast<double>(kMaxSyncGroupRemoteBudgetUs))
                        ? static_cast<int64_t>(kMaxSyncGroupRemoteBudgetUs)
                        : static_cast<int64_t>(std::llround(d));
                }
            }
            pkt.maxActiveHwLatencyUs = static_cast<uint32_t>(
                std::clamp<int64_t>(raw, 0, static_cast<int64_t>(kMaxSyncGroupRemoteBudgetUs)));
        }
        return pkt;
    }

    // 0x46 AudioDiagnosticStats
    inline std::string SerializeAudioDiagnosticStats(AudioDiagnosticStatsPacket const& pkt)
    {
        using namespace PeerProtocol::Json;
        Object obj;
        obj["hostId"] = Value(pkt.hostId);
        obj["jitterMs"] = Value(pkt.jitterMs);
        obj["packetLossPermille"] = Value(pkt.packetLossPermille);
        obj["asrcRatioPpm"] = Value(pkt.asrcRatioPpm);
        obj["ringLevelMs"] = Value(pkt.ringLevelMs);
        obj["aecDelayMs"] = Value(pkt.aecDelayMs);
        obj["aecErleDb"] = Value(pkt.aecErleDb);
        if (pkt.activeMicLevelPermille.has_value())
        {
            uint16_t const clampedLvl = std::clamp<uint16_t>(*pkt.activeMicLevelPermille, 0u, 1000u);
            obj["activeMicLevelPermille"] = Value(static_cast<int>(clampedLvl));
        }
        return Stringify(Value(std::move(obj)));
    }

    inline std::optional<AudioDiagnosticStatsPacket> ParseAudioDiagnosticStats(std::string_view json)
    {
        auto root = PeerProtocol::Json::Parse(json);
        if (!root || !root->IsObject()) return std::nullopt;
        AudioDiagnosticStatsPacket pkt{};
        if (auto const* f = root->Get("hostId")) pkt.hostId = f->AsString();
        if (pkt.hostId.empty()) return std::nullopt;
        if (auto const* f = root->Get("jitterMs")) pkt.jitterMs = f->AsDouble(0.0);
        if (auto const* f = root->Get("packetLossPermille")) pkt.packetLossPermille = static_cast<int>(f->AsInt64(0));
        if (auto const* f = root->Get("asrcRatioPpm")) pkt.asrcRatioPpm = f->AsDouble(0.0);
        if (auto const* f = root->Get("ringLevelMs")) pkt.ringLevelMs = f->AsDouble(0.0);
        if (auto const* f = root->Get("aecDelayMs")) pkt.aecDelayMs = static_cast<int>(f->AsInt64(0));
        if (auto const* f = root->Get("aecErleDb")) pkt.aecErleDb = f->AsDouble(0.0);
        if (auto const* f = root->Get("activeMicLevelPermille"); f && f->IsNumber())
        {
            int64_t const raw = f->IsInt() ? f->AsInt64(0) : static_cast<int64_t>(std::llround(f->AsDouble(0.0)));
            pkt.activeMicLevelPermille = static_cast<uint16_t>(std::clamp<int64_t>(raw, 0, 1000));
        }
        return pkt;
    }

    // =========================================================================
    // 5. 分布式状态机与决策函数（StateReducer）
    // =========================================================================

    struct DisconnectGuardResult
    {
        bool wasPersonalHeadphone{ false };
        bool shouldEngageLocalMuteGuard{ false };
        int remainingActiveOutputsOnHost{ 0 };
    };

    class StateReducer
    {
    public:
        // 单选互斥换麦：保留用户预设 volume/muted（不覆写预设静音），未初始化麦默认 70%/非静音
        static bool SelectActiveMic(
            DistributedAudioMixerState& state,
            std::string const& micGlobalId,
            EntityVersionStamp const& stamp)
        {
            state.activeMicGlobalId = micGlobalId;
            state.activeMicSelectionStamp = stamp;

            auto it = state.micStates.find(micGlobalId);
            if (it == state.micStates.end())
            {
                state.micStates.emplace(
                    micGlobalId,
                    VolumeMuteState{ kDefaultMicRestoreVolume, kDefaultMicRestoreVolume, false, stamp });
            }
            else
            {
                auto& ms = it->second;
                if (!ms.muted && ms.volume <= 0)
                {
                    int const restored = (ms.preMuteVolume > 0) ? ms.preMuteVolume : kDefaultMicRestoreVolume;
                    ms.volume = std::clamp(restored, 1, 100);
                    ms.preMuteVolume = ms.volume;
                    ms.stamp = stamp;
                }
                else if (ms.preMuteVolume <= 0 && ms.volume > 0)
                {
                    ms.preMuteVolume = ms.volume;
                }
            }
            return true;
        }

        // 单麦排他路由激活与翻转（M5-1.3 / 1.4 / 1.6）：
        // - 若 activeMicGlobalId != micGlobalId：切为该麦，清空其他主机 micReceivers 仅置 hostId=true，
        //   原样保留 micStates[micGlobalId] 预设（若 !muted && volume == 0，恢复 preMuteVolume > 0 ? preMuteVolume : 70）；
        // - 若 activeMicGlobalId == micGlobalId：翻转 micReceivers[hostId]；若所有主机均为 false，
        //   立即清空 activeMicGlobalId 与 micReceivers。
        static bool ActivateMicRoute(
            DistributedAudioMixerState& state,
            std::string const& micGlobalId,
            std::string const& hostId,
            EntityVersionStamp const& stamp)
        {
            if (micGlobalId.empty() || hostId.empty())
            {
                return false;
            }

            bool const isSameActiveMic = state.activeMicGlobalId.has_value()
                && (*state.activeMicGlobalId == micGlobalId);

            if (!isSameActiveMic)
            {
                state.activeMicGlobalId = micGlobalId;
                state.activeMicSelectionStamp = stamp;

                std::unordered_set<std::string> priorHosts;
                for (auto const& [prevHost, prevEnabled] : state.micReceivers)
                {
                    (void)prevEnabled;
                    priorHosts.insert(prevHost);
                }
                for (auto const& [prevHost, prevStamp] : state.micReceiverStamps)
                {
                    (void)prevStamp;
                    priorHosts.insert(prevHost);
                }
                for (auto const& prevHost : priorHosts)
                {
                    if (prevHost != hostId)
                    {
                        state.micReceiverStamps[prevHost] = stamp;
                    }
                }
                state.micReceivers.clear();
                state.micReceivers[hostId] = true;
                state.micReceiverStamps[hostId] = stamp;

                auto it = state.micStates.find(micGlobalId);
                if (it == state.micStates.end())
                {
                    state.micStates.emplace(
                        micGlobalId,
                        VolumeMuteState{ kDefaultMicRestoreVolume, kDefaultMicRestoreVolume, false, stamp });
                }
                else
                {
                    auto& ms = it->second;
                    if (!ms.muted && ms.volume <= 0)
                    {
                        int const restored = (ms.preMuteVolume > 0) ? ms.preMuteVolume : kDefaultMicRestoreVolume;
                        ms.volume = std::clamp(restored, 1, 100);
                        ms.preMuteVolume = ms.volume;
                        ms.stamp = stamp;
                    }
                    else if (ms.preMuteVolume <= 0 && ms.volume > 0)
                    {
                        ms.preMuteVolume = ms.volume;
                    }
                }
                return true;
            }

            bool const nextEnabled = !ResolveMicReceiveEnabled(state.micReceivers, hostId);
            state.micReceivers[hostId] = nextEnabled;
            state.micReceiverStamps[hostId] = stamp;

            bool anyEnabled = false;
            for (auto const& [hid, en] : state.micReceivers)
            {
                (void)hid;
                if (en)
                {
                    anyEnabled = true;
                    break;
                }
            }
            if (!anyEnabled)
            {
                std::unordered_set<std::string> priorHosts;
                for (auto const& [hid, en] : state.micReceivers)
                {
                    (void)en;
                    priorHosts.insert(hid);
                }
                for (auto const& [hid, prevStamp] : state.micReceiverStamps)
                {
                    (void)prevStamp;
                    priorHosts.insert(hid);
                }
                for (auto const& hid : priorHosts)
                {
                    state.micReceiverStamps[hid] = stamp;
                }
                state.micReceivers.clear();
                state.activeMicGlobalId.reset();
                state.activeMicSelectionStamp = stamp;
            }
            return nextEnabled;
        }

        // 独立按 micGlobalId 更新麦克风预设音量（严禁修改 activeMicGlobalId 或 micReceivers）
        static VolumeMuteState& SetMicPresetVolume(
            DistributedAudioMixerState& state,
            std::string const& micGlobalId,
            int volume,
            EntityVersionStamp const& stamp)
        {
            auto it = state.micStates.find(micGlobalId);
            if (it == state.micStates.end())
            {
                VolumeMuteState init{ kDefaultMicRestoreVolume, kDefaultMicRestoreVolume, false, stamp };
                it = state.micStates.emplace(micGlobalId, init).first;
            }
            SetVolume(it->second, volume, stamp);
            return it->second;
        }

        // 独立按 micGlobalId 翻转麦克风预设静音（严禁修改 activeMicGlobalId 或 micReceivers）
        static VolumeMuteState& ToggleMicPresetMute(
            DistributedAudioMixerState& state,
            std::string const& micGlobalId,
            EntityVersionStamp const& stamp)
        {
            auto it = state.micStates.find(micGlobalId);
            if (it == state.micStates.end())
            {
                VolumeMuteState init{ kDefaultMicRestoreVolume, kDefaultMicRestoreVolume, false, stamp };
                it = state.micStates.emplace(micGlobalId, init).first;
            }
            ToggleMute(it->second, kDefaultMicRestoreVolume, stamp);
            return it->second;
        }

        static void ToggleMute(
            VolumeMuteState& entry,
            int defaultRestoreVolume,
            EntityVersionStamp const& stamp)
        {
            if (!entry.muted)
            {
                if (entry.volume > 0)
                {
                    entry.preMuteVolume = entry.volume;
                }
                entry.muted = true;
            }
            else
            {
                entry.muted = false;
                if (entry.volume <= 0)
                {
                    entry.volume = (entry.preMuteVolume > 0) ? entry.preMuteVolume : defaultRestoreVolume;
                }
            }
            entry.stamp = stamp;
        }

        static void SetVolume(
            VolumeMuteState& entry,
            int volume,
            EntityVersionStamp const& stamp)
        {
            int const clamped = std::clamp(volume, 0, 100);
            entry.volume = clamped;
            if (clamped > 0)
            {
                entry.preMuteVolume = clamped;
                entry.muted = false;
            }
            else
            {
                entry.muted = true;
            }
            entry.stamp = stamp;
        }

        static void ToggleMicMute(
            DistributedAudioMixerState& state,
            std::string const& micGlobalId,
            EntityVersionStamp const& stamp)
        {
            auto it = state.micStates.find(micGlobalId);
            if (it == state.micStates.end())
            {
                VolumeMuteState init{ kDefaultMicRestoreVolume, kDefaultMicRestoreVolume, false, stamp };
                it = state.micStates.emplace(micGlobalId, init).first;
            }
            ToggleMute(it->second, kDefaultMicRestoreVolume, stamp);
        }

        static VolumeMuteState& SetHostVolume(
            DistributedAudioMixerState& state,
            std::string const& hostId,
            int volume,
            EntityVersionStamp const& stamp)
        {
            int const clamped = std::clamp(volume, 1, 100);
            auto& entry = state.hostSources[hostId];
            entry.volume = clamped;
            entry.preMuteVolume = clamped;
            entry.muted = false;
            entry.stamp = stamp;
            return entry;
        }

        static VolumeMuteState& ToggleHostMute(
            DistributedAudioMixerState& state,
            std::string const& hostId,
            EntityVersionStamp const& stamp)
        {
            auto it = state.hostSources.find(hostId);
            if (it == state.hostSources.end())
            {
                VolumeMuteState init{ kDefaultHostRestoreVolume, kDefaultHostRestoreVolume, false, stamp };
                it = state.hostSources.emplace(hostId, init).first;
            }
            NormalizeHostSourceState(it->second);
            it->second.stamp = stamp;
            return it->second;
        }

        static std::optional<VolumeMuteState> UnmuteOutputOnRouteConnectIfNeeded(
            DistributedAudioMixerState& state,
            std::string const& outputGlobalId,
            EntityVersionStamp const& stamp,
            bool isSuspendedByDisconnect = false)
        {
            if (isSuspendedByDisconnect)
            {
                return std::nullopt;
            }
            auto it = state.outputDevices.find(outputGlobalId);
            if (it == state.outputDevices.end() || !it->second.muted)
            {
                return std::nullopt;
            }
            int restored = it->second.volume > 0
                ? it->second.volume
                : (it->second.preMuteVolume > 0 ? it->second.preMuteVolume : kDefaultOutputRestoreVolume);
            restored = std::clamp(restored, 1, 100);
            it->second.volume = restored;
            it->second.preMuteVolume = restored;
            it->second.muted = false;
            it->second.stamp = stamp;
            return it->second;
        }

        static std::optional<VolumeMuteState> UnmuteOutputOnRouteConnectIfNeeded(
            DistributedAudioMixerState& state,
            std::vector<AudioEndpointDescriptor> const& catalog,
            std::string const& outputGlobalId,
            EntityVersionStamp const& stamp)
        {
            bool suspended = false;
            for (auto const& ep : catalog)
            {
                if (!ep.isInput && ep.globalId == outputGlobalId && ep.isSuspendedByDisconnect)
                {
                    suspended = true;
                    break;
                }
            }
            return UnmuteOutputOnRouteConnectIfNeeded(state, outputGlobalId, stamp, suspended);
        }

        static void ToggleOutputMute(
            DistributedAudioMixerState& state,
            std::string const& outputGlobalId,
            EntityVersionStamp const& stamp)
        {
            auto it = state.outputDevices.find(outputGlobalId);
            if (it == state.outputDevices.end())
            {
                VolumeMuteState init{ kDefaultOutputRestoreVolume, kDefaultOutputRestoreVolume, false, stamp };
                it = state.outputDevices.emplace(outputGlobalId, init).first;
            }
            ToggleMute(it->second, kDefaultOutputRestoreVolume, stamp);
        }

        static std::vector<std::string> NormalizeRoutedHostIds(std::vector<std::string> const& rawHostIds)
        {
            return ::AudioMixer::NormalizeRoutedHostIds(rawHostIds);
        }

        static std::vector<std::string> ToggleOutputHostRoute(
            DistributedAudioMixerState& state,
            std::string const& outputGlobalId,
            std::string const& hostId,
            EntityVersionStamp const& stamp)
        {
            auto const cleanHostVec = NormalizeRoutedHostIds({ hostId });
            if (outputGlobalId.empty() || cleanHostVec.empty())
            {
                auto it = state.outputRoutes.find(outputGlobalId);
                return (it != state.outputRoutes.end()) ? NormalizeRoutedHostIds(it->second) : std::vector<std::string>{};
            }
            std::string const& cleanHost = cleanHostVec[0];
            auto current = NormalizeRoutedHostIds(state.outputRoutes[outputGlobalId]);
            auto pos = std::find(current.begin(), current.end(), cleanHost);
            if (pos != current.end())
            {
                current.erase(pos);
            }
            else
            {
                current.push_back(cleanHost);
                current = NormalizeRoutedHostIds(current);
            }
            state.outputRoutes[outputGlobalId] = current;
            state.outputRouteStamps[outputGlobalId] = stamp;
            return current;
        }

        static std::vector<std::string> SetOutputHostRoute(
            DistributedAudioMixerState& state,
            std::string const& outputGlobalId,
            std::string const& hostId,
            bool connected,
            EntityVersionStamp const& stamp)
        {
            auto const cleanHostVec = NormalizeRoutedHostIds({ hostId });
            if (outputGlobalId.empty() || cleanHostVec.empty())
            {
                auto it = state.outputRoutes.find(outputGlobalId);
                return (it != state.outputRoutes.end()) ? NormalizeRoutedHostIds(it->second) : std::vector<std::string>{};
            }
            std::string const& cleanHost = cleanHostVec[0];
            auto current = NormalizeRoutedHostIds(state.outputRoutes[outputGlobalId]);
            auto pos = std::find(current.begin(), current.end(), cleanHost);
            if (connected)
            {
                if (pos == current.end())
                {
                    current.push_back(cleanHost);
                    current = NormalizeRoutedHostIds(current);
                }
            }
            else if (pos != current.end())
            {
                current.erase(pos);
            }
            state.outputRoutes[outputGlobalId] = current;
            state.outputRouteStamps[outputGlobalId] = stamp;
            return current;
        }

        static void DisconnectAllOutputRoutes(
            DistributedAudioMixerState& state,
            std::string const& outputGlobalId,
            EntityVersionStamp const& stamp)
        {
            if (outputGlobalId.empty())
            {
                return;
            }
            state.outputRoutes[outputGlobalId].clear();
            state.outputRouteStamps[outputGlobalId] = stamp;
        }

        static std::vector<std::string> ResolveEffectiveRoutedHosts(
            DistributedAudioMixerState const& state,
            std::string const& outputGlobalId,
            std::vector<std::string> const& onlineHostIds)
        {
            auto const it = state.outputRoutes.find(outputGlobalId);
            if (it == state.outputRoutes.end() || it->second.empty() || onlineHostIds.empty())
            {
                return {};
            }
            auto const normalizedRoutes = NormalizeRoutedHostIds(it->second);
            auto const normalizedOnline = NormalizeRoutedHostIds(onlineHostIds);
            std::vector<std::string> out;
            out.reserve((std::min)(normalizedRoutes.size(), normalizedOnline.size()));
            for (auto const& hid : normalizedRoutes)
            {
                if (std::binary_search(normalizedOnline.begin(), normalizedOnline.end(), hid))
                {
                    out.push_back(hid);
                }
            }
            return out;
        }

        // Per-Entity LWW 并发合并（严格按 (lamportSeq, writerHostId) 字典序破平局，幂等且可交换）
        static void MergeRemoteState(
            DistributedAudioMixerState& local,
            DistributedAudioMixerState const& remote)
        {
            if (local.activeMicSelectionStamp < remote.activeMicSelectionStamp)
            {
                local.activeMicGlobalId = remote.activeMicGlobalId;
                local.activeMicSelectionStamp = remote.activeMicSelectionStamp;
            }

            auto mergeMap = [](std::map<std::string, VolumeMuteState>& dst,
                               std::map<std::string, VolumeMuteState> const& src) {
                for (auto const& [id, rVal] : src)
                {
                    auto it = dst.find(id);
                    if (it == dst.end() || it->second.stamp < rVal.stamp)
                    {
                        dst[id] = rVal;
                    }
                }
            };

            mergeMap(local.micStates, remote.micStates);
            mergeMap(local.hostSources, remote.hostSources);
            for (auto& [hid, hSt] : local.hostSources)
            {
                (void)hid;
                NormalizeHostSourceState(hSt);
            }
            mergeMap(local.outputDevices, remote.outputDevices);

            for (auto const& [hostId, rStamp] : remote.micReceiverStamps)
            {
                auto const rValIt = remote.micReceivers.find(hostId);
                bool const rEnabled = (rValIt != remote.micReceivers.end()) ? rValIt->second : false;
                auto const lStIt = local.micReceiverStamps.find(hostId);
                if (lStIt == local.micReceiverStamps.end() || lStIt->second < rStamp)
                {
                    local.micReceivers[hostId] = rEnabled;
                    local.micReceiverStamps[hostId] = rStamp;
                }
            }

            // 对远端 micReceivers 存在但缺失 stamp 的主机，若本地尚未记录该主机则兜底接纳远端值
            for (auto const& [hostId, rEnabled] : remote.micReceivers)
            {
                if (remote.micReceiverStamps.find(hostId) != remote.micReceiverStamps.end())
                {
                    continue;
                }
                if (local.micReceivers.find(hostId) == local.micReceivers.end())
                {
                    local.micReceivers[hostId] = rEnabled;
                }
            }

            // Per-Output LWW 路由合并
            for (auto const& [outId, rStamp] : remote.outputRouteStamps)
            {
                auto const lStIt = local.outputRouteStamps.find(outId);
                if (lStIt == local.outputRouteStamps.end() || lStIt->second < rStamp)
                {
                    auto const rValIt = remote.outputRoutes.find(outId);
                    local.outputRoutes[outId] = (rValIt != remote.outputRoutes.end())
                        ? NormalizeRoutedHostIds(rValIt->second)
                        : std::vector<std::string>{};
                    local.outputRouteStamps[outId] = rStamp;
                }
            }
            for (auto const& [outId, rHosts] : remote.outputRoutes)
            {
                if (remote.outputRouteStamps.find(outId) != remote.outputRouteStamps.end())
                {
                    continue;
                }
                if (local.outputRoutes.find(outId) == local.outputRoutes.end()
                    && local.outputRouteStamps.find(outId) == local.outputRouteStamps.end())
                {
                    local.outputRoutes[outId] = NormalizeRoutedHostIds(rHosts);
                    local.outputRouteStamps[outId] = EntityVersionStamp{};
                }
            }
        }

        // 0x42 全量状态同步合并（支持 Per-Output LWW 及旧版节点无 outputRoutes 兼容合成路由）
        static void MergeFullState(
            DistributedAudioMixerState& local,
            AudioMixerStateSyncPacket const& packet)
        {
            DistributedAudioMixerState remote{};
            remote.activeMicGlobalId = packet.activeMicId;
            remote.activeMicSelectionStamp = packet.activeMicSelectionStamp;
            remote.micStates = packet.micStates;
            remote.micReceivers = packet.micReceivers;
            remote.micReceiverStamps = packet.micReceiverStamps;
            remote.hostSources = packet.hostStates;
            remote.outputDevices = packet.outputStates;

            if (packet.hasExplicitOutputRoutes)
            {
                for (auto const& [outId, hosts] : packet.outputRoutes)
                {
                    remote.outputRoutes[outId] = NormalizeRoutedHostIds(hosts);
                }
                remote.outputRouteStamps = packet.outputRouteStamps;
            }
            else
            {
                // 旧版节点向后兼容：缺失 outputRoutes 与 outputRouteStamps 时合成兼容路由
                std::vector<std::string> rawUnmutedHosts;
                for (auto const& [hid, hSt] : packet.hostStates)
                {
                    if (!hSt.muted)
                    {
                        rawUnmutedHosts.push_back(hid);
                    }
                }
                auto unmutedHostIds = NormalizeRoutedHostIds(rawUnmutedHosts);
                if (unmutedHostIds.empty() && !packet.writerHostId.empty())
                {
                    unmutedHostIds = NormalizeRoutedHostIds({ packet.writerHostId });
                }

                for (auto const& [outId, outSt] : packet.outputStates)
                {
                    remote.outputRoutes[outId] = outSt.muted ? std::vector<std::string>{} : unmutedHostIds;
                    remote.outputRouteStamps[outId] = outSt.stamp;
                }
            }

            // 兼容路由推导完成后，再对远端主机音源执行无静音归一化，防止旧包让主机卡在 muted = true
            for (auto& [hid, hSt] : remote.hostSources)
            {
                (void)hid;
                NormalizeHostSourceState(hSt);
            }

            MergeRemoteState(local, remote);
        }

        static bool ApplyTileMutation(
            DistributedAudioMixerState& local,
            AudioTileMutationPacket const& mut)
        {
            EntityVersionStamp const rStamp{ mut.lamportSeq, mut.writerHostId };
            if (mut.entityKind == "activeMic")
            {
                if (local.activeMicSelectionStamp < rStamp)
                {
                    if (mut.entityId == "__none__"
                        || mut.entityId.empty()
                        || (mut.enabled.has_value() && !*mut.enabled))
                    {
                        local.activeMicGlobalId.reset();
                    }
                    else
                    {
                        local.activeMicGlobalId = mut.entityId;
                    }
                    local.activeMicSelectionStamp = rStamp;
                    return true;
                }
                return false;
            }
            if (mut.entityKind == "micReceiver")
            {
                auto it = local.micReceiverStamps.find(mut.entityId);
                if (it == local.micReceiverStamps.end() || it->second < rStamp)
                {
                    local.micReceivers[mut.entityId] = mut.enabled.value_or(!mut.muted);
                    local.micReceiverStamps[mut.entityId] = rStamp;
                    return true;
                }
                return false;
            }
            if (mut.entityKind == "outputRoute")
            {
                auto it = local.outputRouteStamps.find(mut.entityId);
                if (it == local.outputRouteStamps.end() || it->second < rStamp)
                {
                    local.outputRoutes[mut.entityId] = mut.routedHostIds.has_value()
                        ? NormalizeRoutedHostIds(*mut.routedHostIds)
                        : std::vector<std::string>{};
                    local.outputRouteStamps[mut.entityId] = rStamp;
                    return true;
                }
                return false;
            }

            std::map<std::string, VolumeMuteState>* targetMap = nullptr;
            bool const isHost = (mut.entityKind == "host");
            if (mut.entityKind == "mic") targetMap = &local.micStates;
            else if (isHost) targetMap = &local.hostSources;
            else if (mut.entityKind == "output") targetMap = &local.outputDevices;
            if (!targetMap) return false;

            auto it = targetMap->find(mut.entityId);
            if (it == targetMap->end() || it->second.stamp < rStamp)
            {
                VolumeMuteState st{};
                st.volume = std::clamp(mut.volume, 0, 100);
                st.preMuteVolume = std::clamp(mut.preMuteVolume, 0, 100);
                st.muted = mut.muted;
                st.stamp = rStamp;
                if (isHost)
                {
                    NormalizeHostSourceState(st);
                }
                (*targetMap)[mut.entityId] = std::move(st);
                return true;
            }
            if (isHost && (it->second.muted || it->second.volume <= 0))
            {
                NormalizeHostSourceState(it->second);
            }
            return false;
        }

        static bool ApplyMutation(
            DistributedAudioMixerState& local,
            AudioTileMutationPacket const& mut)
        {
            return ApplyTileMutation(local, mut);
        }

        // 防社死耳机断连硬保护：强制 muted + suspended（保留 preMuteVolume 与 outputRoutes 不清空），严禁自动点亮内置扬声器
        static DisconnectGuardResult HandleOutputDisconnected(
            DistributedAudioMixerState& state,
            std::vector<AudioEndpointDescriptor>& catalog,
            std::string const& disconnectedOutputGlobalId,
            EntityVersionStamp const& stamp,
            std::vector<std::string> const& onlineHostIds = {})
        {
            DisconnectGuardResult res{};
            std::string ownerHostId;

            for (auto& desc : catalog)
            {
                if (desc.globalId == disconnectedOutputGlobalId && !desc.isInput)
                {
                    ownerHostId = desc.hostId;
                    desc.isOnline = false;
                    if (IsPersonalHeadphoneOutput(desc.kind))
                    {
                        res.wasPersonalHeadphone = true;
                        desc.isSuspendedByDisconnect = true;
                    }
                    break;
                }
            }

            if (res.wasPersonalHeadphone)
            {
                auto& outState = state.outputDevices[disconnectedOutputGlobalId];
                if (outState.volume > 0)
                {
                    outState.preMuteVolume = outState.volume;
                }
                outState.muted = true;
                outState.stamp = stamp;

                int activeOnHost = 0;
                for (auto const& desc : catalog)
                {
                    if (desc.isInput || desc.hostId != ownerHostId || !desc.isOnline || desc.isSuspendedByDisconnect)
                    {
                        continue;
                    }
                    auto it = state.outputDevices.find(desc.globalId);
                    if (it == state.outputDevices.end() || it->second.muted)
                    {
                        continue;
                    }
                    if (!onlineHostIds.empty())
                    {
                        if (ResolveEffectiveRoutedHosts(state, desc.globalId, onlineHostIds).empty())
                        {
                            continue;
                        }
                    }
                    else if (!state.outputRoutes.empty())
                    {
                        auto rIt = state.outputRoutes.find(desc.globalId);
                        if (rIt == state.outputRoutes.end() || NormalizeRoutedHostIds(rIt->second).empty())
                        {
                            continue;
                        }
                    }
                    ++activeOnHost;
                }
                res.remainingActiveOutputsOnHost = activeOnHost;
                res.shouldEngageLocalMuteGuard = (activeOnHost == 0);
            }

            return res;
        }

        // 个人耳机重连恢复（RC-2A，与 macOS AudioMixerStateReducer.handlePersonalHeadphoneReconnected 100% 对称）：
        // 仅恢复重连耳机自身的硬件非静音态与有效音量（带严格递增新 Lamport 戳），绝不触碰内置扬声器静音状态。
        static VolumeMuteState HandlePersonalHeadphoneReconnected(
            DistributedAudioMixerState& state,
            std::string const& globalId,
            int hardwareVolumePercent,
            bool hardwareIsMuted,
            bool supportsHardwareVolume,
            EntityVersionStamp const& nowStamp)
        {
            int fallbackVol = kDefaultOutputRestoreVolume;
            if (auto it = state.outputDevices.find(globalId); it != state.outputDevices.end())
            {
                if (it->second.preMuteVolume > 0)
                {
                    fallbackVol = it->second.preMuteVolume;
                }
                else if (it->second.volume > 0)
                {
                    fallbackVol = it->second.volume;
                }
            }
            int const rawVol = (supportsHardwareVolume && hardwareVolumePercent > 0)
                ? hardwareVolumePercent
                : fallbackVol;
            int const resolvedVol = std::clamp(rawVol, 1, 100);
            VolumeMuteState updated{};
            updated.volume = resolvedVol;
            updated.preMuteVolume = resolvedVol;
            updated.muted = hardwareIsMuted;
            updated.stamp = nowStamp;
            state.outputDevices[globalId] = updated;
            return updated;
        }

        // AEC3 智能启停判定（点对点独立路由版：要求外放非耳机扬声器存在至少 1 台已接入在线主机且 !hostMuted && hostVol > 0）
        static bool ShouldActivateAec3(
            DistributedAudioMixerState const& state,
            std::vector<AudioEndpointDescriptor> const& catalog,
            std::vector<std::string> const& onlineHostIds,
            bool autoSpeakerAecEnabled)
        {
            if (!autoSpeakerAecEnabled
                || !state.activeMicGlobalId.has_value()
                || state.activeMicGlobalId->empty()
                || onlineHostIds.empty())
            {
                return false;
            }

            auto const normalizedOnline = NormalizeRoutedHostIds(onlineHostIds);
            if (normalizedOnline.empty())
            {
                return false;
            }
            auto const isOnlineHost = [&](std::string const& hostId) -> bool {
                return std::find(normalizedOnline.begin(), normalizedOnline.end(), hostId) != normalizedOnline.end();
            };

            // 1. 激活主麦必须在线、归属在线主机且未静音且音量 > 0
            bool activeMicOnline = false;
            for (auto const& desc : catalog)
            {
                if (desc.isInput
                    && desc.isOnline
                    && desc.globalId == *state.activeMicGlobalId
                    && isOnlineHost(desc.hostId))
                {
                    activeMicOnline = true;
                    break;
                }
            }
            if (!activeMicOnline)
            {
                return false;
            }
            if (auto mIt = state.micStates.find(*state.activeMicGlobalId); mIt != state.micStates.end())
            {
                if (mIt->second.muted || mIt->second.volume <= 0)
                {
                    return false;
                }
            }

            // 2. 至少 1 台在线主机接收麦克风
            bool anyHostReceivesMic = false;
            for (auto const& hid : normalizedOnline)
            {
                if (ResolveMicReceiveEnabled(state.micReceivers, hid))
                {
                    anyHostReceivesMic = true;
                    break;
                }
            }
            if (!anyHostReceivesMic)
            {
                return false;
            }

            // 3. 至少 1 台归属在线主机的在线未挂起非耳机外放扬声器具备有效发声路由
            for (auto const& desc : catalog)
            {
                if (desc.isInput
                    || !desc.isOnline
                    || desc.isSuspendedByDisconnect
                    || !isOnlineHost(desc.hostId))
                {
                    continue;
                }
                if (IsPersonalHeadphoneOutput(desc.kind))
                {
                    continue;
                }
                auto outIt = state.outputDevices.find(desc.globalId);
                if (outIt == state.outputDevices.end() || outIt->second.muted || outIt->second.volume <= 0)
                {
                    continue;
                }
                auto const routedHosts = ResolveEffectiveRoutedHosts(state, desc.globalId, normalizedOnline);
                for (auto const& hid : routedHosts)
                {
                    auto hIt = state.hostSources.find(hid);
                    bool const hostMuted = (hIt != state.hostSources.end()) && hIt->second.muted;
                    int const hostVol = (hIt != state.hostSources.end()) ? hIt->second.volume : 100;
                    if (!hostMuted && hostVol > 0)
                    {
                        return true;
                    }
                }
            }
            return false;
        }

        struct RemoteSystemAudioSubscriptionDecision
        {
            bool wantSystemAudio{ false };
            bool forAecOnly{ false };

            bool operator==(RemoteSystemAudioSubscriptionDecision const&) const = default;
        };

        // 0x45 远端系统音频订阅（wantSystemAudio）纯策略判定（与 macOS AudioStreamSubscriptionPolicy 严格对称）：
        // - 对端音源静音或音量为 0 时恒不订阅；
        // - 本机存在活跃输出路由对端时必须订阅；
        // - 否则仅在存在真实跨机音频关联（对端正订阅本机主麦 `anyPeerWantsMic`）
        //   且本机正采集主麦、AEC3 已启用、对端存在在线未静音未挂起外放扬声器正在路由对端音频时，
        //   才为了 AEC3 远端参考订阅对端系统音频；
        //   严禁在无任何跨机输出路由且对端未订阅本机麦的空载状态下，仅因本机装有虚拟麦（VB-Cable）就发 wantSys=1 把对端拉出 DirectHardwareBypass。
        static bool ShouldSubscribeRemoteSystemAudio(
            bool peerSourceUnmuted,
            bool anyActiveLocalOutputRoutesPeer,
            bool aecEnabled,
            bool captureLocalMic,
            bool anyPeerWantsMic,
            bool anyActiveRemoteLoudspeakerRoutesPeer) noexcept
        {
            if (!peerSourceUnmuted)
            {
                return false;
            }
            if (anyActiveLocalOutputRoutesPeer)
            {
                return true;
            }
            return aecEnabled
                && captureLocalMic
                && anyPeerWantsMic
                && anyActiveRemoteLoudspeakerRoutesPeer;
        }

        static RemoteSystemAudioSubscriptionDecision EvaluateRemoteSystemAudioSubscription(
            bool peerSourceUnmuted,
            bool anyActiveLocalOutputRoutesPeer,
            bool aecEnabled,
            bool captureLocalMic,
            bool anyPeerWantsMic,
            bool anyActiveRemoteLoudspeakerRoutesPeer) noexcept
        {
            bool const wantSys = ShouldSubscribeRemoteSystemAudio(
                peerSourceUnmuted,
                anyActiveLocalOutputRoutesPeer,
                aecEnabled,
                captureLocalMic,
                anyPeerWantsMic,
                anyActiveRemoteLoudspeakerRoutesPeer);
            return RemoteSystemAudioSubscriptionDecision{
                wantSys,
                wantSys && !anyActiveLocalOutputRoutesPeer
            };
        }

        // 基于完整混音状态与端点目录的 0x45 远端系统音频订阅决策（区分真实远端播放与纯 AEC3 参考）
        static RemoteSystemAudioSubscriptionDecision EvaluateRemoteSystemAudioSubscription(
            DistributedAudioMixerState const& state,
            std::vector<AudioEndpointDescriptor> const& catalog,
            std::vector<std::string> const& onlineHostIds,
            std::string_view localHostId,
            std::string_view peerHostId,
            bool anyPeerWantsMic,
            bool localHasVirtualMicSink,
            bool autoSpeakerAecEnabled)
        {
            if (localHostId.empty() || peerHostId.empty())
            {
                return {};
            }
            auto const normalizedOnline = NormalizeRoutedHostIds(onlineHostIds);
            std::string const localHostStr(localHostId);
            std::string const peerHostStr(peerHostId);
            auto const isOnlineHost = [&](std::string const& hostId) -> bool {
                return std::find(normalizedOnline.begin(), normalizedOnline.end(), hostId) != normalizedOnline.end();
            };
            if (!isOnlineHost(peerHostStr))
            {
                return {};
            }

            bool peerSourceUnmuted = true;
            if (auto it = state.hostSources.find(peerHostStr); it != state.hostSources.end())
            {
                peerSourceUnmuted = (!it->second.muted && it->second.volume > 0);
            }
            if (!peerSourceUnmuted)
            {
                return {};
            }

            bool anyActiveLocalOutputRoutesPeer = false;
            bool anyActiveRemoteLoudspeakerRoutesPeer = false;
            for (auto const& d : catalog)
            {
                if (d.isInput
                    || !d.isOnline
                    || d.isSuspendedByDisconnect
                    || !isOnlineHost(d.hostId))
                {
                    continue;
                }
                auto it = state.outputDevices.find(d.globalId);
                if (it == state.outputDevices.end() || it->second.muted || it->second.volume <= 0)
                {
                    continue;
                }
                auto const routed = ResolveEffectiveRoutedHosts(state, d.globalId, normalizedOnline);
                if (std::find(routed.begin(), routed.end(), peerHostStr) == routed.end())
                {
                    continue;
                }
                if (d.hostId == localHostStr)
                {
                    anyActiveLocalOutputRoutesPeer = true;
                }
                else if (IsLoudspeakerOutput(d.kind))
                {
                    anyActiveRemoteLoudspeakerRoutesPeer = true;
                }
            }

            bool activeMicOnLocal = false;
            bool activeMicMuted = false;
            if (state.activeMicGlobalId.has_value() && !state.activeMicGlobalId->empty())
            {
                for (auto const& d : catalog)
                {
                    if (d.isInput
                        && d.globalId == *state.activeMicGlobalId
                        && d.hostId == localHostStr
                        && d.isOnline)
                    {
                        activeMicOnLocal = true;
                        break;
                    }
                }
                if (auto it = state.micStates.find(*state.activeMicGlobalId); it != state.micStates.end())
                {
                    activeMicMuted = it->second.muted || it->second.volume <= 0;
                }
            }

            bool const localReceivesMic = ResolveMicReceiveEnabled(state.micReceivers, localHostStr);
            bool const captureLocalMic = activeMicOnLocal
                && !activeMicMuted
                && (anyPeerWantsMic || (localReceivesMic && localHasVirtualMicSink));
            bool const aecEnabled = ShouldActivateAec3(
                state,
                catalog,
                normalizedOnline,
                autoSpeakerAecEnabled);

            return EvaluateRemoteSystemAudioSubscription(
                peerSourceUnmuted,
                anyActiveLocalOutputRoutesPeer,
                aecEnabled,
                captureLocalMic,
                anyPeerWantsMic,
                anyActiveRemoteLoudspeakerRoutesPeer);
        }

        // 基于完整混音状态与端点目录的 0x45 wantSystemAudio 订阅决策（供 AppState 与单测共用）
        static bool ShouldSubscribeRemoteSystemAudio(
            DistributedAudioMixerState const& state,
            std::vector<AudioEndpointDescriptor> const& catalog,
            std::vector<std::string> const& onlineHostIds,
            std::string_view localHostId,
            std::string_view peerHostId,
            bool anyPeerWantsMic,
            bool localHasVirtualMicSink,
            bool autoSpeakerAecEnabled)
        {
            return EvaluateRemoteSystemAudioSubscription(
                state,
                catalog,
                onlineHostIds,
                localHostId,
                peerHostId,
                anyPeerWantsMic,
                localHasVirtualMicSink,
                autoSpeakerAecEnabled).wantSystemAudio;
        }

        // 仅当对端 0x41 目录/路由尚未到达（冷握手瞬态）且对端明确上报了非零活跃播放硬件延迟、且非 forAecOnly 时，
        // 才将其作为尚未入目录的远端播放端兜底 +1；纯 AEC3 参考订阅恒返回 false，绝不误抬 outputsPerSource / SyncGroup / Level-3。
        static bool ShouldCountUncatalogedRemotePlaybackSubscriber(
            AudioStreamSubscriptionPacket const& sub,
            bool peerCatalogOrRoutesKnown) noexcept
        {
            return sub.wantSystemAudio
                && !sub.forAecOnly
                && (sub.maxActiveHwLatencyUs > 0u)
                && !peerCatalogOrRoutesKnown;
        }

        // 单机离线 / 本机单路满幅直通快径判定（§3.3.3）
        static bool ShouldUseDirectHardwareBypass(
            bool hasInboundRemoteStream,
            bool hasRemoteSubscriberToLocal,
            std::vector<std::string> const& activeLocalOutputGlobalIds,
            std::string_view systemDefaultOutputGlobalId,
            int localHostVolume,
            bool localHostMuted,
            OutputGainControlMode defaultOutputGainMode = OutputGainControlMode::OsEndpointHardware,
            int defaultOutputVolume = 100) noexcept
        {
            if (hasInboundRemoteStream || hasRemoteSubscriberToLocal)
            {
                return false;
            }
            if (localHostMuted || localHostVolume != 100)
            {
                return false;
            }
            if (defaultOutputGainMode == OutputGainControlMode::PureSoftwareDigital
                && defaultOutputVolume < 100)
            {
                return false;
            }
            if (activeLocalOutputGlobalIds.empty())
            {
                return true;
            }
            return activeLocalOutputGlobalIds.size() == 1
                && activeLocalOutputGlobalIds[0] == systemDefaultOutputGlobalId;
        }

        // 定向输出列表解析（集成 PhysicalTopology 非活跃显示器扬声器过滤 + 名称投影 + 跨端对称稳定排序）
        static std::vector<AudioEndpointDescriptor> ResolveTargetedRoutedOutputs(
            std::vector<AudioEndpointDescriptor> const& catalog,
            DistributedAudioMixerState const& state,
            std::vector<std::string> const& onlineHostIds,
            std::string_view targetHostId,
            std::string_view referenceHostId = {},
            PhysicalTopologyAudioProjection const* topoProj = nullptr)
        {
            auto const normalizedOnline = NormalizeRoutedHostIds(onlineHostIds);
            std::string const cleanTarget = TrimAsciiWhitespace(targetHostId);
            std::string const cleanRef = !TrimAsciiWhitespace(referenceHostId).empty()
                ? TrimAsciiWhitespace(referenceHostId)
                : cleanTarget;

            std::vector<AudioEndpointDescriptor> routed;
            routed.reserve(catalog.size());
            for (auto const& desc : catalog)
            {
                if (desc.isInput || !desc.isOnline || desc.isSuspendedByDisconnect)
                {
                    continue;
                }
                if (topoProj != nullptr && topoProj->IsEndpointInactive(desc.globalId))
                {
                    continue;
                }
                if (!std::binary_search(normalizedOnline.begin(), normalizedOnline.end(), desc.hostId))
                {
                    continue;
                }
                auto const effectiveHosts = ResolveEffectiveRoutedHosts(state, desc.globalId, normalizedOnline);
                if (cleanTarget.empty())
                {
                    if (effectiveHosts.empty())
                    {
                        continue;
                    }
                }
                else
                {
                    if (!std::binary_search(effectiveHosts.begin(), effectiveHosts.end(), cleanTarget))
                    {
                        continue;
                    }
                }

                AudioEndpointDescriptor projected = desc;
                if (topoProj != nullptr)
                {
                    projected.displayName = topoProj->ProjectedNameFor(desc);
                }
                routed.push_back(std::move(projected));
            }

            SortEndpointsByPhysicalHostStable(routed, cleanRef);
            return routed;
        }

        // 全设备 / 定向目标主机统一音量键步进与静音群组恢复：
        // - 支持可选 targetHostId 定向过滤（空串兼容 Legacy 全量路由模式）与 PhysicalTopology 非活跃显示器剔除
        // - 按主机隔离 lastActiveOutputSetByHost，支持全静音按「音量+」自动解静音平滑起步
        static int ApplyGlobalVolumeStep(
            DistributedAudioMixerState& state,
            std::vector<AudioEndpointDescriptor> const& catalog,
            std::vector<std::string> const& onlineHostIds,
            std::string_view action,
            int deltaPct,
            EntityVersionStamp const& stamp,
            std::string_view targetHostId = {},
            PhysicalTopologyAudioProjection const* topoProj = nullptr)
        {
            std::string const cleanTarget = TrimAsciiWhitespace(targetHostId);
            auto const routed = ResolveTargetedRoutedOutputs(
                catalog,
                state,
                onlineHostIds,
                cleanTarget,
                cleanTarget,
                topoProj);
            if (routed.empty())
            {
                return 0;
            }

            std::vector<std::string> routedIds;
            routedIds.reserve(routed.size());
            std::vector<std::string> unmutedIds;
            unmutedIds.reserve(routed.size());
            for (auto const& desc : routed)
            {
                routedIds.push_back(desc.globalId);
                auto it = state.outputDevices.find(desc.globalId);
                bool const isMuted = (it != state.outputDevices.end()) && it->second.muted;
                if (!isMuted)
                {
                    unmutedIds.push_back(desc.globalId);
                }
            }

            auto ensureOutputState = [&](std::string const& id) -> VolumeMuteState& {
                auto it = state.outputDevices.find(id);
                if (it == state.outputDevices.end())
                {
                    it = state.outputDevices.emplace(
                        id,
                        VolumeMuteState{ kDefaultOutputRestoreVolume, kDefaultOutputRestoreVolume, false, {} }).first;
                }
                return it->second;
            };

            auto getSavedSet = [&]() -> std::vector<std::string> {
                std::vector<std::string> const* rawSaved = nullptr;
                if (cleanTarget.empty())
                {
                    rawSaved = &state.lastActiveOutputSet;
                }
                else
                {
                    auto it = state.lastActiveOutputSetByHost.find(cleanTarget);
                    if (it != state.lastActiveOutputSetByHost.end())
                    {
                        rawSaved = &it->second;
                    }
                }
                if (rawSaved == nullptr || rawSaved->empty())
                {
                    return {};
                }
                std::unordered_set<std::string> routedSet(routedIds.begin(), routedIds.end());
                std::vector<std::string> intersection;
                intersection.reserve(rawSaved->size());
                for (auto const& id : *rawSaved)
                {
                    if (routedSet.contains(id)
                        && std::find(intersection.begin(), intersection.end(), id) == intersection.end())
                    {
                        intersection.push_back(id);
                    }
                }
                return intersection;
            };

            auto saveLastActiveSet = [&](std::vector<std::string> const& ids) {
                if (cleanTarget.empty())
                {
                    state.lastActiveOutputSet = ids;
                }
                else
                {
                    state.lastActiveOutputSetByHost[cleanTarget] = ids;
                }
            };

            int const step = (std::max)(1, std::abs(deltaPct));

            if (action == "mute")
            {
                if (!unmutedIds.empty())
                {
                    saveLastActiveSet(unmutedIds);
                    for (auto const& id : unmutedIds)
                    {
                        auto& st = ensureOutputState(id);
                        if (st.volume > 0)
                        {
                            st.preMuteVolume = st.volume;
                        }
                        else if (st.preMuteVolume <= 0)
                        {
                            st.preMuteVolume = kDefaultOutputRestoreVolume;
                        }
                        st.muted = true;
                        st.stamp = stamp;
                    }
                    return static_cast<int>(unmutedIds.size());
                }

                auto const savedSet = getSavedSet();
                auto const& restoreIds = !savedSet.empty() ? savedSet : routedIds;
                for (auto const& id : restoreIds)
                {
                    auto& st = ensureOutputState(id);
                    st.muted = false;
                    if (st.volume <= 0)
                    {
                        st.volume = (st.preMuteVolume > 0) ? st.preMuteVolume : kDefaultOutputRestoreVolume;
                        st.preMuteVolume = st.volume;
                    }
                    st.stamp = stamp;
                }
                return static_cast<int>(restoreIds.size());
            }

            if (action == "up")
            {
                if (!unmutedIds.empty())
                {
                    for (auto const& id : unmutedIds)
                    {
                        auto& st = ensureOutputState(id);
                        int const nextVol = (std::min)(100, (std::max)(0, st.volume) + step);
                        st.volume = nextVol;
                        st.preMuteVolume = nextVol;
                        st.muted = false;
                        st.stamp = stamp;
                    }
                    return static_cast<int>(unmutedIds.size());
                }

                // 全静音状态下按「音量+」自动解静音并平滑步进
                auto const savedSet = getSavedSet();
                auto const& restoreIds = !savedSet.empty() ? savedSet : routedIds;
                for (auto const& id : restoreIds)
                {
                    auto& st = ensureOutputState(id);
                    int const baseVol = (std::max)(0, st.volume);
                    int const nextVol = (std::min)(100, (std::max)(1, baseVol + step));
                    st.volume = nextVol;
                    st.preMuteVolume = nextVol;
                    st.muted = false;
                    st.stamp = stamp;
                }
                return static_cast<int>(restoreIds.size());
            }

            if (action == "down")
            {
                if (unmutedIds.empty())
                {
                    return 0;
                }

                bool anyStillUnmuted = false;
                for (auto const& id : unmutedIds)
                {
                    auto& st = ensureOutputState(id);
                    int const prevVol = std::clamp(st.volume, 0, 100);
                    int const nextVol = (std::max)(0, prevVol - step);
                    if (nextVol == 0)
                    {
                        if (prevVol > 0)
                        {
                            st.preMuteVolume = prevVol;
                        }
                        st.volume = 0;
                        st.muted = true;
                    }
                    else
                    {
                        st.volume = nextVol;
                        st.preMuteVolume = nextVol;
                        st.muted = false;
                        anyStillUnmuted = true;
                    }
                    st.stamp = stamp;
                }
                if (!anyStillUnmuted)
                {
                    saveLastActiveSet(unmutedIds);
                }
                return static_cast<int>(unmutedIds.size());
            }

            return 0;
        }
    };

    // =========================================================================
    // 5.5 极简级联混音 HUD 格式化、滑块目标解析、33ms 节流与跨机落屏门控（与 macOS 位级对称）
    // =========================================================================

    inline std::vector<AudioEndpointDescriptor> ResolveTargetedRoutedOutputs(
        std::vector<AudioEndpointDescriptor> const& catalog,
        DistributedAudioMixerState const& state,
        std::vector<std::string> const& onlineHostIds,
        std::string_view targetHostId,
        std::string_view referenceHostId = {},
        PhysicalTopologyAudioProjection const* topoProj = nullptr)
    {
        return StateReducer::ResolveTargetedRoutedOutputs(
            catalog, state, onlineHostIds, targetHostId, referenceHostId, topoProj);
    }

    inline std::vector<AudioEndpointDescriptor> ResolveTargetedRoutedOutputs(
        std::vector<AudioEndpointDescriptor> const& catalog,
        DistributedAudioMixerState const& state,
        std::vector<std::string> const& onlineHostIds,
        std::string_view targetHostId,
        std::string_view referenceHostId,
        PhysicalTopology::ResolvedPhysicalTopology const& topology)
    {
        auto const topoProj = ResolvePhysicalTopologyAudioVisibility(catalog, topology);
        return StateReducer::ResolveTargetedRoutedOutputs(
            catalog, state, onlineHostIds, targetHostId, referenceHostId, &topoProj);
    }

    namespace HudFormatDetail
    {
        inline constexpr bool IsEmojiOrPictographCodepoint(uint32_t cp) noexcept
        {
            return (cp >= 0x1F000u && cp <= 0x1FAFFu)
                || (cp >= 0x2600u && cp <= 0x27BFu)
                || (cp >= 0x2300u && cp <= 0x23FFu)
                || cp == 0x200Du
                || cp == 0xFE0Eu
                || cp == 0xFE0Fu;
        }

        inline std::string StripEmojiUtf8(std::string_view input)
        {
            std::string out;
            out.reserve(input.size());
            size_t i = 0u;
            while (i < input.size())
            {
                unsigned char const b0 = static_cast<unsigned char>(input[i]);
                uint32_t cp = 0u;
                size_t len = 1u;
                if ((b0 & 0x80u) == 0u)
                {
                    cp = b0;
                    len = 1u;
                }
                else if ((b0 & 0xE0u) == 0xC0u && i + 1u < input.size()
                    && (static_cast<unsigned char>(input[i + 1u]) & 0xC0u) == 0x80u)
                {
                    cp = (static_cast<uint32_t>(b0 & 0x1Fu) << 6)
                        | static_cast<uint32_t>(static_cast<unsigned char>(input[i + 1u]) & 0x3Fu);
                    len = 2u;
                }
                else if ((b0 & 0xF0u) == 0xE0u && i + 2u < input.size()
                    && (static_cast<unsigned char>(input[i + 1u]) & 0xC0u) == 0x80u
                    && (static_cast<unsigned char>(input[i + 2u]) & 0xC0u) == 0x80u)
                {
                    cp = (static_cast<uint32_t>(b0 & 0x0Fu) << 12)
                        | (static_cast<uint32_t>(static_cast<unsigned char>(input[i + 1u]) & 0x3Fu) << 6)
                        | static_cast<uint32_t>(static_cast<unsigned char>(input[i + 2u]) & 0x3Fu);
                    len = 3u;
                }
                else if ((b0 & 0xF8u) == 0xF0u && i + 3u < input.size()
                    && (static_cast<unsigned char>(input[i + 1u]) & 0xC0u) == 0x80u
                    && (static_cast<unsigned char>(input[i + 2u]) & 0xC0u) == 0x80u
                    && (static_cast<unsigned char>(input[i + 3u]) & 0xC0u) == 0x80u)
                {
                    cp = (static_cast<uint32_t>(b0 & 0x07u) << 18)
                        | (static_cast<uint32_t>(static_cast<unsigned char>(input[i + 1u]) & 0x3Fu) << 12)
                        | (static_cast<uint32_t>(static_cast<unsigned char>(input[i + 2u]) & 0x3Fu) << 6)
                        | static_cast<uint32_t>(static_cast<unsigned char>(input[i + 3u]) & 0x3Fu);
                    len = 4u;
                }
                else
                {
                    ++i;
                    continue;
                }
                if (!IsEmojiOrPictographCodepoint(cp))
                {
                    out.append(input.data() + i, len);
                }
                i += len;
            }
            return out;
        }

        inline std::string TruncateUtf8Codepoints(std::string_view input, size_t maxCodepoints)
        {
            size_t i = 0u;
            size_t count = 0u;
            while (i < input.size() && count < maxCodepoints)
            {
                unsigned char const b0 = static_cast<unsigned char>(input[i]);
                size_t len = 1u;
                if ((b0 & 0x80u) == 0u)
                {
                    len = 1u;
                }
                else if ((b0 & 0xE0u) == 0xC0u && i + 1u < input.size()
                    && (static_cast<unsigned char>(input[i + 1u]) & 0xC0u) == 0x80u)
                {
                    len = 2u;
                }
                else if ((b0 & 0xF0u) == 0xE0u && i + 2u < input.size()
                    && (static_cast<unsigned char>(input[i + 1u]) & 0xC0u) == 0x80u
                    && (static_cast<unsigned char>(input[i + 2u]) & 0xC0u) == 0x80u)
                {
                    len = 3u;
                }
                else if ((b0 & 0xF8u) == 0xF0u && i + 3u < input.size()
                    && (static_cast<unsigned char>(input[i + 1u]) & 0xC0u) == 0x80u
                    && (static_cast<unsigned char>(input[i + 2u]) & 0xC0u) == 0x80u
                    && (static_cast<unsigned char>(input[i + 3u]) & 0xC0u) == 0x80u)
                {
                    len = 4u;
                }
                else
                {
                    ++i;
                    continue;
                }
                i += len;
                ++count;
            }
            return std::string(input.data(), i);
        }

        inline std::string ToAsciiLower(std::string_view input)
        {
            std::string out;
            out.reserve(input.size());
            for (unsigned char ch : input)
            {
                if (ch >= 'A' && ch <= 'Z')
                {
                    out.push_back(static_cast<char>(ch - 'A' + 'a'));
                }
                else
                {
                    out.push_back(static_cast<char>(ch));
                }
            }
            return out;
        }
    } // namespace HudFormatDetail

    // 极简 HUD 电脑短名派生纯函数（与 macOS 100% 对称，零 Emoji，UTF-8 码点安全截断）
    inline std::string DeriveHudHostShortName(std::string_view rawName, bool isMac)
    {
        std::string const fallback = isMac ? "Mac" : "Windows";
        std::string cleaned = TrimAsciiWhitespace(HudFormatDetail::StripEmojiUtf8(rawName));

        auto stripSuffixCI = [](std::string& s, std::string_view suffix) {
            if (s.size() >= suffix.size()
                && CompareAsciiCaseInsensitive(
                       std::string_view(s).substr(s.size() - suffix.size()),
                       suffix) == 0)
            {
                s.resize(s.size() - suffix.size());
                s = TrimAsciiWhitespace(s);
            }
        };
        stripSuffixCI(cleaned, ".local");
        stripSuffixCI(cleaned, ".lan");

        if (cleaned.empty())
        {
            return fallback;
        }

        std::string const lower = HudFormatDetail::ToAsciiLower(cleaned);
        if (lower.find("macbook") != std::string::npos) return "MacBook";
        if (lower.find("mac studio") != std::string::npos || lower.find("mac-studio") != std::string::npos) return "Mac Studio";
        if (lower.find("mac mini") != std::string::npos || lower.find("mac-mini") != std::string::npos) return "Mac mini";
        if (lower.find("imac") != std::string::npos) return "iMac";
        if (lower.find("mac pro") != std::string::npos || lower.find("mac-pro") != std::string::npos) return "Mac Pro";

        std::string truncated = HudFormatDetail::TruncateUtf8Codepoints(cleaned, 12u);
        while (!truncated.empty()
            && (truncated.back() == ' ' || truncated.back() == '\t' || truncated.back() == '-'
                || truncated.back() == '\r' || truncated.back() == '\n'))
        {
            truncated.pop_back();
        }
        return truncated.empty() ? fallback : truncated;
    }

    // 与 macOS 对称的静音判定：宿主静音、输出静音或输出音量 <= 0
    inline bool IsOutputSilent(
        DistributedAudioMixerState const& state,
        std::string const& hostId,
        std::string const& outputGlobalId) noexcept
    {
        auto const hostIt = state.hostSources.find(hostId);
        bool const hostMuted = (hostIt != state.hostSources.end()) && hostIt->second.muted;

        auto const outIt = state.outputDevices.find(outputGlobalId);
        bool const outMuted = (outIt != state.outputDevices.end()) && outIt->second.muted;
        int const outVol = std::clamp(
            (outIt != state.outputDevices.end()) ? outIt->second.volume : kDefaultOutputRestoreVolume,
            0,
            100);
        return hostMuted || outMuted || outVol <= 0;
    }

    // 单路级联最终混音百分比（双端整数位级恒等：floor((hostVol * outVol + 50) / 100)）
    inline int EffectiveCascadePercent(
        DistributedAudioMixerState const& state,
        std::string const& hostId,
        std::string const& outputGlobalId) noexcept
    {
        if (IsOutputSilent(state, hostId, outputGlobalId))
        {
            return 0;
        }
        auto const hostIt = state.hostSources.find(hostId);
        int const hostVol = std::clamp(
            (hostIt != state.hostSources.end()) ? hostIt->second.volume : 100,
            1,
            100);

        auto const outIt = state.outputDevices.find(outputGlobalId);
        int const outVol = std::clamp(
            (outIt != state.outputDevices.end()) ? outIt->second.volume : kDefaultOutputRestoreVolume,
            0,
            100);
        return (hostVol * outVol + 50) / 100;
    }

    struct VolumeHudPresentation
    {
        std::string label;
        int value{ 0 };
        bool muted{ true };

        bool operator==(VolumeHudPresentation const&) const = default;
    };

    inline VolumeHudPresentation FormatVolumeHudPresentation(
        std::string_view rawHostName,
        bool hostIsMac,
        std::string const& targetHostId,
        DistributedAudioMixerState const& state,
        std::vector<AudioEndpointDescriptor> const& targetedRoutedOutputs,
        std::string_view focusedOutputId = {})
    {
        std::string const hostShort = DeriveHudHostShortName(rawHostName, hostIsMac);
        static constexpr std::string_view kSep = " \xC2\xB7 ";

        if (targetedRoutedOutputs.empty())
        {
            return VolumeHudPresentation{
                hostShort + std::string(kSep) + "\xE6\x9C\xAA\xE8\xBF\x9E\xE6\x8E\xA5\xE8\xBE\x93\xE5\x87\xBA", // "未连接输出"
                0,
                true
            };
        }

        auto safeOutputName = [](AudioEndpointDescriptor const& d) -> std::string {
            std::string cleaned = TrimAsciiWhitespace(HudFormatDetail::StripEmojiUtf8(d.displayName));
            return cleaned.empty() ? std::string("\xE9\x9F\xB3\xE9\xA2\x91\xE8\xBE\x93\xE5\x87\xBA") : cleaned; // "音频输出"
        };

        if (targetedRoutedOutputs.size() == 1u)
        {
            bool const silent = IsOutputSilent(state, targetHostId, targetedRoutedOutputs[0].globalId);
            int const pct = silent ? 0 : EffectiveCascadePercent(state, targetHostId, targetedRoutedOutputs[0].globalId);
            return VolumeHudPresentation{
                hostShort + std::string(kSep) + safeOutputName(targetedRoutedOutputs[0]),
                pct,
                silent
            };
        }

        std::vector<size_t> liveIndices;
        liveIndices.reserve(targetedRoutedOutputs.size());
        int liveSum = 0;
        for (size_t i = 0u; i < targetedRoutedOutputs.size(); ++i)
        {
            if (!IsOutputSilent(state, targetHostId, targetedRoutedOutputs[i].globalId))
            {
                int const pct = EffectiveCascadePercent(state, targetHostId, targetedRoutedOutputs[i].globalId);
                liveIndices.push_back(i);
                liveSum += pct;
            }
        }

        std::string const cleanFocus = TrimAsciiWhitespace(focusedOutputId);
        size_t primaryIdx = 0u;
        if (!liveIndices.empty())
        {
            primaryIdx = liveIndices[0];
            if (!cleanFocus.empty())
            {
                for (size_t idx : liveIndices)
                {
                    if (targetedRoutedOutputs[idx].globalId == cleanFocus)
                    {
                        primaryIdx = idx;
                        break;
                    }
                }
            }
        }
        else if (!cleanFocus.empty())
        {
            for (size_t i = 0u; i < targetedRoutedOutputs.size(); ++i)
            {
                if (targetedRoutedOutputs[i].globalId == cleanFocus)
                {
                    primaryIdx = i;
                    break;
                }
            }
        }

        std::string const label = hostShort
            + std::string(kSep)
            + safeOutputName(targetedRoutedOutputs[primaryIdx])
            + " +"
            + std::to_string(targetedRoutedOutputs.size() - 1u);

        if (liveIndices.empty())
        {
            return VolumeHudPresentation{ label, 0, true };
        }
        int const liveCount = static_cast<int>(liveIndices.size());
        int const avgPct = (liveSum + liveCount / 2) / liveCount;
        return VolumeHudPresentation{
            label,
            std::clamp(avgPct, 0, 100),
            false
        };
    }

    inline VolumeHudPresentation FormatVolumeHudPresentation(
        std::string_view rawHostName,
        bool hostIsMac,
        std::string const& targetHostId,
        DistributedAudioMixerState const& state,
        std::vector<AudioEndpointDescriptor> const& catalog,
        std::vector<std::string> const& onlineHostIds,
        std::string_view focusedOutputId = {},
        PhysicalTopologyAudioProjection const* topoProj = nullptr)
    {
        auto const routed = ResolveTargetedRoutedOutputs(
            catalog,
            state,
            onlineHostIds,
            targetHostId,
            targetHostId,
            topoProj);
        return FormatVolumeHudPresentation(
            rawHostName,
            hostIsMac,
            targetHostId,
            state,
            routed,
            focusedOutputId);
    }

    // 独立未连线输出设备滑块/静音直显格式："<设备归属主机短名> · <输出设备名>" + 设备自身音量/静音
    inline VolumeHudPresentation FormatDirectUnroutedOutputHudPresentation(
        AudioEndpointDescriptor const& outputDesc,
        bool outputHostIsMac,
        DistributedAudioMixerState const& state,
        PhysicalTopologyAudioProjection const* topoProj = nullptr,
        std::string_view fallbackHostName = {})
    {
        std::string const rawHost = !TrimAsciiWhitespace(outputDesc.hostShortName).empty()
            ? outputDesc.hostShortName
            : std::string(fallbackHostName);
        std::string const hostShort = DeriveHudHostShortName(rawHost, outputHostIsMac);
        std::string outName = topoProj != nullptr ? topoProj->ProjectedNameFor(outputDesc) : outputDesc.displayName;
        outName = TrimAsciiWhitespace(HudFormatDetail::StripEmojiUtf8(outName));
        if (outName.empty())
        {
            outName = "\xE9\x9F\xB3\xE9\xA2\x91\xE8\xBE\x93\xE5\x87\xBA"; // "音频输出"
        }

        auto const outIt = state.outputDevices.find(outputDesc.globalId);
        bool const outMuted = (outIt != state.outputDevices.end()) && outIt->second.muted;
        int const outVol = std::clamp(
            (outIt != state.outputDevices.end()) ? outIt->second.volume : kDefaultOutputRestoreVolume,
            0,
            100);
        bool const silent = outMuted || outVol <= 0;
        return VolumeHudPresentation{
            hostShort + " \xC2\xB7 " + outName,
            silent ? 0 : outVol,
            silent
        };
    }

    enum class SliderHudControlKind : int
    {
        HostControl = 0,
        OutputControl = 1,
        CollapsedMasterControl = 2,
    };

    struct SliderHudTargetResolution
    {
        bool useDirectUnroutedOutput{ false };
        std::string targetHostId;
        std::string focusedOutputId;

        bool operator==(SliderHudTargetResolution const&) const = default;
    };

    // 面板滑块/静音控件的 HUD 目标主机解析规则（与 macOS 100% 对称）
    inline SliderHudTargetResolution ResolveSliderHudTarget(
        SliderHudControlKind controlKind,
        std::string_view controlEntityId,
        std::string_view localHostId,
        DistributedAudioMixerState const& state,
        std::vector<std::string> const& onlineHostIds)
    {
        SliderHudTargetResolution res{};
        std::string const cleanLocal = TrimAsciiWhitespace(localHostId);
        switch (controlKind)
        {
        case SliderHudControlKind::HostControl:
        {
            std::string const hid = TrimAsciiWhitespace(controlEntityId);
            res.targetHostId = !hid.empty() ? hid : cleanLocal;
            return res;
        }
        case SliderHudControlKind::CollapsedMasterControl:
            res.targetHostId = cleanLocal;
            return res;
        case SliderHudControlKind::OutputControl:
        {
            std::string const outId = TrimAsciiWhitespace(controlEntityId);
            res.focusedOutputId = outId;
            auto const routedHosts = StateReducer::ResolveEffectiveRoutedHosts(state, outId, onlineHostIds);
            if (routedHosts.empty())
            {
                res.useDirectUnroutedOutput = true;
                return res;
            }
            if (routedHosts.size() == 1u)
            {
                res.targetHostId = routedHosts[0];
                return res;
            }
            if (!cleanLocal.empty()
                && std::find(routedHosts.begin(), routedHosts.end(), cleanLocal) != routedHosts.end())
            {
                res.targetHostId = cleanLocal;
            }
            else
            {
                res.targetHostId = routedHosts[0];
            }
            return res;
        }
        }
        res.targetHostId = cleanLocal;
        return res;
    }

    // 跨机音量键 HUD 落屏门控（发起端 / 接收端解耦纯判定函数）
    inline constexpr bool ShouldPresentVolumeHudOnSender(
        std::string_view targetHostId,
        std::string_view localHostId) noexcept
    {
        std::string_view const cleanTarget = TrimAsciiWhitespaceView(targetHostId);
        std::string_view const cleanLocal = TrimAsciiWhitespaceView(localHostId);
        if (cleanTarget.empty())
        {
            return true;
        }
        return !cleanLocal.empty() && cleanTarget == cleanLocal;
    }

    inline constexpr bool ShouldPresentVolumeHudOnReceiver(
        std::string_view packetTargetHostId,
        std::string_view localHostId) noexcept
    {
        std::string_view const cleanTarget = TrimAsciiWhitespaceView(packetTargetHostId);
        std::string_view const cleanLocal = TrimAsciiWhitespaceView(localHostId);
        return !cleanTarget.empty() && !cleanLocal.empty() && cleanTarget == cleanLocal;
    }

    struct AudioHudPresentKey
    {
        std::string label;
        int value{ 0 };
        bool muted{ false };
        std::string displayKey;

        bool operator==(AudioHudPresentKey const&) const = default;
    };

    enum class AudioHudPresentAction : uint8_t
    {
        Skip = 0,
        PresentNow = 1,
        DeferTrailing = 2,
    };

    struct AudioHudThrottleDecision
    {
        AudioHudPresentAction action{ AudioHudPresentAction::Skip };
        uint64_t deferDelayMs{ 0u };

        bool operator==(AudioHudThrottleDecision const&) const = default;
    };

    // 800ms 语义去重 + 33ms 滑块尾沿节流 + 静音/极值/快捷键立即穿透（纯 C++20 无 <windows.h> 依赖）
    class AudioHudPresentThrottle
    {
    public:
        static constexpr uint64_t kSemanticDedupWindowMs = 800u;
        static constexpr uint64_t kSliderThrottleIntervalMs = 33u;

        AudioHudThrottleDecision Evaluate(
            AudioHudPresentKey const& key,
            uint64_t nowMs,
            bool forceImmediate)
        {
            if (forceImmediate)
            {
                m_hasPresented = true;
                m_lastPresented = key;
                m_lastPresentedMs = nowMs;
                m_pendingTrailing.reset();
                return AudioHudThrottleDecision{ AudioHudPresentAction::PresentNow, 0u };
            }

            if (m_hasPresented
                && m_lastPresented == key
                && nowMs >= m_lastPresentedMs
                && (nowMs - m_lastPresentedMs) < kSemanticDedupWindowMs)
            {
                m_pendingTrailing.reset();
                return AudioHudThrottleDecision{ AudioHudPresentAction::Skip, 0u };
            }

            bool const isMuteFlip = !m_hasPresented || (m_lastPresented.muted != key.muted);
            bool const isExtreme = (key.value <= 0 || key.value >= 100);
            bool const isDisplaySwitch = m_hasPresented && (m_lastPresented.displayKey != key.displayKey);
            bool const isWindowElapsed = !m_hasPresented
                || nowMs < m_lastPresentedMs
                || (nowMs - m_lastPresentedMs) >= kSliderThrottleIntervalMs;

            if (isMuteFlip || isExtreme || isDisplaySwitch || isWindowElapsed)
            {
                m_hasPresented = true;
                m_lastPresented = key;
                m_lastPresentedMs = nowMs;
                m_pendingTrailing.reset();
                return AudioHudThrottleDecision{ AudioHudPresentAction::PresentNow, 0u };
            }

            m_pendingTrailing = key;
            uint64_t const elapsed = nowMs - m_lastPresentedMs;
            uint64_t const remaining = (elapsed < kSliderThrottleIntervalMs)
                ? (kSliderThrottleIntervalMs - elapsed)
                : 1u;
            return AudioHudThrottleDecision{ AudioHudPresentAction::DeferTrailing, remaining };
        }

        std::optional<AudioHudPresentKey> FlushTrailing(uint64_t nowMs)
        {
            if (!m_pendingTrailing.has_value())
            {
                return std::nullopt;
            }
            AudioHudPresentKey pending = std::move(*m_pendingTrailing);
            m_pendingTrailing.reset();
            if (m_hasPresented
                && m_lastPresented == pending
                && nowMs >= m_lastPresentedMs
                && (nowMs - m_lastPresentedMs) < kSemanticDedupWindowMs)
            {
                return std::nullopt;
            }
            m_hasPresented = true;
            m_lastPresented = pending;
            m_lastPresentedMs = nowMs;
            return pending;
        }

        bool HasPendingTrailing() const noexcept { return m_pendingTrailing.has_value(); }

        void Reset() noexcept
        {
            m_hasPresented = false;
            m_lastPresented = {};
            m_lastPresentedMs = 0u;
            m_pendingTrailing.reset();
        }

    private:
        bool m_hasPresented{ false };
        AudioHudPresentKey m_lastPresented{};
        uint64_t m_lastPresentedMs{ 0u };
        std::optional<AudioHudPresentKey> m_pendingTrailing;
    };

    // =========================================================================
    // 6. MDA1 32B 媒体帧编解码（Big-Endian）、PCM16LE 转换、防重放与 DTX
    // =========================================================================

    inline constexpr uint64_t ReadBe64(uint8_t const* p) noexcept
    {
        uint64_t v = 0;
        for (int i = 0; i < 8; ++i)
        {
            v = (v << 8) | static_cast<uint64_t>(p[i]);
        }
        return v;
    }

    struct AudioUdpFrameHeader
    {
        uint8_t version{ kAudioMediaVersion };
        bool isDtxHeartbeat{ false };
        bool isEncrypted{ false };
        uint8_t channels{ 2 };
        AudioCodecKind codec{ AudioCodecKind::Pcm16Le48k };
        AudioStreamKind streamKind{ AudioStreamKind::HostSystemAudio };
        uint16_t frameSamples{ kDefaultFrameSamples5ms };
        uint32_t sourceHostShortId{ 0 };
        uint32_t seq{ 0 };
        uint64_t captureMonotonicUs{ 0 };
        uint64_t authTag64{ 0 };

        bool operator==(AudioUdpFrameHeader const&) const = default;
    };

    inline uint8_t PackVersionFlags(AudioUdpFrameHeader const& hdr) noexcept
    {
        return static_cast<uint8_t>(
            ((static_cast<uint32_t>(hdr.version) & 0x03u) << 6)
            | ((hdr.isDtxHeartbeat ? 1u : 0u) << 5)
            | ((hdr.isEncrypted ? 1u : 0u) << 4)
            | ((static_cast<uint32_t>(hdr.channels) & 0x03u) << 2)
            | (static_cast<uint32_t>(hdr.codec) & 0x03u));
    }

    inline std::vector<uint8_t> EncodeUdpFrame(
        AudioUdpFrameHeader const& hdr,
        uint8_t const* payload,
        size_t payloadLen,
        std::array<uint8_t, kSessionKeyBytes> const& sessionKey)
    {
        std::vector<uint8_t> frame(kUdpHeaderBytes + payloadLen);
        std::memcpy(frame.data() + 0, PeerProtocol::kAudioMediaMagic.data(), 4);
        frame[4] = PackVersionFlags(hdr);
        frame[5] = static_cast<uint8_t>(hdr.streamKind);
        PeerProtocol::WriteBe16(frame.data() + 6, hdr.frameSamples);
        PeerProtocol::WriteBe32(frame.data() + 8, hdr.sourceHostShortId);
        PeerProtocol::WriteBe32(frame.data() + 12, hdr.seq);
        PeerProtocol::WriteBe64(frame.data() + 16, hdr.captureMonotonicUs);

        if (payloadLen > 0 && payload != nullptr)
        {
            std::memcpy(frame.data() + kUdpHeaderBytes, payload, payloadLen);
        }

        // HMAC-SHA256(sessionKey, Header[0..23] || Payload) 取前 8 字节作为 authTag64
        std::vector<uint8_t> macInput;
        macInput.reserve(24 + payloadLen);
        macInput.insert(macInput.end(), frame.data(), frame.data() + 24);
        if (payloadLen > 0 && payload != nullptr)
        {
            macInput.insert(macInput.end(), payload, payload + payloadLen);
        }
        auto digest = PeerProtocol::HmacSha256(
            sessionKey.data(), sessionKey.size(),
            macInput.data(), macInput.size());
        std::memcpy(frame.data() + 24, digest.data(), 8);
        return frame;
    }

    inline bool DecodeUdpFrame(
        uint8_t const* data,
        size_t len,
        std::array<uint8_t, kSessionKeyBytes> const& sessionKey,
        AudioUdpFrameHeader& outHdr,
        std::vector<uint8_t>& outPayload)
    {
        if (!data || len < kUdpHeaderBytes)
        {
            return false;
        }
        if (std::memcmp(data, PeerProtocol::kAudioMediaMagic.data(), 4) != 0)
        {
            return false;
        }

        uint8_t const vf = data[4];
        uint8_t const ver = static_cast<uint8_t>((vf >> 6) & 0x03u);
        uint8_t const ch = static_cast<uint8_t>((vf >> 2) & 0x03u);
        if (ver != kAudioMediaVersion || (ch != 1u && ch != 2u))
        {
            return false;
        }

        size_t const payloadLen = len - kUdpHeaderBytes;
        std::vector<uint8_t> macInput;
        macInput.reserve(24 + payloadLen);
        macInput.insert(macInput.end(), data, data + 24);
        if (payloadLen > 0)
        {
            macInput.insert(macInput.end(), data + kUdpHeaderBytes, data + len);
        }
        auto expected = PeerProtocol::HmacSha256(
            sessionKey.data(), sessionKey.size(),
            macInput.data(), macInput.size());
        if (!PeerProtocol::ConstantTimeEqual(data + 24, expected.data(), 8))
        {
            return false;
        }

        outHdr.version = ver;
        outHdr.isDtxHeartbeat = ((vf >> 5) & 0x01u) != 0u;
        outHdr.isEncrypted = ((vf >> 4) & 0x01u) != 0u;
        outHdr.channels = ch;
        outHdr.codec = static_cast<AudioCodecKind>(vf & 0x03u);
        outHdr.streamKind = static_cast<AudioStreamKind>(data[5]);
        outHdr.frameSamples = PeerProtocol::ReadBe16(data + 6);
        outHdr.sourceHostShortId = PeerProtocol::ReadBe32(data + 8);
        outHdr.seq = PeerProtocol::ReadBe32(data + 12);
        outHdr.captureMonotonicUs = ReadBe64(data + 16);
        outHdr.authTag64 = ReadBe64(data + 24);

        outPayload.assign(data + kUdpHeaderBytes, data + len);
        return true;
    }

    inline std::vector<uint8_t> FloatToPcm16Le(float const* samples, size_t count)
    {
        std::vector<uint8_t> bytes(count * 2);
        for (size_t i = 0; i < count; ++i)
        {
            float const clamped = std::clamp(samples[i], -1.0f, 1.0f);
            float const scaled = (clamped >= 0.0f) ? (clamped * 32767.0f) : (clamped * 32768.0f);
            int const rounded = std::clamp(static_cast<int>(std::lround(scaled)), -32768, 32767);
            uint16_t const u = static_cast<uint16_t>(static_cast<int16_t>(rounded));
            bytes[i * 2 + 0] = static_cast<uint8_t>(u & 0xFFu);
            bytes[i * 2 + 1] = static_cast<uint8_t>((u >> 8) & 0xFFu);
        }
        return bytes;
    }

    inline std::vector<uint8_t> Int16ToPcm16Le(int16_t const* samples, size_t count)
    {
        std::vector<uint8_t> bytes(count * 2);
        for (size_t i = 0; i < count; ++i)
        {
            uint16_t const u = static_cast<uint16_t>(samples[i]);
            bytes[i * 2 + 0] = static_cast<uint8_t>(u & 0xFFu);
            bytes[i * 2 + 1] = static_cast<uint8_t>((u >> 8) & 0xFFu);
        }
        return bytes;
    }

    inline void Pcm16LeToFloat(uint8_t const* bytes, size_t byteCount, float* outSamples) noexcept
    {
        size_t const count = byteCount / 2;
        for (size_t i = 0; i < count; ++i)
        {
            uint16_t const u = static_cast<uint16_t>(bytes[i * 2 + 0])
                | (static_cast<uint16_t>(bytes[i * 2 + 1]) << 8);
            int16_t const s = static_cast<int16_t>(u);
            outSamples[i] = (s < 0) ? (static_cast<float>(s) / 32768.0f) : (static_cast<float>(s) / 32767.0f);
        }
    }

    // 512 包滑动防重放窗口
    class ReplayWindow
    {
    public:
        static constexpr uint32_t kWindowSize = 512;

        void Reset() noexcept
        {
            m_initialized = false;
            m_maxSeq = 0;
            m_bitmap.fill(0);
        }

        // 返回 true 表示合法新包并已登记；false 表示重放包或过期包
        bool Accept(uint32_t seq) noexcept
        {
            if (!m_initialized)
            {
                m_initialized = true;
                m_maxSeq = seq;
                m_bitmap.fill(0);
                SetBit(0);
                return true;
            }

            int32_t const diff = static_cast<int32_t>(seq - m_maxSeq);
            if (diff > 0)
            {
                uint32_t const shift = static_cast<uint32_t>(diff);
                ShiftLeft(shift);
                m_maxSeq = seq;
                SetBit(0);
                return true;
            }

            uint32_t const age = static_cast<uint32_t>(-diff);
            if (age >= kWindowSize)
            {
                return false;
            }
            if (TestBit(age))
            {
                return false;
            }
            SetBit(age);
            return true;
        }

        uint32_t MaxSeq() const noexcept { return m_maxSeq; }

    private:
        void SetBit(uint32_t offset) noexcept
        {
            m_bitmap[offset >> 6] |= (uint64_t{ 1 } << (offset & 63u));
        }

        bool TestBit(uint32_t offset) const noexcept
        {
            return (m_bitmap[offset >> 6] & (uint64_t{ 1 } << (offset & 63u))) != 0u;
        }

        void ShiftLeft(uint32_t shift) noexcept
        {
            if (shift >= kWindowSize)
            {
                m_bitmap.fill(0);
                return;
            }
            uint32_t const wordShift = shift >> 6;
            uint32_t const bitShift = shift & 63u;
            for (int i = 7; i >= 0; --i)
            {
                uint64_t val = 0;
                int const src = i - static_cast<int>(wordShift);
                if (src >= 0)
                {
                    val = m_bitmap[static_cast<size_t>(src)] << bitShift;
                    if (bitShift > 0 && src - 1 >= 0)
                    {
                        val |= m_bitmap[static_cast<size_t>(src - 1)] >> (64u - bitShift);
                    }
                }
                m_bitmap[static_cast<size_t>(i)] = val;
            }
        }

        bool m_initialized{ false };
        uint32_t m_maxSeq{ 0 };
        std::array<uint64_t, 8> m_bitmap{};
    };

    // DTX 连续静音停发检测器（-65 dBFS 连续 100 帧 -> 3 帧余弦淡出 -> 休眠，每 200 帧发 32B 心跳）
    enum class DtxAction : uint8_t
    {
        SendAudio = 0,
        SendHeartbeat = 1,
        Suppress = 2,
    };

    class DtxDetector
    {
    public:
        static constexpr float kSilenceThresholdLinear = 0.0005623413f; // 10^(-65/20)
        static constexpr uint32_t kSilenceHangoverFrames = 100;         // 500 ms @ 5ms
        static constexpr uint32_t kFadeOutFrames = 3;
        static constexpr uint32_t kHeartbeatIntervalFrames = 200;       // 1000 ms @ 5ms

        void Reset() noexcept
        {
            m_silentFrames = 0;
            m_sleepFrames = 0;
            m_sleeping = false;
        }

        bool IsSleeping() const noexcept { return m_sleeping; }

        DtxAction ProcessFrame(float* interleavedSamples, size_t sampleCount) noexcept
        {
            float peak = 0.0f;
            for (size_t i = 0; i < sampleCount; ++i)
            {
                float const a = std::fabs(interleavedSamples[i]);
                if (a > peak) peak = a;
            }

            if (peak > kSilenceThresholdLinear)
            {
                m_silentFrames = 0;
                m_sleepFrames = 0;
                m_sleeping = false;
                return DtxAction::SendAudio;
            }

            ++m_silentFrames;
            if (m_silentFrames <= kSilenceHangoverFrames)
            {
                return DtxAction::SendAudio;
            }

            uint32_t const fadeIdx = m_silentFrames - kSilenceHangoverFrames;
            if (fadeIdx <= kFadeOutFrames)
            {
                // 3 帧平滑余弦淡出至 0
                constexpr double kPi = 3.14159265358979323846;
                double const totalSamples = static_cast<double>(kFadeOutFrames * std::max<size_t>(1, sampleCount));
                double const baseOffset = static_cast<double>((fadeIdx - 1) * sampleCount);
                for (size_t i = 0; i < sampleCount; ++i)
                {
                    double const t = (baseOffset + static_cast<double>(i + 1)) / totalSamples;
                    float const gain = static_cast<float>(0.5 * (1.0 + std::cos(kPi * std::clamp(t, 0.0, 1.0))));
                    interleavedSamples[i] *= gain;
                }
                if (fadeIdx == kFadeOutFrames)
                {
                    m_sleeping = true;
                    m_sleepFrames = 0;
                }
                return DtxAction::SendAudio;
            }

            m_sleeping = true;
            ++m_sleepFrames;
            if (m_sleepFrames >= kHeartbeatIntervalFrames)
            {
                m_sleepFrames = 0;
                return DtxAction::SendHeartbeat;
            }
            return DtxAction::Suppress;
        }

    private:
        uint32_t m_silentFrames{ 0 };
        uint32_t m_sleepFrames{ 0 };
        bool m_sleeping{ false };
    };

    // =========================================================================
    // 7. 侧栏折叠主控音频汇总（RC-2B，与 macOS AudioCollapsedMasterVolumeMath 100% 等价）
    // =========================================================================

    struct CollapsedMasterOutputCandidate
    {
        std::string globalId;
        std::string displayName;
        uint32_t volume{ 0u };
        bool muted{ false };
        bool isOnline{ false };
        bool isSuspendedByDisconnect{ false };
        bool hasEffectiveRoutes{ false };
        bool isFocused{ false };
        bool isDefaultSystemOutput{ false };
        bool isLocal{ false };
    };

    struct CollapsedMasterOutputSummary
    {
        std::string title{ "\xE9\x9F\xB3\xE9\xA2\x91\xE8\xBE\x93\xE5\x87\xBA" }; // "音频输出"
        uint32_t volume{ 0u };
        bool muted{ true };
        std::vector<std::string> targetGlobalIds;

        bool operator==(CollapsedMasterOutputSummary const&) const = default;
    };

    inline CollapsedMasterOutputSummary SummarizeCollapsedMasterOutputs(
        std::vector<CollapsedMasterOutputCandidate> const& outputs)
    {
        static constexpr char kDefaultOutputTitle[] = "\xE9\x9F\xB3\xE9\xA2\x91\xE8\xBE\x93\xE5\x87\xBA"; // "音频输出"
        static constexpr char kLinkedSuffix[] = " \xE5\x8F\xB0\xE8\xBE\x93\xE5\x87\xBA\xE8\x81\x94\xE5\x8A\xA8"; // " 台输出联动"

        CollapsedMasterOutputSummary summary{};

        std::vector<CollapsedMasterOutputCandidate const*> validOnline;
        std::vector<CollapsedMasterOutputCandidate const*> routedAll;
        std::vector<CollapsedMasterOutputCandidate const*> routedLive;
        validOnline.reserve(outputs.size());
        routedAll.reserve(outputs.size());
        routedLive.reserve(outputs.size());

        for (auto const& o : outputs)
        {
            if (!o.isOnline || o.isSuspendedByDisconnect)
            {
                continue;
            }
            validOnline.push_back(&o);
            if (o.hasEffectiveRoutes)
            {
                routedAll.push_back(&o);
                if (!o.muted)
                {
                    routedLive.push_back(&o);
                }
            }
        }

        auto summarizeGroup = [&](std::vector<CollapsedMasterOutputCandidate const*> const& group, bool isMuted) {
            summary.muted = isMuted;
            summary.targetGlobalIds.clear();
            summary.targetGlobalIds.reserve(group.size());
            double volSum = 0.0;
            for (auto const* item : group)
            {
                summary.targetGlobalIds.push_back(item->globalId);
                uint32_t const clamped = std::clamp<uint32_t>(item->volume, 0u, 100u);
                volSum += static_cast<double>(clamped);
            }
            double const avg = group.empty() ? 0.0 : (volSum / static_cast<double>(group.size()));
            summary.volume = static_cast<uint32_t>(std::clamp<long long>(std::llround(avg), 0LL, 100LL));
            if (group.size() == 1u)
            {
                summary.title = group[0]->displayName.empty()
                    ? std::string(kDefaultOutputTitle)
                    : group[0]->displayName;
            }
            else
            {
                summary.title = std::to_string(group.size()) + kLinkedSuffix;
            }
        };

        if (!routedLive.empty())
        {
            summarizeGroup(routedLive, false);
            return summary;
        }

        if (!routedAll.empty())
        {
            summarizeGroup(routedAll, true);
            return summary;
        }

        CollapsedMasterOutputCandidate const* fallback = nullptr;
        for (auto const* o : validOnline)
        {
            if (o->isFocused)
            {
                fallback = o;
                break;
            }
        }
        if (!fallback)
        {
            for (auto const* o : validOnline)
            {
                if (o->isDefaultSystemOutput)
                {
                    fallback = o;
                    break;
                }
            }
        }
        if (!fallback)
        {
            for (auto const* o : validOnline)
            {
                if (o->isLocal)
                {
                    fallback = o;
                    break;
                }
            }
        }
        if (!fallback && !validOnline.empty())
        {
            fallback = validOnline.front();
        }

        if (fallback)
        {
            summary.title = fallback->displayName.empty()
                ? std::string(kDefaultOutputTitle)
                : fallback->displayName;
            summary.volume = std::clamp<uint32_t>(fallback->volume, 0u, 100u);
            summary.muted = fallback->muted;
            summary.targetGlobalIds.push_back(fallback->globalId);
        }
        else
        {
            summary.title = kDefaultOutputTitle;
            summary.volume = 0u;
            summary.muted = true;
        }
        return summary;
    }
} // namespace AudioMixer
