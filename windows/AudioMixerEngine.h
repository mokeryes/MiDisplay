#pragma once

// MiDisplay 跨设备三栏音频混合器 — Windows 底层实时音频引擎头文件。
//
// 设计原则：
// 1. PImpl 隔离所有 Win32 / Winsock2 / WASAPI / COM 头文件，避免调用方（如 AppState）
//    出现 winsock2.h / windows.h 顺序冲突，同时保证 macOS 宿主机 clang++ -std=c++20 零警告编译。
// 2. 纯逻辑组件（SelfWriteEchoGuard、VirtualAudioMatcher、LoopbackMuteSurvivabilityProbe、
//    AdaptiveJitterBuffer）双端可见、零 Win32 强依赖，支持宿主机完整单测。
// 3. 严格遵守 RT-Safe（音频线程零锁零堆分配）与空闲低内存预算（< 4 MiB 增量，AEC3 懒加载 30s 释放）。

#include "AudioDspPipeline.h"
#include "AudioMixerProtocol.h"
#include "AudioOutputMonitor.h"

#if defined(__has_include)
#if __has_include("midisplay_core.h")
#include "midisplay_core.h"
#elif __has_include("../core-rs/include/midisplay_core.h")
#include "../core-rs/include/midisplay_core.h"
#else
#include "midisplay_core.h"
#endif
#else
#include "midisplay_core.h"
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

struct MdMediaSession;

namespace AudioMixer
{
#ifndef MIDISPLAY_AUDIO_ENGINE_BACKEND_DEFINED
#define MIDISPLAY_AUDIO_ENGINE_BACKEND_DEFINED
    enum class AudioEngineBackend : uint8_t
    {
        Legacy = 0,
        RustSyncV3 = 1,
    };
#endif

    // =========================================================================
    // 1. 三级本机闭嘴状态与纯逻辑分类器（跨平台可单测）
    // =========================================================================

    enum class LocalSilenceLevel : int
    {
        None = 0,
        Level1EndpointMute = 1,
        Level2DisplayHardwareMute = 2,
        Level3VirtualSinkParked = 3,
        NeedsVirtualSinkHint = 4,
    };

    namespace Detail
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

