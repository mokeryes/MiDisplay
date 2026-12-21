#pragma once

// MiDisplay Phase 2 — Cross-platform C++17/C++20 header-only RAII bridge for core-rs M6
// (4-layer loop-free clipboard FSM, 4-quadrant isolated cross-screen drag coordinator,
// TCP 49529 3-class DRR bulk scheduler, transfer snapshots, and cross-platform path safety).
//
// Design invariants:
// 1. Header-only, zero extra DLL dependencies, compatible with MSVC (/std:c++17 & /std:c++20 /W4 /MD)
//    and macOS/POSIX host tests (clang++ -std=c++20 -Wall -Wextra -Werror).
// 2. Pure bridge methods have zero Win32 hard dependency; monotonic microsecond clock uses
//    overflow-safe QueryPerformanceCounter on Win32 and std::chrono::steady_clock on POSIX.
// 3. Every Rust-allocated MdByteSlice is owned by MdByteSliceGuard and freed via md_core_free_slice.
// 4. Never link core-rs into MiDisplayInputService.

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

#include <chrono>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ClipboardAndFileSync
{
    inline bool TransformRustFileChunk(std::vector<uint8_t> const& src, bool decode, std::vector<uint8_t>& out)
    {
        if (src.size() > 262144u + 41u) return false;
        out.resize(decode ? 262144u + 4u : src.size() + 37u);
        size_t const n = md_file_chunk_v3(src.data(), src.size(), out.data(), out.size(), decode ? 1u : 0u);
        out.resize(n);
        return n != 0;
    }

    inline constexpr uint64_t kCapClipboardTextImage = (1ull << 9);
    inline constexpr uint64_t kCapFilePullStream = (1ull << 10);
    inline constexpr uint64_t kCapCrossScreenDrag = (1ull << 11);

#ifndef MIDISPLAY_TRANSFER_ENGINE_TYPES_DEFINED
#define MIDISPLAY_TRANSFER_ENGINE_TYPES_DEFINED
    enum class TransferEngineBackend : uint8_t
    {
        Legacy = 0,
        RustCoreV3 = 1,
    };

    enum class NegotiatedTransferProtocol : uint8_t
    {
        Unknown = 0,
        V2Legacy = 2,
        V3RustBlake3Lz4 = 3,
    };
#endif

    inline char const* TransferEngineBackendName(TransferEngineBackend backend) noexcept
    {
        return (backend == TransferEngineBackend::Legacy) ? "legacy" : "rust_core_v3";
    }

    inline TransferEngineBackend ParseTransferEngineBackendValue(
        std::string_view raw,
        TransferEngineBackend fallback = TransferEngineBackend::RustCoreV3) noexcept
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

        if (equalsIgnoreCase(raw, "legacy")
            || equalsIgnoreCase(raw, "v2")
            || equalsIgnoreCase(raw, "0")
            || equalsIgnoreCase(raw, "false")
            || equalsIgnoreCase(raw, "off"))
        {
            return TransferEngineBackend::Legacy;
        }
        if (equalsIgnoreCase(raw, "rust")
            || equalsIgnoreCase(raw, "rustcorev3")
            || equalsIgnoreCase(raw, "rust_core_v3")
            || equalsIgnoreCase(raw, "v3")
            || equalsIgnoreCase(raw, "1")
            || equalsIgnoreCase(raw, "true")
            || equalsIgnoreCase(raw, "on"))
        {
            return TransferEngineBackend::RustCoreV3;
        }
        return fallback;
    }

    inline TransferEngineBackend ResolveTransferEngineBackendFromEnv(
        TransferEngineBackend fallback = TransferEngineBackend::RustCoreV3) noexcept
    {
#ifdef _WIN32
        char* rawVal = nullptr;
        size_t rawLen = 0u;
        if (_dupenv_s(&rawVal, &rawLen, "MIDISPLAY_TRANSFER_ENGINE") != 0 || rawVal == nullptr)
        {
            return fallback;
        }
        std::string_view const view = (rawLen > 0u && rawVal[rawLen - 1u] == '\0')
            ? std::string_view(rawVal, rawLen - 1u)
            : std::string_view(rawVal);
        TransferEngineBackend const parsed = ParseTransferEngineBackendValue(view, fallback);
        std::free(rawVal);
        return parsed;
#else
        char const* envVal = std::getenv("MIDISPLAY_TRANSFER_ENGINE");
        if (envVal == nullptr || envVal[0] == '\0')
        {
            return fallback;
        }
        return ParseTransferEngineBackendValue(std::string_view(envVal), fallback);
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
        double const fracUs = (static_cast<double>(rem) * static_cast<double>(kUsPerSec))
            / static_cast<double>(freqHz);
        return secs * kUsPerSec + static_cast<int64_t>(fracUs);
    }

    // Move-only RAII guard that releases Rust-owned MdByteSlice buffers via md_core_free_slice.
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

        std::vector<uint8_t> ToBytes() const
        {
            if (m_slice.ptr == nullptr || m_slice.len == 0u)
            {
                return {};
            }
            return std::vector<uint8_t>(m_slice.ptr, m_slice.ptr + m_slice.len);
        }

    private:
        MdByteSlice m_slice{ nullptr, 0u, 0u };
    };

    class RustClipboardFileBridge
    {
    public:
        struct DrrFrame
        {
            uint8_t priority{ 0 };
            uint32_t flowId{ 0 };
            std::vector<uint8_t> data;
        };

        RustClipboardFileBridge() noexcept = default;

        ~RustClipboardFileBridge() noexcept
        {
            Shutdown();
        }

        RustClipboardFileBridge(RustClipboardFileBridge const&) = delete;
        RustClipboardFileBridge& operator=(RustClipboardFileBridge const&) = delete;

        RustClipboardFileBridge(RustClipboardFileBridge&& other) noexcept
        {
            std::lock_guard<std::mutex> lock(other.m_mutex);
            m_handle = other.m_handle;
            other.m_handle = nullptr;
        }

        RustClipboardFileBridge& operator=(RustClipboardFileBridge&& other) noexcept
        {
            if (this != &other)
            {
                std::scoped_lock lock(m_mutex, other.m_mutex);
                ShutdownLocked();
                m_handle = other.m_handle;
                other.m_handle = nullptr;
            }
            return *this;
        }

        static int64_t CurrentMonotonicUs() noexcept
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

        bool Initialize(
            std::string const& hostId,
            std::string const& hostName,
            std::string const& osTag = "windows",
            bool v3Enabled = true) noexcept
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            ShutdownLocked();

            MdCoreConfig cfg{};
            cfg.abi_version = MD_CORE_ABI_VERSION;
            cfg.host_id_utf8 = hostId.empty() ? nullptr : hostId.c_str();
            cfg.host_name_utf8 = hostName.empty() ? nullptr : hostName.c_str();
            cfg.os_tag_utf8 = osTag.empty() ? "windows" : osTag.c_str();
            cfg.data_dir_utf8 = nullptr;
            cfg.capability_flags = kCapClipboardTextImage
                | kCapCrossScreenDrag
                | (v3Enabled ? kCapFilePullStream : 0ull);
            cfg.discovery_udp_port = 0u;
            cfg.control_tcp_port = 0u;
            cfg.bulk_tcp_port = 0u;
            cfg.media_udp_port = 0u;
            cfg.agent_auth_level = static_cast<uint8_t>(MD_AGENT_AUTH_OFF);

            MdCoreCallbacks callbacks{};
            MdCoreRuntime* created = nullptr;
            if (md_core_create(&cfg, callbacks, &created) != MD_OK || created == nullptr)
            {
                return false;
            }
            if (!v3Enabled && md_transfer_set_v3_enabled(created, 0u) != MD_OK)
            {
                (void)md_core_shutdown(created);
                md_core_destroy(created);
                return false;
            }
            m_handle = created;
            return true;
        }

        void Shutdown() noexcept
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            ShutdownLocked();
        }

        bool IsInitialized() const noexcept
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            return m_handle != nullptr;
        }

        MdCoreRuntime* RawHandle() const noexcept
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            return m_handle;
        }

        bool SetTransferEngineV3Enabled(bool enabled) noexcept
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_handle == nullptr) return false;
            return md_transfer_set_v3_enabled(m_handle, enabled ? 1u : 0u) == MD_OK;
        }

        bool IsTransferEngineV3Enabled() const noexcept
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_handle == nullptr) return false;
            return md_transfer_is_v3_enabled(m_handle) != 0u;
        }

        NegotiatedTransferProtocol NegotiateProtocol(uint64_t peerCapabilityFlags) const noexcept
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_handle == nullptr)
            {
                return NegotiatedTransferProtocol::Unknown;
            }
            uint8_t const mode = md_transfer_negotiate_protocol(m_handle, peerCapabilityFlags);
            if (mode == 3u) return NegotiatedTransferProtocol::V3RustBlake3Lz4;
            if (mode == 2u) return NegotiatedTransferProtocol::V2Legacy;
            return NegotiatedTransferProtocol::Unknown;
        }

        bool SetClipboardSyncEnabled(bool enabled) noexcept
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_handle == nullptr) return false;
            MdIntent intent{};
            intent.kind = static_cast<uint32_t>(MD_INTENT_CLIPBOARD_SET_ENABLED);
            intent.flags = static_cast<uint32_t>(MD_INTENT_ORIGIN_LOCAL_UI);
            intent.int_arg0 = enabled ? 1 : 0;
            intent.int_arg1 = 0;
            intent.payload_ptr = nullptr;
            intent.payload_len = 0u;
            return md_core_dispatch_intent(m_handle, &intent) == MD_OK;
        }

        bool CancelTransfer(uint64_t transferId) noexcept
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_handle == nullptr) return false;
            MdIntent intent{};
            intent.kind = static_cast<uint32_t>(MD_INTENT_FILE_TRANSFER_CANCEL);
            intent.flags = static_cast<uint32_t>(MD_INTENT_ORIGIN_LOCAL_UI);
            intent.int_arg0 = static_cast<int64_t>(transferId);
            intent.int_arg1 = 0;
            intent.payload_ptr = nullptr;
            intent.payload_len = 0u;
            return md_core_dispatch_intent(m_handle, &intent) == MD_OK;
        }

        std::optional<std::string> ObserveLocalClipboardJson(
            std::string_view reqJson,
            int64_t nowMonoUs) noexcept
        {
            if (reqJson.empty()) return std::nullopt;
            try
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_handle == nullptr) return std::nullopt;
                MdByteSliceGuard outGuard;
                MdStatus const st = md_clipboard_observe_local_json(
                    m_handle,
                    reinterpret_cast<uint8_t const*>(reqJson.data()),
                    reqJson.size(),
                    nowMonoUs,
                    outGuard.ResetAndGetPtr());
                if (st != MD_OK || !outGuard.HasValue())
                {
                    return std::nullopt;
                }
                return outGuard.ToString();
            }
            catch (...)
            {
                return std::nullopt;
            }
        }

        std::optional<std::string> ObserveLocalText(
            std::string_view text,
            std::vector<std::string> const& formats = {},
            std::optional<bool> historyAllowed = std::nullopt,
            std::optional<uint64_t> changeCount = std::nullopt,
            int64_t nowMonoUs = CurrentMonotonicUs()) noexcept
        {
            try
            {
                std::string json;
                json.reserve(text.size() + 128u);
                json.append("{\"formats\":[");
                for (size_t i = 0; i < formats.size(); ++i)
                {
                    if (i > 0u) json.push_back(',');
                    json.push_back('"');
                    json.append(EscapeJsonString(formats[i]));
                    json.push_back('"');
                }
                json.push_back(']');
                if (historyAllowed.has_value())
                {
                    json.append(",\"history_allowed\":");
                    json.append(*historyAllowed ? "true" : "false");
                }
                if (changeCount.has_value())
                {
                    json.append(",\"change_count\":");
                    json.append(std::to_string(*changeCount));
                }
                json.append(",\"payload\":{\"kind\":\"text\",\"text\":\"");
                json.append(EscapeJsonString(text));
                json.append("\"}}");
                return ObserveLocalClipboardJson(json, nowMonoUs);
            }
            catch (...)
            {
                return std::nullopt;
            }
        }

        std::optional<std::string> IngestRemoteClipboardJson(
            std::string_view reqJson,
            int64_t nowMonoUs) noexcept
        {
            if (reqJson.empty()) return std::nullopt;
            try
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_handle == nullptr) return std::nullopt;
                MdByteSliceGuard outGuard;
                MdStatus const st = md_clipboard_ingest_remote_json(
                    m_handle,
                    reinterpret_cast<uint8_t const*>(reqJson.data()),
                    reqJson.size(),
                    nowMonoUs,
                    outGuard.ResetAndGetPtr());
                if (st != MD_OK || !outGuard.HasValue())
                {
                    return std::nullopt;
                }
                return outGuard.ToString();
            }
            catch (...)
            {
                return std::nullopt;
            }
        }

        std::optional<std::string> IngestRemoteText(
            std::string_view originHostId,
            uint64_t logicalClock,
            std::string_view text,
            std::optional<uint64_t> expectedChangeCount = std::nullopt,
            int64_t nowMonoUs = CurrentMonotonicUs()) noexcept
        {
            try
            {
                std::string json;
                json.reserve(originHostId.size() + text.size() + 128u);
                json.append("{\"kind\":\"text\",\"origin_host_id\":\"");
                json.append(EscapeJsonString(originHostId));
                json.append("\",\"logical_clock\":");
                json.append(std::to_string(logicalClock));
                json.append(",\"text\":\"");
                json.append(EscapeJsonString(text));
                json.push_back('"');
                if (expectedChangeCount.has_value())
                {
                    json.append(",\"expected_change_count\":");
                    json.append(std::to_string(*expectedChangeCount));
                }
                json.push_back('}');
                return IngestRemoteClipboardJson(json, nowMonoUs);
            }
            catch (...)
            {
                return std::nullopt;
            }
        }

        bool ClearRemoteFileIndex() noexcept
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_handle == nullptr) return false;
            return md_clipboard_clear_remote_file_index(m_handle) == MD_OK;
        }

        std::optional<std::string> ValidateFileToken(
            std::string_view tokenHex,
            int64_t nowMonoUs) noexcept
        {
            if (tokenHex.empty()) return std::nullopt;
            try
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_handle == nullptr) return std::nullopt;
                MdByteSliceGuard outGuard;
                MdStatus const st = md_clipboard_validate_file_token(
                    m_handle,
                    reinterpret_cast<uint8_t const*>(tokenHex.data()),
                    tokenHex.size(),
                    nowMonoUs,
                    outGuard.ResetAndGetPtr());
                if (st != MD_OK || !outGuard.HasValue())
                {
                    return std::nullopt;
                }
                return outGuard.ToString();
            }
            catch (...)
            {
                return std::nullopt;
            }
        }

        std::optional<std::string> AuthorizeOutboundDragJson(
            std::string_view reqJson,
            int64_t nowMonoUs) noexcept
        {
            if (reqJson.empty()) return std::nullopt;
            try
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_handle == nullptr) return std::nullopt;
                MdByteSliceGuard outGuard;
                MdStatus const st = md_drag_authorize_outbound_json(
                    m_handle,
                    reinterpret_cast<uint8_t const*>(reqJson.data()),
                    reqJson.size(),
                    nowMonoUs,
                    outGuard.ResetAndGetPtr());
                if (st != MD_OK || !outGuard.HasValue())
                {
                    return std::nullopt;
                }
                return outGuard.ToString();
            }
            catch (...)
            {
                return std::nullopt;
            }
        }

        std::optional<std::string> ValidateAndConsumeDragToken(
            std::string_view tokenHex,
            int64_t nowMonoUs) noexcept
        {
            if (tokenHex.empty()) return std::nullopt;
            try
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_handle == nullptr) return std::nullopt;
                MdByteSliceGuard outGuard;
                MdStatus const st = md_drag_validate_and_consume_token(
                    m_handle,
                    reinterpret_cast<uint8_t const*>(tokenHex.data()),
                    tokenHex.size(),
                    nowMonoUs,
                    outGuard.ResetAndGetPtr());
                if (st != MD_OK || !outGuard.HasValue())
                {
                    return std::nullopt;
                }
                return outGuard.ToString();
            }
            catch (...)
            {
                return std::nullopt;
            }
        }

        bool RevokeDrag(std::string_view dragId = {}) noexcept
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_handle == nullptr) return false;
            uint8_t const* ptr = dragId.empty()
                ? nullptr
                : reinterpret_cast<uint8_t const*>(dragId.data());
            return md_drag_revoke(m_handle, ptr, dragId.size()) == MD_OK;
        }

        bool UpsertTransferSummary(
            uint64_t transferId,
            uint32_t itemCount,
            uint64_t transferredBytes,
            uint64_t totalBytes) noexcept
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_handle == nullptr) return false;
            return md_transfer_upsert_summary(
                m_handle,
                transferId,
                itemCount,
                transferredBytes,
                totalBytes) == MD_OK;
        }

        bool RemoveTransferSummary(uint64_t transferId) noexcept
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_handle == nullptr) return false;
            return md_transfer_remove_summary(m_handle, transferId) == MD_OK;
        }

        bool EnqueueDrrBulk(
            uint8_t priority,
            uint32_t flowId,
            std::vector<uint8_t> const& data) noexcept
        {
            return EnqueueDrrBulk(
                priority,
                flowId,
                data.empty() ? nullptr : data.data(),
                data.size());
        }

        bool EnqueueDrrBulk(
            uint8_t priority,
            uint32_t flowId,
            uint8_t const* dataPtr,
            size_t dataLen) noexcept
        {
            if (dataLen > 0u && dataPtr == nullptr) return false;
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_handle == nullptr) return false;
            return md_transfer_drr_enqueue(m_handle, priority, flowId, dataPtr, dataLen) == MD_OK;
        }

        std::optional<DrrFrame> DequeueDrrBulk() noexcept
        {
            try
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_handle == nullptr) return std::nullopt;
                uint8_t priority = 0u;
                uint32_t flowId = 0u;
                MdByteSliceGuard dataGuard;
                MdStatus const st = md_transfer_drr_dequeue(
                    m_handle,
                    &priority,
                    &flowId,
                    dataGuard.ResetAndGetPtr());
                if (st != MD_OK || (!dataGuard.HasValue() && flowId == 0u))
                {
                    // Empty queue zeroes out_priority=0, out_flow_id=0, out_data={NULL,0,0}.
                    // Note: vec_into_md_byte_slice also emits {NULL,0,0} for zero-length payloads,
                    // so checking flowId==0 preserves round-tripping for non-zero flow IDs.
                    return std::nullopt;
                }
                DrrFrame frame{};
                frame.priority = priority;
                frame.flowId = flowId;
                frame.data = dataGuard.ToBytes();
                return frame;
            }
            catch (...)
            {
                return std::nullopt;
            }
        }

        bool CancelDrrFlow(uint32_t flowId) noexcept
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_handle == nullptr) return false;
            return md_transfer_drr_cancel_flow(m_handle, flowId) == MD_OK;
        }

        std::optional<MdCoreSnapshotPod> ReadSnapshotPod() const noexcept
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_handle == nullptr) return std::nullopt;
            MdCoreSnapshotPod pod{};
            if (md_core_read_snapshot_pod(m_handle, &pod) != MD_OK)
            {
                return std::nullopt;
            }
            return pod;
        }

        static std::optional<std::string> SanitizeRelativePath(std::string_view raw) noexcept
        {
            if (raw.empty()) return std::nullopt;
            try
            {
                MdByteSliceGuard outGuard;
                MdStatus const st = md_path_sanitize_relative(
                    reinterpret_cast<uint8_t const*>(raw.data()),
                    raw.size(),
                    outGuard.ResetAndGetPtr());
                if (st != MD_OK || !outGuard.HasValue())
                {
                    return std::nullopt;
                }
                return outGuard.ToString();
            }
            catch (...)
            {
                return std::nullopt;
            }
        }

        static std::optional<std::string> CommitStagingNoOverwrite(
            std::string_view stagingPath,
            std::string_view destDir,
            std::string_view desiredName) noexcept
        {
            if (stagingPath.empty() || destDir.empty() || desiredName.empty())
            {
                return std::nullopt;
            }
            try
            {
                MdByteSliceGuard outGuard;
                MdStatus const st = md_path_commit_staging_no_overwrite(
                    reinterpret_cast<uint8_t const*>(stagingPath.data()),
                    stagingPath.size(),
                    reinterpret_cast<uint8_t const*>(destDir.data()),
                    destDir.size(),
                    reinterpret_cast<uint8_t const*>(desiredName.data()),
                    desiredName.size(),
                    outGuard.ResetAndGetPtr());
                if (st != MD_OK || !outGuard.HasValue())
                {
                    return std::nullopt;
                }
                return outGuard.ToString();
            }
            catch (...)
            {
                return std::nullopt;
            }
        }

        static std::string EscapeJsonString(std::string_view input)
        {
            static constexpr char kHex[] = "0123456789abcdef";
            std::string out;
            out.reserve(input.size() + 8u);
            for (char ch : input)
            {
                unsigned char const uc = static_cast<unsigned char>(ch);
                switch (ch)
                {
                case '"':  out.append("\\\""); break;
                case '\\': out.append("\\\\"); break;
                case '\b': out.append("\\b"); break;
                case '\f': out.append("\\f"); break;
                case '\n': out.append("\\n"); break;
                case '\r': out.append("\\r"); break;
                case '\t': out.append("\\t"); break;
                default:
                    if (uc < 0x20u)
                    {
                        out.append("\\u00");
                        out.push_back(kHex[(uc >> 4u) & 0x0Fu]);
                        out.push_back(kHex[uc & 0x0Fu]);
                    }
                    else
                    {
                        out.push_back(ch);
                    }
                    break;
                }
            }
            return out;
        }

    private:
        void ShutdownLocked() noexcept
        {
            if (m_handle != nullptr)
            {
                (void)md_core_shutdown(m_handle);
                md_core_destroy(m_handle);
                m_handle = nullptr;
            }
        }

        mutable std::mutex m_mutex;
        MdCoreRuntime* m_handle{ nullptr };
    };
} // namespace ClipboardAndFileSync
