// MiDisplay 跨设备三栏音频混合器 — Windows WASAPI / Process Loopback / WebRTC AEC3 / UDP 49530 实时音频引擎实现。
// 编译规范：
// - Windows: MSVC /std:c++20 /W4 零警告（MonitorSwitch.vcxproj 中 PrecompiledHeader=NotUsing）
// - macOS/POSIX 宿主机: clang++ -std=c++20 -Wall -Wextra 零警告编译（#ifdef _WIN32 条件隔离 Win32 API）

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

// 严格遵守 Winsock2 头文件顺序：winsock2.h 必须在 windows.h 及任何项目头文件之前
#include <winsock2.h>
#include <ws2tcpip.h>
#include <ws2ipdef.h>
#include <windows.h>
#include <objbase.h>
#include <mmreg.h>
#include <mmdeviceapi.h>
#include <devicetopology.h>
#include <audioclient.h>
#include <audiopolicy.h>
#include <audioclientactivationparams.h>
#include <endpointvolume.h>
#include <avrt.h>
#include <timeapi.h>
#include <functiondiscoverykeys_devpkey.h>

#ifdef _MSC_VER
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "mmdevapi.lib")
#pragma comment(lib, "avrt.lib")
#pragma comment(lib, "winmm.lib")
#endif

#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif

#ifndef VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK
#define VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK L"VAD\\Process_Loopback"
#endif

#endif // _WIN32

#include "AudioMixerEngine.h"
#include "Config.h"
#include "RustAudioSyncBridge.h"
#include "RustSynergyBridge.h"
#include "midisplay_aec3.h"

#ifdef _WIN32
#include "AppLogger.h"
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace AudioMixer
{
    namespace
    {
        constexpr size_t kMaxActiveRenderers = 8;
        constexpr size_t kMaxRenderSources = 8; // 槽位 0 固定为本机 Loopback，1..7 为对端主机
        [[maybe_unused]] constexpr uint32_t kRustSysCaptureSlot = 0u;
        [[maybe_unused]] constexpr uint32_t kRustMicCaptureSlot = 1u;
        [[maybe_unused]] constexpr uint32_t kRustRenderSlotBase = 2u;
        static_assert(
            kRustRenderSlotBase + kMaxActiveRenderers <= MD_MAX_AUDIO_ENDPOINTS,
            "Rust audio endpoint slots must fit within MD_MAX_AUDIO_ENDPOINTS");
        constexpr size_t kAecFrameSamples = 480;
        constexpr size_t kAecCrossfadeSamples = 720; // 15 ms @ 48 kHz
        constexpr uint64_t kAecIdleReleaseMs = 30000u;
        [[maybe_unused]] constexpr uint16_t kUdpPortScanSpan = 16u;
        [[maybe_unused]] constexpr uint64_t kDiagnosticIntervalMs = 5000u;
        [[maybe_unused]] constexpr uint64_t kTelemetryHeartbeatIntervalMs = 30000u;
        constexpr size_t kRingCapacityFrames = 4096;

        template <typename Fn>
        [[maybe_unused]] void ForEachMda2Packet(uint8_t const* buf, size_t len, Fn&& fn) noexcept
        {
            if (buf == nullptr || len < 40u)
            {
                return;
            }
            size_t offset = 0u;
            while (offset + 40u <= len)
            {
                uint8_t const* pkt = buf + offset;
                if (pkt[0] != 'M' || pkt[1] != 'D' || pkt[2] != 'A' || pkt[3] != '2')
                {
                    break;
                }
                uint8_t const vf = pkt[4];
                bool const isDtx = ((vf >> 5) & 0x01u) != 0u;
                uint8_t const channels = static_cast<uint8_t>((vf >> 2) & 0x03u);
                if (channels != 1u && channels != 2u)
                {
                    break;
                }
                uint16_t const frameSamples = PeerProtocol::ReadBe16(pkt + 6);
                size_t const payloadBytes = isDtx
                    ? 0u
                    : (static_cast<size_t>(frameSamples) * static_cast<size_t>(channels) * 2u);
                size_t const pktLen = 40u + payloadBytes;
                if (offset + pktLen > len)
                {
                    break;
                }
                fn(pkt, pktLen);
                offset += pktLen;
            }
        }

        uint64_t SteadyNowMs() noexcept
        {
            return static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count());
        }

        [[maybe_unused]] uint64_t SteadyNowUs() noexcept
        {
            return static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count());
        }

        std::string StripHostPrefix(std::string_view endpointUid, std::string_view localHostId)
        {
            if (!localHostId.empty()
                && endpointUid.size() > localHostId.size() + 2u
                && endpointUid.compare(0, localHostId.size(), localHostId) == 0
                && endpointUid[localHostId.size()] == ':'
                && endpointUid[localHostId.size() + 1u] == ':')
            {
                return std::string(endpointUid.substr(localHostId.size() + 2u));
            }
            return std::string(endpointUid);
        }

        // 零堆分配 MDA1 UDP 帧编码（用于 200 pkt/s 实时发送线程）
        [[maybe_unused]] size_t EncodeUdpFrameStack(
            AudioUdpFrameHeader const& hdr,
            uint8_t const* payload,
            size_t payloadLen,
            std::array<uint8_t, kSessionKeyBytes> const& sessionKey,
            uint8_t* outWire,
            size_t outCapacity) noexcept
        {
            size_t const totalLen = kUdpHeaderBytes + payloadLen;
            if (!outWire || totalLen > outCapacity || totalLen > kMaxUnfragmentedUdpBytes)
            {
                return 0;
            }

            std::memcpy(outWire + 0, PeerProtocol::kAudioMediaMagic.data(), 4);
            outWire[4] = PackVersionFlags(hdr);
            outWire[5] = static_cast<uint8_t>(hdr.streamKind);
            PeerProtocol::WriteBe16(outWire + 6, hdr.frameSamples);
            PeerProtocol::WriteBe32(outWire + 8, hdr.sourceHostShortId);
            PeerProtocol::WriteBe32(outWire + 12, hdr.seq);
            PeerProtocol::WriteBe64(outWire + 16, hdr.captureMonotonicUs);

            if (payloadLen > 0 && payload != nullptr)
            {
                std::memcpy(outWire + kUdpHeaderBytes, payload, payloadLen);
            }

            std::array<uint8_t, kMaxUnfragmentedUdpBytes> macBuf{};
            std::memcpy(macBuf.data(), outWire, 24);
            if (payloadLen > 0 && payload != nullptr)
            {
                std::memcpy(macBuf.data() + 24, payload, payloadLen);
            }
            auto const digest = PeerProtocol::HmacSha256(
                sessionKey.data(), sessionKey.size(),
                macBuf.data(), 24u + payloadLen);
            std::memcpy(outWire + 24, digest.data(), 8);
            return totalLen;
        }

        // 零堆分配 MDA1 UDP 帧鉴权解码（用于实时接收线程）
        [[maybe_unused]] bool DecodeUdpFrameInPlace(
            uint8_t const* data,
            size_t len,
            std::array<uint8_t, kSessionKeyBytes> const& sessionKey,
            AudioUdpFrameHeader& outHdr,
            uint8_t const*& outPayload,
            size_t& outPayloadLen) noexcept
        {
            if (!data || len < kUdpHeaderBytes || len > kMaxUnfragmentedUdpBytes)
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
            std::array<uint8_t, kMaxUnfragmentedUdpBytes> macBuf{};
            std::memcpy(macBuf.data(), data, 24);
            if (payloadLen > 0)
            {
                std::memcpy(macBuf.data() + 24, data + kUdpHeaderBytes, payloadLen);
            }
            auto const expected = PeerProtocol::HmacSha256(
                sessionKey.data(), sessionKey.size(),
                macBuf.data(), 24u + payloadLen);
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

            outPayload = (payloadLen > 0) ? (data + kUdpHeaderBytes) : nullptr;
            outPayloadLen = payloadLen;
            return true;
        }

        [[maybe_unused]] void FloatToPcm16LeInPlace(float const* samples, size_t count, uint8_t* outBytes) noexcept
        {
            for (size_t i = 0; i < count; ++i)
            {
                float const clamped = std::clamp(samples[i], -1.0f, 1.0f);
                float const scaled = (clamped >= 0.0f) ? (clamped * 32767.0f) : (clamped * 32768.0f);
                int const rounded = std::clamp(static_cast<int>(std::lround(scaled)), -32768, 32767);
                uint16_t const u = static_cast<uint16_t>(static_cast<int16_t>(rounded));
                outBytes[i * 2u + 0u] = static_cast<uint8_t>(u & 0xFFu);
                outBytes[i * 2u + 1u] = static_cast<uint8_t>((u >> 8) & 0xFFu);
            }
        }

        // 懒加载 + 15ms 交叉淡入淡出 + 30s 空闲自动释放的 WebRTC AEC3 处理器（双端共用，保证空闲内存 < 4 MiB）
        class LazyAec3Processor
        {
        public:
            ~LazyAec3Processor() noexcept
            {
                DestroyHandle();
            }

            void DestroyHandle() noexcept
            {
                if (m_handle != nullptr)
                {
                    md_aec3_destroy(m_handle);
                    m_handle = nullptr;
                }
                m_wetMix = 0.0f;
                m_active.store(false, std::memory_order_release);
            }

            void Process10msBlock(
                float* capture480,
                float const* renderRef480,
                bool aecWanted,
                int streamDelayMs,
                uint64_t nowMs) noexcept
            {
                if (!capture480)
                {
                    return;
                }

                if (aecWanted)
                {
                    if (m_handle == nullptr)
                    {
                        m_handle = md_aec3_create(static_cast<int>(kDefaultSampleRateHz), 1, 1);
                        if (m_handle != nullptr)
                        {
                            md_aec3_set_stream_delay_ms(m_handle, std::clamp(streamDelayMs, 0, 500));
                        }
                    }
                    m_lastActiveMs = nowMs;
                }

                if (m_handle == nullptr)
                {
                    m_active.store(false, std::memory_order_release);
                    return;
                }

                bool const needProcessing = aecWanted || (m_wetMix > 0.0f);
                if (needProcessing)
                {
                    std::array<float, kAecFrameSamples> rawCopy{};
                    std::memcpy(rawCopy.data(), capture480, kAecFrameSamples * sizeof(float));

                    bool saturated = false;
                    for (size_t i = 0; i < kAecFrameSamples; ++i)
                    {
                        if (std::fabs(capture480[i]) >= 0.995f)
                        {
                            saturated = true;
                            break;
                        }
                    }

                    std::array<float, kAecFrameSamples> zeroRef{};
                    float const* refPtr = renderRef480 ? renderRef480 : zeroRef.data();
                    md_aec3_set_stream_delay_ms(m_handle, std::clamp(streamDelayMs, 0, 500));
                    md_aec3_analyze_render(m_handle, refPtr);
                    md_aec3_process_capture(m_handle, capture480, saturated ? 1 : 0);

                    constexpr float kStep = 1.0f / static_cast<float>(kAecCrossfadeSamples);
                    if (aecWanted)
                    {
                        if (m_wetMix < 1.0f)
                        {
                            for (size_t i = 0; i < kAecFrameSamples; ++i)
                            {
                                m_wetMix = std::min(1.0f, m_wetMix + kStep);
                                capture480[i] = rawCopy[i] * (1.0f - m_wetMix) + capture480[i] * m_wetMix;
                            }
                        }
                    }
                    else
                    {
                        for (size_t i = 0; i < kAecFrameSamples; ++i)
                        {
                            m_wetMix = std::max(0.0f, m_wetMix - kStep);
                            capture480[i] = rawCopy[i] * (1.0f - m_wetMix) + capture480[i] * m_wetMix;
                        }
                    }

                    ++m_metricTick;
                    if ((m_metricTick & 0x0Fu) == 0u)
                    {
                        int estDelay = 0;
                        float estErle = 0.0f;
                        md_aec3_get_metrics(m_handle, &estDelay, &estErle);
                        m_lastDelayMs.store(estDelay, std::memory_order_relaxed);
                        m_lastErleDb.store(estErle, std::memory_order_relaxed);
                    }

                    m_active.store(aecWanted || m_wetMix > 0.0f, std::memory_order_release);
                    return;
                }

                // 停用超过 30 秒自动销毁实例释放 ~1.4 MiB 内存
                m_active.store(false, std::memory_order_release);
                if (nowMs >= m_lastActiveMs && (nowMs - m_lastActiveMs) >= kAecIdleReleaseMs)
                {
                    DestroyHandle();
                }
            }

            bool IsActive() const noexcept { return m_active.load(std::memory_order_acquire); }
            int EstimatedDelayMs() const noexcept { return m_lastDelayMs.load(std::memory_order_relaxed); }
            float EstimatedErleDb() const noexcept { return m_lastErleDb.load(std::memory_order_relaxed); }

        private:
            MdAec3Handle* m_handle{ nullptr };
            float m_wetMix{ 0.0f };
            uint64_t m_lastActiveMs{ 0 };
            uint32_t m_metricTick{ 0 };
            std::atomic<bool> m_active{ false };
            std::atomic<int> m_lastDelayMs{ 0 };
            std::atomic<float> m_lastErleDb{ 0.0f };
        };

#ifdef _WIN32

        // 内联 PROPERTYKEY 与 GUID 常量，避免依赖 INITGUID 或额外链接库引发 LNK2001/LNK2005
        inline constexpr PROPERTYKEY kPkeyAudioEndpointFormFactor = {
            { 0x1da5d803, 0xd492, 0x4edd, { 0x8c, 0x23, 0xe0, 0xc0, 0xff, 0xee, 0x7f, 0x0e } },
            0
        };

        inline constexpr PROPERTYKEY kPkeyDeviceFriendlyName = {
            { 0xa45c254e, 0xdf1c, 0x4efd, { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 } },
            14
        };

        inline constexpr PROPERTYKEY kPkeyDeviceContainerId = {
            { 0x8c7ed206, 0x3f8a, 0x4827, { 0xb3, 0xab, 0xae, 0x9e, 0x1f, 0xae, 0xfc, 0x6c } },
            2
        };

        inline constexpr PROPERTYKEY kPkeyDeviceDeviceDesc = {
            { 0xa45c254e, 0xdf1c, 0x4efd, { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 } },
            2
        };

        inline constexpr PROPERTYKEY kPkeyDeviceInterfaceFriendlyName = {
            { 0x026e516e, 0xb814, 0x414b, { 0x83, 0xcd, 0x85, 0x6d, 0x6f, 0xef, 0x48, 0x22 } },
            2
        };

        inline constexpr PROPERTYKEY kPkeyDeviceInstanceId = {
            { 0x78c34fc8, 0x104a, 0x4aca, { 0x9e, 0xa4, 0x52, 0x4d, 0x52, 0x99, 0x6e, 0x57 } },
            256
        };

        inline std::string FormatGuidNormalizedWin32(GUID const& g)
        {
            char buf[40]{};
            std::snprintf(
                buf,
                sizeof(buf),
                "%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                static_cast<unsigned long>(g.Data1),
                static_cast<unsigned int>(g.Data2),
                static_cast<unsigned int>(g.Data3),
                static_cast<unsigned int>(g.Data4[0]),
                static_cast<unsigned int>(g.Data4[1]),
                static_cast<unsigned int>(g.Data4[2]),
                static_cast<unsigned int>(g.Data4[3]),
                static_cast<unsigned int>(g.Data4[4]),
                static_cast<unsigned int>(g.Data4[5]),
                static_cast<unsigned int>(g.Data4[6]),
                static_cast<unsigned int>(g.Data4[7]));
            return NormalizeContainerIdUtf8(buf);
        }

        inline constexpr GUID kSubtypeIeeeFloat = {
            0x00000003u, 0x0000u, 0x0010u, { 0x80u, 0x00u, 0x00u, 0xaau, 0x00u, 0x38u, 0x9bu, 0x71u }
        };

        inline constexpr GUID kSubtypePcm = {
            0x00000001u, 0x0000u, 0x0010u, { 0x80u, 0x00u, 0x00u, 0xaau, 0x00u, 0x38u, 0x9bu, 0x71u }
        };

        // MiDisplay 默认输出非本进程音频会话临时静音专用事件上下文 GUID
        inline constexpr GUID kMiDisplaySessionMuteEventContext = {
            0x7a4e91c3u, 0x5b28u, 0x4d6fu, { 0x91u, 0x3au, 0xc8u, 0x0du, 0x42u, 0x19u, 0xe7u, 0x54u }
        };

        // MiDisplay 定向渲染流专用 WASAPI AudioSessionGuid（隔离 --ui 子进程与历史默认会话，杜绝自静音）
        inline constexpr GUID kMiDisplayRenderAudioSessionGuid = {
            0x9b3a1e44u, 0x7f2cu, 0x4e18u, { 0xb8u, 0x62u, 0x6du, 0x4eu, 0x5fu, 0x9au, 0x21u, 0xc0u }
        };

        std::wstring GetCurrentExecutableBasenameW()
        {
            wchar_t pathBuf[MAX_PATH * 2]{};
            DWORD const len = ::GetModuleFileNameW(nullptr, pathBuf, static_cast<DWORD>(std::size(pathBuf) - 1u));
            if (len == 0u || len >= std::size(pathBuf) - 1u)
            {
                return L"midisplayd.exe";
            }
            std::wstring_view const full(pathBuf, len);
            size_t const slash = full.find_last_of(L"\\/");
            return std::wstring((slash == std::wstring_view::npos) ? full : full.substr(slash + 1u));
        }

        class ScopedCoTaskMemWStr
        {
        public:
            ScopedCoTaskMemWStr() noexcept = default;
            ~ScopedCoTaskMemWStr() noexcept { Reset(); }

            ScopedCoTaskMemWStr(ScopedCoTaskMemWStr const&) = delete;
            ScopedCoTaskMemWStr& operator=(ScopedCoTaskMemWStr const&) = delete;

            LPWSTR* Put() noexcept
            {
                Reset();
                return &m_ptr;
            }
            LPWSTR Get() const noexcept { return m_ptr; }
            explicit operator bool() const noexcept { return m_ptr != nullptr; }

            void Reset() noexcept
            {
                if (m_ptr != nullptr)
                {
                    ::CoTaskMemFree(m_ptr);
                    m_ptr = nullptr;
                }
            }

        private:
            LPWSTR m_ptr{ nullptr };
        };

        std::wstring NormalizeRecoveryFieldW(std::wstring raw)
        {
            std::wstring s = Config::DetailP1::SanitizeField(std::move(raw));
            while (!s.empty() && s.front() == L' ') s.erase(s.begin());
            while (!s.empty() && s.back() == L' ') s.pop_back();
            return s;
        }

        std::wstring ExtractSessionIdWin32(IAudioSessionControl2* ctrl2)
        {
            if (!ctrl2) return {};
            ScopedCoTaskMemWStr rawId;
            if (SUCCEEDED(ctrl2->GetSessionIdentifier(rawId.Put())) && rawId && rawId.Get()[0] != L'\0')
            {
                return NormalizeRecoveryFieldW(std::wstring(rawId.Get()));
            }
            ScopedCoTaskMemWStr rawInstId;
            if (SUCCEEDED(ctrl2->GetSessionInstanceIdentifier(rawInstId.Put())) && rawInstId && rawInstId.Get()[0] != L'\0')
            {
                return NormalizeRecoveryFieldW(std::wstring(rawInstId.Get()));
            }
            return {};
        }

        class ScopedCoTaskMemWaveFormat
        {
        public:
            ScopedCoTaskMemWaveFormat() noexcept = default;
            ~ScopedCoTaskMemWaveFormat() noexcept { Reset(); }

            ScopedCoTaskMemWaveFormat(ScopedCoTaskMemWaveFormat const&) = delete;
            ScopedCoTaskMemWaveFormat& operator=(ScopedCoTaskMemWaveFormat const&) = delete;

            WAVEFORMATEX** Put() noexcept
            {
                Reset();
                return &m_ptr;
            }
            WAVEFORMATEX* Get() const noexcept { return m_ptr; }
            WAVEFORMATEX* operator->() const noexcept { return m_ptr; }
            explicit operator bool() const noexcept { return m_ptr != nullptr; }

            void Reset() noexcept
            {
                if (m_ptr != nullptr)
                {
                    ::CoTaskMemFree(m_ptr);
                    m_ptr = nullptr;
                }
            }

        private:
            WAVEFORMATEX* m_ptr{ nullptr };
        };

        template <typename T>
        class ComPtr
        {
        public:
            ComPtr() noexcept = default;
            ~ComPtr() noexcept { Reset(); }

            ComPtr(ComPtr const&) = delete;
            ComPtr& operator=(ComPtr const&) = delete;

            ComPtr(ComPtr&& other) noexcept : m_ptr(other.m_ptr) { other.m_ptr = nullptr; }
            ComPtr& operator=(ComPtr&& other) noexcept
            {
                if (this != &other)
                {
                    Reset();
                    m_ptr = other.m_ptr;
                    other.m_ptr = nullptr;
                }
                return *this;
            }

            T* Get() const noexcept { return m_ptr; }
            T* operator->() const noexcept { return m_ptr; }
            T** Put() noexcept
            {
                Reset();
                return &m_ptr;
            }
            void Attach(T* p) noexcept
            {
                Reset();
                m_ptr = p;
            }
            explicit operator bool() const noexcept { return m_ptr != nullptr; }

            void Reset() noexcept
            {
                if (m_ptr != nullptr)
                {
                    m_ptr->Release();
                    m_ptr = nullptr;
                }
            }

        private:
            T* m_ptr{ nullptr };
        };

        class ScopedComInit
        {
        public:
            ScopedComInit() noexcept
            {
                HRESULT const hr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                if (hr == S_OK || hr == S_FALSE)
                {
                    m_shouldUninit = true;
                    m_ok = true;
                }
                else if (hr == RPC_E_CHANGED_MODE)
                {
                    m_shouldUninit = false;
                    m_ok = true;
                }
            }

            ~ScopedComInit() noexcept
            {
                if (m_shouldUninit)
                {
                    ::CoUninitialize();
                }
            }

            ScopedComInit(ScopedComInit const&) = delete;
            ScopedComInit& operator=(ScopedComInit const&) = delete;

            bool Ok() const noexcept { return m_ok; }

        private:
            bool m_shouldUninit{ false };
            bool m_ok{ false };
        };

        class ScopedMmcssProAudio
        {
        public:
            ScopedMmcssProAudio() noexcept
            {
                DWORD taskIndex = 0;
                m_handle = ::AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);
            }

            ~ScopedMmcssProAudio() noexcept
            {
                if (m_handle != nullptr)
                {
                    ::AvRevertMmThreadCharacteristics(m_handle);
                    m_handle = nullptr;
                }
            }

            ScopedMmcssProAudio(ScopedMmcssProAudio const&) = delete;
            ScopedMmcssProAudio& operator=(ScopedMmcssProAudio const&) = delete;

        private:
            HANDLE m_handle{ nullptr };
        };

        // RAII 1ms 定时器精度守护（消除 Windows 默认 15.6ms 系统时钟节拍对 5ms 媒体泵与发送抖动的影响）
        class ScopedTimerResolution1ms
        {
        public:
            ScopedTimerResolution1ms() noexcept
            {
                m_active = (::timeBeginPeriod(1u) == TIMERR_NOERROR);
            }

            ~ScopedTimerResolution1ms() noexcept
            {
                if (m_active)
                {
                    (void)::timeEndPeriod(1u);
                    m_active = false;
                }
            }

            ScopedTimerResolution1ms(ScopedTimerResolution1ms const&) = delete;
            ScopedTimerResolution1ms& operator=(ScopedTimerResolution1ms const&) = delete;

        private:
            bool m_active{ false };
        };

        // Windows IPolicyConfig / IPolicyConfigVista COM 接口最小声明（用于 Level-3 虚拟汇流系统默认播放切换与恢复）
        inline constexpr GUID kClsidPolicyConfigClient = {
            0x870af99cu, 0x171du, 0x4f9eu, { 0xafu, 0x0du, 0xe6u, 0x3du, 0xf4u, 0x0cu, 0x2bu, 0xc9u }
        };
        inline constexpr GUID kIidIPolicyConfig = {
            0xf8679f50u, 0x850au, 0x41cfu, { 0x9cu, 0x72u, 0x43u, 0x0fu, 0x29u, 0x02u, 0x90u, 0xc8u }
        };
        inline constexpr GUID kClsidPolicyConfigVistaClient = {
            0x294935ceu, 0xf637u, 0x4e7cu, { 0xa4u, 0x1bu, 0xabu, 0x25u, 0x54u, 0x60u, 0xb8u, 0x62u }
        };
        inline constexpr GUID kIidIPolicyConfigVista = {
            0x568b9108u, 0x44bfu, 0x40b4u, { 0x90u, 0x06u, 0x86u, 0xafu, 0xe5u, 0xb5u, 0xa6u, 0x20u }
        };

        struct IPolicyConfigWin32 : public IUnknown
        {
            virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, WAVEFORMATEX**) = 0;
            virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, INT, WAVEFORMATEX**) = 0;
            virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat(PCWSTR) = 0;
            virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, WAVEFORMATEX*, WAVEFORMATEX*) = 0;
            virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(PCWSTR, INT, PINT64, PINT64) = 0;
            virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(PCWSTR, PINT64) = 0;
            virtual HRESULT STDMETHODCALLTYPE GetShareMode(PCWSTR, void*) = 0;
            virtual HRESULT STDMETHODCALLTYPE SetShareMode(PCWSTR, void*) = 0;
            virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
            virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
            virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(PCWSTR wszDeviceId, ERole eRole) = 0;
            virtual HRESULT STDMETHODCALLTYPE SetEndpointVisibility(PCWSTR, INT) = 0;
        };

        struct IPolicyConfigVistaWin32 : public IUnknown
        {
            virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, WAVEFORMATEX**) = 0;
            virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, INT, WAVEFORMATEX**) = 0;
            virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, WAVEFORMATEX*, WAVEFORMATEX*) = 0;
            virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(PCWSTR, INT, PINT64, PINT64) = 0;
            virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(PCWSTR, PINT64) = 0;
            virtual HRESULT STDMETHODCALLTYPE GetShareMode(PCWSTR, void*) = 0;
            virtual HRESULT STDMETHODCALLTYPE SetShareMode(PCWSTR, void*) = 0;
            virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
            virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
            virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(PCWSTR wszDeviceId, ERole eRole) = 0;
            virtual HRESULT STDMETHODCALLTYPE SetEndpointVisibility(PCWSTR, INT) = 0;
        };

        bool SetSystemDefaultRenderEndpointWin32(std::wstring const& endpointIdW) noexcept
        {
            if (endpointIdW.empty())
            {
                return false;
            }
            ComPtr<IPolicyConfigWin32> policy;
            HRESULT hr = ::CoCreateInstance(
                kClsidPolicyConfigClient,
                nullptr,
                CLSCTX_ALL,
                kIidIPolicyConfig,
                reinterpret_cast<void**>(policy.Put()));
            if (SUCCEEDED(hr) && policy)
            {
                HRESULT const hrConsole = policy->SetDefaultEndpoint(endpointIdW.c_str(), eConsole);
                HRESULT const hrMedia = policy->SetDefaultEndpoint(endpointIdW.c_str(), eMultimedia);
                return SUCCEEDED(hrConsole) && SUCCEEDED(hrMedia);
            }

            ComPtr<IPolicyConfigVistaWin32> policyVista;
            hr = ::CoCreateInstance(
                kClsidPolicyConfigVistaClient,
                nullptr,
                CLSCTX_ALL,
                kIidIPolicyConfigVista,
                reinterpret_cast<void**>(policyVista.Put()));
            if (SUCCEEDED(hr) && policyVista)
            {
                HRESULT const hrConsole = policyVista->SetDefaultEndpoint(endpointIdW.c_str(), eConsole);
                HRESULT const hrMedia = policyVista->SetDefaultEndpoint(endpointIdW.c_str(), eMultimedia);
                return SUCCEEDED(hrConsole) && SUCCEEDED(hrMedia);
            }
            return false;
        }

        bool ParseWaveFormatSampleKindWin32(
            WAVEFORMATEX const* fmt,
            bool& outIsFloat32,
            bool& outIsInt16) noexcept
        {
            outIsFloat32 = false;
            outIsInt16 = false;
            if (!fmt || fmt->nChannels == 0u || fmt->nSamplesPerSec == 0u)
            {
                return false;
            }
            if (fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && fmt->wBitsPerSample == 32u)
            {
                outIsFloat32 = true;
                return true;
            }
            if (fmt->wFormatTag == WAVE_FORMAT_PCM && fmt->wBitsPerSample == 16u)
            {
                outIsInt16 = true;
                return true;
            }
            if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE && fmt->cbSize >= 22u)
            {
                auto const* wfex = reinterpret_cast<WAVEFORMATEXTENSIBLE const*>(fmt);
                if (std::memcmp(&wfex->SubFormat, &kSubtypeIeeeFloat, sizeof(GUID)) == 0 && fmt->wBitsPerSample == 32u)
                {
                    outIsFloat32 = true;
                    return true;
                }
                if (std::memcmp(&wfex->SubFormat, &kSubtypePcm, sizeof(GUID)) == 0 && fmt->wBitsPerSample == 16u)
                {
                    outIsInt16 = true;
                    return true;
                }
            }
            return false;
        }

        class ScopedHandle
        {
        public:
            ScopedHandle() noexcept = default;
            explicit ScopedHandle(HANDLE h) noexcept : m_handle(h) {}
            ~ScopedHandle() noexcept { Reset(); }

            ScopedHandle(ScopedHandle const&) = delete;
            ScopedHandle& operator=(ScopedHandle const&) = delete;

            void Reset(HANDLE h = nullptr) noexcept
            {
                if (m_handle != nullptr && m_handle != INVALID_HANDLE_VALUE)
                {
                    ::CloseHandle(m_handle);
                }
                m_handle = h;
            }

            HANDLE Get() const noexcept { return m_handle; }
            explicit operator bool() const noexcept { return m_handle != nullptr && m_handle != INVALID_HANDLE_VALUE; }

        private:
            HANDLE m_handle{ nullptr };
        };

        class PropVariantGuard
        {
        public:
            PropVariantGuard() noexcept { ::PropVariantInit(&m_var); }
            ~PropVariantGuard() noexcept { ::PropVariantClear(&m_var); }

            PropVariantGuard(PropVariantGuard const&) = delete;
            PropVariantGuard& operator=(PropVariantGuard const&) = delete;

            PROPVARIANT* Get() noexcept { return &m_var; }
            PROPVARIANT const& Value() const noexcept { return m_var; }

        private:
            PROPVARIANT m_var{};
        };

        std::string WideToUtf8(std::wstring_view wide)
        {
            if (wide.empty()) return {};
            int const needed = ::WideCharToMultiByte(
                CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
            if (needed <= 0) return {};
            std::string out(static_cast<size_t>(needed), '\0');
            ::WideCharToMultiByte(
                CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), needed, nullptr, nullptr);
            return out;
        }

        std::wstring Utf8ToWide(std::string_view utf8)
        {
            if (utf8.empty()) return {};
            int const needed = ::MultiByteToWideChar(
                CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
            if (needed <= 0) return {};
            std::wstring out(static_cast<size_t>(needed), L'\0');
            ::MultiByteToWideChar(
                CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), needed);
            return out;
        }

        WAVEFORMATEXTENSIBLE BuildFloat32WaveFormat(uint16_t channels, uint32_t sampleRateHz = kDefaultSampleRateHz) noexcept
        {
            WAVEFORMATEXTENSIBLE wf{};
            wf.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
            wf.Format.nChannels = channels;
            wf.Format.nSamplesPerSec = sampleRateHz;
            wf.Format.wBitsPerSample = 32;
            wf.Format.nBlockAlign = static_cast<WORD>(channels * sizeof(float));
            wf.Format.nAvgBytesPerSec = sampleRateHz * wf.Format.nBlockAlign;
            wf.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
            wf.Samples.wValidBitsPerSample = 32;
            wf.dwChannelMask = (channels == 1u) ? 0x00000004u : (0x00000001u | 0x00000002u);
            wf.SubFormat = kSubtypeIeeeFloat;
            return wf;
        }

        struct WasapiLatencyProbeResult
        {
            uint32_t enginePeriodUs{ 10000u };
            uint32_t streamLatencyUs{ 0u };
            uint32_t bufferDurationUs{ 20000u };
            uint32_t postBufferHwLatencyUs{ 20000u };
            uint32_t totalHwLatencyUs{ 20000u };
            bool usedAudioClient3{ false };
        };

        // 优先经 IAudioClient3::GetCurrentSharedModeEnginePeriod 探测底层 WASAPI 引擎周期，
        // 回退 IAudioClient::GetDevicePeriod，并结合 GetStreamLatency 与蓝牙保守传输基线计算稳态 postBufferHwLatencyUs。
        WasapiLatencyProbeResult ProbeWasapiEndpointLatencyWin32(
            IAudioClient* audioClient,
            uint32_t sampleRateHz,
            UINT32 knownBufferFrames = 0u,
            bool isBluetoothA2dpOutput = false,
            bool isBluetoothHfpOutput = false) noexcept
        {
            WasapiLatencyProbeResult result{};
            if (!audioClient)
            {
                result.postBufferHwLatencyUs = ComputeStablePostBufferHwLatencyUs(
                    result.streamLatencyUs,
                    result.enginePeriodUs,
                    result.bufferDurationUs,
                    isBluetoothA2dpOutput,
                    isBluetoothHfpOutput);
                result.totalHwLatencyUs = result.postBufferHwLatencyUs;
                return result;
            }

            bool gotPeriod = false;
            IAudioClient3* rawClient3 = nullptr;
            if (SUCCEEDED(audioClient->QueryInterface(IID_PPV_ARGS(&rawClient3))) && rawClient3 != nullptr)
            {
                ComPtr<IAudioClient3> audioClient3;
                audioClient3.Attach(rawClient3);
                ScopedCoTaskMemWaveFormat engineFmt;
                UINT32 currentPeriodFrames = 0u;
                if (SUCCEEDED(audioClient3->GetCurrentSharedModeEnginePeriod(engineFmt.Put(), &currentPeriodFrames))
                    && engineFmt
                    && engineFmt->nSamplesPerSec > 0u
                    && currentPeriodFrames > 0u)
                {
                    result.enginePeriodUs = static_cast<uint32_t>(
                        (static_cast<uint64_t>(currentPeriodFrames) * 1000000ULL)
                        / static_cast<uint64_t>(engineFmt->nSamplesPerSec));
                    result.usedAudioClient3 = true;
                    gotPeriod = true;
                }
            }

            if (!gotPeriod)
            {
                REFERENCE_TIME defaultPeriodHns = 0;
                REFERENCE_TIME minPeriodHns = 0;
                if (SUCCEEDED(audioClient->GetDevicePeriod(&defaultPeriodHns, &minPeriodHns)) && defaultPeriodHns > 0)
                {
                    result.enginePeriodUs = static_cast<uint32_t>(defaultPeriodHns / 10);
                }
            }

            REFERENCE_TIME streamLatencyHns = 0;
            if (SUCCEEDED(audioClient->GetStreamLatency(&streamLatencyHns)) && streamLatencyHns > 0)
            {
                result.streamLatencyUs = static_cast<uint32_t>(streamLatencyHns / 10);
            }

            UINT32 bufFrames = knownBufferFrames;
            if (bufFrames == 0u)
            {
                (void)audioClient->GetBufferSize(&bufFrames);
            }
            if (bufFrames > 0u && sampleRateHz > 0u)
            {
                result.bufferDurationUs = static_cast<uint32_t>(
                    (static_cast<uint64_t>(bufFrames) * 1000000ULL)
                    / static_cast<uint64_t>(sampleRateHz));
            }

            result.postBufferHwLatencyUs = ComputeStablePostBufferHwLatencyUs(
                result.streamLatencyUs,
                result.enginePeriodUs,
                result.bufferDurationUs,
                isBluetoothA2dpOutput,
                isBluetoothHfpOutput);
            result.totalHwLatencyUs = result.postBufferHwLatencyUs;
            return result;
        }

        void LogAudioInfo(std::string_view msg)
        {
            MiDisplay::AppLogger::Shared().Info(NormalizeAudioLogMessage(msg), MiDisplay::LogCategory::App);
        }

        void LogAudioWarn(std::string_view msg)
        {
            MiDisplay::AppLogger::Shared().Warn(NormalizeAudioLogMessage(msg), MiDisplay::LogCategory::App);
        }

        void LogAudioError(std::string_view msg)
        {
            MiDisplay::AppLogger::Shared().Error(NormalizeAudioLogMessage(msg), MiDisplay::LogCategory::App);
        }

        std::string FormatWorkerFailureMessage(
            char const* component,
            std::string_view uid,
            uint32_t hr,
            uint64_t elapsedMs,
            int failureCount,
            uint64_t cooldownMs,
            uint64_t suppressedCount)
        {
            std::string msg = "[Audio] ";
            msg.append(component);
            msg.append(" failed uid=");
            msg.append(uid.empty() ? "<default>" : uid);
            msg.append(" hr=");
            msg.append(FormatAudioHResult(hr));
            msg.append(" elapsed=");
            msg.append(std::to_string(elapsedMs));
            msg.append("ms failures=");
            msg.append(std::to_string(failureCount));
            msg.append(" cooldown=");
            msg.append(std::to_string(cooldownMs / 1000u));
            msg.push_back('s');
            if (suppressedCount > 0u)
            {
                msg.append(" suppressed=");
                msg.append(std::to_string(suppressedCount));
            }
            return msg;
        }

        struct WorkerExitGuard
        {
            std::atomic<bool>& exitedFlag;
            std::atomic<uint32_t>& lastHrField;
            std::atomic<bool> const& voluntaryStopFlag;
            std::atomic<bool>* acceptingAudioFlag{ nullptr };
            HANDLE wakeEvent{ nullptr };
            uint32_t hr{ 0u };

            void SetHr(HRESULT h) noexcept { hr = static_cast<uint32_t>(h); }

            ~WorkerExitGuard() noexcept
            {
                if (acceptingAudioFlag != nullptr)
                {
                    acceptingAudioFlag->store(false, std::memory_order_release);
                }
                lastHrField.store(hr, std::memory_order_release);
                exitedFlag.store(true, std::memory_order_release);
                if (!voluntaryStopFlag.load(std::memory_order_acquire) && wakeEvent != nullptr)
                {
                    ::SetEvent(wakeEvent);
                }
            }
        };

        // ActivateAudioInterfaceAsync 异步完成回调（实现 IAgileObject，自持完成事件句柄与取消标记防超时悬挂污染）
        class ProcessLoopbackActivationHandler final
            : public IActivateAudioInterfaceCompletionHandler
            , public IAgileObject
        {
        public:
            ProcessLoopbackActivationHandler() noexcept
                : m_completedEvent(::CreateEventW(nullptr, TRUE, FALSE, nullptr))
            {
            }

            HANDLE CompletedEvent() const noexcept { return m_completedEvent.Get(); }

            void Cancel() noexcept
            {
                m_cancelled.store(true, std::memory_order_release);
            }

            HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override
            {
                if (!ppvObject) return E_POINTER;
                if (riid == __uuidof(IUnknown)
                    || riid == __uuidof(IActivateAudioInterfaceCompletionHandler))
                {
                    *ppvObject = static_cast<IActivateAudioInterfaceCompletionHandler*>(this);
                    AddRef();
                    return S_OK;
                }
                if (riid == __uuidof(IAgileObject))
                {
                    *ppvObject = static_cast<IAgileObject*>(this);
                    AddRef();
                    return S_OK;
                }
                *ppvObject = nullptr;
                return E_NOINTERFACE;
            }

            ULONG STDMETHODCALLTYPE AddRef() override
            {
                return m_refCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
            }

            ULONG STDMETHODCALLTYPE Release() override
            {
                ULONG const left = m_refCount.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
                if (left == 0u)
                {
                    delete this;
                }
                return left;
            }

            HRESULT STDMETHODCALLTYPE ActivateCompleted(IActivateAudioInterfaceAsyncOperation* operation) override
            {
                bool const cancelled = m_cancelled.load(std::memory_order_acquire);
                if (operation != nullptr)
                {
                    HRESULT hrActivate = E_FAIL;
                    ComPtr<IUnknown> unk;
                    HRESULT const hrGet = operation->GetActivateResult(&hrActivate, unk.Put());
                    if (cancelled)
                    {
                        // 已取消：立即安全释放激活出的对象，不保留 IAudioClient
                        unk.Reset();
                        m_activateHr = E_ABORT;
                    }
                    else if (SUCCEEDED(hrGet) && SUCCEEDED(hrActivate) && unk)
                    {
                        m_activateHr = unk->QueryInterface(
                            __uuidof(IAudioClient),
                            reinterpret_cast<void**>(m_audioClient.Put()));
                    }
                    else
                    {
                        m_activateHr = FAILED(hrGet) ? hrGet : hrActivate;
                    }
                }
                else
                {
                    m_activateHr = cancelled ? E_ABORT : E_FAIL;
                }
                if (m_completedEvent)
                {
                    ::SetEvent(m_completedEvent.Get());
                }
                return S_OK;
            }

            HRESULT ActivateResult() const noexcept { return m_activateHr; }
            ComPtr<IAudioClient> TakeClient() noexcept { return std::move(m_audioClient); }

        private:
            std::atomic<ULONG> m_refCount{ 1u };
            ScopedHandle m_completedEvent;
            std::atomic<bool> m_cancelled{ false };
            HRESULT m_activateHr{ E_FAIL };
            ComPtr<IAudioClient> m_audioClient;
        };

        bool ResolvePeerSockAddr(
            std::string const& ipStr,
            uint16_t port,
            bool socketIsIpv6DualStack,
            sockaddr_storage& outAddr,
            int& outLen) noexcept
        {
            std::memset(&outAddr, 0, sizeof(outAddr));
            outLen = 0;

            if (ipStr.empty() || port == 0u)
            {
                return false;
            }

            size_t const pct = ipStr.find('%');
            std::string const bareIp = (pct == std::string::npos) ? ipStr : ipStr.substr(0, pct);
            std::string const scopePart = (pct == std::string::npos) ? std::string{} : ipStr.substr(pct + 1u);
            if (bareIp.empty())
            {
                return false;
            }

            in_addr v4{};
            if (scopePart.empty() && ::inet_pton(AF_INET, bareIp.c_str(), &v4) == 1)
            {
                if (socketIsIpv6DualStack)
                {
                    auto* sin6 = reinterpret_cast<sockaddr_in6*>(&outAddr);
                    sin6->sin6_family = AF_INET6;
                    sin6->sin6_port = htons(port);
                    sin6->sin6_addr.u.Byte[10] = 0xFFu;
                    sin6->sin6_addr.u.Byte[11] = 0xFFu;
                    std::memcpy(&sin6->sin6_addr.u.Byte[12], &v4, 4);
                    outLen = static_cast<int>(sizeof(sockaddr_in6));
                    return true;
                }
                auto* sin = reinterpret_cast<sockaddr_in*>(&outAddr);
                sin->sin_family = AF_INET;
                sin->sin_port = htons(port);
                sin->sin_addr = v4;
                outLen = static_cast<int>(sizeof(sockaddr_in));
                return true;
            }

            // IPv6（含带 %scope 的链路本地 fe80::...）：显式拆分 bareIp 与 scope，严格拒绝无 scope 的 fe80::
            in6_addr v6{};
            if (::inet_pton(AF_INET6, bareIp.c_str(), &v6) == 1)
            {
                if (!socketIsIpv6DualStack)
                {
                    return false;
                }
                auto* sin6 = reinterpret_cast<sockaddr_in6*>(&outAddr);
                sin6->sin6_family = AF_INET6;
                sin6->sin6_port = htons(port);
                sin6->sin6_addr = v6;
                sin6->sin6_scope_id = 0u;

                if (!scopePart.empty())
                {
                    bool allDigits = true;
                    for (char ch : scopePart)
                    {
                        if (ch < '0' || ch > '9')
                        {
                            allDigits = false;
                            break;
                        }
                    }
                    if (allDigits)
                    {
                        unsigned long const parsed = std::strtoul(scopePart.c_str(), nullptr, 10);
                        sin6->sin6_scope_id = static_cast<ULONG>(parsed);
                    }
                    else
                    {
                        addrinfo hints{};
                        hints.ai_family = AF_INET6;
                        hints.ai_socktype = SOCK_DGRAM;
                        hints.ai_flags = AI_NUMERICHOST;
                        std::string const portStr = std::to_string(port);
                        addrinfo* res = nullptr;
                        if (::getaddrinfo(ipStr.c_str(), portStr.c_str(), &hints, &res) == 0 && res != nullptr)
                        {
                            if (res->ai_family == AF_INET6 && res->ai_addrlen >= sizeof(sockaddr_in6))
                            {
                                auto const* resolved6 = reinterpret_cast<sockaddr_in6 const*>(res->ai_addr);
                                sin6->sin6_scope_id = resolved6->sin6_scope_id;
                            }
                            ::freeaddrinfo(res);
                        }
                    }
                }

                if (IN6_IS_ADDR_LINKLOCAL(&sin6->sin6_addr) && sin6->sin6_scope_id == 0u)
                {
                    std::memset(&outAddr, 0, sizeof(outAddr));
                    outLen = 0;
                    return false;
                }

                outLen = static_cast<int>(sizeof(sockaddr_in6));
                return true;
            }

            // 兜底通过 getaddrinfo(AI_NUMERICHOST) 解析，同样强校验 Link-Local 必须具有非零 scope_id
            addrinfo hints{};
            hints.ai_family = socketIsIpv6DualStack ? AF_INET6 : AF_UNSPEC;
            hints.ai_socktype = SOCK_DGRAM;
            hints.ai_flags = AI_NUMERICHOST;
            std::string const portStr = std::to_string(port);
            addrinfo* res = nullptr;
            if (::getaddrinfo(ipStr.c_str(), portStr.c_str(), &hints, &res) == 0 && res != nullptr)
            {
                if (res->ai_family == AF_INET6 && res->ai_addrlen >= sizeof(sockaddr_in6))
                {
                    auto const* sin6 = reinterpret_cast<sockaddr_in6 const*>(res->ai_addr);
                    if (IN6_IS_ADDR_LINKLOCAL(&sin6->sin6_addr) && sin6->sin6_scope_id == 0u)
                    {
                        ::freeaddrinfo(res);
                        return false;
                    }
                }
                if (res->ai_addrlen <= sizeof(sockaddr_storage))
                {
                    std::memcpy(&outAddr, res->ai_addr, res->ai_addrlen);
                    outLen = static_cast<int>(res->ai_addrlen);
                    ::freeaddrinfo(res);
                    return true;
                }
                ::freeaddrinfo(res);
            }
            return false;
        }

        // 热路径零锁端点主机地址摘要（忽略来源端口，仅比对 IP 族 + IP 字节 + IPv6 sin6_scope_id；
        // IPv4-mapped IPv6 ::ffff:a.b.c.d 归一化为 AF_INET，避免双栈同址误判抖动）
        struct PeerHostAddrKey
        {
            uint16_t family{ 0u };
            std::array<uint8_t, 16> bytes{};
            uint32_t scopeId{ 0u };

            bool IsValid() const noexcept
            {
                return family == AF_INET || family == AF_INET6;
            }

            bool operator==(PeerHostAddrKey const& o) const noexcept
            {
                return family == o.family && scopeId == o.scopeId && bytes == o.bytes;
            }

            bool operator!=(PeerHostAddrKey const& o) const noexcept
            {
                return !(*this == o);
            }
        };

        bool IsIpv4MappedIpv6Addr(in6_addr const& addr) noexcept
        {
            for (size_t i = 0; i < 10u; ++i)
            {
                if (addr.u.Byte[i] != 0u) return false;
            }
            return addr.u.Byte[10] == 0xFFu && addr.u.Byte[11] == 0xFFu;
        }

        PeerHostAddrKey ExtractPeerHostAddrKey(sockaddr_storage const& addr, int addrLen) noexcept
        {
            PeerHostAddrKey key{};
            if (addr.ss_family == AF_INET && addrLen >= static_cast<int>(sizeof(sockaddr_in)))
            {
                auto const* sin = reinterpret_cast<sockaddr_in const*>(&addr);
                key.family = AF_INET;
                std::memcpy(key.bytes.data(), &sin->sin_addr, 4u);
                key.scopeId = 0u;
            }
            else if (addr.ss_family == AF_INET6 && addrLen >= static_cast<int>(sizeof(sockaddr_in6)))
            {
                auto const* sin6 = reinterpret_cast<sockaddr_in6 const*>(&addr);
                if (IsIpv4MappedIpv6Addr(sin6->sin6_addr))
                {
                    key.family = AF_INET;
                    std::memcpy(key.bytes.data(), &sin6->sin6_addr.u.Byte[12], 4u);
                    key.scopeId = 0u;
                }
                else
                {
                    key.family = AF_INET6;
                    std::memcpy(key.bytes.data(), &sin6->sin6_addr, 16u);
                    key.scopeId = static_cast<uint32_t>(sin6->sin6_scope_id);
                }
            }
            return key;
        }

        bool IsUnroutableIpv6LinkLocal(sockaddr_storage const& addr, int addrLen) noexcept
        {
            if (addr.ss_family == AF_INET6 && addrLen >= static_cast<int>(sizeof(sockaddr_in6)))
            {
                auto const* sin6 = reinterpret_cast<sockaddr_in6 const*>(&addr);
                return IN6_IS_ADDR_LINKLOCAL(&sin6->sin6_addr) && sin6->sin6_scope_id == 0u;
            }
            return false;
        }

        std::string FormatPeerIpFromSockAddr(sockaddr_storage const& addr, int addrLen)
        {
            char buf[INET6_ADDRSTRLEN]{};
            if (addr.ss_family == AF_INET && addrLen >= static_cast<int>(sizeof(sockaddr_in)))
            {
                auto const* sin = reinterpret_cast<sockaddr_in const*>(&addr);
                if (::inet_ntop(AF_INET, const_cast<in_addr*>(&sin->sin_addr), buf, sizeof(buf)) != nullptr)
                {
                    return std::string(buf);
                }
            }
            else if (addr.ss_family == AF_INET6 && addrLen >= static_cast<int>(sizeof(sockaddr_in6)))
            {
                auto const* sin6 = reinterpret_cast<sockaddr_in6 const*>(&addr);
                if (IsIpv4MappedIpv6Addr(sin6->sin6_addr))
                {
                    in_addr v4{};
                    std::memcpy(&v4, &sin6->sin6_addr.u.Byte[12], 4u);
                    if (::inet_ntop(AF_INET, &v4, buf, sizeof(buf)) != nullptr)
                    {
                        return std::string(buf);
                    }
                }
                else if (::inet_ntop(AF_INET6, const_cast<in6_addr*>(&sin6->sin6_addr), buf, sizeof(buf)) != nullptr)
                {
                    std::string out(buf);
                    if (sin6->sin6_scope_id != 0u)
                    {
                        out.push_back('%');
                        out.append(std::to_string(static_cast<uint32_t>(sin6->sin6_scope_id)));
                    }
                    return out;
                }
            }
            return {};
        }

        std::string FormatResolvedSockAddrDetails(sockaddr_storage const& addr, int addrLen)
        {
            if (addrLen <= 0)
            {
                return "unresolved";
            }
            char buf[INET6_ADDRSTRLEN]{};
            if (addr.ss_family == AF_INET && addrLen >= static_cast<int>(sizeof(sockaddr_in)))
            {
                auto const* sin = reinterpret_cast<sockaddr_in const*>(&addr);
                uint16_t const port = ntohs(sin->sin_port);
                if (::inet_ntop(AF_INET, const_cast<in_addr*>(&sin->sin_addr), buf, sizeof(buf)) != nullptr)
                {
                    return std::string("ip=") + buf + " resolvedPort=" + std::to_string(port);
                }
            }
            else if (addr.ss_family == AF_INET6 && addrLen >= static_cast<int>(sizeof(sockaddr_in6)))
            {
                auto const* sin6 = reinterpret_cast<sockaddr_in6 const*>(&addr);
                uint16_t const port = ntohs(sin6->sin6_port);
                if (IsIpv4MappedIpv6Addr(sin6->sin6_addr))
                {
                    in_addr v4{};
                    std::memcpy(&v4, &sin6->sin6_addr.u.Byte[12], 4u);
                    if (::inet_ntop(AF_INET, &v4, buf, sizeof(buf)) != nullptr)
                    {
                        return std::string("ip=") + buf + " resolvedPort=" + std::to_string(port);
                    }
                }
                else if (::inet_ntop(AF_INET6, const_cast<in6_addr*>(&sin6->sin6_addr), buf, sizeof(buf)) != nullptr)
                {
                    return std::string("ip=") + buf
                        + " sin6_scope_id=" + std::to_string(static_cast<uint32_t>(sin6->sin6_scope_id))
                        + " resolvedPort=" + std::to_string(port);
                }
            }
            return "unresolved";
        }

        bool BuildUpdatedTxSockAddr(
            sockaddr_storage const& from,
            int fromLen,
            uint16_t targetPort,
            sockaddr_storage& outAddr,
            int& outLen) noexcept
        {
            if (targetPort == 0u || fromLen <= 0 || fromLen > static_cast<int>(sizeof(sockaddr_storage)))
            {
                return false;
            }
            if (IsUnroutableIpv6LinkLocal(from, fromLen))
            {
                return false;
            }
            sockaddr_storage copy{};
            std::memcpy(&copy, &from, static_cast<size_t>(fromLen));
            if (copy.ss_family == AF_INET && fromLen >= static_cast<int>(sizeof(sockaddr_in)))
            {
                auto* sin = reinterpret_cast<sockaddr_in*>(&copy);
                sin->sin_port = htons(targetPort);
                outAddr = copy;
                outLen = static_cast<int>(sizeof(sockaddr_in));
                return true;
            }
            if (copy.ss_family == AF_INET6 && fromLen >= static_cast<int>(sizeof(sockaddr_in6)))
            {
                auto* sin6 = reinterpret_cast<sockaddr_in6*>(&copy);
                sin6->sin6_port = htons(targetPort);
                outAddr = copy;
                outLen = static_cast<int>(sizeof(sockaddr_in6));
                return true;
            }
            return false;
        }

#endif // _WIN32

        // 对端会话描述（控制面更新，UDP 线程读快照）
        struct PeerSessionEntry
        {
            std::string peerHostId;
            uint32_t peerHostShortId{ 0 };
            std::string peerIp;
            uint16_t peerUdpPort{ PeerProtocol::kUdpAudioMediaPort };
            std::array<uint8_t, kSessionKeyBytes> sessionKey{};
            std::string peerPublicHex;
            std::optional<int64_t> mediaOffsetUs;
            bool syncClock{ false };
            bool secureMedia{ false };
            std::shared_ptr<MdMediaSession> media;
            bool wantSystemAudio{ false };
            bool wantActiveMic{ false };
            uint16_t subscribedUdpPort{ PeerProtocol::kUdpAudioMediaPort };
#ifdef _WIN32
            sockaddr_storage resolvedAddr{};
            int resolvedAddrLen{ 0 };
#endif
        };

        // 单个定向输出渲染器的源输入槽（严格无锁 SPSC + PI-ASRC + 5ms 线性斜坡）
        struct RenderSourceSlot
        {
            std::atomic<bool> active{ false };
            std::atomic<uint32_t> sourceHostShortId{ 0 }; // 0 = 本机 Loopback
            std::atomic<float> targetDigitalGain{ 0.0f };
            std::atomic<float> targetLevelMs{ 10.0f };
            std::atomic<bool> dtxSleeping{ false };
            std::atomic<bool> hasReceivedAudio{ false };
            std::atomic<uint32_t> resetEpoch{ 0u };
            uint32_t appliedResetEpoch{ 0u };
            SpscAudioRingBuffer ring{ kRingCapacityFrames, 2, static_cast<double>(kDefaultSampleRateHz) };
            PiAsrcResampler asrc{ 2, static_cast<double>(kDefaultSampleRateHz), 10.0 };
            LinearGainRamp gainRamp{ 0.0f, kDefaultFrameSamples5ms };
        };

        // 固定池化的定向渲染器槽（支持最多 8 路并发本地发声设备，零锁 RT 写入保护）
        struct RenderSlot
        {
            std::atomic<bool> inUse{ false };
            std::atomic<bool> acceptingAudio{ false };
            std::atomic<uint32_t> activeWriters{ 0 };
            std::atomic<bool> stopRequested{ false };
            std::atomic<bool> voluntaryStop{ false };
            std::atomic<bool> workerExited{ false };
            std::atomic<uint32_t> lastExitHr{ 0u };
            std::atomic<uint64_t> startElapsedMs{ 0u };
            std::atomic<bool> isLoudspeaker{ false };
            std::atomic<bool> isPersonalHeadphone{ false };
            std::atomic<bool> isHfpFallback{ false };
            std::string platformUid;
            std::string effectiveRenderUid; // 实际 WASAPI 渲染端点 UID（正常等于 platformUid；蓝牙 HFP 降级时透明指向 hfpRenderUid）
            std::string globalId;
            AudioEndpointKind kind{ AudioEndpointKind::BuiltInSpeaker };
            std::array<RenderSourceSlot, kMaxRenderSources> sources{};
            SoftKneeLimiter limiter{ static_cast<double>(kDefaultSampleRateHz) };
            RustRtRenderContext rustRenderCtx{};
            std::atomic<bool> rustRenderReady{ false };
            uint32_t lastReportedRustLatencyUs{ 0u };
            std::thread worker;
#ifdef _WIN32
            ScopedHandle stopEvent{ ::CreateEventW(nullptr, TRUE, FALSE, nullptr) };
#endif
        };

    } // namespace

    // =========================================================================
    // AudioMixerEngine::Impl
    // =========================================================================

    struct AudioMixerEngine::Impl
    {
        std::atomic<bool> running{ false };
        std::atomic<bool> directHardwareBypass{ true };
        std::atomic<bool> defaultOutputSoftwareLocalGain{ false };
        std::atomic<bool> aecWanted{ false };
        std::atomic<bool> aecActive{ false };
        std::atomic<bool> needsVirtualSinkHint{ false };
        std::atomic<bool> level3VirtualBusUnavailableHint{ false };
        std::atomic<bool> hasVirtualMicSink{ false };
        std::atomic<uint16_t> activeMicLevelPermille{ 0u };
        std::atomic<bool> calibrationOnlyMic{ false };
        std::atomic<bool> isWiredLink{ true };
        std::atomic<uint16_t> boundUdpPort{ 0 };
        std::atomic<int> silenceLevel{ static_cast<int>(LocalSilenceLevel::None) };
        std::atomic<uint8_t> audioEngineBackend{
            static_cast<uint8_t>(ResolveAudioEngineBackendFromEnv(AudioEngineBackend::RustSyncV3))
        };

        // Phase 1 Rust Core 零回声同步音频桥接（rustBridgeMutex 严格作为叶锁，RT 线程绝对不碰任何锁！）
        mutable std::mutex rustBridgeMutex;
        RustAudioSyncBridge rustBridge;
        RustRtCaptureContext rustSysCaptureCtx{};
        std::atomic<bool> rustSysCaptureReady{ false };
        RustRtCaptureContext rustMicCaptureCtx{};
        std::atomic<bool> rustMicCaptureReady{ false };
        // 16-bit bitmask of registered Rust output endpoint slots receiving local loopback audio directly.
        std::atomic<uint32_t> rustLocalRenderSlotMask{ 0u };
        struct ChirpCalTimestampRing
        {
            static constexpr size_t kCap = 64u;
            std::array<int64_t, kCap> ts{};
            std::atomic<size_t> writeIdx{ 0u };
            std::atomic<size_t> readIdx{ 0u };

            void Reset() noexcept
            {
                writeIdx.store(0u, std::memory_order_relaxed);
                readIdx.store(0u, std::memory_order_release);
            }

            void Push(int64_t firstSampleMonoUs) noexcept
            {
                size_t const w = writeIdx.load(std::memory_order_relaxed);
                size_t const r = readIdx.load(std::memory_order_acquire);
                if ((w - r) < kCap)
                {
                    ts[w & (kCap - 1u)] = firstSampleMonoUs;
                    writeIdx.store(w + 1u, std::memory_order_release);
                }
            }

            bool Pop(int64_t& outFirstSampleMonoUs) noexcept
            {
                size_t const r = readIdx.load(std::memory_order_relaxed);
                size_t const w = writeIdx.load(std::memory_order_acquire);
                if (r == w)
                {
                    return false;
                }
                outFirstSampleMonoUs = ts[r & (kCap - 1u)];
                readIdx.store(r + 1u, std::memory_order_release);
                return true;
            }
        };

        std::atomic<bool> chirpCalibrationActive{ false };
        std::string chirpCalibrationTargetUid;
        uint32_t chirpCalibrationTargetSlot{ RustAudioSyncBridge::kInvalidEndpointSlot };
        uint64_t chirpCalibrationStartedAtMs{ 0u };
        ChirpCalTimestampRing chirpCalTsRing{};
        std::unique_ptr<SpscAudioRingBuffer> chirpCalCaptureRing;
        uint32_t lastReportedSysCaptureLatencyUs{ 0u };
        std::map<std::string, double> endpointUserOffsetMsByUid;

        // 本地主机标识与回调（严格单向锁序 DAG：workerLifecycleMutex -> volMonitorMutex -> stateMutex / echoGuardMutex）
        std::mutex workerLifecycleMutex;
        mutable std::mutex stateMutex;
        std::string localHostId;
        std::string localHostShortName;
        uint32_t localHostShortId{ 1u };
        EngineCallbacks callbacks;

        // 本地目录缓存与系统默认端点追踪
        AudioCatalogSyncPacket localCatalog{};
        uint64_t catalogRev{ 0 };
        std::string defaultRenderPlatformUid;
        AudioEndpointKind defaultRenderKind{ AudioEndpointKind::BuiltInSpeaker };
        std::string virtualMicRenderPlatformUid;
        std::string virtualSilentSinkPlatformUid;
        std::vector<VirtualRenderEndpointCandidate> virtualRenderCandidates;
        BluetoothHeadsetGroupTable btHeadsetGroups;
        std::atomic<bool> level3BusEngaged{ false };
        std::string savedUserDefaultRenderUid;
        std::string level3ActiveVirtualDefaultUid;
        std::string activeLoopbackTargetUid;
        std::map<std::string, AudioEndpointDescriptor> localOutputsByUid;
        std::map<std::string, AudioEndpointDescriptor> localMicsByUid;
        std::map<std::string, LocalEndpointOsState> localOutputOsStatesByUid;
        std::map<std::string, LocalEndpointOsState> localMicOsStatesByUid;
        std::map<std::string, bool> localMicHardwareVolumeSupportedByUid;
        std::map<std::string, LocalSpeakerHardwareHint> localOutputHardwareHintsByUid;

        struct LocalOutputBindingOverride
        {
            OutputGainControlMode gainMode{ OutputGainControlMode::OsEndpointHardware };
            std::optional<std::string> linkedDisplayKey;
            std::optional<std::string> physicalDisplayKey;
            std::string displayName;
        };
        std::map<std::string, LocalOutputBindingOverride> localOutputOverridesByUid;
        std::set<std::string> blockedDisplayHardwareMuteGlobalIds;

        // 异步世代合并、硬件音量写队列、退避追踪与日志节流
        CoalescedRoutingCoordinator routingCoordinator;
        AudioFailureBackoffTracker backoffTracker;
        AudioLogThrottler logThrottler;
        std::map<std::string, std::string> transientDegradedOutputs; // platformUid -> globalId
        std::vector<std::string> activeBackoffKeys;
        std::vector<std::string> pendingBackoffResetKeys;
        std::map<std::string, bool> lastDesiredOutputMutedByGlobalId;

        // 本端在 0x40 中通告的 128-bit UDP 媒体签名密钥（由出站发送线程使用）
        std::array<uint8_t, kSessionKeyBytes> localSessionKey{};
        bool hasLocalSessionKey{ false };

        // 最新分布式路由状态与对端会话
        DistributedAudioMixerState desiredState{};
        std::vector<AudioEndpointDescriptor> peerEndpoints;
        std::map<std::string, AudioStreamSubscriptionPacket> subscriptions;
        bool autoSpeakerAecEnabled{ true };
        std::map<std::string, PeerSessionEntry> peerSessions;
        std::atomic<uint64_t> peerSessionsVersion{ 0 };

        struct PeerProbeSchedule
        {
            uint64_t followupProbeDueMs{ 0u };
            bool subscriptionActive{ false };
            uint64_t rxCheckDueMs{ 0u };
            uint64_t rxBaselinePackets{ 0u };
            uint64_t lastZeroRxHealMs{ 0u };
        };
        std::map<std::string, PeerProbeSchedule> peerProbeSchedules;
        std::atomic<uint64_t> nextProbeServiceMs{ 0u };
        std::atomic<bool> firstProbeTxLogged{ false };
        std::atomic<uint64_t> lastProbeTxLogMs{ 0u };

        // 本机活跃输出最大量化硬件延迟（5ms 向上量化，无锁供 AppState 读取并经回调同步 0x45）
        std::atomic<uint32_t> cachedMaxActiveOutputHwLatencyUs{ 0u };
        std::atomic<bool> localActiveHwLatencyChangedPending{ false };
        AudioChangeDedupHelper syncGroupBudgetDedup;

        // 250ms 自身写回显抑制器
        std::mutex echoGuardMutex;
        SelfWriteEchoGuard echoGuard;

        // 第一级闭嘴恢复上下文与 60ms 存活探针
        bool level1MuteEngaged{ false };
        std::wstring level1MutedEndpointW;
        bool level1OriginalMuted{ false };
        std::string level1ProbeVerifiedUid;
        bool level1WantLoopbackProbe{ false };
        bool level2DisplayMuteEngaged{ false };
        std::string level2DisplayGlobalId;
        std::string level2LinkedDisplayKey;
        LoopbackMuteSurvivabilityProbe loopbackProbe;
        std::atomic<bool> loopbackCaptureRunning{ false };
        std::atomic<float> recentLoopbackPeak{ 0.0f };

        // 麦克风与外放参考流路由控制原子量
        std::atomic<bool> anyPeerWantsSystemAudio{ false };
        std::atomic<bool> anyPeerWantsActiveMic{ false };
        std::atomic<bool> localReceivesActiveMic{ false };
        std::atomic<bool> activeMicIsLocal{ false };
        std::atomic<float> activeMicGain{ 0.7f };
        std::atomic<bool> activeMicMuted{ false };
        std::atomic<bool> remoteMicHasReceivedAudio{ false };
        std::atomic<bool> remoteMicDtxSleeping{ false };
        std::atomic<uint32_t> virtualMicResetEpoch{ 0u };
        std::string lastVirtualMicActiveId;
        bool lastVirtualMicWasLocal{ false };
        std::atomic<int> aecRefOwnerSlot{ -1 }; // >=0 表示本地某扬声器渲染槽负责写入 AEC 参考流；-2 表示跨机外放参考
        std::atomic<uint32_t> aecRefRemoteHostShortId{ 0 };
        std::atomic<float> aecRefRemoteGain{ 1.0f };

        // 诊断原子量
        std::atomic<double> diagJitterMs{ 0.0 };
        std::atomic<int> diagPacketLossPermille{ 0 };
        std::atomic<double> diagAsrcRatioPpm{ 0.0 };
        std::atomic<double> diagRingLevelMs{ 0.0 };
        std::atomic<int> diagAecDelayMs{ 0 };
        std::atomic<double> diagAecErleDb{ 0.0 };
        std::atomic<int32_t> diagSyncErrorUs{ 0 };

        // 运行态可观测性计数与首包里程碑（RT 线程仅做 atomic 写入，由控制线程统一输出日志）
        std::atomic<uint64_t> diagTxPackets{ 0u };
        std::atomic<uint64_t> diagRxPackets{ 0u };
        std::atomic<uint64_t> diagTxMicPackets{ 0u };
        std::atomic<uint64_t> diagRxMicPackets{ 0u };
        std::atomic<uint64_t> diagVirtualMicNonZeroFrames{ 0u };
        std::atomic<uint64_t> diagTxDtxHeartbeats{ 0u };
        std::atomic<uint64_t> diagTxSendErrors{ 0u };
        std::atomic<int> lastTxSendWsaError{ 0 };
        std::atomic<uint64_t> diagTxUnresolvedDrops{ 0u };
        std::atomic<uint64_t> diagRxAuthDrops{ 0u };
        std::atomic<uint64_t> diagRxNonAuthDrops{ 0u };
        std::atomic<uint64_t> diagRxUnknownPeerDrops{ 0u };
        std::atomic<uint64_t> diagPlcFrames{ 0u };
        std::atomic<uint64_t> diagLateDrops{ 0u };
        uint64_t lastRustPlcFrames{ 0u };
        uint64_t lastRustLateDrops{ 0u };
        std::atomic<uint64_t> diagLoopbackCallbacks{ 0u };
        std::atomic<uint64_t> diagLoopbackNonZeroCallbacks{ 0u };
        std::atomic<uint64_t> diagRenderUnderruns{ 0u };
        std::atomic<uint32_t> lastAuthDropPeerShortId{ 0u };
        std::atomic<uint32_t> lastNonAuthDropPeerShortId{ 0u };
        std::atomic<int> lastNonAuthDropStatus{ 0 };
        std::atomic<uint32_t> lastUnknownPeerDropShortId{ 0u };
        std::atomic<bool> firstSysTxCaptured{ false };
        std::atomic<bool> firstSysTxLogged{ false };
        std::atomic<uint16_t> firstSysTxBytes{ 0u };
        std::string firstSysTxTarget;
        std::atomic<bool> firstMicTxCaptured{ false };
        std::atomic<bool> firstMicTxLogged{ false };
        std::atomic<uint16_t> firstMicTxBytes{ 0u };
        std::string firstMicTxTarget;
        std::atomic<bool> firstSysRxCaptured{ false };
        std::atomic<bool> firstSysRxLogged{ false };
        std::atomic<uint32_t> firstSysRxPeerShortId{ 0u };
        std::atomic<uint16_t> firstSysRxBytes{ 0u };
        std::atomic<bool> firstMicRxCaptured{ false };
        std::atomic<bool> firstMicRxLogged{ false };
        std::atomic<uint32_t> firstMicRxPeerShortId{ 0u };
        std::atomic<uint16_t> firstMicRxBytes{ 0u };
        AudioChangeDedupHelper routingSummaryDedup;
        AudioTelemetryHeartbeatFormatter telemetryFormatter;

        // RT-Safe 预分配环形缓冲与渲染槽池（懒分配：仅在需要时分配或初始化）
        std::unique_ptr<SpscAudioRingBuffer> outboundSysAudioRing;
        std::unique_ptr<SpscAudioRingBuffer> outboundMicAudioRing;
        std::unique_ptr<SpscAudioRingBuffer> localVirtualMicRing;
        std::unique_ptr<SpscAudioRingBuffer> aecRenderRefRing;
        std::array<std::unique_ptr<RenderSlot>, kMaxActiveRenderers> renderSlots;

        // 懒加载 AEC3 处理器（仅在 micCaptureThread 内访问，停用 30s 自动释放）
        LazyAec3Processor aecProcessor;

        // 动态工作线程及退出信标
        std::atomic<bool> loopbackStop{ false };
        std::atomic<bool> loopbackVoluntaryStop{ false };
        std::atomic<bool> loopbackExited{ false };
        std::atomic<uint32_t> loopbackLastHr{ 0u };
        std::atomic<uint64_t> loopbackStartMs{ 0u };
        std::thread loopbackThread;

        std::atomic<bool> micStop{ false };
        std::atomic<bool> micVoluntaryStop{ false };
        std::atomic<bool> micExited{ false };
        std::atomic<uint32_t> micLastHr{ 0u };
        std::atomic<uint64_t> micStartMs{ 0u };
        std::string activeMicPlatformUid;
        std::thread micThread;

        std::atomic<bool> virtualMicStop{ false };
        std::atomic<bool> virtualMicVoluntaryStop{ false };
        std::atomic<bool> virtualMicExited{ false };
        std::atomic<uint32_t> virtualMicLastHr{ 0u };
        std::atomic<uint64_t> virtualMicStartMs{ 0u };
        std::string activeVirtualMicPlatformUid;
        std::thread virtualMicThread;

        std::atomic<bool> udpStop{ false };
        std::thread udpSendThread;
        std::thread udpRecvThread;

        std::atomic<bool> controlStop{ false };
        std::thread controlThread;

        std::atomic<bool> antiEmbarrassmentGuardPending{ false };
        std::atomic<bool> wakeResetPending{ false };
        std::atomic<bool> silenceRestoredOnShutdown{ false };

#ifdef _WIN32
        bool wsaStarted{ false };
        std::atomic<SOCKET> udpSocket{ INVALID_SOCKET };
        bool udpSocketIsIpv6{ false };

        ScopedHandle controlWakeEvent;
        ScopedHandle loopbackStopEvent;
        ScopedHandle micStopEvent;
        ScopedHandle virtualMicStopEvent;
        ScopedHandle udpStopEvent;
        std::atomic<bool> catalogRefreshPending{ false };

        // COM 监听器（严格仅由常驻 MTA ControlMonitorLoopWin32 创建/注销/释放，杜绝跨套间调用）
        struct DeviceNotifyBridge;
        struct EndpointVolBridge;
        struct SessionNotificationBridge;
        ComPtr<IMMDeviceEnumerator> monitorEnumerator;
        DeviceNotifyBridge* notifyClient{ nullptr };

        // 默认输出端非本进程音频会话临时抑制状态（由 sessionSuppressMutex 守护，防超时兜底退出竞态）
        std::recursive_mutex sessionSuppressMutex;
        std::atomic<bool> sessionSuppressRescanPending{ false };
        bool sessionSuppressActive{ false };
        std::string suppressedSessionEndpointUid;
        ComPtr<IAudioSessionManager2> sessionNotifyManager;
        SessionNotificationBridge* sessionNotifyBridge{ nullptr };
        std::string sessionNotifyEndpointUid;
        std::vector<Config::AudioSessionMuteRecoveryEntry> suppressedSessions;
        std::vector<Config::AudioSessionMuteRecoveryEntry> pendingRestoreSessions;

        struct MonitoredEndpointVol
        {
            std::string platformUid;
            ComPtr<IAudioEndpointVolume> endpointVol;
            EndpointVolBridge* callback{ nullptr };
        };
        std::mutex volMonitorMutex;
        std::vector<MonitoredEndpointVol> monitoredVolumes;

        void SignalControlWakeWin32() noexcept
        {
            if (controlWakeEvent)
            {
                ::SetEvent(controlWakeEvent.Get());
            }
        }

        void RefreshLocalCatalogWin32(bool notifyCallback);
        void AttachEndpointVolumeCallbacksWin32(IMMDeviceEnumerator* enumerator);
        void DetachAllEndpointVolumeCallbacksWin32();
        void PerformCrashRecoveryMuteRestoreWin32();
        void PerformCrashRecoveryDefaultRenderRestoreWin32();
        void ReleasePhysicalDefaultSilenceForLevel3Win32(int effectiveDefaultHwVol);
        bool EnterLevel3VirtualBusWin32(
            std::string const& virtualBusUid,
            std::string const& physicalDefaultUid,
            int effectiveDefaultHwVol);
        void ExitLevel3VirtualBusWin32();
        void ProbeBluetoothA2dpRecoveryWin32(uint64_t nowMs);
        void PersistSessionMuteRecoveryWin32();
        bool AttachSessionNotificationBridgeWin32(IMMDeviceEnumerator* enumerator, std::string const& endpointUid);
        void DetachSessionNotificationBridgeWin32();
        void PerformCrashRecoverySessionMuteRestoreWin32();
        void ScanAndSuppressDefaultSessionsWin32();
        void ProcessPendingSessionRestoresWin32();
        void RestoreSuppressedDefaultSessionsWin32(bool isShutdownOrEndpointSwitch);
        void EvaluateDefaultSessionSuppressionWin32(bool shouldSuppress);
        bool OpenUdpSocketWin32();
        void CloseUdpSocketWin32();
        void CleanupWsaWin32();
        void UdpSendLoopWin32();
        void UdpRecvLoopWin32();
        bool SendMediaProbeToPeerWin32(std::string const& peerHostId, char const* reason);
        size_t SendMediaProbesToAllSecurePeersWin32(char const* reason);
        void ServiceDueMediaProbesWin32(uint64_t nowMs);
        void ProcessLoopbackCaptureLoopWin32();
        void EndpointLoopbackCaptureLoopWin32(std::string renderEndpointUid);
        void RenderWorkerLoopWin32(size_t slotIndex, std::string endpointPlatformUid);
        void MicCaptureLoopWin32(std::string micPlatformUid);
        void VirtualMicRenderLoopWin32(std::string virtualRenderPlatformUid);
        void ControlMonitorLoopWin32();
        bool ReapExitedWorkersWin32();
        void DrainPendingHardwareVolumesWin32();
        void ReconcileWorkersWin32(uint64_t targetGen);
        void EvaluateThreeLevelSilenceWin32(bool shouldSilenceDefault, bool armLoopbackProbe, int desiredDefaultOutVol);
        void ReleaseLocalSilenceForActiveDefaultWin32(int desiredOutVol);
        void RestoreAllLocalSilenceWin32();
        bool SetEndpointHardwareVolumeWin32(std::string const& platformUid, int volume0To100, bool muted);
        void EngageAntiEmbarrassmentMuteGuardWin32();
#endif

        void ApplyLocalOutputOverridesLocked()
        {
            // localCatalog.outputs 始终保持原始干净的 WASAPI 端点元数据（displayName / physicalDisplayKey / linkedDisplayKey），
            // 严禁把上一轮绑定结果回灌到 onLocalCatalogChanged / GetLocalCatalog() 污染下一轮 BindDisplaySpeakersInPlace；
            // 仅将最新绑定覆盖同步至引擎内部 localOutputsByUid（供硬件控音 / 二级静音 / 级联增益 / 直通判定使用）。
            for (auto const& rawOut : localCatalog.outputs)
            {
                if (rawOut.platformUid.empty()) continue;
                auto& desc = localOutputsByUid[rawOut.platformUid];
                desc = rawOut;
                auto it = localOutputOverridesByUid.find(rawOut.platformUid);
                if (it != localOutputOverridesByUid.end())
                {
                    desc.gainMode = it->second.gainMode;
                    desc.linkedDisplayKey = it->second.linkedDisplayKey;
                    desc.physicalDisplayKey = it->second.physicalDisplayKey;
                    if (!it->second.displayName.empty())
                    {
                        desc.displayName = it->second.displayName;
                    }
                }
            }
        }

        bool IsRustBackendActive() const noexcept
        {
            return static_cast<AudioEngineBackend>(audioEngineBackend.load(std::memory_order_acquire))
                == AudioEngineBackend::RustSyncV3;
        }

        bool EnsureRustBridgeCreated(std::string const& hostId, std::string const& hostName)
        {
            std::lock_guard<std::mutex> lock(rustBridgeMutex);
            if (rustBridge.IsValid())
            {
                return true;
            }
            if (hostId.empty())
            {
                return false;
            }
            uint16_t const udpPort = boundUdpPort.load(std::memory_order_acquire);
            MdStatus const st = rustBridge.Create(
                hostId,
                hostName.empty() ? "Windows" : hostName,
                "windows",
                0u,
                {},
                0u,
                0u,
                0u,
                udpPort);
            return st == MD_OK && rustBridge.IsValid();
        }

        bool EnsureRustCaptureRegistered(
            uint32_t rustSlot,
            uint16_t channels,
            std::string const& globalId,
            RustRtCaptureContext& targetCtx,
            std::atomic<bool>& readyFlag)
        {
            std::lock_guard<std::mutex> lock(rustBridgeMutex);
            if (!rustBridge.IsValid())
            {
                return false;
            }
            const MdAudioCaptureRing* ring = nullptr;
            const MdAudioRenderContext* renderCtx = nullptr;
            uint32_t const initLat = targetCtx.hwLatencyUs.load(std::memory_order_relaxed);
            MdStatus const st = rustBridge.RegisterLocalEndpoint(
                rustSlot,
                true,
                kDefaultSampleRateHz,
                channels,
                initLat,
                globalId,
                &ring,
                &renderCtx);
            if (st == MD_OK && ring != nullptr)
            {
                if (!readyFlag.load(std::memory_order_acquire))
                {
                    targetCtx.ring = ring;
                    readyFlag.store(true, std::memory_order_release);
                }
                return true;
            }
            return false;
        }

        bool EnsureRustRenderRegistered(
            size_t slotIdx,
            std::string const& globalId,
            uint32_t initialHwLatencyUs,
            double userOffsetMs)
        {
            if (slotIdx >= kMaxActiveRenderers || !renderSlots[slotIdx])
            {
                return false;
            }
            uint32_t const rustSlot = kRustRenderSlotBase + static_cast<uint32_t>(slotIdx);
            std::lock_guard<std::mutex> lock(rustBridgeMutex);
            if (!rustBridge.IsValid())
            {
                return false;
            }
            const MdAudioRenderContext* renderCtx = nullptr;
            uint32_t const effectiveInitHwLatencyUs = (initialHwLatencyUs > 0u)
                ? initialHwLatencyUs
                : kWindowsDefaultPostBufferHwLatencyUs;
            MdStatus const st = rustBridge.RegisterLocalEndpoint(
                rustSlot,
                false,
                kDefaultSampleRateHz,
                2u,
                effectiveInitHwLatencyUs,
                globalId,
                nullptr,
                &renderCtx);
            if (st == MD_OK && renderCtx != nullptr)
            {
                (void)rustBridge.SetEndpointUserOffsetMs(rustSlot, userOffsetMs);
                RenderSlot& slot = *renderSlots[slotIdx];
                if (!slot.rustRenderReady.load(std::memory_order_acquire))
                {
                    slot.rustRenderCtx.ctx = renderCtx;
                    slot.rustRenderCtx.endpointSlot = rustSlot;
                    slot.rustRenderCtx.hwLatencyUs.store(effectiveInitHwLatencyUs, std::memory_order_relaxed);
                    slot.rustRenderReady.store(true, std::memory_order_release);
                }
                return true;
            }
            return false;
        }

        void UpdateRustEndpointLatencyNonRt(uint32_t rustSlot, uint32_t hwLatencyUs) noexcept
        {
            std::lock_guard<std::mutex> lock(rustBridgeMutex);
            if (rustBridge.IsValid())
            {
                (void)rustBridge.UpdateEndpointLatency(rustSlot, hwLatencyUs);
            }
        }

        // 调用方已持有 rustBridgeMutex；汇总 Rust 活跃输出端点的真实 PLC / late_drops / jitter / sync_error
        void RefreshRustTelemetryLocked() noexcept
        {
            if (!IsRustBackendActive() || !rustBridge.IsValid())
            {
                return;
            }
            MdAudioEndpointTelemetry tel{};
            if (rustBridge.ReadEndpointTelemetry(UINT32_MAX, tel) != MD_OK)
            {
                return;
            }
            if (tel.plc_frames >= lastRustPlcFrames)
            {
                uint64_t const deltaPlc = tel.plc_frames - lastRustPlcFrames;
                if (deltaPlc > 0u)
                {
                    diagPlcFrames.fetch_add(deltaPlc, std::memory_order_relaxed);
                }
            }
            lastRustPlcFrames = tel.plc_frames;

            if (tel.late_drops >= lastRustLateDrops)
            {
                uint64_t const deltaLate = tel.late_drops - lastRustLateDrops;
                if (deltaLate > 0u)
                {
                    diagLateDrops.fetch_add(deltaLate, std::memory_order_relaxed);
                }
            }
            lastRustLateDrops = tel.late_drops;

            if (tel.jitter_us > 0u || tel.rx_packets > 0u)
            {
                diagJitterMs.store(static_cast<double>(tel.jitter_us) / 1000.0, std::memory_order_relaxed);
            }
            uint64_t const totalPkts = tel.rx_packets + tel.lost_packets;
            if (totalPkts > 0u)
            {
                int const lossPermille = static_cast<int>(
                    std::clamp<uint64_t>((tel.lost_packets * 1000u) / totalPkts, 0u, 1000u));
                diagPacketLossPermille.store(lossPermille, std::memory_order_relaxed);
            }
            if (tel.sync_error_us != 0 || tel.rendered_frames > 0u)
            {
                diagSyncErrorUs.store(tel.sync_error_us, std::memory_order_relaxed);
            }
            if (tel.active_buffered_frames > 0u)
            {
                diagRingLevelMs.store(
                    (static_cast<double>(tel.active_buffered_frames) * 1000.0)
                        / static_cast<double>(kDefaultSampleRateHz),
                    std::memory_order_relaxed);
            }
        }

        void RefreshRustTelemetryNonRt() noexcept
        {
            std::lock_guard<std::mutex> lock(rustBridgeMutex);
            RefreshRustTelemetryLocked();
        }

        // 渲染线程已完全退出后调用：先折叠槽位遥测、再释放 Rust 端点槽位并清空 C++ 渲染上下文
        void ReleaseRustRenderSlotNonRt(size_t idx) noexcept
        {
            if (idx >= kMaxActiveRenderers || !renderSlots[idx])
            {
                return;
            }
            RenderSlot& slot = *renderSlots[idx];
            slot.rustRenderReady.store(false, std::memory_order_release);
            slot.rustRenderCtx.ctx = nullptr;
            slot.rustRenderCtx.endpointSlot = 0u;
            slot.rustRenderCtx.hwLatencyUs.store(0u, std::memory_order_relaxed);
            slot.lastReportedRustLatencyUs = 0u;

            std::lock_guard<std::mutex> lock(rustBridgeMutex);
            if (rustBridge.IsValid())
            {
                RefreshRustTelemetryLocked();
                (void)rustBridge.ReleaseLocalEndpoint(kRustRenderSlotBase + static_cast<uint32_t>(idx));
                MdAudioEndpointTelemetry postTel{};
                if (rustBridge.ReadEndpointTelemetry(UINT32_MAX, postTel) == MD_OK)
                {
                    lastRustPlcFrames = postTel.plc_frames;
                    lastRustLateDrops = postTel.late_drops;
                }
            }
        }

        AudioTelemetrySnapshot BuildTelemetrySnapshotNonRt() noexcept
        {
            RefreshRustTelemetryNonRt();
            uint32_t activeSinks = 0u;
            for (size_t i = 0u; i < kMaxActiveRenderers; ++i)
            {
                if (renderSlots[i] && renderSlots[i]->inUse.load(std::memory_order_acquire))
                {
                    ++activeSinks;
                }
            }
            AudioTelemetrySnapshot snap{};
            snap.isDirectBypass = directHardwareBypass.load(std::memory_order_relaxed);
            snap.silenceLevel = silenceLevel.load(std::memory_order_relaxed);
            snap.udpPort = boundUdpPort.load(std::memory_order_relaxed);
            snap.activeRenderSlots = activeSinks;
            snap.txPackets = diagTxPackets.load(std::memory_order_relaxed);
            snap.rxPackets = diagRxPackets.load(std::memory_order_relaxed);
            snap.txDtxHeartbeats = diagTxDtxHeartbeats.load(std::memory_order_relaxed);
            snap.rxAuthDrops = diagRxAuthDrops.load(std::memory_order_relaxed);
            snap.rxUnknownPeerDrops = diagRxUnknownPeerDrops.load(std::memory_order_relaxed);
            snap.plcFrames = diagPlcFrames.load(std::memory_order_relaxed);
            snap.lateDrops = diagLateDrops.load(std::memory_order_relaxed);
            snap.jitterMs = diagJitterMs.load(std::memory_order_relaxed);
            snap.loopbackCallbacks = diagLoopbackCallbacks.load(std::memory_order_relaxed);
            snap.loopbackNonZeroCallbacks = diagLoopbackNonZeroCallbacks.load(std::memory_order_relaxed);
            snap.renderUnderruns = diagRenderUnderruns.load(std::memory_order_relaxed);
            snap.aecActive = aecActive.load(std::memory_order_relaxed);
            snap.txMicPackets = diagTxMicPackets.load(std::memory_order_relaxed);
            snap.rxMicPackets = diagRxMicPackets.load(std::memory_order_relaxed);
            snap.virtualMicNonZeroFrames = diagVirtualMicNonZeroFrames.load(std::memory_order_relaxed);
            return snap;
        }

        // 调用方已持有 stateMutex：刷新最近一次待触发探针/自愈检查截止时间（稳态热路径零锁判断）
        void UpdateNextProbeServiceMsLocked() noexcept
        {
            uint64_t earliest = 0u;
            for (auto const& [pid, sched] : peerProbeSchedules)
            {
                (void)pid;
                if (sched.followupProbeDueMs != 0u
                    && (earliest == 0u || sched.followupProbeDueMs < earliest))
                {
                    earliest = sched.followupProbeDueMs;
                }
                if (sched.rxCheckDueMs != 0u
                    && (earliest == 0u || sched.rxCheckDueMs < earliest))
                {
                    earliest = sched.rxCheckDueMs;
                }
            }
            nextProbeServiceMs.store(earliest, std::memory_order_release);
        }

        // 无锁汇总本机活跃输出端点最大量化硬件延迟（带 2ms 向下迟滞防止 WASAPI padding 边界抖动刷屏）
        void RefreshLocalMaxActiveHwLatencyNonRt() noexcept
        {
            uint32_t maxRawUs = 0u;
            for (size_t i = 0u; i < kMaxActiveRenderers; ++i)
            {
                RenderSlot* slot = renderSlots[i].get();
                if (!slot || !slot->inUse.load(std::memory_order_acquire))
                {
                    continue;
                }
                uint32_t const slotLat = slot->rustRenderCtx.hwLatencyUs.load(std::memory_order_relaxed);
                if (slotLat > maxRawUs)
                {
                    maxRawUs = slotLat;
                }
            }
            uint32_t const quantizedUs = QuantizeHwLatencyUs(maxRawUs);
            uint32_t const prevUs = cachedMaxActiveOutputHwLatencyUs.load(std::memory_order_acquire);
            if (quantizedUs == prevUs)
            {
                return;
            }
            // 上升、归零或从 0 起步立即生效；非零向下回落需低于新桶边界 2ms 迟滞门限，避免 ±1-2ms 抖动来回翻档
            if (prevUs != 0u && quantizedUs != 0u && quantizedUs < prevUs)
            {
                constexpr uint32_t kDownwardHysteresisUs = 2000u;
                if (maxRawUs + kDownwardHysteresisUs > quantizedUs)
                {
                    return;
                }
            }
            cachedMaxActiveOutputHwLatencyUs.store(quantizedUs, std::memory_order_release);
            localActiveHwLatencyChangedPending.store(true, std::memory_order_release);
#ifdef _WIN32
            SignalControlWakeWin32();
#endif
        }

        void SyncRustDynamicLatenciesNonRt() noexcept
        {
            if (IsRustBackendActive())
            {
                std::lock_guard<std::mutex> lock(rustBridgeMutex);
                if (rustBridge.IsValid())
                {
                    if (rustSysCaptureReady.load(std::memory_order_acquire))
                    {
                        uint32_t const curLat = rustSysCaptureCtx.hwLatencyUs.load(std::memory_order_relaxed);
                        uint32_t const diff = (curLat >= lastReportedSysCaptureLatencyUs)
                            ? (curLat - lastReportedSysCaptureLatencyUs)
                            : (lastReportedSysCaptureLatencyUs - curLat);
                        if (diff >= 500u)
                        {
                            (void)rustBridge.UpdateEndpointLatency(kRustSysCaptureSlot, curLat);
                            lastReportedSysCaptureLatencyUs = curLat;
                        }
                    }
                    for (size_t i = 0u; i < kMaxActiveRenderers; ++i)
                    {
                        RenderSlot* slot = renderSlots[i].get();
                        if (!slot || !slot->inUse.load(std::memory_order_acquire)
                            || !slot->rustRenderReady.load(std::memory_order_acquire))
                        {
                            continue;
                        }
                        uint32_t const curLat = slot->rustRenderCtx.hwLatencyUs.load(std::memory_order_relaxed);
                        uint32_t const prevLat = slot->lastReportedRustLatencyUs;
                        uint32_t const diff = (curLat >= prevLat) ? (curLat - prevLat) : (prevLat - curLat);
                        if (diff >= 500u)
                        {
                            (void)rustBridge.UpdateEndpointLatency(slot->rustRenderCtx.endpointSlot, curLat);
                            slot->lastReportedRustLatencyUs = curLat;
                        }
                    }
                }
            }
            RefreshLocalMaxActiveHwLatencyNonRt();
        }

        void EnsureRingsAllocated()
        {
            if (!outboundSysAudioRing)
            {
                outboundSysAudioRing = std::make_unique<SpscAudioRingBuffer>(
                    kRingCapacityFrames, 2, static_cast<double>(kDefaultSampleRateHz));
            }
            if (!outboundMicAudioRing)
            {
                outboundMicAudioRing = std::make_unique<SpscAudioRingBuffer>(
                    kRingCapacityFrames, 1, static_cast<double>(kDefaultSampleRateHz));
            }
            if (!localVirtualMicRing)
            {
                localVirtualMicRing = std::make_unique<SpscAudioRingBuffer>(
                    kRingCapacityFrames, 1, static_cast<double>(kDefaultSampleRateHz));
            }
            if (!aecRenderRefRing)
            {
                aecRenderRefRing = std::make_unique<SpscAudioRingBuffer>(
                    kRingCapacityFrames, 1, static_cast<double>(kDefaultSampleRateHz));
            }
            if (!chirpCalCaptureRing)
            {
                chirpCalCaptureRing = std::make_unique<SpscAudioRingBuffer>(
                    kRingCapacityFrames, 1, static_cast<double>(kDefaultSampleRateHz));
            }
        }

        // 无锁向全部激活渲染槽分发指定音源（hostShortId == 0 表示本机 Loopback）
        void FanOutAudioToRenderSlots(uint32_t sourceHostShortId, float const* stereoInterleaved, size_t frames) noexcept
        {
            if (!stereoInterleaved || frames == 0) return;
            for (size_t i = 0; i < kMaxActiveRenderers; ++i)
            {
                RenderSlot* slot = renderSlots[i].get();
                if (!slot || !slot->acceptingAudio.load(std::memory_order_acquire))
                {
                    continue;
                }
                slot->activeWriters.fetch_add(1u, std::memory_order_acq_rel);
                if (slot->acceptingAudio.load(std::memory_order_acquire))
                {
                    size_t const startSrc = (sourceHostShortId == 0u) ? 0u : 1u;
                    size_t const endSrc = (sourceHostShortId == 0u) ? 1u : kMaxRenderSources;
                    for (size_t s = startSrc; s < endSrc; ++s)
                    {
                        auto& src = slot->sources[s];
                        if (src.active.load(std::memory_order_acquire)
                            && src.sourceHostShortId.load(std::memory_order_relaxed) == sourceHostShortId)
                        {
                            if (src.ring.WriteFrames(stereoInterleaved, frames) > 0u)
                            {
                                src.hasReceivedAudio.store(true, std::memory_order_release);
                            }
                            break;
                        }
                    }
                }
                slot->activeWriters.fetch_sub(1u, std::memory_order_release);
            }
        }

        void StopRenderSlot(size_t idx)
        {
            if (idx >= kMaxActiveRenderers || !renderSlots[idx])
            {
                return;
            }
            RenderSlot& slot = *renderSlots[idx];
            slot.acceptingAudio.store(false, std::memory_order_release);
            slot.voluntaryStop.store(true, std::memory_order_release);
            slot.stopRequested.store(true, std::memory_order_release);
#ifdef _WIN32
            if (slot.stopEvent)
            {
                ::SetEvent(slot.stopEvent.Get());
            }
#endif
            // 等待无锁写入方退出临界段（微秒级）
            for (int spin = 0; spin < 2000 && slot.activeWriters.load(std::memory_order_acquire) > 0u; ++spin)
            {
                std::this_thread::yield();
            }
            if (slot.worker.joinable())
            {
                slot.worker.join();
            }
            ReleaseRustRenderSlotNonRt(idx);
            slot.workerExited.store(false, std::memory_order_relaxed);
            slot.voluntaryStop.store(false, std::memory_order_relaxed);
            slot.stopRequested.store(false, std::memory_order_relaxed);
            slot.inUse.store(false, std::memory_order_release);
            slot.isHfpFallback.store(false, std::memory_order_relaxed);
            {
                std::lock_guard<std::mutex> lock(stateMutex);
                slot.platformUid.clear();
                slot.effectiveRenderUid.clear();
                slot.globalId.clear();
            }
        }

        void StopAllRenderSlots()
        {
            for (size_t i = 0; i < kMaxActiveRenderers; ++i)
            {
                StopRenderSlot(i);
            }
        }

        void StopLoopbackWorker()
        {
            loopbackVoluntaryStop.store(true, std::memory_order_release);
            loopbackStop.store(true, std::memory_order_release);
#ifdef _WIN32
            if (loopbackStopEvent)
            {
                ::SetEvent(loopbackStopEvent.Get());
            }
#endif
            if (loopbackThread.joinable())
            {
                loopbackThread.join();
            }
            loopbackCaptureRunning.store(false, std::memory_order_release);
            recentLoopbackPeak.store(0.0f, std::memory_order_relaxed);
            loopbackExited.store(false, std::memory_order_relaxed);
            loopbackVoluntaryStop.store(false, std::memory_order_relaxed);
            loopbackStop.store(false, std::memory_order_relaxed);
            activeLoopbackTargetUid.clear();
        }

        void StopMicWorker()
        {
            micVoluntaryStop.store(true, std::memory_order_release);
            micStop.store(true, std::memory_order_release);
#ifdef _WIN32
            if (micStopEvent)
            {
                ::SetEvent(micStopEvent.Get());
            }
#endif
            if (micThread.joinable())
            {
                micThread.join();
            }
            micExited.store(false, std::memory_order_relaxed);
            micVoluntaryStop.store(false, std::memory_order_relaxed);
            micStop.store(false, std::memory_order_relaxed);
            activeMicPlatformUid.clear();
        }

        void StopVirtualMicWorker()
        {
            virtualMicVoluntaryStop.store(true, std::memory_order_release);
            virtualMicStop.store(true, std::memory_order_release);
#ifdef _WIN32
            if (virtualMicStopEvent)
            {
                ::SetEvent(virtualMicStopEvent.Get());
            }
#endif
            if (virtualMicThread.joinable())
            {
                virtualMicThread.join();
            }
            virtualMicExited.store(false, std::memory_order_relaxed);
            virtualMicVoluntaryStop.store(false, std::memory_order_relaxed);
            virtualMicStop.store(false, std::memory_order_relaxed);
            activeVirtualMicPlatformUid.clear();
        }

        void ReleaseIdleRingsIfPossible()
        {
            if (!micThread.joinable())
            {
                aecProcessor.DestroyHandle();
            }
            bool anyRender = false;
            for (size_t i = 0; i < kMaxActiveRenderers; ++i)
            {
                if (renderSlots[i] && renderSlots[i]->inUse.load(std::memory_order_acquire))
                {
                    anyRender = true;
                    break;
                }
            }
            if (!anyRender && !loopbackThread.joinable() && !micThread.joinable() && !virtualMicThread.joinable()
                && !udpSendThread.joinable() && !udpRecvThread.joinable())
            {
                outboundSysAudioRing.reset();
                outboundMicAudioRing.reset();
                localVirtualMicRing.reset();
                aecRenderRefRing.reset();
                chirpCalCaptureRing.reset();
            }
        }
    };

#ifdef _WIN32

    // =========================================================================
    // COM 回调桥接：IAudioEndpointVolumeCallback & IMMNotificationClient
    // =========================================================================

    struct AudioMixerEngine::Impl::EndpointVolBridge final : public IAudioEndpointVolumeCallback
    {
        EndpointVolBridge(
            AudioMixerEngine::Impl* owner,
            std::string platformUid,
            std::string globalId,
            bool isInput = false) noexcept
            : m_owner(owner)
            , m_platformUid(std::move(platformUid))
            , m_globalId(std::move(globalId))
            , m_isInput(isInput)
        {
        }

        void Detach() noexcept
        {
            m_detached.store(true, std::memory_order_release);
        }

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override
        {
            if (!ppvObject) return E_POINTER;
            if (riid == __uuidof(IUnknown) || riid == __uuidof(IAudioEndpointVolumeCallback))
            {
                *ppvObject = static_cast<IAudioEndpointVolumeCallback*>(this);
                AddRef();
                return S_OK;
            }
            *ppvObject = nullptr;
            return E_NOINTERFACE;
        }

        ULONG STDMETHODCALLTYPE AddRef() override
        {
            return m_refCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
        }

        ULONG STDMETHODCALLTYPE Release() override
        {
            ULONG const left = m_refCount.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
            if (left == 0u)
            {
                delete this;
            }
            return left;
        }

        HRESULT STDMETHODCALLTYPE OnNotify(PAUDIO_VOLUME_NOTIFICATION_DATA pNotify) override
        {
            if (m_detached.load(std::memory_order_acquire) || !pNotify || !m_owner || !m_owner->running.load(std::memory_order_acquire))
            {
                return S_OK;
            }

            int const volPct = std::clamp(
                static_cast<int>(std::lround(static_cast<double>(pNotify->fMasterVolume) * 100.0)),
                0, 100);
            bool const muted = (pNotify->bMuted != FALSE);

            {
                std::lock_guard<std::mutex> lock(m_owner->echoGuardMutex);
                if (m_owner->echoGuard.ShouldSuppressCallback(m_platformUid, volPct, muted, SteadyNowMs()))
                {
                    return S_OK;
                }
            }

            std::function<void(std::string const&, int, bool)> cb;
            {
                std::lock_guard<std::mutex> lock(m_owner->stateMutex);
                if (m_isInput)
                {
                    auto hwIt = m_owner->localMicHardwareVolumeSupportedByUid.find(m_platformUid);
                    if (hwIt != m_owner->localMicHardwareVolumeSupportedByUid.end() && !hwIt->second)
                    {
                        // 粗量化蓝牙/HFP 物理麦走纯软件浮点增益，忽略其 OS OnNotify 回声，杜绝反毒逻辑状态
                        return S_OK;
                    }
                }
                cb = m_isInput
                    ? m_owner->callbacks.onMicHardwareVolumeChanged
                    : m_owner->callbacks.onEndpointHardwareVolumeChanged;
            }
            if (cb)
            {
                cb(m_globalId, volPct, muted);
            }
            return S_OK;
        }

    private:
        std::atomic<ULONG> m_refCount{ 1u };
        std::atomic<bool> m_detached{ false };
        AudioMixerEngine::Impl* m_owner{ nullptr };
        std::string m_platformUid;
        std::string m_globalId;
        bool m_isInput{ false };
    };

    struct AudioMixerEngine::Impl::DeviceNotifyBridge final : public IMMNotificationClient
    {
        explicit DeviceNotifyBridge(AudioMixerEngine::Impl* owner) noexcept
            : m_owner(owner)
        {
        }

        void Detach() noexcept
        {
            m_detached.store(true, std::memory_order_release);
        }

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override
        {
            if (!ppvObject) return E_POINTER;
            if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient))
            {
                *ppvObject = static_cast<IMMNotificationClient*>(this);
                AddRef();
                return S_OK;
            }
            *ppvObject = nullptr;
            return E_NOINTERFACE;
        }

        ULONG STDMETHODCALLTYPE AddRef() override
        {
            return m_refCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
        }

        ULONG STDMETHODCALLTYPE Release() override
        {
            ULONG const left = m_refCount.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
            if (left == 0u)
            {
                delete this;
            }
            return left;
        }

        HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR pwstrDeviceId, DWORD dwNewState) override
        {
            if (m_detached.load(std::memory_order_acquire) || !m_owner || !m_owner->running.load(std::memory_order_acquire))
            {
                return S_OK;
            }
            if (pwstrDeviceId != nullptr && dwNewState != DEVICE_STATE_ACTIVE)
            {
                HandlePossibleDisconnect(WideToUtf8(pwstrDeviceId));
            }
            RequestAsyncRefresh();
            return S_OK;
        }

        HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR pwstrDeviceId) override
        {
            (void)pwstrDeviceId;
            if (!m_detached.load(std::memory_order_acquire) && m_owner && m_owner->running.load(std::memory_order_acquire))
            {
                RequestAsyncRefresh();
            }
            return S_OK;
        }

        HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR pwstrDeviceId) override
        {
            if (m_detached.load(std::memory_order_acquire) || !m_owner || !m_owner->running.load(std::memory_order_acquire))
            {
                return S_OK;
            }
            if (pwstrDeviceId != nullptr)
            {
                HandlePossibleDisconnect(WideToUtf8(pwstrDeviceId));
            }
            RequestAsyncRefresh();
            return S_OK;
        }

        HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR pwstrDefaultDeviceId) override
        {
            if (m_detached.load(std::memory_order_acquire) || !m_owner || !m_owner->running.load(std::memory_order_acquire))
            {
                return S_OK;
            }
            if (flow == eRender && role == eConsole && pwstrDefaultDeviceId != nullptr)
            {
                std::string const newDefUid = WideToUtf8(pwstrDefaultDeviceId);
                bool shouldGuard = false;
                bool ignoreSelfLevel3Switch = false;
                uint64_t const nowMs = SteadyNowMs();
                {
                    std::lock_guard<std::mutex> lock(m_owner->stateMutex);
                    if (!m_owner->level3ActiveVirtualDefaultUid.empty()
                        && newDefUid == m_owner->level3ActiveVirtualDefaultUid)
                    {
                        // Level-3 虚拟汇流主动接管触发的系统默认设备切换：直接忽略，不改写逻辑默认设备、不触发防外放静音
                        ignoreSelfLevel3Switch = true;
                    }
                    else if (m_owner->level3BusEngaged.load(std::memory_order_acquire)
                        && !m_owner->savedUserDefaultRenderUid.empty()
                        && newDefUid == m_owner->savedUserDefaultRenderUid)
                    {
                        ignoreSelfLevel3Switch = true;
                    }
                    else
                    {
                        bool const prevWasHeadphone = IsPersonalHeadphoneOutput(m_owner->defaultRenderKind);
                        bool const changed = (!m_owner->defaultRenderPlatformUid.empty()
                            && m_owner->defaultRenderPlatformUid != newDefUid);
                        bool const btHfpGuarded = m_owner->btHeadsetGroups.ShouldSuppressDisconnectOrDegraded(
                            m_owner->defaultRenderPlatformUid, nowMs);
                        if (prevWasHeadphone && changed && !btHfpGuarded)
                        {
                            auto it = m_owner->localOutputsByUid.find(newDefUid);
                            bool const newIsSpeaker = (it == m_owner->localOutputsByUid.end())
                                || IsLoudspeakerOutput(it->second.kind);
                            if (newIsSpeaker)
                            {
                                std::string const newGlobalId = MakeDeviceGlobalId(m_owner->localHostId, newDefUid);
                                auto stIt = m_owner->desiredState.outputDevices.find(newGlobalId);
                                bool const explicitlyEnabled = (stIt != m_owner->desiredState.outputDevices.end()
                                    && !stIt->second.muted);
                                if (!explicitlyEnabled)
                                {
                                    shouldGuard = true;
                                }
                            }
                        }
                    }
                }
                if (ignoreSelfLevel3Switch)
                {
                    return S_OK;
                }
                if (shouldGuard)
                {
                    // 严禁在 IMMNotificationClient RPC 回调内同步调用 CoCreateInstance/Activate，
                    // 改为置原子标志并唤醒常驻 MTA ControlMonitorLoopWin32 立即执行静音保护
                    m_owner->antiEmbarrassmentGuardPending.store(true, std::memory_order_release);
                }
            }
            RequestAsyncRefresh();
            return S_OK;
        }

        HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR pwstrDeviceId, const PROPERTYKEY key) override
        {
            (void)pwstrDeviceId;
            if (m_detached.load(std::memory_order_acquire) || !m_owner || !m_owner->running.load(std::memory_order_acquire))
            {
                return S_OK;
            }
            if (key.pid == kPkeyDeviceFriendlyName.pid || key.pid == kPkeyAudioEndpointFormFactor.pid)
            {
                RequestAsyncRefresh();
            }
            return S_OK;
        }

    private:
        void HandlePossibleDisconnect(std::string const& platformUid)
        {
            if (platformUid.empty()) return;

            std::string globalId;
            bool isHeadphone = false;
            bool suppressedByBtHfpGuard = false;
            std::function<void(std::string const&, bool)> cb;
            uint64_t const nowMs = SteadyNowMs();
            {
                std::lock_guard<std::mutex> lock(m_owner->stateMutex);
                if (m_owner->btHeadsetGroups.ShouldSuppressDisconnectOrDegraded(platformUid, nowMs))
                {
                    // 同组蓝牙耳机 HFP 采集激活或处于 3000ms 启停保护窗内：禁止误杀防外放静音，标记 A2DP 暂不可用以触发透明 HFP 故障转移
                    suppressedByBtHfpGuard = true;
                    m_owner->btHeadsetGroups.MarkA2dpTemporarilyUnavailable(platformUid, nowMs);
                }

                // 快速置停流标志（在控制线程完成 join，不阻塞 MMDevice 通知线程）
                for (size_t i = 0; i < kMaxActiveRenderers; ++i)
                {
                    if (m_owner->renderSlots[i]
                        && m_owner->renderSlots[i]->inUse.load(std::memory_order_acquire)
                        && (m_owner->renderSlots[i]->platformUid == platformUid
                            || m_owner->renderSlots[i]->effectiveRenderUid == platformUid))
                    {
                        m_owner->renderSlots[i]->acceptingAudio.store(false, std::memory_order_release);
                        m_owner->renderSlots[i]->voluntaryStop.store(true, std::memory_order_release);
                        m_owner->renderSlots[i]->stopRequested.store(true, std::memory_order_release);
                        if (m_owner->renderSlots[i]->stopEvent)
                        {
                            ::SetEvent(m_owner->renderSlots[i]->stopEvent.Get());
                        }
                    }
                }
                if (!suppressedByBtHfpGuard)
                {
                    auto it = m_owner->localOutputsByUid.find(platformUid);
                    if (it != m_owner->localOutputsByUid.end())
                    {
                        globalId = it->second.globalId;
                        isHeadphone = IsPersonalHeadphoneOutput(it->second.kind);
                        cb = m_owner->callbacks.onOutputDeviceDisconnected;
                    }
                }
            }
            if (!suppressedByBtHfpGuard && !globalId.empty() && cb)
            {
                cb(globalId, isHeadphone);
            }
        }

        void RequestAsyncRefresh() noexcept
        {
            m_owner->catalogRefreshPending.store(true, std::memory_order_release);
            if (m_owner->controlWakeEvent)
            {
                ::SetEvent(m_owner->controlWakeEvent.Get());
            }
        }

        std::atomic<ULONG> m_refCount{ 1u };
        std::atomic<bool> m_detached{ false };
        AudioMixerEngine::Impl* m_owner{ nullptr };
    };

    // 默认输出端新音频会话到达通知桥接（回调内严禁同步调 COM，仅设原子标志并脉冲 controlWakeEvent）
    struct AudioMixerEngine::Impl::SessionNotificationBridge final : public IAudioSessionNotification
    {
        explicit SessionNotificationBridge(AudioMixerEngine::Impl* owner) noexcept
            : m_owner(owner)
        {
        }

        void Detach() noexcept
        {
            m_detached.store(true, std::memory_order_release);
        }

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override
        {
            if (!ppvObject) return E_POINTER;
            if (riid == __uuidof(IUnknown) || riid == __uuidof(IAudioSessionNotification))
            {
                *ppvObject = static_cast<IAudioSessionNotification*>(this);
                AddRef();
                return S_OK;
            }
            *ppvObject = nullptr;
            return E_NOINTERFACE;
        }

        ULONG STDMETHODCALLTYPE AddRef() override
        {
            return m_refCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
        }

        ULONG STDMETHODCALLTYPE Release() override
        {
            ULONG const left = m_refCount.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
            if (left == 0u)
            {
                delete this;
            }
            return left;
        }

        HRESULT STDMETHODCALLTYPE OnSessionCreated(IAudioSessionControl* NewSession) override
        {
            (void)NewSession;
            if (m_detached.load(std::memory_order_acquire)
                || !m_owner
                || !m_owner->running.load(std::memory_order_acquire))
            {
                return S_OK;
            }
            m_owner->sessionSuppressRescanPending.store(true, std::memory_order_release);
            m_owner->SignalControlWakeWin32();
            return S_OK;
        }

    private:
        std::atomic<ULONG> m_refCount{ 1u };
        std::atomic<bool> m_detached{ false };
        AudioMixerEngine::Impl* m_owner{ nullptr };
    };

    // =========================================================================
    // Win32 设备枚举、崩溃恢复与双向硬件音量同步
    // =========================================================================

    void AudioMixerEngine::Impl::PerformCrashRecoveryMuteRestoreWin32()
    {
        auto const rec = Config::GetAudioMuteRecovery();
        if (!rec.has_value() || rec->endpointId.empty())
        {
            return;
        }

        ScopedComInit com;
        if (!com.Ok()) return;

        ComPtr<IMMDeviceEnumerator> enumerator;
        HRESULT hr = ::CoCreateInstance(
            __uuidof(MMDeviceEnumerator),
            nullptr,
            CLSCTX_ALL,
            __uuidof(IMMDeviceEnumerator),
            reinterpret_cast<void**>(enumerator.Put()));
        if (SUCCEEDED(hr) && enumerator)
        {
            ComPtr<IMMDevice> device;
            if (SUCCEEDED(enumerator->GetDevice(rec->endpointId.c_str(), device.Put())) && device)
            {
                ComPtr<IAudioEndpointVolume> epVol;
                if (SUCCEEDED(device->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(epVol.Put()))) && epVol)
                {
                    (void)epVol->SetMute(rec->originalMuted ? TRUE : FALSE, nullptr);
                    LogAudioInfo("[Audio] restored previous crash-recovery mute state on default output endpoint.");
                }
            }
        }
        (void)Config::ClearAudioMuteRecovery();
    }

    void AudioMixerEngine::Impl::PerformCrashRecoveryDefaultRenderRestoreWin32()
    {
        auto const savedUidW = Config::GetAudioDefaultRenderRecoveryUid();
        if (!savedUidW.has_value() || savedUidW->empty())
        {
            return;
        }

        ScopedComInit com;
        if (com.Ok())
        {
            if (SetSystemDefaultRenderEndpointWin32(*savedUidW))
            {
                LogAudioInfo("[Audio] crash-recovery restored system default render endpoint from Level-3 WAL.");
            }
            else
            {
                LogAudioWarn("[Audio] crash-recovery failed to restore system default render endpoint from Level-3 WAL.");
            }
        }
        (void)Config::ClearAudioDefaultRenderRecoveryUid();
    }

    void AudioMixerEngine::Impl::ReleasePhysicalDefaultSilenceForLevel3Win32(int effectiveDefaultHwVol)
    {
        int const clampedVol = std::clamp(effectiveDefaultHwVol, 0, 100);
        if (level1MuteEngaged)
        {
            std::wstring const targetW = level1MutedEndpointW;
            level1MuteEngaged = false;
            level1MutedEndpointW.clear();
            (void)Config::ClearAudioMuteRecovery();

            if (!targetW.empty())
            {
                std::string const uidUtf8 = WideToUtf8(targetW);
                ScopedComInit com;
                if (com.Ok())
                {
                    ComPtr<IMMDeviceEnumerator> enumerator;
                    if (SUCCEEDED(::CoCreateInstance(
                            __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                            __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(enumerator.Put())))
                        && enumerator)
                    {
                        ComPtr<IMMDevice> dev;
                        if (SUCCEEDED(enumerator->GetDevice(targetW.c_str(), dev.Put())) && dev)
                        {
                            ComPtr<IAudioEndpointVolume> epVol;
                            if (SUCCEEDED(dev->Activate(
                                    __uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
                                    reinterpret_cast<void**>(epVol.Put())))
                                && epVol)
                            {
                                {
                                    std::lock_guard<std::mutex> lock(echoGuardMutex);
                                    echoGuard.RecordWrite(
                                        uidUtf8,
                                        clampedVol,
                                        false,
                                        SteadyNowMs(),
                                        SelfWriteEchoGuard::kDefaultWindowMs,
                                        SelfWriteEchoGuard::kDefaultTolerancePct,
                                        true);
                                }
                                (void)epVol->SetMute(FALSE, nullptr);
                                float const scalar = static_cast<float>(clampedVol) / 100.0f;
                                (void)epVol->SetMasterVolumeLevelScalar(scalar, nullptr);
                            }
                        }
                    }
                }
                routingCoordinator.SeedObservedHardwareState(uidUtf8, clampedVol, false);
            }
        }

        if (level2DisplayMuteEngaged)
        {
            std::function<void(std::string const&, std::string const&, bool)> cb;
            std::string dispGlobalId;
            std::string dispKey;
            {
                std::lock_guard<std::mutex> lock(stateMutex);
                cb = callbacks.onDisplayHardwareMuteRequested;
            }
            dispGlobalId = std::move(level2DisplayGlobalId);
            dispKey = std::move(level2LinkedDisplayKey);
            level2DisplayMuteEngaged = false;
            level2DisplayGlobalId.clear();
            level2LinkedDisplayKey.clear();
            if (cb)
            {
                cb(dispGlobalId, dispKey, false);
            }
        }

        loopbackProbe.Reset();
        level1WantLoopbackProbe = false;
        RestoreSuppressedDefaultSessionsWin32(true);
    }

    bool AudioMixerEngine::Impl::EnterLevel3VirtualBusWin32(
        std::string const& virtualBusUid,
        std::string const& physicalDefaultUid,
        int effectiveDefaultHwVol)
    {
        if (virtualBusUid.empty() || physicalDefaultUid.empty() || virtualBusUid == physicalDefaultUid)
        {
            return false;
        }
        if (level3BusEngaged.load(std::memory_order_acquire)
            && level3ActiveVirtualDefaultUid == virtualBusUid
            && savedUserDefaultRenderUid == physicalDefaultUid)
        {
            if (level1MuteEngaged || level2DisplayMuteEngaged)
            {
                ReleasePhysicalDefaultSilenceForLevel3Win32(effectiveDefaultHwVol);
            }
            return true;
        }
        if (level3BusEngaged.load(std::memory_order_acquire))
        {
            ExitLevel3VirtualBusWin32();
        }

        ScopedComInit com;
        if (!com.Ok())
        {
            return false;
        }

        std::wstring const wPhysDefault = Utf8ToWide(physicalDefaultUid);
        std::wstring const wVirtBus = Utf8ToWide(virtualBusUid);

        // 1. WAL 先落盘原用户物理默认渲染端点（崩溃重启 100% 自动还原）
        if (!Config::SetAudioDefaultRenderRecoveryUid(wPhysDefault))
        {
            LogAudioWarn("[Audio] Level-3 virtual bus aborted: failed to persist default-render recovery WAL.");
            return false;
        }

        // 2. 先登记 level3ActiveVirtualDefaultUid，确保随后 OnDefaultDeviceChanged 直接忽略本次自切换
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            savedUserDefaultRenderUid = physicalDefaultUid;
            level3ActiveVirtualDefaultUid = virtualBusUid;
        }

        // 3. 确保虚拟汇流端点本身满幅且未静音，避免应用输出被虚拟卡衰减或静音
        {
            ComPtr<IMMDeviceEnumerator> enumerator;
            if (SUCCEEDED(::CoCreateInstance(
                    __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                    __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(enumerator.Put())))
                && enumerator)
            {
                ComPtr<IMMDevice> virtDev;
                if (SUCCEEDED(enumerator->GetDevice(wVirtBus.c_str(), virtDev.Put())) && virtDev)
                {
                    ComPtr<IAudioEndpointVolume> epVol;
                    if (SUCCEEDED(virtDev->Activate(
                            __uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
                            reinterpret_cast<void**>(epVol.Put())))
                        && epVol)
                    {
                        {
                            std::lock_guard<std::mutex> lock(echoGuardMutex);
                            echoGuard.RecordWrite(virtualBusUid, 100, false, SteadyNowMs(),
                                SelfWriteEchoGuard::kBluetoothOrCaptureWindowMs,
                                SelfWriteEchoGuard::kBluetoothOrCaptureTolerancePct, true);
                        }
                        (void)epVol->SetMute(FALSE, nullptr);
                        (void)epVol->SetMasterVolumeLevelScalar(1.0f, nullptr);
                    }
                }
            }
        }

        // 4. 通过 IPolicyConfig::SetDefaultEndpoint(eConsole & eMultimedia) 切换系统默认播放至虚拟汇流设备
        if (!SetSystemDefaultRenderEndpointWin32(wVirtBus))
        {
            {
                std::lock_guard<std::mutex> lock(stateMutex);
                level3ActiveVirtualDefaultUid.clear();
                savedUserDefaultRenderUid.clear();
            }
            (void)Config::ClearAudioDefaultRenderRecoveryUid();
            level3BusEngaged.store(false, std::memory_order_release);
            LogAudioWarn("[Audio] Level-3 IPolicyConfig::SetDefaultEndpoint failed for virtualBus=" + virtualBusUid);
            return false;
        }

        // 5. 系统默认流已切往 virtBus，此时解除原物理默认端点 Level-1/Level-2 静音实现零漏音无缝切入
        ReleasePhysicalDefaultSilenceForLevel3Win32(effectiveDefaultHwVol);

        level3BusEngaged.store(true, std::memory_order_release);
        needsVirtualSinkHint.store(false, std::memory_order_release);
        silenceLevel.store(static_cast<int>(LocalSilenceLevel::Level3VirtualSinkParked), std::memory_order_release);
        LogAudioInfo("[Audio] Level-3 virtual bus engaged: virtualBus=" + virtualBusUid
            + " savedPhysicalDefault=" + physicalDefaultUid);
        return true;
    }

    void AudioMixerEngine::Impl::ExitLevel3VirtualBusWin32()
    {
        std::string savedUid;
        bool const wasEngaged = level3BusEngaged.load(std::memory_order_acquire);
        bool hasActiveVirtual = false;
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            savedUid = savedUserDefaultRenderUid;
            hasActiveVirtual = !level3ActiveVirtualDefaultUid.empty();
        }
        if (savedUid.empty())
        {
            if (auto walUid = Config::GetAudioDefaultRenderRecoveryUidUtf8())
            {
                savedUid = std::move(*walUid);
            }
        }
        if (!wasEngaged && savedUid.empty() && !hasActiveVirtual)
        {
            return;
        }

        if (!savedUid.empty())
        {
            ScopedComInit com;
            if (com.Ok())
            {
                if (SetSystemDefaultRenderEndpointWin32(Utf8ToWide(savedUid)))
                {
                    LogAudioInfo("[Audio] Level-3 virtual bus exited; restored physical default=" + savedUid);
                }
                else
                {
                    LogAudioWarn("[Audio] Level-3 exit failed to restore physical default=" + savedUid);
                }
            }
        }

        (void)Config::ClearAudioDefaultRenderRecoveryUid();
        level3BusEngaged.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            level3ActiveVirtualDefaultUid.clear();
            savedUserDefaultRenderUid.clear();
        }

        // 防御性收敛（RC-1A）：确保退出 Level-3 时不会残留 level1MuteEngaged 脏状态破坏后续 EvaluateThreeLevelSilenceWin32
        if (level1MuteEngaged)
        {
            std::wstring const targetW = level1MutedEndpointW;
            level1MuteEngaged = false;
            level1MutedEndpointW.clear();
            (void)Config::ClearAudioMuteRecovery();
            if (!targetW.empty())
            {
                std::string const uidUtf8 = WideToUtf8(targetW);
                ScopedComInit com;
                if (com.Ok())
                {
                    ComPtr<IMMDeviceEnumerator> enumerator;
                    if (SUCCEEDED(::CoCreateInstance(
                            __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                            __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(enumerator.Put())))
                        && enumerator)
                    {
                        ComPtr<IMMDevice> dev;
                        if (SUCCEEDED(enumerator->GetDevice(targetW.c_str(), dev.Put())) && dev)
                        {
                            ComPtr<IAudioEndpointVolume> epVol;
                            if (SUCCEEDED(dev->Activate(
                                    __uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
                                    reinterpret_cast<void**>(epVol.Put())))
                                && epVol)
                            {
                                float scalar = 0.5f;
                                (void)epVol->GetMasterVolumeLevelScalar(&scalar);
                                int const curVol = std::clamp(
                                    static_cast<int>(std::lround(static_cast<double>(scalar) * 100.0)),
                                    0,
                                    100);
                                {
                                    std::lock_guard<std::mutex> lock(echoGuardMutex);
                                    echoGuard.RecordWrite(
                                        uidUtf8,
                                        curVol,
                                        false,
                                        SteadyNowMs(),
                                        SelfWriteEchoGuard::kDefaultWindowMs,
                                        SelfWriteEchoGuard::kDefaultTolerancePct,
                                        true);
                                }
                                (void)epVol->SetMute(FALSE, nullptr);
                            }
                        }
                    }
                }
                routingCoordinator.InvalidateEndpoint(uidUtf8);
            }
        }
        loopbackProbe.Reset();
        level1WantLoopbackProbe = false;
        silenceLevel.store(static_cast<int>(LocalSilenceLevel::None), std::memory_order_release);
    }

    void AudioMixerEngine::Impl::ProbeBluetoothA2dpRecoveryWin32(uint64_t nowMs)
    {
        std::vector<std::string> dueUids;
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            dueUids = btHeadsetGroups.CollectDueA2dpRecheckUids(nowMs);
        }
        if (dueUids.empty())
        {
            return;
        }

        ScopedComInit com;
        if (!com.Ok()) return;

        ComPtr<IMMDeviceEnumerator> localEnumerator;
        IMMDeviceEnumerator* enumPtr = monitorEnumerator.Get();
        if (enumPtr == nullptr)
        {
            if (FAILED(::CoCreateInstance(
                    __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                    __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(localEnumerator.Put())))
                || !localEnumerator)
            {
                return;
            }
            enumPtr = localEnumerator.Get();
        }

        bool anyRecovered = false;
        for (auto const& a2dpUid : dueUids)
        {
            ComPtr<IMMDevice> dev;
            DWORD devState = 0u;
            if (SUCCEEDED(enumPtr->GetDevice(Utf8ToWide(a2dpUid).c_str(), dev.Put()))
                && dev
                && SUCCEEDED(dev->GetState(&devState))
                && devState == DEVICE_STATE_ACTIVE)
            {
                {
                    std::lock_guard<std::mutex> lock(stateMutex);
                    btHeadsetGroups.MarkA2dpOnline(a2dpUid, nowMs);
                }
                anyRecovered = true;
                LogAudioInfo("[Audio] Bluetooth A2DP endpoint recovered DEVICE_STATE_ACTIVE; scheduling switch-back uid=" + a2dpUid);
            }
        }

        if (anyRecovered)
        {
            catalogRefreshPending.store(true, std::memory_order_release);
            (void)routingCoordinator.SubmitRoutingUpdate();
            SignalControlWakeWin32();
        }
    }

    void AudioMixerEngine::Impl::PersistSessionMuteRecoveryWin32()
    {
        std::lock_guard<std::recursive_mutex> sessLock(sessionSuppressMutex);
        if (suppressedSessions.empty() && pendingRestoreSessions.empty())
        {
            (void)Config::ClearAudioSessionMuteRecovery();
            return;
        }
        // pendingRestoreSessions 置于前排，确保 64 条 WAL 上限截断时历史待恢复记录永不被新记录挤掉
        std::vector<Config::AudioSessionMuteRecoveryEntry> combined;
        combined.reserve(pendingRestoreSessions.size() + suppressedSessions.size());
        combined.insert(combined.end(), pendingRestoreSessions.begin(), pendingRestoreSessions.end());
        combined.insert(combined.end(), suppressedSessions.begin(), suppressedSessions.end());
        (void)Config::SetAudioSessionMuteRecovery(combined);
    }

    void AudioMixerEngine::Impl::DetachSessionNotificationBridgeWin32()
    {
        if (sessionNotifyBridge != nullptr)
        {
            sessionNotifyBridge->Detach();
            if (sessionNotifyManager)
            {
                (void)sessionNotifyManager->UnregisterSessionNotification(sessionNotifyBridge);
            }
            sessionNotifyBridge->Release();
            sessionNotifyBridge = nullptr;
        }
        sessionNotifyManager.Reset();
        sessionNotifyEndpointUid.clear();
    }

    bool AudioMixerEngine::Impl::AttachSessionNotificationBridgeWin32(
        IMMDeviceEnumerator* enumerator,
        std::string const& endpointUid)
    {
        if (endpointUid.empty())
        {
            return false;
        }
        if (sessionNotifyBridge != nullptr && sessionNotifyManager && sessionNotifyEndpointUid == endpointUid)
        {
            return true;
        }

        DetachSessionNotificationBridgeWin32();
        if (!enumerator)
        {
            return false;
        }

        std::wstring const wUid = Utf8ToWide(endpointUid);
        ComPtr<IMMDevice> dev;
        if (FAILED(enumerator->GetDevice(wUid.c_str(), dev.Put())) || !dev)
        {
            return false;
        }

        ComPtr<IAudioSessionManager2> mgr;
        if (FAILED(dev->Activate(
                __uuidof(IAudioSessionManager2),
                CLSCTX_ALL,
                nullptr,
                reinterpret_cast<void**>(mgr.Put())))
            || !mgr)
        {
            return false;
        }

        auto* bridge = new SessionNotificationBridge(this);
        if (FAILED(mgr->RegisterSessionNotification(bridge)))
        {
            bridge->Release();
            return false;
        }

        // 微软 WASAPI 文档强制要求：注册通知后必须立即调用一次 GetSessionEnumerator 才会激活 OnSessionCreated 推送
        ComPtr<IAudioSessionEnumerator> primeEnum;
        (void)mgr->GetSessionEnumerator(primeEnum.Put());

        sessionNotifyManager = std::move(mgr);
        sessionNotifyBridge = bridge;
        sessionNotifyEndpointUid = endpointUid;
        return true;
    }

    void AudioMixerEngine::Impl::PerformCrashRecoverySessionMuteRestoreWin32()
    {
        std::lock_guard<std::recursive_mutex> sessLock(sessionSuppressMutex);
        auto entries = Config::GetAudioSessionMuteRecovery();

        ScopedComInit com;
        if (!com.Ok()) return;

        ComPtr<IMMDeviceEnumerator> enumerator;
        HRESULT const hr = ::CoCreateInstance(
            __uuidof(MMDeviceEnumerator),
            nullptr,
            CLSCTX_ALL,
            __uuidof(IMMDeviceEnumerator),
            reinterpret_cast<void**>(enumerator.Put()));
        if (FAILED(hr) || !enumerator)
        {
            return;
        }

        // 先自愈当前默认端点上任何误被静音的 MiDisplay 自身会话（包含旧版默认会话与专属渲染会话）
        std::wstring const selfExeBaseW = GetCurrentExecutableBasenameW();
        {
            ComPtr<IMMDevice> defDev;
            if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, defDev.Put())) && defDev)
            {
                ComPtr<IAudioSessionManager2> mgr;
                if (SUCCEEDED(defDev->Activate(
                        __uuidof(IAudioSessionManager2),
                        CLSCTX_ALL,
                        nullptr,
                        reinterpret_cast<void**>(mgr.Put())))
                    && mgr)
                {
                    ComPtr<IAudioSessionEnumerator> sessEnum;
                    if (SUCCEEDED(mgr->GetSessionEnumerator(sessEnum.Put())) && sessEnum)
                    {
                        int count = 0;
                        if (SUCCEEDED(sessEnum->GetCount(&count)) && count > 0)
                        {
                            DWORD const selfPid = ::GetCurrentProcessId();
                            for (int i = 0; i < count; ++i)
                            {
                                ComPtr<IAudioSessionControl> ctrl;
                                if (FAILED(sessEnum->GetSession(i, ctrl.Put())) || !ctrl) continue;
                                ComPtr<IAudioSessionControl2> ctrl2;
                                if (FAILED(ctrl->QueryInterface(
                                        __uuidof(IAudioSessionControl2),
                                        reinterpret_cast<void**>(ctrl2.Put())))
                                    || !ctrl2)
                                {
                                    continue;
                                }
                                DWORD pid = 0u;
                                GUID groupGuid{};
                                std::wstring const sid = ExtractSessionIdWin32(ctrl2.Get());
                                bool const isOwn =
                                    (SUCCEEDED(ctrl2->GetProcessId(&pid)) && pid == selfPid)
                                    || (SUCCEEDED(ctrl->GetGroupingParam(&groupGuid))
                                        && ::IsEqualGUID(groupGuid, kMiDisplayRenderAudioSessionGuid))
                                    || IsOwnMiDisplaySessionIdentifier(sid, selfExeBaseW);
                                if (!isOwn) continue;

                                ComPtr<ISimpleAudioVolume> simpleVol;
                                if (SUCCEEDED(ctrl->QueryInterface(
                                        __uuidof(ISimpleAudioVolume),
                                        reinterpret_cast<void**>(simpleVol.Put())))
                                    && simpleVol)
                                {
                                    BOOL curMuted = FALSE;
                                    if (SUCCEEDED(simpleVol->GetMute(&curMuted)) && curMuted != FALSE)
                                    {
                                        (void)simpleVol->SetMute(FALSE, nullptr);
                                        (void)simpleVol->SetMasterVolume(1.0f, nullptr);
                                        LogAudioInfo("[Audio] startup self-healed muted MiDisplay audio session.");
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }

        if (entries.empty())
        {
            return;
        }

        std::map<std::wstring, std::vector<std::wstring>> sessionsByEndpoint;
        for (auto const& e : entries)
        {
            std::wstring ep = NormalizeRecoveryFieldW(e.endpointId);
            std::wstring sid = NormalizeRecoveryFieldW(e.sessionId);
            if (!ep.empty() && !sid.empty())
            {
                sessionsByEndpoint[std::move(ep)].push_back(std::move(sid));
            }
        }

        size_t restoredCount = 0u;
        std::vector<Config::AudioSessionMuteRecoveryEntry> remaining;
        for (auto const& [epIdW, targetSids] : sessionsByEndpoint)
        {
            std::vector<bool> matched(targetSids.size(), false);
            ComPtr<IMMDevice> dev;
            if (SUCCEEDED(enumerator->GetDevice(epIdW.c_str(), dev.Put())) && dev)
            {
                ComPtr<IAudioSessionManager2> mgr;
                if (SUCCEEDED(dev->Activate(
                        __uuidof(IAudioSessionManager2),
                        CLSCTX_ALL,
                        nullptr,
                        reinterpret_cast<void**>(mgr.Put())))
                    && mgr)
                {
                    ComPtr<IAudioSessionEnumerator> sessEnum;
                    if (SUCCEEDED(mgr->GetSessionEnumerator(sessEnum.Put())) && sessEnum)
                    {
                        int count = 0;
                        if (SUCCEEDED(sessEnum->GetCount(&count)) && count > 0)
                        {
                            for (int i = 0; i < count; ++i)
                            {
                                ComPtr<IAudioSessionControl> ctrl;
                                if (FAILED(sessEnum->GetSession(i, ctrl.Put())) || !ctrl) continue;
                                ComPtr<IAudioSessionControl2> ctrl2;
                                if (FAILED(ctrl->QueryInterface(
                                        __uuidof(IAudioSessionControl2),
                                        reinterpret_cast<void**>(ctrl2.Put())))
                                    || !ctrl2)
                                {
                                    continue;
                                }
                                std::wstring const sid = ExtractSessionIdWin32(ctrl2.Get());
                                if (sid.empty()) continue;

                                bool anyHit = false;
                                for (size_t idx = 0u; idx < targetSids.size(); ++idx)
                                {
                                    if (targetSids[idx] == sid)
                                    {
                                        anyHit = true;
                                        break;
                                    }
                                }
                                if (!anyHit) continue;

                                ComPtr<ISimpleAudioVolume> simpleVol;
                                if (SUCCEEDED(ctrl->QueryInterface(
                                        __uuidof(ISimpleAudioVolume),
                                        reinterpret_cast<void**>(simpleVol.Put())))
                                    && simpleVol)
                                {
                                    if (SUCCEEDED(simpleVol->SetMute(FALSE, &kMiDisplaySessionMuteEventContext)))
                                    {
                                        for (size_t idx = 0u; idx < targetSids.size(); ++idx)
                                        {
                                            if (targetSids[idx] == sid)
                                            {
                                                matched[idx] = true;
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }

            for (size_t idx = 0u; idx < targetSids.size(); ++idx)
            {
                if (matched[idx])
                {
                    ++restoredCount;
                }
                else
                {
                    Config::AudioSessionMuteRecoveryEntry rec{ epIdW, targetSids[idx] };
                    if (std::find(remaining.begin(), remaining.end(), rec) == remaining.end())
                    {
                        remaining.push_back(std::move(rec));
                    }
                }
            }
        }

        for (auto& rec : remaining)
        {
            if (std::find(pendingRestoreSessions.begin(), pendingRestoreSessions.end(), rec)
                == pendingRestoreSessions.end())
            {
                pendingRestoreSessions.push_back(std::move(rec));
            }
        }
        PersistSessionMuteRecoveryWin32();

        LogAudioInfo("[Audio] crash-recovery session mute restore: restored="
            + std::to_string(restoredCount)
            + " pending=" + std::to_string(pendingRestoreSessions.size()));

        if (!pendingRestoreSessions.empty())
        {
            ComPtr<IMMDevice> defDev;
            if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, defDev.Put())) && defDev)
            {
                ScopedCoTaskMemWStr rawDefId;
                if (SUCCEEDED(defDev->GetId(rawDefId.Put())) && rawDefId)
                {
                    (void)AttachSessionNotificationBridgeWin32(enumerator.Get(), WideToUtf8(rawDefId.Get()));
                }
            }
        }
    }

    void AudioMixerEngine::Impl::ScanAndSuppressDefaultSessionsWin32()
    {
        std::lock_guard<std::recursive_mutex> sessLock(sessionSuppressMutex);
        if (!sessionSuppressActive || suppressedSessionEndpointUid.empty())
        {
            return;
        }

        ScopedComInit com;
        if (!com.Ok()) return;

        ComPtr<IMMDeviceEnumerator> localEnumerator;
        IMMDeviceEnumerator* enumPtr = monitorEnumerator.Get();
        if (enumPtr == nullptr)
        {
            if (FAILED(::CoCreateInstance(
                    __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                    __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(localEnumerator.Put())))
                || !localEnumerator)
            {
                return;
            }
            enumPtr = localEnumerator.Get();
        }

        (void)AttachSessionNotificationBridgeWin32(enumPtr, suppressedSessionEndpointUid);

        ComPtr<IAudioSessionEnumerator> sessEnum;
        if (sessionNotifyManager && sessionNotifyEndpointUid == suppressedSessionEndpointUid)
        {
            (void)sessionNotifyManager->GetSessionEnumerator(sessEnum.Put());
        }
        if (!sessEnum)
        {
            std::wstring const wUid = Utf8ToWide(suppressedSessionEndpointUid);
            ComPtr<IMMDevice> dev;
            ComPtr<IAudioSessionManager2> mgr;
            if (SUCCEEDED(enumPtr->GetDevice(wUid.c_str(), dev.Put())) && dev
                && SUCCEEDED(dev->Activate(
                    __uuidof(IAudioSessionManager2),
                    CLSCTX_ALL,
                    nullptr,
                    reinterpret_cast<void**>(mgr.Put())))
                && mgr)
            {
                (void)mgr->GetSessionEnumerator(sessEnum.Put());
            }
        }
        if (!sessEnum)
        {
            return;
        }

        int count = 0;
        if (FAILED(sessEnum->GetCount(&count)) || count <= 0)
        {
            return;
        }

        DWORD const selfPid = ::GetCurrentProcessId();
        std::wstring const selfExeBaseW = GetCurrentExecutableBasenameW();
        std::wstring const epIdW = NormalizeRecoveryFieldW(Utf8ToWide(suppressedSessionEndpointUid));
        if (epIdW.empty())
        {
            return;
        }

        size_t newlySuppressed = 0u;
        size_t reEnforced = 0u;
        size_t selfSkipped = 0u;
        for (int i = 0; i < count; ++i)
        {
            ComPtr<IAudioSessionControl> ctrl;
            if (FAILED(sessEnum->GetSession(i, ctrl.Put())) || !ctrl) continue;

            AudioSessionState sessState = AudioSessionStateInactive;
            if (SUCCEEDED(ctrl->GetState(&sessState)) && sessState == AudioSessionStateExpired)
            {
                continue;
            }

            ComPtr<IAudioSessionControl2> ctrl2;
            if (FAILED(ctrl->QueryInterface(
                    __uuidof(IAudioSessionControl2),
                    reinterpret_cast<void**>(ctrl2.Put())))
                || !ctrl2)
            {
                continue;
            }

            std::wstring const sid = ExtractSessionIdWin32(ctrl2.Get());
            DWORD pid = 0u;
            GUID groupGuid{};
            bool const isOwnSession =
                (SUCCEEDED(ctrl2->GetProcessId(&pid)) && pid == selfPid)
                || (SUCCEEDED(ctrl->GetGroupingParam(&groupGuid))
                    && ::IsEqualGUID(groupGuid, kMiDisplayRenderAudioSessionGuid))
                || IsOwnMiDisplaySessionIdentifier(sid, selfExeBaseW);
            if (isOwnSession)
            {
                // 永不静音 MiDisplay 自身渲染流（含 --ui 子进程与专属渲染 GUID），如被外部/旧版误静音则立即自愈
                ++selfSkipped;
                ComPtr<ISimpleAudioVolume> ownVol;
                if (SUCCEEDED(ctrl->QueryInterface(
                        __uuidof(ISimpleAudioVolume),
                        reinterpret_cast<void**>(ownVol.Put())))
                    && ownVol)
                {
                    BOOL ownMuted = FALSE;
                    if (SUCCEEDED(ownVol->GetMute(&ownMuted)) && ownMuted != FALSE)
                    {
                        (void)ownVol->SetMute(FALSE, nullptr);
                        (void)ownVol->SetMasterVolume(1.0f, nullptr);
                        LogAudioInfo("[Audio] self-healed muted MiDisplay render session during default suppression.");
                    }
                }
                continue;
            }

            if (sid.empty())
            {
                continue;
            }

            ComPtr<ISimpleAudioVolume> simpleVol;
            if (FAILED(ctrl->QueryInterface(
                    __uuidof(ISimpleAudioVolume),
                    reinterpret_cast<void**>(simpleVol.Put())))
                || !simpleVol)
            {
                continue;
            }

            Config::AudioSessionMuteRecoveryEntry const entry{ epIdW, sid };
            bool const alreadySuppressed = std::find(
                suppressedSessions.begin(), suppressedSessions.end(), entry) != suppressedSessions.end();
            if (alreadySuppressed)
            {
                BOOL curMuted = FALSE;
                if (SUCCEEDED(simpleVol->GetMute(&curMuted)) && curMuted == FALSE)
                {
                    if (SUCCEEDED(simpleVol->SetMute(TRUE, &kMiDisplaySessionMuteEventContext)))
                    {
                        ++reEnforced;
                    }
                }
                continue;
            }

            // 若该会话原属 pendingRestoreSessions（历史由本引擎静音），无缝接管入 suppressedSessions 保持静音
            auto pendIt = std::find(pendingRestoreSessions.begin(), pendingRestoreSessions.end(), entry);
            if (pendIt != pendingRestoreSessions.end())
            {
                pendingRestoreSessions.erase(pendIt);
                suppressedSessions.push_back(entry);
                PersistSessionMuteRecoveryWin32();
                (void)simpleVol->SetMute(TRUE, &kMiDisplaySessionMuteEventContext);
                ++newlySuppressed;
                continue;
            }

            BOOL origMuted = FALSE;
            if (FAILED(simpleVol->GetMute(&origMuted)))
            {
                continue;
            }
            if (origMuted != FALSE)
            {
                // 用户原本已手动静音该应用会话：严禁修改或记录，避免退出时误解静音
                continue;
            }

            // WAL 容量硬守卫：总条数已达 64 上限时严禁静音无法写入 WAL 的新会话，确保崩溃 100% 可恢复
            if (suppressedSessions.size() + pendingRestoreSessions.size() >= Config::kMaxAudioSessionMuteRecoveryEntries)
            {
                auto const dec = logThrottler.ShouldLog("session_suppress_wal_cap", "cap64", SteadyNowMs());
                if (dec.shouldEmit)
                {
                    LogAudioWarn("[Audio] session mute recovery WAL reached 64-entry cap; skipping additional session mute.");
                }
                continue;
            }

            // WAL 先落盘再静音，崩溃重启 100% 自愈
            suppressedSessions.push_back(entry);
            PersistSessionMuteRecoveryWin32();
            HRESULT const hrMute = simpleVol->SetMute(TRUE, &kMiDisplaySessionMuteEventContext);
            if (SUCCEEDED(hrMute))
            {
                ++newlySuppressed;
            }
            else
            {
                auto it = std::find(suppressedSessions.begin(), suppressedSessions.end(), entry);
                if (it != suppressedSessions.end())
                {
                    suppressedSessions.erase(it);
                    PersistSessionMuteRecoveryWin32();
                }
                LogAudioWarn("[Audio] failed to suppress default audio session hr="
                    + FormatAudioHResult(static_cast<uint32_t>(hrMute)));
            }
        }

        if (newlySuppressed > 0u || reEnforced > 0u)
        {
            LogAudioInfo("[Audio] default-output non-self session suppression: newlyMuted="
                + std::to_string(newlySuppressed)
                + " reEnforced=" + std::to_string(reEnforced)
                + " selfSkipped=" + std::to_string(selfSkipped)
                + " tracked=" + std::to_string(suppressedSessions.size()));
        }
    }

    void AudioMixerEngine::Impl::ProcessPendingSessionRestoresWin32()
    {
        std::lock_guard<std::recursive_mutex> sessLock(sessionSuppressMutex);
        if (pendingRestoreSessions.empty())
        {
            return;
        }

        ScopedComInit com;
        if (!com.Ok()) return;

        ComPtr<IMMDeviceEnumerator> localEnumerator;
        IMMDeviceEnumerator* enumPtr = monitorEnumerator.Get();
        if (enumPtr == nullptr)
        {
            if (FAILED(::CoCreateInstance(
                    __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                    __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(localEnumerator.Put())))
                || !localEnumerator)
            {
                return;
            }
            enumPtr = localEnumerator.Get();
        }

        std::wstring const activeSuppressedEpW = sessionSuppressActive
            ? NormalizeRecoveryFieldW(Utf8ToWide(suppressedSessionEndpointUid))
            : std::wstring{};

        std::map<std::wstring, std::vector<std::wstring>> byEndpoint;
        for (auto const& e : pendingRestoreSessions)
        {
            if (!activeSuppressedEpW.empty() && e.endpointId == activeSuppressedEpW)
            {
                // 当前正在抑制该端点，不在此处解静音（交由 ScanAndSuppressDefaultSessionsWin32 接管）
                continue;
            }
            byEndpoint[e.endpointId].push_back(e.sessionId);
        }

        if (byEndpoint.empty())
        {
            return;
        }

        std::vector<Config::AudioSessionMuteRecoveryEntry> restored;
        for (auto const& [epIdW, targetSids] : byEndpoint)
        {
            ComPtr<IMMDevice> dev;
            if (FAILED(enumPtr->GetDevice(epIdW.c_str(), dev.Put())) || !dev) continue;
            ComPtr<IAudioSessionManager2> mgr;
            if (FAILED(dev->Activate(
                    __uuidof(IAudioSessionManager2),
                    CLSCTX_ALL,
                    nullptr,
                    reinterpret_cast<void**>(mgr.Put())))
                || !mgr)
            {
                continue;
            }
            ComPtr<IAudioSessionEnumerator> sessEnum;
            if (FAILED(mgr->GetSessionEnumerator(sessEnum.Put())) || !sessEnum) continue;

            int count = 0;
            if (FAILED(sessEnum->GetCount(&count)) || count <= 0) continue;

            for (int i = 0; i < count; ++i)
            {
                ComPtr<IAudioSessionControl> ctrl;
                if (FAILED(sessEnum->GetSession(i, ctrl.Put())) || !ctrl) continue;
                ComPtr<IAudioSessionControl2> ctrl2;
                if (FAILED(ctrl->QueryInterface(
                        __uuidof(IAudioSessionControl2),
                        reinterpret_cast<void**>(ctrl2.Put())))
                    || !ctrl2)
                {
                    continue;
                }
                std::wstring const sid = ExtractSessionIdWin32(ctrl2.Get());
                if (sid.empty()) continue;
                if (std::find(targetSids.begin(), targetSids.end(), sid) == targetSids.end()) continue;

                ComPtr<ISimpleAudioVolume> simpleVol;
                if (SUCCEEDED(ctrl->QueryInterface(
                        __uuidof(ISimpleAudioVolume),
                        reinterpret_cast<void**>(simpleVol.Put())))
                    && simpleVol)
                {
                    if (SUCCEEDED(simpleVol->SetMute(FALSE, &kMiDisplaySessionMuteEventContext)))
                    {
                        Config::AudioSessionMuteRecoveryEntry rec{ epIdW, sid };
                        if (std::find(restored.begin(), restored.end(), rec) == restored.end())
                        {
                            restored.push_back(std::move(rec));
                        }
                    }
                }
            }
        }

        if (!restored.empty())
        {
            pendingRestoreSessions.erase(
                std::remove_if(
                    pendingRestoreSessions.begin(),
                    pendingRestoreSessions.end(),
                    [&](Config::AudioSessionMuteRecoveryEntry const& e) {
                        return std::find(restored.begin(), restored.end(), e) != restored.end();
                    }),
                pendingRestoreSessions.end());
            PersistSessionMuteRecoveryWin32();
            LogAudioInfo("[Audio] restored reopened pending audio sessions: count="
                + std::to_string(restored.size())
                + " remaining=" + std::to_string(pendingRestoreSessions.size()));
        }

        if (pendingRestoreSessions.empty() && !sessionSuppressActive)
        {
            DetachSessionNotificationBridgeWin32();
        }
    }

    void AudioMixerEngine::Impl::RestoreSuppressedDefaultSessionsWin32(bool isShutdownOrEndpointSwitch)
    {
        std::lock_guard<std::recursive_mutex> sessLock(sessionSuppressMutex);
        if (!sessionSuppressActive
            && suppressedSessions.empty()
            && suppressedSessionEndpointUid.empty()
            && (!isShutdownOrEndpointSwitch || (pendingRestoreSessions.empty() && sessionNotifyBridge == nullptr)))
        {
            return;
        }

        ScopedComInit com;
        ComPtr<IMMDeviceEnumerator> localEnumerator;
        IMMDeviceEnumerator* enumPtr = monitorEnumerator.Get();
        if (enumPtr == nullptr && com.Ok())
        {
            (void)::CoCreateInstance(
                __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(localEnumerator.Put()));
            enumPtr = localEnumerator.Get();
        }

        size_t restoredCount = 0u;
        size_t movedToPendingCount = 0u;

        if (!suppressedSessions.empty())
        {
            std::map<std::wstring, std::vector<std::wstring>> byEndpoint;
            for (auto const& e : suppressedSessions)
            {
                byEndpoint[e.endpointId].push_back(e.sessionId);
            }

            for (auto const& [epIdW, targetSids] : byEndpoint)
            {
                std::vector<bool> matched(targetSids.size(), false);
                if (enumPtr != nullptr)
                {
                    ComPtr<IMMDevice> dev;
                    if (SUCCEEDED(enumPtr->GetDevice(epIdW.c_str(), dev.Put())) && dev)
                    {
                        ComPtr<IAudioSessionManager2> mgr;
                        if (SUCCEEDED(dev->Activate(
                                __uuidof(IAudioSessionManager2),
                                CLSCTX_ALL,
                                nullptr,
                                reinterpret_cast<void**>(mgr.Put())))
                            && mgr)
                        {
                            ComPtr<IAudioSessionEnumerator> sessEnum;
                            if (SUCCEEDED(mgr->GetSessionEnumerator(sessEnum.Put())) && sessEnum)
                            {
                                int count = 0;
                                if (SUCCEEDED(sessEnum->GetCount(&count)) && count > 0)
                                {
                                    for (int i = 0; i < count; ++i)
                                    {
                                        ComPtr<IAudioSessionControl> ctrl;
                                        if (FAILED(sessEnum->GetSession(i, ctrl.Put())) || !ctrl) continue;
                                        ComPtr<IAudioSessionControl2> ctrl2;
                                        if (FAILED(ctrl->QueryInterface(
                                                __uuidof(IAudioSessionControl2),
                                                reinterpret_cast<void**>(ctrl2.Put())))
                                            || !ctrl2)
                                        {
                                            continue;
                                        }
                                        std::wstring const sid = ExtractSessionIdWin32(ctrl2.Get());
                                        if (sid.empty()) continue;

                                        bool anyHit = false;
                                        for (size_t idx = 0u; idx < targetSids.size(); ++idx)
                                        {
                                            if (targetSids[idx] == sid)
                                            {
                                                anyHit = true;
                                                break;
                                            }
                                        }
                                        if (!anyHit) continue;

                                        ComPtr<ISimpleAudioVolume> simpleVol;
                                        if (SUCCEEDED(ctrl->QueryInterface(
                                                __uuidof(ISimpleAudioVolume),
                                                reinterpret_cast<void**>(simpleVol.Put())))
                                            && simpleVol)
                                        {
                                            if (SUCCEEDED(simpleVol->SetMute(FALSE, &kMiDisplaySessionMuteEventContext)))
                                            {
                                                for (size_t idx = 0u; idx < targetSids.size(); ++idx)
                                                {
                                                    if (targetSids[idx] == sid)
                                                    {
                                                        matched[idx] = true;
                                                    }
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }

                for (size_t idx = 0u; idx < targetSids.size(); ++idx)
                {
                    if (matched[idx])
                    {
                        ++restoredCount;
                    }
                    else
                    {
                        // 抑制期间已关闭的应用：转入 pendingRestoreSessions 等待下次打开自动恢复
                        Config::AudioSessionMuteRecoveryEntry rec{ epIdW, targetSids[idx] };
                        if (std::find(pendingRestoreSessions.begin(), pendingRestoreSessions.end(), rec)
                            == pendingRestoreSessions.end())
                        {
                            pendingRestoreSessions.push_back(std::move(rec));
                            ++movedToPendingCount;
                        }
                    }
                }
            }
        }

        suppressedSessions.clear();
        suppressedSessionEndpointUid.clear();
        sessionSuppressActive = false;

        if (isShutdownOrEndpointSwitch && !pendingRestoreSessions.empty())
        {
            ProcessPendingSessionRestoresWin32();
        }

        PersistSessionMuteRecoveryWin32();

        if (isShutdownOrEndpointSwitch || pendingRestoreSessions.empty())
        {
            DetachSessionNotificationBridgeWin32();
        }

        if (restoredCount > 0u || movedToPendingCount > 0u)
        {
            LogAudioInfo("[Audio] restored suppressed default audio sessions: restored="
                + std::to_string(restoredCount)
                + " pending=" + std::to_string(pendingRestoreSessions.size()));
        }
    }

    void AudioMixerEngine::Impl::EvaluateDefaultSessionSuppressionWin32(bool shouldSuppress)
    {
        std::lock_guard<std::recursive_mutex> sessLock(sessionSuppressMutex);
        if (!shouldSuppress)
        {
            if (sessionSuppressActive || !suppressedSessions.empty() || !suppressedSessionEndpointUid.empty())
            {
                RestoreSuppressedDefaultSessionsWin32(false);
            }
            return;
        }

        std::string defUid;
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            defUid = defaultRenderPlatformUid;
        }
        if (defUid.empty())
        {
            if (sessionSuppressActive || !suppressedSessions.empty())
            {
                RestoreSuppressedDefaultSessionsWin32(false);
            }
            return;
        }

        if (!suppressedSessionEndpointUid.empty() && suppressedSessionEndpointUid != defUid)
        {
            RestoreSuppressedDefaultSessionsWin32(true);
        }

        sessionSuppressActive = true;
        suppressedSessionEndpointUid = defUid;
        ScanAndSuppressDefaultSessionsWin32();
    }

    void AudioMixerEngine::Impl::DetachAllEndpointVolumeCallbacksWin32()
    {
        std::lock_guard<std::mutex> lock(volMonitorMutex);
        for (auto& item : monitoredVolumes)
        {
            if (item.callback != nullptr)
            {
                item.callback->Detach();
                if (item.endpointVol)
                {
                    (void)item.endpointVol->UnregisterControlChangeNotify(item.callback);
                }
                item.callback->Release();
                item.callback = nullptr;
            }
            item.endpointVol.Reset();
        }
        monitoredVolumes.clear();
    }

    void AudioMixerEngine::Impl::AttachEndpointVolumeCallbacksWin32(IMMDeviceEnumerator* enumerator)
    {
        DetachAllEndpointVolumeCallbacksWin32();
        if (!enumerator) return;

        std::vector<AudioEndpointDescriptor> outputsCopy;
        std::vector<AudioEndpointDescriptor> micsCopy;
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            outputsCopy = localCatalog.outputs;
            micsCopy = localCatalog.mics;
        }

        auto attachList = [&](std::vector<AudioEndpointDescriptor> const& list, bool isInput) {
            for (auto const& epDesc : list)
            {
                if (epDesc.platformUid.empty()) continue;
                std::wstring const wUid = Utf8ToWide(epDesc.platformUid);
                ComPtr<IMMDevice> dev;
                if (FAILED(enumerator->GetDevice(wUid.c_str(), dev.Put())) || !dev)
                {
                    continue;
                }
                ComPtr<IAudioEndpointVolume> epVol;
                if (FAILED(dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(epVol.Put()))) || !epVol)
                {
                    continue;
                }

                auto* cb = new EndpointVolBridge(this, epDesc.platformUid, epDesc.globalId, isInput);
                if (SUCCEEDED(epVol->RegisterControlChangeNotify(cb)))
                {
                    MonitoredEndpointVol entry{};
                    entry.platformUid = epDesc.platformUid;
                    entry.endpointVol = std::move(epVol);
                    entry.callback = cb;
                    monitoredVolumes.push_back(std::move(entry));
                }
                else
                {
                    cb->Release();
                }
            }
        };

        std::lock_guard<std::mutex> lock(volMonitorMutex);
        attachList(outputsCopy, false);
        attachList(micsCopy, true);
    }

    void AudioMixerEngine::Impl::RefreshLocalCatalogWin32(bool notifyCallback)
    {
        ScopedComInit com;
        if (!com.Ok()) return;

        ComPtr<IMMDeviceEnumerator> enumerator;
        HRESULT hr = ::CoCreateInstance(
            __uuidof(MMDeviceEnumerator),
            nullptr,
            CLSCTX_ALL,
            __uuidof(IMMDeviceEnumerator),
            reinterpret_cast<void**>(enumerator.Put()));
        if (FAILED(hr) || !enumerator)
        {
            return;
        }

        // 查询默认输出设备 ID
        std::string newDefaultRenderUid;
        {
            ComPtr<IMMDevice> defDev;
            if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, defDev.Put())) && defDev)
            {
                LPWSTR rawId = nullptr;
                if (SUCCEEDED(defDev->GetId(&rawId)) && rawId != nullptr)
                {
                    newDefaultRenderUid = WideToUtf8(rawId);
                    ::CoTaskMemFree(rawId);
                }
            }
        }

        std::string hostIdCopy;
        std::string hostShortCopy;
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            hostIdCopy = localHostId;
            hostShortCopy = localHostShortName;
        }

        std::vector<AudioEndpointDescriptor> mics;
        std::vector<AudioEndpointDescriptor> outputs;
        std::map<std::string, AudioEndpointDescriptor> outByUid;
        std::map<std::string, AudioEndpointDescriptor> micByUid;
        std::map<std::string, LocalEndpointOsState> osStatesByUid;
        std::map<std::string, LocalEndpointOsState> micOsStatesByUid;
        std::map<std::string, bool> micHwVolSupportedByUid;
        std::map<std::string, LocalSpeakerHardwareHint> hwHintsByUid;

        auto probeDisplayJackHints = [](IMMDevice* dev, LocalSpeakerHardwareHint& hint) {
            if (!dev) return;
            ComPtr<IDeviceTopology> topo;
            if (FAILED(dev->Activate(
                    __uuidof(IDeviceTopology),
                    CLSCTX_INPROC_SERVER,
                    nullptr,
                    reinterpret_cast<void**>(topo.Put())))
                || !topo)
            {
                return;
            }

            UINT connCount = 0u;
            if (FAILED(topo->GetConnectorCount(&connCount)) || connCount == 0u)
            {
                connCount = 1u;
            }

            bool capturedKsDeviceId = false;
            bool capturedJackDesc = false;
            for (UINT ci = 0u; ci < connCount; ++ci)
            {
                ComPtr<IConnector> conn;
                if (FAILED(topo->GetConnector(ci, conn.Put())) || !conn)
                {
                    continue;
                }

                if (!capturedKsDeviceId)
                {
                    LPWSTR rawConnDevId = nullptr;
                    if (SUCCEEDED(conn->GetDeviceIdConnectedTo(&rawConnDevId)) && rawConnDevId != nullptr)
                    {
                        std::string connDevId = WideToUtf8(rawConnDevId);
                        ::CoTaskMemFree(rawConnDevId);
                        if (!connDevId.empty())
                        {
                            hint.pnpInstanceId = std::move(connDevId);
                            capturedKsDeviceId = true;
                        }
                    }
                }

                ComPtr<IConnector> peerConn;
                if (FAILED(conn->GetConnectedTo(peerConn.Put())) || !peerConn)
                {
                    continue;
                }
                ComPtr<IPart> peerPart;
                if (FAILED(peerConn->QueryInterface(
                        __uuidof(IPart),
                        reinterpret_cast<void**>(peerPart.Put())))
                    || !peerPart)
                {
                    continue;
                }

                // 优先通过 IKsJackSinkInformation 获取权威 HDMI / DisplayPort 接口、ELD SinkDescription、EDID IDs 与 PortId
                ComPtr<IKsJackSinkInformation> sinkInfoIf;
                if (SUCCEEDED(peerPart->Activate(
                        CLSCTX_INPROC_SERVER,
                        __uuidof(IKsJackSinkInformation),
                        reinterpret_cast<void**>(sinkInfoIf.Put())))
                    && sinkInfoIf)
                {
                    KSJACK_SINK_INFORMATION sinkInfo{};
                    if (SUCCEEDED(sinkInfoIf->GetJackSinkInformation(&sinkInfo)))
                    {
                        hint.hasJackSinkInfo = true;
                        if (sinkInfo.ConnType == KSJACK_SINK_CONNECTIONTYPE_HDMI)
                        {
                            hint.jackConnType = "hdmi";
                            hint.transportFamily = "hdmi";
                        }
                        else if (sinkInfo.ConnType == KSJACK_SINK_CONNECTIONTYPE_DISPLAYPORT)
                        {
                            hint.jackConnType = "dp";
                            hint.transportFamily = "dp";
                        }
                        hint.edidManufacturerId = static_cast<uint16_t>(sinkInfo.ManufacturerId);
                        hint.edidProductCodeId = static_cast<uint16_t>(sinkInfo.ProductId);
                        hint.sinkPortLuid =
                            (static_cast<uint64_t>(static_cast<uint32_t>(sinkInfo.PortId.HighPart)) << 32)
                            | static_cast<uint64_t>(static_cast<uint32_t>(sinkInfo.PortId.LowPart));

                        if (sinkInfo.SinkDescriptionLength > 0u)
                        {
                            size_t const maxChars = std::size(sinkInfo.SinkDescription);
                            size_t sinkLen = (std::min)(
                                static_cast<size_t>(sinkInfo.SinkDescriptionLength),
                                maxChars);
                            while (sinkLen > 0u && sinkInfo.SinkDescription[sinkLen - 1u] == L'\0')
                            {
                                --sinkLen;
                            }
                            if (sinkLen > 0u)
                            {
                                hint.sinkDescription = WideToUtf8(std::wstring(sinkInfo.SinkDescription, sinkLen));
                                if (hint.deviceDesc.empty())
                                {
                                    hint.deviceDesc = hint.sinkDescription;
                                }
                            }
                        }
                    }
                }

                // 读取 IKsJackDescription 仅供诊断展示（严禁按 GeoLocation == eGeoLocHDMI 推断 transportFamily）
                if (!capturedJackDesc)
                {
                    ComPtr<IKsJackDescription> jackDesc;
                    if (SUCCEEDED(peerPart->Activate(
                            CLSCTX_INPROC_SERVER,
                            __uuidof(IKsJackDescription),
                            reinterpret_cast<void**>(jackDesc.Put())))
                        && jackDesc)
                    {
                        UINT jackCount = 0u;
                        if (SUCCEEDED(jackDesc->GetJackCount(&jackCount)) && jackCount > 0u)
                        {
                            KSJACK_DESCRIPTION jDesc{};
                            if (SUCCEEDED(jackDesc->GetJackDescription(0u, &jDesc)))
                            {
                                hint.jackConnectionType = static_cast<uint32_t>(jDesc.ConnectionType);
                                hint.jackGeoLocation = static_cast<uint32_t>(jDesc.GeoLocation);
                                capturedJackDesc = true;
                            }
                        }
                    }
                }

                if (hint.hasJackSinkInfo)
                {
                    break;
                }
            }
        };

        int bestVirtualMicPrio = 999;
        std::string bestVirtualMicUid;
        std::string bestVirtualMicName;

        int bestSilentSinkPrio = 999;
        std::string bestSilentSinkUid;
        std::vector<VirtualRenderEndpointCandidate> virtCandidates;
        std::vector<BluetoothHeadsetEndpointInfo> btEndpoints;

        auto enumerateFlow = [&](EDataFlow flow, bool isInput) {
            ComPtr<IMMDeviceCollection> collection;
            if (FAILED(enumerator->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, collection.Put())) || !collection)
            {
                return;
            }
            UINT count = 0;
            if (FAILED(collection->GetCount(&count))) return;

            for (UINT i = 0; i < count; ++i)
            {
                ComPtr<IMMDevice> dev;
                if (FAILED(collection->Item(i, dev.Put())) || !dev) continue;

                LPWSTR rawId = nullptr;
                if (FAILED(dev->GetId(&rawId)) || rawId == nullptr) continue;
                std::string const uid = WideToUtf8(rawId);
                ::CoTaskMemFree(rawId);

                std::string friendlyName;
                std::string pnpInstanceFallback;
                uint32_t formFactor = kAudioFormFactorUnknown;
                LocalSpeakerHardwareHint hwHint{};
                ComPtr<IPropertyStore> store;
                if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, store.Put())) && store)
                {
                    PropVariantGuard pvName;
                    if (SUCCEEDED(store->GetValue(kPkeyDeviceFriendlyName, pvName.Get()))
                        && pvName.Value().vt == VT_LPWSTR
                        && pvName.Value().pwszVal != nullptr)
                    {
                        friendlyName = WideToUtf8(pvName.Value().pwszVal);
                    }
                    PropVariantGuard pvForm;
                    if (SUCCEEDED(store->GetValue(kPkeyAudioEndpointFormFactor, pvForm.Get()))
                        && pvForm.Value().vt == VT_UI4)
                    {
                        formFactor = pvForm.Value().ulVal;
                    }
                    // 对 eRender 和 eCapture 全量读取 ContainerID 与 DeviceDesc（用于蓝牙耳机 A2DP/HFP 编组及虚拟声卡去重）
                    PropVariantGuard pvContainer;
                    if (SUCCEEDED(store->GetValue(kPkeyDeviceContainerId, pvContainer.Get())))
                    {
                        if (pvContainer.Value().vt == VT_CLSID && pvContainer.Value().puuid != nullptr)
                        {
                            hwHint.containerId = FormatGuidNormalizedWin32(*pvContainer.Value().puuid);
                        }
                        else if (pvContainer.Value().vt == VT_LPWSTR && pvContainer.Value().pwszVal != nullptr)
                        {
                            hwHint.containerId = NormalizeContainerIdUtf8(WideToUtf8(pvContainer.Value().pwszVal));
                        }
                    }
                    PropVariantGuard pvDesc;
                    if (SUCCEEDED(store->GetValue(kPkeyDeviceDeviceDesc, pvDesc.Get()))
                        && pvDesc.Value().vt == VT_LPWSTR
                        && pvDesc.Value().pwszVal != nullptr)
                    {
                        hwHint.deviceDesc = WideToUtf8(pvDesc.Value().pwszVal);
                    }
                    PropVariantGuard pvIfaceName;
                    if (SUCCEEDED(store->GetValue(kPkeyDeviceInterfaceFriendlyName, pvIfaceName.Get()))
                        && pvIfaceName.Value().vt == VT_LPWSTR
                        && pvIfaceName.Value().pwszVal != nullptr)
                    {
                        hwHint.adapterFriendlyName = WideToUtf8(pvIfaceName.Value().pwszVal);
                    }
                    PropVariantGuard pvInstId;
                    if (SUCCEEDED(store->GetValue(kPkeyDeviceInstanceId, pvInstId.Get()))
                        && pvInstId.Value().vt == VT_LPWSTR
                        && pvInstId.Value().pwszVal != nullptr)
                    {
                        pnpInstanceFallback = WideToUtf8(pvInstId.Value().pwszVal);
                    }
                }
                if (friendlyName.empty())
                {
                    friendlyName = isInput ? "Microphone" : "Audio Output";
                }

                // 探测免费签名虚拟麦桥接与第三级静音虚拟接收端（不放入普通物理设备列表）
                if (!isInput)
                {
                    int const vMicPrio = MatchVirtualMicRenderPriority(friendlyName);
                    int const vSinkPrio = MatchVirtualSilentSinkPriority(friendlyName);
                    if (vMicPrio > 0 || vSinkPrio > 0)
                    {
                        VirtualRenderEndpointCandidate cand{};
                        cand.platformUid = uid;
                        cand.friendlyName = friendlyName;
                        cand.containerId = hwHint.containerId;
                        cand.driverInstanceId = hwHint.deviceDesc;
                        cand.virtualMicPriority = vMicPrio;
                        cand.level3BusPriority = vSinkPrio;
                        virtCandidates.push_back(std::move(cand));
                    }
                    if (vMicPrio > 0 && vMicPrio < bestVirtualMicPrio)
                    {
                        bestVirtualMicPrio = vMicPrio;
                        bestVirtualMicUid = uid;
                        bestVirtualMicName = friendlyName;
                    }
                    if (vSinkPrio > 0 && vSinkPrio < bestSilentSinkPrio)
                    {
                        bestSilentSinkPrio = vSinkPrio;
                        bestSilentSinkUid = uid;
                    }
                }

                if (IsVirtualAudioEndpointName(friendlyName))
                {
                    continue;
                }

                AudioEndpointDescriptor desc{};
                desc.globalId = MakeDeviceGlobalId(hostIdCopy, uid);
                desc.hostId = hostIdCopy;
                desc.hostShortName = hostShortCopy;
                desc.platformUid = uid;
                desc.displayName = friendlyName;
                desc.isInput = isInput;
                desc.kind = ClassifyWindowsAudioEndpoint(formFactor, isInput, friendlyName);
                desc.gainMode = OutputGainControlMode::OsEndpointHardware;
                desc.isOnline = true;
                desc.isSuspendedByDisconnect = false;

                btEndpoints.push_back(BluetoothHeadsetEndpointInfo{
                    uid,
                    friendlyName,
                    hwHint.containerId,
                    isInput,
                    true,
                    desc.kind
                });

                if (isInput)
                {
                    LocalEndpointOsState micOsState{};
                    micOsState.volume0To100 = kDefaultMicRestoreVolume;
                    micOsState.muted = false;
                    bool hwVolOk = false;
                    ComPtr<IAudioEndpointVolume> epVol;
                    if (SUCCEEDED(dev->Activate(
                            __uuidof(IAudioEndpointVolume),
                            CLSCTX_ALL,
                            nullptr,
                            reinterpret_cast<void**>(epVol.Put())))
                        && epVol)
                    {
                        // 校验物理麦克风硬件音量步进：失败、非法范围或步进粗于 3.5 dB（如 BT HFP 16 级 AT+VGM）
                        // 一律禁用硬件写音量，全走纯软件浮点增益，绝不反毒逻辑状态
                        float minDb = 0.0f;
                        float maxDb = 0.0f;
                        float stepDb = 0.0f;
                        bool const rangeOk = SUCCEEDED(epVol->GetVolumeRange(&minDb, &maxDb, &stepDb));
                        if (IsMicHardwareVolumeRangeUsable(rangeOk, minDb, maxDb, stepDb))
                        {
                            float scalar = static_cast<float>(kDefaultMicRestoreVolume) / 100.0f;
                            if (SUCCEEDED(epVol->GetMasterVolumeLevelScalar(&scalar)))
                            {
                                micOsState.volume0To100 = std::clamp(
                                    static_cast<int>(std::lround(static_cast<double>(scalar) * 100.0)),
                                    0, 100);
                                hwVolOk = true;
                            }
                        }
                        BOOL isMuted = FALSE;
                        if (SUCCEEDED(epVol->GetMute(&isMuted)))
                        {
                            micOsState.muted = (isMuted != FALSE);
                        }
                    }
                    micOsStatesByUid[uid] = micOsState;
                    micHwVolSupportedByUid[uid] = hwVolOk;
                    micByUid[uid] = desc;
                    mics.push_back(std::move(desc));
                }
                else
                {
                    LocalEndpointOsState osState{};
                    ComPtr<IAudioEndpointVolume> epVol;
                    if (SUCCEEDED(dev->Activate(
                            __uuidof(IAudioEndpointVolume),
                            CLSCTX_ALL,
                            nullptr,
                            reinterpret_cast<void**>(epVol.Put())))
                        && epVol)
                    {
                        float scalar = 0.5f;
                        if (SUCCEEDED(epVol->GetMasterVolumeLevelScalar(&scalar)))
                        {
                            osState.volume0To100 = std::clamp(
                                static_cast<int>(std::lround(static_cast<double>(scalar) * 100.0)),
                                0, 100);
                        }
                        BOOL isMuted = FALSE;
                        if (SUCCEEDED(epVol->GetMute(&isMuted)))
                        {
                            osState.muted = (isMuted != FALSE);
                        }
                    }
                    if (desc.kind == AudioEndpointKind::DisplaySpeaker)
                    {
                        probeDisplayJackHints(dev.Get(), hwHint);
                        if (hwHint.pnpInstanceId.empty() && !pnpInstanceFallback.empty())
                        {
                            hwHint.pnpInstanceId = std::move(pnpInstanceFallback);
                        }
                        if (hwHint.deviceDesc.empty() && !hwHint.sinkDescription.empty())
                        {
                            hwHint.deviceDesc = hwHint.sinkDescription;
                        }
                        if (hwHint.deviceDesc.empty() && !friendlyName.empty())
                        {
                            hwHint.deviceDesc = friendlyName;
                        }
                        // 严格优先级：jackConnType > friendlyName > sinkDescription > deviceDesc；
                        // 严禁从 adapterFriendlyName / pnpInstanceId / jackGeoLocation 推断 transportFamily
                        if (hwHint.transportFamily.empty() && !hwHint.jackConnType.empty())
                        {
                            hwHint.transportFamily = NormalizeAudioTransportFamily(hwHint.jackConnType);
                        }
                        if (hwHint.transportFamily.empty())
                        {
                            hwHint.transportFamily = NormalizeAudioTransportFamily(
                                CatalogMatchDetail::ExtractDisplayInterfaceTag(friendlyName));
                        }
                        if (hwHint.transportFamily.empty() && !hwHint.sinkDescription.empty())
                        {
                            hwHint.transportFamily = NormalizeAudioTransportFamily(
                                CatalogMatchDetail::ExtractDisplayInterfaceTag(hwHint.sinkDescription));
                        }
                        if (hwHint.transportFamily.empty() && !hwHint.deviceDesc.empty())
                        {
                            hwHint.transportFamily = NormalizeAudioTransportFamily(
                                CatalogMatchDetail::ExtractDisplayInterfaceTag(hwHint.deviceDesc));
                        }
                    }
                    else if (hwHint.pnpInstanceId.empty() && !pnpInstanceFallback.empty())
                    {
                        hwHint.pnpInstanceId = std::move(pnpInstanceFallback);
                    }
                    hwHintsByUid[uid] = std::move(hwHint);
                    osStatesByUid[uid] = osState;
                    outByUid[uid] = desc;
                    outputs.push_back(std::move(desc));
                }
            }
        };

        enumerateFlow(eCapture, true);
        enumerateFlow(eRender, false);

        auto const catalogVirtAlloc = AllocateVirtualAudioRoles(virtCandidates, false, false);
        if (!catalogVirtAlloc.virtualMicRenderUid.empty())
        {
            bestVirtualMicUid = catalogVirtAlloc.virtualMicRenderUid;
            bestVirtualMicName = catalogVirtAlloc.virtualMicName;
        }
        if (!catalogVirtAlloc.level3BusRenderUid.empty())
        {
            bestSilentSinkUid = catalogVirtAlloc.level3BusRenderUid;
        }

        AudioCatalogSyncPacket updatedCatalog{};
        std::vector<std::string> newlyOnlineUids;
        std::function<void(AudioCatalogSyncPacket const&)> cb;
        uint64_t const catalogNowMs = SteadyNowMs();
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            btHeadsetGroups.UpdateCatalog(btEndpoints, catalogNowMs);

            // 若 Level-3 虚拟汇流处于激活态且系统当前默认设备正是虚拟汇流端点，保留原用户物理默认设备 UID 不被覆写
            if (level3BusEngaged.load(std::memory_order_acquire)
                && !level3ActiveVirtualDefaultUid.empty()
                && newDefaultRenderUid == level3ActiveVirtualDefaultUid
                && !savedUserDefaultRenderUid.empty())
            {
                newDefaultRenderUid = savedUserDefaultRenderUid;
            }

            // 蓝牙耳机开麦 HFP 期间（含 3000ms 保护窗或 HFP 降级态）：若同组 A2DP 端点暂时离开 DEVICE_STATE_ACTIVE
            // 且 HFP 渲染端在线，保留上层 A2DP 描述符在线，确保上层路由与输出不断连
            for (auto const& grp : btHeadsetGroups.Groups())
            {
                if (grp.a2dpRenderUid.empty()
                    || outByUid.find(grp.a2dpRenderUid) != outByUid.end()
                    || !grp.hfpRenderOnline)
                {
                    continue;
                }
                if (grp.usingHfpRenderFallback
                    || btHeadsetGroups.ShouldSuppressDisconnectOrDegraded(grp.a2dpRenderUid, catalogNowMs))
                {
                    auto prevIt = localOutputsByUid.find(grp.a2dpRenderUid);
                    if (prevIt != localOutputsByUid.end())
                    {
                        AudioEndpointDescriptor preserved = prevIt->second;
                        preserved.isOnline = true;
                        preserved.isSuspendedByDisconnect = false;
                        outByUid[grp.a2dpRenderUid] = preserved;
                        outputs.push_back(std::move(preserved));
                    }
                }
            }

            AudioEndpointKind newDefaultKind = AudioEndpointKind::BuiltInSpeaker;
            if (auto it = outByUid.find(newDefaultRenderUid); it != outByUid.end())
            {
                newDefaultKind = it->second.kind;
            }

            for (auto const& [uid, desc] : outByUid)
            {
                (void)desc;
                if (localOutputsByUid.find(uid) == localOutputsByUid.end())
                {
                    newlyOnlineUids.push_back("render::" + uid);
                }
            }
            for (auto const& [uid, desc] : micByUid)
            {
                (void)desc;
                if (localMicsByUid.find(uid) == localMicsByUid.end())
                {
                    newlyOnlineUids.push_back("mic::" + uid);
                }
            }

            ++catalogRev;
            localCatalog.hostId = localHostId;
            localCatalog.catalogRev = catalogRev;
            localCatalog.hasVirtualMicSink = !bestVirtualMicUid.empty();
            localCatalog.virtualMicName = bestVirtualMicName;
            hasVirtualMicSink.store(localCatalog.hasVirtualMicSink, std::memory_order_release);
            localCatalog.mics = std::move(mics);
            localCatalog.outputs = std::move(outputs);

            defaultRenderPlatformUid = newDefaultRenderUid;
            defaultRenderKind = newDefaultKind;
            virtualMicRenderPlatformUid = bestVirtualMicUid;
            virtualSilentSinkPlatformUid = bestSilentSinkUid;
            virtualRenderCandidates = std::move(virtCandidates);
            localOutputsByUid = std::move(outByUid);
            localMicsByUid = std::move(micByUid);
            localOutputOsStatesByUid = std::move(osStatesByUid);
            localMicOsStatesByUid = std::move(micOsStatesByUid);
            localMicHardwareVolumeSupportedByUid = std::move(micHwVolSupportedByUid);
            localOutputHardwareHintsByUid = std::move(hwHintsByUid);

            // 保留来自 AppState 的原地外接屏显示绑定（linkedDisplayKey / gainMode / displayName）
            ApplyLocalOutputOverridesLocked();

            updatedCatalog = localCatalog;
            cb = callbacks.onLocalCatalogChanged;
        }

        // 热插拔新上线端点立即清空其退避计数与节流桶
        for (auto const& bkey : newlyOnlineUids)
        {
            backoffTracker.Reset(bkey);
            logThrottler.ResetKey(bkey);
            if (bkey.rfind("render::", 0u) == 0u)
            {
                transientDegradedOutputs.erase(bkey.substr(8u));
            }
        }

        AttachEndpointVolumeCallbacksWin32(enumerator.Get());

        if (notifyCallback && cb)
        {
            cb(updatedCatalog);
        }
    }

    bool AudioMixerEngine::Impl::SetEndpointHardwareVolumeWin32(
        std::string const& platformUid,
        int volume0To100,
        bool muted)
    {
        if (platformUid.empty()) return false;

        ScopedComInit com;
        if (!com.Ok()) return false;

        ComPtr<IMMDeviceEnumerator> enumerator;
        HRESULT hr = ::CoCreateInstance(
            __uuidof(MMDeviceEnumerator),
            nullptr,
            CLSCTX_ALL,
            __uuidof(IMMDeviceEnumerator),
            reinterpret_cast<void**>(enumerator.Put()));
        if (FAILED(hr) || !enumerator) return false;

        auto logWriteFail = [&](char const* stage, HRESULT failHr) {
            std::string const key = "hw_vol::" + platformUid;
            std::string const hrTag = FormatAudioHResult(static_cast<uint32_t>(failHr));
            auto const dec = logThrottler.ShouldLog(key, hrTag, SteadyNowMs());
            if (dec.shouldEmit)
            {
                std::string msg = "[Audio] SetEndpointHardwareVolume failed uid=" + platformUid
                    + " stage=" + stage + " hr=" + hrTag;
                if (dec.suppressedCount > 0u)
                {
                    msg.append(" suppressed=");
                    msg.append(std::to_string(dec.suppressedCount));
                }
                LogAudioWarn(msg);
            }
        };

        std::wstring const wUid = Utf8ToWide(platformUid);
        ComPtr<IMMDevice> dev;
        hr = enumerator->GetDevice(wUid.c_str(), dev.Put());
        if (FAILED(hr) || !dev)
        {
            logWriteFail("GetDevice", FAILED(hr) ? hr : E_FAIL);
            return false;
        }

        ComPtr<IAudioEndpointVolume> epVol;
        hr = dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(epVol.Put()));
        if (FAILED(hr) || !epVol)
        {
            logWriteFail("Activate", FAILED(hr) ? hr : E_FAIL);
            return false;
        }

        // 精确识别端点流向（eCapture 物理麦克风 vs eRender 输出）与蓝牙属性
        bool isCaptureEndpoint = false;
        {
            ComPtr<IMMEndpoint> mmEndpoint;
            EDataFlow flow = eRender;
            if (SUCCEEDED(dev->QueryInterface(__uuidof(IMMEndpoint), reinterpret_cast<void**>(mmEndpoint.Put())))
                && mmEndpoint
                && SUCCEEDED(mmEndpoint->GetDataFlow(&flow)))
            {
                isCaptureEndpoint = (flow == eCapture);
            }
        }
        bool isBluetoothEndpoint = false;
        bool micHwVolSupported = true;
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            if (!isCaptureEndpoint && localMicsByUid.find(platformUid) != localMicsByUid.end())
            {
                isCaptureEndpoint = true;
            }
            if (btHeadsetGroups.FindGroupByUid(platformUid) != nullptr)
            {
                isBluetoothEndpoint = true;
            }
            if (isCaptureEndpoint)
            {
                auto hwIt = localMicHardwareVolumeSupportedByUid.find(platformUid);
                if (hwIt != localMicHardwareVolumeSupportedByUid.end())
                {
                    micHwVolSupported = hwIt->second;
                }
                auto mIt = localMicsByUid.find(platformUid);
                if (mIt != localMicsByUid.end() && IsBluetoothAudioEndpointName(mIt->second.displayName))
                {
                    isBluetoothEndpoint = true;
                }
            }
            else
            {
                auto oIt = localOutputsByUid.find(platformUid);
                if (oIt != localOutputsByUid.end() && IsBluetoothAudioEndpointName(oIt->second.displayName))
                {
                    isBluetoothEndpoint = true;
                }
            }
        }

        int const clamped = std::clamp(volume0To100, 0, 100);
        float const scalar = static_cast<float>(clamped) / 100.0f;

        // 铁律（M5-1.2）：对 eCapture 物理麦克风严禁写入 OS 级硬件静音！
        if (isCaptureEndpoint)
        {
            if (muted)
            {
                // 物理麦闭麦仅走纯软件零帧门控，绝不调 epVol->SetMute(TRUE, nullptr)
                return true;
            }

            BOOL wasMuted = FALSE;
            (void)epVol->GetMute(&wasMuted);
            bool const fromMuted = (wasMuted != FALSE);

            if (!micHwVolSupported)
            {
                // 粗量化蓝牙/HFP 麦仅走纯软件增益；若系统侧曾残留硬件静音则安全解除，绝不写粗量化标量反毒逻辑态
                if (fromMuted)
                {
                    {
                        std::lock_guard<std::mutex> lock(echoGuardMutex);
                        echoGuard.RecordWrite(
                            platformUid, clamped, false, SteadyNowMs(),
                            SelfWriteEchoGuard::kBluetoothOrCaptureWindowMs,
                            SelfWriteEchoGuard::kBluetoothOrCaptureTolerancePct,
                            true);
                    }
                    HRESULT const hrUnmute = epVol->SetMute(FALSE, nullptr);
                    {
                        std::lock_guard<std::mutex> lock(echoGuardMutex);
                        echoGuard.RecordWrite(
                            platformUid, clamped, false, SteadyNowMs(),
                            SelfWriteEchoGuard::kBluetoothOrCaptureWindowMs,
                            SelfWriteEchoGuard::kBluetoothOrCaptureTolerancePct,
                            true);
                    }
                    if (FAILED(hrUnmute))
                    {
                        logWriteFail("SetMute", hrUnmute);
                        return false;
                    }
                }
                return true;
            }

            {
                std::lock_guard<std::mutex> lock(echoGuardMutex);
                echoGuard.RecordWrite(
                    platformUid, clamped, false, SteadyNowMs(),
                    SelfWriteEchoGuard::kBluetoothOrCaptureWindowMs,
                    SelfWriteEchoGuard::kBluetoothOrCaptureTolerancePct,
                    fromMuted);
            }
            // 严格顺序：解除静音时先调 SetMute(FALSE) 再调 SetMasterVolumeLevelScalar，写入后再次刷新 echoGuard
            HRESULT const hrMute = epVol->SetMute(FALSE, nullptr);
            HRESULT const hrVol = epVol->SetMasterVolumeLevelScalar(scalar, nullptr);
            {
                std::lock_guard<std::mutex> lock(echoGuardMutex);
                echoGuard.RecordWrite(
                    platformUid, clamped, false, SteadyNowMs(),
                    SelfWriteEchoGuard::kBluetoothOrCaptureWindowMs,
                    SelfWriteEchoGuard::kBluetoothOrCaptureTolerancePct,
                    fromMuted);
            }
            if (FAILED(hrMute)) logWriteFail("SetMute", hrMute);
            if (FAILED(hrVol)) logWriteFail("SetMasterVolumeLevelScalar", hrVol);
            return SUCCEEDED(hrMute) && SUCCEEDED(hrVol);
        }

        // eRender 物理输出端点：解除静音时同样遵循 先 SetMute(FALSE) 后 SetMasterVolumeLevelScalar + 宽容回声窗
        BOOL wasMuted = FALSE;
        (void)epVol->GetMute(&wasMuted);
        bool const fromMuted = (!muted && wasMuted != FALSE);
        uint64_t const guardWindowMs = (isBluetoothEndpoint || fromMuted)
            ? SelfWriteEchoGuard::kBluetoothOrCaptureWindowMs
            : SelfWriteEchoGuard::kDefaultWindowMs;
        int const guardTolPct = (isBluetoothEndpoint || fromMuted)
            ? SelfWriteEchoGuard::kBluetoothOrCaptureTolerancePct
            : SelfWriteEchoGuard::kDefaultTolerancePct;

        {
            std::lock_guard<std::mutex> lock(echoGuardMutex);
            echoGuard.RecordWrite(platformUid, clamped, muted, SteadyNowMs(), guardWindowMs, guardTolPct, fromMuted);
        }

        HRESULT hrMute = S_OK;
        HRESULT hrVol = S_OK;
        if (!muted)
        {
            hrMute = epVol->SetMute(FALSE, nullptr);
            hrVol = epVol->SetMasterVolumeLevelScalar(scalar, nullptr);
        }
        else
        {
            hrVol = epVol->SetMasterVolumeLevelScalar(scalar, nullptr);
            hrMute = epVol->SetMute(TRUE, nullptr);
        }

        {
            std::lock_guard<std::mutex> lock(echoGuardMutex);
            echoGuard.RecordWrite(platformUid, clamped, muted, SteadyNowMs(), guardWindowMs, guardTolPct, fromMuted);
        }

        if (FAILED(hrVol))
        {
            logWriteFail("SetMasterVolumeLevelScalar", hrVol);
        }
        if (FAILED(hrMute))
        {
            logWriteFail("SetMute", hrMute);
        }
        return SUCCEEDED(hrVol) && SUCCEEDED(hrMute);
    }

    void AudioMixerEngine::Impl::EngageAntiEmbarrassmentMuteGuardWin32()
    {
        ScopedComInit com;
        if (!com.Ok()) return;

        ComPtr<IMMDeviceEnumerator> enumerator;
        if (FAILED(::CoCreateInstance(
                __uuidof(MMDeviceEnumerator),
                nullptr,
                CLSCTX_ALL,
                __uuidof(IMMDeviceEnumerator),
                reinterpret_cast<void**>(enumerator.Put())))
            || !enumerator)
        {
            return;
        }

        ComPtr<IMMDevice> defDev;
        if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, defDev.Put())) || !defDev)
        {
            return;
        }

        LPWSTR rawId = nullptr;
        std::wstring wDefId;
        if (SUCCEEDED(defDev->GetId(&rawId)) && rawId != nullptr)
        {
            wDefId = rawId;
            ::CoTaskMemFree(rawId);
        }

        ComPtr<IAudioEndpointVolume> epVol;
        if (FAILED(defDev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(epVol.Put()))) || !epVol)
        {
            return;
        }

        BOOL origMuted = FALSE;
        (void)epVol->GetMute(&origMuted);
        float scalar = 0.5f;
        (void)epVol->GetMasterVolumeLevelScalar(&scalar);
        int const curVol = std::clamp(static_cast<int>(std::lround(static_cast<double>(scalar) * 100.0)), 0, 100);

        if (!wDefId.empty())
        {
            (void)Config::SetAudioMuteRecovery(wDefId, origMuted != FALSE);
            std::lock_guard<std::mutex> lock(echoGuardMutex);
            echoGuard.RecordWrite(WideToUtf8(wDefId), curVol, true, SteadyNowMs());
        }
        (void)epVol->SetMute(TRUE, nullptr);

        std::string fallbackGlobalId;
        std::function<void(std::string const&, bool)> cb;
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            fallbackGlobalId = MakeDeviceGlobalId(localHostId, WideToUtf8(wDefId));
            cb = callbacks.onAntiEmbarrassmentMuteGuardTriggered;
        }
        LogAudioInfo("[Audio] anti-embarrassment mute guard engaged on fallback speaker.");
        if (cb)
        {
            cb(fallbackGlobalId, true);
        }
    }

    // =========================================================================
    // Win32 三级本机闭嘴状态机（§4.1.2）
    // =========================================================================

    void AudioMixerEngine::Impl::RestoreAllLocalSilenceWin32()
    {
        // Level-3 虚拟汇流默认播放设备接管：优先 100% 原子恢复原用户物理默认设备并清 WAL
        ExitLevel3VirtualBusWin32();

        if (level1MuteEngaged)
        {
            ScopedComInit com;
            if (com.Ok() && !level1MutedEndpointW.empty())
            {
                ComPtr<IMMDeviceEnumerator> enumerator;
                if (SUCCEEDED(::CoCreateInstance(
                        __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                        __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(enumerator.Put())))
                    && enumerator)
                {
                    ComPtr<IMMDevice> dev;
                    if (SUCCEEDED(enumerator->GetDevice(level1MutedEndpointW.c_str(), dev.Put())) && dev)
                    {
                        ComPtr<IAudioEndpointVolume> epVol;
                        if (SUCCEEDED(dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(epVol.Put()))) && epVol)
                        {
                            float scalar = 0.5f;
                            (void)epVol->GetMasterVolumeLevelScalar(&scalar);
                            int const curVol = std::clamp(static_cast<int>(std::lround(static_cast<double>(scalar) * 100.0)), 0, 100);
                            {
                                std::lock_guard<std::mutex> lock(echoGuardMutex);
                                echoGuard.RecordWrite(WideToUtf8(level1MutedEndpointW), curVol, level1OriginalMuted, SteadyNowMs());
                            }
                            (void)epVol->SetMute(level1OriginalMuted ? TRUE : FALSE, nullptr);
                        }
                    }
                }
            }
            (void)Config::ClearAudioMuteRecovery();
            level1MuteEngaged = false;
            level1MutedEndpointW.clear();
        }

        if (level2DisplayMuteEngaged)
        {
            std::function<void(std::string const&, std::string const&, bool)> cb;
            {
                std::lock_guard<std::mutex> lock(stateMutex);
                cb = callbacks.onDisplayHardwareMuteRequested;
            }
            if (cb)
            {
                cb(level2DisplayGlobalId, level2LinkedDisplayKey, false);
            }
            level2DisplayMuteEngaged = false;
            level2DisplayGlobalId.clear();
            level2LinkedDisplayKey.clear();
        }

        loopbackProbe.Reset();
        level1ProbeVerifiedUid.clear();
        level1WantLoopbackProbe = false;
        needsVirtualSinkHint.store(false, std::memory_order_release);
        silenceLevel.store(static_cast<int>(LocalSilenceLevel::None), std::memory_order_release);
        RestoreSuppressedDefaultSessionsWin32(true);
    }

    void AudioMixerEngine::Impl::ReleaseLocalSilenceForActiveDefaultWin32(int desiredOutVol)
    {
        int const clampedVol = std::clamp(desiredOutVol, 0, 100);
        if (level1MuteEngaged)
        {
            std::wstring const targetEndpointW = level1MutedEndpointW;
            level1MuteEngaged = false;
            level1MutedEndpointW.clear();
            (void)Config::ClearAudioMuteRecovery();

            ScopedComInit com;
            if (com.Ok() && !targetEndpointW.empty())
            {
                ComPtr<IMMDeviceEnumerator> enumerator;
                if (SUCCEEDED(::CoCreateInstance(
                        __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                        __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(enumerator.Put())))
                    && enumerator)
                {
                    ComPtr<IMMDevice> dev;
                    if (SUCCEEDED(enumerator->GetDevice(targetEndpointW.c_str(), dev.Put())) && dev)
                    {
                        ComPtr<IAudioEndpointVolume> epVol;
                        if (SUCCEEDED(dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(epVol.Put()))) && epVol)
                        {
                            std::string const uidUtf8 = WideToUtf8(targetEndpointW);
                            {
                                std::lock_guard<std::mutex> lock(echoGuardMutex);
                                echoGuard.RecordWrite(uidUtf8, clampedVol, false, SteadyNowMs());
                            }
                            float const scalar = static_cast<float>(clampedVol) / 100.0f;
                            (void)epVol->SetMasterVolumeLevelScalar(scalar, nullptr);
                            (void)epVol->SetMute(FALSE, nullptr);
                        }
                    }
                }
            }
        }

        if (level2DisplayMuteEngaged)
        {
            std::function<void(std::string const&, std::string const&, bool)> cb;
            std::string dispGlobalId;
            std::string dispKey;
            {
                std::lock_guard<std::mutex> lock(stateMutex);
                cb = callbacks.onDisplayHardwareMuteRequested;
            }
            dispGlobalId = std::move(level2DisplayGlobalId);
            dispKey = std::move(level2LinkedDisplayKey);
            level2DisplayMuteEngaged = false;
            level2DisplayGlobalId.clear();
            level2LinkedDisplayKey.clear();
            if (cb)
            {
                cb(dispGlobalId, dispKey, false);
            }
        }

        loopbackProbe.Reset();
        level1WantLoopbackProbe = false;
        needsVirtualSinkHint.store(false, std::memory_order_release);
        silenceLevel.store(static_cast<int>(LocalSilenceLevel::None), std::memory_order_release);
    }

    void AudioMixerEngine::Impl::EvaluateThreeLevelSilenceWin32(
        bool shouldSilenceDefault,
        bool armLoopbackProbe,
        int desiredDefaultOutVol)
    {
        if (level3BusEngaged.load(std::memory_order_acquire))
        {
            // Level-3 虚拟汇流接管激活期间由 Enter/ExitLevel3VirtualBusWin32 独占管理，不降级覆盖 silenceLevel
            return;
        }
        if (!shouldSilenceDefault)
        {
            if (level1MuteEngaged
                || level2DisplayMuteEngaged
                || silenceLevel.load(std::memory_order_acquire) != static_cast<int>(LocalSilenceLevel::None))
            {
                ReleaseLocalSilenceForActiveDefaultWin32(desiredDefaultOutVol);
            }
            return;
        }

        std::string defUid;
        AudioEndpointKind defKind = AudioEndpointKind::BuiltInSpeaker;
        std::string defGlobalId;
        std::string defLinkedDisplayKey;
        std::string virtualSinkUid;
        bool defBlockDisplayHwMute = false;
        std::function<void(std::string const&, std::string const&, bool)> displayMuteCb;
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            defUid = defaultRenderPlatformUid;
            defKind = defaultRenderKind;
            virtualSinkUid = virtualSilentSinkPlatformUid;
            displayMuteCb = callbacks.onDisplayHardwareMuteRequested;
            if (auto it = localOutputsByUid.find(defUid); it != localOutputsByUid.end())
            {
                defGlobalId = it->second.globalId;
                defLinkedDisplayKey = it->second.linkedDisplayKey.value_or("");
            }
            else if (!defUid.empty())
            {
                defGlobalId = MakeDeviceGlobalId(localHostId, defUid);
            }
            defBlockDisplayHwMute = !defGlobalId.empty()
                && (blockedDisplayHardwareMuteGlobalIds.find(defGlobalId) != blockedDisplayHardwareMuteGlobalIds.end());
        }

        if (defUid.empty())
        {
            return;
        }

        // 若该默认端点属于已切走/非活跃的共享物理显示器，严禁触发 Level-2 功放静音（避免静音对端正在使用的共享扬声器）；
        // 直接跳过 Level-2 走 Level-1 仅静音本机 WASAPI 数字流，并清理可能遗留的 Level-2 标记。
        if (defBlockDisplayHwMute && level2DisplayMuteEngaged && level2DisplayGlobalId == defGlobalId)
        {
            level2DisplayMuteEngaged = false;
            level2DisplayGlobalId.clear();
            level2LinkedDisplayKey.clear();
        }

        // 第二级：外接显示器 HDMI/DP 保持数字端点 Unmuted，交由 DDC 0x8D/0x62 或 Redmi BLE 执行功放闭嘴
        if (ShouldAllowLevel2DisplayHardwareMute(
                defKind,
                static_cast<bool>(displayMuteCb),
                defBlockDisplayHwMute))
        {
            if (level1MuteEngaged)
            {
                RestoreAllLocalSilenceWin32();
            }
            if (!level2DisplayMuteEngaged || level2DisplayGlobalId != defGlobalId)
            {
                level2DisplayMuteEngaged = true;
                level2DisplayGlobalId = defGlobalId;
                level2LinkedDisplayKey = defLinkedDisplayKey;
                displayMuteCb(defGlobalId, defLinkedDisplayKey, true);
            }
            loopbackProbe.Reset();
            needsVirtualSinkHint.store(false, std::memory_order_release);
            silenceLevel.store(static_cast<int>(LocalSilenceLevel::Level2DisplayHardwareMute), std::memory_order_release);
            return;
        }

        std::wstring const wDefUid = Utf8ToWide(defUid);
        bool const lbRunning = loopbackCaptureRunning.load(std::memory_order_acquire);
        float const preMutePeak = recentLoopbackPeak.load(std::memory_order_relaxed);
        bool const canArmProbe = armLoopbackProbe
            && lbRunning
            && (preMutePeak > LoopbackMuteSurvivabilityProbe::kPreMuteSignalThreshold);

        // 若已对当前默认端点开启第一级硬件静音：
        // - 当 armLoopbackProbe == false（例如 Loopback 停止但默认扬声器仍处于关闭态，修复 H4）时，
        //   严禁调用 RestoreAllLocalSilenceWin32()，仅复位探针并保持静音不中断零爆音；
        // - 当 armLoopbackProbe == true 时推进探针，但严格要求异步 loopback 已真正激活运行且观测到非零信号（> 1e-4f）后才启动探针或缓存 level1ProbeVerifiedUid。
        if (level1MuteEngaged && level1MutedEndpointW == wDefUid)
        {
            level1WantLoopbackProbe = armLoopbackProbe;
            if (!armLoopbackProbe)
            {
                loopbackProbe.Reset();
                return;
            }
            if (loopbackProbe.IsActive())
            {
                auto const verdict = loopbackProbe.ObserveSample(SteadyNowMs(), preMutePeak);
                if (verdict == LoopbackMuteSurvivabilityProbe::Verdict::Survived
                    && lbRunning
                    && loopbackProbe.HadPreMuteSignal())
                {
                    level1ProbeVerifiedUid = defUid;
                }
                else if (verdict == LoopbackMuteSurvivabilityProbe::Verdict::KilledByDriver)
                {
                    // 第一级硬件静音切断了 Loopback 数字流 -> 立即撤销硬件静音，转入第三级
                    RestoreAllLocalSilenceWin32();
                    if (!virtualSinkUid.empty())
                    {
                        needsVirtualSinkHint.store(false, std::memory_order_release);
                        silenceLevel.store(static_cast<int>(LocalSilenceLevel::Level3VirtualSinkParked), std::memory_order_release);
                        LogAudioInfo("[Audio] Level-1 mute cut loopback; parked Level-3 signed virtual sink.");
                    }
                    else
                    {
                        needsVirtualSinkHint.store(true, std::memory_order_release);
                        silenceLevel.store(static_cast<int>(LocalSilenceLevel::NeedsVirtualSinkHint), std::memory_order_release);
                        LogAudioWarn("[Audio] Level-1 mute cut loopback and no virtual sink installed; exposing non-intrusive hint.");
                    }
                }
                return;
            }
            if (level1ProbeVerifiedUid != defUid && canArmProbe)
            {
                loopbackProbe.Begin(SteadyNowMs(), preMutePeak);
            }
            return;
        }

        // 若已经进入 Level3 / NeedsHint 且当前仍需运行 Loopback 采集，不重复尝试 Level 1
        auto const curLevel = static_cast<LocalSilenceLevel>(silenceLevel.load(std::memory_order_acquire));
        if (armLoopbackProbe
            && (curLevel == LocalSilenceLevel::Level3VirtualSinkParked
                || curLevel == LocalSilenceLevel::NeedsVirtualSinkHint))
        {
            return;
        }

        // 切换了默认设备：先还原旧默认端点的原始静音状态
        if (level1MuteEngaged)
        {
            RestoreAllLocalSilenceWin32();
        }

        ScopedComInit com;
        if (!com.Ok()) return;

        ComPtr<IMMDeviceEnumerator> enumerator;
        if (FAILED(::CoCreateInstance(
                __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(enumerator.Put())))
            || !enumerator)
        {
            return;
        }

        ComPtr<IMMDevice> dev;
        if (FAILED(enumerator->GetDevice(wDefUid.c_str(), dev.Put())) || !dev)
        {
            return;
        }

        ComPtr<IAudioEndpointVolume> epVol;
        if (FAILED(dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(epVol.Put()))) || !epVol)
        {
            return;
        }

        BOOL origMuted = FALSE;
        (void)epVol->GetMute(&origMuted);
        float scalar = 0.5f;
        (void)epVol->GetMasterVolumeLevelScalar(&scalar);
        int const curVol = std::clamp(static_cast<int>(std::lround(static_cast<double>(scalar) * 100.0)), 0, 100);

        (void)Config::SetAudioMuteRecovery(wDefUid, origMuted != FALSE);
        {
            std::lock_guard<std::mutex> lock(echoGuardMutex);
            echoGuard.RecordWrite(defUid, curVol, true, SteadyNowMs());
        }

        if (SUCCEEDED(epVol->SetMute(TRUE, nullptr)))
        {
            level1MuteEngaged = true;
            level1MutedEndpointW = wDefUid;
            level1OriginalMuted = (origMuted != FALSE);
            level1WantLoopbackProbe = armLoopbackProbe;
            if (canArmProbe && level1ProbeVerifiedUid != defUid)
            {
                loopbackProbe.Begin(SteadyNowMs(), preMutePeak);
            }
            else
            {
                loopbackProbe.Reset();
            }
            needsVirtualSinkHint.store(false, std::memory_order_release);
            silenceLevel.store(static_cast<int>(LocalSilenceLevel::Level1EndpointMute), std::memory_order_release);
        }
        else
        {
            (void)Config::ClearAudioMuteRecovery();
        }
    }

    // =========================================================================
    // Win32 Process Loopback 采集线程（排除自身进程树，MMCSS Pro Audio，RT-Safe）
    // =========================================================================

    void AudioMixerEngine::Impl::ProcessLoopbackCaptureLoopWin32()
    {
        uint64_t const startBeginMs = SteadyNowMs();
        WorkerExitGuard exitGuard{
            loopbackExited,
            loopbackLastHr,
            loopbackVoluntaryStop,
            nullptr,
            controlWakeEvent.Get(),
            0u
        };
        struct LoopbackRunningResetGuard
        {
            std::atomic<bool>& flag;
            std::atomic<float>& peak;
            ~LoopbackRunningResetGuard() noexcept
            {
                flag.store(false, std::memory_order_release);
                peak.store(0.0f, std::memory_order_relaxed);
            }
        } runningGuard{ loopbackCaptureRunning, recentLoopbackPeak };

        ScopedComInit com;
        if (!com.Ok())
        {
            exitGuard.SetHr(E_FAIL);
            return;
        }
        ScopedMmcssProAudio mmcss;

        AUDIOCLIENT_ACTIVATION_PARAMS actParams{};
        actParams.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
        actParams.ProcessLoopbackParams.TargetProcessId = ::GetCurrentProcessId();
        actParams.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_EXCLUDE_TARGET_PROCESS_TREE;

        PROPVARIANT activateProp{};
        activateProp.vt = VT_BLOB;
        activateProp.blob.cbSize = sizeof(actParams);
        activateProp.blob.pBlobData = reinterpret_cast<BYTE*>(&actParams);

        if (!loopbackStopEvent)
        {
            exitGuard.SetHr(E_OUTOFMEMORY);
            return;
        }

        auto* handler = new ProcessLoopbackActivationHandler();
        if (handler->CompletedEvent() == nullptr)
        {
            handler->Release();
            exitGuard.SetHr(E_OUTOFMEMORY);
            return;
        }

        ComPtr<IActivateAudioInterfaceAsyncOperation> asyncOp;
        HRESULT hr = ::ActivateAudioInterfaceAsync(
            VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK,
            __uuidof(IAudioClient),
            &activateProp,
            handler,
            asyncOp.Put());
        if (FAILED(hr))
        {
            handler->Cancel();
            handler->Release();
            exitGuard.SetHr(hr);
            return;
        }

        HANDLE const activateWaits[2] = { loopbackStopEvent.Get(), handler->CompletedEvent() };
        DWORD const waitRes = ::WaitForMultipleObjects(2u, activateWaits, FALSE, 3000u);
        ComPtr<IAudioClient> audioClient;
        if (waitRes == WAIT_OBJECT_0)
        {
            // 0ms 立即响应停止事件并安全取消异步激活
            handler->Cancel();
            handler->Release();
            exitGuard.SetHr(S_OK);
            return;
        }
        if (waitRes == (WAIT_OBJECT_0 + 1u))
        {
            hr = handler->ActivateResult();
            if (SUCCEEDED(hr))
            {
                audioClient = handler->TakeClient();
            }
        }
        else
        {
            handler->Cancel();
            hr = (waitRes == WAIT_TIMEOUT) ? static_cast<HRESULT>(WAIT_TIMEOUT) : E_FAIL;
        }
        handler->Release();

        if (!audioClient)
        {
            exitGuard.SetHr(FAILED(hr) ? hr : static_cast<HRESULT>(WAIT_TIMEOUT));
            return;
        }

        WAVEFORMATEXTENSIBLE wf = BuildFloat32WaveFormat(2u, kDefaultSampleRateHz);
        REFERENCE_TIME const bufferDurationHns = 200000; // 20 ms
        DWORD const streamFlags = AUDCLNT_STREAMFLAGS_LOOPBACK
            | AUDCLNT_STREAMFLAGS_EVENTCALLBACK
            | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM;

        hr = audioClient->Initialize(
            AUDCLNT_SHAREMODE_SHARED,
            streamFlags,
            bufferDurationHns,
            0,
            &wf.Format,
            nullptr);
        if (hr == E_INVALIDARG || hr == AUDCLNT_E_UNSUPPORTED_FORMAT)
        {
            // 部分 Windows 10 2004/21H2 版本 Process Loopback 原生支持自动格式转换，不接受显式 AUTOCONVERTPCM
            hr = audioClient->Initialize(
                AUDCLNT_SHAREMODE_SHARED,
                AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                bufferDurationHns,
                0,
                &wf.Format,
                nullptr);
        }
        if (FAILED(hr))
        {
            exitGuard.SetHr(hr);
            return;
        }

        ScopedHandle sampleEvent(::CreateEventW(nullptr, FALSE, FALSE, nullptr));
        if (!sampleEvent)
        {
            exitGuard.SetHr(E_OUTOFMEMORY);
            return;
        }
        hr = audioClient->SetEventHandle(sampleEvent.Get());
        if (FAILED(hr))
        {
            exitGuard.SetHr(hr);
            return;
        }

        ComPtr<IAudioCaptureClient> captureClient;
        hr = audioClient->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void**>(captureClient.Put()));
        if (FAILED(hr) || !captureClient)
        {
            exitGuard.SetHr(FAILED(hr) ? hr : E_FAIL);
            return;
        }

        // 非 RT 初始化阶段探测 IAudioClient3 / WASAPI 采集端硬件延迟并上报 Rust Core
        UINT32 loopbackBufferFrames = 0u;
        (void)audioClient->GetBufferSize(&loopbackBufferFrames);
        WasapiLatencyProbeResult latencyProbe = ProbeWasapiEndpointLatencyWin32(
            audioClient.Get(),
            wf.Format.nSamplesPerSec,
            loopbackBufferFrames);
        rustSysCaptureCtx.hwLatencyUs.store(latencyProbe.totalHwLatencyUs, std::memory_order_relaxed);
        UpdateRustEndpointLatencyNonRt(kRustSysCaptureSlot, latencyProbe.totalHwLatencyUs);

        hr = audioClient->Start();
        if (FAILED(hr))
        {
            exitGuard.SetHr(hr);
            return;
        }
        loopbackCaptureRunning.store(true, std::memory_order_release);
        {
            // 部分 WASAPI 共享模式驱动在 Start() 前 GetStreamLatency 返回 0 或占位值，启动后立即重探刷新
            WasapiLatencyProbeResult const postStartProbe = ProbeWasapiEndpointLatencyWin32(
                audioClient.Get(),
                wf.Format.nSamplesPerSec,
                loopbackBufferFrames);
            if (postStartProbe.streamLatencyUs > 0u || postStartProbe.totalHwLatencyUs != latencyProbe.totalHwLatencyUs)
            {
                latencyProbe = postStartProbe;
                rustSysCaptureCtx.hwLatencyUs.store(latencyProbe.totalHwLatencyUs, std::memory_order_relaxed);
                UpdateRustEndpointLatencyNonRt(kRustSysCaptureSlot, latencyProbe.totalHwLatencyUs);
            }
        }
        {
            uint64_t const startedNowMs = SteadyNowMs();
            uint64_t const elapsedMs = (startedNowMs >= startBeginMs) ? (startedNowMs - startBeginMs) : 0u;
            LogAudioInfo("[Audio] loopback start ok sr=" + std::to_string(wf.Format.nSamplesPerSec)
                + " ch=" + std::to_string(wf.Format.nChannels)
                + " iaudioClient3=" + (latencyProbe.usedAudioClient3 ? "1" : "0")
                + " hwLatencyUs=" + std::to_string(latencyProbe.totalHwLatencyUs)
                + " streamLatencyUs=" + std::to_string(latencyProbe.streamLatencyUs)
                + " elapsed=" + std::to_string(elapsedMs) + "ms");
        }

        // RT 循环内零堆分配预分配缓冲
        std::array<float, 1920 * 2> silenceBuf{};
        std::array<float, 1920> aecRefMonoBuf{};
        int64_t lastSysCaptureMonoUs = 0;
        HANDLE const loopWaits[2] = { loopbackStopEvent.Get(), sampleEvent.Get() };

        while (!loopbackStop.load(std::memory_order_acquire) && running.load(std::memory_order_acquire))
        {
            DWORD const wr = ::WaitForMultipleObjects(2u, loopWaits, FALSE, 20u);
            if (wr == WAIT_OBJECT_0)
            {
                break;
            }
            if (wr != (WAIT_OBJECT_0 + 1u) && wr != WAIT_TIMEOUT)
            {
                exitGuard.SetHr(E_FAIL);
                break;
            }

            bool fatalCaptureErr = false;
            UINT32 packetFrames = 0;
            for (;;)
            {
                HRESULT const hrNext = captureClient->GetNextPacketSize(&packetFrames);
                if (FAILED(hrNext))
                {
                    exitGuard.SetHr(hrNext);
                    fatalCaptureErr = true;
                    break;
                }
                if (packetFrames == 0u)
                {
                    break;
                }

                BYTE* pData = nullptr;
                UINT32 numFrames = 0;
                DWORD flags = 0;
                UINT64 qpcPos100ns = 0u;
                hr = captureClient->GetBuffer(&pData, &numFrames, &flags, nullptr, &qpcPos100ns);
                if (FAILED(hr))
                {
                    exitGuard.SetHr(hr);
                    fatalCaptureErr = true;
                    break;
                }

                float const* samples = nullptr;
                bool hasNonZeroSample = false;
                size_t const clampedFrames = std::min<size_t>(numFrames, silenceBuf.size() / 2u);
                if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0u || pData == nullptr)
                {
                    samples = silenceBuf.data();
                    recentLoopbackPeak.store(0.0f, std::memory_order_relaxed);
                }
                else
                {
                    samples = reinterpret_cast<float const*>(pData);
                    float peak = 0.0f;
                    size_t const sampleCount = clampedFrames * 2u;
                    for (size_t i = 0; i < sampleCount; ++i)
                    {
                        float const a = std::fabs(samples[i]);
                        if (a > peak) peak = a;
                    }
                    hasNonZeroSample = (peak > 1e-6f);
                    recentLoopbackPeak.store(peak, std::memory_order_relaxed);
                }

                if (clampedFrames > 0u)
                {
                    diagLoopbackCallbacks.fetch_add(1u, std::memory_order_relaxed);
                    if (hasNonZeroSample)
                    {
                        diagLoopbackNonZeroCallbacks.fetch_add(1u, std::memory_order_relaxed);
                    }

                    // 0. Rust Sync v3 无锁 RT 采集推流（严格零锁零堆分配，使用经校验的硬件 QPC 时间戳）
                    if (IsRustBackendActive() && rustSysCaptureReady.load(std::memory_order_acquire))
                    {
                        uint32_t const safeRateHz = (wf.Format.nSamplesPerSec > 0u)
                            ? wf.Format.nSamplesPerSec
                            : kDefaultSampleRateHz;
                        int64_t const packetDurationUs = static_cast<int64_t>(
                            (static_cast<uint64_t>(clampedFrames) * 1000000ULL) / static_cast<uint64_t>(safeRateHz));
                        int64_t const fallbackFirstFrameUs = NowHostMonoUs() - packetDurationUs;
                        int64_t const captureMonoUs = ResolveWasapiCaptureMonoUs(
                            qpcPos100ns,
                            fallbackFirstFrameUs,
                            lastSysCaptureMonoUs,
                            static_cast<uint32_t>(clampedFrames),
                            safeRateHz);
                        lastSysCaptureMonoUs = captureMonoUs;
                        (void)RustAudioSyncBridge::PushSysCaptureRt(
                            rustSysCaptureCtx.ring,
                            samples,
                            static_cast<uint32_t>(clampedFrames),
                            captureMonoUs);
                    }

                    // 1. Legacy 路径：扇出至本地所有定向渲染槽（sourceHostShortId = 0）
                    if (!IsRustBackendActive())
                    {
                        FanOutAudioToRenderSlots(0u, samples, clampedFrames);
                    }

                    // 2. 若存在对端订阅本机系统音源，无锁写入出站 UDP SPSC 环形缓冲（向后兼容 v2 MDA1 对端）
                    if (anyPeerWantsSystemAudio.load(std::memory_order_acquire) && outboundSysAudioRing)
                    {
                        (void)outboundSysAudioRing->WriteFrames(samples, clampedFrames);
                    }

                    // 3. 单机默认外放开麦场景（无本地 RenderSlot）时，无锁镜像写入 AEC3 单声道参考环
                    if (aecRefOwnerSlot.load(std::memory_order_acquire) == -3
                        && aecWanted.load(std::memory_order_relaxed)
                        && aecRenderRefRing)
                    {
                        for (size_t i = 0u; i < clampedFrames; ++i)
                        {
                            aecRefMonoBuf[i] = 0.5f * (samples[i * 2u] + samples[i * 2u + 1u]);
                        }
                        (void)aecRenderRefRing->WriteFrames(aecRefMonoBuf.data(), clampedFrames);
                    }
                }

                (void)captureClient->ReleaseBuffer(numFrames);
            }
            if (fatalCaptureErr)
            {
                break;
            }
        }

        (void)audioClient->Stop();
    }

    // =========================================================================
    // Win32 Level-3 虚拟汇流端 WASAPI Render Loopback 采集线程（纯系统音频零回声采集）
    // =========================================================================

    void AudioMixerEngine::Impl::EndpointLoopbackCaptureLoopWin32(std::string renderEndpointUid)
    {
        uint64_t const startBeginMs = SteadyNowMs();
        WorkerExitGuard exitGuard{
            loopbackExited,
            loopbackLastHr,
            loopbackVoluntaryStop,
            nullptr,
            controlWakeEvent.Get(),
            0u
        };
        struct LoopbackRunningResetGuard
        {
            std::atomic<bool>& flag;
            std::atomic<float>& peak;
            ~LoopbackRunningResetGuard() noexcept
            {
                flag.store(false, std::memory_order_release);
                peak.store(0.0f, std::memory_order_relaxed);
            }
        } runningGuard{ loopbackCaptureRunning, recentLoopbackPeak };

        ScopedComInit com;
        if (!com.Ok())
        {
            exitGuard.SetHr(E_FAIL);
            return;
        }
        if (!loopbackStopEvent)
        {
            exitGuard.SetHr(E_OUTOFMEMORY);
            return;
        }
        ScopedMmcssProAudio mmcss;

        ComPtr<IMMDeviceEnumerator> enumerator;
        HRESULT hr = ::CoCreateInstance(
            __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
            __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(enumerator.Put()));
        if (FAILED(hr) || !enumerator)
        {
            exitGuard.SetHr(FAILED(hr) ? hr : E_FAIL);
            return;
        }

        ComPtr<IMMDevice> device;
        hr = enumerator->GetDevice(Utf8ToWide(renderEndpointUid).c_str(), device.Put());
        if (FAILED(hr) || !device)
        {
            exitGuard.SetHr(FAILED(hr) ? hr : HRESULT_FROM_WIN32(ERROR_NOT_FOUND));
            return;
        }

        ComPtr<IAudioClient> audioClient;
        hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(audioClient.Put()));
        if (FAILED(hr) || !audioClient)
        {
            exitGuard.SetHr(FAILED(hr) ? hr : AUDCLNT_E_ENDPOINT_CREATE_FAILED);
            return;
        }

        WAVEFORMATEXTENSIBLE wf = BuildFloat32WaveFormat(2u, kDefaultSampleRateHz);
        REFERENCE_TIME const bufferDurationHns = 200000; // 20 ms
        uint32_t capSampleRate = kDefaultSampleRateHz;
        uint16_t capChannels = 2u;
        bool capIsFloat32 = true;
        bool capIsInt16 = false;

        hr = audioClient->Initialize(
            AUDCLNT_SHAREMODE_SHARED,
            AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM,
            bufferDurationHns,
            0,
            &wf.Format,
            nullptr);
        if (FAILED(hr))
        {
            audioClient.Reset();
            HRESULT const hrReact = device->Activate(
                __uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                reinterpret_cast<void**>(audioClient.Put()));
            if (FAILED(hrReact) || !audioClient)
            {
                exitGuard.SetHr(FAILED(hrReact) ? hrReact : hr);
                return;
            }
            ScopedCoTaskMemWaveFormat mixFmt;
            HRESULT const hrMix = audioClient->GetMixFormat(mixFmt.Put());
            if (FAILED(hrMix) || !mixFmt || !ParseWaveFormatSampleKindWin32(mixFmt.Get(), capIsFloat32, capIsInt16))
            {
                exitGuard.SetHr(FAILED(hrMix) ? hrMix : AUDCLNT_E_UNSUPPORTED_FORMAT);
                return;
            }
            hr = audioClient->Initialize(
                AUDCLNT_SHAREMODE_SHARED,
                AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                0,
                0,
                mixFmt.Get(),
                nullptr);
            if (FAILED(hr))
            {
                exitGuard.SetHr(hr);
                return;
            }
            capSampleRate = mixFmt->nSamplesPerSec;
            capChannels = mixFmt->nChannels;
        }

        ScopedHandle sampleEvent(::CreateEventW(nullptr, FALSE, FALSE, nullptr));
        if (!sampleEvent)
        {
            exitGuard.SetHr(E_OUTOFMEMORY);
            return;
        }
        hr = audioClient->SetEventHandle(sampleEvent.Get());
        if (FAILED(hr))
        {
            exitGuard.SetHr(hr);
            return;
        }

        ComPtr<IAudioCaptureClient> captureClient;
        hr = audioClient->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void**>(captureClient.Put()));
        if (FAILED(hr) || !captureClient)
        {
            exitGuard.SetHr(FAILED(hr) ? hr : E_FAIL);
            return;
        }

        UINT32 loopbackBufferFrames = 0u;
        (void)audioClient->GetBufferSize(&loopbackBufferFrames);
        WasapiLatencyProbeResult latencyProbe = ProbeWasapiEndpointLatencyWin32(
            audioClient.Get(), capSampleRate, loopbackBufferFrames);
        rustSysCaptureCtx.hwLatencyUs.store(latencyProbe.postBufferHwLatencyUs, std::memory_order_relaxed);
        UpdateRustEndpointLatencyNonRt(kRustSysCaptureSlot, latencyProbe.postBufferHwLatencyUs);

        hr = audioClient->Start();
        if (FAILED(hr))
        {
            exitGuard.SetHr(hr);
            return;
        }
        loopbackCaptureRunning.store(true, std::memory_order_release);
        {
            // 对称于 ProcessLoopbackCaptureLoopWin32：部分 WASAPI 共享模式驱动在 Start() 前返回 0 或占位延迟，启动后重探刷新
            WasapiLatencyProbeResult const postStartProbe = ProbeWasapiEndpointLatencyWin32(
                audioClient.Get(),
                capSampleRate,
                loopbackBufferFrames);
            if (postStartProbe.streamLatencyUs > 0u
                || postStartProbe.postBufferHwLatencyUs != latencyProbe.postBufferHwLatencyUs)
            {
                latencyProbe = postStartProbe;
                rustSysCaptureCtx.hwLatencyUs.store(latencyProbe.postBufferHwLatencyUs, std::memory_order_relaxed);
                UpdateRustEndpointLatencyNonRt(kRustSysCaptureSlot, latencyProbe.postBufferHwLatencyUs);
            }
        }
        {
            uint64_t const startedNowMs = SteadyNowMs();
            uint64_t const elapsedMs = (startedNowMs >= startBeginMs) ? (startedNowMs - startBeginMs) : 0u;
            LogAudioInfo("[Audio] level3 endpoint loopback start ok uid=" + renderEndpointUid
                + " sr=" + std::to_string(capSampleRate)
                + " ch=" + std::to_string(capChannels)
                + " hwLatencyUs=" + std::to_string(latencyProbe.postBufferHwLatencyUs)
                + " elapsed=" + std::to_string(elapsedMs) + "ms");
        }

        std::vector<float> stereoInBuf(4096u * 2u, 0.0f);
        std::vector<float> resampled48kBuf(8192u * 2u, 0.0f);
        std::array<float, 4096u> aecRefMonoBuf{};
        float prevResampleL = 0.0f;
        float prevResampleR = 0.0f;
        bool hasPrevResample = false;
        double resamplePhase = 0.0;
        double const inPerOutStep = static_cast<double>(capSampleRate) / static_cast<double>(kDefaultSampleRateHz);
        int64_t lastSysCaptureMonoUs = 0;
        HANDLE const loopWaits[2] = { loopbackStopEvent.Get(), sampleEvent.Get() };

        while (!loopbackStop.load(std::memory_order_acquire) && running.load(std::memory_order_acquire))
        {
            DWORD const wr = ::WaitForMultipleObjects(2u, loopWaits, FALSE, 20u);
            if (wr == WAIT_OBJECT_0)
            {
                break;
            }
            if (wr != (WAIT_OBJECT_0 + 1u) && wr != WAIT_TIMEOUT)
            {
                exitGuard.SetHr(E_FAIL);
                break;
            }

            bool fatalCaptureErr = false;
            UINT32 packetFrames = 0;
            for (;;)
            {
                HRESULT const hrNext = captureClient->GetNextPacketSize(&packetFrames);
                if (FAILED(hrNext))
                {
                    exitGuard.SetHr(hrNext);
                    fatalCaptureErr = true;
                    break;
                }
                if (packetFrames == 0u) break;

                BYTE* pData = nullptr;
                UINT32 numFrames = 0;
                DWORD flags = 0;
                UINT64 qpcPos100ns = 0u;
                hr = captureClient->GetBuffer(&pData, &numFrames, &flags, nullptr, &qpcPos100ns);
                if (FAILED(hr))
                {
                    exitGuard.SetHr(hr);
                    fatalCaptureErr = true;
                    break;
                }

                size_t const inFrames = (std::min<size_t>)(numFrames, stereoInBuf.size() / 2u);
                bool const isSilent = ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0u) || (pData == nullptr);
                float peak = 0.0f;

                if (isSilent)
                {
                    std::fill_n(stereoInBuf.data(), inFrames * 2u, 0.0f);
                }
                else if (capIsFloat32)
                {
                    auto const* fSrc = reinterpret_cast<float const*>(pData);
                    for (size_t i = 0u; i < inFrames; ++i)
                    {
                        size_t const base = i * static_cast<size_t>(capChannels);
                        float const l = fSrc[base];
                        float const r = (capChannels >= 2u) ? fSrc[base + 1u] : l;
                        stereoInBuf[i * 2u] = l;
                        stereoInBuf[i * 2u + 1u] = r;
                        peak = (std::max)(peak, (std::max)(std::fabs(l), std::fabs(r)));
                    }
                }
                else if (capIsInt16)
                {
                    auto const* sSrc = reinterpret_cast<int16_t const*>(pData);
                    for (size_t i = 0u; i < inFrames; ++i)
                    {
                        size_t const base = i * static_cast<size_t>(capChannels);
                        int16_t const il = sSrc[base];
                        int16_t const ir = (capChannels >= 2u) ? sSrc[base + 1u] : il;
                        float const l = (il < 0) ? (static_cast<float>(il) / 32768.0f) : (static_cast<float>(il) / 32767.0f);
                        float const r = (ir < 0) ? (static_cast<float>(ir) / 32768.0f) : (static_cast<float>(ir) / 32767.0f);
                        stereoInBuf[i * 2u] = l;
                        stereoInBuf[i * 2u + 1u] = r;
                        peak = (std::max)(peak, (std::max)(std::fabs(l), std::fabs(r)));
                    }
                }

                bool const hasNonZeroSample = (!isSilent && peak > 1e-6f);
                recentLoopbackPeak.store(isSilent ? 0.0f : peak, std::memory_order_relaxed);

                float const* outPtr = stereoInBuf.data();
                size_t outFrames = inFrames;
                if (capSampleRate != kDefaultSampleRateHz && inFrames > 0u)
                {
                    size_t produced = 0u;
                    size_t const maxOut = resampled48kBuf.size() / 2u;
                    while (resamplePhase < static_cast<double>(inFrames) && produced < maxOut)
                    {
                        double l0 = 0.0, r0 = 0.0, l1 = 0.0, r1 = 0.0;
                        float frac = 0.0f;
                        if (resamplePhase < 0.0)
                        {
                            l0 = hasPrevResample ? static_cast<double>(prevResampleL) : static_cast<double>(stereoInBuf[0]);
                            r0 = hasPrevResample ? static_cast<double>(prevResampleR) : static_cast<double>(stereoInBuf[1]);
                            l1 = static_cast<double>(stereoInBuf[0]);
                            r1 = static_cast<double>(stereoInBuf[1]);
                            frac = static_cast<float>(resamplePhase + 1.0);
                        }
                        else
                        {
                            size_t const idx0 = (std::min)(static_cast<size_t>(resamplePhase), inFrames - 1u);
                            size_t const idx1 = (idx0 + 1u < inFrames) ? (idx0 + 1u) : idx0;
                            l0 = static_cast<double>(stereoInBuf[idx0 * 2u]);
                            r0 = static_cast<double>(stereoInBuf[idx0 * 2u + 1u]);
                            l1 = static_cast<double>(stereoInBuf[idx1 * 2u]);
                            r1 = static_cast<double>(stereoInBuf[idx1 * 2u + 1u]);
                            frac = static_cast<float>(resamplePhase - static_cast<double>(idx0));
                        }
                        resampled48kBuf[produced * 2u] = static_cast<float>(l0 + (l1 - l0) * frac);
                        resampled48kBuf[produced * 2u + 1u] = static_cast<float>(r0 + (r1 - r0) * frac);
                        ++produced;
                        resamplePhase += inPerOutStep;
                    }
                    resamplePhase -= static_cast<double>(inFrames);
                    prevResampleL = stereoInBuf[(inFrames - 1u) * 2u];
                    prevResampleR = stereoInBuf[(inFrames - 1u) * 2u + 1u];
                    hasPrevResample = true;
                    outPtr = resampled48kBuf.data();
                    outFrames = produced;
                }

                if (outFrames > 0u)
                {
                    diagLoopbackCallbacks.fetch_add(1u, std::memory_order_relaxed);
                    if (hasNonZeroSample)
                    {
                        diagLoopbackNonZeroCallbacks.fetch_add(1u, std::memory_order_relaxed);
                    }

                    if (IsRustBackendActive() && rustSysCaptureReady.load(std::memory_order_acquire))
                    {
                        int64_t const packetDurationUs = static_cast<int64_t>(
                            (static_cast<uint64_t>(outFrames) * 1000000ULL) / static_cast<uint64_t>(kDefaultSampleRateHz));
                        int64_t const fallbackFirstFrameUs = NowHostMonoUs() - packetDurationUs;
                        int64_t const captureMonoUs = ResolveWasapiCaptureMonoUs(
                            qpcPos100ns,
                            fallbackFirstFrameUs,
                            lastSysCaptureMonoUs,
                            static_cast<uint32_t>(outFrames),
                            kDefaultSampleRateHz);
                        lastSysCaptureMonoUs = captureMonoUs;
                        (void)RustAudioSyncBridge::PushSysCaptureRt(
                            rustSysCaptureCtx.ring,
                            outPtr,
                            static_cast<uint32_t>(outFrames),
                            captureMonoUs);
                    }

                    if (!IsRustBackendActive())
                    {
                        FanOutAudioToRenderSlots(0u, outPtr, outFrames);
                    }

                    if (anyPeerWantsSystemAudio.load(std::memory_order_acquire) && outboundSysAudioRing)
                    {
                        (void)outboundSysAudioRing->WriteFrames(outPtr, outFrames);
                    }

                    if (aecRefOwnerSlot.load(std::memory_order_acquire) == -3
                        && aecWanted.load(std::memory_order_relaxed)
                        && aecRenderRefRing)
                    {
                        size_t const refCount = (std::min)(outFrames, aecRefMonoBuf.size());
                        for (size_t i = 0u; i < refCount; ++i)
                        {
                            aecRefMonoBuf[i] = 0.5f * (outPtr[i * 2u] + outPtr[i * 2u + 1u]);
                        }
                        (void)aecRenderRefRing->WriteFrames(aecRefMonoBuf.data(), refCount);
                    }
                }

                (void)captureClient->ReleaseBuffer(numFrames);
            }
            if (fatalCaptureErr)
            {
                break;
            }
        }

        (void)audioClient->Stop();
    }

    // =========================================================================
    // Win32 WASAPI Shared Mode 定向渲染线程（绝不修改系统默认设备，RT-Safe）
    // =========================================================================

    void AudioMixerEngine::Impl::RenderWorkerLoopWin32(size_t slotIndex, std::string endpointPlatformUid)
    {
        if (slotIndex >= kMaxActiveRenderers || !renderSlots[slotIndex])
        {
            return;
        }
        RenderSlot& slot = *renderSlots[slotIndex];
        WorkerExitGuard exitGuard{
            slot.workerExited,
            slot.lastExitHr,
            slot.voluntaryStop,
            &slot.acceptingAudio,
            controlWakeEvent.Get(),
            0u
        };

        ScopedComInit com;
        if (!com.Ok())
        {
            exitGuard.SetHr(E_FAIL);
            return;
        }
        if (!slot.stopEvent)
        {
            exitGuard.SetHr(E_OUTOFMEMORY);
            return;
        }
        ScopedMmcssProAudio mmcss;

        std::wstring const wUid = Utf8ToWide(endpointPlatformUid);

        // 预分配 RT 混音与格式转换缓冲（启动一次分配，RT 循环内零分配零锁）
        std::vector<float> mixBuf(4096u * 2u, 0.0f);
        std::vector<float> srcBuf(4096u * 2u, 0.0f);
        std::vector<float> aecRefMonoBuf(4096u, 0.0f);
        std::vector<float> resampleSrc48kBuf(8192u * 2u, 0.0f);
        std::vector<float> outStereoBuf(4096u * 2u, 0.0f);

        std::array<uint64_t, kMaxRenderSources> lastAsrcUnderruns{};
        for (size_t s = 0u; s < kMaxRenderSources; ++s)
        {
            lastAsrcUnderruns[s] = slot.sources[s].asrc.UnderrunCount();
        }

        bool isBtA2dpOutput = false;
        bool isBtHfpOutput = false;
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            isBtHfpOutput = slot.isHfpFallback.load(std::memory_order_relaxed)
                || btHeadsetGroups.IsHfpRenderUid(endpointPlatformUid);
            isBtA2dpOutput = !isBtHfpOutput && btHeadsetGroups.IsA2dpRenderUid(endpointPlatformUid);
            if (!isBtA2dpOutput && !isBtHfpOutput)
            {
                auto it = localOutputsByUid.find(endpointPlatformUid);
                if (it != localOutputsByUid.end() && IsBluetoothAudioEndpointName(it->second.displayName))
                {
                    if (IsBluetoothHandsFreeName(it->second.displayName))
                    {
                        isBtHfpOutput = true;
                    }
                    else
                    {
                        isBtA2dpOutput = true;
                    }
                }
            }
        }

        int reactivateAttempts = 0;
        while (!slot.stopRequested.load(std::memory_order_acquire) && running.load(std::memory_order_acquire))
        {
            uint64_t const attemptBeginMs = SteadyNowMs();
            ComPtr<IMMDeviceEnumerator> enumerator;
            HRESULT hr = ::CoCreateInstance(
                __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(enumerator.Put()));
            if (FAILED(hr) || !enumerator)
            {
                exitGuard.SetHr(FAILED(hr) ? hr : E_FAIL);
                break;
            }

            ComPtr<IMMDevice> device;
            hr = enumerator->GetDevice(wUid.c_str(), device.Put());
            if (FAILED(hr) || !device)
            {
                exitGuard.SetHr(FAILED(hr) ? hr : HRESULT_FROM_WIN32(ERROR_NOT_FOUND));
                std::function<void(std::string const&, bool)> cb;
                std::string globalIdCopy;
                bool suppressedByBtHfp = false;
                uint64_t const nowMs = SteadyNowMs();
                {
                    std::lock_guard<std::mutex> lock(stateMutex);
                    if (btHeadsetGroups.ShouldSuppressDisconnectOrDegraded(slot.platformUid, nowMs))
                    {
                        suppressedByBtHfp = true;
                        btHeadsetGroups.MarkA2dpTemporarilyUnavailable(slot.platformUid, nowMs);
                    }
                    else
                    {
                        cb = callbacks.onOutputDeviceDisconnected;
                        globalIdCopy = slot.globalId;
                    }
                }
                if (!suppressedByBtHfp && cb && !globalIdCopy.empty())
                {
                    cb(globalIdCopy, slot.isPersonalHeadphone.load(std::memory_order_relaxed));
                }
                break;
            }

            DWORD devState = 0;
            hr = device->GetState(&devState);
            if (FAILED(hr) || devState != DEVICE_STATE_ACTIVE)
            {
                {
                    uint64_t const nowMs = SteadyNowMs();
                    std::lock_guard<std::mutex> lock(stateMutex);
                    if (btHeadsetGroups.ShouldSuppressDisconnectOrDegraded(slot.platformUid, nowMs))
                    {
                        btHeadsetGroups.MarkA2dpTemporarilyUnavailable(slot.platformUid, nowMs);
                    }
                }
                exitGuard.SetHr(FAILED(hr) ? hr : AUDCLNT_E_DEVICE_INVALIDATED);
                break;
            }

            ComPtr<IAudioClient> audioClient;
            hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(audioClient.Put()));
            if (FAILED(hr) || !audioClient)
            {
                exitGuard.SetHr(FAILED(hr) ? hr : AUDCLNT_E_ENDPOINT_CREATE_FAILED);
                break;
            }

            WAVEFORMATEXTENSIBLE wf = BuildFloat32WaveFormat(2u, kDefaultSampleRateHz);
            REFERENCE_TIME const bufferDurationHns = 200000; // 20 ms
            DWORD const streamFlags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK
                | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
                | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;

            uint32_t outSampleRate = kDefaultSampleRateHz;
            uint16_t outChannels = 2u;
            bool outIsFloat32 = true;
            bool outIsInt16 = false;

            hr = audioClient->Initialize(
                AUDCLNT_SHAREMODE_SHARED,
                streamFlags,
                bufferDurationHns,
                0,
                &wf.Format,
                &kMiDisplayRenderAudioSessionGuid);
            if (FAILED(hr))
            {
                if ((hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == AUDCLNT_E_RESOURCES_INVALIDATED)
                    && ++reactivateAttempts <= 3)
                {
                    if (slot.stopEvent && ::WaitForSingleObject(slot.stopEvent.Get(), 40u) != WAIT_TIMEOUT)
                    {
                        exitGuard.SetHr(S_OK);
                        break;
                    }
                    continue;
                }

                // GetMixFormat() 回退（打通蓝牙 HFP 8k/16k/24k/44.1kHz 1ch/2ch PCM16/Float32 渲染不断声）
                audioClient.Reset();
                HRESULT const hrReact = device->Activate(
                    __uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                    reinterpret_cast<void**>(audioClient.Put()));
                if (FAILED(hrReact) || !audioClient)
                {
                    exitGuard.SetHr(FAILED(hrReact) ? hrReact : hr);
                    break;
                }
                ScopedCoTaskMemWaveFormat mixFmt;
                HRESULT const hrMix = audioClient->GetMixFormat(mixFmt.Put());
                if (FAILED(hrMix) || !mixFmt || !ParseWaveFormatSampleKindWin32(mixFmt.Get(), outIsFloat32, outIsInt16))
                {
                    exitGuard.SetHr(FAILED(hrMix) ? hrMix : AUDCLNT_E_UNSUPPORTED_FORMAT);
                    break;
                }
                hr = audioClient->Initialize(
                    AUDCLNT_SHAREMODE_SHARED,
                    AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                    0,
                    0,
                    mixFmt.Get(),
                    &kMiDisplayRenderAudioSessionGuid);
                if (FAILED(hr))
                {
                    exitGuard.SetHr(hr);
                    break;
                }
                outSampleRate = mixFmt->nSamplesPerSec;
                outChannels = mixFmt->nChannels;
            }

            // 强制确保 MiDisplay 自身渲染会话未静音且满幅 1.0，杜绝系统音量合成器残留静音导致无声
            {
                ComPtr<ISimpleAudioVolume> sessionVol;
                if (SUCCEEDED(audioClient->GetService(
                        __uuidof(ISimpleAudioVolume),
                        reinterpret_cast<void**>(sessionVol.Put())))
                    && sessionVol)
                {
                    (void)sessionVol->SetMute(FALSE, nullptr);
                    (void)sessionVol->SetMasterVolume(1.0f, nullptr);
                }
            }

            UINT32 bufferFrames = 0;
            hr = audioClient->GetBufferSize(&bufferFrames);
            if (FAILED(hr) || bufferFrames == 0u)
            {
                exitGuard.SetHr(FAILED(hr) ? hr : E_FAIL);
                break;
            }

            // 非 RT 初始化阶段探测稳态 postBufferHwLatencyUs 并上报 Rust Core（RT 渲染期绝不写回锯齿 paddingUs！）
            WasapiLatencyProbeResult latencyProbe = ProbeWasapiEndpointLatencyWin32(
                audioClient.Get(),
                outSampleRate,
                bufferFrames,
                isBtA2dpOutput,
                isBtHfpOutput);
            slot.rustRenderCtx.hwLatencyUs.store(latencyProbe.postBufferHwLatencyUs, std::memory_order_relaxed);
            UpdateRustEndpointLatencyNonRt(
                kRustRenderSlotBase + static_cast<uint32_t>(slotIndex),
                latencyProbe.postBufferHwLatencyUs);
            RefreshLocalMaxActiveHwLatencyNonRt();

            ScopedHandle renderEvent(::CreateEventW(nullptr, FALSE, FALSE, nullptr));
            if (!renderEvent)
            {
                exitGuard.SetHr(E_OUTOFMEMORY);
                break;
            }
            hr = audioClient->SetEventHandle(renderEvent.Get());
            if (FAILED(hr))
            {
                exitGuard.SetHr(hr);
                break;
            }

            ComPtr<IAudioRenderClient> renderClient;
            hr = audioClient->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void**>(renderClient.Put()));
            if (FAILED(hr) || !renderClient)
            {
                exitGuard.SetHr(FAILED(hr) ? hr : E_FAIL);
                break;
            }

            // 预填首帧静音再 Start，消除启动爆音
            {
                BYTE* pInit = nullptr;
                if (SUCCEEDED(renderClient->GetBuffer(bufferFrames, &pInit)) && pInit != nullptr)
                {
                    size_t const sampleBytes = outIsFloat32 ? sizeof(float) : sizeof(int16_t);
                    std::memset(pInit, 0, static_cast<size_t>(bufferFrames) * static_cast<size_t>(outChannels) * sampleBytes);
                    (void)renderClient->ReleaseBuffer(bufferFrames, AUDCLNT_BUFFERFLAGS_SILENT);
                }
            }

            hr = audioClient->Start();
            if (FAILED(hr))
            {
                exitGuard.SetHr(hr);
                break;
            }
            {
                // 部分 WASAPI 共享模式驱动在 Start() 前 GetStreamLatency 返回 0 或占位值，启动后立即重探刷新稳态值
                WasapiLatencyProbeResult const postStartProbe = ProbeWasapiEndpointLatencyWin32(
                    audioClient.Get(),
                    outSampleRate,
                    bufferFrames,
                    isBtA2dpOutput,
                    isBtHfpOutput);
                if (postStartProbe.streamLatencyUs > 0u
                    || postStartProbe.postBufferHwLatencyUs != latencyProbe.postBufferHwLatencyUs)
                {
                    latencyProbe = postStartProbe;
                    slot.rustRenderCtx.hwLatencyUs.store(latencyProbe.postBufferHwLatencyUs, std::memory_order_relaxed);
                    UpdateRustEndpointLatencyNonRt(
                        kRustRenderSlotBase + static_cast<uint32_t>(slotIndex),
                        latencyProbe.postBufferHwLatencyUs);
                    RefreshLocalMaxActiveHwLatencyNonRt();
                }
            }
            {
                uint64_t const startedNowMs = SteadyNowMs();
                uint64_t const elapsedMs = (startedNowMs >= attemptBeginMs) ? (startedNowMs - attemptBeginMs) : 0u;
                LogAudioInfo("[Audio] renderSink start ok uid=" + endpointPlatformUid
                    + " sr=" + std::to_string(outSampleRate)
                    + " ch=" + std::to_string(outChannels)
                    + " fmt=" + (outIsFloat32 ? "f32" : "i16")
                    + " hfpFallback=" + (isBtHfpOutput ? "1" : "0")
                    + " loudspeaker=" + (slot.isLoudspeaker.load(std::memory_order_relaxed) ? "1" : "0")
                    + " backend=" + AudioEngineBackendName(static_cast<AudioEngineBackend>(audioEngineBackend.load(std::memory_order_relaxed)))
                    + " iaudioClient3=" + (latencyProbe.usedAudioClient3 ? "1" : "0")
                    + " postBufferHwLatencyUs=" + std::to_string(latencyProbe.postBufferHwLatencyUs)
                    + " streamLatencyUs=" + std::to_string(latencyProbe.streamLatencyUs)
                    + " elapsed=" + std::to_string(elapsedMs) + "ms");
            }

            reactivateAttempts = 0;
            slot.limiter.Reset();
            size_t resampleSrcAvail = 0u;
            double resamplePos = 0.0;
            double const resampleStep48kPerOut = static_cast<double>(kDefaultSampleRateHz)
                / static_cast<double>(outSampleRate);
            bool const direct48kStereoF32 = (outSampleRate == kDefaultSampleRateHz && outChannels == 2u && outIsFloat32);
            bool invalidated = false;
            HANDLE const loopWaits[2] = { slot.stopEvent.Get(), renderEvent.Get() };

            // 辅助 lambda：渲染 frames48k 帧 48kHz 立体声到 target48k（严格零锁零分配）
            auto render48kStereoBlock = [&](float* target48k, UINT32 frames48k, int64_t dacOutputMonoUs, bool useRustRt) noexcept -> bool {
                if (frames48k == 0u) return false;
                if (useRustRt)
                {
                    MdRenderResult const rr = RustAudioSyncBridge::RenderMixRt(
                        slot.rustRenderCtx.ctx,
                        slot.rustRenderCtx.endpointSlot,
                        target48k,
                        frames48k,
                        dacOutputMonoUs);
                    diagSyncErrorUs.store(rr.sync_error_us, std::memory_order_relaxed);
                    if (rr.underrun_occurred != 0u)
                    {
                        diagRenderUnderruns.fetch_add(1u, std::memory_order_relaxed);
                    }
                    size_t const totalSamples = static_cast<size_t>(frames48k) * 2u;
                    for (size_t i = 0u; i < totalSamples; ++i)
                    {
                        if (std::fabs(target48k[i]) > 1e-7f)
                        {
                            return true;
                        }
                    }
                    return false;
                }

                bool audible = false;
                std::fill_n(target48k, static_cast<size_t>(frames48k) * 2u, 0.0f);
                for (size_t s = 0u; s < kMaxRenderSources; ++s)
                {
                    auto& src = slot.sources[s];
                    uint32_t const targetEpoch = src.resetEpoch.load(std::memory_order_acquire);
                    if (targetEpoch != src.appliedResetEpoch)
                    {
                        src.appliedResetEpoch = targetEpoch;
                        src.asrc.Reset(static_cast<double>(src.targetLevelMs.load(std::memory_order_relaxed)));
                        lastAsrcUnderruns[s] = src.asrc.UnderrunCount();
                    }
                    if (!src.active.load(std::memory_order_acquire)) continue;

                    float const desiredGain = src.targetDigitalGain.load(std::memory_order_relaxed);
                    if (std::fabs(desiredGain - src.gainRamp.TargetGain()) > 1e-5f)
                    {
                        src.gainRamp.SetTarget(desiredGain, kDefaultFrameSamples5ms);
                    }
                    if (!src.hasReceivedAudio.load(std::memory_order_acquire)) continue;

                    bool const dtxSleep = src.dtxSleeping.load(std::memory_order_acquire);
                    if (dtxSleep && src.ring.AvailableFrames() == 0u) continue;

                    if (s == 0u)
                    {
                        size_t const got = src.ring.ReadFrames(srcBuf.data(), frames48k);
                        if (got < frames48k)
                        {
                            if (desiredGain > 0.0f && !dtxSleep)
                            {
                                diagRenderUnderruns.fetch_add(1u, std::memory_order_relaxed);
                            }
                            std::fill_n(srcBuf.data() + got * 2u, (frames48k - got) * 2u, 0.0f);
                        }
                    }
                    else
                    {
                        src.asrc.SetTargetLevelMs(static_cast<double>(src.targetLevelMs.load(std::memory_order_relaxed)));
                        src.asrc.ProcessFromRing(src.ring, srcBuf.data(), frames48k, !dtxSleep);
                        uint64_t const curUnderruns = src.asrc.UnderrunCount();
                        if (curUnderruns > lastAsrcUnderruns[s])
                        {
                            diagRenderUnderruns.fetch_add(curUnderruns - lastAsrcUnderruns[s], std::memory_order_relaxed);
                        }
                        lastAsrcUnderruns[s] = curUnderruns;
                        diagAsrcRatioPpm.store(src.asrc.CurrentRatioPpm(), std::memory_order_relaxed);
                        diagRingLevelMs.store(src.ring.LevelMs(), std::memory_order_relaxed);
                    }

                    src.gainRamp.ProcessInPlace(srcBuf.data(), frames48k, 2u);
                    if (desiredGain > 0.0f || src.gainRamp.CurrentGain() > 0.0f)
                    {
                        audible = true;
                        size_t const totalSamples = static_cast<size_t>(frames48k) * 2u;
                        for (size_t i = 0u; i < totalSamples; ++i)
                        {
                            target48k[i] += srcBuf[i];
                        }
                    }
                }
                if (audible)
                {
                    slot.limiter.ProcessInPlace(target48k, frames48k, 2u);
                }
                return audible;
            };

            while (!slot.stopRequested.load(std::memory_order_acquire) && running.load(std::memory_order_acquire))
            {
                DWORD const wr = ::WaitForMultipleObjects(2u, loopWaits, FALSE, 30u);
                if (wr == WAIT_OBJECT_0)
                {
                    break;
                }
                if (wr != (WAIT_OBJECT_0 + 1u) && wr != WAIT_TIMEOUT)
                {
                    exitGuard.SetHr(E_FAIL);
                    break;
                }

                UINT32 padding = 0;
                hr = audioClient->GetCurrentPadding(&padding);
                if (hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == AUDCLNT_E_RESOURCES_INVALIDATED)
                {
                    exitGuard.SetHr(hr);
                    invalidated = true;
                    break;
                }
                if (FAILED(hr))
                {
                    exitGuard.SetHr(hr);
                    break;
                }

                UINT32 const avail = (bufferFrames > padding) ? (bufferFrames - padding) : 0u;
                if (avail == 0u)
                {
                    continue;
                }

                UINT32 const maxByMix = static_cast<UINT32>(mixBuf.size() / 2u);
                UINT32 const maxByResample = (outSampleRate == kDefaultSampleRateHz)
                    ? maxByMix
                    : static_cast<UINT32>((std::max)(1.0, std::floor(static_cast<double>((resampleSrc48kBuf.size() / 2u) - 4u) / resampleStep48kPerOut)));
                UINT32 const toRender = (std::min)(avail, (std::min)(maxByMix, maxByResample));
                if (toRender == 0u) continue;

                BYTE* pOut = nullptr;
                hr = renderClient->GetBuffer(toRender, &pOut);
                if (hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == AUDCLNT_E_RESOURCES_INVALIDATED)
                {
                    exitGuard.SetHr(hr);
                    invalidated = true;
                    break;
                }
                if (FAILED(hr) || pOut == nullptr)
                {
                    exitGuard.SetHr(FAILED(hr) ? hr : E_FAIL);
                    break;
                }

                // 精确计算首帧离开 DAC 的单调时间（严禁把锯齿 paddingUs 写回 slot.rustRenderCtx.hwLatencyUs！）
                bool const useRustRt = IsRustBackendActive() && slot.rustRenderReady.load(std::memory_order_acquire);
                int64_t const nowQpcUs = NowHostMonoUs();
                int64_t const dacOutputMonoUs = ComputeDacOutputMonoUs(
                    nowQpcUs,
                    padding,
                    outSampleRate,
                    latencyProbe.postBufferHwLatencyUs);

                bool anyAudible = false;
                if (direct48kStereoF32)
                {
                    anyAudible = render48kStereoBlock(mixBuf.data(), toRender, dacOutputMonoUs, useRustRt);
                    if (anyAudible)
                    {
                        std::memcpy(pOut, mixBuf.data(), static_cast<size_t>(toRender) * 2u * sizeof(float));
                        (void)renderClient->ReleaseBuffer(toRender, 0u);

                        if (slot.isLoudspeaker.load(std::memory_order_relaxed)
                            && aecRefOwnerSlot.load(std::memory_order_acquire) == static_cast<int>(slotIndex)
                            && aecWanted.load(std::memory_order_relaxed)
                            && aecRenderRefRing)
                        {
                            for (size_t i = 0u; i < toRender; ++i)
                            {
                                aecRefMonoBuf[i] = 0.5f * (mixBuf[i * 2u] + mixBuf[i * 2u + 1u]);
                            }
                            (void)aecRenderRefRing->WriteFrames(aecRefMonoBuf.data(), toRender);
                        }
                    }
                    else
                    {
                        (void)renderClient->ReleaseBuffer(toRender, AUDCLNT_BUFFERFLAGS_SILENT);
                    }
                    continue;
                }

                // 兼容回退路径（HFP 8k/16k/24k/44.1kHz、1ch 单声道下混、PCM16/Float32）
                float const* renderStereoSrc = nullptr;
                if (outSampleRate == kDefaultSampleRateHz)
                {
                    anyAudible = render48kStereoBlock(outStereoBuf.data(), toRender, dacOutputMonoUs, useRustRt);
                    renderStereoSrc = outStereoBuf.data();
                }
                else
                {
                    size_t const needSrc = static_cast<size_t>(
                        std::ceil(resamplePos + static_cast<double>(toRender) * resampleStep48kPerOut)) + 2u;
                    size_t const cappedNeed = (std::min)(needSrc, resampleSrc48kBuf.size() / 2u);
                    if (cappedNeed > resampleSrcAvail)
                    {
                        size_t const pullFrames = cappedNeed - resampleSrcAvail;
                        bool const pulledAudible = render48kStereoBlock(
                            resampleSrc48kBuf.data() + resampleSrcAvail * 2u,
                            static_cast<UINT32>(pullFrames),
                            dacOutputMonoUs,
                            useRustRt);
                        if (pulledAudible) anyAudible = true;
                        resampleSrcAvail += pullFrames;
                    }
                    for (UINT32 i = 0u; i < toRender; ++i)
                    {
                        size_t const idx0 = (resampleSrcAvail > 0u)
                            ? (std::min)(static_cast<size_t>(resamplePos), resampleSrcAvail - 1u)
                            : 0u;
                        size_t const idx1 = (idx0 + 1u < resampleSrcAvail) ? (idx0 + 1u) : idx0;
                        float const frac = static_cast<float>(resamplePos - static_cast<double>(static_cast<size_t>(resamplePos)));
                        float const l = (resampleSrcAvail > 0u)
                            ? (resampleSrc48kBuf[idx0 * 2u] * (1.0f - frac) + resampleSrc48kBuf[idx1 * 2u] * frac)
                            : 0.0f;
                        float const r = (resampleSrcAvail > 0u)
                            ? (resampleSrc48kBuf[idx0 * 2u + 1u] * (1.0f - frac) + resampleSrc48kBuf[idx1 * 2u + 1u] * frac)
                            : 0.0f;
                        outStereoBuf[i * 2u] = l;
                        outStereoBuf[i * 2u + 1u] = r;
                        if (std::fabs(l) > 1e-7f || std::fabs(r) > 1e-7f) anyAudible = true;
                        resamplePos += resampleStep48kPerOut;
                    }
                    size_t const consumed = (std::min)(static_cast<size_t>(resamplePos), resampleSrcAvail);
                    if (consumed > 0u)
                    {
                        size_t const rem = resampleSrcAvail - consumed;
                        if (rem > 0u)
                        {
                            std::memmove(
                                resampleSrc48kBuf.data(),
                                resampleSrc48kBuf.data() + consumed * 2u,
                                rem * 2u * sizeof(float));
                        }
                        resampleSrcAvail = rem;
                        resamplePos -= static_cast<double>(consumed);
                    }
                    renderStereoSrc = outStereoBuf.data();
                }

                if (!anyAudible)
                {
                    (void)renderClient->ReleaseBuffer(toRender, AUDCLNT_BUFFERFLAGS_SILENT);
                    continue;
                }

                if (outIsFloat32)
                {
                    auto* dst = reinterpret_cast<float*>(pOut);
                    for (UINT32 i = 0u; i < toRender; ++i)
                    {
                        float const l = renderStereoSrc[i * 2u];
                        float const r = renderStereoSrc[i * 2u + 1u];
                        size_t const base = static_cast<size_t>(i) * static_cast<size_t>(outChannels);
                        if (outChannels == 1u)
                        {
                            dst[base] = 0.5f * (l + r);
                        }
                        else
                        {
                            dst[base] = l;
                            dst[base + 1u] = r;
                            for (uint16_t ch = 2u; ch < outChannels; ++ch)
                            {
                                dst[base + static_cast<size_t>(ch)] = 0.0f;
                            }
                        }
                    }
                }
                else if (outIsInt16)
                {
                    auto* dst = reinterpret_cast<int16_t*>(pOut);
                    auto toI16 = [](float s) noexcept -> int16_t {
                        float const c = std::clamp(s, -1.0f, 1.0f);
                        float const scaled = (c >= 0.0f) ? (c * 32767.0f) : (c * 32768.0f);
                        return static_cast<int16_t>(std::clamp(static_cast<int>(std::lround(scaled)), -32768, 32767));
                    };
                    for (UINT32 i = 0u; i < toRender; ++i)
                    {
                        float const l = renderStereoSrc[i * 2u];
                        float const r = renderStereoSrc[i * 2u + 1u];
                        size_t const base = static_cast<size_t>(i) * static_cast<size_t>(outChannels);
                        if (outChannels == 1u)
                        {
                            dst[base] = toI16(0.5f * (l + r));
                        }
                        else
                        {
                            dst[base] = toI16(l);
                            dst[base + 1u] = toI16(r);
                            for (uint16_t ch = 2u; ch < outChannels; ++ch)
                            {
                                dst[base + static_cast<size_t>(ch)] = 0;
                            }
                        }
                    }
                }
                (void)renderClient->ReleaseBuffer(toRender, 0u);
            }

            (void)audioClient->Stop();

            if (invalidated && !slot.stopRequested.load(std::memory_order_acquire))
            {
                bool shouldFastFailoverToHfp = false;
                {
                    uint64_t const nowMs = SteadyNowMs();
                    std::lock_guard<std::mutex> lock(stateMutex);
                    if (!isBtHfpOutput && btHeadsetGroups.ShouldSuppressDisconnectOrDegraded(slot.platformUid, nowMs))
                    {
                        btHeadsetGroups.MarkA2dpTemporarilyUnavailable(slot.platformUid, nowMs);
                        shouldFastFailoverToHfp = true;
                    }
                }
                if (shouldFastFailoverToHfp)
                {
                    // A2DP 在开麦期间被 Windows 抢占：立即退出以便 ReconcileWorkersWin32 毫秒级透明切往同组 HFP Render
                    LogAudioInfo("[Audio] Bluetooth A2DP invalidated during HFP mic guard; exiting for transparent HFP failover.");
                    break;
                }
                if (++reactivateAttempts <= 3)
                {
                    LogAudioInfo("[Audio] WASAPI render client invalidated (e.g. BT profile switch); reactivating.");
                    if (slot.stopEvent && ::WaitForSingleObject(slot.stopEvent.Get(), 50u) != WAIT_TIMEOUT)
                    {
                        exitGuard.SetHr(S_OK);
                        break;
                    }
                    continue;
                }
            }
            break;
        }
    }

    // =========================================================================
    // Win32 物理麦克风采集 + 懒加载 AEC3 管线（严禁对物理麦硬件调静音，支持 HFP GetMixFormat 回退）
    // =========================================================================

    void AudioMixerEngine::Impl::MicCaptureLoopWin32(std::string micPlatformUid)
    {
        uint64_t const startBeginMs = SteadyNowMs();
        WorkerExitGuard exitGuard{
            micExited,
            micLastHr,
            micVoluntaryStop,
            nullptr,
            controlWakeEvent.Get(),
            0u
        };
        struct MicLevelClearOnExitGuard
        {
            std::atomic<uint16_t>& levelPermille;
            std::atomic<bool> const& calOnly;
            std::atomic<bool> const& isLocal;
            ~MicLevelClearOnExitGuard() noexcept
            {
                if (!calOnly.load(std::memory_order_acquire) && isLocal.load(std::memory_order_acquire))
                {
                    levelPermille.store(0u, std::memory_order_relaxed);
                }
            }
        } levelExitGuard{ activeMicLevelPermille, calibrationOnlyMic, activeMicIsLocal };

        ScopedComInit com;
        if (!com.Ok())
        {
            exitGuard.SetHr(E_FAIL);
            return;
        }
        if (!micStopEvent)
        {
            exitGuard.SetHr(E_OUTOFMEMORY);
            return;
        }
        ScopedMmcssProAudio mmcss;

        ComPtr<IMMDeviceEnumerator> enumerator;
        HRESULT hr = ::CoCreateInstance(
            __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
            __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(enumerator.Put()));
        if (FAILED(hr) || !enumerator)
        {
            exitGuard.SetHr(FAILED(hr) ? hr : E_FAIL);
            return;
        }

        std::wstring const wUid = Utf8ToWide(micPlatformUid);
        ComPtr<IMMDevice> device;
        hr = enumerator->GetDevice(wUid.c_str(), device.Put());
        if (FAILED(hr) || !device)
        {
            exitGuard.SetHr(FAILED(hr) ? hr : HRESULT_FROM_WIN32(ERROR_NOT_FOUND));
            return;
        }

        ComPtr<IAudioClient> audioClient;
        hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(audioClient.Put()));
        if (FAILED(hr) || !audioClient)
        {
            exitGuard.SetHr(FAILED(hr) ? hr : AUDCLNT_E_ENDPOINT_CREATE_FAILED);
            return;
        }

        WAVEFORMATEXTENSIBLE wf = BuildFloat32WaveFormat(1u, kDefaultSampleRateHz);
        DWORD const streamFlags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK
            | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
            | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;

        uint32_t capSampleRate = kDefaultSampleRateHz;
        uint16_t capChannels = 1u;
        bool capIsFloat32 = true;
        bool capIsInt16 = false;

        hr = audioClient->Initialize(
            AUDCLNT_SHAREMODE_SHARED,
            streamFlags,
            200000, // 20 ms
            0,
            &wf.Format,
            nullptr);
        if (FAILED(hr))
        {
            // BT HFP 8k/16k/24k/32k/44.1kHz 1ch/2ch PCM16/Float32 自适应回退
            audioClient.Reset();
            HRESULT const hrReact = device->Activate(
                __uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                reinterpret_cast<void**>(audioClient.Put()));
            if (FAILED(hrReact) || !audioClient)
            {
                exitGuard.SetHr(FAILED(hrReact) ? hrReact : hr);
                return;
            }
            ScopedCoTaskMemWaveFormat mixFmt;
            HRESULT const hrMix = audioClient->GetMixFormat(mixFmt.Put());
            if (FAILED(hrMix) || !mixFmt || !ParseWaveFormatSampleKindWin32(mixFmt.Get(), capIsFloat32, capIsInt16))
            {
                exitGuard.SetHr(FAILED(hrMix) ? hrMix : AUDCLNT_E_UNSUPPORTED_FORMAT);
                return;
            }
            hr = audioClient->Initialize(
                AUDCLNT_SHAREMODE_SHARED,
                AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                0,
                0,
                mixFmt.Get(),
                nullptr);
            if (FAILED(hr))
            {
                exitGuard.SetHr(hr);
                return;
            }
            capSampleRate = mixFmt->nSamplesPerSec;
            capChannels = mixFmt->nChannels;
        }

        ScopedHandle capEvent(::CreateEventW(nullptr, FALSE, FALSE, nullptr));
        if (!capEvent)
        {
            exitGuard.SetHr(E_OUTOFMEMORY);
            return;
        }
        hr = audioClient->SetEventHandle(capEvent.Get());
        if (FAILED(hr))
        {
            exitGuard.SetHr(hr);
            return;
        }

        ComPtr<IAudioCaptureClient> captureClient;
        hr = audioClient->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void**>(captureClient.Put()));
        if (FAILED(hr) || !captureClient)
        {
            exitGuard.SetHr(FAILED(hr) ? hr : E_FAIL);
            return;
        }

        hr = audioClient->Start();
        if (FAILED(hr))
        {
            exitGuard.SetHr(hr);
            return;
        }
        {
            uint64_t const startedNowMs = SteadyNowMs();
            uint64_t const elapsedMs = (startedNowMs >= startBeginMs) ? (startedNowMs - startBeginMs) : 0u;
            LogAudioInfo("[Audio] micCapture start ok uid=" + micPlatformUid
                + " sr=" + std::to_string(capSampleRate)
                + " ch=" + std::to_string(capChannels)
                + " fmt=" + (capIsFloat32 ? "f32" : "i16")
                + " calOnly=" + (calibrationOnlyMic.load(std::memory_order_acquire) ? "1" : "0")
                + " elapsed=" + std::to_string(elapsedMs) + "ms");
        }

        // 探测物理麦克风硬件输入延迟（用于 Log-Chirp 标定扣除输入管线延迟）
        int64_t micInputLatencyUs = 0;
        {
            REFERENCE_TIME streamLatHns = 0;
            if (SUCCEEDED(audioClient->GetStreamLatency(&streamLatHns)) && streamLatHns > 0)
            {
                micInputLatencyUs += static_cast<int64_t>(streamLatHns / 10);
            }
            REFERENCE_TIME defPeriodHns = 0;
            REFERENCE_TIME minPeriodHns = 0;
            if (SUCCEEDED(audioClient->GetDevicePeriod(&defPeriodHns, &minPeriodHns)) && defPeriodHns > 0)
            {
                micInputLatencyUs += static_cast<int64_t>(defPeriodHns / 10);
            }
        }

        // RT 预分配缓冲：支持原生 48kHz 与任意 HFP/蓝牙采样率（8k/16k/24k/32k/44.1kHz -> 48kHz 单声道线性重采样）
        std::vector<float> rawMonoBuf(4096u, 0.0f);
        std::vector<float> resampled48kMonoBuf(24576u, 0.0f);
        float prevResampleSample = 0.0f;
        bool hasPrevResampleSample = false;
        double resamplePhase = 0.0;
        double const inPerOutStep = static_cast<double>(capSampleRate) / static_cast<double>(kDefaultSampleRateHz);

        std::array<float, kAecFrameSamples> blockBuf{};
        std::array<float, kAecFrameSamples> renderRefBuf{};
        std::array<float, kAecFrameSamples> zeroBlock{};
        size_t blockFill = 0u;
        int64_t currentBlockStartMonoUs = 0;
        int64_t lastMicPacketMonoUs = 0;
        int64_t lastRustMicPushMonoUs = 0;
        LinearGainRamp micGainRamp(activeMicMuted.load(std::memory_order_relaxed) ? 0.0f : activeMicGain.load(std::memory_order_relaxed), kAecFrameSamples);
        SoftKneeLimiter micLimiter(static_cast<double>(kDefaultSampleRateHz));
        MicLevelEnvelopeFollower micLevelEnv;
        HANDLE const loopWaits[2] = { micStopEvent.Get(), capEvent.Get() };

        while (!micStop.load(std::memory_order_acquire) && running.load(std::memory_order_acquire))
        {
            DWORD const wr = ::WaitForMultipleObjects(2u, loopWaits, FALSE, 20u);
            if (wr == WAIT_OBJECT_0)
            {
                break;
            }
            if (wr != (WAIT_OBJECT_0 + 1u) && wr != WAIT_TIMEOUT)
            {
                exitGuard.SetHr(E_FAIL);
                break;
            }

            bool fatalCaptureErr = false;
            UINT32 packetFrames = 0;
            for (;;)
            {
                HRESULT const hrNext = captureClient->GetNextPacketSize(&packetFrames);
                if (FAILED(hrNext))
                {
                    exitGuard.SetHr(hrNext);
                    fatalCaptureErr = true;
                    break;
                }
                if (packetFrames == 0u)
                {
                    break;
                }

                BYTE* pData = nullptr;
                UINT32 numFrames = 0;
                DWORD flags = 0;
                UINT64 qpcPos100ns = 0;
                hr = captureClient->GetBuffer(&pData, &numFrames, &flags, nullptr, &qpcPos100ns);
                if (FAILED(hr))
                {
                    exitGuard.SetHr(hr);
                    fatalCaptureErr = true;
                    break;
                }

                // WASAPI pu64QPCPosition 为 100ns QPC 单位，按实际采集采样率校验与单调推进
                int64_t const fallbackPacketUs = NowHostMonoUs()
                    - static_cast<int64_t>((static_cast<uint64_t>(numFrames) * 1'000'000ull) / static_cast<uint64_t>(capSampleRate));
                int64_t const validatedPacketUs = ResolveWasapiCaptureMonoUs(
                    qpcPos100ns,
                    fallbackPacketUs,
                    lastMicPacketMonoUs,
                    numFrames,
                    capSampleRate);
                lastMicPacketMonoUs = validatedPacketUs;
                int64_t const packetFirstSampleMonoUs = validatedPacketUs - micInputLatencyUs;

                bool const isSilent = ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0u) || (pData == nullptr);

                // 转换为单声道 float 并按需线性重采样至 48kHz
                float const* src48k = nullptr;
                size_t frames48k = 0u;
                if (capSampleRate == kDefaultSampleRateHz && capChannels == 1u && capIsFloat32)
                {
                    src48k = isSilent ? nullptr : reinterpret_cast<float const*>(pData);
                    frames48k = static_cast<size_t>(numFrames);
                }
                else
                {
                    size_t const inFrames = (std::min<size_t>)(numFrames, rawMonoBuf.size());
                    if (isSilent)
                    {
                        std::fill_n(rawMonoBuf.data(), inFrames, 0.0f);
                    }
                    else if (capIsFloat32)
                    {
                        auto const* fSrc = reinterpret_cast<float const*>(pData);
                        float const invCh = 1.0f / static_cast<float>(capChannels);
                        for (size_t i = 0u; i < inFrames; ++i)
                        {
                            float sum = 0.0f;
                            size_t const base = i * static_cast<size_t>(capChannels);
                            for (uint16_t ch = 0u; ch < capChannels; ++ch)
                            {
                                sum += fSrc[base + static_cast<size_t>(ch)];
                            }
                            rawMonoBuf[i] = sum * invCh;
                        }
                    }
                    else if (capIsInt16)
                    {
                        auto const* sSrc = reinterpret_cast<int16_t const*>(pData);
                        float const invCh = 1.0f / static_cast<float>(capChannels);
                        for (size_t i = 0u; i < inFrames; ++i)
                        {
                            float sum = 0.0f;
                            size_t const base = i * static_cast<size_t>(capChannels);
                            for (uint16_t ch = 0u; ch < capChannels; ++ch)
                            {
                                int16_t const s = sSrc[base + static_cast<size_t>(ch)];
                                sum += (s < 0) ? (static_cast<float>(s) / 32768.0f) : (static_cast<float>(s) / 32767.0f);
                            }
                            rawMonoBuf[i] = sum * invCh;
                        }
                    }

                    if (capSampleRate == kDefaultSampleRateHz)
                    {
                        src48k = rawMonoBuf.data();
                        frames48k = inFrames;
                    }
                    else if (inFrames > 0u)
                    {
                        size_t produced = 0u;
                        size_t const maxOut = resampled48kMonoBuf.size();
                        while (resamplePhase < static_cast<double>(inFrames) && produced < maxOut)
                        {
                            float s0 = 0.0f;
                            float s1 = 0.0f;
                            float frac = 0.0f;
                            if (resamplePhase < 0.0)
                            {
                                s0 = hasPrevResampleSample ? prevResampleSample : rawMonoBuf[0];
                                s1 = rawMonoBuf[0];
                                frac = static_cast<float>(resamplePhase + 1.0);
                            }
                            else
                            {
                                size_t const idx0 = (std::min)(static_cast<size_t>(resamplePhase), inFrames - 1u);
                                size_t const idx1 = (idx0 + 1u < inFrames) ? (idx0 + 1u) : idx0;
                                s0 = rawMonoBuf[idx0];
                                s1 = rawMonoBuf[idx1];
                                frac = static_cast<float>(resamplePhase - static_cast<double>(idx0));
                            }
                            resampled48kMonoBuf[produced++] = s0 + (s1 - s0) * frac;
                            resamplePhase += inPerOutStep;
                        }
                        resamplePhase -= static_cast<double>(inFrames);
                        prevResampleSample = rawMonoBuf[inFrames - 1u];
                        hasPrevResampleSample = true;
                        src48k = resampled48kMonoBuf.data();
                        frames48k = produced;
                    }
                }

                size_t consumed = 0u;
                while (consumed < frames48k)
                {
                    if (blockFill == 0u)
                    {
                        currentBlockStartMonoUs = packetFirstSampleMonoUs
                            + static_cast<int64_t>((static_cast<uint64_t>(consumed) * 1'000'000ull) / kDefaultSampleRateHz);
                    }
                    size_t const need = kAecFrameSamples - blockFill;
                    size_t const take = (std::min)(need, frames48k - consumed);
                    if (src48k == nullptr)
                    {
                        std::fill_n(blockBuf.data() + blockFill, take, 0.0f);
                    }
                    else
                    {
                        std::memcpy(blockBuf.data() + blockFill, src48k + consumed, take * sizeof(float));
                    }
                    blockFill += take;
                    consumed += take;

                    if (blockFill == kAecFrameSamples)
                    {
                        blockFill = 0u;

                        // 0. 若正在进行声学 Log-Chirp 标定，在 AEC3 之前无锁截取原始单声道麦样与精确首样本时间戳（避免 AEC3 消除 Chirp！）
                        if (chirpCalibrationActive.load(std::memory_order_acquire) && chirpCalCaptureRing)
                        {
                            if (chirpCalCaptureRing->WriteFrames(blockBuf.data(), kAecFrameSamples) == kAecFrameSamples)
                            {
                                chirpCalTsRing.Push(currentBlockStartMonoUs);
                            }
                        }

                        // 若本次采麦仅用于 Chirp 声学校准临时借麦：绝不进 AEC3、不向外网发麦包、不更新/不清零可见电平！
                        if (calibrationOnlyMic.load(std::memory_order_acquire))
                        {
                            continue;
                        }

                        // 1. 按需懒加载 WebRTC AEC3（纯耳机态 0 CPU 旁路，外放态自动 15ms 交叉淡入淡出）
                        bool const wantAec = aecWanted.load(std::memory_order_acquire);
                        float const* refPtr = nullptr;
                        if (wantAec && aecRenderRefRing)
                        {
                            size_t const refGot = aecRenderRefRing->ReadFrames(renderRefBuf.data(), kAecFrameSamples);
                            if (refGot < kAecFrameSamples)
                            {
                                std::fill_n(renderRefBuf.data() + refGot, kAecFrameSamples - refGot, 0.0f);
                            }
                            refPtr = renderRefBuf.data();
                        }
                        int const delayHintMs = (aecRefOwnerSlot.load(std::memory_order_relaxed) >= 0) ? 25 : 65;
                        aecProcessor.Process10msBlock(blockBuf.data(), refPtr, wantAec, delayHintMs, SteadyNowMs());
                        aecActive.store(aecProcessor.IsActive(), std::memory_order_release);
                        diagAecDelayMs.store(aecProcessor.EstimatedDelayMs(), std::memory_order_relaxed);
                        diagAecErleDb.store(static_cast<double>(aecProcessor.EstimatedErleDb()), std::memory_order_relaxed);

                        // 2. 软件主麦增益斜坡 + 全局闭麦门控 + 软限幅（绝不操作物理麦硬件 Mute）
                        bool const micMutedNow = activeMicMuted.load(std::memory_order_relaxed);
                        float const desiredMicGain = micMutedNow
                            ? 0.0f
                            : activeMicGain.load(std::memory_order_relaxed);
                        if (std::fabs(desiredMicGain - micGainRamp.TargetGain()) > 1e-5f)
                        {
                            micGainRamp.SetTarget(desiredMicGain, kAecFrameSamples);
                        }
                        micGainRamp.ProcessInPlace(blockBuf.data(), kAecFrameSamples, 1u);
                        micLimiter.ProcessInPlace(blockBuf.data(), kAecFrameSamples, 1u);

                        // 2.2 实时收音电平包络更新（与 macOS 100% 数学一致；静音立即清零）
                        if (micMutedNow)
                        {
                            micLevelEnv.Reset();
                            activeMicLevelPermille.store(0u, std::memory_order_relaxed);
                        }
                        else
                        {
                            uint16_t const lvl = micLevelEnv.ProcessFrame(blockBuf.data(), kAecFrameSamples);
                            activeMicLevelPermille.store(lvl, std::memory_order_relaxed);
                        }

                        // 2.5 Rust Sync v3 无锁 RT 麦克风采集推流（零锁零堆分配，采用经校验的硬件 QPC 时间戳）
                        if (IsRustBackendActive() && rustMicCaptureReady.load(std::memory_order_acquire))
                        {
                            constexpr int64_t kMicBlockDurationUs =
                                static_cast<int64_t>((static_cast<uint64_t>(kAecFrameSamples) * 1'000'000ull) / kDefaultSampleRateHz);
                            int64_t const micPushMonoUs = (lastRustMicPushMonoUs > 0LL && currentBlockStartMonoUs <= lastRustMicPushMonoUs)
                                ? (lastRustMicPushMonoUs + kMicBlockDurationUs)
                                : currentBlockStartMonoUs;
                            lastRustMicPushMonoUs = micPushMonoUs;
                            (void)RustAudioSyncBridge::PushMicCaptureRt(
                                rustMicCaptureCtx.ring,
                                blockBuf.data(),
                                static_cast<uint32_t>(kAecFrameSamples),
                                micPushMonoUs);
                        }

                        // 3. 按需推送给对端 UDP 订阅者
                        if (anyPeerWantsActiveMic.load(std::memory_order_acquire) && outboundMicAudioRing)
                        {
                            (void)outboundMicAudioRing->WriteFrames(blockBuf.data(), kAecFrameSamples);
                        }

                        // 4. 推送给本机虚拟麦（勾选本机时写干净语音，未勾选时写零帧实现本机防串麦软隔离）
                        if (activeMicIsLocal.load(std::memory_order_acquire) && localVirtualMicRing)
                        {
                            float const* toLocal = localReceivesActiveMic.load(std::memory_order_relaxed)
                                ? blockBuf.data()
                                : zeroBlock.data();
                            (void)localVirtualMicRing->WriteFrames(toLocal, kAecFrameSamples);
                        }
                    }
                }

                (void)captureClient->ReleaseBuffer(numFrames);
            }
            if (fatalCaptureErr)
            {
                break;
            }
        }

        (void)audioClient->Stop();
        aecProcessor.DestroyHandle();
        aecActive.store(false, std::memory_order_release);
    }

    // =========================================================================
    // Win32 虚拟麦 Render 端点定向注入线程（VB-Cable / Voicemeeter / VAC）
    // =========================================================================

    void AudioMixerEngine::Impl::VirtualMicRenderLoopWin32(std::string virtualRenderPlatformUid)
    {
        uint64_t const startBeginMs = SteadyNowMs();
        WorkerExitGuard exitGuard{
            virtualMicExited,
            virtualMicLastHr,
            virtualMicVoluntaryStop,
            nullptr,
            controlWakeEvent.Get(),
            0u
        };

        ScopedComInit com;
        if (!com.Ok())
        {
            exitGuard.SetHr(E_FAIL);
            return;
        }
        if (!virtualMicStopEvent)
        {
            exitGuard.SetHr(E_OUTOFMEMORY);
            return;
        }
        ScopedMmcssProAudio mmcss;

        ComPtr<IMMDeviceEnumerator> enumerator;
        HRESULT hr = ::CoCreateInstance(
            __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
            __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(enumerator.Put()));
        if (FAILED(hr) || !enumerator)
        {
            exitGuard.SetHr(FAILED(hr) ? hr : E_FAIL);
            return;
        }

        std::wstring const wUid = Utf8ToWide(virtualRenderPlatformUid);
        ComPtr<IMMDevice> device;
        hr = enumerator->GetDevice(wUid.c_str(), device.Put());
        if (FAILED(hr) || !device)
        {
            exitGuard.SetHr(FAILED(hr) ? hr : HRESULT_FROM_WIN32(ERROR_NOT_FOUND));
            return;
        }

        // 1. 自动解除 VB-Cable Render 端点意外静音与零音量（仅针对该虚拟渲染桥接，绝不触碰物理设备或 IPolicyConfig）
        BOOL epMuted = FALSE;
        FLOAT epVolScalar = 1.0f;
        {
            ComPtr<IAudioEndpointVolume> epVol;
            if (SUCCEEDED(device->Activate(
                    __uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
                    reinterpret_cast<void**>(epVol.Put()))) && epVol)
            {
                if (SUCCEEDED(epVol->GetMute(&epMuted)) && epMuted != FALSE)
                {
                    if (SUCCEEDED(epVol->SetMute(FALSE, nullptr)))
                    {
                        epMuted = FALSE;
                    }
                }
                if (SUCCEEDED(epVol->GetMasterVolumeLevelScalar(&epVolScalar)) && epVolScalar < 0.05f)
                {
                    if (SUCCEEDED(epVol->SetMasterVolumeLevelScalar(1.0f, nullptr)))
                    {
                        epVolScalar = 1.0f;
                    }
                }
            }
        }

        ComPtr<IAudioClient> audioClient;
        hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(audioClient.Put()));
        if (FAILED(hr) || !audioClient)
        {
            exitGuard.SetHr(FAILED(hr) ? hr : AUDCLNT_E_ENDPOINT_CREATE_FAILED);
            return;
        }

        // 2. 健壮的 WASAPI Initialize 多级回退（hnsBufferDuration=0 使用 VB-Cable 默认周期，失败则回退 GetMixFormat）
        WAVEFORMATEXTENSIBLE wf = BuildFloat32WaveFormat(2u, kDefaultSampleRateHz);
        DWORD const autoConvertFlags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK
            | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
            | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;

        uint32_t outSampleRate = kDefaultSampleRateHz;
        uint16_t outChannels = 2u;
        bool outIsFloat32 = true;
        bool outIsInt16 = false;

        hr = audioClient->Initialize(
            AUDCLNT_SHAREMODE_SHARED,
            autoConvertFlags,
            0, // 让 WASAPI 使用 VB-Cable 自身精确默认设备周期
            0,
            &wf.Format,
            nullptr);
        if (FAILED(hr))
        {
            audioClient.Reset();
            HRESULT const hrReact = device->Activate(
                __uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                reinterpret_cast<void**>(audioClient.Put()));
            if (FAILED(hrReact) || !audioClient)
            {
                exitGuard.SetHr(FAILED(hrReact) ? hrReact : hr);
                return;
            }

            ScopedCoTaskMemWaveFormat mixFmt;
            HRESULT const hrMix = audioClient->GetMixFormat(mixFmt.Put());
            if (FAILED(hrMix) || !mixFmt)
            {
                exitGuard.SetHr(FAILED(hrMix) ? hrMix : hr);
                return;
            }

            bool fmtIsFloat32 = false;
            bool fmtIsInt16 = false;
            if (mixFmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && mixFmt->wBitsPerSample == 32u)
            {
                fmtIsFloat32 = true;
            }
            else if (mixFmt->wFormatTag == WAVE_FORMAT_PCM && mixFmt->wBitsPerSample == 16u)
            {
                fmtIsInt16 = true;
            }
            else if (mixFmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE && mixFmt->cbSize >= 22u)
            {
                auto const* wfex = reinterpret_cast<WAVEFORMATEXTENSIBLE const*>(mixFmt.Get());
                if (std::memcmp(&wfex->SubFormat, &kSubtypeIeeeFloat, sizeof(GUID)) == 0 && mixFmt->wBitsPerSample == 32u)
                {
                    fmtIsFloat32 = true;
                }
                else if (std::memcmp(&wfex->SubFormat, &kSubtypePcm, sizeof(GUID)) == 0 && mixFmt->wBitsPerSample == 16u)
                {
                    fmtIsInt16 = true;
                }
            }

            if ((!fmtIsFloat32 && !fmtIsInt16) || mixFmt->nChannels == 0u || mixFmt->nSamplesPerSec == 0u)
            {
                exitGuard.SetHr(AUDCLNT_E_UNSUPPORTED_FORMAT);
                return;
            }

            hr = audioClient->Initialize(
                AUDCLNT_SHAREMODE_SHARED,
                AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                0,
                0,
                mixFmt.Get(),
                nullptr);
            if (FAILED(hr))
            {
                exitGuard.SetHr(hr);
                return;
            }

            outSampleRate = mixFmt->nSamplesPerSec;
            outChannels = mixFmt->nChannels;
            outIsFloat32 = fmtIsFloat32;
            outIsInt16 = fmtIsInt16;
        }

        // 确保本渲染会话音量未静音且满幅 1.0
        {
            ComPtr<ISimpleAudioVolume> sessionVol;
            if (SUCCEEDED(audioClient->GetService(
                    __uuidof(ISimpleAudioVolume),
                    reinterpret_cast<void**>(sessionVol.Put()))) && sessionVol)
            {
                (void)sessionVol->SetMute(FALSE, nullptr);
                (void)sessionVol->SetMasterVolume(1.0f, nullptr);
            }
        }

        UINT32 bufferFrames = 0;
        hr = audioClient->GetBufferSize(&bufferFrames);
        if (FAILED(hr) || bufferFrames == 0u)
        {
            exitGuard.SetHr(FAILED(hr) ? hr : E_FAIL);
            return;
        }

        ScopedHandle evt(::CreateEventW(nullptr, FALSE, FALSE, nullptr));
        if (!evt)
        {
            exitGuard.SetHr(E_OUTOFMEMORY);
            return;
        }
        hr = audioClient->SetEventHandle(evt.Get());
        if (FAILED(hr))
        {
            exitGuard.SetHr(hr);
            return;
        }

        ComPtr<IAudioRenderClient> renderClient;
        hr = audioClient->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void**>(renderClient.Put()));
        if (FAILED(hr) || !renderClient)
        {
            exitGuard.SetHr(FAILED(hr) ? hr : E_FAIL);
            return;
        }

        // 3. 启动前预填首帧静音再 Start，消除首帧无事件唤醒或爆音风险
        {
            BYTE* pInit = nullptr;
            if (SUCCEEDED(renderClient->GetBuffer(bufferFrames, &pInit)) && pInit != nullptr)
            {
                size_t const sampleBytes = outIsFloat32 ? sizeof(float) : sizeof(int16_t);
                std::memset(pInit, 0, static_cast<size_t>(bufferFrames) * static_cast<size_t>(outChannels) * sampleBytes);
                (void)renderClient->ReleaseBuffer(bufferFrames, AUDCLNT_BUFFERFLAGS_SILENT);
            }
        }

        hr = audioClient->Start();
        if (FAILED(hr))
        {
            exitGuard.SetHr(hr);
            return;
        }
        {
            uint64_t const startedNowMs = SteadyNowMs();
            uint64_t const elapsedMs = (startedNowMs >= startBeginMs) ? (startedNowMs - startBeginMs) : 0u;
            char volBuf[32]{};
            std::snprintf(volBuf, sizeof(volBuf), "%.2f", static_cast<double>(epVolScalar));
            LogAudioInfo("[Audio] virtualMic start ok uid=" + virtualRenderPlatformUid
                + " sr=" + std::to_string(outSampleRate)
                + " ch=" + std::to_string(outChannels)
                + " bufFrames=" + std::to_string(bufferFrames)
                + " epMute=" + std::to_string(epMuted ? 1 : 0)
                + " epVol=" + volBuf
                + " elapsed=" + std::to_string(elapsedMs) + "ms");
        }

        std::vector<float> monoBuf(4096u, 0.0f);
        std::vector<float> src48kBuf(8192u, 0.0f);
        size_t srcAvail = 0u;
        double srcPos = 0.0;
        double const resampleStep = static_cast<double>(kDefaultSampleRateHz) / static_cast<double>(outSampleRate);
        PiAsrcResampler micAsrc(1u, static_cast<double>(kDefaultSampleRateHz), 15.0);
        uint32_t appliedResetEpoch = virtualMicResetEpoch.load(std::memory_order_acquire);
        HANDLE const loopWaits[2] = { virtualMicStopEvent.Get(), evt.Get() };

        auto pull48kMonoFrames = [&](float* dst, size_t frames, bool isLocalMicNow, bool dtxSleepNow) noexcept {
            if (frames == 0u) return;
            if (isLocalMicNow)
            {
                size_t const got = localVirtualMicRing->ReadFrames(dst, frames);
                if (got < frames)
                {
                    std::fill_n(dst + got, frames - got, 0.0f);
                }
            }
            else
            {
                micAsrc.SetTargetLevelMs(isWiredLink.load(std::memory_order_relaxed) ? 15.0 : 25.0);
                micAsrc.ProcessFromRing(*localVirtualMicRing, dst, frames, !dtxSleepNow);
            }
        };

        while (!virtualMicStop.load(std::memory_order_acquire) && running.load(std::memory_order_acquire))
        {
            DWORD const wr = ::WaitForMultipleObjects(2u, loopWaits, FALSE, 30u);
            if (wr == WAIT_OBJECT_0)
            {
                break;
            }
            if (wr != (WAIT_OBJECT_0 + 1u) && wr != WAIT_TIMEOUT)
            {
                exitGuard.SetHr(E_FAIL);
                break;
            }

            // 切换主麦时重置 micAsrc、线性重采样状态并无锁排空残留旧帧
            uint32_t const targetEpoch = virtualMicResetEpoch.load(std::memory_order_acquire);
            if (targetEpoch != appliedResetEpoch)
            {
                appliedResetEpoch = targetEpoch;
                micAsrc.Reset(isWiredLink.load(std::memory_order_relaxed) ? 15.0 : 25.0);
                srcAvail = 0u;
                srcPos = 0.0;
                if (localVirtualMicRing)
                {
                    size_t drained = 0u;
                    while (drained < kRingCapacityFrames)
                    {
                        size_t const got = localVirtualMicRing->ReadFrames(monoBuf.data(), monoBuf.size());
                        if (got == 0u) break;
                        drained += got;
                    }
                }
            }

            UINT32 padding = 0;
            hr = audioClient->GetCurrentPadding(&padding);
            if (hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == AUDCLNT_E_RESOURCES_INVALIDATED)
            {
                exitGuard.SetHr(hr);
                break;
            }
            if (FAILED(hr))
            {
                exitGuard.SetHr(hr);
                break;
            }
            UINT32 const avail = (bufferFrames > padding) ? (bufferFrames - padding) : 0u;
            if (avail == 0u) continue;

            UINT32 const maxByMono = static_cast<UINT32>(monoBuf.size());
            UINT32 const maxBySrc = (outSampleRate == kDefaultSampleRateHz)
                ? maxByMono
                : static_cast<UINT32>((std::max)(1.0, std::floor(static_cast<double>(src48kBuf.size() - 4u) / resampleStep)));
            UINT32 const toWrite = (std::min)(avail, (std::min)(maxByMono, maxBySrc));
            if (toWrite == 0u) continue;

            BYTE* pOut = nullptr;
            hr = renderClient->GetBuffer(toWrite, &pOut);
            if (hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == AUDCLNT_E_RESOURCES_INVALIDATED)
            {
                exitGuard.SetHr(hr);
                break;
            }
            if (FAILED(hr) || !pOut)
            {
                exitGuard.SetHr(FAILED(hr) ? hr : E_FAIL);
                break;
            }

            bool const receiveEnabled = localReceivesActiveMic.load(std::memory_order_acquire);
            bool const micMutedNow = activeMicMuted.load(std::memory_order_acquire);
            bool const isLocalMicNow = activeMicIsLocal.load(std::memory_order_acquire);
            if (!receiveEnabled || micMutedNow || !localVirtualMicRing)
            {
                srcAvail = 0u;
                srcPos = 0.0;
                HRESULT const relHr = renderClient->ReleaseBuffer(toWrite, AUDCLNT_BUFFERFLAGS_SILENT);
                if (relHr == AUDCLNT_E_DEVICE_INVALIDATED || relHr == AUDCLNT_E_RESOURCES_INVALIDATED)
                {
                    exitGuard.SetHr(relHr);
                    break;
                }
                continue;
            }

            bool const dtxSleepNow = !isLocalMicNow && remoteMicDtxSleeping.load(std::memory_order_acquire);
            if (!isLocalMicNow
                && (!remoteMicHasReceivedAudio.load(std::memory_order_acquire)
                    || (dtxSleepNow && localVirtualMicRing->AvailableFrames() == 0u)))
            {
                // 远端主麦尚未收到首帧或处于 DTX 静默休眠且缓冲已排空：直接输出静音并冻结 PI 积分器
                srcAvail = 0u;
                srcPos = 0.0;
                HRESULT const relHr = renderClient->ReleaseBuffer(toWrite, AUDCLNT_BUFFERFLAGS_SILENT);
                if (relHr == AUDCLNT_E_DEVICE_INVALIDATED || relHr == AUDCLNT_E_RESOURCES_INVALIDATED)
                {
                    exitGuard.SetHr(relHr);
                    break;
                }
                continue;
            }

            if (outSampleRate == kDefaultSampleRateHz)
            {
                pull48kMonoFrames(monoBuf.data(), static_cast<size_t>(toWrite), isLocalMicNow, dtxSleepNow);
            }
            else
            {
                size_t const needSrc = static_cast<size_t>(
                    std::ceil(srcPos + static_cast<double>(toWrite) * resampleStep)) + 2u;
                size_t const cappedNeed = (std::min)(needSrc, src48kBuf.size());
                if (cappedNeed > srcAvail)
                {
                    size_t const pullCount = cappedNeed - srcAvail;
                    pull48kMonoFrames(src48kBuf.data() + srcAvail, pullCount, isLocalMicNow, dtxSleepNow);
                    srcAvail += pullCount;
                }
                for (UINT32 i = 0u; i < toWrite; ++i)
                {
                    size_t const idx0 = (srcAvail > 0u)
                        ? (std::min)(static_cast<size_t>(srcPos), srcAvail - 1u)
                        : 0u;
                    size_t const idx1 = (idx0 + 1u < srcAvail) ? (idx0 + 1u) : idx0;
                    float const frac = static_cast<float>(srcPos - static_cast<double>(static_cast<size_t>(srcPos)));
                    monoBuf[i] = (srcAvail > 0u)
                        ? (src48kBuf[idx0] * (1.0f - frac) + src48kBuf[idx1] * frac)
                        : 0.0f;
                    srcPos += resampleStep;
                }
                size_t const consumed = (std::min)(static_cast<size_t>(srcPos), srcAvail);
                if (consumed > 0u)
                {
                    size_t const remaining = srcAvail - consumed;
                    if (remaining > 0u)
                    {
                        std::memmove(src48kBuf.data(), src48kBuf.data() + consumed, remaining * sizeof(float));
                    }
                    srcAvail = remaining;
                    srcPos -= static_cast<double>(consumed);
                }
            }

            uint64_t nonZeroInBlock = 0u;
            if (outIsFloat32)
            {
                auto* dst = reinterpret_cast<float*>(pOut);
                for (UINT32 i = 0u; i < toWrite; ++i)
                {
                    float const s = monoBuf[i];
                    if (std::fabs(s) > 1e-6f)
                    {
                        ++nonZeroInBlock;
                    }
                    size_t const base = static_cast<size_t>(i) * static_cast<size_t>(outChannels);
                    dst[base] = s;
                    if (outChannels >= 2u)
                    {
                        dst[base + 1u] = s;
                    }
                    for (uint16_t ch = 2u; ch < outChannels; ++ch)
                    {
                        dst[base + static_cast<size_t>(ch)] = 0.0f;
                    }
                }
            }
            else if (outIsInt16)
            {
                auto* dst = reinterpret_cast<int16_t*>(pOut);
                for (UINT32 i = 0u; i < toWrite; ++i)
                {
                    float const s = monoBuf[i];
                    if (std::fabs(s) > 1e-6f)
                    {
                        ++nonZeroInBlock;
                    }
                    float const clamped = std::clamp(s, -1.0f, 1.0f);
                    float const scaled = (clamped >= 0.0f) ? (clamped * 32767.0f) : (clamped * 32768.0f);
                    int16_t const pcm = static_cast<int16_t>(std::clamp(static_cast<int>(std::lround(scaled)), -32768, 32767));
                    size_t const base = static_cast<size_t>(i) * static_cast<size_t>(outChannels);
                    dst[base] = pcm;
                    if (outChannels >= 2u)
                    {
                        dst[base + 1u] = pcm;
                    }
                    for (uint16_t ch = 2u; ch < outChannels; ++ch)
                    {
                        dst[base + static_cast<size_t>(ch)] = 0;
                    }
                }
            }
            if (nonZeroInBlock > 0u)
            {
                diagVirtualMicNonZeroFrames.fetch_add(nonZeroInBlock, std::memory_order_relaxed);
            }
            HRESULT const relHr = renderClient->ReleaseBuffer(toWrite, 0u);
            if (relHr == AUDCLNT_E_DEVICE_INVALIDATED || relHr == AUDCLNT_E_RESOURCES_INVALIDATED)
            {
                exitGuard.SetHr(relHr);
                break;
            }
        }

        (void)audioClient->Stop();
    }

    // =========================================================================
    // Win32 双栈 UDP 49530 媒体收发引擎（Winsock2, DSCP EF 46, 0xB8）
    // =========================================================================

    bool AudioMixerEngine::Impl::OpenUdpSocketWin32()
    {
        WSADATA wsa{};
        if (::WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
        {
            return false;
        }
        wsaStarted = true;

        // 优先创建双栈 IPv6 Socket（IPV6_V6ONLY = 0 同时收发 IPv4 与 IPv6）
        SOCKET s = ::socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
        bool isV6 = true;
        if (s == INVALID_SOCKET)
        {
            s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            isV6 = false;
        }
        if (s == INVALID_SOCKET)
        {
            return false;
        }

        bool dualStack = false;
        if (isV6)
        {
            DWORD v6Only = 0u;
            int const v6Res = ::setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<char const*>(&v6Only), sizeof(v6Only));
            dualStack = (v6Res == 0);
#ifdef IPV6_TCLASS
            int tclass = 0xB8; // DSCP EF 46
            ::setsockopt(s, IPPROTO_IPV6, IPV6_TCLASS, reinterpret_cast<char const*>(&tclass), sizeof(tclass));
#endif
        }
        int tos = 0xB8; // DSCP EF 46 低延迟语音优先级
        ::setsockopt(s, IPPROTO_IP, IP_TOS, reinterpret_cast<char const*>(&tos), sizeof(tos));

        int bufBytes = 256 * 1024;
        ::setsockopt(s, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<char const*>(&bufBytes), sizeof(bufBytes));
        ::setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<char const*>(&bufBytes), sizeof(bufBytes));

        DWORD recvTimeoutMs = 50u;
        ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<char const*>(&recvTimeoutMs), sizeof(recvTimeoutMs));

        // 禁止 Windows UDP ICMP Port Unreachable 触发 WSAECONNRESET 毒化 recvfrom
        BOOL connReset = FALSE;
        DWORD bytesReturned = 0u;
        ::WSAIoctl(s, SIO_UDP_CONNRESET, &connReset, sizeof(connReset), nullptr, 0, &bytesReturned, nullptr, nullptr);

        // 绑定 49530，端口冲突自动顺延最多 16 端口
        uint16_t boundPort = 0u;
        for (uint16_t offset = 0u; offset < kUdpPortScanSpan; ++offset)
        {
            uint16_t const candidate = static_cast<uint16_t>(PeerProtocol::kUdpAudioMediaPort + offset);
            int bindRes = SOCKET_ERROR;
            if (isV6)
            {
                sockaddr_in6 addr6{};
                addr6.sin6_family = AF_INET6;
                // 全零即 :: (in6addr_any)，无需依赖外部 in6addr_any 链接符号
                addr6.sin6_port = htons(candidate);
                bindRes = ::bind(s, reinterpret_cast<sockaddr const*>(&addr6), static_cast<int>(sizeof(addr6)));
            }
            else
            {
                sockaddr_in addr4{};
                addr4.sin_family = AF_INET;
                addr4.sin_addr.s_addr = htonl(INADDR_ANY);
                addr4.sin_port = htons(candidate);
                bindRes = ::bind(s, reinterpret_cast<sockaddr const*>(&addr4), static_cast<int>(sizeof(addr4)));
            }
            if (bindRes == 0)
            {
                boundPort = candidate;
                break;
            }
        }

        if (boundPort == 0u)
        {
            ::closesocket(s);
            return false;
        }

        udpSocket.store(s, std::memory_order_release);
        udpSocketIsIpv6 = isV6;
        boundUdpPort.store(boundPort, std::memory_order_release);
        LogAudioInfo("[Audio] udpEngine start ok port=" + std::to_string(boundPort)
            + " dualStack=" + (dualStack ? "1" : "0"));
        return true;
    }

    void AudioMixerEngine::Impl::CloseUdpSocketWin32()
    {
        SOCKET const s = udpSocket.exchange(INVALID_SOCKET, std::memory_order_acq_rel);
        if (s != INVALID_SOCKET)
        {
            ::closesocket(s);
        }
        boundUdpPort.store(0u, std::memory_order_release);
    }

    void AudioMixerEngine::Impl::CleanupWsaWin32()
    {
        if (wsaStarted)
        {
            ::WSACleanup();
            wsaStarted = false;
        }
    }

    bool AudioMixerEngine::Impl::SendMediaProbeToPeerWin32(std::string const& peerHostId, char const* reason)
    {
        if (peerHostId.empty())
        {
            return false;
        }
        SOCKET const sock = udpSocket.load(std::memory_order_acquire);
        if (sock == INVALID_SOCKET)
        {
            return false;
        }

        std::shared_ptr<MdMediaSession> media;
        sockaddr_storage addr{};
        int addrLen = 0;
        std::string hostIdCopy;
        uint32_t shortIdCopy = 0u;
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            auto it = peerSessions.find(peerHostId);
            if (it == peerSessions.end() || !it->second.media || it->second.resolvedAddrLen <= 0)
            {
                return false;
            }
            media = it->second.media;
            addr = it->second.resolvedAddr;
            addrLen = it->second.resolvedAddrLen;
            hostIdCopy = localHostId;
            shortIdCopy = (localHostShortId != 0u) ? localHostShortId : DeriveHostShortId(localHostId);
        }

        if (!media || addrLen <= 0 || IsUnroutableIpv6LinkLocal(addr, addrLen))
        {
            return false;
        }

        std::array<uint8_t, 100> probeBuf{};
        if (!AudioMixerEngine::BuildSignedMediaProbeFrame(
                media.get(), hostIdCopy, shortIdCopy, /*osTier=*/1u, probeBuf))
        {
            return false;
        }

        int const sent = ::sendto(
            sock,
            reinterpret_cast<char const*>(probeBuf.data()),
            static_cast<int>(probeBuf.size()),
            0,
            reinterpret_cast<sockaddr const*>(&addr),
            addrLen);
        if (sent != static_cast<int>(probeBuf.size()))
        {
            lastTxSendWsaError.store(::WSAGetLastError(), std::memory_order_relaxed);
            diagTxSendErrors.fetch_add(1u, std::memory_order_release);
            return false;
        }

        uint64_t const nowMs = SteadyNowMs();
        bool const firstSent = !firstProbeTxLogged.exchange(true, std::memory_order_acq_rel);
        bool const isZeroRxHeal = (reason != nullptr && std::strcmp(reason, "zero_rx_500ms_self_heal") == 0);
        uint64_t const prevLogMs = lastProbeTxLogMs.load(std::memory_order_relaxed);
        bool const throttledLog = (reason != nullptr && std::strcmp(reason, "keepalive_15s") != 0)
            && (prevLogMs == 0u || (nowMs >= prevLogMs && (nowMs - prevLogMs) >= 15000u));
        if (firstSent || isZeroRxHeal || throttledLog)
        {
            lastProbeTxLogMs.store(nowMs, std::memory_order_relaxed);
            LogAudioInfo(std::string("[Audio] udp probe 0xfe tx reason=")
                + (reason ? reason : "manual")
                + " hostId=" + peerHostId
                + " target=(" + FormatResolvedSockAddrDetails(addr, addrLen) + ")");
        }
        return true;
    }

    size_t AudioMixerEngine::Impl::SendMediaProbesToAllSecurePeersWin32(char const* reason)
    {
        SOCKET const sock = udpSocket.load(std::memory_order_acquire);
        if (sock == INVALID_SOCKET)
        {
            return 0u;
        }

        struct ProbeTargetSnap
        {
            std::string peerHostId;
            std::shared_ptr<MdMediaSession> media;
            sockaddr_storage addr{};
            int addrLen{ 0 };
        };

        std::vector<ProbeTargetSnap> targets;
        std::string hostIdCopy;
        uint32_t shortIdCopy = 0u;
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            targets.reserve(peerSessions.size());
            hostIdCopy = localHostId;
            shortIdCopy = (localHostShortId != 0u) ? localHostShortId : DeriveHostShortId(localHostId);
            for (auto const& [pid, entry] : peerSessions)
            {
                if (entry.media && entry.resolvedAddrLen > 0)
                {
                    targets.push_back(ProbeTargetSnap{
                        pid,
                        entry.media,
                        entry.resolvedAddr,
                        entry.resolvedAddrLen
                    });
                }
            }
        }

        size_t sentCount = 0u;
        std::array<uint8_t, 100> probeBuf{};
        for (auto const& target : targets)
        {
            if (!target.media || target.addrLen <= 0 || IsUnroutableIpv6LinkLocal(target.addr, target.addrLen))
            {
                continue;
            }
            if (!AudioMixerEngine::BuildSignedMediaProbeFrame(
                    target.media.get(), hostIdCopy, shortIdCopy, /*osTier=*/1u, probeBuf))
            {
                continue;
            }
            int const sent = ::sendto(
                sock,
                reinterpret_cast<char const*>(probeBuf.data()),
                static_cast<int>(probeBuf.size()),
                0,
                reinterpret_cast<sockaddr const*>(&target.addr),
                target.addrLen);
            if (sent == static_cast<int>(probeBuf.size()))
            {
                ++sentCount;
                if (!firstProbeTxLogged.exchange(true, std::memory_order_acq_rel))
                {
                    lastProbeTxLogMs.store(SteadyNowMs(), std::memory_order_relaxed);
                    LogAudioInfo(std::string("[Audio] udp probe 0xfe tx reason=")
                        + (reason ? reason : "keepalive_15s")
                        + " hostId=" + target.peerHostId
                        + " target=(" + FormatResolvedSockAddrDetails(target.addr, target.addrLen) + ")");
                }
            }
            else
            {
                lastTxSendWsaError.store(::WSAGetLastError(), std::memory_order_relaxed);
                diagTxSendErrors.fetch_add(1u, std::memory_order_release);
            }
        }
        return sentCount;
    }

    void AudioMixerEngine::Impl::ServiceDueMediaProbesWin32(uint64_t nowMs)
    {
        std::vector<std::string> followupTargets;
        std::vector<std::string> zeroRxHealTargets;
        uint64_t const curRxPackets = diagRxPackets.load(std::memory_order_acquire);
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            for (auto& [pid, sched] : peerProbeSchedules)
            {
                auto pIt = peerSessions.find(pid);
                bool const hasSecureTarget = (pIt != peerSessions.end()
                    && pIt->second.media != nullptr
                    && pIt->second.resolvedAddrLen > 0);
                if (sched.followupProbeDueMs != 0u && nowMs >= sched.followupProbeDueMs)
                {
                    sched.followupProbeDueMs = 0u;
                    if (hasSecureTarget)
                    {
                        followupTargets.push_back(pid);
                    }
                }
                if (sched.rxCheckDueMs != 0u && nowMs >= sched.rxCheckDueMs)
                {
                    sched.rxCheckDueMs = 0u;
                    if (sched.subscriptionActive
                        && hasSecureTarget
                        && curRxPackets == sched.rxBaselinePackets
                        && (sched.lastZeroRxHealMs == 0u || nowMs >= sched.lastZeroRxHealMs + 1500u))
                    {
                        sched.lastZeroRxHealMs = nowMs;
                        zeroRxHealTargets.push_back(pid);
                    }
                }
            }
            UpdateNextProbeServiceMsLocked();
        }

        for (auto const& pid : followupTargets)
        {
            (void)SendMediaProbeToPeerWin32(pid, "followup_60ms");
        }
        for (auto const& pid : zeroRxHealTargets)
        {
            (void)SendMediaProbeToPeerWin32(pid, "zero_rx_500ms_self_heal");
        }
    }

    void AudioMixerEngine::Impl::UdpSendLoopWin32()
    {
        ScopedMmcssProAudio mmcss;
        ScopedTimerResolution1ms timerRes1ms;

        std::array<float, kDefaultFrameSamples5ms * 2u> sysFloat{};
        std::array<uint8_t, kDefaultFrameSamples5ms * 2u * 2u> sysPcm16{};
        std::array<float, kDefaultFrameSamples10ms> micFloat{};
        std::array<uint8_t, kDefaultFrameSamples10ms * 2u> micPcm16{};
        std::array<uint8_t, 16384> mediaBuf{};
        std::array<uint16_t, 64> packetLens{};
        std::array<uint8_t, kMaxUnfragmentedUdpBytes> wireBuf{};
        std::array<float, kDefaultFrameSamples10ms> calMonoBuf{};
        uint64_t lastRustLatencySyncMs = SteadyNowMs();
        uint64_t lastKeepaliveProbeMs = lastRustLatencySyncMs;

        DtxDetector sysDtx;
        DtxDetector micDtx;
        uint32_t sysSeq = 1u;
        uint32_t micSeq = 1u;

        uint64_t cachedVersion = UINT64_MAX;
        std::vector<PeerSessionEntry> localPeers;
        std::array<uint8_t, kSessionKeyBytes> localKeySnap{};
        bool hasLocalKeySnap = false;
        uint32_t myShortId = 1u;
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            myShortId = localHostShortId;
            localKeySnap = localSessionKey;
            hasLocalKeySnap = hasLocalSessionKey;
        }

        while (!udpStop.load(std::memory_order_acquire) && running.load(std::memory_order_acquire))
        {
            // 仅在会话版本号变更时同步对端列表与本端签名密钥快照，稳态零锁
            uint64_t const ver = peerSessionsVersion.load(std::memory_order_acquire);
            if (ver != cachedVersion)
            {
                std::lock_guard<std::mutex> lock(stateMutex);
                localPeers.clear();
                localPeers.reserve(peerSessions.size());
                for (auto const& [id, entry] : peerSessions)
                {
                    (void)id;
                    localPeers.push_back(entry);
                }
                localKeySnap = localSessionKey;
                hasLocalKeySnap = hasLocalSessionKey;
                cachedVersion = ver;
            }

            bool didWork = false;

            // 主动 UDP 0xfe 探针调度（+60ms 补发、+500ms 零收包自愈与 15s 保活心跳，稳态热路径零锁）
            {
                uint64_t const probeNowMs = SteadyNowMs();
                uint64_t const nextDueMs = nextProbeServiceMs.load(std::memory_order_acquire);
                if (nextDueMs != 0u && probeNowMs >= nextDueMs)
                {
                    ServiceDueMediaProbesWin32(probeNowMs);
                }
                if (probeNowMs >= lastKeepaliveProbeMs && (probeNowMs - lastKeepaliveProbeMs) >= 15000u)
                {
                    lastKeepaliveProbeMs = probeNowMs;
                    bool hasAnySecurePeer = false;
                    for (auto const& peer : localPeers)
                    {
                        if (peer.media != nullptr && peer.resolvedAddrLen > 0)
                        {
                            hasAnySecurePeer = true;
                            break;
                        }
                    }
                    if (hasAnySecurePeer)
                    {
                        (void)SendMediaProbesToAllSecurePeersWin32("keepalive_15s");
                    }
                }
            }

            // 0. Phase 1 Rust Sync v3 非 RT 泵线程路径：排空本机采集环并直接扇出至全部已路由本机源的 LocalSyncDelayLine（零自回声拒收）+ Chirp 标定采集
            if (IsRustBackendActive())
            {
                if (rustSysCaptureReady.load(std::memory_order_acquire))
                {
                    uint32_t const localSlotMask = rustLocalRenderSlotMask.load(std::memory_order_acquire);
                    size_t mda2Len = 0u, count = 0u;
                    {
                        std::lock_guard<std::mutex> bridgeLock(rustBridgeMutex);
                        if (rustBridge.IsValid() && rustBridge.PumpLocalCapturePacketsFanout(
                            kRustSysCaptureSlot, localSlotMask, mediaBuf.data(), mediaBuf.size(),
                            packetLens.data(), packetLens.size(), &count, &mda2Len) != MD_OK)
                            count = 0u;
                    }
                    SOCKET const sock = udpSocket.load(std::memory_order_acquire);
                    size_t offset = 0;
                    for (size_t i = 0; i < count && i < packetLens.size(); ++i)
                    {
                        size_t const len = packetLens[i];
                        if (len < 40 || len > wireBuf.size() || offset + len > mda2Len || mda2Len > mediaBuf.size()) break;
                        didWork = true;
                        auto const* plain = mediaBuf.data() + offset;
                        offset += len;
                        if (!hasLocalKeySnap || sock == INVALID_SOCKET) continue;
                        uint32_t const seq = md_media_next_sequence();
                        if (!seq) break;
                        for (auto const& peer : localPeers)
                        {
                            if (!peer.wantSystemAudio || !peer.media) continue;
                            if (peer.resolvedAddrLen <= 0)
                            {
                                diagTxUnresolvedDrops.fetch_add(1u, std::memory_order_relaxed);
                                continue;
                            }
                            std::memcpy(wireBuf.data(), plain, len);
                            PeerProtocol::WriteBe32(wireBuf.data() + 8, myShortId);
                            if (!peer.syncClock) MapMediaTimestamp(wireBuf.data(), peer.mediaOffsetUs, true);
                            if (md_media_packet(peer.media.get(), wireBuf.data(), len, seq) != 0)
                            {
                                diagTxSendErrors.fetch_add(1u, std::memory_order_release);
                                continue;
                            }
                            int const sent = ::sendto(sock, reinterpret_cast<char const*>(wireBuf.data()),
                                static_cast<int>(len), 0, reinterpret_cast<sockaddr const*>(&peer.resolvedAddr),
                                peer.resolvedAddrLen);
                            if (sent == static_cast<int>(len))
                            {
                                if (!firstSysTxCaptured.load(std::memory_order_relaxed))
                                {
                                    std::string const txTarget = FormatResolvedSockAddrDetails(peer.resolvedAddr, peer.resolvedAddrLen);
                                    {
                                        std::lock_guard<std::mutex> lock(stateMutex);
                                        firstSysTxTarget = txTarget;
                                    }
                                    firstSysTxBytes.store(static_cast<uint16_t>(len), std::memory_order_relaxed);
                                    firstSysTxCaptured.store(true, std::memory_order_release);
                                }
                                diagTxPackets.fetch_add(1u, std::memory_order_release);
                            }
                            else
                            {
                                lastTxSendWsaError.store(::WSAGetLastError(), std::memory_order_relaxed);
                                diagTxSendErrors.fetch_add(1u, std::memory_order_release);
                            }
                        }
                    }
                }

                if (chirpCalibrationActive.load(std::memory_order_acquire)
                    && chirpCalCaptureRing
                    && chirpCalCaptureRing->AvailableFrames() >= kDefaultFrameSamples10ms)
                {
                    size_t const gotCal = chirpCalCaptureRing->ReadFrames(calMonoBuf.data(), kDefaultFrameSamples10ms);
                    if (gotCal == kDefaultFrameSamples10ms)
                    {
                        didWork = true;
                        int64_t capMonoUs = 0;
                        bool const hasTs = chirpCalTsRing.Pop(capMonoUs);
                        std::lock_guard<std::mutex> bridgeLock(rustBridgeMutex);
                        if (rustBridge.IsValid())
                        {
                            (void)rustBridge.FeedCalibrationCapture(
                                calMonoBuf.data(),
                                static_cast<uint32_t>(gotCal),
                                (hasTs && capMonoUs > 0) ? capMonoUs : NowHostMonoUs());
                        }
                    }
                }

                uint64_t const nowMs = SteadyNowMs();
                if (nowMs >= lastRustLatencySyncMs && (nowMs - lastRustLatencySyncMs) >= 100u)
                {
                    lastRustLatencySyncMs = nowMs;
                    SyncRustDynamicLatenciesNonRt();
                }
            }

            // 1. 系统音源：立体声 5ms = 240 样本 = 960B PCM + 32B 头 = 992B（免 IP 分片）
            if (anyPeerWantsSystemAudio.load(std::memory_order_acquire)
                && outboundSysAudioRing
                && outboundSysAudioRing->AvailableFrames() >= kDefaultFrameSamples5ms)
            {
                size_t const got = outboundSysAudioRing->ReadFrames(sysFloat.data(), kDefaultFrameSamples5ms);
                if (got == kDefaultFrameSamples5ms)
                {
                    didWork = true;
                    DtxAction const action = sysDtx.ProcessFrame(sysFloat.data(), kDefaultFrameSamples5ms * 2u);
                    if (action != DtxAction::Suppress)
                    {
                        AudioUdpFrameHeader hdr{};
                        hdr.version = kAudioMediaVersion;
                        hdr.isDtxHeartbeat = (action == DtxAction::SendHeartbeat);
                        hdr.isEncrypted = false;
                        hdr.channels = 2u;
                        hdr.codec = AudioCodecKind::Pcm16Le48k;
                        hdr.streamKind = AudioStreamKind::HostSystemAudio;
                        hdr.frameSamples = kDefaultFrameSamples5ms;
                        hdr.sourceHostShortId = myShortId;
                        hdr.seq = sysSeq++;
                        hdr.captureMonotonicUs = SteadyNowUs();

                        size_t const payloadBytes = hdr.isDtxHeartbeat ? 0u : sysPcm16.size();
                        if (!hdr.isDtxHeartbeat)
                        {
                            FloatToPcm16LeInPlace(sysFloat.data(), sysFloat.size(), sysPcm16.data());
                        }

                        SOCKET const sendSock = udpSocket.load(std::memory_order_acquire);
                        if (hasLocalKeySnap && sendSock != INVALID_SOCKET)
                        {
                            // 统一线级契约：发送方始终使用本端在 0x40 中通告的 localSessionKey 签名出站 MDA1 帧
                            size_t wireLen = 0u;
                            for (auto const& peer : localPeers)
                            {
                                if (!peer.wantSystemAudio || peer.secureMedia) continue;
                                if (peer.resolvedAddrLen <= 0)
                                {
                                    diagTxUnresolvedDrops.fetch_add(1u, std::memory_order_relaxed);
                                    continue;
                                }
                                if (wireLen == 0u)
                                {
                                    wireLen = EncodeUdpFrameStack(
                                        hdr,
                                        hdr.isDtxHeartbeat ? nullptr : sysPcm16.data(),
                                        payloadBytes,
                                        localKeySnap,
                                        wireBuf.data(),
                                        wireBuf.size());
                                    if (wireLen == 0u) break;
                                }
                                int const sent = ::sendto(
                                    sendSock,
                                    reinterpret_cast<char const*>(wireBuf.data()),
                                    static_cast<int>(wireLen),
                                    0,
                                    reinterpret_cast<sockaddr const*>(&peer.resolvedAddr),
                                    peer.resolvedAddrLen);
                                if (sent > 0)
                                {
                                    if (!firstSysTxCaptured.load(std::memory_order_relaxed))
                                    {
                                        std::string const txTarget = FormatResolvedSockAddrDetails(peer.resolvedAddr, peer.resolvedAddrLen);
                                        {
                                            std::lock_guard<std::mutex> lock(stateMutex);
                                            firstSysTxTarget = txTarget;
                                        }
                                        firstSysTxBytes.store(static_cast<uint16_t>((std::min<size_t>)(wireLen, 65535u)), std::memory_order_relaxed);
                                        firstSysTxCaptured.store(true, std::memory_order_release);
                                    }
                                    diagTxPackets.fetch_add(1u, std::memory_order_release);
                                    if (hdr.isDtxHeartbeat)
                                    {
                                        diagTxDtxHeartbeats.fetch_add(1u, std::memory_order_relaxed);
                                    }
                                }
                                else
                                {
                                    lastTxSendWsaError.store(::WSAGetLastError(), std::memory_order_relaxed);
                                    diagTxSendErrors.fetch_add(1u, std::memory_order_release);
                                }
                            }
                        }
                    }
                }
            }

            // 2. 全局唯一主麦：单声道 10ms = 480 样本 = 960B PCM + 32B 头 = 992B（免 IP 分片）
            if (anyPeerWantsActiveMic.load(std::memory_order_acquire)
                && outboundMicAudioRing
                && outboundMicAudioRing->AvailableFrames() >= kDefaultFrameSamples10ms)
            {
                size_t const got = outboundMicAudioRing->ReadFrames(micFloat.data(), kDefaultFrameSamples10ms);
                if (got == kDefaultFrameSamples10ms)
                {
                    didWork = true;
                    DtxAction const action = micDtx.ProcessFrame(micFloat.data(), kDefaultFrameSamples10ms);
                    if (action != DtxAction::Suppress)
                    {
                        AudioUdpFrameHeader hdr{};
                        hdr.version = kAudioMediaVersion;
                        hdr.isDtxHeartbeat = (action == DtxAction::SendHeartbeat);
                        hdr.isEncrypted = false;
                        hdr.channels = 1u;
                        hdr.codec = AudioCodecKind::Pcm16Le48k;
                        hdr.streamKind = AudioStreamKind::GlobalActiveMic;
                        hdr.frameSamples = kDefaultFrameSamples10ms;
                        hdr.sourceHostShortId = myShortId;
                        hdr.seq = micSeq++;
                        hdr.captureMonotonicUs = SteadyNowUs();

                        size_t const payloadBytes = hdr.isDtxHeartbeat ? 0u : micPcm16.size();
                        if (!hdr.isDtxHeartbeat)
                        {
                            FloatToPcm16LeInPlace(micFloat.data(), micFloat.size(), micPcm16.data());
                        }

                        SOCKET const sendSock = udpSocket.load(std::memory_order_acquire);
                        if (hasLocalKeySnap && sendSock != INVALID_SOCKET)
                        {
                            // 统一线级契约：发送方始终使用本端在 0x40 中通告的 localSessionKey 签名出站 MDA1 帧
                            size_t wireLen = 0u;
                            for (auto const& peer : localPeers)
                            {
                                if (!peer.wantActiveMic) continue;
                                if (peer.resolvedAddrLen <= 0)
                                {
                                    diagTxUnresolvedDrops.fetch_add(1u, std::memory_order_relaxed);
                                    continue;
                                }
                                if (wireLen == 0u)
                                {
                                    wireLen = EncodeUdpFrameStack(
                                        hdr,
                                        hdr.isDtxHeartbeat ? nullptr : micPcm16.data(),
                                        payloadBytes,
                                        localKeySnap,
                                        wireBuf.data(),
                                        wireBuf.size());
                                    if (wireLen == 0u) break;
                                }
                                int const sent = ::sendto(
                                    sendSock,
                                    reinterpret_cast<char const*>(wireBuf.data()),
                                    static_cast<int>(wireLen),
                                    0,
                                    reinterpret_cast<sockaddr const*>(&peer.resolvedAddr),
                                    peer.resolvedAddrLen);
                                if (sent > 0)
                                {
                                    if (!firstMicTxCaptured.load(std::memory_order_relaxed))
                                    {
                                        std::string const txTarget = FormatResolvedSockAddrDetails(peer.resolvedAddr, peer.resolvedAddrLen);
                                        {
                                            std::lock_guard<std::mutex> lock(stateMutex);
                                            firstMicTxTarget = txTarget;
                                        }
                                        firstMicTxBytes.store(static_cast<uint16_t>((std::min<size_t>)(wireLen, 65535u)), std::memory_order_relaxed);
                                        firstMicTxCaptured.store(true, std::memory_order_release);
                                    }
                                    diagTxPackets.fetch_add(1u, std::memory_order_release);
                                    diagTxMicPackets.fetch_add(1u, std::memory_order_release);
                                    if (hdr.isDtxHeartbeat)
                                    {
                                        diagTxDtxHeartbeats.fetch_add(1u, std::memory_order_relaxed);
                                    }
                                }
                                else
                                {
                                    lastTxSendWsaError.store(::WSAGetLastError(), std::memory_order_relaxed);
                                    diagTxSendErrors.fetch_add(1u, std::memory_order_release);
                                }
                            }
                        }
                    }
                }
            }

            if (!didWork)
            {
                // 无订阅或无数据时可中断等待，空闲 0 发包、极低 CPU，退出时 0ms 立即唤醒
                bool const rustLocalPumpActive = IsRustBackendActive()
                    && (chirpCalibrationActive.load(std::memory_order_relaxed)
                        || (rustSysCaptureReady.load(std::memory_order_relaxed)
                            && rustLocalRenderSlotMask.load(std::memory_order_relaxed) != 0u));
                DWORD const idleMs = (anyPeerWantsSystemAudio.load(std::memory_order_relaxed)
                    || anyPeerWantsActiveMic.load(std::memory_order_relaxed)
                    || rustLocalPumpActive) ? 2u : 15u;
                if (udpStopEvent)
                {
                    if (::WaitForSingleObject(udpStopEvent.Get(), idleMs) != WAIT_TIMEOUT)
                    {
                        break;
                    }
                }
                else
                {
                    ::Sleep(idleMs);
                }
            }
        }
    }

    void AudioMixerEngine::Impl::UdpRecvLoopWin32()
    {
        ScopedMmcssProAudio mmcss;

        struct RecvPeerState
        {
            std::string hostId;
            uint32_t hostShortId{ 0 };
            PeerHostAddrKey txAddrKey{};
            std::array<uint8_t, kSessionKeyBytes> sessionKey{};
            std::shared_ptr<MdMediaSession> media;
            std::optional<int64_t> mediaOffsetUs;
            bool syncClock{ false };
            bool secureMedia{ false };
            AdaptiveJitterBuffer sysJitter{ 2u, kDefaultFrameSamples5ms };
            AdaptiveJitterBuffer micJitter{ 1u, kDefaultFrameSamples10ms };
            uint64_t lastSysPlc{ 0u };
            uint64_t lastMicPlc{ 0u };
            SpscAudioRingBuffer sysTempRing{ 1024u, 2u, static_cast<double>(kDefaultSampleRateHz) };
        };

        // 入站已通过 AEAD/MAC 鉴权包实收地址自愈（热路径完全无锁比对缓存摘要，仅在地址/scope 真正变化时加 stateMutex 更新 TX 目标）
        auto selfHealPeerTxEndpointIfNeeded = [&](RecvPeerState* peerState, sockaddr_storage const& fromAddr, int fromAddrLen) {
            if (!peerState || peerState->hostId.empty())
            {
                return;
            }
            PeerHostAddrKey const rxKey = ExtractPeerHostAddrKey(fromAddr, fromAddrLen);
            if (!rxKey.IsValid() || rxKey == peerState->txAddrKey)
            {
                return;
            }
            if (IsUnroutableIpv6LinkLocal(fromAddr, fromAddrLen))
            {
                return;
            }

            std::string oldDesc;
            std::string newDesc;
            bool healed = false;
            {
                std::lock_guard<std::mutex> lock(stateMutex);
                auto it = peerSessions.find(peerState->hostId);
                if (it != peerSessions.end())
                {
                    auto& entry = it->second;
                    PeerHostAddrKey const curKey = ExtractPeerHostAddrKey(entry.resolvedAddr, entry.resolvedAddrLen);
                    if (curKey != rxKey)
                    {
                        uint16_t const targetPort = (entry.subscribedUdpPort != 0u)
                            ? entry.subscribedUdpPort
                            : ((entry.peerUdpPort != 0u) ? entry.peerUdpPort : PeerProtocol::kUdpAudioMediaPort);
                        sockaddr_storage nextAddr{};
                        int nextLen = 0;
                        if (BuildUpdatedTxSockAddr(fromAddr, fromAddrLen, targetPort, nextAddr, nextLen))
                        {
                            oldDesc = FormatResolvedSockAddrDetails(entry.resolvedAddr, entry.resolvedAddrLen);
                            entry.resolvedAddr = nextAddr;
                            entry.resolvedAddrLen = nextLen;
                            entry.subscribedUdpPort = targetPort;
                            std::string const nextIp = FormatPeerIpFromSockAddr(nextAddr, nextLen);
                            if (!nextIp.empty())
                            {
                                entry.peerIp = nextIp;
                            }
                            newDesc = FormatResolvedSockAddrDetails(entry.resolvedAddr, entry.resolvedAddrLen);
                            peerSessionsVersion.fetch_add(1u, std::memory_order_release);
                            healed = true;
                        }
                    }
                    peerState->txAddrKey = ExtractPeerHostAddrKey(entry.resolvedAddr, entry.resolvedAddrLen);
                }
            }
            if (healed)
            {
                LogAudioInfo("[Audio] udp rx self-healed peer endpoint hostId=" + peerState->hostId
                    + " old=(" + oldDesc + ") new=(" + newDesc + ")");
            }
        };

        std::unique_ptr<MdMediaClock, decltype(&md_media_clock_destroy)> mediaClock(nullptr, md_media_clock_destroy);
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            auto const id = MiDisplay::Synergy::CanonicalizeHostId(localHostId);
            mediaClock.reset(md_media_clock_create(reinterpret_cast<uint8_t const*>(id.data()), localHostShortId, 1));
        }
        std::vector<std::unique_ptr<RecvPeerState>> rxPeers;
        uint64_t cachedVersion = UINT64_MAX;
        std::array<uint8_t, 1500u> pktBuf{};
        std::array<float, 480u * 2u> fanoutScratch{};
        std::array<float, 480u> remoteAecMono{};
        std::array<float, kDefaultFrameSamples10ms> remoteMicLevelBuf{};
        std::array<float, kDefaultFrameSamples10ms> zeroMicLevelBuf{};
        MicLevelEnvelopeFollower remoteMicLevelEnv;
        uint64_t lastRemoteMicPktMs = 0u;

        while (!udpStop.load(std::memory_order_acquire) && running.load(std::memory_order_acquire))
        {
            uint64_t const ver = peerSessionsVersion.load(std::memory_order_acquire);
            if (ver != cachedVersion)
            {
                std::vector<PeerSessionEntry> snap;
                {
                    std::lock_guard<std::mutex> lock(stateMutex);
                    for (auto const& [id, e] : peerSessions)
                    {
                        (void)id;
                        snap.push_back(e);
                    }
                }

                // 保留已存在对端的抖动缓冲与防重放状态，避免路由刷新时产生爆音
                std::vector<std::unique_ptr<RecvPeerState>> nextPeers;
                nextPeers.reserve(snap.size());
                bool const wired = isWiredLink.load(std::memory_order_relaxed);
                for (auto const& e : snap)
                {
                    bool reused = false;
                    for (auto& old : rxPeers)
                    {
                        if (old && old->hostShortId == e.peerHostShortId)
                        {
                            old->hostId = e.peerHostId;
                            old->txAddrKey = ExtractPeerHostAddrKey(e.resolvedAddr, e.resolvedAddrLen);
                            old->syncClock = e.syncClock;
                            old->mediaOffsetUs = e.mediaOffsetUs;
                            old->media = e.media;
                            old->secureMedia = e.secureMedia;
                            old->sessionKey = e.sessionKey;
                            old->sysJitter.SetWiredLink(wired);
                            old->micJitter.SetWiredLink(wired);
                            nextPeers.push_back(std::move(old));
                            reused = true;
                            break;
                        }
                    }
                    if (!reused)
                    {
                        auto st = std::make_unique<RecvPeerState>();
                        st->hostId = e.peerHostId;
                        st->hostShortId = e.peerHostShortId;
                        st->txAddrKey = ExtractPeerHostAddrKey(e.resolvedAddr, e.resolvedAddrLen);
                        st->syncClock = e.syncClock;
                        st->mediaOffsetUs = e.mediaOffsetUs;
                        st->media = e.media;
                        st->secureMedia = e.secureMedia;
                        st->sessionKey = e.sessionKey;
                        st->sysJitter.Reset(wired);
                        st->micJitter.Reset(wired);
                        st->lastSysPlc = 0u;
                        st->lastMicPlc = 0u;
                        nextPeers.push_back(std::move(st));
                    }
                }
                rxPeers = std::move(nextPeers);
                cachedVersion = ver;
            }

            SOCKET const recvSock = udpSocket.load(std::memory_order_acquire);
            if (recvSock == INVALID_SOCKET)
            {
                if (udpStopEvent)
                {
                    if (::WaitForSingleObject(udpStopEvent.Get(), 20u) != WAIT_TIMEOUT)
                    {
                        break;
                    }
                }
                else
                {
                    ::Sleep(20u);
                }
                continue;
            }

            sockaddr_storage from{};
            int fromLen = static_cast<int>(sizeof(from));
            int const n = ::recvfrom(
                recvSock,
                reinterpret_cast<char*>(pktBuf.data()),
                static_cast<int>(pktBuf.size()),
                0,
                reinterpret_cast<sockaddr*>(&from),
                &fromLen);
            if (n < static_cast<int>(kUdpHeaderBytes))
            {
                if (!activeMicIsLocal.load(std::memory_order_acquire)
                    && lastRemoteMicPktMs > 0u
                    && (SteadyNowMs() - lastRemoteMicPktMs) >= 150u
                    && activeMicLevelPermille.load(std::memory_order_relaxed) > 0u)
                {
                    remoteMicLevelEnv.Reset();
                    activeMicLevelPermille.store(0u, std::memory_order_relaxed);
                }
                continue;
            }

            // 首 4 字节快速魔数过滤：支持 MDA1（v2 兼容）与 MDA2（v3 Rust Sync Playout）
            bool const isMda1 = (std::memcmp(pktBuf.data(), PeerProtocol::kAudioMediaMagic.data(), 4) == 0);
            bool const isMda2 = (!isMda1 && n >= 40
                && pktBuf[0] == 'M' && pktBuf[1] == 'D' && pktBuf[2] == 'A' && pktBuf[3] == '2');
            if (!isMda1 && !isMda2)
            {
                continue;
            }

            uint32_t const srcShortId = PeerProtocol::ReadBe32(pktBuf.data() + 8);
            RecvPeerState* matchedPeer = nullptr;
            for (auto& p : rxPeers)
            {
                if (p && p->hostShortId == srcShortId)
                {
                    matchedPeer = p.get();
                    break;
                }
            }
            if (!matchedPeer)
            {
                lastUnknownPeerDropShortId.store(srcShortId, std::memory_order_relaxed);
                diagRxUnknownPeerDrops.fetch_add(1u, std::memory_order_release);
                continue;
            }

            if (isMda2)
            {
                if (!matchedPeer->media)
                {
                    lastAuthDropPeerShortId.store(srcShortId, std::memory_order_relaxed);
                    diagRxAuthDrops.fetch_add(1u, std::memory_order_release);
                    continue;
                }
                int64_t const ingestMonoUs = NowHostMonoUs();
                std::array<uint8_t, 100> response;
                int status = -7;
                if (matchedPeer->syncClock)
                {
                    status = md_media_receive(mediaClock.get(), matchedPeer->media.get(), pktBuf.data(),
                        static_cast<size_t>(n), ingestMonoUs, response.data());
                }
                else
                {
                    int const rc = md_media_packet(matchedPeer->media.get(), pktBuf.data(), static_cast<size_t>(n), 0u);
                    if (rc == 0 && n >= 6 && pktBuf[5] == 0xfeu)
                    {
                        status = 0;
                    }
                    else
                    {
                        status = (rc == 0) ? 1 : rc;
                    }
                }
                if (status == -7)
                {
                    lastAuthDropPeerShortId.store(srcShortId, std::memory_order_relaxed);
                    diagRxAuthDrops.fetch_add(1u, std::memory_order_release);
                    continue;
                }
                if (status < 0)
                {
                    // 非鉴权丢包（如 -2 畸形帧/非法探测头、-1 非法帧长、-3 封包失败）：严禁误记为 auth_failed
                    lastNonAuthDropPeerShortId.store(srcShortId, std::memory_order_relaxed);
                    lastNonAuthDropStatus.store(status, std::memory_order_relaxed);
                    diagRxNonAuthDrops.fetch_add(1u, std::memory_order_release);
                    continue;
                }
                if ((status & 2) != 0)
                    ::sendto(recvSock, reinterpret_cast<char const*>(response.data()), static_cast<int>(response.size()),
                        0, reinterpret_cast<sockaddr const*>(&from), fromLen);
                // 已通过 AEAD 鉴权（status >= 0，含 status == 0 的合法 M2 时钟探测回包）：自愈对端 TX 端点地址
                selfHealPeerTxEndpointIfNeeded(matchedPeer, from, fromLen);
                if ((status & 1) == 0) continue; // status == 0 静默忽略（合法时钟探测回包已消耗）
                if (IsRustBackendActive())
                {
                    if (!firstSysRxCaptured.load(std::memory_order_relaxed))
                    {
                        firstSysRxPeerShortId.store(srcShortId, std::memory_order_relaxed);
                        firstSysRxBytes.store(static_cast<uint16_t>((std::min<int>)(n, 65535)), std::memory_order_relaxed);
                        firstSysRxCaptured.store(true, std::memory_order_release);
                    }
                    diagRxPackets.fetch_add(1u, std::memory_order_release);
                    if (!matchedPeer->syncClock) MapMediaTimestamp(pktBuf.data(), matchedPeer->mediaOffsetUs, false, ingestMonoUs);
                    bool anySlotIngested = false;
                    for (size_t i = 0; i < kMaxActiveRenderers; ++i)
                    {
                        RenderSlot* slot = renderSlots[i].get();
                        if (!slot || !slot->acceptingAudio.load(std::memory_order_acquire)
                            || !slot->rustRenderReady.load(std::memory_order_acquire))
                        {
                            continue;
                        }
                        bool routesSource = false;
                        for (size_t s = 1u; s < kMaxRenderSources; ++s)
                        {
                            if (slot->sources[s].active.load(std::memory_order_acquire)
                                && slot->sources[s].sourceHostShortId.load(std::memory_order_relaxed) == srcShortId)
                            {
                                routesSource = true;
                                break;
                            }
                        }
                        if (routesSource)
                        {
                            std::lock_guard<std::mutex> bridgeLock(rustBridgeMutex);
                            if (rustBridge.IsValid())
                            {
                                (void)rustBridge.IngestRemotePacket(
                                    kRustRenderSlotBase + static_cast<uint32_t>(i),
                                    pktBuf.data(),
                                    static_cast<size_t>(n),
                                    ingestMonoUs);
                                anySlotIngested = true;
                            }
                        }
                    }
                    if (anySlotIngested)
                    {
                        RefreshRustTelemetryNonRt();
                    }
                }
                continue;
            }

            AudioUdpFrameHeader hdr{};
            uint8_t const* payloadPtr = nullptr;
            size_t payloadLen = 0u;
            if (!DecodeUdpFrameInPlace(
                    pktBuf.data(),
                    static_cast<size_t>(n),
                    matchedPeer->sessionKey,
                    hdr,
                    payloadPtr,
                    payloadLen))
            {
                lastAuthDropPeerShortId.store(srcShortId, std::memory_order_relaxed);
                diagRxAuthDrops.fetch_add(1u, std::memory_order_release);
                continue;
            }

            uint64_t const nowUs = SteadyNowUs();
            if (hdr.streamKind == AudioStreamKind::HostSystemAudio && hdr.channels == 2u)
            {
                if (matchedPeer->secureMedia)
                {
                    lastAuthDropPeerShortId.store(srcShortId, std::memory_order_relaxed);
                    diagRxAuthDrops.fetch_add(1u, std::memory_order_release);
                    continue;
                }
                if (!matchedPeer->sysJitter.PushPacket(hdr, payloadPtr, payloadLen, nowUs))
                {
                    continue;
                }
                selfHealPeerTxEndpointIfNeeded(matchedPeer, from, fromLen);
                if (!firstSysRxCaptured.load(std::memory_order_relaxed))
                {
                    firstSysRxPeerShortId.store(srcShortId, std::memory_order_relaxed);
                    firstSysRxBytes.store(static_cast<uint16_t>((std::min<int>)(n, 65535)), std::memory_order_relaxed);
                    firstSysRxCaptured.store(true, std::memory_order_release);
                }
                diagRxPackets.fetch_add(1u, std::memory_order_release);

                (void)matchedPeer->sysJitter.DrainToRing(matchedPeer->sysTempRing);
                uint64_t const curSysPlc = matchedPeer->sysJitter.PlcFrames();
                if (curSysPlc > matchedPeer->lastSysPlc)
                {
                    diagPlcFrames.fetch_add(curSysPlc - matchedPeer->lastSysPlc, std::memory_order_relaxed);
                }
                matchedPeer->lastSysPlc = curSysPlc;
                float const targetMs = static_cast<float>(matchedPeer->sysJitter.TargetLevelMs());
                bool const sleeping = matchedPeer->sysJitter.IsDtxSleeping();

                // Rust Sync v3 路径：将已鉴权 MDA1 帧直接喂入 Rust Core 远端抖动缓冲 + PI-ASRC v2
                if (IsRustBackendActive())
                {
                    int64_t const ingestMonoUs = NowHostMonoUs();
                    for (size_t i = 0; i < kMaxActiveRenderers; ++i)
                    {
                        RenderSlot* slot = renderSlots[i].get();
                        if (!slot || !slot->acceptingAudio.load(std::memory_order_acquire)
                            || !slot->rustRenderReady.load(std::memory_order_acquire))
                        {
                            continue;
                        }
                        bool routesSource = false;
                        for (size_t s = 1u; s < kMaxRenderSources; ++s)
                        {
                            if (slot->sources[s].active.load(std::memory_order_acquire)
                                && slot->sources[s].sourceHostShortId.load(std::memory_order_relaxed) == srcShortId)
                            {
                                routesSource = true;
                                break;
                            }
                        }
                        if (routesSource)
                        {
                            std::lock_guard<std::mutex> bridgeLock(rustBridgeMutex);
                            if (rustBridge.IsValid())
                            {
                                (void)rustBridge.IngestRemotePacket(
                                    kRustRenderSlotBase + static_cast<uint32_t>(i),
                                    pktBuf.data(),
                                    static_cast<size_t>(n),
                                    ingestMonoUs);
                            }
                        }
                    }
                }

                // 修复 H11：先将解码/唤醒帧扇出写入各渲染槽环形缓冲并置 hasReceivedAudio，再更新 dtxSleeping（release 语义），
                // 杜绝渲染线程先看到 dtxSleeping=false 却撞上空环的唤醒首帧假欠载。
                while (matchedPeer->sysTempRing.AvailableFrames() > 0u)
                {
                    size_t const got = matchedPeer->sysTempRing.ReadFrames(fanoutScratch.data(), 480u);
                    if (got == 0u) break;
                    if (!IsRustBackendActive())
                    {
                        FanOutAudioToRenderSlots(srcShortId, fanoutScratch.data(), got);
                    }

                    // 跨机同桌外放参考流重构（§5.2）：当本机无本地外放但对端开启外放时按远端外放增益喂入 AEC3
                    if (aecRefOwnerSlot.load(std::memory_order_acquire) == -2
                        && aecRefRemoteHostShortId.load(std::memory_order_relaxed) == srcShortId
                        && aecWanted.load(std::memory_order_relaxed)
                        && aecRenderRefRing)
                    {
                        float const refGain = aecRefRemoteGain.load(std::memory_order_relaxed);
                        for (size_t i = 0; i < got; ++i)
                        {
                            remoteAecMono[i] = 0.5f * (fanoutScratch[i * 2u] + fanoutScratch[i * 2u + 1u]) * refGain;
                        }
                        (void)aecRenderRefRing->WriteFrames(remoteAecMono.data(), got);
                    }
                }

                // 再更新各渲染槽中该对端源的目标水位与 DTX 状态
                for (size_t i = 0; i < kMaxActiveRenderers; ++i)
                {
                    RenderSlot* slot = renderSlots[i].get();
                    if (!slot || !slot->acceptingAudio.load(std::memory_order_acquire)) continue;
                    for (size_t s = 1u; s < kMaxRenderSources; ++s)
                    {
                        if (slot->sources[s].active.load(std::memory_order_acquire)
                            && slot->sources[s].sourceHostShortId.load(std::memory_order_relaxed) == srcShortId)
                        {
                            slot->sources[s].targetLevelMs.store(targetMs, std::memory_order_relaxed);
                            slot->sources[s].dtxSleeping.store(sleeping, std::memory_order_release);
                            break;
                        }
                    }
                }

                diagJitterMs.store(matchedPeer->sysJitter.JitterMs(), std::memory_order_relaxed);
                diagPacketLossPermille.store(matchedPeer->sysJitter.PacketLossPermille(), std::memory_order_relaxed);
            }
            else if (hdr.streamKind == AudioStreamKind::GlobalActiveMic && hdr.channels == 1u)
            {
                if (!matchedPeer->micJitter.PushPacket(hdr, payloadPtr, payloadLen, nowUs))
                {
                    continue;
                }
                selfHealPeerTxEndpointIfNeeded(matchedPeer, from, fromLen);
                if (!firstMicRxCaptured.load(std::memory_order_relaxed))
                {
                    firstMicRxPeerShortId.store(srcShortId, std::memory_order_relaxed);
                    firstMicRxBytes.store(static_cast<uint16_t>((std::min<int>)(n, 65535)), std::memory_order_relaxed);
                    firstMicRxCaptured.store(true, std::memory_order_release);
                }
                diagRxPackets.fetch_add(1u, std::memory_order_release);
                diagRxMicPackets.fetch_add(1u, std::memory_order_release);
                if (!activeMicIsLocal.load(std::memory_order_acquire) && localReceivesActiveMic.load(std::memory_order_acquire))
                {
                    lastRemoteMicPktMs = SteadyNowMs();
                    if (activeMicMuted.load(std::memory_order_relaxed))
                    {
                        remoteMicLevelEnv.Reset();
                        activeMicLevelPermille.store(0u, std::memory_order_relaxed);
                    }
                    else if (hdr.isDtxHeartbeat || payloadPtr == nullptr || payloadLen < 2u)
                    {
                        uint16_t const lvl = remoteMicLevelEnv.ProcessFrame(zeroMicLevelBuf.data(), kDefaultFrameSamples10ms);
                        activeMicLevelPermille.store(lvl, std::memory_order_relaxed);
                    }
                    else
                    {
                        size_t const sampleCount = (std::min<size_t>)(payloadLen / 2u, kDefaultFrameSamples10ms);
                        Pcm16LeToFloat(payloadPtr, sampleCount * 2u, remoteMicLevelBuf.data());
                        uint16_t const lvl = remoteMicLevelEnv.ProcessFrame(remoteMicLevelBuf.data(), sampleCount);
                        activeMicLevelPermille.store(lvl, std::memory_order_relaxed);
                    }
                }
                if (!activeMicIsLocal.load(std::memory_order_acquire) && localVirtualMicRing)
                {
                    // 严格遵守 H11 唤醒写序：先写入环形缓冲并置 remoteMicHasReceivedAudio，再写 remoteMicDtxSleeping
                    size_t const writtenFrames = matchedPeer->micJitter.DrainToRing(*localVirtualMicRing);
                    if (writtenFrames > 0u)
                    {
                        remoteMicHasReceivedAudio.store(true, std::memory_order_release);
                    }
                    remoteMicDtxSleeping.store(matchedPeer->micJitter.IsDtxSleeping(), std::memory_order_release);
                    uint64_t const curMicPlc = matchedPeer->micJitter.PlcFrames();
                    if (curMicPlc > matchedPeer->lastMicPlc)
                    {
                        diagPlcFrames.fetch_add(curMicPlc - matchedPeer->lastMicPlc, std::memory_order_relaxed);
                    }
                    matchedPeer->lastMicPlc = curMicPlc;
                }
            }
        }
    }

    // =========================================================================
    // Win32 控制/热插拔守望线程与动态工作流编排（唯一常驻 MTA 协调线程）
    // =========================================================================

    bool AudioMixerEngine::Impl::ReapExitedWorkersWin32()
    {
        bool anyReaped = false;
        uint64_t const nowMs = SteadyNowMs();
        std::vector<std::pair<std::function<void(std::string const&)>, std::string>> fallbackCallbacks;

        {
            std::lock_guard<std::mutex> lifecycleLock(workerLifecycleMutex);

            // 1. Process Loopback 线程收割与稳态恢复判定
            if (loopbackThread.joinable())
            {
                if (loopbackExited.load(std::memory_order_acquire))
                {
                    bool const voluntary = loopbackVoluntaryStop.load(std::memory_order_acquire);
                    uint32_t const hr = loopbackLastHr.load(std::memory_order_acquire);
                    uint64_t const startedAt = loopbackStartMs.load(std::memory_order_relaxed);
                    uint64_t const elapsedMs = (nowMs >= startedAt) ? (nowMs - startedAt) : 0u;
                    loopbackThread.join();
                    loopbackExited.store(false, std::memory_order_relaxed);
                    loopbackVoluntaryStop.store(false, std::memory_order_relaxed);
                    loopbackStop.store(false, std::memory_order_relaxed);
                    anyReaped = true;

                    if (!voluntary && running.load(std::memory_order_acquire))
                    {
                        std::string const key = "loopback";
                        auto const outcome = backoffTracker.RecordFailure(key, nowMs);
                        std::string const hrTag = FormatAudioHResult(hr);
                        auto const logDec = logThrottler.ShouldLog(key, hrTag, nowMs);
                        if (logDec.shouldEmit)
                        {
                            LogAudioError(FormatWorkerFailureMessage(
                                "loopback", "", hr, elapsedMs,
                                outcome.failureCount, outcome.cooldownMs, logDec.suppressedCount));
                        }
                    }
                }
                else
                {
                    uint64_t const startedAt = loopbackStartMs.load(std::memory_order_relaxed);
                    if (startedAt > 0u && nowMs >= startedAt && (nowMs - startedAt) >= 3000u)
                    {
                        backoffTracker.RecordSuccess("loopback");
                        logThrottler.ResetKey("loopback");
                    }
                }
            }

            // 2. 定向渲染槽收割、两阶段退避降级（前 4 次瞬态退避，第 5 次持久静音回退）与稳态恢复判定
            for (size_t i = 0; i < kMaxActiveRenderers; ++i)
            {
                if (!renderSlots[i]) continue;
                RenderSlot& slot = *renderSlots[i];
                if (!slot.worker.joinable()) continue;

                if (slot.workerExited.load(std::memory_order_acquire))
                {
                    bool const voluntary = slot.voluntaryStop.load(std::memory_order_acquire);
                    uint32_t const hr = slot.lastExitHr.load(std::memory_order_acquire);
                    uint64_t const startedAt = slot.startElapsedMs.load(std::memory_order_relaxed);
                    uint64_t const elapsedMs = (nowMs >= startedAt) ? (nowMs - startedAt) : 0u;

                    slot.acceptingAudio.store(false, std::memory_order_release);
                    for (int spin = 0; spin < 2000 && slot.activeWriters.load(std::memory_order_acquire) > 0u; ++spin)
                    {
                        std::this_thread::yield();
                    }
                    slot.worker.join();
                    ReleaseRustRenderSlotNonRt(i);
                    slot.workerExited.store(false, std::memory_order_relaxed);
                    slot.voluntaryStop.store(false, std::memory_order_relaxed);
                    slot.stopRequested.store(false, std::memory_order_relaxed);
                    slot.inUse.store(false, std::memory_order_release);
                    slot.isHfpFallback.store(false, std::memory_order_relaxed);

                    std::string uidCopy;
                    std::string globalIdCopy;
                    std::function<void(std::string const&)> fallbackCb;
                    bool suppressedByBtHfpGuard = false;
                    {
                        std::lock_guard<std::mutex> lock(stateMutex);
                        uidCopy = std::move(slot.platformUid);
                        globalIdCopy = std::move(slot.globalId);
                        slot.platformUid.clear();
                        slot.effectiveRenderUid.clear();
                        slot.globalId.clear();
                        if (!voluntary && !uidCopy.empty()
                            && btHeadsetGroups.ShouldSuppressDisconnectOrDegraded(uidCopy, nowMs))
                        {
                            suppressedByBtHfpGuard = true;
                            btHeadsetGroups.MarkA2dpTemporarilyUnavailable(uidCopy, nowMs);
                        }
                        else
                        {
                            fallbackCb = callbacks.onOutputEndpointDegradedFallback;
                        }
                    }
                    anyReaped = true;

                    if (!voluntary && running.load(std::memory_order_acquire) && !uidCopy.empty())
                    {
                        if (suppressedByBtHfpGuard)
                        {
                            // 蓝牙耳机开麦/3s 保护窗内 A2DP 瞬断：严禁触发 onOutputEndpointDegradedFallback 或进入退避降级，
                            // 立即交由下一拍 ReconcileWorkersWin32 透明切往同组 HFP Render 端点
                            backoffTracker.Reset("render::" + uidCopy);
                            transientDegradedOutputs.erase(uidCopy);
                        }
                        else
                        {
                            std::string const key = "render::" + uidCopy;
                            auto const outcome = backoffTracker.RecordFailure(key, nowMs);
                            std::string const hrTag = FormatAudioHResult(hr);
                            auto const logDec = logThrottler.ShouldLog(key, hrTag, nowMs);
                            if (logDec.shouldEmit)
                            {
                                LogAudioError(FormatWorkerFailureMessage(
                                    "render", uidCopy, hr, elapsedMs,
                                    outcome.failureCount, outcome.cooldownMs, logDec.suppressedCount));
                            }

                            if (outcome.failureCount < 5)
                            {
                                transientDegradedOutputs[uidCopy] = globalIdCopy;
                            }
                            else
                            {
                                transientDegradedOutputs.erase(uidCopy);
                                if (fallbackCb && !globalIdCopy.empty())
                                {
                                    fallbackCallbacks.emplace_back(std::move(fallbackCb), std::move(globalIdCopy));
                                }
                            }
                        }
                    }
                }
                else if (slot.inUse.load(std::memory_order_acquire))
                {
                    uint64_t const startedAt = slot.startElapsedMs.load(std::memory_order_relaxed);
                    if (startedAt > 0u && nowMs >= startedAt && (nowMs - startedAt) >= 3000u)
                    {
                        std::string uidCopy;
                        {
                            std::lock_guard<std::mutex> lock(stateMutex);
                            uidCopy = slot.platformUid;
                        }
                        if (!uidCopy.empty())
                        {
                            std::string const key = "render::" + uidCopy;
                            backoffTracker.RecordSuccess(key);
                            logThrottler.ResetKey(key);
                            transientDegradedOutputs.erase(uidCopy);
                        }
                    }
                }
            }

            // 3. 物理麦克风采集线程收割与稳态恢复判定
            if (micThread.joinable())
            {
                if (micExited.load(std::memory_order_acquire))
                {
                    bool const voluntary = micVoluntaryStop.load(std::memory_order_acquire);
                    uint32_t const hr = micLastHr.load(std::memory_order_acquire);
                    uint64_t const startedAt = micStartMs.load(std::memory_order_relaxed);
                    uint64_t const elapsedMs = (nowMs >= startedAt) ? (nowMs - startedAt) : 0u;
                    std::string const uidCopy = activeMicPlatformUid;
                    micThread.join();
                    micExited.store(false, std::memory_order_relaxed);
                    micVoluntaryStop.store(false, std::memory_order_relaxed);
                    micStop.store(false, std::memory_order_relaxed);
                    activeMicPlatformUid.clear();
                    {
                        std::lock_guard<std::mutex> lock(stateMutex);
                        btHeadsetGroups.NotifyMicCaptureStopped(uidCopy, nowMs);
                    }
                    anyReaped = true;

                    if (!voluntary && running.load(std::memory_order_acquire) && !uidCopy.empty())
                    {
                        std::string const key = "mic::" + uidCopy;
                        auto const outcome = backoffTracker.RecordFailure(key, nowMs);
                        std::string const hrTag = FormatAudioHResult(hr);
                        auto const logDec = logThrottler.ShouldLog(key, hrTag, nowMs);
                        if (logDec.shouldEmit)
                        {
                            LogAudioWarn(FormatWorkerFailureMessage(
                                "mic", uidCopy, hr, elapsedMs,
                                outcome.failureCount, outcome.cooldownMs, logDec.suppressedCount));
                        }
                    }
                }
                else if (!activeMicPlatformUid.empty())
                {
                    uint64_t const startedAt = micStartMs.load(std::memory_order_relaxed);
                    if (startedAt > 0u && nowMs >= startedAt && (nowMs - startedAt) >= 3000u)
                    {
                        std::string const key = "mic::" + activeMicPlatformUid;
                        backoffTracker.RecordSuccess(key);
                        logThrottler.ResetKey(key);
                    }
                }
            }

            // 4. 虚拟麦注入线程收割与稳态恢复判定
            if (virtualMicThread.joinable())
            {
                if (virtualMicExited.load(std::memory_order_acquire))
                {
                    bool const voluntary = virtualMicVoluntaryStop.load(std::memory_order_acquire);
                    uint32_t const hr = virtualMicLastHr.load(std::memory_order_acquire);
                    uint64_t const startedAt = virtualMicStartMs.load(std::memory_order_relaxed);
                    uint64_t const elapsedMs = (nowMs >= startedAt) ? (nowMs - startedAt) : 0u;
                    std::string const uidCopy = activeVirtualMicPlatformUid;
                    virtualMicThread.join();
                    virtualMicExited.store(false, std::memory_order_relaxed);
                    virtualMicVoluntaryStop.store(false, std::memory_order_relaxed);
                    virtualMicStop.store(false, std::memory_order_relaxed);
                    activeVirtualMicPlatformUid.clear();
                    anyReaped = true;

                    if (!voluntary && running.load(std::memory_order_acquire) && !uidCopy.empty())
                    {
                        std::string const key = "virtualMic::" + uidCopy;
                        auto const outcome = backoffTracker.RecordFailure(key, nowMs);
                        std::string const hrTag = FormatAudioHResult(hr);
                        auto const logDec = logThrottler.ShouldLog(key, hrTag, nowMs);
                        if (logDec.shouldEmit)
                        {
                            LogAudioWarn(FormatWorkerFailureMessage(
                                "virtualMic", uidCopy, hr, elapsedMs,
                                outcome.failureCount, outcome.cooldownMs, logDec.suppressedCount));
                        }
                    }
                }
                else if (!activeVirtualMicPlatformUid.empty())
                {
                    uint64_t const startedAt = virtualMicStartMs.load(std::memory_order_relaxed);
                    if (startedAt > 0u && nowMs >= startedAt && (nowMs - startedAt) >= 3000u)
                    {
                        std::string const key = "virtualMic::" + activeVirtualMicPlatformUid;
                        backoffTracker.RecordSuccess(key);
                        logThrottler.ResetKey(key);
                    }
                }
            }
        }

        // 严格在释放全部内部锁之后通知外部回调
        for (auto const& [cb, gid] : fallbackCallbacks)
        {
            if (cb)
            {
                cb(gid);
            }
        }
        return anyReaped;
    }

    void AudioMixerEngine::Impl::DrainPendingHardwareVolumesWin32()
    {
        std::lock_guard<std::mutex> lifecycleLock(workerLifecycleMutex);

        auto pending = routingCoordinator.TakePendingHardwareWrites();
        if (pending.empty())
        {
            return;
        }

        std::string defUid;
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            defUid = defaultRenderPlatformUid;
        }

        bool const level3EngagedNow = level3BusEngaged.load(std::memory_order_acquire);
        for (auto const& [uid, req] : pending)
        {
            if (controlStop.load(std::memory_order_acquire) || !running.load(std::memory_order_acquire))
            {
                break;
            }
            // 一级本机静音由引擎独占权威管理，仅在非 Level-3 接管态激活期间跳过默认端点的队列写请求；
            // 每次跳过必须同步失效脏写缓存，杜绝解除一级静音后同目标值被假阴性吞掉（RC-1A）
            if (ShouldBlockHardwareVolumeWriteByLevel1Silence(
                    level3EngagedNow,
                    level1MuteEngaged,
                    uid,
                    defUid))
            {
                routingCoordinator.InvalidateEndpoint(uid);
                continue;
            }
            (void)SetEndpointHardwareVolumeWin32(uid, req.volume0To100, req.muted);
        }
    }

    void AudioMixerEngine::Impl::ReconcileWorkersWin32(uint64_t targetGen)
    {
        std::lock_guard<std::mutex> lifecycleLock(workerLifecycleMutex);

        auto isSuperseded = [&]() noexcept -> bool {
            return controlStop.load(std::memory_order_acquire)
                || !running.load(std::memory_order_acquire)
                || !routingCoordinator.IsGenerationCurrent(targetGen);
        };
        if (isSuperseded())
        {
            return;
        }

        uint64_t const nowMs = SteadyNowMs();
        activeBackoffKeys.clear();

        DistributedAudioMixerState stateCopy;
        std::vector<AudioEndpointDescriptor> allCatalog;
        std::map<std::string, AudioStreamSubscriptionPacket> subsCopy;
        std::string myHostId;
        std::string myHostShortName;
        uint32_t myHostShortId = 1u;
        std::string defRenderUid;
        AudioEndpointKind defRenderKindCopy = AudioEndpointKind::BuiltInSpeaker;
        std::string vMicRenderUid;
        std::vector<VirtualRenderEndpointCandidate> virtualRenderCandidatesCopy;
        std::string chirpCalTargetUidCopy;
        uint32_t chirpCalTargetSlotCopy = RustAudioSyncBridge::kInvalidEndpointSlot;
        bool aecPref = true;
        bool wired = true;
        std::map<std::string, uint32_t> peerShortIds;
        std::map<std::string, bool> micHwVolSupportedCopy;
        std::map<std::string, double> userOffsetByUidCopy;

        {
            std::lock_guard<std::mutex> lock(stateMutex);
            stateCopy = desiredState;
            allCatalog.clear();
            allCatalog.reserve(localCatalog.outputs.size() + localCatalog.mics.size() + peerEndpoints.size());
            for (auto const& out : localCatalog.outputs)
            {
                if (auto it = localOutputsByUid.find(out.platformUid); it != localOutputsByUid.end())
                {
                    allCatalog.push_back(it->second);
                }
                else
                {
                    allCatalog.push_back(out);
                }
            }
            allCatalog.insert(allCatalog.end(), localCatalog.mics.begin(), localCatalog.mics.end());
            allCatalog.insert(allCatalog.end(), peerEndpoints.begin(), peerEndpoints.end());
            subsCopy = subscriptions;
            myHostId = localHostId;
            myHostShortName = localHostShortName;
            myHostShortId = (localHostShortId != 0u) ? localHostShortId : 1u;
            defRenderUid = defaultRenderPlatformUid;
            defRenderKindCopy = defaultRenderKind;
            vMicRenderUid = virtualMicRenderPlatformUid;
            virtualRenderCandidatesCopy = virtualRenderCandidates;
            chirpCalTargetUidCopy = chirpCalibrationTargetUid;
            chirpCalTargetSlotCopy = chirpCalibrationTargetSlot;
            micHwVolSupportedCopy = localMicHardwareVolumeSupportedByUid;
            userOffsetByUidCopy = endpointUserOffsetMsByUid;
            aecPref = autoSpeakerAecEnabled;
            wired = isWiredLink.load(std::memory_order_relaxed);

            bool anySysSub = false;
            bool anyMicSub = false;
            for (auto& [pid, entry] : peerSessions)
            {
                peerShortIds[pid] = entry.peerHostShortId;
                auto sIt = subsCopy.find(pid);
                bool const wantSys = (sIt != subsCopy.end() && sIt->second.wantSystemAudio);
                bool const wantMic = (sIt != subsCopy.end() && sIt->second.wantActiveMic);
                entry.wantSystemAudio = wantSys;
                entry.wantActiveMic = wantMic;
                if (sIt != subsCopy.end() && sIt->second.targetUdpPort != 0u
                    && sIt->second.targetUdpPort != entry.subscribedUdpPort)
                {
                    entry.subscribedUdpPort = sIt->second.targetUdpPort;
                    ResolvePeerSockAddr(entry.peerIp, entry.subscribedUdpPort, udpSocketIsIpv6, entry.resolvedAddr, entry.resolvedAddrLen);
                }
                anySysSub = anySysSub || wantSys;
                anyMicSub = anyMicSub || wantMic;
            }
            anyPeerWantsSystemAudio.store(anySysSub, std::memory_order_release);
            anyPeerWantsActiveMic.store(anyMicSub, std::memory_order_release);
            peerSessionsVersion.fetch_add(1u, std::memory_order_release);
        }

        // 构建在线主机集合（本机 + 全部已建链对端）
        std::vector<std::string> rawOnlineHostIds;
        if (!myHostId.empty()) rawOnlineHostIds.push_back(myHostId);
        for (auto const& [pid, shortId] : peerShortIds)
        {
            (void)shortId;
            rawOnlineHostIds.push_back(pid);
        }
        for (auto const& desc : allCatalog)
        {
            if (desc.isOnline && !desc.hostId.empty())
            {
                rawOnlineHostIds.push_back(desc.hostId);
            }
        }
        auto const onlineHostIds = NormalizeRoutedHostIds(rawOnlineHostIds);

        auto isHostAudible = [&](std::string const& hid) -> bool {
            auto hIt = stateCopy.hostSources.find(hid);
            if (hIt == stateCopy.hostSources.end()) return true;
            return !hIt->second.muted && hIt->second.volume > 0;
        };

        // 统计本机活跃发声设备列表（按每台设备独立的 effectiveRoutedHosts 精确门控）
        std::vector<AudioEndpointDescriptor> activeLocalOutputs;
        std::vector<std::string> activeLocalOutputGlobalIds;
        std::map<std::string, std::vector<std::string>> routedHostsByOutput;
        for (auto const& desc : allCatalog)
        {
            if (desc.isInput || desc.hostId != myHostId || !desc.isOnline || desc.isSuspendedByDisconnect)
            {
                continue;
            }
            auto const routed = StateReducer::ResolveEffectiveRoutedHosts(stateCopy, desc.globalId, onlineHostIds);
            auto it = stateCopy.outputDevices.find(desc.globalId);
            if (it != stateCopy.outputDevices.end() && !it->second.muted && !routed.empty())
            {
                activeLocalOutputs.push_back(desc);
                activeLocalOutputGlobalIds.push_back(desc.globalId);
                routedHostsByOutput[desc.globalId] = routed;
            }
        }

        int localHostVol = 100;
        bool localHostMuted = false;
        if (auto it = stateCopy.hostSources.find(myHostId); it != stateCopy.hostSources.end())
        {
            localHostVol = it->second.volume;
            localHostMuted = it->second.muted;
        }

        std::string const defGlobalId = defRenderUid.empty() ? std::string{} : MakeDeviceGlobalId(myHostId, defRenderUid);
        bool const remoteSubscribesLocalSys = anyPeerWantsSystemAudio.load(std::memory_order_acquire);

        bool defaultOutputRoutedLocal = false;
        bool defaultOutputHasActiveRemote = false;
        bool otherLocalOutputsNeedLoopback = false;
        bool hasInboundRemoteAudio = false;
        for (auto const& d : activeLocalOutputs)
        {
            if (transientDegradedOutputs.find(d.platformUid) != transientDegradedOutputs.end())
            {
                continue;
            }
            auto const& routed = routedHostsByOutput[d.globalId];
            bool const routesLocal = std::find(routed.begin(), routed.end(), myHostId) != routed.end();
            bool hasActiveRemoteOnOut = false;
            for (auto const& hid : routed)
            {
                if (hid == myHostId) continue;
                if (peerShortIds.find(hid) != peerShortIds.end() && isHostAudible(hid))
                {
                    hasActiveRemoteOnOut = true;
                    break;
                }
            }
            if (hasActiveRemoteOnOut)
            {
                hasInboundRemoteAudio = true;
            }
            bool const isDefaultOut = (!defRenderUid.empty() && d.platformUid == defRenderUid);
            if (isDefaultOut)
            {
                defaultOutputRoutedLocal = routesLocal;
                defaultOutputHasActiveRemote = hasActiveRemoteOnOut;
            }
            else if (routesLocal)
            {
                otherLocalOutputsNeedLoopback = true;
            }
        }

        // 1. 判定主麦与 AEC3 状态
        bool const calibrating = chirpCalibrationActive.load(std::memory_order_acquire);
        bool micMutedNow = false;
        int micVolNow = kDefaultMicRestoreVolume;
        std::string desiredLocalMicUid;
        if (stateCopy.activeMicGlobalId.has_value() && !stateCopy.activeMicGlobalId->empty())
        {
            if (auto mIt = stateCopy.micStates.find(*stateCopy.activeMicGlobalId); mIt != stateCopy.micStates.end())
            {
                micMutedNow = mIt->second.muted;
                micVolNow = mIt->second.volume;
            }
            for (auto const& d : allCatalog)
            {
                if (d.isInput && d.globalId == *stateCopy.activeMicGlobalId && d.hostId == myHostId && d.isOnline)
                {
                    desiredLocalMicUid = d.platformUid;
                    break;
                }
            }
        }
        bool const curActiveMicIsLocal = !desiredLocalMicUid.empty();
        bool isCalibrationOnlyMic = false;
        if (calibrating && desiredLocalMicUid.empty())
        {
            // Chirp 声学校准自动临时借用首台在线非虚拟本机物理麦（优先内置/外置非蓝牙麦，绝不改 activeMicGlobalId）
            std::string fallbackHeadsetMicUid;
            for (auto const& d : allCatalog)
            {
                if (!d.isInput || d.hostId != myHostId || !d.isOnline) continue;
                if (IsVirtualAudioEndpointName(d.displayName)) continue;
                if (d.kind != AudioEndpointKind::HeadsetMic && !IsBluetoothAudioEndpointName(d.displayName))
                {
                    desiredLocalMicUid = d.platformUid;
                    break;
                }
                if (fallbackHeadsetMicUid.empty())
                {
                    fallbackHeadsetMicUid = d.platformUid;
                }
            }
            if (desiredLocalMicUid.empty())
            {
                desiredLocalMicUid = std::move(fallbackHeadsetMicUid);
            }
            if (!desiredLocalMicUid.empty())
            {
                isCalibrationOnlyMic = true;
            }
        }
        calibrationOnlyMic.store(isCalibrationOnlyMic, std::memory_order_release);

        bool localMicHwVolSupported = false;
        if (!desiredLocalMicUid.empty() && !isCalibrationOnlyMic)
        {
            auto hwIt = micHwVolSupportedCopy.find(desiredLocalMicUid);
            localMicHwVolSupported = (hwIt != micHwVolSupportedCopy.end() && hwIt->second);
        }
        std::string const curActiveMicId = stateCopy.activeMicGlobalId.value_or(std::string{});
        if (curActiveMicId != lastVirtualMicActiveId || curActiveMicIsLocal != lastVirtualMicWasLocal)
        {
            lastVirtualMicActiveId = curActiveMicId;
            lastVirtualMicWasLocal = curActiveMicIsLocal;
            remoteMicHasReceivedAudio.store(false, std::memory_order_release);
            remoteMicDtxSleeping.store(false, std::memory_order_release);
            virtualMicResetEpoch.fetch_add(1u, std::memory_order_release);
            if (!isCalibrationOnlyMic)
            {
                activeMicLevelPermille.store(0u, std::memory_order_relaxed);
            }
        }

        activeMicIsLocal.store(curActiveMicIsLocal, std::memory_order_release);
        activeMicMuted.store(micMutedNow, std::memory_order_release);
        activeMicGain.store(
            ComputeMicSoftwareCaptureGain(micVolNow, micMutedNow, localMicHwVolSupported),
            std::memory_order_release);

        bool const localRecvMic = ResolveMicReceiveEnabled(stateCopy.micReceivers, myHostId);
        localReceivesActiveMic.store(localRecvMic, std::memory_order_release);

        bool const wantAec = StateReducer::ShouldActivateAec3(
            stateCopy,
            allCatalog,
            onlineHostIds,
            aecPref);
        aecWanted.store(wantAec, std::memory_order_release);

        bool const defaultOnlyRoutedLocal = activeLocalOutputGlobalIds.empty()
            || (activeLocalOutputGlobalIds.size() == 1u
                && activeLocalOutputGlobalIds[0] == defGlobalId
                && defaultOutputRoutedLocal
                && !defaultOutputHasActiveRemote);
        bool const needDefaultAecLoopback = wantAec
            && defaultOutputRoutedLocal
            && !localHostMuted
            && IsLoudspeakerOutput(defRenderKindCopy);
        // 按源计算多机同步组活跃输出数量 |G(S_m)|（用于 Rust Sync v3 零回声本地接管与 D_group 同步延迟计算）
        bool const useRustBackend = IsRustBackendActive();
        OutputGainControlMode defOutputGainMode = OutputGainControlMode::OsEndpointHardware;
        for (auto const& d : allCatalog)
        {
            if (!d.isInput && d.hostId == myHostId && !defRenderUid.empty() && d.platformUid == defRenderUid)
            {
                defOutputGainMode = d.gainMode;
                break;
            }
        }
        int desiredDefaultOutVol = 50;
        if (!defGlobalId.empty())
        {
            if (auto oIt = stateCopy.outputDevices.find(defGlobalId); oIt != stateCopy.outputDevices.end())
            {
                desiredDefaultOutVol = std::clamp(oIt->second.volume, 0, 100);
            }
        }

        std::map<std::string, uint32_t> outputsPerSource;
        std::map<std::string, uint32_t> remoteOutputsPerSource;
        for (auto const& d : activeLocalOutputs)
        {
            if (transientDegradedOutputs.find(d.platformUid) != transientDegradedOutputs.end())
            {
                continue;
            }
            auto const& routed = routedHostsByOutput[d.globalId];
            for (auto const& srcHostId : routed)
            {
                if (isHostAudible(srcHostId))
                {
                    ++outputsPerSource[srcHostId];
                }
            }
        }
        for (auto const& desc : allCatalog)
        {
            if (desc.isInput || desc.hostId == myHostId || !desc.isOnline || desc.isSuspendedByDisconnect)
            {
                continue;
            }
            auto oIt = stateCopy.outputDevices.find(desc.globalId);
            if (oIt == stateCopy.outputDevices.end() || oIt->second.muted)
            {
                continue;
            }
            auto const routed = StateReducer::ResolveEffectiveRoutedHosts(stateCopy, desc.globalId, onlineHostIds);
            for (auto const& srcHostId : routed)
            {
                if (isHostAudible(srcHostId))
                {
                    ++outputsPerSource[srcHostId];
                    ++remoteOutputsPerSource[srcHostId];
                }
            }
        }
        if (remoteOutputsPerSource[myHostId] == 0u && isHostAudible(myHostId))
        {
            bool hasUncatalogedRemotePlaybackSub = false;
            for (auto const& [pid, sub] : subsCopy)
            {
                if (pid.empty() || pid == myHostId)
                {
                    continue;
                }
                if (peerShortIds.find(pid) == peerShortIds.end())
                {
                    continue;
                }
                bool peerKnown = false;
                for (auto const& d : allCatalog)
                {
                    if (!d.isInput && d.hostId == pid)
                    {
                        peerKnown = true;
                        break;
                    }
                }
                if (!peerKnown)
                {
                    std::string const prefix = pid + "::";
                    for (auto const& [gid, st] : stateCopy.outputRouteStamps)
                    {
                        (void)st;
                        if (gid.size() > prefix.size() && gid.compare(0u, prefix.size(), prefix) == 0)
                        {
                            peerKnown = true;
                            break;
                        }
                    }
                }
                if (StateReducer::ShouldCountUncatalogedRemotePlaybackSubscriber(sub, peerKnown))
                {
                    hasUncatalogedRemotePlaybackSub = true;
                    break;
                }
            }
            if (hasUncatalogedRemotePlaybackSub)
            {
                ++outputsPerSource[myHostId];
                ++remoteOutputsPerSource[myHostId];
            }
        }

        uint32_t maxOutputsPerSource = 0u;
        bool hasRemoteInSharedSyncGroup = false;
        for (auto const& [srcHostId, cnt] : outputsPerSource)
        {
            if (cnt > maxOutputsPerSource)
            {
                maxOutputsPerSource = cnt;
            }
            if (cnt >= 2u)
            {
                auto rIt = remoteOutputsPerSource.find(srcHostId);
                if ((rIt != remoteOutputsPerSource.end() && rIt->second > 0u) || srcHostId != myHostId)
                {
                    hasRemoteInSharedSyncGroup = true;
                }
            }
        }
        uint32_t const localSourceFanout = outputsPerSource[myHostId];
        bool const localHostEffectivelySilent = localHostMuted || (localHostVol <= 0);
        // 在无 Level-3 虚拟声卡隔离时，Windows 系统默认输出上的 HDMI/DP（PureSoftwareDigital）直接由
        // OS AudioDG IAudioEndpointVolume 承担硬件标量音量，无需强退 bypass 或无谓接管。
        bool const defaultNeedsSoftwareDigitalGain = false;
        auto const defEffectiveBypassGainMode =
            (defOutputGainMode == OutputGainControlMode::PureSoftwareDigital)
            ? OutputGainControlMode::OsEndpointHardware
            : defOutputGainMode;
        // 仅当本机音源自身被多输出共享（|G(localHost)| >= 2）或默认输出需混入远端/AEC 时才接管默认输出
        bool const rustLocalSyncTakeover = useRustBackend
            && defaultOutputRoutedLocal
            && !localHostEffectivelySilent
            && !defRenderUid.empty()
            && (localSourceFanout >= 2u
                || defaultOutputHasActiveRemote
                || needDefaultAecLoopback
                || defaultNeedsSoftwareDigitalGain);

        bool const bypass = !calibrating
            && StateReducer::ShouldUseDirectHardwareBypass(
                hasInboundRemoteAudio,
                remoteSubscribesLocalSys,
                activeLocalOutputGlobalIds,
                defGlobalId,
                localHostVol,
                localHostMuted,
                defEffectiveBypassGainMode,
                desiredDefaultOutVol)
            && defaultOnlyRoutedLocal
            && !needDefaultAecLoopback
            && !rustLocalSyncTakeover
            && transientDegradedOutputs.empty();
        directHardwareBypass.store(bypass, std::memory_order_release);

        // 先判定麦克风与虚拟麦需求，再据此执行虚拟声卡职责隔离（虚拟麦优先，防止单卡同时充当 Level-3 默认总线产生串音回环）
        bool const hasRemoteMicSub = anyPeerWantsActiveMic.load(std::memory_order_acquire);
        bool const hasIncomingRemoteMic = localRecvMic
            && !curActiveMicIsLocal
            && !curActiveMicId.empty()
            && !peerShortIds.empty();
        bool const explicitLocalMicReceiver = [&]() {
            auto it = stateCopy.micReceivers.find(myHostId);
            return (it != stateCopy.micReceivers.end()) && it->second;
        }();
        bool const hasRemoteMicReceiver = [&]() {
            for (auto const& [pid, shortId] : peerShortIds)
            {
                (void)shortId;
                auto it = stateCopy.micReceivers.find(pid);
                if (it != stateCopy.micReceivers.end() && it->second)
                {
                    return true;
                }
            }
            return false;
        }();
        bool const explicitLocalMicSharingNeeded = explicitLocalMicReceiver
            && (!peerShortIds.empty() || wantAec);
        auto const micPolicy = ComputeWindowsMicPipelinePolicy(
            bypass,
            !desiredLocalMicUid.empty(),
            micMutedNow,
            calibrating,
            hasRemoteMicSub,
            hasRemoteMicReceiver,
            hasIncomingRemoteMic,
            explicitLocalMicSharingNeeded,
            localRecvMic,
            !vMicRenderUid.empty(),
            stateCopy.activeMicGlobalId.has_value() && !stateCopy.activeMicGlobalId->empty());
        bool const needMicCapture = micPolicy.needMicCapture;
        bool const needVirtualMicRender = micPolicy.needVirtualMicRender;

        // 1.5 Level-3 虚拟汇流职责隔离与接管状态机（M5-2.1）
        bool const wantLevel3Bus = useRustBackend
            && !calibrating
            && localSourceFanout >= 2u
            && defaultOutputRoutedLocal
            && !localHostEffectivelySilent
            && !defRenderUid.empty();
        auto const virtAlloc = AllocateVirtualAudioRoles(
            virtualRenderCandidatesCopy,
            needVirtualMicRender,
            wantLevel3Bus);
        if (!virtAlloc.virtualMicRenderUid.empty())
        {
            vMicRenderUid = virtAlloc.virtualMicRenderUid;
        }
        // SmartMonitorBleAdb / DdcHardwareVcp62 的物理音量由显示器功放承担，OS IAudioEndpointVolume 固定保持 100%，
        // 避免 Level-1 静音恢复或 Level-3 切入时误将 OS 端点拉低叠加功放造成二次衰减。
        bool const defUsesExternalDisplayAmp =
            (defOutputGainMode == OutputGainControlMode::SmartMonitorBleAdb
                || defOutputGainMode == OutputGainControlMode::DdcHardwareVcp62);
        int const precomputedLevel3PhysDefVol = defUsesExternalDisplayAmp
            ? 100
            : ComputeWindowsDefaultHardwareTargetPercent(
                localHostVol,
                localHostMuted,
                desiredDefaultOutVol,
                false,
                defOutputGainMode,
                defaultOutputRoutedLocal,
                defaultOutputHasActiveRemote,
                true);

        bool level3ReadyNow = false;
        if (wantLevel3Bus && !virtAlloc.level3BusRenderUid.empty())
        {
            level3ReadyNow = EnterLevel3VirtualBusWin32(
                virtAlloc.level3BusRenderUid,
                defRenderUid,
                precomputedLevel3PhysDefVol);
            level3VirtualBusUnavailableHint.store(!level3ReadyNow, std::memory_order_release);
        }
        else
        {
            if (level3BusEngaged.load(std::memory_order_acquire))
            {
                ExitLevel3VirtualBusWin32();
            }
            level3VirtualBusUnavailableHint.store(wantLevel3Bus && virtAlloc.level3UnavailableHint, std::memory_order_release);
        }

        // 2. 管理 Process Loopback / Level-3 Render Loopback 与定向渲染槽
        auto defaultPolicy = ResolveWindowsDefaultOutputPolicyWithRustTakeover(
            bypass,
            defaultOutputRoutedLocal,
            defaultOutputHasActiveRemote,
            otherLocalOutputsNeedLoopback,
            remoteSubscribesLocalSys,
            localHostEffectivelySilent,
            wantAec,
            IsLoudspeakerOutput(defRenderKindCopy),
            rustLocalSyncTakeover,
            level3ReadyNow);

        defaultOutputSoftwareLocalGain.store(
            defaultPolicy.defaultSlotUsesLocalLoopback,
            std::memory_order_release);

        int const effectiveDefaultHwVol = defUsesExternalDisplayAmp
            ? 100
            : ComputeWindowsDefaultHardwareTargetPercent(
                localHostVol,
                localHostMuted,
                desiredDefaultOutVol,
                false,
                defOutputGainMode,
                defaultOutputRoutedLocal,
                defaultOutputHasActiveRemote,
                defaultPolicy.defaultSlotUsesLocalLoopback);

        std::vector<AudioEndpointDescriptor> desiredRenderOutputs;
        desiredRenderOutputs.reserve(activeLocalOutputs.size() + 1u);
        for (auto const& d : activeLocalOutputs)
        {
            bool const isDefaultOut = (!defRenderUid.empty() && d.platformUid == defRenderUid);
            bool const isCalTarget = calibrating && !chirpCalTargetUidCopy.empty() && (d.platformUid == chirpCalTargetUidCopy);
            if (isDefaultOut && !defaultPolicy.needDefaultRenderSlot && !isCalTarget)
            {
                continue;
            }
            desiredRenderOutputs.push_back(d);
        }
        if (calibrating && !chirpCalTargetUidCopy.empty())
        {
            bool alreadyIncluded = false;
            for (auto const& d : desiredRenderOutputs)
            {
                if (d.platformUid == chirpCalTargetUidCopy)
                {
                    alreadyIncluded = true;
                    break;
                }
            }
            if (!alreadyIncluded)
            {
                for (auto const& d : allCatalog)
                {
                    if (!d.isInput && d.hostId == myHostId && d.isOnline && d.platformUid == chirpCalTargetUidCopy)
                    {
                        desiredRenderOutputs.push_back(d);
                        break;
                    }
                }
            }
        }

        bool const needLoopback = defaultPolicy.needLoopback;
        bool const needManagedRenderers = !bypass && !desiredRenderOutputs.empty();

        // 若无活跃用户麦采音/远端麦接收（或已闭麦），及时清零可见电平（校准借麦不干扰）
        if (!isCalibrationOnlyMic
            && ((!needMicCapture && !hasIncomingRemoteMic)
                || micMutedNow
                || !stateCopy.activeMicGlobalId.has_value()
                || stateCopy.activeMicGlobalId->empty()))
        {
            activeMicLevelPermille.store(0u, std::memory_order_relaxed);
        }

        // 提前武装蓝牙耳机 HFP 采集保护窗（避免随后拉起物理麦瞬间触发同组 A2DP 误判断连）
        if (needMicCapture && !desiredLocalMicUid.empty())
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            btHeadsetGroups.NotifyMicCaptureStarted(desiredLocalMicUid, nowMs);
        }

        if (needLoopback || needManagedRenderers || needMicCapture || needVirtualMicRender)
        {
            EnsureRingsAllocated();
        }

        // 同步 Rust Core 控制面状态（延迟注册端点，空闲时零额外环形缓冲开销）
        if (useRustBackend && EnsureRustBridgeCreated(myHostId, myHostShortName))
        {
            uint32_t peerMaxHwUs = 0u;
            for (auto const& [pid, sub] : subsCopy)
            {
                (void)pid;
                if (sub.forAecOnly)
                {
                    continue;
                }
                if (sub.maxActiveHwLatencyUs > peerMaxHwUs)
                {
                    peerMaxHwUs = sub.maxActiveHwLatencyUs;
                }
            }
            uint32_t const maxRemoteBudgetUs = ComputeRemoteSyncGroupBudgetUs(
                hasRemoteInSharedSyncGroup,
                maxOutputsPerSource,
                wired,
                peerMaxHwUs);
            {
                std::lock_guard<std::mutex> bridgeLock(rustBridgeMutex);
                if (rustBridge.IsValid())
                {
                    (void)rustBridge.SetSyncGroup(maxOutputsPerSource, maxRemoteBudgetUs, !wired);
                }
            }
            {
                std::string const syncGroupSig = std::to_string(maxOutputsPerSource)
                    + "|" + std::to_string(maxRemoteBudgetUs)
                    + "|" + (wired ? "1" : "0")
                    + "|" + std::to_string(peerMaxHwUs);
                if (syncGroupBudgetDedup.ShouldEmit(syncGroupSig))
                {
                    LogAudioInfo("[Audio] syncGroup budget outputsPerSource="
                        + std::to_string(maxOutputsPerSource)
                        + " remoteBudgetUs=" + std::to_string(maxRemoteBudgetUs)
                        + " wired=" + (wired ? "1" : "0")
                        + " peerMaxHwUs=" + std::to_string(peerMaxHwUs));
                }
            }
            if (needLoopback)
            {
                (void)EnsureRustCaptureRegistered(
                    kRustSysCaptureSlot,
                    2u,
                    MakeDeviceGlobalId(myHostId, "system-loopback"),
                    rustSysCaptureCtx,
                    rustSysCaptureReady);
            }
            if (needMicCapture)
            {
                (void)EnsureRustCaptureRegistered(
                    kRustMicCaptureSlot,
                    1u,
                    MakeDeviceGlobalId(myHostId, desiredLocalMicUid),
                    rustMicCaptureCtx,
                    rustMicCaptureReady);
            }
        }

        if (isSuperseded())
        {
            return;
        }

        // 启动/停止 Loopback（Level-3 激活时采集虚拟汇流端 WASAPI Render Loopback；否则走 Process Loopback）
        std::string const desiredLoopbackTargetUid = level3ReadyNow ? level3ActiveVirtualDefaultUid : std::string{};
        if (needLoopback)
        {
            if (loopbackThread.joinable() && activeLoopbackTargetUid != desiredLoopbackTargetUid)
            {
                StopLoopbackWorker();
            }
            if (!loopbackThread.joinable())
            {
                std::string const bkey = "loopback";
                if (backoffTracker.CanAttempt(bkey, nowMs))
                {
                    if (loopbackStopEvent) ::ResetEvent(loopbackStopEvent.Get());
                    activeLoopbackTargetUid = desiredLoopbackTargetUid;
                    loopbackVoluntaryStop.store(false, std::memory_order_relaxed);
                    loopbackExited.store(false, std::memory_order_relaxed);
                    loopbackLastHr.store(0u, std::memory_order_relaxed);
                    loopbackStartMs.store(nowMs, std::memory_order_relaxed);
                    loopbackStop.store(false, std::memory_order_relaxed);
                    if (desiredLoopbackTargetUid.empty())
                    {
                        loopbackThread = std::thread([this]() { ProcessLoopbackCaptureLoopWin32(); });
                    }
                    else
                    {
                        std::string epUidCopy = desiredLoopbackTargetUid;
                        loopbackThread = std::thread([this, epUidCopy = std::move(epUidCopy)]() {
                            EndpointLoopbackCaptureLoopWin32(epUidCopy);
                        });
                    }
                }
                else
                {
                    activeBackoffKeys.push_back(bkey);
                }
            }
        }
        else
        {
            StopLoopbackWorker();
        }

        if (isSuperseded())
        {
            return;
        }

        // 对账定向渲染槽与 AEC3 Render Reference 归属（含跨机无本地外放场景）
        int designatedAecSlot = -1;
        uint32_t nextLocalRustSlotMask = 0u;
        if (!needManagedRenderers)
        {
            StopAllRenderSlots();
            rustLocalRenderSlotMask.store(0u, std::memory_order_release);
        }
        else
        {
            // 先停掉不再激活的渲染槽
            for (size_t i = 0; i < kMaxActiveRenderers; ++i)
            {
                if (isSuperseded()) return;
                if (!renderSlots[i] || !renderSlots[i]->inUse.load(std::memory_order_acquire)) continue;
                bool stillActive = false;
                for (auto const& d : desiredRenderOutputs)
                {
                    if (d.platformUid == renderSlots[i]->platformUid)
                    {
                        stillActive = true;
                        break;
                    }
                }
                if (!stillActive)
                {
                    StopRenderSlot(i);
                }
            }

            // 为每个需要托管渲染的本地发声设备创建或刷新增益矩阵（严格防双重衰减，受指数退避保护）：
            // 两阶段启动：先完成全部槽位源配置、Rust 端点注册、SetRouteGain 与 rustLocalRenderSlotMask 发布，
            // 再拉起新建 slot.worker 线程，杜绝首帧渲染读到旧掩码/未配置槽位产生假欠载或未授权混音。
            struct PendingRenderLaunch
            {
                size_t slotIdx{ 0u };
                std::string platformUid;
                std::string effectiveRenderUid;
                bool isHfpFallback{ false };
                std::string globalId;
                AudioEndpointKind kind{ AudioEndpointKind::BuiltInSpeaker };
            };
            std::vector<PendingRenderLaunch> pendingLaunches;
            pendingLaunches.reserve(desiredRenderOutputs.size());
            uint32_t reservedFreshSlotMask = 0u;

            for (auto const& outDesc : desiredRenderOutputs)
            {
                if (isSuperseded()) return;

                // 蓝牙耳机开麦 HFP 期间透明解析底层 WASAPI 目标端点（上层 globalId/platformUid 保持不变）
                BluetoothHeadsetRenderTarget btTarget{ outDesc.platformUid, outDesc.platformUid, false, false };
                {
                    std::lock_guard<std::mutex> lock(stateMutex);
                    BluetoothHeadsetGroup const* grp = btHeadsetGroups.FindGroupByUid(outDesc.platformUid);
                    bool const logicalActiveNow = (grp == nullptr) || grp->a2dpRenderOnline;
                    btTarget = btHeadsetGroups.ResolveEffectiveRenderTarget(outDesc.platformUid, logicalActiveNow, nowMs);
                }
                if (btTarget.switchedBackToA2dp)
                {
                    LogAudioInfo("[Audio] Bluetooth headset seamlessly switching render back to A2DP uid=" + outDesc.platformUid);
                }

                size_t slotIdx = kMaxActiveRenderers;
                for (size_t i = 0; i < kMaxActiveRenderers; ++i)
                {
                    if (renderSlots[i] && renderSlots[i]->inUse.load(std::memory_order_acquire)
                        && renderSlots[i]->platformUid == outDesc.platformUid)
                    {
                        slotIdx = i;
                        break;
                    }
                }

                // 若同逻辑槽的底层目标已发生 A2DP <-> HFP 切换，优雅重开该槽指向新 WASAPI 目标
                if (slotIdx != kMaxActiveRenderers && renderSlots[slotIdx]->effectiveRenderUid != btTarget.effectiveWasapiUid)
                {
                    LogAudioInfo("[Audio] redirecting render slot logical=" + outDesc.platformUid
                        + " from=" + renderSlots[slotIdx]->effectiveRenderUid
                        + " to=" + btTarget.effectiveWasapiUid
                        + " hfpFallback=" + (btTarget.isHfpFallback ? "1" : "0"));
                    StopRenderSlot(slotIdx);
                    slotIdx = kMaxActiveRenderers;
                }

                // 尚未在运行且处于退避冷却期内 -> 暂缓拉起并登记自动定时唤醒 Key
                std::string const bkey = "render::" + outDesc.platformUid;
                if (slotIdx == kMaxActiveRenderers && !backoffTracker.CanAttempt(bkey, nowMs))
                {
                    activeBackoffKeys.push_back(bkey);
                    continue;
                }

                if (slotIdx == kMaxActiveRenderers)
                {
                    // Chirp 标定目标优先复用预注册槽位，确保声学激励精准落入对应 RenderSlot
                    if (calibrating
                        && !chirpCalTargetUidCopy.empty()
                        && outDesc.platformUid == chirpCalTargetUidCopy
                        && chirpCalTargetSlotCopy >= kRustRenderSlotBase)
                    {
                        size_t const prefIdx = static_cast<size_t>(chirpCalTargetSlotCopy - kRustRenderSlotBase);
                        if (prefIdx < kMaxActiveRenderers
                            && (reservedFreshSlotMask & (1u << prefIdx)) == 0u)
                        {
                            if (!renderSlots[prefIdx])
                            {
                                renderSlots[prefIdx] = std::make_unique<RenderSlot>();
                            }
                            if (!renderSlots[prefIdx]->inUse.load(std::memory_order_acquire))
                            {
                                slotIdx = prefIdx;
                                reservedFreshSlotMask |= (1u << prefIdx);
                            }
                        }
                    }
                    for (size_t i = 0; slotIdx == kMaxActiveRenderers && i < kMaxActiveRenderers; ++i)
                    {
                        if ((reservedFreshSlotMask & (1u << i)) != 0u)
                        {
                            continue;
                        }
                        if (!renderSlots[i])
                        {
                            renderSlots[i] = std::make_unique<RenderSlot>();
                        }
                        if (!renderSlots[i]->inUse.load(std::memory_order_acquire))
                        {
                            slotIdx = i;
                            reservedFreshSlotMask |= (1u << i);
                            break;
                        }
                    }
                }
                if (slotIdx == kMaxActiveRenderers) break;

                RenderSlot& slot = *renderSlots[slotIdx];
                bool const slotFreshStart = !slot.inUse.load(std::memory_order_acquire);
                if (slotFreshStart)
                {
                    for (size_t s = 0u; s < kMaxRenderSources; ++s)
                    {
                        slot.sources[s].active.store(false, std::memory_order_relaxed);
                        slot.sources[s].hasReceivedAudio.store(false, std::memory_order_relaxed);
                        slot.sources[s].dtxSleeping.store(false, std::memory_order_relaxed);
                        slot.sources[s].ring.Reset();
                        slot.sources[s].asrc.Reset(wired ? 10.0 : 22.0);
                        slot.sources[s].appliedResetEpoch = slot.sources[s].resetEpoch.load(std::memory_order_relaxed);
                    }
                }
                auto outStIt = stateCopy.outputDevices.find(outDesc.globalId);
                int const outVol = (outStIt != stateCopy.outputDevices.end()) ? outStIt->second.volume : 50;
                bool const outMuted = (outStIt != stateCopy.outputDevices.end()) ? outStIt->second.muted : false;
                auto const& outRoutedHosts = routedHostsByOutput[outDesc.globalId];
                bool const outRoutesLocal = std::find(outRoutedHosts.begin(), outRoutedHosts.end(), myHostId) != outRoutedHosts.end();

                // 槽位 0：本机 Loopback 音源（系统默认渲染端点永久禁用 sources[0]；非默认端点仅当 outRoutesLocal 时挂载）
                bool const isDefaultRenderSlot = (!defRenderUid.empty() && outDesc.platformUid == defRenderUid);
                bool slotHasAudibleSource = false;
                if ((isDefaultRenderSlot && !defaultPolicy.defaultSlotUsesLocalLoopback) || !outRoutesLocal)
                {
                    if (slot.sources[0].active.load(std::memory_order_relaxed))
                    {
                        slot.sources[0].hasReceivedAudio.store(false, std::memory_order_release);
                        slot.sources[0].dtxSleeping.store(false, std::memory_order_release);
                        slot.sources[0].resetEpoch.fetch_add(1u, std::memory_order_release);
                    }
                    slot.sources[0].sourceHostShortId.store(0u, std::memory_order_relaxed);
                    slot.sources[0].targetDigitalGain.store(0.0f, std::memory_order_relaxed);
                    slot.sources[0].active.store(false, std::memory_order_release);
                }
                else
                {
                    bool const wasSrc0Active = slot.sources[0].active.load(std::memory_order_relaxed);
                    bool const nowSrc0Active = (!localHostMuted && localHostVol > 0 && !outMuted);
                    auto const split = ComputeCascadeGainSplit(localHostVol, localHostMuted, outVol, outMuted, outDesc.gainMode);
                    slot.sources[0].sourceHostShortId.store(0u, std::memory_order_relaxed);
                    slot.sources[0].targetDigitalGain.store(split.digitalStreamMultiplier, std::memory_order_relaxed);
                    if (!wasSrc0Active && nowSrc0Active)
                    {
                        slot.sources[0].hasReceivedAudio.store(false, std::memory_order_release);
                        slot.sources[0].dtxSleeping.store(false, std::memory_order_release);
                        slot.sources[0].resetEpoch.fetch_add(1u, std::memory_order_release);
                    }
                    else if (wasSrc0Active && !nowSrc0Active)
                    {
                        slot.sources[0].hasReceivedAudio.store(false, std::memory_order_release);
                        slot.sources[0].dtxSleeping.store(false, std::memory_order_release);
                    }
                    slot.sources[0].active.store(nowSrc0Active, std::memory_order_release);
                    if (nowSrc0Active) slotHasAudibleSource = true;
                }

                // 槽位 1..7：严格仅挂载已接入该输出设备的对端主机（未接入该设备的远端绝不挂载）
                size_t remoteIdx = 1u;
                for (auto const& pid : outRoutedHosts)
                {
                    if (remoteIdx >= kMaxRenderSources) break;
                    if (pid == myHostId) continue;
                    auto shortIt = peerShortIds.find(pid);
                    if (shortIt == peerShortIds.end()) continue;
                    uint32_t const shortId = shortIt->second;

                    auto hIt = stateCopy.hostSources.find(pid);
                    int const hVol = (hIt != stateCopy.hostSources.end()) ? hIt->second.volume : 100;
                    bool const hMuted = (hIt != stateCopy.hostSources.end()) ? hIt->second.muted : false;
                    if (hMuted || hVol <= 0) continue;

                    auto const effectiveRemoteSlotGainMode =
                        (isDefaultRenderSlot
                            && !defaultPolicy.defaultSlotUsesLocalLoopback
                            && outDesc.gainMode == OutputGainControlMode::PureSoftwareDigital)
                        ? OutputGainControlMode::OsEndpointHardware
                        : outDesc.gainMode;
                    auto const split = ComputeCascadeGainSplit(hVol, hMuted, outVol, outMuted, effectiveRemoteSlotGainMode);
                    auto& rSrc = slot.sources[remoteIdx];
                    bool const wasActive = rSrc.active.load(std::memory_order_relaxed);
                    uint32_t const prevShortId = rSrc.sourceHostShortId.load(std::memory_order_relaxed);
                    bool const nowActive = (!hMuted && !outMuted);
                    bool const sourceChanged = (!wasActive && nowActive) || (prevShortId != shortId);
                    rSrc.sourceHostShortId.store(shortId, std::memory_order_relaxed);
                    rSrc.targetDigitalGain.store(split.digitalStreamMultiplier, std::memory_order_relaxed);
                    rSrc.targetLevelMs.store(wired ? 10.0f : 22.0f, std::memory_order_relaxed);
                    if (sourceChanged)
                    {
                        rSrc.hasReceivedAudio.store(false, std::memory_order_release);
                        rSrc.dtxSleeping.store(false, std::memory_order_release);
                        rSrc.resetEpoch.fetch_add(1u, std::memory_order_release);
                    }
                    else if (wasActive && !nowActive)
                    {
                        rSrc.hasReceivedAudio.store(false, std::memory_order_release);
                        rSrc.dtxSleeping.store(false, std::memory_order_release);
                    }
                    rSrc.active.store(nowActive, std::memory_order_release);
                    if (nowActive) slotHasAudibleSource = true;
                    ++remoteIdx;
                }
                for (size_t s = remoteIdx; s < kMaxRenderSources; ++s)
                {
                    if (slot.sources[s].active.load(std::memory_order_relaxed))
                    {
                        slot.sources[s].hasReceivedAudio.store(false, std::memory_order_release);
                        slot.sources[s].dtxSleeping.store(false, std::memory_order_release);
                        slot.sources[s].resetEpoch.fetch_add(1u, std::memory_order_release);
                    }
                    slot.sources[s].active.store(false, std::memory_order_release);
                    slot.sources[s].targetDigitalGain.store(0.0f, std::memory_order_relaxed);
                }

                slot.isLoudspeaker.store(IsLoudspeakerOutput(outDesc.kind), std::memory_order_relaxed);
                slot.isPersonalHeadphone.store(IsPersonalHeadphoneOutput(outDesc.kind), std::memory_order_relaxed);

                // Rust Sync v3 渲染端点注册、用户声学偏移与级联路由增益下发（防双重衰减）
                if (useRustBackend)
                {
                    uint32_t const rustSlot = kRustRenderSlotBase + static_cast<uint32_t>(slotIdx);
                    uint32_t const curHwLat = slot.rustRenderCtx.hwLatencyUs.load(std::memory_order_relaxed);
                    double userOffsetMs = 0.0;
                    if (auto uIt = userOffsetByUidCopy.find(outDesc.platformUid); uIt != userOffsetByUidCopy.end())
                    {
                        userOffsetMs = uIt->second;
                    }
                    if (EnsureRustRenderRegistered(slotIdx, outDesc.globalId, curHwLat, userOffsetMs))
                    {
                        bool const hwVolControlled = (outDesc.gainMode != OutputGainControlMode::PureSoftwareDigital)
                            || (isDefaultRenderSlot && !defaultPolicy.defaultSlotUsesLocalLoopback);
                        bool const slotUsesLocal = outRoutesLocal
                            && (!isDefaultRenderSlot || defaultPolicy.defaultSlotUsesLocalLoopback)
                            && !localHostMuted && localHostVol > 0 && !outMuted;
                        if (slotUsesLocal && rustSlot < 16u)
                        {
                            nextLocalRustSlotMask |= (1u << rustSlot);
                        }

                        bool rearmedChirpCal = false;
                        {
                            std::lock_guard<std::mutex> bridgeLock(rustBridgeMutex);
                            if (rustBridge.IsValid())
                            {
                                (void)rustBridge.SetRouteGain(
                                    myHostShortId,
                                    rustSlot,
                                    static_cast<uint8_t>(std::clamp(localHostVol, 0, 100)),
                                    !slotUsesLocal || localHostMuted,
                                    static_cast<uint8_t>(std::clamp(outVol, 0, 100)),
                                    outMuted,
                                    hwVolControlled);

                                for (auto const& [pid, shortId] : peerShortIds)
                                {
                                    bool const routedPeer = std::find(outRoutedHosts.begin(), outRoutedHosts.end(), pid) != outRoutedHosts.end();
                                    auto hIt = stateCopy.hostSources.find(pid);
                                    int const hVol = (hIt != stateCopy.hostSources.end()) ? hIt->second.volume : 100;
                                    bool const hMuted = (hIt != stateCopy.hostSources.end()) ? hIt->second.muted : false;
                                    (void)rustBridge.SetRouteGain(
                                        shortId,
                                        rustSlot,
                                        static_cast<uint8_t>(std::clamp(hVol, 0, 100)),
                                        !routedPeer || hMuted,
                                        static_cast<uint8_t>(std::clamp(outVol, 0, 100)),
                                        outMuted,
                                        hwVolControlled);
                                }

                                if (calibrating
                                    && !chirpCalTargetUidCopy.empty()
                                    && outDesc.platformUid == chirpCalTargetUidCopy
                                    && chirpCalTargetSlotCopy != rustSlot)
                                {
                                    rearmedChirpCal = (rustBridge.StartChirpCalibration(rustSlot) == MD_OK);
                                }
                            }
                        }
                        if (rearmedChirpCal)
                        {
                            chirpCalTargetSlotCopy = rustSlot;
                            std::lock_guard<std::mutex> stLock(stateMutex);
                            chirpCalibrationTargetSlot = rustSlot;
                        }
                    }
                }

                if (designatedAecSlot < 0 && IsLoudspeakerOutput(outDesc.kind) && slotHasAudibleSource)
                {
                    designatedAecSlot = static_cast<int>(slotIdx);
                }

                if (!slot.inUse.load(std::memory_order_acquire))
                {
                    pendingLaunches.push_back(PendingRenderLaunch{
                        slotIdx,
                        outDesc.platformUid,
                        btTarget.effectiveWasapiUid,
                        btTarget.isHfpFallback,
                        outDesc.globalId,
                        outDesc.kind
                    });
                }
            }

            // 先行以 release 语义发布 rustLocalRenderSlotMask（全部初始 SetRouteGain 已落盘），再拉起新建渲染线程
            rustLocalRenderSlotMask.store(
                useRustBackend ? nextLocalRustSlotMask : 0u,
                std::memory_order_release);

            for (auto& launch : pendingLaunches)
            {
                RenderSlot& slot = *renderSlots[launch.slotIdx];
                {
                    std::lock_guard<std::mutex> lock(stateMutex);
                    slot.platformUid = launch.platformUid;
                    slot.effectiveRenderUid = launch.effectiveRenderUid;
                    slot.globalId = launch.globalId;
                    slot.kind = launch.kind;
                }
                slot.isHfpFallback.store(launch.isHfpFallback, std::memory_order_relaxed);
                if (slot.stopEvent) ::ResetEvent(slot.stopEvent.Get());
                slot.voluntaryStop.store(false, std::memory_order_relaxed);
                slot.workerExited.store(false, std::memory_order_relaxed);
                slot.lastExitHr.store(0u, std::memory_order_relaxed);
                slot.startElapsedMs.store(nowMs, std::memory_order_relaxed);
                slot.stopRequested.store(false, std::memory_order_relaxed);
                slot.inUse.store(true, std::memory_order_release);
                slot.acceptingAudio.store(true, std::memory_order_release);
                size_t const launchIdx = launch.slotIdx;
                std::string effectiveUidCopy = std::move(launch.effectiveRenderUid);
                slot.worker = std::thread([this, launchIdx, effectiveUidCopy = std::move(effectiveUidCopy)]() {
                    RenderWorkerLoopWin32(launchIdx, effectiveUidCopy);
                });
            }
        }

        if (isSuperseded())
        {
            return;
        }

        if (designatedAecSlot >= 0)
        {
            aecRefRemoteGain.store(1.0f, std::memory_order_relaxed);
            aecRefRemoteHostShortId.store(0u, std::memory_order_relaxed);
            aecRefOwnerSlot.store(designatedAecSlot, std::memory_order_release);
        }
        else if (defaultPolicy.needLocalAecRefFromDefault)
        {
            // 单机默认外放开麦（无本地 RenderSlot）时，由 ProcessLoopbackCaptureLoopWin32 镜像写入单声道 AEC3 参考流
            aecRefRemoteGain.store(1.0f, std::memory_order_relaxed);
            aecRefRemoteHostShortId.store(0u, std::memory_order_relaxed);
            aecRefOwnerSlot.store(-3, std::memory_order_release);
        }
        else if (wantAec && needMicCapture)
        {
            // 跨机外放参考流（§5.2）：仅选择实际接入了远端外放扬声器的在线发声对端主机
            uint32_t chosenRefShortId = 0u;
            float bestRefGain = 0.0f;
            for (auto const& d : allCatalog)
            {
                if (d.isInput || d.hostId == myHostId || !d.isOnline || d.isSuspendedByDisconnect) continue;
                if (!IsLoudspeakerOutput(d.kind)) continue;
                auto oIt = stateCopy.outputDevices.find(d.globalId);
                if (oIt == stateCopy.outputDevices.end() || oIt->second.muted || oIt->second.volume <= 0) continue;
                float const spkRatio = static_cast<float>(std::clamp(oIt->second.volume, 0, 100)) / 100.0f;
                auto const routed = StateReducer::ResolveEffectiveRoutedHosts(stateCopy, d.globalId, onlineHostIds);
                for (auto const& hid : routed)
                {
                    if (hid == myHostId) continue;
                    auto shortIt = peerShortIds.find(hid);
                    if (shortIt == peerShortIds.end() || !isHostAudible(hid)) continue;
                    float hostRatio = 1.0f;
                    if (auto hIt = stateCopy.hostSources.find(hid); hIt != stateCopy.hostSources.end())
                    {
                        hostRatio = static_cast<float>(std::clamp(hIt->second.volume, 0, 100)) / 100.0f;
                    }
                    float const gain = std::clamp(hostRatio * spkRatio, 0.0f, 1.0f);
                    if (gain > bestRefGain)
                    {
                        bestRefGain = gain;
                        chosenRefShortId = shortIt->second;
                    }
                }
            }
            if (chosenRefShortId != 0u)
            {
                aecRefRemoteGain.store(bestRefGain, std::memory_order_relaxed);
                aecRefRemoteHostShortId.store(chosenRefShortId, std::memory_order_relaxed);
                aecRefOwnerSlot.store(-2, std::memory_order_release);
            }
            else
            {
                aecRefOwnerSlot.store(-1, std::memory_order_release);
                aecRefRemoteHostShortId.store(0u, std::memory_order_relaxed);
                aecRefRemoteGain.store(0.0f, std::memory_order_relaxed);
            }
        }
        else
        {
            aecRefOwnerSlot.store(-1, std::memory_order_release);
            aecRefRemoteHostShortId.store(0u, std::memory_order_relaxed);
            aecRefRemoteGain.store(0.0f, std::memory_order_relaxed);
        }

        // 3. 物理麦克风采集线程对账（接入指数退避与蓝牙 HFP 保护窗通知）
        if (needMicCapture)
        {
            if (!micThread.joinable() || activeMicPlatformUid != desiredLocalMicUid)
            {
                std::string const bkey = "mic::" + desiredLocalMicUid;
                if (micThread.joinable() && activeMicPlatformUid != desiredLocalMicUid)
                {
                    std::string const prevMicUid = activeMicPlatformUid;
                    StopMicWorker();
                    std::lock_guard<std::mutex> lock(stateMutex);
                    btHeadsetGroups.NotifyMicCaptureStopped(prevMicUid, nowMs);
                }
                if (!micThread.joinable())
                {
                    if (backoffTracker.CanAttempt(bkey, nowMs))
                    {
                        if (micStopEvent) ::ResetEvent(micStopEvent.Get());
                        activeMicPlatformUid = desiredLocalMicUid;
                        micVoluntaryStop.store(false, std::memory_order_relaxed);
                        micExited.store(false, std::memory_order_relaxed);
                        micLastHr.store(0u, std::memory_order_relaxed);
                        micStartMs.store(nowMs, std::memory_order_relaxed);
                        micStop.store(false, std::memory_order_relaxed);
                        std::string micUidCopy = desiredLocalMicUid;
                        micThread = std::thread([this, micUidCopy = std::move(micUidCopy)]() {
                            MicCaptureLoopWin32(micUidCopy);
                        });
                    }
                    else
                    {
                        activeBackoffKeys.push_back(bkey);
                    }
                }
            }
        }
        else
        {
            std::string const prevMicUid = activeMicPlatformUid;
            StopMicWorker();
            if (!prevMicUid.empty())
            {
                std::lock_guard<std::mutex> lock(stateMutex);
                btHeadsetGroups.NotifyMicCaptureStopped(prevMicUid, nowMs);
            }
        }

        if (isSuperseded())
        {
            return;
        }

        // 4. 虚拟麦渲染线程对账（接入指数退避）
        if (needVirtualMicRender)
        {
            if (!virtualMicThread.joinable())
            {
                std::string const bkey = "virtualMic::" + vMicRenderUid;
                if (backoffTracker.CanAttempt(bkey, nowMs))
                {
                    if (virtualMicStopEvent) ::ResetEvent(virtualMicStopEvent.Get());
                    activeVirtualMicPlatformUid = vMicRenderUid;
                    virtualMicVoluntaryStop.store(false, std::memory_order_relaxed);
                    virtualMicExited.store(false, std::memory_order_relaxed);
                    virtualMicLastHr.store(0u, std::memory_order_relaxed);
                    virtualMicStartMs.store(nowMs, std::memory_order_relaxed);
                    virtualMicStop.store(false, std::memory_order_relaxed);
                    std::string vUidCopy = vMicRenderUid;
                    virtualMicThread = std::thread([this, vUidCopy = std::move(vUidCopy)]() {
                        VirtualMicRenderLoopWin32(vUidCopy);
                    });
                }
                else
                {
                    activeBackoffKeys.push_back(bkey);
                }
            }
        }
        else
        {
            StopVirtualMicWorker();
        }

        // 5. 系统默认渲染端点唯一权威静音状态机 + 非本进程音频会话临时抑制状态机
        EvaluateThreeLevelSilenceWin32(
            defaultPolicy.shouldSilenceDefault,
            defaultPolicy.armLoopbackProbe,
            effectiveDefaultHwVol);
        EvaluateDefaultSessionSuppressionWin32(defaultPolicy.shouldSuppressNonSelfDefaultSessions);

        // 5.5 路由拓扑变更 1 行摘要（change-only）
        {
            std::string slotsStr;
            {
                std::lock_guard<std::mutex> lock(stateMutex);
                for (size_t i = 0; i < kMaxActiveRenderers; ++i)
                {
                    if (renderSlots[i] && renderSlots[i]->inUse.load(std::memory_order_acquire))
                    {
                        if (!slotsStr.empty()) slotsStr.push_back(',');
                        slotsStr.append(renderSlots[i]->platformUid);
                    }
                }
            }
            std::string summary = "routing changed: mode=";
            summary.append(bypass ? "bypass" : "managed");
            summary.append(" silenceLv=");
            summary.append(std::to_string(silenceLevel.load(std::memory_order_acquire)));
            summary.append(" loopback=");
            summary.append(loopbackThread.joinable() ? "1" : "0");
            summary.append(" renderSlots=[");
            summary.append(slotsStr);
            summary.append("] mic=");
            summary.append(activeMicPlatformUid.empty() ? "none" : activeMicPlatformUid);
            summary.append(" vmic=");
            summary.append(activeVirtualMicPlatformUid.empty() ? "none" : activeVirtualMicPlatformUid);
            summary.append(" peers=");
            summary.append(std::to_string(peerShortIds.size()));
            if (routingSummaryDedup.ShouldEmit(summary))
            {
                LogAudioInfo(summary);
            }
        }

        // 5.6 刷新本机活跃输出最大量化硬件延迟（渲染槽启停后及时同步 0x45 给对端）
        RefreshLocalMaxActiveHwLatencyNonRt();

        // 6. 直通空闲时释放环形缓冲与 AEC3 内存
        if (bypass && !needMicCapture && !needVirtualMicRender)
        {
            ReleaseIdleRingsIfPossible();
        }
    }

    void AudioMixerEngine::Impl::ControlMonitorLoopWin32()
    {
        ScopedComInit com;
        if (!com.Ok())
        {
            LogAudioError("[Audio] ControlMonitorLoopWin32 failed to initialize COM MTA.");
            return;
        }

        // 首轮异步冷启动流程（全在常驻 MTA 控制线程内完成，零阻塞 Tray 线程）：
        // 1. 检查并恢复上次崩溃残留的 Level-3 默认播放设备接管、系统默认扬声器静音与非本进程会话静音
        PerformCrashRecoveryDefaultRenderRestoreWin32();
        PerformCrashRecoveryMuteRestoreWin32();
        PerformCrashRecoverySessionMuteRestoreWin32();

        // 2. 在本 MTA 套间内创建 MMDeviceEnumerator 并注册热插拔监听器
        if (SUCCEEDED(::CoCreateInstance(
                __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(monitorEnumerator.Put())))
            && monitorEnumerator)
        {
            notifyClient = new DeviceNotifyBridge(this);
            if (FAILED(monitorEnumerator->RegisterEndpointNotificationCallback(notifyClient)))
            {
                notifyClient->Release();
                notifyClient = nullptr;
            }
        }

        // 3. 首次全量目录枚举 + 绑定端点音量监听 + 首轮工作线程对账
        if (!controlStop.load(std::memory_order_acquire) && running.load(std::memory_order_acquire))
        {
            RefreshLocalCatalogWin32(true);
            uint64_t const initGen = routingCoordinator.ConsumePendingGeneration().value_or(routingCoordinator.LatestGeneration());
            ReconcileWorkersWin32(initGen);
            DrainPendingHardwareVolumesWin32();
        }

        uint64_t lastDiagEmitMs = SteadyNowMs();
        uint64_t lastTelemetryEmitMs = lastDiagEmitMs;
        uint64_t lastSessionSuppressSweepMs = lastDiagEmitMs;
        uint64_t lastReportedAuthDrops = 0u;
        uint64_t lastReportedNonAuthDrops = 0u;
        uint64_t lastReportedUnknownPeerDrops = 0u;
        uint64_t lastReportedTxSendErrors = 0u;
        uint64_t lastReportedTxUnresolvedDrops = 0u;
        while (!controlStop.load(std::memory_order_acquire) && running.load(std::memory_order_acquire))
        {
            uint64_t const loopNowMs = SteadyNowMs();
            DWORD waitMs = loopbackProbe.IsActive() ? 20u : 250u;
            {
                std::optional<uint64_t> a2dpDelay;
                {
                    std::lock_guard<std::mutex> lock(stateMutex);
                    a2dpDelay = btHeadsetGroups.NextA2dpRecheckDelayMs(loopNowMs);
                }
                if (a2dpDelay.has_value())
                {
                    DWORD const clampedA2dp = static_cast<DWORD>(std::clamp<uint64_t>(*a2dpDelay, 0u, 250u));
                    if (clampedA2dp < waitMs)
                    {
                        waitMs = clampedA2dp;
                    }
                }
            }
            if (!activeBackoffKeys.empty())
            {
                if (auto const rem = backoffTracker.MinRemainingCooldownMs(activeBackoffKeys, loopNowMs))
                {
                    DWORD const clampedRem = static_cast<DWORD>(std::clamp<uint64_t>(*rem + 10u, 10u, 250u));
                    if (clampedRem < waitMs)
                    {
                        waitMs = clampedRem;
                    }
                }
                else
                {
                    // 已有退避冷却刚刚到期，立即无等待进入重协调
                    waitMs = 0u;
                }
            }

            if (waitMs > 0u)
            {
                if (controlWakeEvent)
                {
                    ::WaitForSingleObject(controlWakeEvent.Get(), waitMs);
                }
                else
                {
                    ::Sleep(waitMs);
                }
            }

            if (controlStop.load(std::memory_order_acquire) || !running.load(std::memory_order_acquire))
            {
                break;
            }

            // 1. 系统唤醒重置全部退避计数与节流桶
            if (wakeResetPending.exchange(false, std::memory_order_acq_rel))
            {
                backoffTracker.ResetAll();
                logThrottler.ResetAll();
                transientDegradedOutputs.clear();
                activeBackoffKeys.clear();
                LogAudioInfo("[Audio] system wake detected; cleared failure backoff and refreshing audio catalog.");
            }

            // 2. 处理用户显式解静音触发的单端点退避重置
            {
                std::vector<std::string> resetKeys;
                {
                    std::lock_guard<std::mutex> lock(stateMutex);
                    resetKeys.swap(pendingBackoffResetKeys);
                }
                for (auto const& k : resetKeys)
                {
                    backoffTracker.Reset(k);
                    logThrottler.ResetKey(k);
                    if (k.rfind("render::", 0u) == 0u)
                    {
                        transientDegradedOutputs.erase(k.substr(8u));
                    }
                }
            }

            // 3. 消费防社死紧急静音保护请求（由 Tray 线程或 IMMNotificationClient 异步派发）
            if (antiEmbarrassmentGuardPending.exchange(false, std::memory_order_acq_rel))
            {
                EngageAntiEmbarrassmentMuteGuardWin32();
            }

            // 4. 收割所有已退出的 WASAPI 工作线程并记录退避/节流日志
            bool const anyReaped = ReapExitedWorkersWin32();

            // 5. 消费设备热插拔重枚举请求
            bool const catalogRefreshed = catalogRefreshPending.exchange(false, std::memory_order_acq_rel);
            if (catalogRefreshed)
            {
                RefreshLocalCatalogWin32(true);
            }

            // 6. 检查退避冷却是否到期、蓝牙 A2DP 恢复重检与 Chirp 标定安全超时，并消费最新路由世代对账
            uint64_t const nowMs = SteadyNowMs();
            ProbeBluetoothA2dpRecoveryWin32(nowMs);
            if (chirpCalibrationActive.load(std::memory_order_acquire))
            {
                uint64_t calStartMs = 0u;
                {
                    std::lock_guard<std::mutex> lock(stateMutex);
                    calStartMs = chirpCalibrationStartedAtMs;
                }
                if (calStartMs > 0u && nowMs >= calStartMs && (nowMs - calStartMs) >= 15000u)
                {
                    chirpCalibrationActive.store(false, std::memory_order_release);
                    calibrationOnlyMic.store(false, std::memory_order_release);
                    {
                        std::lock_guard<std::mutex> lock(stateMutex);
                        chirpCalibrationTargetUid.clear();
                        chirpCalibrationTargetSlot = RustAudioSyncBridge::kInvalidEndpointSlot;
                        chirpCalibrationStartedAtMs = 0u;
                    }
                    (void)routingCoordinator.SubmitRoutingUpdate();
                    LogAudioWarn("[Audio] Chirp calibration timed out after 15s; releasing borrowed mic and restoring routing.");
                }
            }
            bool backoffDue = false;
            for (auto const& k : activeBackoffKeys)
            {
                if (backoffTracker.CanAttempt(k, nowMs))
                {
                    backoffDue = true;
                    break;
                }
            }
            auto const pendingGen = routingCoordinator.ConsumePendingGeneration();
            bool const needReconcile = pendingGen.has_value() || catalogRefreshed || anyReaped || backoffDue;
            if (!needReconcile)
            {
                // 纯音量拖拽无拓扑/静音态切换：优先 <2ms 直接冲刷硬件音量，绝不排在重对账后；
                // 若存在路由切换（如从一级静音切到 Mac 播音），必须先由 ReconcileWorkersWin32 解除一级静音后再写音量，防止未静音写请求被丢弃！
                DrainPendingHardwareVolumesWin32();
            }
            else
            {
                ReconcileWorkersWin32(pendingGen.value_or(routingCoordinator.LatestGeneration()));
                DrainPendingHardwareVolumesWin32();
            }

            // 7.5 消费新会话到达通知或 1500ms 轻扫兜底（抑制新打开的非本进程应用 / 恢复重新打开的历史会话）
            {
                bool const sessionRescan = sessionSuppressRescanPending.exchange(false, std::memory_order_acq_rel);
                bool const sessionSweepDue = (nowMs >= lastSessionSuppressSweepMs)
                    && ((nowMs - lastSessionSuppressSweepMs) >= 1500u);
                if ((sessionSuppressActive || !pendingRestoreSessions.empty())
                    && (sessionRescan || catalogRefreshed || sessionSweepDue))
                {
                    std::lock_guard<std::mutex> lifecycleLock(workerLifecycleMutex);
                    if (sessionSuppressActive)
                    {
                        ScanAndSuppressDefaultSessionsWin32();
                    }
                    if (!pendingRestoreSessions.empty())
                    {
                        ProcessPendingSessionRestoresWin32();
                        if (!pendingRestoreSessions.empty() && !sessionSuppressActive && sessionNotifyBridge == nullptr)
                        {
                            std::string defUidCopy;
                            {
                                std::lock_guard<std::mutex> lock(stateMutex);
                                defUidCopy = defaultRenderPlatformUid;
                            }
                            if (!defUidCopy.empty() && monitorEnumerator)
                            {
                                (void)AttachSessionNotificationBridgeWin32(monitorEnumerator.Get(), defUidCopy);
                            }
                        }
                    }
                    lastSessionSuppressSweepMs = nowMs;
                }
            }

            // 8. 推进 60ms 第一级静音探针（含 loopback 异步激活并观测到非零信号后的延迟启动）
            {
                std::lock_guard<std::mutex> lifecycleLock(workerLifecycleMutex);
                bool const readyToArmProbe = level1WantLoopbackProbe
                    && loopbackCaptureRunning.load(std::memory_order_acquire)
                    && (recentLoopbackPeak.load(std::memory_order_relaxed) > LoopbackMuteSurvivabilityProbe::kPreMuteSignalThreshold);
                if (level1MuteEngaged && (loopbackProbe.IsActive() || readyToArmProbe))
                {
                    EvaluateThreeLevelSilenceWin32(true, true, 50);
                }
            }

            // 8.5 本机活跃输出最大量化硬件延迟变更通知（释放全部内部锁后触发 AppState 重发 0x45）
            if (localActiveHwLatencyChangedPending.exchange(false, std::memory_order_acq_rel))
            {
                uint32_t const quantizedHwUs = cachedMaxActiveOutputHwLatencyUs.load(std::memory_order_acquire);
                std::function<void(uint32_t)> latCb;
                {
                    std::lock_guard<std::mutex> lock(stateMutex);
                    latCb = callbacks.onLocalActiveHwLatencyChanged;
                }
                if (latCb)
                {
                    latCb(quantizedHwUs);
                }
            }

            // 9. 活跃流期间每 5000ms 上报一次诊断遥测
            if (!directHardwareBypass.load(std::memory_order_relaxed)
                && (nowMs - lastDiagEmitMs) >= kDiagnosticIntervalMs)
            {
                lastDiagEmitMs = nowMs;
                RefreshRustTelemetryNonRt();
                AudioDiagnosticStatsPacket diag{};
                std::function<void(AudioDiagnosticStatsPacket const&)> cb;
                {
                    std::lock_guard<std::mutex> lock(stateMutex);
                    diag.hostId = localHostId;
                    cb = callbacks.onDiagnosticsUpdated;
                }
                diag.jitterMs = diagJitterMs.load(std::memory_order_relaxed);
                diag.packetLossPermille = diagPacketLossPermille.load(std::memory_order_relaxed);
                diag.asrcRatioPpm = diagAsrcRatioPpm.load(std::memory_order_relaxed);
                diag.ringLevelMs = diagRingLevelMs.load(std::memory_order_relaxed);
                diag.aecDelayMs = diagAecDelayMs.load(std::memory_order_relaxed);
                diag.aecErleDb = diagAecErleDb.load(std::memory_order_relaxed);
                diag.activeMicLevelPermille = activeMicLevelPermille.load(std::memory_order_relaxed);
                if (cb)
                {
                    cb(diag);
                }
            }

            // 10. 媒体流首包里程碑（系统音与麦克风各自独立记录一次）与 UDP 丢包节流告警（15s 窗口）
            if (!firstSysTxLogged.load(std::memory_order_relaxed)
                && firstSysTxCaptured.load(std::memory_order_acquire))
            {
                firstSysTxLogged.store(true, std::memory_order_release);
                uint16_t const bytes = firstSysTxBytes.load(std::memory_order_relaxed);
                std::string targetDesc;
                {
                    std::lock_guard<std::mutex> lock(stateMutex);
                    targetDesc = firstSysTxTarget;
                }
                LogAudioInfo("[Audio] udp first TX streamKind="
                    + std::to_string(static_cast<uint8_t>(AudioStreamKind::HostSystemAudio))
                    + " bytes=" + std::to_string(bytes)
                    + " localPort=" + std::to_string(boundUdpPort.load(std::memory_order_relaxed))
                    + (targetDesc.empty() ? std::string() : (" target=(" + targetDesc + ")")));
            }
            if (!firstMicTxLogged.load(std::memory_order_relaxed)
                && firstMicTxCaptured.load(std::memory_order_acquire))
            {
                firstMicTxLogged.store(true, std::memory_order_release);
                uint16_t const bytes = firstMicTxBytes.load(std::memory_order_relaxed);
                std::string targetDesc;
                {
                    std::lock_guard<std::mutex> lock(stateMutex);
                    targetDesc = firstMicTxTarget;
                }
                LogAudioInfo("[Audio] udp first TX streamKind="
                    + std::to_string(static_cast<uint8_t>(AudioStreamKind::GlobalActiveMic))
                    + " bytes=" + std::to_string(bytes)
                    + " localPort=" + std::to_string(boundUdpPort.load(std::memory_order_relaxed))
                    + (targetDesc.empty() ? std::string() : (" target=(" + targetDesc + ")")));
            }
            if (!firstSysRxLogged.load(std::memory_order_relaxed)
                && firstSysRxCaptured.load(std::memory_order_acquire))
            {
                firstSysRxLogged.store(true, std::memory_order_release);
                uint32_t const shortId = firstSysRxPeerShortId.load(std::memory_order_relaxed);
                uint16_t const bytes = firstSysRxBytes.load(std::memory_order_relaxed);
                char idBuf[16]{};
                std::snprintf(idBuf, sizeof(idBuf), "0x%08X", static_cast<unsigned int>(shortId));
                LogAudioInfo(std::string("[Audio] udp first RX peerShortId=") + idBuf
                    + " streamKind=" + std::to_string(static_cast<uint8_t>(AudioStreamKind::HostSystemAudio))
                    + " bytes=" + std::to_string(bytes));
            }
            if (!firstMicRxLogged.load(std::memory_order_relaxed)
                && firstMicRxCaptured.load(std::memory_order_acquire))
            {
                firstMicRxLogged.store(true, std::memory_order_release);
                uint32_t const shortId = firstMicRxPeerShortId.load(std::memory_order_relaxed);
                uint16_t const bytes = firstMicRxBytes.load(std::memory_order_relaxed);
                char idBuf[16]{};
                std::snprintf(idBuf, sizeof(idBuf), "0x%08X", static_cast<unsigned int>(shortId));
                LogAudioInfo(std::string("[Audio] udp first RX peerShortId=") + idBuf
                    + " streamKind=" + std::to_string(static_cast<uint8_t>(AudioStreamKind::GlobalActiveMic))
                    + " bytes=" + std::to_string(bytes));
            }
            {
                uint64_t const curAuthDrops = diagRxAuthDrops.load(std::memory_order_acquire);
                if (curAuthDrops > lastReportedAuthDrops)
                {
                    lastReportedAuthDrops = curAuthDrops;
                    uint32_t const shortId = lastAuthDropPeerShortId.load(std::memory_order_relaxed);
                    char idBuf[16]{};
                    std::snprintf(idBuf, sizeof(idBuf), "0x%08X", static_cast<unsigned int>(shortId));
                    auto const dec = logThrottler.ShouldLog("udp_drop::auth_failed", idBuf, nowMs);
                    if (dec.shouldEmit)
                    {
                        std::string msg = std::string("[Audio] udp drop reason=auth_failed peerShortId=")
                            + idBuf + " total=" + std::to_string(curAuthDrops);
                        if (dec.suppressedCount > 0u)
                        {
                            msg.append(" suppressed=");
                            msg.append(std::to_string(dec.suppressedCount));
                        }
                        LogAudioWarn(msg);
                    }
                }

                uint64_t const curNonAuthDrops = diagRxNonAuthDrops.load(std::memory_order_acquire);
                if (curNonAuthDrops > lastReportedNonAuthDrops)
                {
                    lastReportedNonAuthDrops = curNonAuthDrops;
                    uint32_t const shortId = lastNonAuthDropPeerShortId.load(std::memory_order_relaxed);
                    int const dropStatus = lastNonAuthDropStatus.load(std::memory_order_relaxed);
                    char peerHex[16]{};
                    std::snprintf(peerHex, sizeof(peerHex), "0x%08X", static_cast<unsigned int>(shortId));
                    char const* reasonTag = (dropStatus == -2) ? "malformed_frame" : "invalid_frame";
                    std::string const keyTag = std::string(peerHex) + ":" + std::to_string(dropStatus);
                    auto const dec = logThrottler.ShouldLog(std::string("udp_drop::") + reasonTag, keyTag, nowMs);
                    if (dec.shouldEmit)
                    {
                        std::string msg = std::string("[Audio] udp drop reason=") + reasonTag
                            + " status=" + std::to_string(dropStatus)
                            + " peerShortId=" + peerHex
                            + " total=" + std::to_string(curNonAuthDrops);
                        if (dec.suppressedCount > 0u)
                        {
                            msg.append(" suppressed=");
                            msg.append(std::to_string(dec.suppressedCount));
                        }
                        LogAudioWarn(msg);
                    }
                }

                uint64_t const curUnknownDrops = diagRxUnknownPeerDrops.load(std::memory_order_acquire);
                if (curUnknownDrops > lastReportedUnknownPeerDrops)
                {
                    lastReportedUnknownPeerDrops = curUnknownDrops;
                    uint32_t const shortId = lastUnknownPeerDropShortId.load(std::memory_order_relaxed);
                    char idBuf[16]{};
                    std::snprintf(idBuf, sizeof(idBuf), "0x%08X", static_cast<unsigned int>(shortId));
                    auto const dec = logThrottler.ShouldLog("udp_drop::unknown_peer", idBuf, nowMs);
                    if (dec.shouldEmit)
                    {
                        std::string msg = std::string("[Audio] udp drop reason=unknown_peer peerShortId=")
                            + idBuf + " total=" + std::to_string(curUnknownDrops);
                        if (dec.suppressedCount > 0u)
                        {
                            msg.append(" suppressed=");
                            msg.append(std::to_string(dec.suppressedCount));
                        }
                        LogAudioWarn(msg);
                    }
                    std::function<void(uint32_t)> unknownCb;
                    {
                        std::lock_guard<std::mutex> lock(stateMutex);
                        unknownCb = callbacks.onUnknownPeerUdpPacket;
                    }
                    if (unknownCb)
                    {
                        unknownCb(shortId);
                    }
                }

                uint64_t const curTxSendErrors = diagTxSendErrors.load(std::memory_order_acquire);
                if (curTxSendErrors > lastReportedTxSendErrors)
                {
                    lastReportedTxSendErrors = curTxSendErrors;
                    int const wsaErr = lastTxSendWsaError.load(std::memory_order_relaxed);
                    std::string const errTag = std::to_string(wsaErr);
                    auto const dec = logThrottler.ShouldLog("udp_tx::send_error", errTag, nowMs);
                    if (dec.shouldEmit)
                    {
                        std::string msg = "[Audio] udp sendto failed wsaErr=" + errTag
                            + " total=" + std::to_string(curTxSendErrors);
                        if (dec.suppressedCount > 0u)
                        {
                            msg.append(" suppressed=");
                            msg.append(std::to_string(dec.suppressedCount));
                        }
                        LogAudioWarn(msg);
                    }
                }

                uint64_t const curTxUnresolved = diagTxUnresolvedDrops.load(std::memory_order_acquire);
                if (curTxUnresolved > lastReportedTxUnresolvedDrops)
                {
                    lastReportedTxUnresolvedDrops = curTxUnresolved;
                    auto const dec = logThrottler.ShouldLog("udp_tx::unresolved", "unresolved", nowMs);
                    if (dec.shouldEmit)
                    {
                        std::string msg = "[Audio] udp sendto failed reason=unresolved_peer_addr total="
                            + std::to_string(curTxUnresolved);
                        if (dec.suppressedCount > 0u)
                        {
                            msg.append(" suppressed=");
                            msg.append(std::to_string(dec.suppressedCount));
                        }
                        LogAudioWarn(msg);
                    }
                }
            }

            // 11. 活跃期每 30000ms 输出 1 行运行态遥测心跳（空闲返回 nullopt 零噪音）
            if (nowMs >= lastTelemetryEmitMs && (nowMs - lastTelemetryEmitMs) >= kTelemetryHeartbeatIntervalMs)
            {
                lastTelemetryEmitMs = nowMs;
                AudioTelemetrySnapshot const snap = BuildTelemetrySnapshotNonRt();
                if (auto line = telemetryFormatter.FormatIfActive(snap))
                {
                    LogAudioInfo(*line);
                }
            }
        }

        // 退出主循环后的第一件事：<= 50ms 优先恢复系统默认扬声器静音与清理注册表恢复项
        RestoreAllLocalSilenceWin32();
        silenceRestoredOnShutdown.store(true, std::memory_order_release);

        // 随后在同 MTA 套间内安全注销全部 COM 回调并释放枚举器
        DetachAllEndpointVolumeCallbacksWin32();
        if (notifyClient != nullptr)
        {
            notifyClient->Detach();
            if (monitorEnumerator)
            {
                (void)monitorEnumerator->UnregisterEndpointNotificationCallback(notifyClient);
            }
            notifyClient->Release();
            notifyClient = nullptr;
        }
        monitorEnumerator.Reset();
    }

#endif // _WIN32

    // =========================================================================
    // AudioMixerEngine 公有协调器方法实现（双端统一 ABI）
    // =========================================================================

    AudioMixerEngine::AudioMixerEngine()
        : m_impl(std::make_unique<Impl>())
    {
    }

    AudioMixerEngine::~AudioMixerEngine()
    {
        Stop();
        if (m_leakImplOnShutdownTimeout)
        {
            (void)m_impl.release();
        }
    }

    bool AudioMixerEngine::Start(
        std::string const& localHostId,
        std::string const& localHostShortName,
        EngineCallbacks callbacks)
    {
        if (!m_impl) return false;
        if (m_impl->running.load(std::memory_order_acquire))
        {
            Stop();
        }

        {
            std::lock_guard<std::mutex> lock(m_impl->stateMutex);
            m_impl->localHostId = localHostId;
            m_impl->localHostShortName = localHostShortName;
            m_impl->localHostShortId = DeriveHostShortId(localHostId);
            m_impl->callbacks = std::move(callbacks);
            m_impl->localCatalog = AudioCatalogSyncPacket{};
            m_impl->localCatalog.hostId = localHostId;
            m_impl->catalogRev = 0u;
            m_impl->pendingBackoffResetKeys.clear();
            m_impl->lastDesiredOutputMutedByGlobalId.clear();
            m_impl->peerProbeSchedules.clear();
            m_impl->UpdateNextProbeServiceMsLocked();
        }
        m_impl->firstProbeTxLogged.store(false, std::memory_order_relaxed);
        m_impl->lastProbeTxLogMs.store(0u, std::memory_order_relaxed);
        m_impl->cachedMaxActiveOutputHwLatencyUs.store(0u, std::memory_order_release);
        m_impl->localActiveHwLatencyChangedPending.store(false, std::memory_order_release);
        m_impl->syncGroupBudgetDedup.Reset();

        m_impl->routingCoordinator.ResetGenerations();
        m_impl->routingCoordinator.ClearAllHardwareStates();
        m_impl->diagTxPackets.store(0u, std::memory_order_relaxed);
        m_impl->diagRxPackets.store(0u, std::memory_order_relaxed);
        m_impl->diagTxMicPackets.store(0u, std::memory_order_relaxed);
        m_impl->diagRxMicPackets.store(0u, std::memory_order_relaxed);
        m_impl->diagVirtualMicNonZeroFrames.store(0u, std::memory_order_relaxed);
        m_impl->remoteMicHasReceivedAudio.store(false, std::memory_order_relaxed);
        m_impl->remoteMicDtxSleeping.store(false, std::memory_order_relaxed);
        m_impl->virtualMicResetEpoch.store(0u, std::memory_order_relaxed);
        m_impl->lastVirtualMicActiveId.clear();
        m_impl->lastVirtualMicWasLocal = false;
        m_impl->diagTxDtxHeartbeats.store(0u, std::memory_order_relaxed);
        m_impl->diagTxSendErrors.store(0u, std::memory_order_relaxed);
        m_impl->lastTxSendWsaError.store(0, std::memory_order_relaxed);
        m_impl->diagTxUnresolvedDrops.store(0u, std::memory_order_relaxed);
        m_impl->level1ProbeVerifiedUid.clear();
        m_impl->level1WantLoopbackProbe = false;
        m_impl->loopbackCaptureRunning.store(false, std::memory_order_relaxed);
        m_impl->recentLoopbackPeak.store(0.0f, std::memory_order_relaxed);
        m_impl->defaultOutputSoftwareLocalGain.store(false, std::memory_order_relaxed);
        m_impl->diagRxAuthDrops.store(0u, std::memory_order_relaxed);
        m_impl->diagRxNonAuthDrops.store(0u, std::memory_order_relaxed);
        m_impl->diagRxUnknownPeerDrops.store(0u, std::memory_order_relaxed);
        m_impl->diagPlcFrames.store(0u, std::memory_order_relaxed);
        m_impl->diagLateDrops.store(0u, std::memory_order_relaxed);
        m_impl->diagSyncErrorUs.store(0, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> bridgeLock(m_impl->rustBridgeMutex);
            m_impl->lastRustPlcFrames = 0u;
            m_impl->lastRustLateDrops = 0u;
        }
        m_impl->diagLoopbackCallbacks.store(0u, std::memory_order_relaxed);
        m_impl->diagLoopbackNonZeroCallbacks.store(0u, std::memory_order_relaxed);
        m_impl->diagRenderUnderruns.store(0u, std::memory_order_relaxed);
        m_impl->lastAuthDropPeerShortId.store(0u, std::memory_order_relaxed);
        m_impl->lastNonAuthDropPeerShortId.store(0u, std::memory_order_relaxed);
        m_impl->lastNonAuthDropStatus.store(0, std::memory_order_relaxed);
        m_impl->lastUnknownPeerDropShortId.store(0u, std::memory_order_relaxed);
        m_impl->firstSysTxCaptured.store(false, std::memory_order_relaxed);
        m_impl->firstSysTxLogged.store(false, std::memory_order_relaxed);
        m_impl->firstSysTxBytes.store(0u, std::memory_order_relaxed);
        m_impl->firstMicTxCaptured.store(false, std::memory_order_relaxed);
        m_impl->firstMicTxLogged.store(false, std::memory_order_relaxed);
        m_impl->firstMicTxBytes.store(0u, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lock(m_impl->stateMutex);
            m_impl->firstSysTxTarget.clear();
            m_impl->firstMicTxTarget.clear();
        }
        m_impl->firstSysRxCaptured.store(false, std::memory_order_relaxed);
        m_impl->firstSysRxLogged.store(false, std::memory_order_relaxed);
        m_impl->firstSysRxPeerShortId.store(0u, std::memory_order_relaxed);
        m_impl->firstSysRxBytes.store(0u, std::memory_order_relaxed);
        m_impl->firstMicRxCaptured.store(false, std::memory_order_relaxed);
        m_impl->firstMicRxLogged.store(false, std::memory_order_relaxed);
        m_impl->firstMicRxPeerShortId.store(0u, std::memory_order_relaxed);
        m_impl->firstMicRxBytes.store(0u, std::memory_order_relaxed);
        m_impl->routingSummaryDedup.Reset();
        m_impl->telemetryFormatter.Reset();
        m_impl->antiEmbarrassmentGuardPending.store(false, std::memory_order_relaxed);
        m_impl->wakeResetPending.store(false, std::memory_order_relaxed);
        m_impl->silenceRestoredOnShutdown.store(false, std::memory_order_relaxed);
        m_impl->rustSysCaptureReady.store(false, std::memory_order_relaxed);
        m_impl->rustMicCaptureReady.store(false, std::memory_order_relaxed);
        m_impl->rustLocalRenderSlotMask.store(0u, std::memory_order_relaxed);
        m_impl->chirpCalibrationActive.store(false, std::memory_order_relaxed);
        m_impl->calibrationOnlyMic.store(false, std::memory_order_relaxed);
        m_impl->activeMicLevelPermille.store(0u, std::memory_order_relaxed);
        m_impl->level3VirtualBusUnavailableHint.store(false, std::memory_order_relaxed);
        m_impl->hasVirtualMicSink.store(false, std::memory_order_relaxed);
        m_impl->chirpCalTsRing.Reset();
        m_impl->lastReportedSysCaptureLatencyUs = 0u;
        {
            std::lock_guard<std::mutex> lock(m_impl->stateMutex);
            m_impl->chirpCalibrationTargetUid.clear();
            m_impl->chirpCalibrationTargetSlot = RustAudioSyncBridge::kInvalidEndpointSlot;
            m_impl->chirpCalibrationStartedAtMs = 0u;
            m_impl->btHeadsetGroups.Clear();
            m_impl->virtualRenderCandidates.clear();
            m_impl->level3BusEngaged.store(false, std::memory_order_release);
            m_impl->savedUserDefaultRenderUid.clear();
            m_impl->level3ActiveVirtualDefaultUid.clear();
            m_impl->activeLoopbackTargetUid.clear();
        }
        m_impl->running.store(true, std::memory_order_release);

#ifdef _WIN32
        // 1. 初始化全套可中断事件句柄（零 COM 调用，Tray 线程微秒级返回）
        m_impl->controlWakeEvent.Reset(::CreateEventW(nullptr, FALSE, FALSE, nullptr));
        m_impl->loopbackStopEvent.Reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
        m_impl->micStopEvent.Reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
        m_impl->virtualMicStopEvent.Reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
        m_impl->udpStopEvent.Reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
        m_impl->catalogRefreshPending.store(false, std::memory_order_relaxed);
        m_impl->sessionSuppressRescanPending.store(false, std::memory_order_relaxed);

        // 2. 启动双栈 UDP 49530 媒体 Socket 与非 RT 泵/收发线程
        bool const udpOpened = m_impl->OpenUdpSocketWin32();
        m_impl->udpStop.store(false, std::memory_order_relaxed);
        // 无论 UDP 绑定是否成功均拉起非 RT 泵线程（承载 Rust PumpLocalCapture + Chirp 标定采集与 UDP 出站）
        m_impl->udpSendThread = std::thread([impl = m_impl.get()]() { impl->UdpSendLoopWin32(); });
        if (udpOpened)
        {
            m_impl->udpRecvThread = std::thread([impl = m_impl.get()]() { impl->UdpRecvLoopWin32(); });
        }
        else
        {
            LogAudioWarn("[Audio] failed to bind UDP audio media socket (49530..49545).");
        }

        // 2.5 初始化 Rust Core 同步桥（按需懒注册音频槽，空闲常驻内存开销 < 0.1 MiB）
        if (m_impl->IsRustBackendActive())
        {
            (void)m_impl->EnsureRustBridgeCreated(localHostId, localHostShortName);
        }

        // 3. 拉起唯一常驻 MTA 后台控制线程（由其首轮执行崩溃恢复静音、全量枚举与首次对账）
        m_impl->controlStop.store(false, std::memory_order_relaxed);
        m_impl->controlThread = std::thread([impl = m_impl.get()]() { impl->ControlMonitorLoopWin32(); });
#else
        m_impl->boundUdpPort.store(PeerProtocol::kUdpAudioMediaPort, std::memory_order_release);
        if (m_impl->IsRustBackendActive())
        {
            (void)m_impl->EnsureRustBridgeCreated(localHostId, localHostShortName);
        }
#endif
        return true;
    }

    void AudioMixerEngine::Stop()
    {
        if (!m_impl || !m_impl->running.exchange(false, std::memory_order_acq_rel))
        {
            return;
        }

        m_impl->controlStop.store(true, std::memory_order_release);
        m_impl->udpStop.store(true, std::memory_order_release);
        m_impl->loopbackVoluntaryStop.store(true, std::memory_order_release);
        m_impl->loopbackStop.store(true, std::memory_order_release);
        m_impl->micVoluntaryStop.store(true, std::memory_order_release);
        m_impl->micStop.store(true, std::memory_order_release);
        m_impl->virtualMicVoluntaryStop.store(true, std::memory_order_release);
        m_impl->virtualMicStop.store(true, std::memory_order_release);

#ifdef _WIN32
        // 1. 第一时间关闭 UDP Socket（0ms 打断阻塞 recvfrom）并一次性唤醒全部事件
        m_impl->CloseUdpSocketWin32();
        if (m_impl->controlWakeEvent) ::SetEvent(m_impl->controlWakeEvent.Get());
        if (m_impl->loopbackStopEvent) ::SetEvent(m_impl->loopbackStopEvent.Get());
        if (m_impl->micStopEvent) ::SetEvent(m_impl->micStopEvent.Get());
        if (m_impl->virtualMicStopEvent) ::SetEvent(m_impl->virtualMicStopEvent.Get());
        if (m_impl->udpStopEvent) ::SetEvent(m_impl->udpStopEvent.Get());

        for (size_t i = 0; i < kMaxActiveRenderers; ++i)
        {
            if (m_impl->renderSlots[i])
            {
                m_impl->renderSlots[i]->acceptingAudio.store(false, std::memory_order_release);
                m_impl->renderSlots[i]->voluntaryStop.store(true, std::memory_order_release);
                m_impl->renderSlots[i]->stopRequested.store(true, std::memory_order_release);
                if (m_impl->renderSlots[i]->stopEvent)
                {
                    ::SetEvent(m_impl->renderSlots[i]->stopEvent.Get());
                }
            }
        }

        bool anyThreadTimedOut = false;
        auto boundedJoin = [&](std::thread& th, DWORD timeoutMs, char const* label) -> bool {
            if (!th.joinable()) return true;
            HANDLE const h = static_cast<HANDLE>(th.native_handle());
            DWORD const wr = (h != nullptr && h != INVALID_HANDLE_VALUE)
                ? ::WaitForSingleObject(h, timeoutMs)
                : WAIT_FAILED;
            if (wr == WAIT_OBJECT_0)
            {
                th.join();
                return true;
            }
            anyThreadTimedOut = true;
            LogAudioError(std::string("[Audio] shutdown worker join timed out; detaching before process exit (")
                + label + ")");
            th.detach();
            return false;
        };

        // 2. 有界等待常驻 MTA controlThread（<= 200ms，其退出循环后第一步即恢复系统默认扬声器静音）
        bool const controlJoined = boundedJoin(m_impl->controlThread, 200u, "controlThread");
        if (!m_impl->silenceRestoredOnShutdown.load(std::memory_order_acquire))
        {
            // 极端卡死兜底：若 controlThread 超时未能恢复静音，先 try_lock sessionSuppressMutex 避免与仍在运行的控制线程竞态
            std::unique_lock<std::recursive_mutex> sessLock(m_impl->sessionSuppressMutex, std::defer_lock);
            if (controlJoined || sessLock.try_lock())
            {
                m_impl->RestoreAllLocalSilenceWin32();
                m_impl->silenceRestoredOnShutdown.store(true, std::memory_order_release);
            }
        }

        // 3. 对全部剩余 worker 线程（4 类 WASAPI + UDP）共享总预算 350ms 的有界等待
        uint64_t const budgetStartMs = SteadyNowMs();
        constexpr uint64_t kWorkerBudgetMs = 350u;
        auto remainingBudgetMs = [&]() -> DWORD {
            uint64_t const now = SteadyNowMs();
            uint64_t const elapsed = (now >= budgetStartMs) ? (now - budgetStartMs) : 0u;
            if (elapsed >= kWorkerBudgetMs) return 0u;
            return static_cast<DWORD>(kWorkerBudgetMs - elapsed);
        };

        std::unique_lock<std::mutex> lifecycleLock(m_impl->workerLifecycleMutex, std::defer_lock);
        bool const lockedLifecycle = controlJoined ? (lifecycleLock.lock(), true) : lifecycleLock.try_lock();
        if (lockedLifecycle)
        {
            (void)boundedJoin(m_impl->loopbackThread, remainingBudgetMs(), "loopbackThread");
            for (size_t i = 0; i < kMaxActiveRenderers; ++i)
            {
                if (m_impl->renderSlots[i] && m_impl->renderSlots[i]->worker.joinable())
                {
                    (void)boundedJoin(m_impl->renderSlots[i]->worker, remainingBudgetMs(), "renderSlot");
                    m_impl->renderSlots[i]->inUse.store(false, std::memory_order_release);
                }
            }
            (void)boundedJoin(m_impl->micThread, remainingBudgetMs(), "micThread");
            (void)boundedJoin(m_impl->virtualMicThread, remainingBudgetMs(), "virtualMicThread");
        }
        else
        {
            anyThreadTimedOut = true;
            LogAudioError("[Audio] shutdown worker join timed out; detaching before process exit (workerLifecycleMutex held)");
        }

        (void)boundedJoin(m_impl->udpSendThread, remainingBudgetMs(), "udpSendThread");
        (void)boundedJoin(m_impl->udpRecvThread, remainingBudgetMs(), "udpRecvThread");

        if (anyThreadTimedOut)
        {
            // 挂死驱动线程可能仍在访问 Impl 成员，推迟至进程退出由 OS 回收，杜绝析构 UAF
            m_leakImplOnShutdownTimeout = true;
        }
        else
        {
            // 所有 RT 与非 RT 线程已安全退出后再释放 Rust Core 运行时，彻底杜绝 UAF
            m_impl->rustSysCaptureReady.store(false, std::memory_order_release);
            m_impl->rustMicCaptureReady.store(false, std::memory_order_release);
            m_impl->rustLocalRenderSlotMask.store(0u, std::memory_order_release);
            m_impl->chirpCalibrationActive.store(false, std::memory_order_release);
            for (size_t i = 0; i < kMaxActiveRenderers; ++i)
            {
                m_impl->ReleaseRustRenderSlotNonRt(i);
            }
            {
                std::lock_guard<std::mutex> bridgeLock(m_impl->rustBridgeMutex);
                m_impl->rustBridge.Reset();
                m_impl->lastRustPlcFrames = 0u;
                m_impl->lastRustLateDrops = 0u;
            }
            m_impl->rustSysCaptureCtx.ring = nullptr;
            m_impl->rustMicCaptureCtx.ring = nullptr;

            m_impl->CleanupWsaWin32();
            m_impl->controlWakeEvent.Reset();
            m_impl->loopbackStopEvent.Reset();
            m_impl->micStopEvent.Reset();
            m_impl->virtualMicStopEvent.Reset();
            m_impl->udpStopEvent.Reset();
            m_impl->ReleaseIdleRingsIfPossible();
            m_impl->routingSummaryDedup.Reset();
            m_impl->telemetryFormatter.Reset();
        }
#else
        if (m_impl->controlThread.joinable())
        {
            m_impl->controlThread.join();
        }
        {
            std::lock_guard<std::mutex> lifecycleLock(m_impl->workerLifecycleMutex);
            m_impl->StopLoopbackWorker();
            m_impl->StopAllRenderSlots();
            m_impl->StopMicWorker();
            m_impl->StopVirtualMicWorker();
        }
        if (m_impl->udpSendThread.joinable())
        {
            m_impl->udpSendThread.join();
        }
        if (m_impl->udpRecvThread.joinable())
        {
            m_impl->udpRecvThread.join();
        }
        m_impl->rustSysCaptureReady.store(false, std::memory_order_release);
        m_impl->rustMicCaptureReady.store(false, std::memory_order_release);
        m_impl->rustLocalRenderSlotMask.store(0u, std::memory_order_release);
        m_impl->chirpCalibrationActive.store(false, std::memory_order_release);
        for (size_t i = 0; i < kMaxActiveRenderers; ++i)
        {
            m_impl->ReleaseRustRenderSlotNonRt(i);
        }
        {
            std::lock_guard<std::mutex> bridgeLock(m_impl->rustBridgeMutex);
            m_impl->rustBridge.Reset();
            m_impl->lastRustPlcFrames = 0u;
            m_impl->lastRustLateDrops = 0u;
        }
        m_impl->rustSysCaptureCtx.ring = nullptr;
        m_impl->rustMicCaptureCtx.ring = nullptr;
        m_impl->boundUdpPort.store(0u, std::memory_order_release);
        m_impl->ReleaseIdleRingsIfPossible();
        m_impl->routingSummaryDedup.Reset();
        m_impl->telemetryFormatter.Reset();
#endif

        m_impl->aecActive.store(false, std::memory_order_release);
        m_impl->aecWanted.store(false, std::memory_order_release);
        m_impl->directHardwareBypass.store(true, std::memory_order_release);
        m_impl->activeMicLevelPermille.store(0u, std::memory_order_release);
        m_impl->level3VirtualBusUnavailableHint.store(false, std::memory_order_release);
        m_impl->hasVirtualMicSink.store(false, std::memory_order_release);
        m_impl->calibrationOnlyMic.store(false, std::memory_order_release);
        m_impl->cachedMaxActiveOutputHwLatencyUs.store(0u, std::memory_order_release);
        m_impl->localActiveHwLatencyChangedPending.store(false, std::memory_order_release);
        m_impl->nextProbeServiceMs.store(0u, std::memory_order_release);
        m_impl->firstProbeTxLogged.store(false, std::memory_order_relaxed);
        m_impl->lastProbeTxLogMs.store(0u, std::memory_order_relaxed);
        m_impl->syncGroupBudgetDedup.Reset();
        {
            std::lock_guard<std::mutex> lock(m_impl->stateMutex);
            m_impl->peerProbeSchedules.clear();
            m_impl->chirpCalibrationTargetUid.clear();
            m_impl->chirpCalibrationTargetSlot = RustAudioSyncBridge::kInvalidEndpointSlot;
            m_impl->chirpCalibrationStartedAtMs = 0u;
            m_impl->btHeadsetGroups.Clear();
            m_impl->level3BusEngaged.store(false, std::memory_order_release);
            m_impl->savedUserDefaultRenderUid.clear();
            m_impl->level3ActiveVirtualDefaultUid.clear();
            m_impl->activeLoopbackTargetUid.clear();
        }
#ifdef _WIN32
        LogAudioInfo("[Audio] engine stop");
#endif
    }

    void AudioMixerEngine::SetLocalSessionKey(std::array<uint8_t, kSessionKeyBytes> const& sessionKey16)
    {
        if (!m_impl) return;
        std::lock_guard<std::mutex> lock(m_impl->stateMutex);
        if (m_impl->localSessionKey != sessionKey16)
        {
            for (auto& pair : m_impl->peerSessions)
            {
                auto& entry = pair.second;
                if (entry.secureMedia)
                    entry.media.reset(md_media_create(sessionKey16.data(), entry.sessionKey.data(),
                        reinterpret_cast<uint8_t const*>(entry.peerPublicHex.data()), entry.peerPublicHex.size()), md_media_destroy);
            }
        }
        m_impl->localSessionKey = sessionKey16;
        m_impl->hasLocalSessionKey = true;
        m_impl->peerSessionsVersion.fetch_add(1u, std::memory_order_release);
    }

    void AudioMixerEngine::ApplyDesiredRouting(
        DistributedAudioMixerState const& state,
        std::vector<AudioEndpointDescriptor> const& peerEndpoints,
        std::map<std::string, AudioStreamSubscriptionPacket> const& subscriptions,
        bool autoSpeakerAecEnabled,
        bool isWiredLink,
        std::vector<AudioEndpointDescriptor> const& localOutputBindings,
        std::vector<std::string> const& blockDisplayHardwareMuteGlobalIds)
    {
        if (!m_impl) return;

        m_impl->isWiredLink.store(isWiredLink, std::memory_order_release);
        bool computedBypass = true;
#ifndef _WIN32
        bool computedWantAec = false;
#endif
        {
            std::lock_guard<std::mutex> lock(m_impl->stateMutex);

            // 同步原地外接屏显示绑定元数据（打通二级显示器功放静音与防双重衰减）
            if (!localOutputBindings.empty())
            {
                m_impl->localOutputOverridesByUid.clear();
                for (auto const& d : localOutputBindings)
                {
                    if (d.isInput || d.platformUid.empty()) continue;
                    Impl::LocalOutputBindingOverride ov{};
                    ov.gainMode = d.gainMode;
                    ov.linkedDisplayKey = d.linkedDisplayKey;
                    ov.physicalDisplayKey = d.physicalDisplayKey;
                    ov.displayName = d.displayName;
                    m_impl->localOutputOverridesByUid[d.platformUid] = std::move(ov);
                }
                m_impl->ApplyLocalOutputOverridesLocked();
            }

            m_impl->blockedDisplayHardwareMuteGlobalIds.clear();
            for (auto const& gid : blockDisplayHardwareMuteGlobalIds)
            {
                if (!gid.empty())
                {
                    m_impl->blockedDisplayHardwareMuteGlobalIds.insert(gid);
                }
            }

            // 检测用户/远端解静音跳变：立即复位对应输出端点的退避计数
            for (auto const& [gid, outSt] : state.outputDevices)
            {
                auto prevIt = m_impl->lastDesiredOutputMutedByGlobalId.find(gid);
                bool const wasMuted = (prevIt != m_impl->lastDesiredOutputMutedByGlobalId.end()) && prevIt->second;
                if (wasMuted && !outSt.muted)
                {
                    std::string const uid = StripHostPrefix(gid, m_impl->localHostId);
                    if (!uid.empty())
                    {
                        m_impl->pendingBackoffResetKeys.push_back("render::" + uid);
                    }
                }
                m_impl->lastDesiredOutputMutedByGlobalId[gid] = outSt.muted;
            }

            m_impl->desiredState = state;
            m_impl->peerEndpoints = peerEndpoints;
            m_impl->subscriptions = subscriptions;
            m_impl->autoSpeakerAecEnabled = autoSpeakerAecEnabled;

            // 纯内存快速预计算 DirectHardwareBypass，确保 Tray 线程紧随读取 IsDirectHardwareBypass() 零竞态
            std::vector<std::string> rawOnlineHosts;
            if (!m_impl->localHostId.empty()) rawOnlineHosts.push_back(m_impl->localHostId);
            for (auto const& [pid, entry] : m_impl->peerSessions)
            {
                (void)entry;
                rawOnlineHosts.push_back(pid);
            }
            for (auto const& d : peerEndpoints)
            {
                if (d.isOnline && !d.hostId.empty()) rawOnlineHosts.push_back(d.hostId);
            }
            auto const onlineHosts = NormalizeRoutedHostIds(rawOnlineHosts);

            std::vector<std::string> activeLocalOutIds;
            bool hasInboundRemote = false;
            bool defRoutedLocal = false;
            bool defHasActiveRemote = false;
            std::string const defGid = m_impl->defaultRenderPlatformUid.empty()
                ? std::string{}
                : MakeDeviceGlobalId(m_impl->localHostId, m_impl->defaultRenderPlatformUid);

            for (auto const& out : m_impl->localCatalog.outputs)
            {
                if (!out.isOnline || out.isSuspendedByDisconnect) continue;
                auto it = state.outputDevices.find(out.globalId);
                if (it == state.outputDevices.end() || it->second.muted) continue;
                auto const routed = StateReducer::ResolveEffectiveRoutedHosts(state, out.globalId, onlineHosts);
                if (routed.empty()) continue;

                activeLocalOutIds.push_back(out.globalId);
                bool const routesLocal = std::find(routed.begin(), routed.end(), m_impl->localHostId) != routed.end();
                bool outHasActiveRemote = false;
                for (auto const& hid : routed)
                {
                    if (hid == m_impl->localHostId) continue;
                    if (m_impl->peerSessions.find(hid) == m_impl->peerSessions.end()) continue;
                    auto hIt = state.hostSources.find(hid);
                    bool const hMuted = (hIt != state.hostSources.end() && hIt->second.muted);
                    int const hVol = (hIt != state.hostSources.end()) ? hIt->second.volume : 100;
                    if (!hMuted && hVol > 0)
                    {
                        outHasActiveRemote = true;
                        hasInboundRemote = true;
                        break;
                    }
                }
                if (!defGid.empty() && out.globalId == defGid)
                {
                    defRoutedLocal = routesLocal;
                    defHasActiveRemote = outHasActiveRemote;
                }
            }

            bool anyPeerSubSys = false;
            for (auto const& [pid, entry] : m_impl->peerSessions)
            {
                (void)entry;
                auto sIt = subscriptions.find(pid);
                if (sIt != subscriptions.end() && sIt->second.wantSystemAudio)
                {
                    anyPeerSubSys = true;
                    break;
                }
            }
            int localHostVol = 100;
            bool localHostMuted = false;
            if (auto hIt = state.hostSources.find(m_impl->localHostId); hIt != state.hostSources.end())
            {
                localHostVol = hIt->second.volume;
                localHostMuted = hIt->second.muted;
            }
            OutputGainControlMode defOutputGainMode = OutputGainControlMode::OsEndpointHardware;
            if (!m_impl->defaultRenderPlatformUid.empty())
            {
                if (auto it = m_impl->localOutputsByUid.find(m_impl->defaultRenderPlatformUid);
                    it != m_impl->localOutputsByUid.end())
                {
                    defOutputGainMode = it->second.gainMode;
                }
            }
            int defOutVol = 50;
            if (!defGid.empty())
            {
                if (auto oIt = state.outputDevices.find(defGid); oIt != state.outputDevices.end())
                {
                    defOutVol = std::clamp(oIt->second.volume, 0, 100);
                }
            }
            bool const defaultOnlyRoutedLocal = activeLocalOutIds.empty()
                || (activeLocalOutIds.size() == 1u
                    && activeLocalOutIds[0] == defGid
                    && defRoutedLocal
                    && !defHasActiveRemote);
            computedBypass = !m_impl->chirpCalibrationActive.load(std::memory_order_acquire)
                && StateReducer::ShouldUseDirectHardwareBypass(
                    hasInboundRemote,
                    anyPeerSubSys,
                    activeLocalOutIds,
                    defGid,
                    localHostVol,
                    localHostMuted,
                    defOutputGainMode,
                    defOutVol)
                && defaultOnlyRoutedLocal;

#ifndef _WIN32
            std::vector<AudioEndpointDescriptor> allCatalog = m_impl->localCatalog.outputs;
            allCatalog.insert(allCatalog.end(), m_impl->localCatalog.mics.begin(), m_impl->localCatalog.mics.end());
            allCatalog.insert(allCatalog.end(), peerEndpoints.begin(), peerEndpoints.end());
            computedWantAec = StateReducer::ShouldActivateAec3(
                state, allCatalog, onlineHosts, autoSpeakerAecEnabled);
#endif
        }

        m_impl->directHardwareBypass.store(computedBypass, std::memory_order_release);
        m_impl->defaultOutputSoftwareLocalGain.store(false, std::memory_order_release);
        (void)m_impl->routingCoordinator.SubmitRoutingUpdate();

#ifdef _WIN32
        if (m_impl->running.load(std::memory_order_acquire))
        {
            m_impl->SignalControlWakeWin32();
        }
#else
        m_impl->aecWanted.store(computedWantAec, std::memory_order_release);
        m_impl->aecActive.store(computedWantAec, std::memory_order_release);
#endif
    }

    void AudioMixerEngine::NotifySystemWake()
    {
        if (!m_impl) return;
        m_impl->wakeResetPending.store(true, std::memory_order_release);
        (void)m_impl->routingCoordinator.SubmitRoutingUpdate();
#ifdef _WIN32
        m_impl->catalogRefreshPending.store(true, std::memory_order_release);
        if (m_impl->running.load(std::memory_order_acquire))
        {
            m_impl->SignalControlWakeWin32();
        }
#endif
    }

    void AudioMixerEngine::TriggerCatalogRefresh()
    {
        if (!m_impl) return;
#ifdef _WIN32
        m_impl->catalogRefreshPending.store(true, std::memory_order_release);
        if (m_impl->running.load(std::memory_order_acquire))
        {
            m_impl->SignalControlWakeWin32();
        }
#endif
    }

    void AudioMixerEngine::ConfigurePeerSession(
        std::string const& peerHostId,
        uint32_t peerHostShortId,
        std::string const& peerIp,
        uint16_t peerUdpPort,
        std::array<uint8_t, kSessionKeyBytes> const& sessionKey16,
        std::string const& peerPublicHex, bool syncClock)
    {
        if (!m_impl || peerHostId.empty()) return;

        std::string resolvedDetails;
        bool resolvedOk = false;
        uint16_t resolvedTargetPort = 0u;
        bool shouldSendInitialProbe = false;
        {
            std::lock_guard<std::mutex> lock(m_impl->stateMutex);
            auto& entry = m_impl->peerSessions[peerHostId];
            entry.peerHostId = peerHostId;
            entry.peerHostShortId = (peerHostShortId != 0u) ? peerHostShortId : DeriveHostShortId(peerHostId);
            entry.peerIp = peerIp;
            entry.peerUdpPort = (peerUdpPort != 0u) ? peerUdpPort : PeerProtocol::kUdpAudioMediaPort;

            // 修复 H3：若 0x45 订阅已先到达或已缓存非零 targetUdpPort，保留该订阅端口不被覆写
            auto sIt = m_impl->subscriptions.find(peerHostId);
            if (sIt != m_impl->subscriptions.end() && sIt->second.targetUdpPort != 0u)
            {
                entry.subscribedUdpPort = sIt->second.targetUdpPort;
            }
            else
            {
                entry.subscribedUdpPort = entry.peerUdpPort;
            }
            resolvedTargetPort = entry.subscribedUdpPort;
            entry.syncClock = syncClock;
            entry.secureMedia = !peerPublicHex.empty() && m_impl->IsRustBackendActive();
            if (!entry.secureMedia) entry.media.reset();
            else if (!entry.media || entry.sessionKey != sessionKey16 || entry.peerPublicHex != peerPublicHex)
                entry.media.reset(md_media_create(m_impl->localSessionKey.data(), sessionKey16.data(),
                    reinterpret_cast<uint8_t const*>(peerPublicHex.data()), peerPublicHex.size()), md_media_destroy);
            entry.peerPublicHex = peerPublicHex;
            entry.sessionKey = sessionKey16;

#ifdef _WIN32
            resolvedOk = ResolvePeerSockAddr(entry.peerIp, entry.subscribedUdpPort, m_impl->udpSocketIsIpv6, entry.resolvedAddr, entry.resolvedAddrLen);
            resolvedDetails = FormatResolvedSockAddrDetails(entry.resolvedAddr, entry.resolvedAddrLen);
            if (entry.media != nullptr && entry.resolvedAddrLen > 0
                && !IsUnroutableIpv6LinkLocal(entry.resolvedAddr, entry.resolvedAddrLen))
            {
                shouldSendInitialProbe = true;
                uint64_t const nowMs = SteadyNowMs();
                auto& sched = m_impl->peerProbeSchedules[peerHostId];
                sched.followupProbeDueMs = nowMs + 60u;
                if (sched.subscriptionActive && sched.rxCheckDueMs == 0u
                    && (sched.lastZeroRxHealMs == 0u || nowMs >= sched.lastZeroRxHealMs + 1500u))
                {
                    sched.rxBaselinePackets = m_impl->diagRxPackets.load(std::memory_order_acquire);
                    sched.rxCheckDueMs = nowMs + 500u;
                }
                m_impl->UpdateNextProbeServiceMsLocked();
            }
#endif
            m_impl->peerSessionsVersion.fetch_add(1u, std::memory_order_release);
        }

#ifdef _WIN32
        LogAudioInfo("[Audio] ConfigurePeerSession hostId=" + peerHostId
            + " inputIp=" + peerIp
            + " resolved=(" + resolvedDetails + ")"
            + " targetPort=" + std::to_string(resolvedTargetPort)
            + " ok=" + (resolvedOk ? "1" : "0"));
        if (shouldSendInitialProbe)
        {
            (void)m_impl->SendMediaProbeToPeerWin32(peerHostId, "configure_peer");
        }
#else
        (void)resolvedDetails;
        (void)resolvedOk;
        (void)resolvedTargetPort;
        (void)shouldSendInitialProbe;
#endif

        (void)m_impl->routingCoordinator.SubmitRoutingUpdate();
#ifdef _WIN32
        if (m_impl->running.load(std::memory_order_acquire))
        {
            m_impl->SignalControlWakeWin32();
        }
#endif
    }

    void AudioMixerEngine::UpdateMediaClock(std::string const& peerHostId, std::optional<int64_t> offsetUs)
    {
        if (!m_impl || peerHostId.empty()) return;
        std::lock_guard<std::mutex> lock(m_impl->stateMutex);
        auto it = m_impl->peerSessions.find(peerHostId);
        if (it == m_impl->peerSessions.end() || it->second.mediaOffsetUs == offsetUs) return;
        it->second.mediaOffsetUs = offsetUs;
        m_impl->peerSessionsVersion.fetch_add(1u, std::memory_order_release);
    }

    void AudioMixerEngine::UpdatePeerEndpoint(
        std::string const& peerHostId,
        std::string const& peerIp)
    {
        if (!m_impl || peerHostId.empty() || peerIp.empty()) return;

        std::string resolvedDetails;
        bool resolvedOk = false;
        uint16_t targetPort = 0u;
        bool shouldSendInitialProbe = false;
        {
            std::lock_guard<std::mutex> lock(m_impl->stateMutex);
            auto it = m_impl->peerSessions.find(peerHostId);
            if (it == m_impl->peerSessions.end())
            {
                return;
            }

            auto& entry = it->second;
            entry.peerIp = peerIp;
            targetPort = entry.peerUdpPort;
            auto sIt = m_impl->subscriptions.find(peerHostId);
            if (sIt != m_impl->subscriptions.end() && sIt->second.targetUdpPort != 0u)
            {
                targetPort = sIt->second.targetUdpPort;
            }
            else if (entry.subscribedUdpPort != 0u)
            {
                targetPort = entry.subscribedUdpPort;
            }
            entry.subscribedUdpPort = targetPort;

#ifdef _WIN32
            resolvedOk = ResolvePeerSockAddr(entry.peerIp, targetPort, m_impl->udpSocketIsIpv6, entry.resolvedAddr, entry.resolvedAddrLen);
            resolvedDetails = FormatResolvedSockAddrDetails(entry.resolvedAddr, entry.resolvedAddrLen);
            if (entry.media != nullptr && entry.resolvedAddrLen > 0
                && !IsUnroutableIpv6LinkLocal(entry.resolvedAddr, entry.resolvedAddrLen))
            {
                shouldSendInitialProbe = true;
                uint64_t const nowMs = SteadyNowMs();
                auto& sched = m_impl->peerProbeSchedules[peerHostId];
                sched.followupProbeDueMs = nowMs + 60u;
                m_impl->UpdateNextProbeServiceMsLocked();
            }
#endif
            m_impl->peerSessionsVersion.fetch_add(1u, std::memory_order_release);
        }

#ifdef _WIN32
        LogAudioInfo("[Audio] UpdatePeerEndpoint hostId=" + peerHostId
            + " inputIp=" + peerIp
            + " resolved=(" + resolvedDetails + ")"
            + " targetPort=" + std::to_string(targetPort)
            + " ok=" + (resolvedOk ? "1" : "0"));
        if (shouldSendInitialProbe)
        {
            (void)m_impl->SendMediaProbeToPeerWin32(peerHostId, "update_endpoint");
        }
#else
        (void)resolvedDetails;
        (void)resolvedOk;
        (void)targetPort;
        (void)shouldSendInitialProbe;
#endif
    }

    bool AudioMixerEngine::BuildSignedMediaProbeFrame(
        MdMediaSession const* session,
        std::string const& localHostId,
        uint32_t localHostShortId,
        uint8_t osTier,
        std::array<uint8_t, 100>& outFrame)
    {
        if (session == nullptr || localHostShortId == 0u || osTier > 3u)
        {
            return false;
        }
        std::string const canonical36 = MiDisplay::Synergy::CanonicalizeHostId(localHostId);
        if (canonical36.size() != 36u)
        {
            return false;
        }
        return md_media_make_probe(
            session,
            reinterpret_cast<uint8_t const*>(canonical36.data()),
            localHostShortId,
            osTier,
            outFrame.data()) == 0;
    }

    bool AudioMixerEngine::SendMediaProbeToPeer(std::string const& peerHostId)
    {
        if (!m_impl || peerHostId.empty())
        {
            return false;
        }
#ifdef _WIN32
        return m_impl->SendMediaProbeToPeerWin32(peerHostId, "manual");
#else
        return false;
#endif
    }

    size_t AudioMixerEngine::SendMediaProbesToAllSecurePeers()
    {
        if (!m_impl)
        {
            return 0u;
        }
#ifdef _WIN32
        return m_impl->SendMediaProbesToAllSecurePeersWin32("manual_all");
#else
        return 0u;
#endif
    }

    void AudioMixerEngine::TriggerMediaProbeOnSubscription(std::string const& peerHostId)
    {
        if (!m_impl || peerHostId.empty())
        {
            return;
        }
        uint64_t const nowMs = SteadyNowMs();
        uint64_t const rxBaseline = m_impl->diagRxPackets.load(std::memory_order_acquire);
        bool hasSecureTarget = false;
        {
            std::lock_guard<std::mutex> lock(m_impl->stateMutex);
            auto pIt = m_impl->peerSessions.find(peerHostId);
            if (pIt != m_impl->peerSessions.end() && pIt->second.media != nullptr)
            {
#ifdef _WIN32
                hasSecureTarget = (pIt->second.resolvedAddrLen > 0
                    && !IsUnroutableIpv6LinkLocal(pIt->second.resolvedAddr, pIt->second.resolvedAddrLen));
#else
                hasSecureTarget = true;
#endif
            }
            auto& sched = m_impl->peerProbeSchedules[peerHostId];
            sched.subscriptionActive = true;
            if (hasSecureTarget)
            {
                sched.followupProbeDueMs = nowMs + 60u;
                if (sched.lastZeroRxHealMs == 0u || nowMs >= sched.lastZeroRxHealMs + 1500u)
                {
                    sched.rxBaselinePackets = rxBaseline;
                    sched.rxCheckDueMs = nowMs + 500u;
                }
                m_impl->UpdateNextProbeServiceMsLocked();
            }
        }
#ifdef _WIN32
        if (hasSecureTarget)
        {
            (void)m_impl->SendMediaProbeToPeerWin32(peerHostId, "subscription");
        }
#else
        (void)hasSecureTarget;
#endif
    }

    void AudioMixerEngine::ClearMediaProbeSubscriptionExpectation(std::string const& peerHostId)
    {
        if (!m_impl)
        {
            return;
        }
        std::lock_guard<std::mutex> lock(m_impl->stateMutex);
        if (peerHostId.empty())
        {
            for (auto& [pid, sched] : m_impl->peerProbeSchedules)
            {
                (void)pid;
                sched.subscriptionActive = false;
                sched.rxCheckDueMs = 0u;
            }
        }
        else if (auto it = m_impl->peerProbeSchedules.find(peerHostId); it != m_impl->peerProbeSchedules.end())
        {
            it->second.subscriptionActive = false;
            it->second.rxCheckDueMs = 0u;
        }
        m_impl->UpdateNextProbeServiceMsLocked();
    }

    uint32_t AudioMixerEngine::GetMaxActiveOutputHwLatencyUs() const noexcept
    {
        return m_impl ? m_impl->cachedMaxActiveOutputHwLatencyUs.load(std::memory_order_acquire) : 0u;
    }

    bool AudioMixerEngine::HasPeerSession(std::string const& peerHostId) const
    {
        if (!m_impl || peerHostId.empty()) return false;
        std::lock_guard<std::mutex> lock(m_impl->stateMutex);
        return m_impl->peerSessions.find(peerHostId) != m_impl->peerSessions.end();
    }

    std::optional<PeerSessionTargetInfo> AudioMixerEngine::GetPeerSessionTarget(std::string const& peerHostId) const
    {
        if (!m_impl || peerHostId.empty()) return std::nullopt;
        std::lock_guard<std::mutex> lock(m_impl->stateMutex);
        auto it = m_impl->peerSessions.find(peerHostId);
        if (it == m_impl->peerSessions.end())
        {
            return std::nullopt;
        }
        return PeerSessionTargetInfo{
            it->second.peerIp,
            it->second.peerUdpPort,
            it->second.subscribedUdpPort
        };
    }

    void AudioMixerEngine::RemovePeerSession(std::string const& peerHostId)
    {
        if (!m_impl || peerHostId.empty()) return;

        {
            std::lock_guard<std::mutex> lock(m_impl->stateMutex);
            m_impl->peerSessions.erase(peerHostId);
            m_impl->subscriptions.erase(peerHostId);
            m_impl->peerProbeSchedules.erase(peerHostId);
            m_impl->UpdateNextProbeServiceMsLocked();
            m_impl->peerSessionsVersion.fetch_add(1u, std::memory_order_release);
        }

        (void)m_impl->routingCoordinator.SubmitRoutingUpdate();
#ifdef _WIN32
        if (m_impl->running.load(std::memory_order_acquire))
        {
            m_impl->SignalControlWakeWin32();
        }
#endif
    }

    bool AudioMixerEngine::SetEndpointHardwareVolume(
        std::string const& endpointUid,
        int volume0To100,
        bool muted)
    {
        if (!m_impl || endpointUid.empty()) return false;

        std::string hostIdCopy;
        {
            std::lock_guard<std::mutex> lock(m_impl->stateMutex);
            hostIdCopy = m_impl->localHostId;
        }
        std::string const platformUid = StripHostPrefix(endpointUid, hostIdCopy);

#ifdef _WIN32
        // 写入合并表（最新值覆盖旧值）并异步唤醒 MTA 控制线程消费执行 COM，零阻塞 Tray 线程
        m_impl->routingCoordinator.EnqueueHardwareVolume(platformUid, volume0To100, muted);
        if (m_impl->running.load(std::memory_order_acquire))
        {
            m_impl->SignalControlWakeWin32();
        }
        return true;
#else
        m_impl->routingCoordinator.EnqueueHardwareVolume(platformUid, volume0To100, muted);
        std::lock_guard<std::mutex> lock(m_impl->echoGuardMutex);
        m_impl->echoGuard.RecordWrite(platformUid, std::clamp(volume0To100, 0, 100), muted, SteadyNowMs());
        return true;
#endif
    }

    void AudioMixerEngine::EngageAntiEmbarrassmentMuteGuard()
    {
        if (!m_impl) return;
        m_impl->antiEmbarrassmentGuardPending.store(true, std::memory_order_release);
#ifdef _WIN32
        if (m_impl->running.load(std::memory_order_acquire))
        {
            m_impl->SignalControlWakeWin32();
        }
#endif
    }

    AudioCatalogSyncPacket AudioMixerEngine::GetLocalCatalog() const
    {
        if (!m_impl) return {};
        std::lock_guard<std::mutex> lock(m_impl->stateMutex);
        return m_impl->localCatalog;
    }

    std::map<std::string, LocalSpeakerHardwareHint> AudioMixerEngine::GetLocalOutputHardwareHints() const
    {
        if (!m_impl) return {};
        std::lock_guard<std::mutex> lock(m_impl->stateMutex);
        return m_impl->localOutputHardwareHintsByUid;
    }

    std::string AudioMixerEngine::GetDefaultRenderPlatformUid() const
    {
        if (!m_impl) return {};
        std::lock_guard<std::mutex> lock(m_impl->stateMutex);
        return m_impl->defaultRenderPlatformUid;
    }

    std::optional<LocalEndpointOsState> AudioMixerEngine::GetLocalOutputOsState(std::string const& endpointUid) const
    {
        if (!m_impl || endpointUid.empty()) return std::nullopt;
        std::lock_guard<std::mutex> lock(m_impl->stateMutex);
        std::string const platformUid = StripHostPrefix(endpointUid, m_impl->localHostId);
        auto it = m_impl->localOutputOsStatesByUid.find(platformUid);
        if (it == m_impl->localOutputOsStatesByUid.end())
        {
            return std::nullopt;
        }
        return it->second;
    }

    std::optional<LocalEndpointOsState> AudioMixerEngine::GetLocalMicOsState(std::string const& endpointUid) const
    {
        if (!m_impl || endpointUid.empty()) return std::nullopt;
        std::lock_guard<std::mutex> lock(m_impl->stateMutex);
        std::string const platformUid = StripHostPrefix(endpointUid, m_impl->localHostId);
        auto it = m_impl->localMicOsStatesByUid.find(platformUid);
        if (it == m_impl->localMicOsStatesByUid.end())
        {
            return std::nullopt;
        }
        return it->second;
    }

    AudioDiagnosticStatsPacket AudioMixerEngine::GetDiagnostics() const
    {
        AudioDiagnosticStatsPacket pkt{};
        if (!m_impl) return pkt;
        m_impl->RefreshRustTelemetryNonRt();
        {
            std::lock_guard<std::mutex> lock(m_impl->stateMutex);
            pkt.hostId = m_impl->localHostId;
        }
        pkt.jitterMs = m_impl->diagJitterMs.load(std::memory_order_relaxed);
        pkt.packetLossPermille = m_impl->diagPacketLossPermille.load(std::memory_order_relaxed);
        pkt.asrcRatioPpm = m_impl->diagAsrcRatioPpm.load(std::memory_order_relaxed);
        pkt.ringLevelMs = m_impl->diagRingLevelMs.load(std::memory_order_relaxed);
        pkt.aecDelayMs = m_impl->diagAecDelayMs.load(std::memory_order_relaxed);
        pkt.aecErleDb = m_impl->diagAecErleDb.load(std::memory_order_relaxed);
        pkt.activeMicLevelPermille = m_impl->activeMicLevelPermille.load(std::memory_order_relaxed);
        return pkt;
    }

    AudioTelemetrySnapshot AudioMixerEngine::GetTelemetrySnapshot() const
    {
        if (!m_impl) return {};
        return m_impl->BuildTelemetrySnapshotNonRt();
    }

    uint16_t AudioMixerEngine::GetBoundUdpPort() const noexcept
    {
        return m_impl ? m_impl->boundUdpPort.load(std::memory_order_acquire) : 0u;
    }

    bool AudioMixerEngine::IsAecCurrentlyActive() const noexcept
    {
        return m_impl && m_impl->aecActive.load(std::memory_order_acquire);
    }

    bool AudioMixerEngine::NeedsVirtualSinkHint() const noexcept
    {
        return m_impl && m_impl->needsVirtualSinkHint.load(std::memory_order_acquire);
    }

    uint16_t AudioMixerEngine::GetActiveMicLevelPermille() const noexcept
    {
        return m_impl ? m_impl->activeMicLevelPermille.load(std::memory_order_relaxed) : 0u;
    }

    bool AudioMixerEngine::IsLevel3VirtualBusUnavailableHint() const noexcept
    {
        return m_impl && m_impl->level3VirtualBusUnavailableHint.load(std::memory_order_acquire);
    }

    bool AudioMixerEngine::HasVirtualMicSink() const noexcept
    {
        return m_impl && m_impl->hasVirtualMicSink.load(std::memory_order_acquire);
    }

    bool AudioMixerEngine::IsRunning() const noexcept
    {
        return m_impl && m_impl->running.load(std::memory_order_acquire);
    }

    bool AudioMixerEngine::IsDirectHardwareBypass() const noexcept
    {
        return !m_impl || m_impl->directHardwareBypass.load(std::memory_order_acquire);
    }

    bool AudioMixerEngine::IsDefaultOutputSoftwareLocalGainActive() const noexcept
    {
        return m_impl && m_impl->defaultOutputSoftwareLocalGain.load(std::memory_order_acquire);
    }

    LocalSilenceLevel AudioMixerEngine::CurrentSilenceLevel() const noexcept
    {
        return m_impl
            ? static_cast<LocalSilenceLevel>(m_impl->silenceLevel.load(std::memory_order_acquire))
            : LocalSilenceLevel::None;
    }

    void AudioMixerEngine::SetAudioEngineBackend(AudioEngineBackend backend)
    {
        if (!m_impl) return;
        uint8_t const nextVal = static_cast<uint8_t>(backend);
        uint8_t const prevVal = m_impl->audioEngineBackend.exchange(nextVal, std::memory_order_acq_rel);
        if (prevVal != nextVal)
        {
#ifdef _WIN32
            LogAudioInfo(std::string("[Audio] audio engine backend switched to ") + AudioEngineBackendName(backend));
#endif
            if (backend == AudioEngineBackend::RustSyncV3)
            {
                std::string hostIdCopy;
                std::string hostNameCopy;
                {
                    std::lock_guard<std::mutex> lock(m_impl->stateMutex);
                    hostIdCopy = m_impl->localHostId;
                    hostNameCopy = m_impl->localHostShortName;
                }
                if (!hostIdCopy.empty())
                {
                    (void)m_impl->EnsureRustBridgeCreated(hostIdCopy, hostNameCopy);
                }
            }
            (void)m_impl->routingCoordinator.SubmitRoutingUpdate();
#ifdef _WIN32
            if (m_impl->running.load(std::memory_order_acquire))
            {
                m_impl->SignalControlWakeWin32();
            }
#endif
        }
    }

    AudioEngineBackend AudioMixerEngine::GetAudioEngineBackend() const noexcept
    {
        return m_impl
            ? static_cast<AudioEngineBackend>(m_impl->audioEngineBackend.load(std::memory_order_acquire))
            : AudioEngineBackend::RustSyncV3;
    }

    bool AudioMixerEngine::ReadRustSnapshotPod(MdCoreSnapshotPod& outPod) const noexcept
    {
        outPod = MdCoreSnapshotPod{};
        if (!m_impl)
        {
            return false;
        }
        std::lock_guard<std::mutex> bridgeLock(m_impl->rustBridgeMutex);
        if (!m_impl->IsRustBackendActive() || !m_impl->rustBridge.IsValid())
        {
            return false;
        }
        return m_impl->rustBridge.ReadSnapshotPod(&outPod) == MD_OK;
    }

    bool AudioMixerEngine::SetEndpointUserAcousticOffsetMs(std::string const& endpointId, double offsetMs)
    {
        if (!m_impl || endpointId.empty()) return false;
        double const clampedMs = std::isfinite(offsetMs)
            ? std::clamp(offsetMs, -RustAudioSyncBridge::kMaxUserOffsetMs, RustAudioSyncBridge::kMaxUserOffsetMs)
            : 0.0;

        std::string platformUid;
        uint32_t matchedRustSlot = RustAudioSyncBridge::kInvalidEndpointSlot;
        {
            std::lock_guard<std::mutex> lock(m_impl->stateMutex);
            platformUid = StripHostPrefix(endpointId, m_impl->localHostId);
            if (platformUid.empty()) return false;
            m_impl->endpointUserOffsetMsByUid[platformUid] = clampedMs;
            for (size_t i = 0; i < kMaxActiveRenderers; ++i)
            {
                if (m_impl->renderSlots[i]
                    && m_impl->renderSlots[i]->inUse.load(std::memory_order_acquire)
                    && (m_impl->renderSlots[i]->platformUid == platformUid
                        || m_impl->renderSlots[i]->globalId == endpointId))
                {
                    matchedRustSlot = kRustRenderSlotBase + static_cast<uint32_t>(i);
                    break;
                }
            }
        }

        if (matchedRustSlot != RustAudioSyncBridge::kInvalidEndpointSlot)
        {
            std::lock_guard<std::mutex> bridgeLock(m_impl->rustBridgeMutex);
            if (m_impl->rustBridge.IsValid())
            {
                return m_impl->rustBridge.SetEndpointUserOffsetMs(matchedRustSlot, clampedMs) == MD_OK;
            }
        }
        return true;
    }

    bool AudioMixerEngine::StartAcousticChirpCalibration(std::string const& endpointId)
    {
        if (!m_impl || endpointId.empty() || !m_impl->IsRustBackendActive()) return false;

        std::string hostIdCopy;
        std::string hostNameCopy;
        std::string platformUid;
        uint32_t targetRustSlot = RustAudioSyncBridge::kInvalidEndpointSlot;
        size_t firstFreeIdx = kMaxActiveRenderers;
        {
            std::lock_guard<std::mutex> lock(m_impl->stateMutex);
            hostIdCopy = m_impl->localHostId;
            hostNameCopy = m_impl->localHostShortName;
            platformUid = StripHostPrefix(endpointId, m_impl->localHostId);
            for (size_t i = 0; i < kMaxActiveRenderers; ++i)
            {
                bool const slotInUse = m_impl->renderSlots[i]
                    && m_impl->renderSlots[i]->inUse.load(std::memory_order_acquire);
                if (!slotInUse)
                {
                    if (firstFreeIdx == kMaxActiveRenderers)
                    {
                        firstFreeIdx = i;
                    }
                    continue;
                }
                if (m_impl->renderSlots[i]->platformUid == platformUid
                    || m_impl->renderSlots[i]->globalId == endpointId)
                {
                    targetRustSlot = kRustRenderSlotBase + static_cast<uint32_t>(i);
                    break;
                }
            }
        }
        if (platformUid.empty()) return false;
        if (!m_impl->EnsureRustBridgeCreated(hostIdCopy, hostNameCopy))
        {
            return false;
        }

        if (targetRustSlot == RustAudioSyncBridge::kInvalidEndpointSlot)
        {
            // 若该输出当前尚未占用渲染槽，分配首个空闲渲染槽预注册，绝不覆盖正在播放的槽 0
            if (firstFreeIdx >= kMaxActiveRenderers)
            {
                return false;
            }
            targetRustSlot = kRustRenderSlotBase + static_cast<uint32_t>(firstFreeIdx);
            std::lock_guard<std::mutex> bridgeLock(m_impl->rustBridgeMutex);
            if (!m_impl->rustBridge.IsValid()) return false;
            std::string const gid = hostIdCopy.empty() ? platformUid : MakeDeviceGlobalId(hostIdCopy, platformUid);
            if (m_impl->rustBridge.RegisterLocalEndpoint(targetRustSlot, false, kDefaultSampleRateHz, 2u, 0u, gid) != MD_OK)
            {
                return false;
            }
        }

        {
            std::lock_guard<std::mutex> bridgeLock(m_impl->rustBridgeMutex);
            if (!m_impl->rustBridge.IsValid()) return false;
            if (m_impl->rustBridge.StartChirpCalibration(targetRustSlot) != MD_OK)
            {
                return false;
            }
        }

        if (m_impl->chirpCalCaptureRing)
        {
            m_impl->chirpCalCaptureRing->Reset();
        }
        m_impl->chirpCalTsRing.Reset();
        {
            std::lock_guard<std::mutex> lock(m_impl->stateMutex);
            m_impl->chirpCalibrationTargetUid = platformUid;
            m_impl->chirpCalibrationTargetSlot = targetRustSlot;
            m_impl->chirpCalibrationStartedAtMs = SteadyNowMs();
        }
        m_impl->chirpCalibrationActive.store(true, std::memory_order_release);
        m_impl->directHardwareBypass.store(false, std::memory_order_release);
        (void)m_impl->routingCoordinator.SubmitRoutingUpdate();
#ifdef _WIN32
        if (m_impl->running.load(std::memory_order_acquire))
        {
            m_impl->SignalControlWakeWin32();
        }
#endif
        return true;
    }

    int AudioMixerEngine::PollAcousticChirpCalibration(double& outDelayMs, float& outSnrDb)
    {
        outDelayMs = 0.0;
        outSnrDb = 0.0f;
        if (!m_impl) return -1;

        int32_t delayUs = 0;
        float snrDb = 0.0f;
        int32_t rc = -1;
        {
            std::lock_guard<std::mutex> bridgeLock(m_impl->rustBridgeMutex);
            if (m_impl->rustBridge.IsValid())
            {
                rc = m_impl->rustBridge.PollCalibrationResult(&delayUs, &snrDb);
            }
        }
        if (rc == 1)
        {
            outDelayMs = static_cast<double>(delayUs) / 1000.0;
            outSnrDb = snrDb;
            m_impl->chirpCalibrationActive.store(false, std::memory_order_release);
            m_impl->calibrationOnlyMic.store(false, std::memory_order_release);
            {
                std::lock_guard<std::mutex> lock(m_impl->stateMutex);
                m_impl->chirpCalibrationTargetUid.clear();
                m_impl->chirpCalibrationTargetSlot = RustAudioSyncBridge::kInvalidEndpointSlot;
                m_impl->chirpCalibrationStartedAtMs = 0u;
            }
            (void)m_impl->routingCoordinator.SubmitRoutingUpdate();
#ifdef _WIN32
            if (m_impl->running.load(std::memory_order_acquire))
            {
                m_impl->SignalControlWakeWin32();
            }
#endif
        }
        else if (rc < 0)
        {
            bool const wasCalibrating = m_impl->chirpCalibrationActive.exchange(false, std::memory_order_acq_rel);
            m_impl->calibrationOnlyMic.store(false, std::memory_order_release);
            if (wasCalibrating)
            {
                {
                    std::lock_guard<std::mutex> lock(m_impl->stateMutex);
                    m_impl->chirpCalibrationTargetUid.clear();
                    m_impl->chirpCalibrationTargetSlot = RustAudioSyncBridge::kInvalidEndpointSlot;
                    m_impl->chirpCalibrationStartedAtMs = 0u;
                }
                (void)m_impl->routingCoordinator.SubmitRoutingUpdate();
#ifdef _WIN32
                if (m_impl->running.load(std::memory_order_acquire))
                {
                    m_impl->SignalControlWakeWin32();
                }
#endif
            }
        }
        return static_cast<int>(rc);
    }
} // namespace AudioMixer
