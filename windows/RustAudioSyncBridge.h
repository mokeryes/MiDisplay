#pragma once

// MiDisplay Phase 1 — Cross-platform C++17/C++20 header-only RAII bridge for core-rs (midisplay_core).
//
// Design invariants:
// 1. Header-only, zero extra DLLs or background processes, compatible with MSVC (/std:c++17 & /std:c++20 /W4)
//    and macOS/POSIX host unit tests (clang++ -std=c++20 -Wall -Wextra).
// 2. Real-time hot-path helpers (PushSysCaptureRt / PushMicCaptureRt / RenderMixRt) are strictly lock-free,
//    zero-allocation, zero-syscall, and zero-log.
// 3. Monotonic microsecond clock uses QueryPerformanceCounter (overflow-safe) on Win32 to share the exact
//    timebase as core-rs OsMonotonicClock, and std::chrono::steady_clock on non-Win32 host test builds.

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

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

namespace AudioMixer
{
    inline std::string MediaPeerPublicHex(std::vector<std::string> const& caps)
    {
        constexpr std::string_view prefix{ "mda2-aead-v1:" };
        for (auto const& cap : caps)
            if (cap.compare(0, prefix.size(), prefix) == 0) return cap.substr(prefix.size());
        return {};
    }

    inline constexpr uint64_t kCapAudioCodecOpus = (1ull << 8);

#ifndef MIDISPLAY_AUDIO_ENGINE_BACKEND_DEFINED
#define MIDISPLAY_AUDIO_ENGINE_BACKEND_DEFINED
    enum class AudioEngineBackend : uint8_t
    {
        Legacy = 0,
        RustSyncV3 = 1,
    };
#endif

    inline char const* AudioEngineBackendName(AudioEngineBackend backend) noexcept
    {
        return (backend == AudioEngineBackend::Legacy) ? "legacy" : "rust_sync_v3";
    }