        inline bool ContainsAny(std::string_view haystack, std::initializer_list<std::string_view> needles) noexcept
        {
            for (std::string_view needle : needles)
            {
                if (!needle.empty() && haystack.find(needle) != std::string_view::npos)
                {
                    return true;
                }
            }
            return false;
        }
    } // namespace Detail

    // 虚拟麦克风渲染桥接白名单优先级（§4.3.3，数值越小优先级越高，0 表示不匹配）：
    // 1 = VB-Audio Virtual Cable ("CABLE Input")
    // 2 = VB-Audio Voicemeeter ("VoiceMeeter Aux Input" / "VoiceMeeter Input")
    // 3 = Virtual Audio Cable ("Line 1 (Virtual Audio Cable)")
    inline int MatchVirtualMicRenderPriority(std::string_view friendlyName) noexcept
    {
        std::string const lower = Detail::ToAsciiLower(friendlyName);
        if (lower.find("cable input") != std::string::npos
            || (lower.find("vb-audio") != std::string::npos && lower.find("cable") != std::string::npos && lower.find("output") == std::string::npos))
        {
            return 1;
        }
        if (lower.find("voicemeeter aux input") != std::string::npos)
        {
            return 2;
        }
        if (lower.find("voicemeeter input") != std::string::npos
            || lower.find("voicemeeter vaio") != std::string::npos)
        {
            return 3;
        }
        if (lower.find("line 1 (virtual audio cable)") != std::string::npos
            || lower.find("virtual audio cable") != std::string::npos)
        {
            return 4;
        }
        if (lower.find("cable-a input") != std::string::npos
            || lower.find("cable-b input") != std::string::npos
            || lower.find("midisplay virtual") != std::string::npos)
        {
            return 5;
        }
        return 0;
    }

    // 第三级静音数字汇入宿优先级（§4.1.2，数值越小优先级越高，0 表示不匹配）
    inline int MatchVirtualSilentSinkPriority(std::string_view friendlyName) noexcept
    {
        std::string const lower = Detail::ToAsciiLower(friendlyName);
        if (lower.find("cable input") != std::string::npos)
        {
            return 1;
        }
        if (lower.find("steam streaming speakers") != std::string::npos)
        {
            return 2;
        }
        if (lower.find("voicemeeter input") != std::string::npos
            || lower.find("voicemeeter aux input") != std::string::npos)
        {
            return 3;
        }
        if (lower.find("line 1 (virtual audio cable)") != std::string::npos
            || lower.find("virtual audio cable") != std::string::npos)
        {
            return 4;
        }
        if (lower.find("cable-a input") != std::string::npos
            || lower.find("cable-b input") != std::string::npos
            || lower.find("midisplay virtual") != std::string::npos)
        {
            return 5;
        }
        return 0;
    }

    // 过滤虚拟声卡端点不出现在普通发声/麦克风物理列表中
    inline bool IsVirtualAudioEndpointName(std::string_view friendlyName) noexcept
    {
        if (MatchVirtualMicRenderPriority(friendlyName) > 0 || MatchVirtualSilentSinkPriority(friendlyName) > 0)
        {
            return true;
        }
        std::string const lower = Detail::ToAsciiLower(friendlyName);
        return Detail::ContainsAny(lower, {
            "vb-audio",
            "cable output",
            "voicemeeter",
            "steam streaming",
            "virtual audio cable",
            "blackhole",
            "obs audio",
            "midisplay virtual",
        });
    }

    // Windows 端点形态因子 + 友好名称 -> AudioEndpointKind 精确分类器（§4.4）
    inline AudioEndpointKind ClassifyWindowsAudioEndpoint(
        uint32_t formFactor,
        bool isInput,
        std::string_view friendlyName) noexcept
    {
        std::string const lower = Detail::ToAsciiLower(friendlyName);

        if (isInput)
        {
            if (formFactor == kAudioFormFactorHeadset
                || formFactor == kAudioFormFactorHeadphones
                || formFactor == kAudioFormFactorHandset
                || Detail::ContainsAny(lower, {
                    "airpods", "headset", "hands-free", "earbuds", "buds", "beats",
                    "bluetooth", "wh-", "wf-", "headphone"
                }))
            {
                return AudioEndpointKind::HeadsetMic;
            }
            if (Detail::ContainsAny(lower, {
                    "usb", "yeti", "shure", "rode", "focusrite", "scarlett",
                    "condenser", "podcast", "webcam", "camera", "fifine", "hyperx",
                    "elgato", "wave", "blue ", "at2020", "external", "line in"
                }))
            {
                return AudioEndpointKind::ExternalMic;
            }
            return AudioEndpointKind::BuiltInMic;
        }

        // 输出端点：优先识别私密耳机（防社死硬保护）
        if (formFactor == kAudioFormFactorHeadphones
            || formFactor == kAudioFormFactorHeadset
            || formFactor == kAudioFormFactorHandset
            || Detail::ContainsAny(lower, {
                "airpods", "headphone", "headset", "earphone", "earbud",
                "buds", "beats", "wh-", "wf-", "hands-free"
            }))
        {
            return AudioEndpointKind::Headphones;
        }

        // 外接数字显示音频（HDMI / DisplayPort / Thunderbolt）
        if (formFactor == kAudioFormFactorDigitalAudioDisplayDevice
            || Detail::ContainsAny(lower, {
                "hdmi", "displayport", "dp audio", "(dp", " dp)", "thunderbolt",
                "nvidia high definition", "amd high definition", "intel(r) display audio",
                "redmi", "monitor", "27u"
            }))
        {
            return AudioEndpointKind::DisplaySpeaker;
        }

        // 外置 USB DAC / 桌面音箱 / S/PDIF / 蓝牙音箱
        if (formFactor == kAudioFormFactorSpdif
            || formFactor == kAudioFormFactorLineLevel
            || Detail::ContainsAny(lower, {
                "usb", "dac", "bluetooth", "s/pdif", "spdif", "optical",
                "soundbar", "edifier", "bose", "sonos", "jbl", "marshall", "audioengine"
            }))
        {
            return AudioEndpointKind::ExternalSpeaker;
        }

        return AudioEndpointKind::BuiltInSpeaker;
    }

    // =========================================================================
    // 2. 250ms 自身写回显抑制器（SelfWriteEchoGuard，与 macOS 对称）
    // =========================================================================

    class SelfWriteEchoGuard
    {
    public:
        static constexpr uint64_t kDefaultWindowMs = 250u;
        static constexpr int kDefaultTolerancePct = 2;
        static constexpr uint64_t kBluetoothOrCaptureWindowMs = 800u;
        static constexpr int kBluetoothOrCaptureTolerancePct = 10;

        struct Record
        {
            int targetVolume{ 0 };
            bool targetMuted{ false };
            uint64_t expireAtMs{ 0 };
            int tolerancePct{ kDefaultTolerancePct };
            bool transitionFromMuted{ false };
        };

        void RecordWrite(
            std::string const& endpointUid,
            int targetVolume0To100,
            bool targetMuted,
            uint64_t nowMs,
            uint64_t windowMs = kDefaultWindowMs,
            int tolerancePct = kDefaultTolerancePct,
            bool transitionFromMuted = false)
        {
            m_records[endpointUid] = Record{
                std::clamp(targetVolume0To100, 0, 100),
                targetMuted,
                nowMs + windowMs,
                (std::max)(0, tolerancePct),
                transitionFromMuted
            };
        }

        // 单端点便捷重载（默认键 ""），支持传入宽容窗口与从静音恢复防异步回声标记
        void RecordWrite(
            uint64_t nowMs,
            int volume,
            bool muted,
            uint64_t windowMs,
            int tolerancePct,
            bool transitionFromMuted = false)
        {
            RecordWrite(std::string{}, volume, muted, nowMs, windowMs, tolerancePct, transitionFromMuted);
        }

        bool ShouldSuppressCallback(
            std::string const& endpointUid,
            int observedVolume0To100,
            bool observedMuted,
            uint64_t nowMs)
        {
            auto it = m_records.find(endpointUid);
            if (it == m_records.end())
            {
                return false;
            }
            if (nowMs > it->second.expireAtMs)
            {
                m_records.erase(it);
                return false;
            }
            int const diff = std::abs(std::clamp(observedVolume0To100, 0, 100) - it->second.targetVolume);
            bool const muteMatches = (observedMuted == it->second.targetMuted)
                || (it->second.transitionFromMuted && !it->second.targetMuted && observedMuted);
            return (diff <= it->second.tolerancePct) && muteMatches;
        }

        bool ShouldSuppressCallback(
            int observedVolume0To100,
            bool observedMuted,
            uint64_t nowMs)
        {
            return ShouldSuppressCallback(std::string{}, observedVolume0To100, observedMuted, nowMs);
        }

        void PruneExpired(uint64_t nowMs)
        {
            for (auto it = m_records.begin(); it != m_records.end(); )
            {
                if (nowMs > it->second.expireAtMs)
                {
                    it = m_records.erase(it);
                }
                else
                {
                    ++it;
                }
            }
        }

        void Clear()
        {
            m_records.clear();
        }

    private:
        std::map<std::string, Record> m_records;
    };

    // =========================================================================
    // 3. 60ms LoopbackMuteSurvivabilityProbe（第一级硬件静音存活探针）
    // =========================================================================

    class LoopbackMuteSurvivabilityProbe
    {
    public:
        static constexpr uint64_t kProbeDurationMs = 60u;
        static constexpr float kActiveEnergyThreshold = 0.0005f;
        static constexpr float kPreMuteSignalThreshold = 1e-4f;

        enum class Verdict : int
        {
            Pending = 0,
            Survived = 1,      // 静音物理端点后 Loopback 能量依然存活 -> 第一级成功
            KilledByDriver = 2 // 静音前有能量，静音后 60ms 能量归零 -> 驱动耦合静音，需降级二/三级
        };

        void Begin(uint64_t nowMs, float preMutePeak) noexcept
        {
            if (preMutePeak <= kPreMuteSignalThreshold)
            {
                // 尚未观测到非零静音前信号（> 1e-4f）之前严禁启动探针，防止 60ms 后误判 Survived
                Reset();
                return;
            }
            m_active = true;
            m_startedAtMs = nowMs;
            m_hadPreMuteSignal = true;
            m_postMutePeak = 0.0f;
            m_verdict = Verdict::Pending;
        }

        void Reset() noexcept
        {
            m_active = false;
            m_startedAtMs = 0;
            m_hadPreMuteSignal = false;
            m_postMutePeak = 0.0f;
            m_verdict = Verdict::Pending;
        }

        bool IsActive() const noexcept { return m_active; }
        bool HadPreMuteSignal() const noexcept { return m_hadPreMuteSignal; }
        Verdict CurrentVerdict() const noexcept { return m_verdict; }

        Verdict ObserveSample(uint64_t nowMs, float blockPeak) noexcept
        {
            if (!m_active)
            {
                return m_verdict;
            }
            if (blockPeak > m_postMutePeak)
            {
                m_postMutePeak = blockPeak;
            }
            if (m_postMutePeak >= kActiveEnergyThreshold)
            {
                m_verdict = Verdict::Survived;
                m_active = false;
                return m_verdict;
            }
            if (nowMs >= m_startedAtMs + kProbeDurationMs)
            {
                // 若从未观测到前置信号，绝不得在超时 60ms 后误判为 Survived，保持 Pending（未验证）
                m_verdict = m_hadPreMuteSignal ? Verdict::KilledByDriver : Verdict::Pending;
                m_active = false;
            }
            return m_verdict;
        }

    private:
        bool m_active{ false };
        uint64_t m_startedAtMs{ 0 };
        bool m_hadPreMuteSignal{ false };
        float m_postMutePeak{ 0.0f };
        Verdict m_verdict{ Verdict::Pending };
    };

    // =========================================================================
    // 4. 自适应抖动缓冲 + 乱序重排 + RFC 3550 抖动估计 + PLC（RT-Safe 预分配）
    // =========================================================================

    class AdaptiveJitterBuffer
    {
    public:
        static constexpr size_t kSlotCount = 16;          // 2^4 = 16 个乱序重排槽（80ms @ 5ms）
        static constexpr size_t kMaxFrameSamples = 480;   // 支持 240 (5ms) / 480 (10ms)
        static constexpr size_t kMaxChannels = 2;

        explicit AdaptiveJitterBuffer(size_t channels = 2, size_t frameSamples = 240) noexcept
            : m_channels(std::clamp<size_t>(channels, 1, kMaxChannels))
            , m_frameSamples(std::clamp<size_t>(frameSamples, 64, kMaxFrameSamples))
        {
            Reset(true);
        }

        void Reset(bool isWiredLink) noexcept
        {
            m_isWired = isWiredLink;
            m_targetLevelMs = isWiredLink ? 10.0 : 22.0;
            m_jitterMs = 0.0;
            m_hasPrevTransit = false;
            m_prevTransitUs = 0;
            m_replay.Reset();
            m_initializedSeq = false;
            m_expectedSeq = 0;
            m_receivedCount = 0;
            m_lostCount = 0;
            m_consecutiveLosses = 0;
            m_dtxSleeping = false;
            m_wakeFadeInRemaining = 0;
            m_plcFrames = 0;
            for (auto& slot : m_slots)
            {
                slot.occupied = false;
                slot.seq = 0;
                slot.samples = 0;
                slot.isDtxHeartbeat = false;
            }
            m_lastGoodFrame.fill(0.0f);
        }

        void SetWiredLink(bool isWiredLink) noexcept
        {
            m_isWired = isWiredLink;
            UpdateTargetLevelMs();
        }

        double TargetLevelMs() const noexcept { return m_targetLevelMs; }
        double JitterMs() const noexcept { return m_jitterMs; }
        bool IsDtxSleeping() const noexcept { return m_dtxSleeping; }
        uint64_t PlcFrames() const noexcept { return m_plcFrames; }

        int PacketLossPermille() const noexcept
        {
            uint64_t const total = m_receivedCount + m_lostCount;
            if (total == 0u) return 0;
            return static_cast<int>(std::clamp<uint64_t>((m_lostCount * 1000u) / total, 0u, 1000u));
        }

        // 接收已鉴权的 MDA1 帧；返回 false 表示重放/过旧被丢弃
        bool PushPacket(
            AudioUdpFrameHeader const& hdr,
            uint8_t const* pcm16Payload,
            size_t payloadBytes,
            uint64_t arrivalMonotonicUs) noexcept
        {
            if (!m_replay.Accept(hdr.seq))
            {
                return false;
            }

            // RFC 3550 Interarrival Jitter 估计
            int64_t const transitUs = static_cast<int64_t>(arrivalMonotonicUs)
                - static_cast<int64_t>(hdr.captureMonotonicUs);
            if (m_hasPrevTransit)
            {
                double const dMs = std::fabs(static_cast<double>(transitUs - m_prevTransitUs)) / 1000.0;
                m_jitterMs += (dMs - m_jitterMs) / 16.0;
            }
            m_prevTransitUs = transitUs;
            m_hasPrevTransit = true;
            UpdateTargetLevelMs();

            ++m_receivedCount;

            if (!m_initializedSeq)
            {
                m_initializedSeq = true;
                m_expectedSeq = hdr.seq;
            }
            else
            {
                int32_t const diff = static_cast<int32_t>(hdr.seq - m_expectedSeq);
                if (diff < 0)
                {
                    // 已晚于播放指针，忽略
                    return true;
                }
                if (static_cast<uint32_t>(diff) >= kSlotCount)
                {
                    // 大幅跳跃（断网恢复），对齐到新序号
                    m_lostCount += static_cast<uint64_t>(diff);
                    for (auto& s : m_slots) s.occupied = false;
                    m_expectedSeq = hdr.seq;
                }
            }

            size_t const slotIdx = static_cast<size_t>(hdr.seq) & (kSlotCount - 1u);
            auto& slot = m_slots[slotIdx];
            slot.occupied = true;
            slot.seq = hdr.seq;
            slot.isDtxHeartbeat = hdr.isDtxHeartbeat;
            size_t const frames = std::clamp<size_t>(hdr.frameSamples, 1, kMaxFrameSamples);
            slot.samples = frames;

            if (!hdr.isDtxHeartbeat && pcm16Payload != nullptr && payloadBytes >= frames * m_channels * 2u)
            {
                Pcm16LeToFloat(pcm16Payload, frames * m_channels * 2u, slot.pcm.data());
            }
            else
            {
                std::fill_n(slot.pcm.data(), frames * m_channels, 0.0f);
            }
            return true;
        }

        // 将已按序就绪（或需 PLC 补齐）的帧排入目标 SPSC 环形缓冲；返回写入帧数
        size_t DrainToRing(SpscAudioRingBuffer& ring) noexcept
        {
            if (!m_initializedSeq)
            {
                return 0;
            }

            size_t totalWritten = 0;
            for (size_t guard = 0; guard < kSlotCount; ++guard)
            {
                size_t const idx = static_cast<size_t>(m_expectedSeq) & (kSlotCount - 1u);
                auto& slot = m_slots[idx];
                if (slot.occupied && slot.seq == m_expectedSeq)
                {
                    slot.occupied = false;
                    ++m_expectedSeq;
                    m_consecutiveLosses = 0;

                    if (slot.isDtxHeartbeat)
                    {
                        m_dtxSleeping = true;
                        continue;
                    }

                    bool const waking = m_dtxSleeping;
                    m_dtxSleeping = false;
                    if (waking)
                    {
                        // DTX 唤醒 2ms 淡入（96 样本 @ 48kHz）防瞬态咔哒声
                        m_wakeFadeInRemaining = 96;
                    }

                    size_t const count = slot.samples;
                    if (m_wakeFadeInRemaining > 0)
                    {
                        constexpr size_t kFadeTotal = 96;
                        for (size_t i = 0; i < count && m_wakeFadeInRemaining > 0; ++i)
                        {
                            float const g = 1.0f - (static_cast<float>(m_wakeFadeInRemaining) / static_cast<float>(kFadeTotal));
                            for (size_t ch = 0; ch < m_channels; ++ch)
                            {
                                slot.pcm[i * m_channels + ch] *= g;
                            }
                            --m_wakeFadeInRemaining;
                        }
                    }

                    std::copy_n(slot.pcm.data(), count * m_channels, m_lastGoodFrame.data());
                    totalWritten += ring.WriteFrames(slot.pcm.data(), count);
                    continue;
                }

                // 若后续槽位中已有更新的包，说明 m_expectedSeq 确实丢失 -> 立即 PLC
                if (HasQueuedPacketAhead())
                {
                    ++m_expectedSeq;
                    ++m_lostCount;
                    ++m_consecutiveLosses;
                    if (!m_dtxSleeping)
                    {
                        GeneratePlcFrame(m_plcScratch.data(), m_frameSamples, m_consecutiveLosses);
                        totalWritten += ring.WriteFrames(m_plcScratch.data(), m_frameSamples);
                        ++m_plcFrames;
                    }
                    continue;
                }
                break;
            }
            return totalWritten;
        }

        // 丢包隐藏（PLC）：第 1 包尾汉宁窗衰减外推，2-3 包平滑俯冲，>=4 包纯静音
        void GeneratePlcFrame(float* outInterleaved, size_t frameSamples, uint32_t consecutiveLossIndex) noexcept
        {
            size_t const count = std::min(frameSamples, kMaxFrameSamples);
            if (consecutiveLossIndex >= 4u)
            {
                std::fill_n(outInterleaved, count * m_channels, 0.0f);
                return;
            }

            constexpr double kPi = 3.14159265358979323846;
            float const baseAtten = (consecutiveLossIndex == 1u)
                ? 0.85f
                : ((consecutiveLossIndex == 2u) ? 0.45f : 0.15f);

            for (size_t i = 0; i < count; ++i)
            {
                double const t = static_cast<double>(i) / static_cast<double>(std::max<size_t>(1, count));
                // 汉宁半窗平滑衰减
                float const hann = static_cast<float>(0.5 * (1.0 + std::cos(kPi * t)));
                float const gain = baseAtten * (consecutiveLossIndex == 1u ? (0.4f + 0.6f * hann) : hann);
                for (size_t ch = 0; ch < m_channels; ++ch)
                {
                    outInterleaved[i * m_channels + ch] = m_lastGoodFrame[i * m_channels + ch] * gain;
                }
            }
        }

    private:
        struct Slot
        {
            bool occupied{ false };
            bool isDtxHeartbeat{ false };
            uint32_t seq{ 0 };
            size_t samples{ 0 };
            std::array<float, kMaxFrameSamples * kMaxChannels> pcm{};
        };

        bool HasQueuedPacketAhead() const noexcept
        {
            for (auto const& s : m_slots)
            {
                if (s.occupied && static_cast<int32_t>(s.seq - m_expectedSeq) > 0)
                {
                    return true;
                }
            }
            return false;
        }

        void UpdateTargetLevelMs() noexcept
        {
            if (m_isWired && m_jitterMs < 1.5)
            {
                m_targetLevelMs = 10.0;
            }
            else if (m_jitterMs < 6.0)
            {
                m_targetLevelMs = std::clamp(20.0 + m_jitterMs, 20.0, 25.0);
            }
            else
            {
                m_targetLevelMs = std::clamp(35.0 + (m_jitterMs - 6.0) * 2.5, 35.0, 60.0);
            }
        }

        size_t m_channels{ 2 };
        size_t m_frameSamples{ 240 };
        bool m_isWired{ true };
        double m_targetLevelMs{ 10.0 };
        double m_jitterMs{ 0.0 };
        bool m_hasPrevTransit{ false };
        int64_t m_prevTransitUs{ 0 };
        ReplayWindow m_replay{};
        bool m_initializedSeq{ false };
        uint32_t m_expectedSeq{ 0 };
        uint64_t m_receivedCount{ 0 };
        uint64_t m_lostCount{ 0 };
        uint64_t m_plcFrames{ 0 };
        uint32_t m_consecutiveLosses{ 0 };
        bool m_dtxSleeping{ false };
        size_t m_wakeFadeInRemaining{ 0 };
        std::array<Slot, kSlotCount> m_slots{};
        std::array<float, kMaxFrameSamples * kMaxChannels> m_lastGoodFrame{};
        std::array<float, kMaxFrameSamples * kMaxChannels> m_plcScratch{};
    };

    // =========================================================================
    // 4.5 跨平台纯 C++20 退避、日志节流、HRESULT 格式化与世代/脏写合并器
    // =========================================================================

    inline std::string FormatAudioHResult(uint32_t hr)
    {
        char hexBuf[16]{};
        std::snprintf(hexBuf, sizeof(hexBuf), "0x%08X", hr);
        std::string out(hexBuf);

        char const* name = nullptr;
        switch (hr)
        {
        case 0x00000000u: name = "S_OK"; break;
        case 0x00000102u: name = "WAIT_TIMEOUT"; break;
        case 0x80004004u: name = "E_ABORT"; break;
        case 0x80004005u: name = "E_FAIL"; break;
        case 0x80070005u: name = "E_ACCESSDENIED"; break;
        case 0x8007000Eu: name = "E_OUTOFMEMORY"; break;
        case 0x80070057u: name = "E_INVALIDARG"; break;
        case 0x80070490u: name = "E_NOTFOUND"; break;
        case 0x800706BAu: name = "RPC_S_SERVER_UNAVAILABLE"; break;
        case 0x80010106u: name = "RPC_E_CHANGED_MODE"; break;
        case 0x8001010Eu: name = "RPC_E_WRONG_THREAD"; break;
        case 0x88890001u: name = "AUDCLNT_E_NOT_INITIALIZED"; break;
        case 0x88890004u: name = "AUDCLNT_E_DEVICE_INVALIDATED"; break;
        case 0x88890008u: name = "AUDCLNT_E_UNSUPPORTED_FORMAT"; break;
        case 0x8889000Au: name = "AUDCLNT_E_DEVICE_IN_USE"; break;
        case 0x8889000Fu: name = "AUDCLNT_E_ENDPOINT_CREATE_FAILED"; break;
        case 0x88890017u: name = "AUDCLNT_E_SERVICE_NOT_RUNNING"; break;
        case 0x88890026u: name = "AUDCLNT_E_RESOURCES_INVALIDATED"; break;
        default: break;
        }
        if (name != nullptr)
        {
            out.append(" (");
            out.append(name);
            out.push_back(')');
        }
        return out;
    }

    // 指数退避追踪器：2s -> 4s -> 8s -> 16s -> 32s 上限
    class AudioFailureBackoffTracker
    {
    public:
        static constexpr uint64_t kBaseCooldownMs = 2000u;
        static constexpr uint64_t kMaxCooldownMs = 32000u;

        struct FailureOutcome
        {
            int failureCount{ 0 };
            uint64_t cooldownMs{ 0 };
            uint64_t nextAllowedMs{ 0 };
        };

        bool CanAttempt(std::string const& key, uint64_t nowMs) const
        {
            auto it = m_entries.find(key);
            if (it == m_entries.end())
            {
                return true;
            }
            return nowMs >= it->second.nextAllowedMs;
        }

        FailureOutcome RecordFailure(std::string const& key, uint64_t nowMs)
        {
            auto& entry = m_entries[key];
            ++entry.failureCount;
            uint32_t const shift = static_cast<uint32_t>(std::min(entry.failureCount - 1, 4));
            uint64_t const cooldown = std::min<uint64_t>(kMaxCooldownMs, kBaseCooldownMs << shift);
            entry.nextAllowedMs = nowMs + cooldown;
            return FailureOutcome{ entry.failureCount, cooldown, entry.nextAllowedMs };
        }

        void RecordSuccess(std::string const& key)
        {
            m_entries.erase(key);
        }

        void Reset(std::string const& key)
        {
            m_entries.erase(key);
        }

        void ResetAll()
        {
            m_entries.clear();
        }

        int FailureCount(std::string const& key) const
        {
            auto it = m_entries.find(key);
            return (it == m_entries.end()) ? 0 : it->second.failureCount;
        }

        std::optional<uint64_t> MinRemainingCooldownMs(
            std::vector<std::string> const& keys,
            uint64_t nowMs) const
        {
            std::optional<uint64_t> best;
            for (auto const& key : keys)
            {
                auto it = m_entries.find(key);
                if (it == m_entries.end() || nowMs >= it->second.nextAllowedMs)
                {
                    continue;
                }
                uint64_t const rem = it->second.nextAllowedMs - nowMs;
                if (!best.has_value() || rem < *best)
                {
                    best = rem;
                }
            }
            return best;
        }

        std::optional<uint64_t> MinRemainingCooldownMs(uint64_t nowMs) const
        {
            std::optional<uint64_t> best;
            for (auto const& [key, entry] : m_entries)
            {
                (void)key;
                if (nowMs >= entry.nextAllowedMs)
                {
                    continue;
                }
                uint64_t const rem = entry.nextAllowedMs - nowMs;
                if (!best.has_value() || rem < *best)
                {
                    best = rem;
                }
            }
            return best;
        }

    private:
        struct Entry
        {
            int failureCount{ 0 };
            uint64_t nextAllowedMs{ 0 };
        };

        std::map<std::string, Entry> m_entries;
    };

    // [Audio] 日志节流器：15s 窗口，区分 (key, statusTag)，同错折叠并汇报 suppressed=N，错误码跳变或恢复重置后立即放行
    class AudioLogThrottler
    {
    public:
        static constexpr uint64_t kDefaultWindowMs = 15000u;

        struct Decision
        {
            bool shouldEmit{ false };
            uint64_t suppressedCount{ 0 };
        };

        explicit AudioLogThrottler(uint64_t windowMs = kDefaultWindowMs) noexcept
            : m_windowMs(windowMs)
        {
        }

        Decision ShouldLog(std::string const& key, std::string const& statusTag, uint64_t nowMs)
        {
            auto it = m_buckets.find(key);
            if (it == m_buckets.end())
            {
                m_buckets.emplace(key, Bucket{ statusTag, nowMs, 0u });
                return Decision{ true, 0u };
            }

            Bucket& bucket = it->second;
            if (bucket.statusTag != statusTag)
            {
                uint64_t const prevSuppressed = bucket.suppressedCount;
                bucket.statusTag = statusTag;
                bucket.lastEmitMs = nowMs;
                bucket.suppressedCount = 0u;
                return Decision{ true, prevSuppressed };
            }

            if (nowMs >= bucket.lastEmitMs && (nowMs - bucket.lastEmitMs) < m_windowMs)
            {
                ++bucket.suppressedCount;
                return Decision{ false, 0u };
            }

            uint64_t const suppressed = bucket.suppressedCount;
            bucket.lastEmitMs = nowMs;
            bucket.suppressedCount = 0u;
            return Decision{ true, suppressed };
        }

        void ResetKey(std::string const& key)
        {
            m_buckets.erase(key);
        }

        void ResetAll()
        {
            m_buckets.clear();
        }

    private:
        struct Bucket
        {
            std::string statusTag;
            uint64_t lastEmitMs{ 0 };
            uint64_t suppressedCount{ 0 };
        };

        uint64_t m_windowMs{ kDefaultWindowMs };
        std::map<std::string, Bucket> m_buckets;
    };

    // 异步路由世代合并 + 硬件音量脏写过滤辅助（线程安全，纯 C++20 可单测）
    class CoalescedRoutingCoordinator
    {
    public:
        struct HwVolumeRequest
        {
            int volume0To100{ 50 };
            bool muted{ false };

            bool operator==(HwVolumeRequest const&) const = default;
        };

        uint64_t SubmitRoutingUpdate() noexcept
        {
            uint64_t const gen = m_latestGeneration.fetch_add(1u, std::memory_order_acq_rel) + 1u;
            m_reconcilePending.store(true, std::memory_order_release);
            return gen;
        }

        std::optional<uint64_t> ConsumePendingGeneration() noexcept
        {
            if (!m_reconcilePending.exchange(false, std::memory_order_acq_rel))
            {
                return std::nullopt;
            }
            return m_latestGeneration.load(std::memory_order_acquire);
        }

        bool IsGenerationCurrent(uint64_t generation) const noexcept
        {
            return m_latestGeneration.load(std::memory_order_acquire) == generation;
        }

        uint64_t LatestGeneration() const noexcept
        {
            return m_latestGeneration.load(std::memory_order_acquire);
        }

        void ResetGenerations() noexcept
        {
            m_latestGeneration.store(0u, std::memory_order_release);
            m_reconcilePending.store(false, std::memory_order_release);
        }

        // 仅当目标 (volume, muted) 相对上次已知硬件状态发生变化时才入队待写；连续更新同端点以最新值覆盖合并
        bool EnqueueHardwareVolumeIfDirty(
            std::string const& platformUid,
            int volume0To100,
            bool muted)
        {
            if (platformUid.empty()) return false;
            HwVolumeRequest const req{ std::clamp(volume0To100, 0, 100), muted };
            std::lock_guard<std::mutex> lock(m_mutex);
            auto it = m_lastHardwareStateByUid.find(platformUid);
            if (it != m_lastHardwareStateByUid.end() && it->second == req)
            {
                return false;
            }
            m_lastHardwareStateByUid[platformUid] = req;
            m_pendingHwWritesByUid[platformUid] = req;
            return true;
        }

        // 无条件入队合并（用于直接写入路径，最新值覆盖旧值）
        void EnqueueHardwareVolume(
            std::string const& platformUid,
            int volume0To100,
            bool muted)
        {
            if (platformUid.empty()) return;
            HwVolumeRequest const req{ std::clamp(volume0To100, 0, 100), muted };
            std::lock_guard<std::mutex> lock(m_mutex);
            m_lastHardwareStateByUid[platformUid] = req;
            m_pendingHwWritesByUid[platformUid] = req;
        }

        void SeedObservedHardwareState(
            std::string const& platformUid,
            int volume0To100,
            bool muted)
        {
            if (platformUid.empty()) return;
            std::lock_guard<std::mutex> lock(m_mutex);
            m_lastHardwareStateByUid[platformUid] = HwVolumeRequest{ std::clamp(volume0To100, 0, 100), muted };
        }

        void InvalidateEndpoint(std::string const& platformUid)
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_lastHardwareStateByUid.erase(platformUid);
            m_pendingHwWritesByUid.erase(platformUid);
        }

        void ClearAllHardwareStates()
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_lastHardwareStateByUid.clear();
            m_pendingHwWritesByUid.clear();
        }

        std::map<std::string, HwVolumeRequest> TakePendingHardwareWrites()
        {
            std::map<std::string, HwVolumeRequest> out;
            std::lock_guard<std::mutex> lock(m_mutex);
            out.swap(m_pendingHwWritesByUid);
            return out;
        }

        bool HasPendingHardwareWrites() const
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            return !m_pendingHwWritesByUid.empty();
        }

    private:
        std::atomic<uint64_t> m_latestGeneration{ 0u };
        std::atomic<bool> m_reconcilePending{ false };
        mutable std::mutex m_mutex;
        std::map<std::string, HwVolumeRequest> m_lastHardwareStateByUid;
        std::map<std::string, HwVolumeRequest> m_pendingHwWritesByUid;
    };

    // 统一 [Audio] 日志前缀标准化（若未以 "[Audio]" 开头则自动补上 "[Audio] "）
    inline std::string NormalizeAudioLogMessage(std::string_view msg)
    {
        if (msg.size() >= 7u && msg.compare(0, 7u, "[Audio]") == 0)
        {
            return std::string(msg);
        }
        std::string out;
        out.reserve(8u + msg.size());
        out.append("[Audio] ");
        out.append(msg);
        return out;
    }

    // 轻量字符串变更去重辅助（用于路由拓扑变更与 0x45 订阅变更等 change-only 日志）
    class AudioChangeDedupHelper
    {
    public:
        bool ShouldEmit(std::string const& value)
        {
            if (m_hasLast && m_lastValue == value)
            {
                return false;
            }
            m_hasLast = true;
            m_lastValue = value;
            return true;
        }

        void Reset() noexcept
        {
            m_hasLast = false;
            m_lastValue.clear();
        }

        bool HasLast() const noexcept { return m_hasLast; }
        std::string const& LastValue() const noexcept { return m_lastValue; }

    private:
        bool m_hasLast{ false };
        std::string m_lastValue;
    };

    // WASAPI 100ns 硬件 QPC 捕获时间戳换算、合理性窗口校验与严格单调推进（纯 C++20 可单测）
    inline int64_t ResolveWasapiCaptureMonoUs(
        uint64_t qpcPos100ns,
        int64_t fallbackNowUs,
        int64_t lastCaptureMonoUs,
        uint32_t frames,
        uint32_t sampleRateHz = kDefaultSampleRateHz) noexcept
    {
        constexpr int64_t kMaxValidDriftUs = 500000LL; // 500 ms 合理窗口
        int64_t const frameDurationUs = (frames > 0u && sampleRateHz > 0u)
            ? static_cast<int64_t>(
                (static_cast<uint64_t>(frames) * 1000000ULL) / static_cast<uint64_t>(sampleRateHz))
            : 0LL;

        int64_t candidateUs = fallbackNowUs;
        if (qpcPos100ns != 0u)
        {
            int64_t const qpcMonoUs = static_cast<int64_t>(qpcPos100ns / 10ULL);
            int64_t const diffUs = (qpcMonoUs >= fallbackNowUs)
                ? (qpcMonoUs - fallbackNowUs)
                : (fallbackNowUs - qpcMonoUs);
            if (diffUs <= kMaxValidDriftUs)
            {
                candidateUs = qpcMonoUs;
            }
            else if (lastCaptureMonoUs > 0LL && frameDurationUs > 0LL)
            {
                int64_t const advancedUs = lastCaptureMonoUs + frameDurationUs;
                int64_t const advDiffUs = (advancedUs >= fallbackNowUs)
                    ? (advancedUs - fallbackNowUs)
                    : (fallbackNowUs - advancedUs);
                if (advDiffUs <= kMaxValidDriftUs)
                {
                    candidateUs = advancedUs;
                }
            }
        }
        else if (lastCaptureMonoUs > 0LL && frameDurationUs > 0LL)
        {
            int64_t const advancedUs = lastCaptureMonoUs + frameDurationUs;
            int64_t const advDiffUs = (advancedUs >= fallbackNowUs)
                ? (advancedUs - fallbackNowUs)
                : (fallbackNowUs - advancedUs);
            if (advDiffUs <= kMaxValidDriftUs && advancedUs > (fallbackNowUs - 20000LL))
            {
                candidateUs = advancedUs;
            }
        }

        // 防止同一次循环连续排空双包打完全相同或倒退的时间戳（保持严格单调推进）
        if (lastCaptureMonoUs > 0LL && candidateUs <= lastCaptureMonoUs)
        {
            int64_t const stepUs = (frameDurationUs > 0LL) ? frameDurationUs : 1LL;
            candidateUs = lastCaptureMonoUs + stepUs;
        }
        return candidateUs;
    }

    // 活跃期 30s 运行态遥测快照与格式化器（空闲零噪音，纯 C++20 可单测）
    struct AudioTelemetrySnapshot
    {
        bool isDirectBypass{ true };
        int silenceLevel{ 0 };
        uint16_t udpPort{ 0 };
        uint32_t activeRenderSlots{ 0 };
        uint64_t txPackets{ 0 };
        uint64_t rxPackets{ 0 };
        uint64_t txDtxHeartbeats{ 0 };
        uint64_t rxAuthDrops{ 0 };
        uint64_t rxUnknownPeerDrops{ 0 };
        uint64_t plcFrames{ 0 };
        uint64_t lateDrops{ 0 };
        double jitterMs{ 0.0 };
        uint64_t loopbackCallbacks{ 0 };
        uint64_t loopbackNonZeroCallbacks{ 0 };
        uint64_t renderUnderruns{ 0 };
        bool aecActive{ false };
        uint64_t txMicPackets{ 0 };
        uint64_t rxMicPackets{ 0 };
        uint64_t virtualMicNonZeroFrames{ 0 };
    };

    class AudioTelemetryHeartbeatFormatter
    {
    public:
        std::optional<std::string> FormatIfActive(AudioTelemetrySnapshot const& current)
        {
            auto const calcDelta = [](uint64_t cur, uint64_t prev) noexcept -> uint64_t {
                return (cur >= prev) ? (cur - prev) : cur;
            };

            uint64_t const deltaTx = calcDelta(current.txPackets, m_last.txPackets);
            uint64_t const deltaRx = calcDelta(current.rxPackets, m_last.rxPackets);
            uint64_t const deltaDtx = calcDelta(current.txDtxHeartbeats, m_last.txDtxHeartbeats);
            uint64_t const deltaAuthDrop = calcDelta(current.rxAuthDrops, m_last.rxAuthDrops);
            uint64_t const deltaUnknownDrop = calcDelta(current.rxUnknownPeerDrops, m_last.rxUnknownPeerDrops);
            uint64_t const deltaLateDrop = calcDelta(current.lateDrops, m_last.lateDrops);
            uint64_t const deltaTxMic = calcDelta(current.txMicPackets, m_last.txMicPackets);
            uint64_t const deltaRxMic = calcDelta(current.rxMicPackets, m_last.rxMicPackets);
            uint64_t const deltaVmicNonZero = calcDelta(current.virtualMicNonZeroFrames, m_last.virtualMicNonZeroFrames);

            m_last = current;

            if (current.isDirectBypass
                && current.activeRenderSlots == 0u
                && deltaTx == 0u
                && deltaRx == 0u
                && deltaDtx == 0u
                && deltaAuthDrop == 0u
                && deltaUnknownDrop == 0u
                && deltaLateDrop == 0u
                && deltaTxMic == 0u
                && deltaRxMic == 0u
                && deltaVmicNonZero == 0u)
            {
                return std::nullopt;
            }

            char jitterBuf[32]{};
            std::snprintf(jitterBuf, sizeof(jitterBuf), "%.2f", current.jitterMs);

            std::string out;
            out.reserve(352u);
            out.append("[Audio] telemetry 30s: mode=");
            out.append(current.isDirectBypass ? "bypass" : "managed");
            out.append(" silenceLv=");
            out.append(std::to_string(current.silenceLevel));
            out.append(" port=");
            out.append(std::to_string(current.udpPort));
            out.append(" sinks=");
            out.append(std::to_string(current.activeRenderSlots));
            out.append(" txPkt=");
            out.append(std::to_string(current.txPackets));
            out.append("(+");
            out.append(std::to_string(deltaTx));
            out.append(") rxPkt=");
            out.append(std::to_string(current.rxPackets));
            out.append("(+");
            out.append(std::to_string(deltaRx));
            out.append(") dtx=");
            out.append(std::to_string(current.txDtxHeartbeats));
            out.append(" authDrop=");
            out.append(std::to_string(current.rxAuthDrops));
            out.append(" unknownDrop=");
            out.append(std::to_string(current.rxUnknownPeerDrops));
            out.append(" plc=");
            out.append(std::to_string(current.plcFrames));
            out.append(" lateDrop=");
            out.append(std::to_string(current.lateDrops));
            out.append(" jitterMs=");
            out.append(jitterBuf);
            out.append(" loopbackNonZero=");
            out.append(std::to_string(current.loopbackNonZeroCallbacks));
            out.push_back('/');
            out.append(std::to_string(current.loopbackCallbacks));
            out.append(" renderUnderrun=");
            out.append(std::to_string(current.renderUnderruns));
            out.append(" aec=");
            out.append(current.aecActive ? "1" : "0");
            out.append(" micTx=");
            out.append(std::to_string(current.txMicPackets));
            out.append(" micRx=");
            out.append(std::to_string(current.rxMicPackets));
            out.append(" vmicNonZero=");
            out.append(std::to_string(current.virtualMicNonZeroFrames));
            return out;
        }

        void Reset() noexcept
        {
            m_last = AudioTelemetrySnapshot{};
        }

    private:
        AudioTelemetrySnapshot m_last{};
    };

    // =========================================================================
    // 5. AudioMixerEngine 回调契约与对外协调器接口（供 Wave 3 AppState 对接）
    // =========================================================================

    struct EngineCallbacks
    {
        // 本地输入/输出/虚拟麦目录发生初始化或热插拔变更
        std::function<void(AudioCatalogSyncPacket const&)> onLocalCatalogChanged;

        // 外部硬件音量/静音变化（物理旋钮 / 蓝牙耳机柄，已过滤 250ms 自身写回显）
        std::function<void(std::string const& endpointGlobalId, int volume0To100, bool muted)> onEndpointHardwareVolumeChanged;

        // 外部物理麦克风硬件输入音量/静音变化（eCapture IAudioEndpointVolume，已过滤 250ms 自身写回显，绝不污染 outputDevices）
        std::function<void(std::string const& endpointGlobalId, int volume0To100, bool muted)> onMicHardwareVolumeChanged;

        // 本地输出端点拔出/离线（isPersonalHeadphone == true 时触发防社死保护）
        std::function<void(std::string const& endpointGlobalId, bool isPersonalHeadphone)> onOutputDeviceDisconnected;

        // 第二级本机闭嘴：外接显示器 HDMI/DP 需通过 DDC (VCP 0x8D/0x62) 或 Redmi BLE MUTE 执行功放闭嘴
        std::function<void(std::string const& endpointGlobalId, std::string const& linkedDisplayKey, bool mute)> onDisplayHardwareMuteRequested;

        // 防社死默认扬声器紧急静音保护触发（如 DirectHardwareBypass 下拔掉耳机瞬间系统回退到内置扬声器）
        std::function<void(std::string const& fallbackEndpointGlobalId, bool muted)> onAntiEmbarrassmentMuteGuardTriggered;

        // 渲染端点连续失败 >= 5 次触发持久静音降级回退（通知 AppState 安全回退静音并同步对端，绝不解静音默认扬声器）
        std::function<void(std::string const& endpointGlobalId)> onOutputEndpointDegradedFallback;

        // 周期诊断遥测（活跃流期间每 5000ms 上报一次）
        std::function<void(AudioDiagnosticStatsPacket const&)> onDiagnosticsUpdated;

        // 收到未登记对端 shortId 的音频 UDP 包时触发（供 AppState 自愈补发 0x40 握手）
        std::function<void(uint32_t /*peerShortId*/)> onUnknownPeerUdpPacket;

        // 本机活跃输出最大量化硬件延迟（5ms 向上量化）变化时触发（供 AppState 重发 0x45 同步给对端）
        std::function<void(uint32_t /*quantizedMaxActiveHwLatencyUs*/)> onLocalActiveHwLatencyChanged;
    };

    struct LocalEndpointOsState
    {
        int volume0To100{ 50 };
        bool muted{ false };
    };

    struct PeerSessionTargetInfo
    {
        std::string peerIp;
        uint16_t peerUdpPort{ 0 };
        uint16_t subscribedUdpPort{ 0 };
    };

    class AudioMixerEngine
    {
    public:
        AudioMixerEngine();
        ~AudioMixerEngine();

        AudioMixerEngine(AudioMixerEngine const&) = delete;
        AudioMixerEngine& operator=(AudioMixerEngine const&) = delete;

        bool Start(
            std::string const& localHostId,
            std::string const& localHostShortName,
            EngineCallbacks callbacks);

        void Stop();

        // 设置本端在 0x40 AudioSessionHello 中通告的 128-bit 会话密钥（用于出站 MDA1 帧签名）
        void SetLocalSessionKey(std::array<uint8_t, kSessionKeyBytes> const& sessionKey16);

        void ApplyDesiredRouting(
            DistributedAudioMixerState const& state,
            std::vector<AudioEndpointDescriptor> const& peerEndpoints,
            std::map<std::string, AudioStreamSubscriptionPacket> const& subscriptions,
            bool autoSpeakerAecEnabled,
            bool isWiredLink,
            std::vector<AudioEndpointDescriptor> const& localOutputBindings = {},
            std::vector<std::string> const& blockDisplayHardwareMuteGlobalIds = {});

        // 系统睡眠唤醒通知：清空指数退避计数并异步触发目录重枚举与重协调
        void NotifySystemWake();

        // 零阻塞手动重扫本地物理与虚拟音频端点（如用户安装 VB-Cable 后点击「重新检测」）
        void TriggerCatalogRefresh();

        void ConfigurePeerSession(
            std::string const& peerHostId,
            uint32_t peerHostShortId,
            std::string const& peerIp,
            uint16_t peerUdpPort,
            std::array<uint8_t, kSessionKeyBytes> const& sessionKey16,
            std::string const& peerPublicHex = {}, bool syncClock = false);

        void UpdateMediaClock(std::string const& peerHostId, std::optional<int64_t> offsetUs);

        void UpdatePeerEndpoint(
            std::string const& peerHostId,
            std::string const& peerIp);

        void RemovePeerSession(std::string const& peerHostId);

        // 构造并签名 100 字节 MDA2 0xfe kind=1 主动打洞/保活探针帧（跨平台可单测）
        static bool BuildSignedMediaProbeFrame(
            MdMediaSession const* session,
            std::string const& localHostId,
            uint32_t localHostShortId,
            uint8_t osTier,
            std::array<uint8_t, 100>& outFrame);

        // 主动发送 MDA2 0xfe UDP 探针打洞、500ms 零收包自愈与 15s 保活心跳
        bool SendMediaProbeToPeer(std::string const& peerHostId);
        size_t SendMediaProbesToAllSecurePeers();
        void TriggerMediaProbeOnSubscription(std::string const& peerHostId);
        void ClearMediaProbeSubscriptionExpectation(std::string const& peerHostId = {});

        // 无锁查询本机活跃 WASAPI 输出最大量化硬件延迟（5ms 向上量化，无活跃输出为 0）
        uint32_t GetMaxActiveOutputHwLatencyUs() const noexcept;

        bool HasPeerSession(std::string const& peerHostId) const;

        std::optional<PeerSessionTargetInfo> GetPeerSessionTarget(std::string const& peerHostId) const;

        // 支持传入原始 platformUid 或完整 globalId ("<hostId>::<platformUid>")
        bool SetEndpointHardwareVolume(
            std::string const& endpointUid,
            int volume0To100,
            bool muted);

        // 防社死紧急保护：立即静音回退后的默认物理扬声器并持久化崩溃恢复项
        void EngageAntiEmbarrassmentMuteGuard();

        AudioCatalogSyncPacket GetLocalCatalog() const;
        std::map<std::string, LocalSpeakerHardwareHint> GetLocalOutputHardwareHints() const;
        std::string GetDefaultRenderPlatformUid() const;
        std::optional<LocalEndpointOsState> GetLocalOutputOsState(std::string const& endpointUid) const;
        std::optional<LocalEndpointOsState> GetLocalMicOsState(std::string const& endpointUid) const;
        AudioDiagnosticStatsPacket GetDiagnostics() const;
        AudioTelemetrySnapshot GetTelemetrySnapshot() const;
        uint16_t GetBoundUdpPort() const noexcept;
        bool IsAecCurrentlyActive() const noexcept;
        bool NeedsVirtualSinkHint() const noexcept;
        uint16_t GetActiveMicLevelPermille() const noexcept;
        bool IsLevel3VirtualBusUnavailableHint() const noexcept;
        bool HasVirtualMicSink() const noexcept;

        // 附加诊断与状态查询
        bool IsRunning() const noexcept;
        bool IsDirectHardwareBypass() const noexcept;
        bool IsDefaultOutputSoftwareLocalGainActive() const noexcept;
        LocalSilenceLevel CurrentSilenceLevel() const noexcept;

        // Phase 1 Rust Core (M7 零回声同步音频) 后端切换、声学偏移与 Log-Chirp 标定接口
        void SetAudioEngineBackend(AudioEngineBackend backend);
        AudioEngineBackend GetAudioEngineBackend() const noexcept;
        bool ReadRustSnapshotPod(MdCoreSnapshotPod& outPod) const noexcept;
        bool SetEndpointUserAcousticOffsetMs(std::string const& endpointId, double offsetMs);
        bool StartAcousticChirpCalibration(std::string const& endpointId);
        int PollAcousticChirpCalibration(double& outDelayMs, float& outSnrDb);

    private:
        struct Impl;
        std::unique_ptr<Impl> m_impl;
        bool m_leakImplOnShutdownTimeout{ false };
    };
} // namespace AudioMixer
