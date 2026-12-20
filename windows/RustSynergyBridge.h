#pragma once

// MiDisplay Phase 3 & Phase 5 — Cross-platform C++20 header-only RAII bridge for core-rs
// M3/M4 DisplaySyncCoordinator, M5 SymmetricKvmEngine, and Phase 5 AI Agent Safety Gate.
//
// Design invariants:
// 1. Header-only, zero extra DLL dependencies, zero <windows.h> hard dependency on non-Win32.
//    Compatible with MSVC (/std:c++20 /W4 /MD) and POSIX host tests (clang++ -std=c++20 -Wall -Wextra -Werror).
// 2. Never link core-rs into MiDisplayInputService — Windows service stays isolated behind the
//    existing Named Pipe protocol (windows/InputServiceProtocol.h).
// 3. Every Rust-allocated MdByteSlice is owned by MdByteSliceGuard and freed via md_core_free_slice.
// 4. Callback trampolines use a heap-allocated CallbackContext so move semantics never invalidate
//    user_data passed into md_core_create.
// 5. KvmEngineBackend defaults to RustCoreV3 with env override (MIDISPLAY_KVM_BACKEND) and full
//    Legacy fallback for dual-machine AB testing.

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

#include <array>
#include <chrono>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace MiDisplay::Synergy
{
    // =========================================================================
    // Constants aligned with core-rs midisplay-synergy & midisplay-runtime
    // =========================================================================

    inline constexpr uint32_t kSelfInjectedMagic = static_cast<uint32_t>(MD_SELF_INJECTED_MAGIC); // 0x4D494453 ("MIDS")

    // MdLocalHidEvent.kind
    inline constexpr uint8_t kLocalHidKindMouseMoveAbs = 1u;
    inline constexpr uint8_t kLocalHidKindMouseMoveRel = 2u;
    inline constexpr uint8_t kLocalHidKindMouseBtn = 3u;
    inline constexpr uint8_t kLocalHidKindWheel = 4u;
    inline constexpr uint8_t kLocalHidKindKeyDown = 5u;
    inline constexpr uint8_t kLocalHidKindKeyUp = 6u;

    // MdLocalHidEvent.flags
    inline constexpr uint32_t kLocalHidFlagSelfInjected = (1u << 0);
    inline constexpr uint32_t kLocalHidFlagTouchpadSmooth = (1u << 1);
    inline constexpr uint32_t kLocalHidFlagElevatedDesktop = (1u << 2);
    inline constexpr uint32_t kLocalHidFlagKeyRepeat = (1u << 3);

    // MdInjectEvent.kind
    inline constexpr uint8_t kInjectKindMoveRel = 1u;
    inline constexpr uint8_t kInjectKindMoveAbsWarp = 2u;
    inline constexpr uint8_t kInjectKindMouseBtn = 3u;
    inline constexpr uint8_t kInjectKindWheel = 4u;
    inline constexpr uint8_t kInjectKindKeyHid = 5u;
    inline constexpr uint8_t kInjectKindKeyUpSweep = 6u;
    inline constexpr uint8_t kInjectKindCursorVis = 7u;

    // KvmPoolMode
    inline constexpr uint8_t kPoolModeLocked = 0u;
    inline constexpr uint8_t kPoolModePooledOpen = 1u;
    inline constexpr uint8_t kPoolModePooledCursorLocked = 2u;

    // HostOsKind (md_kvm_register_peer)
    inline constexpr uint8_t kHostOsMacOs = 0u;
    inline constexpr uint8_t kHostOsWindows = 1u;
    inline constexpr uint8_t kHostOsLinux = 2u;
    inline constexpr uint8_t kHostOsOhos = 3u;

    // SensitiveBoundaryKind (md_agent_notify_sensitive_boundary)
    inline constexpr uint8_t kBoundaryCleared = 0u;
    inline constexpr uint8_t kBoundaryWinlogon = 1u;
    inline constexpr uint8_t kBoundaryScreenSaver = 2u;
    inline constexpr uint8_t kBoundarySessionLocked = 3u;
    inline constexpr uint8_t kBoundaryPasswordField = 4u;
    inline constexpr uint8_t kBoundarySecureEventInput = 5u;
    inline constexpr uint8_t kBoundaryAxSecureTextField = 6u;

    // KvmMouseButton (mirrors midisplay-synergy KvmMouseButton)
    inline constexpr uint16_t kMouseBtnLeft = 1u;
    inline constexpr uint16_t kMouseBtnRight = 2u;
    inline constexpr uint16_t kMouseBtnMiddle = 3u;
    inline constexpr uint16_t kMouseBtnBack = 4u;
    inline constexpr uint16_t kMouseBtnForward = 5u;

    // =========================================================================
    // KvmEngineBackend Rollout Toggle (default: RustCoreV3)
    // =========================================================================

    enum class KvmEngineBackend : uint8_t
    {
        Legacy = 0,
        RustCoreV3 = 1,
    };

    inline char const* KvmEngineBackendName(KvmEngineBackend backend) noexcept
    {
        return (backend == KvmEngineBackend::Legacy) ? "legacy" : "rust_core_v3";
    }

    namespace Detail
    {
        inline std::string_view TrimAsciiWhitespace(std::string_view raw) noexcept
        {
            while (!raw.empty()
                && (raw.front() == ' ' || raw.front() == '\t' || raw.front() == '\r' || raw.front() == '\n'))
            {
                raw.remove_prefix(1u);
            }
            while (!raw.empty()
                && (raw.back() == ' ' || raw.back() == '\t' || raw.back() == '\r' || raw.back() == '\n'))
            {
                raw.remove_suffix(1u);
            }
            return raw;
        }

        inline bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) noexcept
        {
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
        }

        inline bool IsAsciiHex(char ch) noexcept
        {
            return (ch >= '0' && ch <= '9')
                || (ch >= 'a' && ch <= 'f')
                || (ch >= 'A' && ch <= 'F');
        }

        inline char ToLowerAscii(char ch) noexcept
        {
            if (ch >= 'A' && ch <= 'Z')
            {
                return static_cast<char>(ch - 'A' + 'a');
            }
            return ch;
        }

        inline uint64_t Fnv1a64(std::string_view input, uint64_t seed) noexcept
        {
            uint64_t h = seed;
            for (unsigned char b : input)
            {
                h ^= static_cast<uint64_t>(b);
                h *= 1099511628211ull;
            }
            return h;
        }

        inline uint64_t SplitMix64(uint64_t x) noexcept
        {
            x += 0x9e3779b97f4a7c15ull;
            x = (x ^ (x >> 30u)) * 0xbf58476d1ce4e5b9ull;
            x = (x ^ (x >> 27u)) * 0x94d049bb133111ebull;
            return x ^ (x >> 31u);
        }
    } // namespace Detail

    inline std::optional<KvmEngineBackend> ParseKvmEngineBackendValue(std::string_view raw) noexcept
    {
        std::string_view const trimmed = Detail::TrimAsciiWhitespace(raw);
        if (trimmed.empty())
        {
            return std::nullopt;
        }
        if (Detail::EqualsIgnoreCaseAscii(trimmed, "legacy")
            || Detail::EqualsIgnoreCaseAscii(trimmed, "v2")
            || Detail::EqualsIgnoreCaseAscii(trimmed, "0")
            || Detail::EqualsIgnoreCaseAscii(trimmed, "false")
            || Detail::EqualsIgnoreCaseAscii(trimmed, "off"))
        {
            return KvmEngineBackend::Legacy;
        }
        if (Detail::EqualsIgnoreCaseAscii(trimmed, "rust")
            || Detail::EqualsIgnoreCaseAscii(trimmed, "rust_core_v3")
            || Detail::EqualsIgnoreCaseAscii(trimmed, "rustcorev3")
            || Detail::EqualsIgnoreCaseAscii(trimmed, "v3")
            || Detail::EqualsIgnoreCaseAscii(trimmed, "1")
            || Detail::EqualsIgnoreCaseAscii(trimmed, "true")
            || Detail::EqualsIgnoreCaseAscii(trimmed, "on"))
        {
            return KvmEngineBackend::RustCoreV3;
        }
        return std::nullopt;
    }

    inline KvmEngineBackend ResolveKvmEngineBackend(
        bool persistedV3Enabled = true,
        std::optional<std::string_view> envOverride = std::nullopt) noexcept
    {
        if (envOverride.has_value())
        {
            if (auto parsed = ParseKvmEngineBackendValue(*envOverride); parsed.has_value())
            {
                return *parsed;
            }
        }
        return persistedV3Enabled ? KvmEngineBackend::RustCoreV3 : KvmEngineBackend::Legacy;
    }

    inline KvmEngineBackend ResolveKvmEngineBackendFromEnv(bool persistedV3Enabled = true) noexcept
    {
#ifdef _MSC_VER
        char* rawVal = nullptr;
        size_t rawLen = 0u;
        if (_dupenv_s(&rawVal, &rawLen, "MIDISPLAY_KVM_BACKEND") != 0 || rawVal == nullptr)
        {
            return ResolveKvmEngineBackend(persistedV3Enabled, std::nullopt);
        }
        std::string_view const view = (rawLen > 0u && rawVal[rawLen - 1u] == '\0')
            ? std::string_view(rawVal, rawLen - 1u)
            : std::string_view(rawVal);
        KvmEngineBackend const resolved = ResolveKvmEngineBackend(persistedV3Enabled, view);
        std::free(rawVal);
        return resolved;
#else
        char const* envVal = std::getenv("MIDISPLAY_KVM_BACKEND");
        if (envVal == nullptr || envVal[0] == '\0')
        {
            return ResolveKvmEngineBackend(persistedV3Enabled, std::nullopt);
        }
        return ResolveKvmEngineBackend(persistedV3Enabled, std::string_view(envVal));
#endif
    }

    // Optional Windows registry persistence helper (HKCU\Software\Wuhan\MiDisplay\KvmEngineV3Enabled).
    // Returns true (RustCoreV3 default) when unset or on non-Windows platforms.
    inline bool LoadPersistedKvmEngineV3Enabled(bool defaultValue = true) noexcept
    {
#ifdef _WIN32
        DWORD val = 0u;
        DWORD sz = sizeof(val);
        if (::RegGetValueW(
                HKEY_CURRENT_USER,
                L"Software\\Wuhan\\MiDisplay",
                L"KvmEngineV3Enabled",
                RRF_RT_REG_DWORD,
                nullptr,
                &val,
                &sz) == ERROR_SUCCESS)
        {
            return val != 0u;
        }
#endif
        return defaultValue;
    }

    inline bool SavePersistedKvmEngineV3Enabled(bool enabled) noexcept
    {
#ifdef _WIN32
        HKEY key = nullptr;
        if (::RegCreateKeyExW(
                HKEY_CURRENT_USER,
                L"Software\\Wuhan\\MiDisplay",
                0,
                nullptr,
                0,
                KEY_SET_VALUE,
                nullptr,
                &key,
                nullptr) != ERROR_SUCCESS)
        {
            return false;
        }
        DWORD dw = enabled ? 1u : 0u;
        LSTATUS const st = ::RegSetValueExW(
            key,
            L"KvmEngineV3Enabled",
            0,
            REG_DWORD,
            reinterpret_cast<BYTE const*>(&dw),
            sizeof(dw));
        ::RegCloseKey(key);
        return st == ERROR_SUCCESS;
#else
        (void)enabled;
        return false;
#endif
    }

    // =========================================================================
    // Cross-platform Monotonic Microsecond Clock (matches RustAudioSyncBridge.h)
    // =========================================================================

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
        double const fracUs = (static_cast<double>(rem) * static_cast<double>(kUsPerSec))
            / static_cast<double>(freqHz);
        return secs * kUsPerSec + static_cast<int64_t>(fracUs);
    }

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

    // =========================================================================
    // HostId UUID Canonicalization & OS Kind Mapping
    // =========================================================================

    inline bool IsValidUuidFormat(std::string_view raw) noexcept
    {
        if (raw.size() != 36u)
        {
            return false;
        }
        for (size_t i = 0; i < 36u; ++i)
        {
            if (i == 8u || i == 13u || i == 18u || i == 23u)
            {
                if (raw[i] != '-') return false;
            }
            else if (!Detail::IsAsciiHex(raw[i]))
            {
                return false;
            }
        }
        return true;
    }

    // Canonicalizes a host identifier to a 36-char lowercase UUID required by core-rs HostId::parse.
    // Valid UUIDs (upper or lower case) are lowercased verbatim; legacy short IDs (e.g. 8-char hex)
    // or empty inputs deterministically synthesize a valid v4-shaped lowercase UUID.
    inline std::string CanonicalizeHostId(std::string_view raw)
    {
        std::string_view const trimmed = Detail::TrimAsciiWhitespace(raw);
        if (IsValidUuidFormat(trimmed))
        {
            std::string out;
            out.resize(36u);
            for (size_t i = 0; i < 36u; ++i)
            {
                out[i] = Detail::ToLowerAscii(trimmed[i]);
            }
            return out;
        }

        if (trimmed.empty())
        {
            return "00000000-0000-4000-8000-000000000001";
        }

        uint64_t const h1 = Detail::SplitMix64(Detail::Fnv1a64(trimmed, 14695981039346656037ull));
        uint64_t const h2 = Detail::SplitMix64(Detail::Fnv1a64(trimmed, 0x9e3779b97f4a7c15ull ^ h1));
        std::array<uint8_t, 16> bytes{};
        for (size_t i = 0; i < 8u; ++i)
        {
            bytes[i] = static_cast<uint8_t>((h1 >> ((7u - i) * 8u)) & 0xFFu);
            bytes[8u + i] = static_cast<uint8_t>((h2 >> ((7u - i) * 8u)) & 0xFFu);
        }
        // RFC 4122 version 4 & variant 1 bits.
        bytes[6] = static_cast<uint8_t>((bytes[6] & 0x0Fu) | 0x40u);
        bytes[8] = static_cast<uint8_t>((bytes[8] & 0x3Fu) | 0x80u);

        char buf[37]{};
        std::snprintf(
            buf,
            sizeof(buf),
            "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
            bytes[0], bytes[1], bytes[2], bytes[3],
            bytes[4], bytes[5], bytes[6], bytes[7],
            bytes[8], bytes[9], bytes[10], bytes[11],
            bytes[12], bytes[13], bytes[14], bytes[15]);
        return std::string(buf, 36u);
    }

    inline uint8_t HostOsKindFromTag(std::string_view osTag) noexcept
    {
        std::string_view const t = Detail::TrimAsciiWhitespace(osTag);
        if (Detail::EqualsIgnoreCaseAscii(t, "macos")
            || Detail::EqualsIgnoreCaseAscii(t, "darwin")
            || Detail::EqualsIgnoreCaseAscii(t, "mac"))
        {
            return kHostOsMacOs;
        }
        if (Detail::EqualsIgnoreCaseAscii(t, "windows")
            || Detail::EqualsIgnoreCaseAscii(t, "win")
            || Detail::EqualsIgnoreCaseAscii(t, "win32"))
        {
            return kHostOsWindows;
        }
        if (Detail::EqualsIgnoreCaseAscii(t, "ohos")
            || Detail::EqualsIgnoreCaseAscii(t, "harmonyos"))
        {
            return kHostOsOhos;
        }
        return kHostOsLinux;
    }

    // =========================================================================
    // RAII Guard for Rust-Owned MdByteSlice
    // =========================================================================

    class MdByteSliceGuard
    {
    public:
        MdByteSliceGuard() noexcept = default;

        explicit MdByteSliceGuard(MdByteSlice slice) noexcept
            : m_slice(slice)
        {
        }

        ~MdByteSliceGuard() noexcept
        {
            Reset();
        }

        MdByteSliceGuard(MdByteSliceGuard const&) = delete;
        MdByteSliceGuard& operator=(MdByteSliceGuard const&) = delete;

        MdByteSliceGuard(MdByteSliceGuard&& other) noexcept
            : m_slice(other.Release())
        {
        }

        MdByteSliceGuard& operator=(MdByteSliceGuard&& other) noexcept
        {
            if (this != &other)
            {
                Reset();
                m_slice = other.Release();
            }
            return *this;
        }

        void Reset() noexcept
        {
            if (m_slice.ptr != nullptr || m_slice.cap != 0u)
            {
                md_core_free_slice(m_slice);
            }
            m_slice = MdByteSlice{ nullptr, 0u, 0u };
        }

        MdByteSlice* ResetAndGetPtr() noexcept
        {
            Reset();
            return &m_slice;
        }

        MdByteSlice Release() noexcept
        {
            MdByteSlice out = m_slice;
            m_slice = MdByteSlice{ nullptr, 0u, 0u };
            return out;
        }

        MdByteSlice const& Get() const noexcept { return m_slice; }
        uint8_t const* Data() const noexcept { return m_slice.ptr; }
        size_t Size() const noexcept { return m_slice.len; }
        bool Empty() const noexcept { return m_slice.ptr == nullptr || m_slice.len == 0u; }
        bool HasValue() const noexcept { return m_slice.ptr != nullptr; }

        std::string ToString() const
        {
            if (m_slice.ptr == nullptr || m_slice.len == 0u)
            {
                return {};
            }
            return std::string(reinterpret_cast<char const*>(m_slice.ptr), m_slice.len);
        }

    private:
        MdByteSlice m_slice{ nullptr, 0u, 0u };
    };

    // =========================================================================
    // RustSynergyBridge (Move-Only, Non-Copyable, Mutex-Guarded RAII Wrapper)
    // =========================================================================

    class RustSynergyBridge
    {
    public:
        using InjectReadyFn = std::function<void()>;
        using DdcExecuteFn = std::function<bool(
            std::string_view /*displayKey*/,
            uint8_t /*vcpCode*/,
            uint16_t /*value*/,
            std::string& /*outError*/)>;
        using SnapshotChangedFn = std::function<void(uint64_t /*newGeneration*/)>;

        RustSynergyBridge()
            : m_cbCtx(std::make_unique<CallbackContext>())
        {
        }

        ~RustSynergyBridge() noexcept
        {
            Shutdown();
        }

        RustSynergyBridge(RustSynergyBridge const&) = delete;
        RustSynergyBridge& operator=(RustSynergyBridge const&) = delete;

        RustSynergyBridge(RustSynergyBridge&& other) noexcept
        {
            std::lock_guard<std::recursive_mutex> lk(other.m_mutex);
            m_handle = other.m_handle;
            m_localHostId = std::move(other.m_localHostId);
            m_cbCtx = std::move(other.m_cbCtx);
            other.m_handle = nullptr;
        }

        RustSynergyBridge& operator=(RustSynergyBridge&& other) noexcept
        {
            if (this != &other)
            {
                std::scoped_lock lk(m_mutex, other.m_mutex);
                ShutdownLocked();
                m_handle = other.m_handle;
                m_localHostId = std::move(other.m_localHostId);
                m_cbCtx = std::move(other.m_cbCtx);
                other.m_handle = nullptr;
            }
            return *this;
        }

        void SetInjectReadyCallback(InjectReadyFn cb)
        {
            std::lock_guard<std::recursive_mutex> lk(m_mutex);
            EnsureCallbackContextLocked();
            std::lock_guard<std::mutex> clk(m_cbCtx->mutex);
            m_cbCtx->onInjectReady = std::move(cb);
        }

        void SetDdcExecuteCallback(DdcExecuteFn cb)
        {
            std::lock_guard<std::recursive_mutex> lk(m_mutex);
            EnsureCallbackContextLocked();
            std::lock_guard<std::mutex> clk(m_cbCtx->mutex);
            m_cbCtx->ddcExecute = std::move(cb);
        }

        void SetSnapshotChangedCallback(SnapshotChangedFn cb)
        {
            std::lock_guard<std::recursive_mutex> lk(m_mutex);
            EnsureCallbackContextLocked();
            std::lock_guard<std::mutex> clk(m_cbCtx->mutex);
            m_cbCtx->onSnapshotChanged = std::move(cb);
        }

        std::string LastDdcError() const
        {
            std::lock_guard<std::recursive_mutex> lk(m_mutex);
            if (!m_cbCtx) return {};
            std::lock_guard<std::mutex> clk(m_cbCtx->mutex);
            return m_cbCtx->lastDdcError;
        }

        bool Initialize(
            std::string_view hostId,
            std::string_view hostName = "MiDisplay-Windows",
            std::string_view osTag = "windows",
            std::string_view dataDir = {},
            uint8_t initialAgentAuthLevel = static_cast<uint8_t>(MD_AGENT_AUTH_OFF),
            uint64_t capabilityFlags = 0u) noexcept
        {
            try
            {
                std::string const canonHostId = CanonicalizeHostId(hostId);
                std::string const hostNameStr = hostName.empty() ? std::string("MiDisplay-Windows") : std::string(hostName);
                std::string const osTagStr = osTag.empty() ? std::string("windows") : std::string(osTag);
                std::string const dataDirStr(dataDir);

                std::lock_guard<std::recursive_mutex> lk(m_mutex);
                ShutdownLocked();
                EnsureCallbackContextLocked();

                MdShellVTable vtable{};
                vtable.struct_size = sizeof(MdShellVTable);
                vtable.seal_secret = nullptr;
                vtable.unseal_secret = nullptr;
                vtable.ddc_execute = &RustSynergyBridge::DdcExecuteTrampoline;
                vtable.clipboard_write = nullptr;

                MdCoreCallbacks cbs{};
                cbs.user_data = m_cbCtx.get();
                cbs.on_snapshot_changed = &RustSynergyBridge::OnSnapshotChangedTrampoline;
                cbs.on_inject_ready = &RustSynergyBridge::OnInjectReadyTrampoline;
                cbs.on_log = nullptr;
                cbs.apply_socket_qos = nullptr;
                cbs.now_mono_us_override = nullptr;
                cbs.shell_vtable = &vtable;

                MdCoreConfig cfg{};
                cfg.abi_version = MD_CORE_ABI_VERSION;
                cfg.host_id_utf8 = canonHostId.c_str();
                cfg.host_name_utf8 = hostNameStr.c_str();
                cfg.os_tag_utf8 = osTagStr.c_str();
                cfg.data_dir_utf8 = dataDirStr.empty() ? nullptr : dataDirStr.c_str();
                cfg.capability_flags = capabilityFlags;
                cfg.discovery_udp_port = 0u;
                cfg.control_tcp_port = 0u;
                cfg.bulk_tcp_port = 0u;
                cfg.media_udp_port = 0u;
                cfg.agent_auth_level = initialAgentAuthLevel;

                MdCoreRuntime* created = nullptr;
                if (md_core_create(&cfg, cbs, &created) != MD_OK || created == nullptr)
                {
                    return false;
                }
                m_handle = created;
                m_localHostId = canonHostId;
                return true;
            }
            catch (...)
            {
                return false;
            }
        }

        void Shutdown() noexcept
        {
            std::lock_guard<std::recursive_mutex> lk(m_mutex);
            ShutdownLocked();
        }

        bool IsInitialized() const noexcept
        {
            std::lock_guard<std::recursive_mutex> lk(m_mutex);
            return m_handle != nullptr;
        }

        MdCoreRuntime* RawHandle() const noexcept
        {
            std::lock_guard<std::recursive_mutex> lk(m_mutex);
            return m_handle;
        }

        std::string LocalHostId() const
        {
            std::lock_guard<std::recursive_mutex> lk(m_mutex);
            return m_localHostId;
        }

        // =====================================================================
        // M5 Symmetric KVM Methods
        // =====================================================================

        bool SetEngineV3Enabled(bool enabled) noexcept
        {
            std::lock_guard<std::recursive_mutex> lk(m_mutex);
            if (m_handle == nullptr) return false;
            return md_kvm_set_engine_v3_enabled(m_handle, enabled ? 1u : 0u) == MD_OK;
        }

        bool SetPoolMode(uint8_t mode) noexcept
        {
            return DispatchIntent(
                MD_INTENT_KVM_SET_POOL_MODE,
                static_cast<uint32_t>(MD_INTENT_ORIGIN_LOCAL_UI),
                {},
                static_cast<int64_t>(mode),
                0) == MD_OK;
        }

        bool FocusHost(std::string_view hostId) noexcept
        {
            try
            {
                std::string const canon = CanonicalizeHostId(hostId);
                return DispatchIntent(
                    MD_INTENT_KVM_FOCUS_HOST,
                    static_cast<uint32_t>(MD_INTENT_ORIGIN_LOCAL_UI),
                    canon,
                    0,
                    0) == MD_OK;
            }
            catch (...)
            {
                return false;
            }
        }

        bool SetPollingRateHz(uint16_t hz) noexcept
        {
            return DispatchIntent(
                MD_INTENT_KVM_SET_POLLING_RATE,
                static_cast<uint32_t>(MD_INTENT_ORIGIN_LOCAL_UI),
                {},
                static_cast<int64_t>(hz),
                0) == MD_OK;
        }

        bool RegisterPeer(std::string_view hostId, uint8_t osKind) noexcept
        {
            try
            {
                std::string const canon = CanonicalizeHostId(hostId);
                std::lock_guard<std::recursive_mutex> lk(m_mutex);
                if (m_handle == nullptr) return false;
                return md_kvm_register_peer(m_handle, canon.c_str(), osKind) == MD_OK;
            }
            catch (...)
            {
                return false;
            }
        }

        bool UnregisterPeer(std::string_view hostId) noexcept
        {
            try
            {
                std::string const canon = CanonicalizeHostId(hostId);
                std::lock_guard<std::recursive_mutex> lk(m_mutex);
                if (m_handle == nullptr) return false;
                return md_kvm_unregister_peer(m_handle, canon.c_str()) == MD_OK;
            }
            catch (...)
            {
                return false;
            }
        }

        bool UpdatePeerRtt(
            std::string_view hostId,
            uint32_t rttUs,
            bool wired,
            uint16_t lossPermille = 0u) noexcept
        {
            try
            {
                std::string const canon = CanonicalizeHostId(hostId);
                std::lock_guard<std::recursive_mutex> lk(m_mutex);
                if (m_handle == nullptr) return false;
                return md_kvm_update_peer_rtt(
                    m_handle,
                    canon.c_str(),
                    rttUs,
                    wired ? 1u : 0u,
                    lossPermille) == MD_OK;
            }
            catch (...)
            {
                return false;
            }
        }

        MdHookDisposition OnLocalHidEvent(MdLocalHidEvent const& ev) noexcept
        {
            std::lock_guard<std::recursive_mutex> lk(m_mutex);
            if (m_handle == nullptr)
            {
                return MD_HOOK_PASS_THROUGH;
            }
            return md_kvm_on_local_hid_event(m_handle, &ev);
        }

        // Returns true on MD_OK (out resized to popped event count, possibly 0 when empty);
        // returns false if uninitialized or if the FFI call failed.
        bool PopInjectBatch(std::vector<MdInjectEvent>& out, uint32_t maxCount = 128u)
        {
            out.clear();
            if (maxCount == 0u)
            {
                return true;
            }
            std::lock_guard<std::recursive_mutex> lk(m_mutex);
            if (m_handle == nullptr)
            {
                return false;
            }
            out.resize(static_cast<size_t>(maxCount));
            uint32_t popped = 0u;
            MdStatus const st = md_kvm_pop_inject_batch(m_handle, out.data(), maxCount, &popped);
            if (st != MD_OK)
            {
                out.clear();
                return false;
            }
            out.resize(static_cast<size_t>(popped));
            return true;
        }

        bool IngestRemoteBatch(
            std::string_view sourceHostId,
            uint8_t const* data,
            size_t len,
            int64_t nowMonoUs) noexcept
        {
            if (len > 0u && data == nullptr) return false;
            try
            {
                std::string const canon = CanonicalizeHostId(sourceHostId);
                std::lock_guard<std::recursive_mutex> lk(m_mutex);
                if (m_handle == nullptr) return false;
                return md_kvm_ingest_remote_batch(
                    m_handle,
                    canon.c_str(),
                    data,
                    len,
                    nowMonoUs) == MD_OK;
            }
            catch (...)
            {
                return false;
            }
        }

        bool IngestMdk1(
            std::string_view sourceHostId,
            uint8_t const* data,
            size_t len,
            int64_t nowMonoUs) noexcept
        {
            if (len > 0u && data == nullptr) return false;
            try
            {
                std::string const canon = CanonicalizeHostId(sourceHostId);
                std::lock_guard<std::recursive_mutex> lk(m_mutex);
                if (m_handle == nullptr) return false;
                return md_kvm_ingest_mdk1(
                    m_handle,
                    canon.c_str(),
                    data,
                    len,
                    nowMonoUs) == MD_OK;
            }
            catch (...)
            {
                return false;
            }
        }

        bool Tick(int64_t nowMonoUs, int64_t nowUnifiedUs) noexcept
        {
            std::lock_guard<std::recursive_mutex> lk(m_mutex);
            if (m_handle == nullptr) return false;
            return md_kvm_tick(m_handle, nowMonoUs, nowUnifiedUs) == MD_OK;
        }

        bool HidMapLookupJson(std::string_view reqJson, std::string& outJson)
        {
            outJson.clear();
            if (reqJson.empty()) return false;
            std::lock_guard<std::recursive_mutex> lk(m_mutex);
            if (m_handle == nullptr) return false;
            MdByteSliceGuard guard;
            MdStatus const st = md_kvm_hid_map_lookup_json(
                m_handle,
                reinterpret_cast<uint8_t const*>(reqJson.data()),
                reqJson.size(),
                guard.ResetAndGetPtr());
            if (st != MD_OK)
            {
                return false;
            }
            outJson = guard.ToString();
            return true;
        }

        // =====================================================================
        // M3 / M4 DisplaySync Methods
        // =====================================================================

        bool DisplayCommandJson(std::string_view reqJson, std::string& outJson)
        {
            outJson.clear();
            if (reqJson.empty()) return false;
            std::lock_guard<std::recursive_mutex> lk(m_mutex);
            if (m_handle == nullptr) return false;
            MdByteSliceGuard guard;
            MdStatus const st = md_display_command_json(
                m_handle,
                reinterpret_cast<uint8_t const*>(reqJson.data()),
                reqJson.size(),
                guard.ResetAndGetPtr());
            if (st != MD_OK)
            {
                return false;
            }
            outJson = guard.ToString();
            return true;
        }

        // =====================================================================
        // Phase 5 AI Agent Safety Gate & Snapshot POD Methods
        // =====================================================================

        bool ReadSnapshotPod(MdCoreSnapshotPod& outPod) const noexcept
        {
            outPod = MdCoreSnapshotPod{};
            std::lock_guard<std::recursive_mutex> lk(m_mutex);
            if (m_handle == nullptr) return false;
            return md_core_read_snapshot_pod(m_handle, &outPod) == MD_OK;
        }

        bool NotifySensitiveBoundary(
            uint8_t boundaryKind,
            std::string_view detail,
            int64_t nowMonoUs) noexcept
        {
            std::lock_guard<std::recursive_mutex> lk(m_mutex);
            if (m_handle == nullptr) return false;
            uint8_t const* ptr = detail.empty()
                ? nullptr
                : reinterpret_cast<uint8_t const*>(detail.data());
            return md_agent_notify_sensitive_boundary(
                m_handle,
                boundaryKind,
                ptr,
                detail.size(),
                nowMonoUs) == MD_OK;
        }

        MdStatus SubmitAgentInput(
            uint64_t leaseId,
            uint64_t actorShortId,
            MdLocalHidEvent const& ev,
            int64_t nowMonoUs) noexcept
        {
            std::lock_guard<std::recursive_mutex> lk(m_mutex);
            if (m_handle == nullptr) return MD_ERR_NOT_INITIALIZED;
            return md_agent_submit_input(m_handle, leaseId, actorShortId, &ev, nowMonoUs);
        }

        bool ExportAuditJsonl(std::string& outJsonl)
        {
            outJsonl.clear();
            std::lock_guard<std::recursive_mutex> lk(m_mutex);
            if (m_handle == nullptr) return false;
            MdByteSliceGuard guard;
            MdStatus const st = md_agent_export_audit_jsonl(m_handle, guard.ResetAndGetPtr());
            if (st != MD_OK)
            {
                return false;
            }
            outJsonl = guard.ToString();
            return true;
        }

        bool VerifyAuditJsonl(std::string_view jsonl, uint32_t& outValidCount) noexcept
        {
            outValidCount = 0u;
            std::lock_guard<std::recursive_mutex> lk(m_mutex);
            if (m_handle == nullptr) return false;
            uint8_t const* ptr = jsonl.empty()
                ? nullptr
                : reinterpret_cast<uint8_t const*>(jsonl.data());
            return md_agent_verify_audit_jsonl(
                m_handle,
                ptr,
                jsonl.size(),
                &outValidCount) == MD_OK;
        }

        MdStatus DispatchIntent(
            MdIntentKind kind,
            uint32_t flags,
            std::string_view payloadJson = {},
            int64_t intArg0 = 0,
            int64_t intArg1 = 0) noexcept
        {
            std::lock_guard<std::recursive_mutex> lk(m_mutex);
            if (m_handle == nullptr) return MD_ERR_NOT_INITIALIZED;
            MdIntent intent{};
            intent.kind = static_cast<uint32_t>(kind);
            intent.flags = flags;
            intent.int_arg0 = intArg0;
            intent.int_arg1 = intArg1;
            intent.payload_ptr = payloadJson.empty()
                ? nullptr
                : reinterpret_cast<uint8_t const*>(payloadJson.data());
            intent.payload_len = payloadJson.size();
            return md_core_dispatch_intent(m_handle, &intent);
        }

    private:
        struct CallbackContext
        {
            mutable std::mutex mutex;
            InjectReadyFn onInjectReady;
            DdcExecuteFn ddcExecute;
            SnapshotChangedFn onSnapshotChanged;
            std::string lastDdcError;
        };

        void EnsureCallbackContextLocked()
        {
            if (!m_cbCtx)
            {
                m_cbCtx = std::make_unique<CallbackContext>();
            }
        }

        void ShutdownLocked() noexcept
        {
            MdCoreRuntime* const live = std::exchange(m_handle, nullptr);
            if (live != nullptr)
            {
                (void)md_core_shutdown(live);
                md_core_destroy(live);
            }
        }

        static void OnInjectReadyTrampoline(void* userData) noexcept
        {
            auto* ctx = static_cast<CallbackContext*>(userData);
            if (ctx == nullptr) return;
            try
            {
                InjectReadyFn cb;
                {
                    std::lock_guard<std::mutex> clk(ctx->mutex);
                    cb = ctx->onInjectReady;
                }
                if (cb)
                {
                    cb();
                }
            }
            catch (...)
            {
            }
        }

        static void OnSnapshotChangedTrampoline(void* userData, uint64_t newGeneration) noexcept
        {
            auto* ctx = static_cast<CallbackContext*>(userData);
            if (ctx == nullptr) return;
            try
            {
                SnapshotChangedFn cb;
                {
                    std::lock_guard<std::mutex> clk(ctx->mutex);
                    cb = ctx->onSnapshotChanged;
                }
                if (cb)
                {
                    cb(newGeneration);
                }
            }
            catch (...)
            {
            }
        }

        static int32_t DdcExecuteTrampoline(
            void* userData,
            char const* displayKeyUtf8,
            uint8_t vcpCode,
            uint16_t value) noexcept
        {
            auto* ctx = static_cast<CallbackContext*>(userData);
            if (ctx == nullptr || displayKeyUtf8 == nullptr)
            {
                return -1;
            }
            try
            {
                DdcExecuteFn cb;
                {
                    std::lock_guard<std::mutex> clk(ctx->mutex);
                    cb = ctx->ddcExecute;
                }
                if (!cb)
                {
                    std::lock_guard<std::mutex> clk(ctx->mutex);
                    ctx->lastDdcError = "ddc_execute callback not registered";
                    return -1;
                }
                std::string err;
                bool const ok = cb(std::string_view(displayKeyUtf8), vcpCode, value, err);
                {
                    std::lock_guard<std::mutex> clk(ctx->mutex);
                    ctx->lastDdcError = ok ? std::string{} : std::move(err);
                }
                return ok ? 0 : -1;
            }
            catch (...)
            {
                return -1;
            }
        }

        mutable std::recursive_mutex m_mutex;
        MdCoreRuntime* m_handle{ nullptr };
        std::string m_localHostId;
        std::unique_ptr<CallbackContext> m_cbCtx;
    };
} // namespace MiDisplay::Synergy