    inline AudioEngineBackend ParseAudioEngineBackendValue(
        std::string_view raw,
        AudioEngineBackend fallback = AudioEngineBackend::RustSyncV3) noexcept
    {
        while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t' || raw.front() == '\r' || raw.front() == '\n'))
        {
            raw.remove_prefix(1u);
        }
        while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t' || raw.back() == '\r' || raw.back() == '\n'))
        {
            raw.remove_suffix(1u);
        }
        if (raw.empty())
        {
            return fallback;
        }

        auto equalsIgnoreCase = [](std::string_view a, std::string_view b) noexcept -> bool {
            if (a.size() != b.size()) return false;
            for (size_t i = 0; i < a.size(); ++i)
            {
                unsigned char ca = static_cast<unsigned char>(a[i]);
                unsigned char cb = static_cast<unsigned char>(b[i]);
                if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca - 'A' + 'a');
                if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb - 'A' + 'a');
                if (ca != cb) return false;
            }
            return true;
        };

        if (equalsIgnoreCase(raw, "legacy") || equalsIgnoreCase(raw, "v2") || equalsIgnoreCase(raw, "0"))
        {
            return AudioEngineBackend::Legacy;
        }
        if (equalsIgnoreCase(raw, "rust")
            || equalsIgnoreCase(raw, "rustsyncv3")
            || equalsIgnoreCase(raw, "rust_sync_v3")
            || equalsIgnoreCase(raw, "v3")
            || equalsIgnoreCase(raw, "1"))
        {
            return AudioEngineBackend::RustSyncV3;
        }
        return fallback;
    }

    inline AudioEngineBackend ResolveAudioEngineBackendFromEnv(
        AudioEngineBackend fallback = AudioEngineBackend::RustSyncV3) noexcept
    {
#ifdef _WIN32
        char buf[64]{};
        DWORD const len = ::GetEnvironmentVariableA("MIDISPLAY_AUDIO_BACKEND", buf, static_cast<DWORD>(sizeof(buf)));
        if (len == 0u || len >= sizeof(buf))
        {
            return fallback;
        }
        return ParseAudioEngineBackendValue(std::string_view(buf, static_cast<size_t>(len)), fallback);
#else
        char const* envVal = std::getenv("MIDISPLAY_AUDIO_BACKEND");
        if (envVal == nullptr || envVal[0] == '\0')
        {
            return fallback;
        }
        return ParseAudioEngineBackendValue(std::string_view(envVal), fallback);
#endif
    }

    inline bool ParseAudioOpusFallbackEnabledValue(
        std::string_view raw,
        bool fallback = true) noexcept
    {
        while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t' || raw.front() == '\r' || raw.front() == '\n'))
        {
            raw.remove_prefix(1u);
        }
        while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t' || raw.back() == '\r' || raw.back() == '\n'))
        {
            raw.remove_suffix(1u);
        }
        if (raw.empty())
        {
            return fallback;
        }

        auto equalsIgnoreCase = [](std::string_view a, std::string_view b) noexcept -> bool {
            if (a.size() != b.size()) return false;
            for (size_t i = 0; i < a.size(); ++i)
            {
                unsigned char ca = static_cast<unsigned char>(a[i]);
                unsigned char cb = static_cast<unsigned char>(b[i]);
                if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca - 'A' + 'a');
                if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb - 'A' + 'a');
                if (ca != cb) return false;
            }
            return true;
        };

        if (equalsIgnoreCase(raw, "0") || equalsIgnoreCase(raw, "false") || equalsIgnoreCase(raw, "off"))
        {
            return false;
        }
        if (equalsIgnoreCase(raw, "1") || equalsIgnoreCase(raw, "true") || equalsIgnoreCase(raw, "on"))
        {
            return true;
        }
        return fallback;
    }

    inline bool ResolveAudioOpusFallbackEnabled(bool fallback = true) noexcept
    {
#ifdef _WIN32
        char buf[64]{};
        DWORD const len = ::GetEnvironmentVariableA("MIDISPLAY_AUDIO_OPUS_FALLBACK", buf, static_cast<DWORD>(sizeof(buf)));
        if (len == 0u || len >= sizeof(buf))
        {
            return fallback;
        }
        return ParseAudioOpusFallbackEnabledValue(std::string_view(buf, static_cast<size_t>(len)), fallback);
#else
        char const* envVal = std::getenv("MIDISPLAY_AUDIO_OPUS_FALLBACK");
        if (envVal == nullptr || envVal[0] == '\0')
        {
            return fallback;
        }
        return ParseAudioOpusFallbackEnabledValue(std::string_view(envVal), fallback);
#endif
    }

    // Overflow-safe QPC ticks -> monotonic microseconds (matches core-rs OsMonotonicClock::raw_now_us).
    inline int64_t QpcTicksToMonoUs(int64_t ticks, int64_t freqHz) noexcept
    {
        if (freqHz <= 0)
        {
            return 0;
        }
        constexpr int64_t kUsPerSec = 1000000LL;
        constexpr int64_t kMaxSecs = INT64_MAX / kUsPerSec;
        int64_t const secs = ticks / freqHz;
        int64_t const rem = ticks % freqHz;
        if (secs >= kMaxSecs)
        {
            return INT64_MAX;
        }
        if (secs <= -kMaxSecs)
        {
            return INT64_MIN;
        }
        if (freqHz <= kMaxSecs)
        {
            return secs * kUsPerSec + (rem * kUsPerSec) / freqHz;
        }
        double const fracUs = (static_cast<double>(rem) * static_cast<double>(kUsPerSec)) / static_cast<double>(freqHz);
        return secs * kUsPerSec + static_cast<int64_t>(fracUs);
    }

    // RT-safe monotonic microseconds clock (zero heap allocation, zero lock).
    inline int64_t NowHostMonoUs() noexcept
    {
#ifdef _WIN32
        static int64_t const kQpcFreqHz = []() noexcept -> int64_t {
            LARGE_INTEGER freq{};
            if (::QueryPerformanceFrequency(&freq) != 0 && freq.QuadPart > 0)
            {
                return static_cast<int64_t>(freq.QuadPart);
            }
            return 1000000LL;
        }();
        LARGE_INTEGER counter{};
        ::QueryPerformanceCounter(&counter);
        return QpcTicksToMonoUs(static_cast<int64_t>(counter.QuadPart), kQpcFreqHz);
#else
        return static_cast<int64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count());
#endif
    }

    // Lock-free RT thread capture context (no mutex, no dynamic allocation).
    struct RustRtCaptureContext
    {
        const MdAudioCaptureRing* ring = nullptr;
        std::atomic<uint32_t> hwLatencyUs{ 0u };
    };

    // Lock-free RT thread render context (no mutex, no dynamic allocation).
    struct RustRtRenderContext
    {
        const MdAudioRenderContext* ctx = nullptr;
        uint32_t endpointSlot = 0u;
        std::atomic<uint32_t> hwLatencyUs{ 0u };
    };

    class RustAudioSyncBridge
    {
    public:
        static constexpr uint32_t kInvalidEndpointSlot = 0xFFFFFFFFu;
        static constexpr double kMaxUserOffsetMs = 250.0;

        RustAudioSyncBridge() noexcept = default;

        ~RustAudioSyncBridge() noexcept
        {
            Reset();
        }

        RustAudioSyncBridge(RustAudioSyncBridge const&) = delete;
        RustAudioSyncBridge& operator=(RustAudioSyncBridge const&) = delete;

        RustAudioSyncBridge(RustAudioSyncBridge&& other) noexcept
            : m_handle(other.m_handle)
            , m_renderCtx(other.m_renderCtx)
        {
            other.m_handle = nullptr;
            other.m_renderCtx = nullptr;
        }

        RustAudioSyncBridge& operator=(RustAudioSyncBridge&& other) noexcept
        {
            if (this != &other)
            {
                Reset();
                m_handle = other.m_handle;
                m_renderCtx = other.m_renderCtx;
                other.m_handle = nullptr;
                other.m_renderCtx = nullptr;
            }
            return *this;
        }

        void Reset() noexcept
        {
            if (m_handle != nullptr)
            {
                (void)md_core_shutdown(m_handle);
                md_core_destroy(m_handle);
                m_handle = nullptr;
            }
            m_renderCtx = nullptr;
        }

        bool IsValid() const noexcept { return m_handle != nullptr; }
        MdCoreRuntime* RawHandle() const noexcept { return m_handle; }
        const MdAudioRenderContext* RenderContext() const noexcept { return m_renderCtx; }

        MdStatus Create(
            std::string const& hostId,
            std::string const& hostName,
            std::string const& osTag = "windows",
            uint64_t capabilityFlags = 0u,
            std::string const& dataDir = {},
            uint16_t discoveryUdpPort = 0u,
            uint16_t controlTcpPort = 0u,
            uint16_t bulkTcpPort = 0u,
            uint16_t mediaUdpPort = 0u,
            MdCoreCallbacks callbacks = MdCoreCallbacks{}) noexcept
        {
            Reset();

            MdCoreConfig cfg{};
            cfg.abi_version = MD_CORE_ABI_VERSION;
            cfg.host_id_utf8 = hostId.empty() ? nullptr : hostId.c_str();
            cfg.host_name_utf8 = hostName.empty() ? nullptr : hostName.c_str();
            cfg.os_tag_utf8 = osTag.empty() ? "windows" : osTag.c_str();
            cfg.data_dir_utf8 = dataDir.empty() ? nullptr : dataDir.c_str();
            cfg.capability_flags = capabilityFlags;
            cfg.discovery_udp_port = discoveryUdpPort;
            cfg.control_tcp_port = controlTcpPort;
            cfg.bulk_tcp_port = bulkTcpPort;
            cfg.media_udp_port = mediaUdpPort;
            cfg.agent_auth_level = static_cast<uint8_t>(MD_AGENT_AUTH_OFF);

            MdCoreRuntime* created = nullptr;
            MdStatus const st = md_core_create(&cfg, callbacks, &created);
            if (st == MD_OK && created != nullptr)
            {
                m_handle = created;
            }
            return st;
        }

        MdStatus RegisterLocalEndpoint(
            uint32_t slot,
            bool isInput,
            uint32_t sampleRateHz,
            uint16_t channels,
            uint32_t initialHwLatencyUs,
            std::string const& globalId,
            const MdAudioCaptureRing** outCaptureRing = nullptr,
            const MdAudioRenderContext** outRenderCtx = nullptr) noexcept
        {
            if (m_handle == nullptr)
            {
                return MD_ERR_NOT_INITIALIZED;
            }
            const MdAudioCaptureRing* localRing = nullptr;
            const MdAudioRenderContext* localRenderCtx = nullptr;
            MdStatus const st = md_audio_register_local_endpoint(
                m_handle,
                slot,
                isInput ? 1u : 0u,
                sampleRateHz,
                channels,
                initialHwLatencyUs,
                globalId.empty() ? nullptr : globalId.c_str(),
                &localRing,
                &localRenderCtx);
            if (st == MD_OK)
            {
                if (localRenderCtx != nullptr)
                {
                    m_renderCtx = localRenderCtx;
                }
                if (outCaptureRing != nullptr)
                {
                    *outCaptureRing = localRing;
                }
                if (outRenderCtx != nullptr)
                {
                    *outRenderCtx = localRenderCtx;
                }
            }
            return st;
        }

        MdStatus UpdateEndpointLatency(uint32_t slot, uint32_t hwLatencyUs) noexcept
        {
            if (m_handle == nullptr)
            {
                return MD_ERR_NOT_INITIALIZED;
            }
            return md_audio_update_endpoint_latency(m_handle, slot, hwLatencyUs);
        }

        MdStatus ReleaseLocalEndpoint(uint32_t endpointSlot) noexcept
        {
            if (m_handle == nullptr)
            {
                return MD_ERR_NOT_INITIALIZED;
            }
            return md_audio_release_local_endpoint(m_handle, endpointSlot);
        }

        MdStatus ReadEndpointTelemetry(
            uint32_t endpointSlot,
            MdAudioEndpointTelemetry& out) const noexcept
        {
            out = MdAudioEndpointTelemetry{};
            if (m_handle == nullptr)
            {
                return MD_ERR_NOT_INITIALIZED;
            }
            return md_audio_read_endpoint_telemetry(m_handle, endpointSlot, &out);
        }

        MdStatus SetEndpointUserOffsetUs(uint32_t slot, int32_t offsetUs) noexcept
        {
            if (m_handle == nullptr)
            {
                return MD_ERR_NOT_INITIALIZED;
            }
            return md_audio_set_endpoint_user_offset_us(m_handle, slot, offsetUs);
        }

        MdStatus SetEndpointUserOffsetMs(uint32_t slot, double offsetMs) noexcept
        {
            if (m_handle == nullptr)
            {
                return MD_ERR_NOT_INITIALIZED;
            }
            double const clampedMs = std::isfinite(offsetMs)
                ? std::clamp(offsetMs, -kMaxUserOffsetMs, kMaxUserOffsetMs)
                : 0.0;
            int32_t const offsetUs = static_cast<int32_t>(std::llround(clampedMs * 1000.0));
            return md_audio_set_endpoint_user_offset_us(m_handle, slot, offsetUs);
        }

        MdStatus SetRouteGain(
            uint32_t sourceHostShortId,
            uint32_t endpointSlot,
            uint8_t hostVolPct,
            bool hostMuted,
            uint8_t outVolPct,
            bool outMuted,
            bool hwVolControlled) noexcept
        {
            if (m_handle == nullptr)
            {
                return MD_ERR_NOT_INITIALIZED;
            }
            return md_audio_set_route_gain(
                m_handle,
                sourceHostShortId,
                endpointSlot,
                hostVolPct,
                hostMuted ? 1u : 0u,
                outVolPct,
                outMuted ? 1u : 0u,
                hwVolControlled ? 1u : 0u);
        }

        MdStatus SetSyncGroup(
            uint32_t activeOutputCount,
            uint32_t maxRemoteBudgetUs,
            bool isWifi) noexcept
        {
            if (m_handle == nullptr)
            {
                return MD_ERR_NOT_INITIALIZED;
            }
            return md_audio_set_sync_group(
                m_handle,
                activeOutputCount,
                maxRemoteBudgetUs,
                isWifi ? 1u : 0u);
        }

        // =====================================================================
        // Real-time lock-free hot-path static inline helpers
        // (Zero mutex, zero heap allocation, zero syscalls, zero logging)
        // =====================================================================

        static inline uint32_t PushSysCaptureRt(
            const MdAudioCaptureRing* ring,
            const float* interleavedLr,
            uint32_t frames,
            int64_t hostMonoUs) noexcept
        {
            if (ring == nullptr || interleavedLr == nullptr || frames == 0u)
            {
                return 0u;
            }
            return md_audio_push_sys_capture_f32(ring, interleavedLr, frames, hostMonoUs);
        }

        static inline uint32_t PushMicCaptureRt(
            const MdAudioCaptureRing* ring,
            const float* interleavedMono,
            uint32_t frames,
            int64_t hostMonoUs) noexcept
        {
            if (ring == nullptr || interleavedMono == nullptr || frames == 0u)
            {
                return 0u;
            }
            return md_audio_push_mic_capture_f32(ring, interleavedMono, frames, hostMonoUs);
        }

        static inline MdRenderResult RenderMixRt(
            const MdAudioRenderContext* ctx,
            uint32_t endpointSlot,
            float* outInterleavedLr,
            uint32_t frames,
            int64_t dacOutputMonoUs) noexcept
        {
            if (ctx == nullptr || outInterleavedLr == nullptr || frames == 0u)
            {
                return MdRenderResult{};
            }
            return md_audio_render_mix_f32(ctx, endpointSlot, outInterleavedLr, frames, dacOutputMonoUs);
        }

        // =====================================================================
        // Non-RT pump / network / calibration / unified clock / crypto helpers
        // =====================================================================

        MdStatus PumpLocalCapture(
            uint32_t sourceSlot,
            uint32_t localRenderSlot,
            uint8_t* outMda2Buf,
            size_t outMda2Cap,
            size_t* outMda2Len) noexcept
        {
            if (m_handle == nullptr)
            {
                if (outMda2Len != nullptr) *outMda2Len = 0u;
                return MD_ERR_NOT_INITIALIZED;
            }
            return md_audio_pump_local_capture(
                m_handle,
                sourceSlot,
                localRenderSlot,
                outMda2Buf,
                outMda2Cap,
                outMda2Len);
        }

        MdStatus PumpLocalCaptureFanout(
            uint32_t sourceSlot,
            uint32_t localRenderSlotMask,
            uint8_t* outMda2Buf,
            size_t outMda2Cap,
            size_t* outMda2Len) noexcept
        {
            if (m_handle == nullptr)
            {
                if (outMda2Len != nullptr) *outMda2Len = 0u;
                return MD_ERR_NOT_INITIALIZED;
            }
            return md_audio_pump_local_capture_fanout(
                m_handle,
                sourceSlot,
                localRenderSlotMask,
                outMda2Buf,
                outMda2Cap,
                outMda2Len);
        }

        MdStatus PumpLocalCapturePacketsFanout(
            uint32_t sourceSlot,
            uint32_t localRenderSlotMask,
            uint8_t* outMda2Buf,
            size_t outMda2Cap,
            uint16_t* outPacketLens,
            size_t maxPackets,
            size_t* outPacketCount,
            size_t* outTotalBytes) noexcept
        {
            if (m_handle == nullptr)
            {
                if (outPacketCount != nullptr) *outPacketCount = 0u;
                if (outTotalBytes != nullptr) *outTotalBytes = 0u;
                return MD_ERR_NOT_INITIALIZED;
            }
            return md_audio_pump_local_capture_packets_fanout(
                m_handle,
                sourceSlot,
                localRenderSlotMask,
                outMda2Buf,
                outMda2Cap,
                outPacketLens,
                maxPackets,
                outPacketCount,
                outTotalBytes);
        }

        MdStatus SetOpusFallbackEnabled(bool enabled) noexcept
        {
            if (m_handle == nullptr)
            {
                return MD_ERR_NOT_INITIALIZED;
            }
            return md_audio_set_opus_fallback_enabled(m_handle, enabled ? 1u : 0u);
        }

        MdStatus ReportPeerNetFeedback(
            uint32_t sourceSlot,
            bool peerCapOpus,
            uint32_t lossPermille,
            uint32_t jitterUs,
            int64_t nowMonoUs,
            uint8_t* outActiveCodec = nullptr) noexcept
        {
            if (m_handle == nullptr)
            {
                return MD_ERR_NOT_INITIALIZED;
            }
            return md_audio_report_peer_net_feedback(
                m_handle,
                sourceSlot,
                peerCapOpus ? 1u : 0u,
                lossPermille,
                jitterUs,
                nowMonoUs,
                outActiveCodec);
        }

        MdStatus PumpLocalCapturePackets(
            uint32_t sourceSlot,
            uint32_t localRenderSlot,
            uint8_t* outMda2Buf,
            size_t outMda2Cap,
            uint16_t* outPacketLens,
            size_t maxPackets,
            size_t* outPacketCount,
            size_t* outTotalBytes) noexcept
        {
            if (m_handle == nullptr)
            {
                if (outPacketCount != nullptr) *outPacketCount = 0u;
                if (outTotalBytes != nullptr) *outTotalBytes = 0u;
                return MD_ERR_NOT_INITIALIZED;
            }
            return md_audio_pump_local_capture_packets(
                m_handle,
                sourceSlot,
                localRenderSlot,
                outMda2Buf,
                outMda2Cap,
                outPacketLens,
                maxPackets,
                outPacketCount,
                outTotalBytes);
        }

        MdStatus IngestRemotePacket(
            uint32_t renderSlot,
            const uint8_t* packetPtr,
            size_t packetLen,
            int64_t nowMonoUs) noexcept
        {
            if (m_handle == nullptr)
            {
                return MD_ERR_NOT_INITIALIZED;
            }
            return md_audio_ingest_remote_packet(m_handle, renderSlot, packetPtr, packetLen, nowMonoUs);
        }

        /// Splits concatenated `MDA2` datagrams emitted by `PumpLocalCapture` (supporting both
        /// fixed-length `PCM16LE` and single-datagram variable-length `Opus` `codec_id == 1`,
        /// matching macOS `RustAudioSyncRuntime.splitMda2Datagrams`).
        template <typename Callback>
        static size_t ForEachMda2Datagram(
            const uint8_t* buffer,
            size_t length,
            Callback&& onPacket)
        {
            if (buffer == nullptr || length < 40u)
            {
                return 0u;
            }
            size_t count = 0u;
            size_t offset = 0u;
            while (offset + 40u <= length)
            {
                if (buffer[offset] != 0x4Du || buffer[offset + 1u] != 0x44u
                    || buffer[offset + 2u] != 0x41u || buffer[offset + 3u] != 0x32u)
                {
                    break;
                }
                uint8_t const vfc = buffer[offset + 4u];
                bool const isDtx = ((vfc >> 5u) & 0x01u) != 0u;
                size_t const channels = static_cast<size_t>((vfc >> 2u) & 0x03u);
                uint8_t const codecId = vfc & 0x03u;
                if (codecId == 1u)
                {
                    size_t const packetLen = isDtx ? 40u : (length - offset);
                    if (offset + packetLen > length)
                    {
                        break;
                    }
                    onPacket(buffer + offset, packetLen);
                    offset += packetLen;
                    ++count;
                    if (!isDtx)
                    {
                        break;
                    }
                }
                else if (codecId == 0u)
                {
                    size_t const frameSamples = (static_cast<size_t>(buffer[offset + 6u]) << 8u)
                        | static_cast<size_t>(buffer[offset + 7u]);
                    size_t const payloadLen = isDtx
                        ? 0u
                        : (frameSamples * (channels > 0u ? channels : 1u) * 2u);
                    size_t const packetLen = 40u + payloadLen;
                    if (offset + packetLen > length)
                    {
                        break;
                    }
                    onPacket(buffer + offset, packetLen);
                    offset += packetLen;
                    ++count;
                }
                else
                {
                    break;
                }
            }
            return count;
        }

        MdStatus StartChirpCalibration(uint32_t renderSlot) noexcept
        {
            if (m_handle == nullptr)
            {
                return MD_ERR_NOT_INITIALIZED;
            }
            return md_audio_start_chirp_calibration(m_handle, renderSlot);
        }

        MdStatus FeedCalibrationCapture(
            const float* samplesMonoF32,
            uint32_t frames,
            int64_t captureMonoUs) noexcept
        {
            if (m_handle == nullptr)
            {
                return MD_ERR_NOT_INITIALIZED;
            }
            return md_audio_feed_calibration_capture(m_handle, samplesMonoF32, frames, captureMonoUs);
        }

        int32_t PollCalibrationResult(int32_t* outDelayUs, float* outSnrDb) noexcept
        {
            if (m_handle == nullptr)
            {
                return -1;
            }
            return md_audio_poll_calibration_result(m_handle, outDelayUs, outSnrDb);
        }

        MdStatus NowUnifiedUs(int64_t* outUnifiedUs, uint32_t* outUncertaintyUs = nullptr) noexcept
        {
            if (m_handle == nullptr)
            {
                return MD_ERR_NOT_INITIALIZED;
            }
            return md_clock_now_unified_us(m_handle, outUnifiedUs, outUncertaintyUs);
        }

        MdStatus FeedClockProbe(
            int64_t t1Us,
            int64_t t2Us,
            int64_t t3Us,
            int64_t t4Us,
            int64_t nowMonoUs) noexcept
        {
            if (m_handle == nullptr)
            {
                return MD_ERR_NOT_INITIALIZED;
            }
            return md_clock_feed_probe(m_handle, t1Us, t2Us, t3Us, t4Us, nowMonoUs);
        }

        MdStatus EncodeMdc1Probe(
            uint32_t dstHostShortId,
            int64_t t1Us,
            int64_t t2Us,
            int64_t t3Us,
            const uint8_t* hmacKeyPtr,
            size_t hmacKeyLen,
            uint8_t* outBuf37) noexcept
        {
            if (m_handle == nullptr)
            {
                return MD_ERR_NOT_INITIALIZED;
            }
            return md_clock_encode_mdc1_probe(
                m_handle,
                dstHostShortId,
                t1Us,
                t2Us,
                t3Us,
                hmacKeyPtr,
                hmacKeyLen,
                outBuf37);
        }

        MdStatus ReadSnapshotPod(MdCoreSnapshotPod* outPod) const noexcept
        {
            if (m_handle == nullptr)
            {
                return MD_ERR_NOT_INITIALIZED;
            }
            return md_core_read_snapshot_pod(m_handle, outPod);
        }

        static inline MdStatus ComputeLegacyMda1Tag64(
            const uint8_t* keyPtr,
            size_t keyLen,
            const uint8_t* hdr24Ptr,
            const uint8_t* payloadPtr,
            size_t payloadLen,
            uint8_t* outTag8) noexcept
        {
            return md_crypto_compute_mda1_tag64(keyPtr, keyLen, hdr24Ptr, payloadPtr, payloadLen, outTag8);
        }

        static inline bool IsBundledAec3Enabled() noexcept
        {
            return md_audio_bundled_aec3_enabled() != 0u;
        }

        static inline bool IsBundledOpusEnabled() noexcept
        {
            return md_audio_bundled_opus_enabled() != 0u;
        }

    private:
        MdCoreRuntime* m_handle{ nullptr };
        const MdAudioRenderContext* m_renderCtx{ nullptr };
    };
} // namespace AudioMixer
