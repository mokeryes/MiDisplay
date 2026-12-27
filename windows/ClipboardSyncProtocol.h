#pragma once
#include "../core-rs/include/midisplay_core.h"

// MiDisplay Wave 3 统一剪贴板与无限大小索引式文件/文件夹流式传输核心（纯 C++20，零 Win32 依赖）。
// 严格对齐 synergy_clipboard_file_contract_v1.md（0x20..0x2A）：
// - Last-Copy-Wins 逻辑时钟仲裁、自写抑制守卫、RemoteFileIndex 瞬时失效
// - 0x20..0x2A 全部 JSON 与二进制负载编解码
// - 路径穿越拒绝 + Windows 非法字符/保留设备名清洗 + .DS_Store 过滤
// - <0.2ms 顶层 RemoteFileIndex 构建、并发目录统计、符号链接防环/防越界递归流式发送器
// - 磁盘余量预检（+16MB 安全余量）、.midisplay-part 原子暂存、流式 SHA-256 校验、Name (1) 永不覆盖命名
// - EWMA 速率/ETA 平滑与传输全程常驻胶囊状态机（小文件 1s / 普通文件 3s 完成停留）

#include "PeerProtocol.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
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

namespace ClipboardSync
{
    // —— 协议常量 ——
    inline constexpr size_t kInlineTextLimitBytes = 768u * 1024u;          // 768 KB
    inline constexpr size_t kSmallChunkSizeBytes = 64u * 1024u;            // 65536 B = 64 KB（多流并发/高优帧时防队头阻塞）
    inline constexpr size_t kChunkSizeBytes = 256u * 1024u;                // 262144 B = 256 KB（单流高速分片）
    inline constexpr uint64_t kSmallFilePriorityThresholdBytes = 32ULL * 1024ULL * 1024ULL; // 32 MB
    inline constexpr uint64_t kStreamBurstPriorityBytes = 2ULL * 1024ULL * 1024ULL;         // 2 MB 新流突发窗口
    inline constexpr size_t kMaxBulkQueuedFramesPerStream = 2u;            // 单流背压上限（2 帧）
    inline constexpr uint64_t kDiskSpaceSafetyMarginBytes = 16ULL * 1024ULL * 1024ULL; // 16 MB
    inline constexpr uint64_t kMaxClipboardBlobBytes = 256ULL * 1024ULL * 1024ULL;     // 256 MB 剪贴板内存安全上限
    inline constexpr uint64_t kFastTransferThresholdMs = 250;
    inline constexpr uint64_t kFastCompleteBannerHoldMs = 1000;
    inline constexpr uint64_t kProgressFeedbackIntervalMs = 200;
    inline constexpr uint64_t kCompleteBannerHoldMs = 3000;
    inline constexpr uint64_t kFailedBannerHoldMs = 6000;
    inline constexpr uint64_t kSenderCompleteAckTimeoutMs = 15000;
    inline constexpr uint64_t kManifestWaitTimeoutMs = 8000;               // W2: 0x25 发出后 8s Manifest 超时
    inline constexpr uint64_t kReceiveStallTimeoutMs = 20000;              // W1: Active 接收 20s 停滞超时（Paused 豁免）
    inline constexpr uint64_t kTombstoneTtlMs = 60000;                     // UI 终态墓碑防复活 TTL (60s)
    inline constexpr uint64_t kFileTokenTtlMs = 10ULL * 60ULL * 1000ULL;   // 16 槽多 Token TTL (10 min)
    inline constexpr size_t kMaxFileTokenSlots = 16u;
    inline constexpr size_t kMaxActiveSends = 4u;
    inline constexpr size_t kMaxActiveReceives = 4u;
    inline constexpr size_t kMaxTotalOngoingTransfers = 8u;
    inline constexpr size_t kMaxReceiveWriteQueueFrames = 16u;

    // =========================================================================
    // 1. C++20 跨平台 UTF-8 <-> std::filesystem::path 与时间/随机数工具
    // =========================================================================

    inline std::filesystem::path Utf8ToFsPath(std::string_view utf8)
    {
        std::u8string u8(reinterpret_cast<char8_t const*>(utf8.data()), utf8.size());
        return std::filesystem::path(u8);
    }

    inline std::string FsPathToUtf8(std::filesystem::path const& path)
    {
        auto u8 = path.u8string();
        return std::string(reinterpret_cast<char const*>(u8.data()), u8.size());
    }

    inline std::string GenerateRandomHex(size_t byteCount)
    {
        std::random_device rd;
        std::mt19937_64 gen(
            (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd()) ^
            static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::uniform_int_distribution<uint32_t> dist(0, 255);
        std::vector<uint8_t> buf(byteCount);
        for (size_t i = 0; i < byteCount; ++i)
        {
            buf[i] = static_cast<uint8_t>(dist(gen));
        }
        return PeerProtocol::BytesToHex(buf.data(), buf.size());
    }

    inline std::string GenerateTransferId()
    {
        return "tr-" + GenerateRandomHex(4);
    }

    inline std::string GenerateCapabilityToken()
    {
        return GenerateRandomHex(32); // 64 lowercase hex chars
    }

    inline std::string Sha256Hex(uint8_t const* data, size_t len)
    {
        auto digest = PeerProtocol::Sha256(data, len);
        return PeerProtocol::BytesToHex(digest);
    }

    inline std::string Sha256Hex(std::string_view text)
    {
        auto digest = PeerProtocol::Sha256(text);
        return PeerProtocol::BytesToHex(digest);
    }

    inline std::string ToLowerAscii(std::string_view s)
    {
        std::string out;
        out.reserve(s.size());
        for (unsigned char ch : s)
        {
            out.push_back(static_cast<char>(std::tolower(ch)));
        }
        return out;
    }

    inline int64_t FileTimeToUnixMs(std::filesystem::file_time_type ft) noexcept
    {
        try
        {
            auto sysNow = std::chrono::system_clock::now();
            auto fileNow = std::filesystem::file_time_type::clock::now();
            auto sysTime = std::chrono::time_point_cast<std::chrono::milliseconds>(
                sysNow + std::chrono::duration_cast<std::chrono::system_clock::duration>(ft - fileNow));
            return static_cast<int64_t>(sysTime.time_since_epoch().count());
        }
        catch (...)
        {
            return 0;
        }
    }

    inline void ApplyUnixMsMtimeBestEffort(std::filesystem::path const& target, int64_t mtimeMs) noexcept
    {
        if (mtimeMs <= 0) return;
        try
        {
            auto sysNow = std::chrono::system_clock::now();
            auto fileNow = std::filesystem::file_time_type::clock::now();
            auto targetSys = std::chrono::system_clock::time_point(std::chrono::milliseconds(mtimeMs));
            auto targetFile = fileNow + std::chrono::duration_cast<std::filesystem::file_time_type::duration>(targetSys - sysNow);
            std::error_code ec;
            std::filesystem::last_write_time(target, targetFile, ec);
        }
        catch (...)
        {
        }
    }

    // =========================================================================
    // 2. 0x20 .. 0x2A 线缆数据结构与 JSON / 二进制编解码
    // =========================================================================

    struct ClipboardTextPayload
    {
        uint64_t clock{ 0 };
        std::string originHostId;
        std::string text;

        bool operator==(ClipboardTextPayload const&) const = default;
    };

    struct ClipboardBlobStartPayload
    {
        uint64_t clock{ 0 };
        std::string originHostId;
        std::string mime; // "image/png" | "text/plain"
        uint64_t totalBytes{ 0 };
        std::string sha256;

        bool operator==(ClipboardBlobStartPayload const&) const = default;
    };

    struct ClipboardBlobEndPayload
    {
        uint64_t clock{ 0 };
        bool ok{ false };

        bool operator==(ClipboardBlobEndPayload const&) const = default;
    };

    struct FileIndexItem
    {
        std::string name;
        bool isDir{ false };
        uint64_t sizeBytes{ 0 };

        bool operator==(FileIndexItem const&) const = default;
    };

    using RemoteFileTopEntry = FileIndexItem;

    struct RemoteFileIndexPayload
    {
        uint64_t clock{ 0 };
        std::string originHostId;
        bool cleared{ false };
        std::string token;
        int itemCount{ 0 };
        bool hasDirectories{ false };
        uint64_t knownBytes{ 0 };
        std::vector<FileIndexItem> items;

        bool operator==(RemoteFileIndexPayload const&) const = default;
    };

    struct FilePullRequestPayload
    {
        std::string transferId;
        std::string token;
        uint16_t streamId{ 0 };
        std::string targetOs{ "windows" };

        int fileChunkVersion{ 2 };

        bool operator==(FilePullRequestPayload const&) const = default;
    };

    struct FileStreamManifestPayload
    {
        std::string transferId;
        bool ok{ true };
        std::string error;
        bool manifestFinal{ true };
        int totalFiles{ 0 };
        uint64_t totalBytes{ 0 };

        int fileChunkVersion{ 2 };

        bool operator==(FileStreamManifestPayload const&) const = default;
    };

    struct FileTreeEntryPayload
    {
        std::string transferId;
        uint32_t entryId{ 0 };
        std::string kind; // "dir" | "file"
        std::string relPath;
        uint64_t sizeBytes{ 0 };
        uint32_t posixMode{ 0644 };
        int64_t mtimeMs{ 0 };

        bool operator==(FileTreeEntryPayload const&) const = default;
    };

    struct FileStreamEndPayload
    {
        std::string transferId;
        std::string scope; // "file" | "transfer"
        uint32_t entryId{ 0 };
        bool ok{ true };
        std::string sha256;
        uint64_t totalBytes{ 0 };
        int totalFiles{ 0 };

        bool operator==(FileStreamEndPayload const&) const = default;
    };

    struct FileTransferControlPayload
    {
        std::string transferId;
        std::string action; // "cancel" | "progress" | "complete_ack" | "pause" | "resume"
        std::string reason;
        uint64_t bytesDone{ 0 };
        uint64_t totalBytes{ 0 };

        bool operator==(FileTransferControlPayload const&) const = default;
    };

    namespace Detail
    {
        inline uint64_t NonNegativeU64(PeerProtocol::Json::Value const* v, uint64_t fallback = 0) noexcept
        {
            if (!v || !v->IsNumber()) return fallback;
            int64_t raw = v->AsInt64(-1);
            return raw >= 0 ? static_cast<uint64_t>(raw) : fallback;
        }
    } // namespace Detail

    // Disabled or pending synchronization still needs the peer's watermark.
    inline std::optional<uint64_t> ParseClipboardClock(std::string_view json)
    {
        auto root = PeerProtocol::Json::Parse(json);
        if (!root || !root->IsObject()) return std::nullopt;
        return PeerProtocol::ParseClipboardClockValue(root->Get("clock"));
    }

    // 0x20 ClipboardText
    inline std::string SerializeClipboardText(ClipboardTextPayload const& pkt)
    {
        if (pkt.clock > PeerProtocol::kMaxClipboardClock) return {};
        PeerProtocol::Json::Object obj;
        obj["clock"] = pkt.clock;
        obj["originHostId"] = pkt.originHostId;
        obj["text"] = pkt.text;
        return PeerProtocol::Json::Stringify(PeerProtocol::Json::Value(std::move(obj)));
    }

    inline std::optional<ClipboardTextPayload> ParseClipboardText(std::string_view json)
    {
        auto root = PeerProtocol::Json::Parse(json);
        if (!root || !root->IsObject()) return std::nullopt;
        ClipboardTextPayload out{};
        auto clk = PeerProtocol::ParseClipboardClockValue(root->Get("clock"));
        auto const* host = root->Get("originHostId");
        auto const* txt = root->Get("text");
        if (!clk || !host || !txt || !host->IsString() || !txt->IsString()) return std::nullopt;
        out.clock = *clk;
        out.originHostId = host->AsString();
        out.text = txt->AsString();
        return out;
    }

    // 0x21 ClipboardBlobStart
    inline std::string SerializeClipboardBlobStart(ClipboardBlobStartPayload const& pkt)
    {
        if (pkt.clock > PeerProtocol::kMaxClipboardClock) return {};
        PeerProtocol::Json::Object obj;
        obj["clock"] = pkt.clock;
        obj["originHostId"] = pkt.originHostId;
        obj["mime"] = pkt.mime;
        obj["totalBytes"] = pkt.totalBytes;
        obj["sha256"] = pkt.sha256;
        return PeerProtocol::Json::Stringify(PeerProtocol::Json::Value(std::move(obj)));
    }

    inline std::optional<ClipboardBlobStartPayload> ParseClipboardBlobStart(std::string_view json)
    {
        auto root = PeerProtocol::Json::Parse(json);
        if (!root || !root->IsObject()) return std::nullopt;
        ClipboardBlobStartPayload out{};
        auto clk = PeerProtocol::ParseClipboardClockValue(root->Get("clock"));
        auto const* host = root->Get("originHostId");
        auto const* mime = root->Get("mime");
        auto const* total = root->Get("totalBytes");
        auto const* sha = root->Get("sha256");
        if (!clk || !host || !mime || !total || !sha) return std::nullopt;
        out.clock = *clk;
        out.originHostId = host->AsString();
        out.mime = mime->AsString();
        out.totalBytes = Detail::NonNegativeU64(total);
        out.sha256 = ToLowerAscii(sha->AsString());
        if (out.mime.empty() || out.sha256.size() != 64) return std::nullopt;
        return out;
    }

    // 0x23 ClipboardBlobEnd
    inline std::string SerializeClipboardBlobEnd(ClipboardBlobEndPayload const& pkt)
    {
        if (pkt.clock > PeerProtocol::kMaxClipboardClock) return {};
        PeerProtocol::Json::Object obj;
        obj["clock"] = pkt.clock;
        obj["ok"] = pkt.ok;
        return PeerProtocol::Json::Stringify(PeerProtocol::Json::Value(std::move(obj)));
    }

    inline std::optional<ClipboardBlobEndPayload> ParseClipboardBlobEnd(std::string_view json)
    {
        auto root = PeerProtocol::Json::Parse(json);
        if (!root || !root->IsObject()) return std::nullopt;
        ClipboardBlobEndPayload out{};
        auto clk = PeerProtocol::ParseClipboardClockValue(root->Get("clock"));
        auto const* ok = root->Get("ok");
        if (!clk || !ok || !ok->IsBool()) return std::nullopt;
        out.clock = *clk;
        out.ok = ok->AsBool();
        return out;
    }

    // 0x24 RemoteFileIndex
    inline std::string SerializeRemoteFileIndex(RemoteFileIndexPayload const& pkt)
    {
        if (pkt.clock > PeerProtocol::kMaxClipboardClock) return {};
        PeerProtocol::Json::Object obj;
        obj["clock"] = pkt.clock;
        obj["originHostId"] = pkt.originHostId;
        obj["cleared"] = pkt.cleared;
        obj["token"] = pkt.token;
        obj["itemCount"] = pkt.itemCount;
        obj["hasDirectories"] = pkt.hasDirectories;
        obj["knownBytes"] = pkt.knownBytes;
        PeerProtocol::Json::Array arr;
        arr.reserve(pkt.items.size());
        for (auto const& it : pkt.items)
        {
            PeerProtocol::Json::Object itemObj;
            itemObj["name"] = it.name;
            itemObj["isDir"] = it.isDir;
            itemObj["sizeBytes"] = it.sizeBytes;
            arr.push_back(PeerProtocol::Json::Value(std::move(itemObj)));
        }
        obj["items"] = std::move(arr);
        return PeerProtocol::Json::Stringify(PeerProtocol::Json::Value(std::move(obj)));
    }

    inline std::optional<RemoteFileIndexPayload> ParseRemoteFileIndex(std::string_view json)
    {
        auto root = PeerProtocol::Json::Parse(json);
        if (!root || !root->IsObject()) return std::nullopt;
        RemoteFileIndexPayload out{};
        auto clk = PeerProtocol::ParseClipboardClockValue(root->Get("clock"));
        auto const* host = root->Get("originHostId");
        if (!clk || !host) return std::nullopt;
        out.clock = *clk;
        out.originHostId = host->AsString();
        if (auto const* p = root->Get("cleared")) out.cleared = p->AsBool();
        if (auto const* p = root->Get("token")) out.token = p->AsString();
        if (auto const* p = root->Get("itemCount")) out.itemCount = static_cast<int>(p->AsInt64());
        if (auto const* p = root->Get("hasDirectories")) out.hasDirectories = p->AsBool();
        if (auto const* p = root->Get("knownBytes")) out.knownBytes = Detail::NonNegativeU64(p);
        if (auto const* p = root->Get("items"); p && p->AsArray())
        {
            for (auto const& elem : *p->AsArray())
            {
                if (!elem.IsObject()) continue;
                FileIndexItem item{};
                if (auto const* n = elem.Get("name")) item.name = n->AsString();
                if (auto const* d = elem.Get("isDir")) item.isDir = d->AsBool();
                if (auto const* s = elem.Get("sizeBytes")) item.sizeBytes = Detail::NonNegativeU64(s);
                if (!item.name.empty()) out.items.push_back(std::move(item));
            }
        }
        if (out.itemCount == 0 && !out.items.empty())
        {
            out.itemCount = static_cast<int>(out.items.size());
        }
        return out;
    }

    // 0x25 FilePullRequest
    inline std::string SerializeFilePullRequest(FilePullRequestPayload const& pkt)
    {
        PeerProtocol::Json::Object obj;
        if (pkt.fileChunkVersion == 3) obj["fileChunkVersion"] = 3;
        obj["transferId"] = pkt.transferId;
        obj["token"] = pkt.token;
        obj["streamId"] = static_cast<int>(pkt.streamId);
        obj["targetOs"] = pkt.targetOs;
        return PeerProtocol::Json::Stringify(PeerProtocol::Json::Value(std::move(obj)));
    }

    inline std::optional<FilePullRequestPayload> ParseFilePullRequest(std::string_view json)
    {
        auto root = PeerProtocol::Json::Parse(json);
        if (!root || !root->IsObject()) return std::nullopt;
        FilePullRequestPayload out{};
        if (auto const* p = root->Get("fileChunkVersion"); p && p->AsInt64() == 3) out.fileChunkVersion = 3;
        if (auto const* p = root->Get("transferId")) out.transferId = p->AsString();
        if (auto const* p = root->Get("token")) out.token = p->AsString();
        if (auto const* p = root->Get("streamId")) out.streamId = static_cast<uint16_t>(p->AsInt64());
        if (auto const* p = root->Get("targetOs")) out.targetOs = p->AsString("windows");
        if (out.transferId.empty() || out.token.empty() || out.streamId == 0) return std::nullopt;
        return out;
    }

    // 0x26 FileStreamManifest
    inline std::string SerializeFileStreamManifest(FileStreamManifestPayload const& pkt)
    {
        PeerProtocol::Json::Object obj;
        if (pkt.fileChunkVersion == 3) obj["fileChunkVersion"] = 3;
        obj["transferId"] = pkt.transferId;
        obj["ok"] = pkt.ok;
        obj["error"] = pkt.error;
        obj["manifestFinal"] = pkt.manifestFinal;
        obj["totalFiles"] = pkt.totalFiles;
        obj["totalBytes"] = pkt.totalBytes;
        return PeerProtocol::Json::Stringify(PeerProtocol::Json::Value(std::move(obj)));
    }

    inline std::optional<FileStreamManifestPayload> ParseFileStreamManifest(std::string_view json)
    {
        auto root = PeerProtocol::Json::Parse(json);
        if (!root || !root->IsObject()) return std::nullopt;
        FileStreamManifestPayload out{};
        if (auto const* p = root->Get("fileChunkVersion"); p && p->AsInt64() == 3) out.fileChunkVersion = 3;
        if (auto const* p = root->Get("transferId")) out.transferId = p->AsString();
        if (auto const* p = root->Get("ok")) out.ok = p->AsBool();
        if (auto const* p = root->Get("error")) out.error = p->AsString();
        if (auto const* p = root->Get("manifestFinal")) out.manifestFinal = p->AsBool(true);
        if (auto const* p = root->Get("totalFiles")) out.totalFiles = static_cast<int>(p->AsInt64());
        if (auto const* p = root->Get("totalBytes")) out.totalBytes = Detail::NonNegativeU64(p);
        if (out.transferId.empty()) return std::nullopt;
        return out;
    }

    // 0x27 FileTreeEntry
    inline std::string SerializeFileTreeEntry(FileTreeEntryPayload const& pkt)
    {
        PeerProtocol::Json::Object obj;
        obj["transferId"] = pkt.transferId;
        obj["entryId"] = static_cast<int64_t>(pkt.entryId);
        obj["kind"] = pkt.kind;
        obj["relPath"] = pkt.relPath;
        obj["sizeBytes"] = pkt.sizeBytes;
        obj["posixMode"] = static_cast<int64_t>(pkt.posixMode);
        obj["mtimeMs"] = pkt.mtimeMs;
        return PeerProtocol::Json::Stringify(PeerProtocol::Json::Value(std::move(obj)));
    }

    inline std::optional<FileTreeEntryPayload> ParseFileTreeEntry(std::string_view json)
    {
        auto root = PeerProtocol::Json::Parse(json);
        if (!root || !root->IsObject()) return std::nullopt;
        FileTreeEntryPayload out{};
        if (auto const* p = root->Get("transferId")) out.transferId = p->AsString();
        if (auto const* p = root->Get("entryId")) out.entryId = static_cast<uint32_t>(Detail::NonNegativeU64(p));
        if (auto const* p = root->Get("kind")) out.kind = p->AsString();
        if (auto const* p = root->Get("relPath")) out.relPath = p->AsString();
        if (auto const* p = root->Get("sizeBytes")) out.sizeBytes = Detail::NonNegativeU64(p);
        if (auto const* p = root->Get("posixMode")) out.posixMode = static_cast<uint32_t>(Detail::NonNegativeU64(p, 0644));
        if (auto const* p = root->Get("mtimeMs")) out.mtimeMs = p->AsInt64();
        if (out.transferId.empty() || out.entryId == 0 || (out.kind != "dir" && out.kind != "file") || out.relPath.empty())
        {
            return std::nullopt;
        }
        return out;
    }

    // 0x28 FileChunkData: [4B uint32_be entryId][1..262144 bytes raw chunk]
    inline std::vector<uint8_t> EncodeFileChunkData(uint32_t entryId, uint8_t const* bytes, size_t len)
    {
        std::vector<uint8_t> out(4 + len);
        PeerProtocol::WriteBe32(out.data(), entryId);
        if (bytes && len > 0)
        {
            std::memcpy(out.data() + 4, bytes, len);
        }
        return out;
    }

    inline bool DecodeFileChunkData(
        uint8_t const* payload,
        size_t len,
        uint32_t& outEntryId,
        uint8_t const*& outData,
        size_t& outDataLen) noexcept
    {
        if (!payload || len < 4) return false;
        outEntryId = PeerProtocol::ReadBe32(payload);
        outData = payload + 4;
        outDataLen = len - 4;
        return outEntryId != 0 && outDataLen <= kChunkSizeBytes;
    }

    // 0x29 FileStreamEnd
    inline std::string SerializeFileStreamEnd(FileStreamEndPayload const& pkt)
    {
        PeerProtocol::Json::Object obj;
        obj["transferId"] = pkt.transferId;
        obj["scope"] = pkt.scope;
        obj["entryId"] = static_cast<int64_t>(pkt.entryId);
        obj["ok"] = pkt.ok;
        obj["sha256"] = pkt.sha256;
        obj["totalBytes"] = pkt.totalBytes;
        obj["totalFiles"] = pkt.totalFiles;
        return PeerProtocol::Json::Stringify(PeerProtocol::Json::Value(std::move(obj)));
    }

    inline std::optional<FileStreamEndPayload> ParseFileStreamEnd(std::string_view json)
    {
        auto root = PeerProtocol::Json::Parse(json);
        if (!root || !root->IsObject()) return std::nullopt;
        FileStreamEndPayload out{};
        if (auto const* p = root->Get("transferId")) out.transferId = p->AsString();
        if (auto const* p = root->Get("scope")) out.scope = p->AsString();
        if (auto const* p = root->Get("entryId")) out.entryId = static_cast<uint32_t>(Detail::NonNegativeU64(p));
        if (auto const* p = root->Get("ok")) out.ok = p->AsBool();
        if (auto const* p = root->Get("sha256")) out.sha256 = ToLowerAscii(p->AsString());
        if (auto const* p = root->Get("totalBytes")) out.totalBytes = Detail::NonNegativeU64(p);
        if (auto const* p = root->Get("totalFiles")) out.totalFiles = static_cast<int>(p->AsInt64());
        if (out.transferId.empty() || (out.scope != "file" && out.scope != "transfer")) return std::nullopt;
        return out;
    }

    // 0x2A FileTransferControl
    inline std::string SerializeFileTransferControl(FileTransferControlPayload const& pkt)
    {
        PeerProtocol::Json::Object obj;
        obj["transferId"] = pkt.transferId;
        obj["action"] = pkt.action;
        obj["reason"] = pkt.reason;
        obj["bytesDone"] = pkt.bytesDone;
        obj["totalBytes"] = pkt.totalBytes;
        return PeerProtocol::Json::Stringify(PeerProtocol::Json::Value(std::move(obj)));
    }

    inline std::optional<FileTransferControlPayload> ParseFileTransferControl(std::string_view json)
    {
        auto root = PeerProtocol::Json::Parse(json);
        if (!root || !root->IsObject()) return std::nullopt;
        FileTransferControlPayload out{};
        if (auto const* p = root->Get("transferId")) out.transferId = p->AsString();
        if (auto const* p = root->Get("action")) out.action = p->AsString();
        if (auto const* p = root->Get("reason")) out.reason = p->AsString();
        if (auto const* p = root->Get("bytesDone")) out.bytesDone = Detail::NonNegativeU64(p);
        if (auto const* p = root->Get("totalBytes")) out.totalBytes = Detail::NonNegativeU64(p);
        bool const validAction = (out.action == "cancel"
            || out.action == "progress"
            || out.action == "complete_ack"
            || out.action == "pause"
            || out.action == "resume");
        if (out.transferId.empty() || !validAction)
        {
            return std::nullopt;
        }
        return out;
    }

    // =========================================================================
    // 2.1 跨设备拖拽文件传输（0x2B / 0x2C）与 10 类统一图标分类
    // =========================================================================

    enum class DragFileIconKind : int
    {
        Folder = 0,
        Multi = 1,
        Image = 2,
        Video = 3,
        Audio = 4,
        Archive = 5,
        Pdf = 6,
        Doc = 7,
        Code = 8,
        Generic = 9,
    };

    inline std::string DragFileIconKindToString(DragFileIconKind kind)
    {
        switch (kind)
        {
        case DragFileIconKind::Folder: return "folder";
        case DragFileIconKind::Multi: return "multi";
        case DragFileIconKind::Image: return "image";
        case DragFileIconKind::Video: return "video";
        case DragFileIconKind::Audio: return "audio";
        case DragFileIconKind::Archive: return "archive";
        case DragFileIconKind::Pdf: return "pdf";
        case DragFileIconKind::Doc: return "doc";
        case DragFileIconKind::Code: return "code";
        case DragFileIconKind::Generic: return "generic";
        }
        return "generic";
    }

    inline DragFileIconKind ParseDragFileIconKind(std::string_view raw) noexcept
    {
        if (raw == "folder") return DragFileIconKind::Folder;
        if (raw == "multi") return DragFileIconKind::Multi;
        if (raw == "image") return DragFileIconKind::Image;
        if (raw == "video") return DragFileIconKind::Video;
        if (raw == "audio") return DragFileIconKind::Audio;
        if (raw == "archive") return DragFileIconKind::Archive;
        if (raw == "pdf") return DragFileIconKind::Pdf;
        if (raw == "doc") return DragFileIconKind::Doc;
        if (raw == "code") return DragFileIconKind::Code;
        return DragFileIconKind::Generic;
    }

    // 纯函数：将顶层拖拽条目列表映射为跨端 10 类统一图标类型（与 macOS resolveDragFileIconKind 1:1 同构）
    inline DragFileIconKind ResolveDragFileIconKind(std::vector<FileIndexItem> const& items)
    {
        if (items.empty()) return DragFileIconKind::Generic;
        if (items.size() > 1) return DragFileIconKind::Multi;
        auto const& first = items[0];
        if (first.isDir) return DragFileIconKind::Folder;

        std::string_view name = first.name;
        size_t slash = name.find_last_of("/\\");
        std::string_view base = (slash == std::string_view::npos) ? name : name.substr(slash + 1);
        size_t dot = base.find_last_of('.');
        if (dot == std::string_view::npos || dot == 0 || dot + 1 >= base.size())
        {
            return DragFileIconKind::Generic;
        }
        std::string ext = ToLowerAscii(base.substr(dot + 1));
        if (ext == "pdf") return DragFileIconKind::Pdf;

        static std::unordered_set<std::string_view> const kImageExts = {
            "png", "jpg", "jpeg", "gif", "webp", "bmp", "tiff", "tif",
            "heic", "heif", "svg", "ico", "raw", "dng", "psd", "avif",
        };
        static std::unordered_set<std::string_view> const kVideoExts = {
            "mp4", "mov", "mkv", "avi", "webm", "wmv", "flv", "m4v",
            "mpg", "mpeg", "m2ts", "mts", "3gp",
        };
        static std::unordered_set<std::string_view> const kAudioExts = {
            "mp3", "wav", "flac", "aac", "ogg", "m4a", "wma", "opus",
            "aiff", "aif", "alac", "mid", "midi",
        };
        static std::unordered_set<std::string_view> const kArchiveExts = {
            "zip", "tar", "gz", "tgz", "bz2", "xz", "7z", "rar",
            "dmg", "iso", "pkg", "zst", "cab",
        };
        static std::unordered_set<std::string_view> const kDocExts = {
            "doc", "docx", "xls", "xlsx", "ppt", "pptx", "txt", "rtf",
            "md", "markdown", "csv", "pages", "numbers", "key",
            "odt", "ods", "odp", "epub",
        };
        static std::unordered_set<std::string_view> const kCodeExts = {
            "swift", "c", "h", "cc", "cpp", "cxx", "hpp", "hxx", "m", "mm",
            "cs", "java", "kt", "kts", "py", "js", "mjs", "cjs", "ts", "tsx", "jsx",
            "go", "rs", "rb", "php", "sh", "zsh", "bash", "ps1", "bat", "cmd",
            "json", "yaml", "yml", "toml", "xml", "html", "htm", "css", "scss", "less",
            "sql", "proto", "gradle", "cmake", "lua", "r", "dart", "vue", "svelte",
        };

        if (kImageExts.contains(ext)) return DragFileIconKind::Image;
        if (kVideoExts.contains(ext)) return DragFileIconKind::Video;
        if (kAudioExts.contains(ext)) return DragFileIconKind::Audio;
        if (kArchiveExts.contains(ext)) return DragFileIconKind::Archive;
        if (kDocExts.contains(ext)) return DragFileIconKind::Doc;
        if (kCodeExts.contains(ext)) return DragFileIconKind::Code;
        return DragFileIconKind::Generic;
    }

    // 0x2B DragSessionSync
    struct DragSessionSyncPayload
    {
        std::string dragId;
        uint32_t kvmSessionId{ 0 };
        std::string action; // "enter" | "cancel" | "resume_source" | "commit_source_cancel"
        std::string originHostId;
        std::string token;
        DragFileIconKind iconKind{ DragFileIconKind::Generic };
        int itemCount{ 0 };
        bool hasDirectories{ false };
        uint64_t knownBytes{ 0 };
        std::vector<RemoteFileTopEntry> items;

        bool operator==(DragSessionSyncPayload const&) const = default;
    };

    inline std::string SerializeDragSessionSync(DragSessionSyncPayload const& pkt)
    {
        PeerProtocol::Json::Object obj;
        obj["dragId"] = pkt.dragId;
        obj["kvmSessionId"] = static_cast<int64_t>(pkt.kvmSessionId);
        obj["action"] = pkt.action;
        obj["originHostId"] = pkt.originHostId;
        obj["token"] = pkt.token;
        obj["iconKind"] = DragFileIconKindToString(pkt.iconKind);
        obj["itemCount"] = pkt.itemCount;
        obj["hasDirectories"] = pkt.hasDirectories;
        obj["knownBytes"] = pkt.knownBytes;
        PeerProtocol::Json::Array arr;
        arr.reserve(pkt.items.size());
        for (auto const& it : pkt.items)
        {
            PeerProtocol::Json::Object itemObj;
            itemObj["name"] = it.name;
            itemObj["isDir"] = it.isDir;
            itemObj["sizeBytes"] = it.sizeBytes;
            arr.push_back(PeerProtocol::Json::Value(std::move(itemObj)));
        }
        obj["items"] = std::move(arr);
        return PeerProtocol::Json::Stringify(PeerProtocol::Json::Value(std::move(obj)));
    }

    inline std::optional<DragSessionSyncPayload> ParseDragSessionSync(std::string_view json)
    {
        auto root = PeerProtocol::Json::Parse(json);
        if (!root || !root->IsObject()) return std::nullopt;
        DragSessionSyncPayload out{};
        if (auto const* p = root->Get("dragId")) out.dragId = p->AsString();
        if (auto const* p = root->Get("kvmSessionId")) out.kvmSessionId = static_cast<uint32_t>(Detail::NonNegativeU64(p));
        if (auto const* p = root->Get("action")) out.action = p->AsString();
        if (auto const* p = root->Get("originHostId")) out.originHostId = p->AsString();
        if (auto const* p = root->Get("token")) out.token = p->AsString();
        if (auto const* p = root->Get("iconKind")) out.iconKind = ParseDragFileIconKind(p->AsString());
        if (auto const* p = root->Get("itemCount")) out.itemCount = static_cast<int>(p->AsInt64());
        if (auto const* p = root->Get("hasDirectories")) out.hasDirectories = p->AsBool();
        if (auto const* p = root->Get("knownBytes")) out.knownBytes = Detail::NonNegativeU64(p);
        if (auto const* p = root->Get("items"); p && p->AsArray())
        {
            for (auto const& elem : *p->AsArray())
            {
                if (!elem.IsObject()) continue;
                RemoteFileTopEntry item{};
                if (auto const* n = elem.Get("name")) item.name = n->AsString();
                if (auto const* d = elem.Get("isDir")) item.isDir = d->AsBool();
                if (auto const* s = elem.Get("sizeBytes")) item.sizeBytes = Detail::NonNegativeU64(s);
                if (!item.name.empty()) out.items.push_back(std::move(item));
            }
        }
        if (out.itemCount == 0 && !out.items.empty())
        {
            out.itemCount = static_cast<int>(out.items.size());
        }
        bool const validAction = (out.action == "enter"
            || out.action == "cancel"
            || out.action == "resume_source"
            || out.action == "commit_source_cancel");
        if (out.dragId.empty() || !validAction)
        {
            return std::nullopt;
        }
        return out;
    }

    // 0x2C DragDropCommit
    struct DragDropCommitPayload
    {
        std::string dragId;
        uint32_t kvmSessionId{ 0 };

        bool operator==(DragDropCommitPayload const&) const = default;
    };

    inline std::string SerializeDragDropCommit(DragDropCommitPayload const& pkt)
    {
        PeerProtocol::Json::Object obj;
        obj["dragId"] = pkt.dragId;
        obj["kvmSessionId"] = static_cast<int64_t>(pkt.kvmSessionId);
        return PeerProtocol::Json::Stringify(PeerProtocol::Json::Value(std::move(obj)));
    }

    inline std::optional<DragDropCommitPayload> ParseDragDropCommit(std::string_view json)
    {
        auto root = PeerProtocol::Json::Parse(json);
        if (!root || !root->IsObject()) return std::nullopt;
        DragDropCommitPayload out{};
        if (auto const* p = root->Get("dragId")) out.dragId = p->AsString();
        if (auto const* p = root->Get("kvmSessionId")) out.kvmSessionId = static_cast<uint32_t>(Detail::NonNegativeU64(p));
        if (out.dragId.empty()) return std::nullopt;
        return out;
    }

    // =========================================================================
    // 3. Last-Copy-Wins 逻辑时钟、自写守卫与 RemoteFileIndex 状态机
    // =========================================================================

    enum class ClipboardStateKind : int
    {
        None = 0,
        LocalText = 1,
        LocalBlob = 2,
        LocalFileIndex = 3,
        RemoteText = 4,
        RemoteBlob = 5,
        RemoteFileIndex = 6,
    };

    // One gate per connection/enable cycle. Only the host owns the fallback timer.
    class ClipboardClockHandshake
    {
    public:
        void Begin(uint64_t requestId) noexcept
        {
            m_requestId = requestId;
            m_phase = Phase::Waiting;
        }

        void Reset() noexcept
        {
            m_requestId = 0;
            m_phase = Phase::Offline;
        }

        bool Ready() const noexcept { return m_phase == Phase::Ready; }
        uint64_t RequestId() const noexcept { return m_requestId; }

        // Call only after observing a valid hello watermark. A new connection
        // can accept any such hello, re-enabling requires our own nonce.
        bool AcceptReply(uint64_t reply) noexcept
        {
            if (reply > PeerProtocol::kMaxClipboardClockId || (m_requestId && reply != m_requestId))
                return false;
            return AllowLegacy();
        }

        bool AllowLegacy() noexcept
        {
            if (m_phase != Phase::Waiting) return false;
            m_requestId = 0;
            m_phase = Phase::Ready;
            return true;
        }

    private:
        enum class Phase { Offline, Waiting, Ready };
        Phase m_phase{ Phase::Offline };
        uint64_t m_requestId{ 0 };
    };

    class ClipboardStateMachine
    {
    public:
        explicit ClipboardStateMachine(std::string localHostId = {})
            : m_localHostId(std::move(localHostId))
        {
        }

        void SetLocalHostId(std::string localHostId)
        {
            m_localHostId = std::move(localHostId);
        }

        std::string const& LocalHostId() const noexcept { return m_localHostId; }
        uint64_t CurrentClock() const noexcept { return m_currentClock; }
        // A hello is not a clipboard mutation. An in-flight payload with the
        // advertised clock must still be eligible for normal LWW arbitration.
        uint64_t ClockWatermark() const noexcept { return (std::max)(m_currentClock, m_lastSeenPeerClock); }
        bool ObserveClock(uint64_t clock) noexcept
        {
            if (!IsPlausibleClock(clock)) return false;
            m_lastSeenPeerClock = (std::max)(m_lastSeenPeerClock, clock);
            return true;
        }
        std::string const& CurrentOriginHostId() const noexcept { return m_currentOriginHostId; }
        ClipboardStateKind ActiveKind() const noexcept { return m_activeKind; }

        bool ShouldAcceptRemote(uint64_t msgClock, std::string_view originHostId) const noexcept
        {
            if (!IsPlausibleClock(msgClock)) return false;
            if (msgClock > m_currentClock) return true;
            if (msgClock == m_currentClock && originHostId > m_currentOriginHostId) return true;
            return false;
        }

        // Local clocks start at 1. A zero result means no new version is
        // representable and the caller must not publish a payload.
        uint64_t OnLocalCopyText()
        {
            if (!AdvanceLocalClock()) return 0;
            m_activeKind = ClipboardStateKind::LocalText;
            m_armedRemoteIndex.reset();
            m_localFileToken.clear();
            m_localFilePaths.clear();
            return m_currentClock;
        }

        uint64_t OnLocalCopyBlob()
        {
            if (!AdvanceLocalClock()) return 0;
            m_activeKind = ClipboardStateKind::LocalBlob;
            m_armedRemoteIndex.reset();
            m_localFileToken.clear();
            m_localFilePaths.clear();
            return m_currentClock;
        }

        uint64_t OnLocalCopyFiles(std::string token, std::vector<std::filesystem::path> topLevelPaths)
        {
            if (!AdvanceLocalClock()) return 0;
            m_activeKind = ClipboardStateKind::LocalFileIndex;
            m_armedRemoteIndex.reset();
            m_localFileToken = std::move(token);
            m_localFilePaths = std::move(topLevelPaths);
            return m_currentClock;
        }

        // 本机剪贴板清空或复制到不支持同步的非文件对象时，立即失效 RemoteFileIndex
        void OnLocalNonSyncCopy()
        {
            m_armedRemoteIndex.reset();
            m_localFileToken.clear();
            m_localFilePaths.clear();
            if (m_activeKind == ClipboardStateKind::RemoteFileIndex || m_activeKind == ClipboardStateKind::LocalFileIndex)
            {
                m_activeKind = ClipboardStateKind::None;
            }
        }

        bool OnRemoteText(ClipboardTextPayload const& msg)
        {
            if (!ShouldAcceptRemote(msg.clock, msg.originHostId)) return false;
            m_currentClock = msg.clock;
            m_currentOriginHostId = msg.originHostId;
            m_activeKind = ClipboardStateKind::RemoteText;
            m_armedRemoteIndex.reset();
            m_localFileToken.clear();
            m_localFilePaths.clear();
            return true;
        }

        bool OnRemoteBlob(ClipboardBlobStartPayload const& msg)
        {
            if (!ShouldAcceptRemote(msg.clock, msg.originHostId)) return false;
            m_currentClock = msg.clock;
            m_currentOriginHostId = msg.originHostId;
            m_activeKind = ClipboardStateKind::RemoteBlob;
            m_armedRemoteIndex.reset();
            m_localFileToken.clear();
            m_localFilePaths.clear();
            return true;
        }

        bool OnRemoteFileIndex(RemoteFileIndexPayload const& msg)
        {
            if (!ShouldAcceptRemote(msg.clock, msg.originHostId)) return false;
            m_currentClock = msg.clock;
            m_currentOriginHostId = msg.originHostId;
            m_localFileToken.clear();
            m_localFilePaths.clear();
            if (msg.cleared || msg.itemCount <= 0 || msg.token.empty())
            {
                m_activeKind = ClipboardStateKind::None;
                m_armedRemoteIndex.reset();
            }
            else
            {
                m_activeKind = ClipboardStateKind::RemoteFileIndex;
                m_armedRemoteIndex = msg;
            }
            return true;
        }

        void DisarmRemoteIndex()
        {
            m_armedRemoteIndex.reset();
            if (m_activeKind == ClipboardStateKind::RemoteFileIndex)
            {
                m_activeKind = ClipboardStateKind::None;
            }
        }

        bool IsRemoteFileIndexArmed() const noexcept
        {
            return m_activeKind == ClipboardStateKind::RemoteFileIndex
                && m_armedRemoteIndex.has_value()
                && !m_armedRemoteIndex->cleared
                && !m_armedRemoteIndex->token.empty()
                && m_armedRemoteIndex->itemCount > 0;
        }

        std::optional<RemoteFileIndexPayload> const& ArmedRemoteIndex() const noexcept
        {
            return m_armedRemoteIndex;
        }

        std::optional<std::vector<std::filesystem::path>> ValidatePullToken(std::string_view token) const
        {
            if (m_localFileToken.empty() || token.size() != m_localFileToken.size() || m_localFilePaths.empty())
            {
                return std::nullopt;
            }
            if (!PeerProtocol::ConstantTimeEqual(
                    reinterpret_cast<uint8_t const*>(token.data()),
                    reinterpret_cast<uint8_t const*>(m_localFileToken.data()),
                    m_localFileToken.size()))
            {
                return std::nullopt;
            }
            return m_localFilePaths;
        }

        // Only the exact write is an echo. Recopying the same bytes is a new event.
        void RecordSelfWrite(uint32_t clipboardSeq) noexcept
        {
            m_lastSelfWriteSeq = clipboardSeq;
        }

        bool IsSelfWrite(uint32_t clipboardSeq) const noexcept
        {
            return clipboardSeq != 0 && clipboardSeq == m_lastSelfWriteSeq;
        }

    private:
        bool IsPlausibleClock(uint64_t clock) const noexcept
        {
            // Allow a millisecond epoch seed even on a fresh process, but
            // don't let a single distant peer clock consume all future ticks.
            constexpr uint64_t maxAdvance = 1ULL << 42;
            const uint64_t watermark = ClockWatermark();
            return clock <= PeerProtocol::kMaxClipboardClock
                && (clock <= watermark || clock - watermark <= maxAdvance);
        }

        bool AdvanceLocalClock()
        {
            const uint64_t watermark = ClockWatermark();
            if (watermark >= PeerProtocol::kMaxClipboardClock) return false;
            m_currentClock = watermark + 1;
            m_currentOriginHostId = m_localHostId;
            return true;
        }

        std::string m_localHostId;
        uint64_t m_currentClock{ 0 };
        std::string m_currentOriginHostId;
        uint64_t m_lastSeenPeerClock{ 0 };
        ClipboardStateKind m_activeKind{ ClipboardStateKind::None };

        std::optional<RemoteFileIndexPayload> m_armedRemoteIndex;
        std::string m_localFileToken;
        std::vector<std::filesystem::path> m_localFilePaths;

        uint32_t m_lastSelfWriteSeq{ 0 };
    };

    // =========================================================================
    // 4. 剪贴板二进制 Blob 流重组与 SHA-256 校验（0x21..0x23）
    // =========================================================================

    class ClipboardBlobReceiver
    {
    public:
        bool Start(uint16_t streamId, ClipboardBlobStartPayload const& meta)
        {
            Reset();
            if (meta.clock > PeerProtocol::kMaxClipboardClock
                || meta.totalBytes > kMaxClipboardBlobBytes || meta.sha256.size() != 64)
            {
                return false;
            }
            m_active = true;
            m_streamId = streamId;
            m_meta = meta;
            uint64_t const reserveCap = 4ULL * 1024ULL * 1024ULL;
            m_data.reserve(static_cast<size_t>((std::min)(meta.totalBytes, reserveCap)));
            m_sha.Reset();
            return true;
        }

        bool AppendChunk(uint16_t streamId, uint8_t const* bytes, size_t len)
        {
            if (!m_active || streamId != m_streamId) return false;
            if ((!bytes && len) || len > m_meta.totalBytes - m_data.size())
            {
                Reset();
                return false;
            }
            if (bytes && len > 0)
            {
                m_data.insert(m_data.end(), bytes, bytes + len);
                m_sha.Update(bytes, len);
            }
            return true;
        }

        struct CompletedBlob
        {
            ClipboardBlobStartPayload meta;
            std::vector<uint8_t> bytes;
        };

        std::optional<CompletedBlob> Finish(uint16_t streamId, ClipboardBlobEndPayload const& end)
        {
            if (!m_active || streamId != m_streamId)
            {
                return std::nullopt;
            }
            if (!end.ok || end.clock != m_meta.clock || m_data.size() != m_meta.totalBytes)
            {
                Reset();
                return std::nullopt;
            }
            auto digestHex = PeerProtocol::BytesToHex(m_sha.Finalize());
            if (digestHex != m_meta.sha256)
            {
                Reset();
                return std::nullopt;
            }
            CompletedBlob result{ std::move(m_meta), std::move(m_data) };
            Reset();
            return result;
        }

        bool Active() const noexcept { return m_active; }
        uint16_t StreamId() const noexcept { return m_streamId; }

        void Reset(uint16_t streamId)
        {
            if (m_active && streamId == m_streamId) Reset();
        }

        void Reset()
        {
            m_active = false;
            m_streamId = 0;
            m_meta = {};
            m_data.clear();
            m_sha.Reset();
        }

    private:
        bool m_active{ false };
        uint16_t m_streamId{ 0 };
        ClipboardBlobStartPayload m_meta{};
        std::vector<uint8_t> m_data;
        PeerProtocol::CryptoDetail::Sha256Context m_sha;
    };

    // =========================================================================
    // 5. 路径安全校验、Windows 文件名清洗与永不覆盖冲突命名
    // =========================================================================

    inline bool ShouldSkipForTargetOs(std::string_view fileName, std::string_view targetOs) noexcept
    {
        if (targetOs == "windows" && fileName == ".DS_Store")
        {
            return true;
        }
        return false;
    }

    inline bool IsWindowsReservedDeviceName(std::string_view name) noexcept
    {
        // Windows 保留名检查以第一个 '.' 之前的主体为准（例如 "CON.txt"、"NUL.tar.gz" 均非法）
        size_t dotPos = name.find('.');
        std::string_view base = (dotPos == std::string_view::npos) ? name : name.substr(0, dotPos);
        if (base.size() < 3 || base.size() > 4) return false;
        std::string upper;
        upper.reserve(base.size());
        for (unsigned char ch : base)
        {
            upper.push_back(static_cast<char>(std::toupper(ch)));
        }
        if (upper == "CON" || upper == "PRN" || upper == "AUX" || upper == "NUL")
        {
            return true;
        }
        if (upper.size() == 4 && (upper.rfind("COM", 0) == 0 || upper.rfind("LPT", 0) == 0))
        {
            return upper[3] >= '1' && upper[3] <= '9';
        }
        return false;
    }

    inline std::string SanitizeWindowsComponent(std::string_view raw)
    {
        std::string out;
        out.reserve(raw.size() + 2);
        for (unsigned char ch : raw)
        {
            if (ch < 0x20u || ch == '<' || ch == '>' || ch == ':' || ch == '"'
                || ch == '|' || ch == '?' || ch == '*' || ch == '\\' || ch == '/')
            {
                out.push_back('_');
            }
            else
            {
                out.push_back(static_cast<char>(ch));
            }
        }
        // 裁剪 Windows 非法的尾部空格与尾部点号
        while (!out.empty() && (out.back() == ' ' || out.back() == '.'))
        {
            out.pop_back();
        }
        if (out.empty())
        {
            return "_";
        }
        if (IsWindowsReservedDeviceName(out))
        {
            out.insert(out.begin(), '_');
        }
        return out;
    }

    // 校验 relPath 不含空路径、绝对路径、盘符前缀、'.'/'..' 穿越段；
    // 返回按段拆分且已清洗的路径段列表。
    inline std::optional<std::vector<std::string>> ValidateAndSanitizeRelPath(
        std::string_view relPath,
        bool sanitizeForWindows = true)
    {
        if (relPath.empty()) return std::nullopt;
        // 拒绝绝对路径（POSIX '/' 或 Windows '\\' / UNC）
        if (relPath.front() == '/' || relPath.front() == '\\') return std::nullopt;
        // 拒绝盘符前缀（如 "C:..."）
        if (relPath.size() >= 2
            && std::isalpha(static_cast<unsigned char>(relPath[0]))
            && relPath[1] == ':')
        {
            return std::nullopt;
        }
        // 拒绝含反斜杠的潜在路径注入（合同规定 relPath 统一使用 POSIX '/' 分隔）
        if (relPath.find('\\') != std::string_view::npos) return std::nullopt;

        std::vector<std::string> segments;
        size_t pos = 0;
        while (pos <= relPath.size())
        {
            size_t slash = relPath.find('/', pos);
            std::string_view seg = (slash == std::string_view::npos)
                ? relPath.substr(pos)
                : relPath.substr(pos, slash - pos);

            // 拒绝空段（连续 '//' 或尾随 '/'）以及 '.' / '..' 穿越
            if (seg.empty() || seg == "." || seg == "..")
            {
                return std::nullopt;
            }
            // 拒绝包含 NUL 字节
            if (seg.find('\0') != std::string_view::npos)
            {
                return std::nullopt;
            }

            if (sanitizeForWindows)
            {
                segments.push_back(SanitizeWindowsComponent(seg));
            }
            else
            {
                segments.emplace_back(seg);
            }

            if (slash == std::string_view::npos) break;
            pos = slash + 1;
        }

        if (segments.empty()) return std::nullopt;
        return segments;
    }

    inline std::string CaseFoldPathSegment(std::string_view segment)
    {
        std::string out;
        out.reserve(segment.size());
        for (unsigned char ch : segment)
        {
            if (ch >= 'A' && ch <= 'Z')
            {
                out.push_back(static_cast<char>(ch + ('a' - 'A')));
            }
            else
            {
                out.push_back(static_cast<char>(ch));
            }
        }
        return out;
    }

    inline std::pair<std::string, std::string> SplitStemAndExtension(
        std::string_view preferredUtf8Name,
        bool isDir)
    {
        if (isDir)
        {
            return { std::string(preferredUtf8Name), std::string() };
        }
        size_t dot = preferredUtf8Name.rfind('.');
        // 隐藏点文件（如 ".gitignore"）无扩展名，整体作为 stem
        if (dot != std::string_view::npos && dot > 0)
        {
            return {
                std::string(preferredUtf8Name.substr(0, dot)),
                std::string(preferredUtf8Name.substr(dot))
            };
        }
        return { std::string(preferredUtf8Name), std::string() };
    }

    inline std::filesystem::path ResolveCollisionFreePath(
        std::filesystem::path const& destDir,
        std::string_view preferredUtf8Name,
        bool isDir)
    {
        auto existsAny = [](std::filesystem::path const& p) {
            std::error_code ec;
            auto st = std::filesystem::symlink_status(p, ec);
            return !ec && std::filesystem::exists(st);
        };

        auto candidate = destDir / Utf8ToFsPath(preferredUtf8Name);
        if (!existsAny(candidate))
        {
            return candidate;
        }

        auto [stem, ext] = SplitStemAndExtension(preferredUtf8Name, isDir);

        for (uint64_t idx = 1; idx < 1000000; ++idx)
        {
            std::string numbered = stem + " (" + std::to_string(idx) + ")" + ext;
            auto nextCandidate = destDir / Utf8ToFsPath(numbered);
            if (!existsAny(nextCandidate))
            {
                return nextCandidate;
            }
        }
        return destDir / Utf8ToFsPath(stem + " (" + GenerateRandomHex(3) + ")" + ext);
    }

    enum class AtomicRenameAttemptResult : uint8_t
    {
        Succeeded = 0,
        TargetAlreadyExists = 1,
        FailedOther = 2,
    };

    inline constexpr int kMaxAtomicRenameCollisionRetries = 16;

    // 零覆盖原子提交辅助函数：每轮重新解析无撞名目标路径，仅在目标被并发抢注时有界重试（最多 maxRetries 次）。
    template <typename RenameAttemptFn>
    inline std::optional<std::filesystem::path> CommitStagedRootNoOverwriteWithRetry(
        std::filesystem::path const& stagingPath,
        std::filesystem::path const& destDir,
        std::string_view preferredUtf8Name,
        bool isDir,
        RenameAttemptFn&& attemptRename,
        int* outRetryCount = nullptr,
        int maxRetries = kMaxAtomicRenameCollisionRetries)
    {
        int const boundedMax = (std::max)(1, maxRetries);
        int retries = 0;
        for (int attempt = 0; attempt < boundedMax; ++attempt)
        {
            auto finalPath = ResolveCollisionFreePath(destDir, preferredUtf8Name, isDir);
            AtomicRenameAttemptResult const res = attemptRename(stagingPath, finalPath);
            if (res == AtomicRenameAttemptResult::Succeeded)
            {
                if (outRetryCount != nullptr)
                {
                    *outRetryCount = retries;
                }
                return finalPath;
            }
            if (res == AtomicRenameAttemptResult::TargetAlreadyExists)
            {
                ++retries;
                continue;
            }
            if (outRetryCount != nullptr)
            {
                *outRetryCount = retries;
            }
            return std::nullopt;
        }
        if (outRetryCount != nullptr)
        {
            *outRetryCount = retries;
        }
        return std::nullopt;
    }

    // 平台原生零覆盖原子移动：
    // - Windows: ::MoveFileExW(..., 0) 绝不传 MOVEFILE_REPLACE_EXISTING，撞名返回 TargetAlreadyExists；
    // - macOS:   ::renamex_np(..., RENAME_EXCL) 内核级零覆盖原子移动，EEXIST 返回 TargetAlreadyExists；
    // - 其他平台: 落盘前复检 symlink_status 并保护性 rename。
    inline AtomicRenameAttemptResult TryAtomicRenameNoOverwrite(
        std::filesystem::path const& stagingPath,
        std::filesystem::path const& finalPath)
    {
#ifdef _WIN32
        if (::MoveFileExW(stagingPath.c_str(), finalPath.c_str(), 0) != FALSE)
        {
            return AtomicRenameAttemptResult::Succeeded;
        }
        DWORD const err = ::GetLastError();
        if (err == ERROR_ALREADY_EXISTS || err == ERROR_FILE_EXISTS)
        {
            return AtomicRenameAttemptResult::TargetAlreadyExists;
        }
        return AtomicRenameAttemptResult::FailedOther;
#elif defined(__APPLE__)
        if (::renamex_np(stagingPath.c_str(), finalPath.c_str(), RENAME_EXCL) == 0)
        {
            return AtomicRenameAttemptResult::Succeeded;
        }
        if (errno == EEXIST)
        {
            return AtomicRenameAttemptResult::TargetAlreadyExists;
        }
        return AtomicRenameAttemptResult::FailedOther;
#else
        std::error_code stEc;
        auto st = std::filesystem::symlink_status(finalPath, stEc);
        if (!stEc && std::filesystem::exists(st))
        {
            return AtomicRenameAttemptResult::TargetAlreadyExists;
        }
        std::error_code renEc;
        std::filesystem::rename(stagingPath, finalPath, renEc);
        if (!renEc)
        {
            return AtomicRenameAttemptResult::Succeeded;
        }
        if (renEc == std::errc::file_exists)
        {
            return AtomicRenameAttemptResult::TargetAlreadyExists;
        }
        return AtomicRenameAttemptResult::FailedOther;
#endif
    }

    // =========================================================================
    // 6. <0.2ms 顶层索引构建、防环目录统计与源端递归流式发送器
    // =========================================================================

    inline RemoteFileIndexPayload BuildRemoteFileIndex(
        std::vector<std::filesystem::path> const& topLevelPaths,
        uint64_t clock,
        std::string const& originHostId,
        std::string const& token)
    {
        RemoteFileIndexPayload index{};
        index.clock = clock;
        index.originHostId = originHostId;
        index.cleared = false;
        index.token = token;

        for (auto const& rawPath : topLevelPaths)
        {
            std::error_code ec;
            auto st = std::filesystem::status(rawPath, ec);
            if (ec || !std::filesystem::exists(st)) continue;

            std::filesystem::path cleaned = rawPath;
            if (cleaned.filename().empty() && cleaned.has_parent_path())
            {
                cleaned = cleaned.parent_path();
            }
            std::string name = FsPathToUtf8(cleaned.filename());
            if (name.empty()) continue;

            FileIndexItem item{};
            item.name = std::move(name);
            if (std::filesystem::is_directory(st))
            {
                item.isDir = true;
                item.sizeBytes = 0;
                index.hasDirectories = true;
            }
            else if (std::filesystem::is_regular_file(st))
            {
                item.isDir = false;
                auto sz = std::filesystem::file_size(rawPath, ec);
                item.sizeBytes = ec ? 0 : static_cast<uint64_t>(sz);
                index.knownBytes += item.sizeBytes;
            }
            else
            {
                continue;
            }
            index.items.push_back(std::move(item));
        }

        index.itemCount = static_cast<int>(index.items.size());
        if (index.itemCount == 0)
        {
            index.cleared = true;
            index.token.clear();
        }
        return index;
    }

    namespace FsWalkDetail
    {
        inline bool IsPathWithinRoot(
            std::filesystem::path const& candidateCanonical,
            std::filesystem::path const& rootCanonical) noexcept
        {
            auto cIt = candidateCanonical.begin();
            auto rIt = rootCanonical.begin();
            for (; rIt != rootCanonical.end(); ++rIt, ++cIt)
            {
                if (cIt == candidateCanonical.end() || *cIt != *rIt)
                {
                    return false;
                }
            }
            return true;
        }

        inline uint32_t ExtractPosixMode(std::filesystem::perms p, bool isDir) noexcept
        {
            using std::filesystem::perms;
            uint32_t mode = 0;
            if ((p & perms::owner_read) != perms::none) mode |= 0400u;
            if ((p & perms::owner_write) != perms::none) mode |= 0200u;
            if ((p & perms::owner_exec) != perms::none) mode |= 0100u;
            if ((p & perms::group_read) != perms::none) mode |= 0040u;
            if ((p & perms::group_write) != perms::none) mode |= 0020u;
            if ((p & perms::group_exec) != perms::none) mode |= 0010u;
            if ((p & perms::others_read) != perms::none) mode |= 0004u;
            if ((p & perms::others_write) != perms::none) mode |= 0002u;
            if ((p & perms::others_exec) != perms::none) mode |= 0001u;
            if (mode == 0) return isDir ? 0755u : 0644u;
            return mode;
        }

        struct WalkedEntry
        {
            std::filesystem::path sourcePath;
            std::string relPath;
            bool isDir{ false };
            uint64_t sizeBytes{ 0 };
            uint32_t posixMode{ 0644 };
            int64_t mtimeMs{ 0 };
        };

        // 递归遍历目录树，带规范路径环检测 + 符号链接越界拦截 + 空目录保留 + .DS_Store 过滤
        template <typename VisitorFn>
        inline bool WalkTopLevelPaths(
            std::vector<std::filesystem::path> const& topLevelPaths,
            std::string_view targetOs,
            std::atomic<bool> const* cancelFlag,
            VisitorFn&& visitor)
        {
            std::function<bool(
                std::filesystem::path const&,
                std::string const&,
                std::filesystem::path const&,
                std::unordered_set<std::string>&)> walkDir;

            walkDir = [&](
                std::filesystem::path const& dirPath,
                std::string const& relPrefix,
                std::filesystem::path const& rootCanonical,
                std::unordered_set<std::string>& visitedDirs) -> bool
            {
                if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) return false;

                std::error_code ec;
                std::filesystem::directory_iterator it(
                    dirPath,
                    std::filesystem::directory_options::skip_permission_denied,
                    ec);
                if (ec) return true;

                std::vector<std::filesystem::directory_entry> entries;
                for (auto const& de : it)
                {
                    entries.push_back(de);
                }
                std::sort(entries.begin(), entries.end(), [](auto const& a, auto const& b) {
                    return FsPathToUtf8(a.path().filename()) < FsPathToUtf8(b.path().filename());
                });

                for (auto const& de : entries)
                {
                    if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) return false;
                    auto const& childPath = de.path();
                    std::string childName = FsPathToUtf8(childPath.filename());
                    if (childName.empty() || ShouldSkipForTargetOs(childName, targetOs)) continue;

                    std::string childRel = relPrefix.empty() ? childName : (relPrefix + "/" + childName);

                    std::error_code stEc;
                    auto symSt = std::filesystem::symlink_status(childPath, stEc);
                    if (stEc) continue;

                    std::filesystem::file_status targetSt = symSt;
                    std::filesystem::path resolvedPath = childPath;
                    bool isSym = std::filesystem::is_symlink(symSt);
                    if (isSym)
                    {
                        std::error_code canEc;
                        auto targetCanon = std::filesystem::canonical(childPath, canEc);
                        if (canEc) continue; // 悬空符号链接直接跳过
                        if (!IsPathWithinRoot(targetCanon, rootCanonical))
                        {
                            // 禁止跟踪指向拷贝顶层根目录外部的符号链接
                            continue;
                        }
                        resolvedPath = targetCanon;
                        targetSt = std::filesystem::status(targetCanon, stEc);
                        if (stEc) continue;
                    }

                    if (std::filesystem::is_directory(targetSt))
                    {
                        std::error_code canEc;
                        auto dirCanon = std::filesystem::canonical(resolvedPath, canEc);
                        if (canEc) continue;
                        std::string canonKey = FsPathToUtf8(dirCanon);
                        if (!visitedDirs.insert(canonKey).second)
                        {
                            // 检测到目录符号链接环路，跳过防止无限递归
                            continue;
                        }

                        std::error_code tmEc;
                        auto ft = std::filesystem::last_write_time(resolvedPath, tmEc);
                        WalkedEntry entry{};
                        entry.sourcePath = resolvedPath;
                        entry.relPath = childRel;
                        entry.isDir = true;
                        entry.sizeBytes = 0;
                        entry.posixMode = ExtractPosixMode(targetSt.permissions(), true);
                        entry.mtimeMs = tmEc ? 0 : FileTimeToUnixMs(ft);
                        if (!visitor(entry)) return false;

                        if (!walkDir(resolvedPath, childRel, rootCanonical, visitedDirs)) return false;
                    }
                    else if (std::filesystem::is_regular_file(targetSt))
                    {
                        std::error_code szEc;
                        auto sz = std::filesystem::file_size(resolvedPath, szEc);
                        if (szEc) continue;
                        std::error_code tmEc;
                        auto ft = std::filesystem::last_write_time(resolvedPath, tmEc);
                        WalkedEntry entry{};
                        entry.sourcePath = resolvedPath;
                        entry.relPath = childRel;
                        entry.isDir = false;
                        entry.sizeBytes = static_cast<uint64_t>(sz);
                        entry.posixMode = ExtractPosixMode(targetSt.permissions(), false);
                        entry.mtimeMs = tmEc ? 0 : FileTimeToUnixMs(ft);
                        if (!visitor(entry)) return false;
                    }
                }
                return true;
            };

            for (auto const& rawTop : topLevelPaths)
            {
                if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) return false;
                std::error_code ec;
                auto st = std::filesystem::status(rawTop, ec);
                if (ec || !std::filesystem::exists(st)) continue;

                std::filesystem::path cleaned = rawTop;
                if (cleaned.filename().empty() && cleaned.has_parent_path())
                {
                    cleaned = cleaned.parent_path();
                }
                std::string topName = FsPathToUtf8(cleaned.filename());
                if (topName.empty() || ShouldSkipForTargetOs(topName, targetOs)) continue;

                if (std::filesystem::is_directory(st))
                {
                    std::error_code canEc;
                    auto rootCanon = std::filesystem::canonical(cleaned, canEc);
                    if (canEc) continue;
                    std::unordered_set<std::string> visitedDirs;
                    visitedDirs.insert(FsPathToUtf8(rootCanon));

                    std::error_code tmEc;
                    auto ft = std::filesystem::last_write_time(rootCanon, tmEc);
                    WalkedEntry dirEntry{};
                    dirEntry.sourcePath = rootCanon;
                    dirEntry.relPath = topName;
                    dirEntry.isDir = true;
                    dirEntry.sizeBytes = 0;
                    dirEntry.posixMode = ExtractPosixMode(st.permissions(), true);
                    dirEntry.mtimeMs = tmEc ? 0 : FileTimeToUnixMs(ft);
                    if (!visitor(dirEntry)) return false;

                    if (!walkDir(rootCanon, topName, rootCanon, visitedDirs)) return false;
                }
                else if (std::filesystem::is_regular_file(st))
                {
                    std::error_code szEc;
                    auto sz = std::filesystem::file_size(cleaned, szEc);
                    if (szEc) continue;
                    std::error_code tmEc;
                    auto ft = std::filesystem::last_write_time(cleaned, tmEc);
                    WalkedEntry fileEntry{};
                    fileEntry.sourcePath = cleaned;
                    fileEntry.relPath = topName;
                    fileEntry.isDir = false;
                    fileEntry.sizeBytes = static_cast<uint64_t>(sz);
                    fileEntry.posixMode = ExtractPosixMode(st.permissions(), false);
                    fileEntry.mtimeMs = tmEc ? 0 : FileTimeToUnixMs(ft);
                    if (!visitor(fileEntry)) return false;
                }
            }
            return true;
        }
    } // namespace FsWalkDetail

    struct DirectoryTotals
    {
        int totalFiles{ 0 };
        uint64_t totalBytes{ 0 };
        bool completed{ false };
    };

    inline DirectoryTotals ComputeDirectoryTreeTotals(
        std::vector<std::filesystem::path> const& topLevelPaths,
        std::string_view targetOs,
        std::atomic<bool> const* cancelFlag = nullptr)
    {
        DirectoryTotals out{};
        bool ok = FsWalkDetail::WalkTopLevelPaths(
            topLevelPaths,
            targetOs,
            cancelFlag,
            [&](FsWalkDetail::WalkedEntry const& e) {
                if (!e.isDir)
                {
                    ++out.totalFiles;
                    out.totalBytes += e.sizeBytes;
                }
                return true;
            });
        out.completed = ok;
        return out;
    }

    inline std::string ExtractSafeExtension(std::string_view relPath)
    {
        size_t slash = relPath.rfind('/');
        std::string_view leaf = (slash == std::string_view::npos) ? relPath : relPath.substr(slash + 1);
        size_t dot = leaf.rfind('.');
        if (dot == std::string_view::npos || dot == 0 || dot + 1 >= leaf.size())
        {
            return "(none)";
        }
        std::string_view ext = leaf.substr(dot + 1);
        if (ext.size() > 12)
        {
            return "(other)";
        }
        std::string out;
        out.reserve(ext.size() + 1);
        out.push_back('.');
        for (unsigned char ch : ext)
        {
            if (ch >= 'A' && ch <= 'Z')
            {
                out.push_back(static_cast<char>(ch + ('a' - 'A')));
            }
            else if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9'))
            {
                out.push_back(static_cast<char>(ch));
            }
            else
            {
                return "(other)";
            }
        }
        return out;
    }

    inline std::string FormatTopExtensions(
        std::unordered_map<std::string, int> const& counts,
        size_t maxEntries = 5)
    {
        if (counts.empty()) return "none";
        std::vector<std::pair<std::string, int>> items(counts.begin(), counts.end());
        std::sort(items.begin(), items.end(), [](auto const& a, auto const& b) {
            if (a.second != b.second) return a.second > b.second;
            return a.first < b.first;
        });
        std::string out;
        size_t limit = (std::min)(items.size(), maxEntries);
        for (size_t i = 0; i < limit; ++i)
        {
            if (i > 0) out.push_back(',');
            out += items[i].first;
            out.push_back(':');
            out += std::to_string(items[i].second);
        }
        return out;
    }

    inline std::string FormatTransferMbps(uint64_t bytes, uint64_t elapsedMs)
    {
        double secs = static_cast<double>((std::max<uint64_t>)(elapsedMs, 1u)) / 1000.0;
        double mbps = (static_cast<double>(bytes) / 1048576.0) / secs;
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "%.2f", mbps);
        return std::string(buf);
    }

    struct FileSendResult
    {
        bool ok{ false };
        bool cancelled{ false };
        int filesSent{ 0 };
        int dirsSent{ 0 };
        uint64_t bytesSent{ 0 };
        std::string topExts{ "none" };
        std::string error;
    };

    using EmitFrameFn = std::function<bool(PeerProtocol::PeerMessageType, std::vector<uint8_t> const&)>;
    using SendProgressFn = std::function<void(uint64_t /*bytesSent*/, uint64_t /*totalBytes*/, int /*filesSent*/, int /*totalFiles*/, bool /*manifestFinal*/)>;

    struct StreamFilesOptions
    {
        std::atomic<bool> const* cancelFlag{ nullptr };
        std::function<bool()> cancelCheck;
        std::function<bool()> pauseCheck;
        std::function<bool()> waitWhilePaused; // 挂起等待恢复或取消；恢复返回 true，取消/中止返回 false
        std::function<size_t()> chunkSizeProvider; // 动态分片大小（如 64KB / 256KB），钳制至 [1, kChunkSizeBytes]
        SendProgressFn onProgress;
    };

    // 源端无限大小流式发送器：
    // - 0ms 立即发送初始 0x26 FileStreamManifest（含目录时 manifestFinal=false 并并发后台统计最终总大小后补发 manifestFinal=true）
    // - 顺序递归发送 0x27 FileTreeEntry -> 0x28 FileChunkData (动态 64KB / 256KB) -> 0x29 FileStreamEnd(file)
    // - 支持双向暂停/继续钩子与无损续传；取消时严格禁止补发 0x29 FileStreamEnd(ok=false)（闭合 W3）
    // - 全部完成后发送 0x29 FileStreamEnd(transfer)
    inline FileSendResult StreamFilesToPeer(
        std::string const& transferId,
        std::vector<std::filesystem::path> const& topLevelPaths,
        std::string const& targetOs,
        EmitFrameFn const& emitFrame,
        StreamFilesOptions const& opts)
    {
        FileSendResult result{};
        if (!emitFrame || topLevelPaths.empty())
        {
            result.error = "empty_source";
            return result;
        }

        auto isCancelled = [&]() -> bool {
            if (opts.cancelFlag && opts.cancelFlag->load(std::memory_order_acquire)) return true;
            if (opts.cancelCheck && opts.cancelCheck()) return true;
            return false;
        };

        auto isPaused = [&]() -> bool {
            return opts.pauseCheck && opts.pauseCheck();
        };

        auto waitIfPaused = [&]() -> bool {
            while (!isCancelled() && isPaused())
            {
                if (opts.waitWhilePaused)
                {
                    if (!opts.waitWhilePaused())
                    {
                        return false;
                    }
                }
                else
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
            }
            return !isCancelled();
        };

        enum class EmitStatus : uint8_t
        {
            Ok = 0,
            Cancelled = 1,
            Failed = 2,
        };

        std::mutex emitMutex;
        std::mutex deferredManifestMutex;
        std::optional<FileStreamManifestPayload> deferredFinalManifest;

        auto emitRawWithPauseRetry = [&](PeerProtocol::PeerMessageType type, std::vector<uint8_t> const& bytes) -> EmitStatus {
            for (;;)
            {
                if (isCancelled()) return EmitStatus::Cancelled;
                if (isPaused())
                {
                    if (!waitIfPaused()) return EmitStatus::Cancelled;
                    continue;
                }
                bool ok = false;
                {
                    std::lock_guard<std::mutex> lock(emitMutex);
                    ok = emitFrame(type, bytes);
                }
                if (ok) return EmitStatus::Ok;
                if (isCancelled()) return EmitStatus::Cancelled;
                if (isPaused())
                {
                    // 暂停触发 PurgeStream 导致入队返回 false：等待恢复后原样重发，绝不丢片、不重复哈希
                    if (!waitIfPaused()) return EmitStatus::Cancelled;
                    continue;
                }
                return EmitStatus::Failed;
            }
        };

        auto emitJsonWithPauseRetry = [&](PeerProtocol::PeerMessageType type, std::string const& json) -> EmitStatus {
            std::vector<uint8_t> bytes(json.begin(), json.end());
            return emitRawWithPauseRetry(type, bytes);
        };

        auto flushDeferredManifest = [&]() -> EmitStatus {
            std::optional<FileStreamManifestPayload> pending;
            {
                std::lock_guard<std::mutex> lock(deferredManifestMutex);
                if (deferredFinalManifest.has_value())
                {
                    pending = std::move(deferredFinalManifest);
                    deferredFinalManifest.reset();
                }
            }
            if (pending.has_value())
            {
                return emitJsonWithPauseRetry(
                    PeerProtocol::PeerMessageType::FileStreamManifest,
                    SerializeFileStreamManifest(*pending));
            }
            return EmitStatus::Ok;
        };

        // 0ms 顶层快速检查（不读内容，不递归子目录）
        bool hasDirs = false;
        int initialFiles = 0;
        uint64_t initialBytes = 0;
        for (auto const& p : topLevelPaths)
        {
            std::error_code ec;
            auto st = std::filesystem::status(p, ec);
            if (ec || !std::filesystem::exists(st)) continue;
            if (std::filesystem::is_directory(st))
            {
                hasDirs = true;
            }
            else if (std::filesystem::is_regular_file(st))
            {
                ++initialFiles;
                auto sz = std::filesystem::file_size(p, ec);
                if (!ec) initialBytes += static_cast<uint64_t>(sz);
            }
        }

        std::atomic<bool> manifestFinalFlag{ !hasDirs };
        std::atomic<int> knownTotalFiles{ initialFiles };
        std::atomic<uint64_t> knownTotalBytes{ initialBytes };

        FileStreamManifestPayload initManifest{};
        initManifest.transferId = transferId;
        initManifest.ok = true;
        initManifest.error = "";
        initManifest.manifestFinal = !hasDirs;
        initManifest.totalFiles = hasDirs ? static_cast<int>(topLevelPaths.size()) : initialFiles;
        initManifest.totalBytes = initialBytes;

        auto initStatus = emitJsonWithPauseRetry(
            PeerProtocol::PeerMessageType::FileStreamManifest,
            SerializeFileStreamManifest(initManifest));
        if (initStatus != EmitStatus::Ok)
        {
            result.cancelled = (initStatus == EmitStatus::Cancelled);
            if (!result.cancelled) result.error = "emit_manifest_failed";
            return result;
        }
        if (opts.onProgress)
        {
            opts.onProgress(0, initManifest.totalBytes, 0, initManifest.totalFiles, initManifest.manifestFinal);
        }

        // 若包含目录，并发启动快速目录 stat 统计线程，算完立即补发 manifestFinal=true 的 0x26
        std::atomic<bool> walkerCancel{ false };
        std::thread statThread;
        if (hasDirs)
        {
            statThread = std::thread([&]() {
                DirectoryTotals totals{};
                bool ok = FsWalkDetail::WalkTopLevelPaths(
                    topLevelPaths,
                    targetOs,
                    opts.cancelFlag ? opts.cancelFlag : &walkerCancel,
                    [&](FsWalkDetail::WalkedEntry const& e) {
                        if (walkerCancel.load(std::memory_order_acquire) || isCancelled())
                        {
                            return false;
                        }
                        if (!e.isDir)
                        {
                            ++totals.totalFiles;
                            totals.totalBytes += e.sizeBytes;
                        }
                        return true;
                    });
                if (ok && !walkerCancel.load(std::memory_order_acquire) && !isCancelled())
                {
                    knownTotalFiles.store(totals.totalFiles, std::memory_order_release);
                    knownTotalBytes.store(totals.totalBytes, std::memory_order_release);
                    manifestFinalFlag.store(true, std::memory_order_release);

                    FileStreamManifestPayload finalManifest{};
                    finalManifest.transferId = transferId;
                    finalManifest.ok = true;
                    finalManifest.error = "";
                    finalManifest.manifestFinal = true;
                    finalManifest.totalFiles = totals.totalFiles;
                    finalManifest.totalBytes = totals.totalBytes;

                    if (isPaused())
                    {
                        std::lock_guard<std::mutex> lock(deferredManifestMutex);
                        deferredFinalManifest = std::move(finalManifest);
                    }
                    else
                    {
                        std::string json = SerializeFileStreamManifest(finalManifest);
                        std::vector<uint8_t> bytes(json.begin(), json.end());
                        bool sent = false;
                        {
                            std::lock_guard<std::mutex> lock(emitMutex);
                            if (!walkerCancel.load(std::memory_order_acquire) && !isCancelled())
                            {
                                sent = emitFrame(PeerProtocol::PeerMessageType::FileStreamManifest, bytes);
                            }
                        }
                        if (!sent && isPaused() && !isCancelled())
                        {
                            std::lock_guard<std::mutex> lock(deferredManifestMutex);
                            deferredFinalManifest = std::move(finalManifest);
                        }
                    }
                }
            });
        }

        auto joinStatThread = [&]() {
            if (statThread.joinable())
            {
                statThread.join();
            }
        };

        uint32_t nextEntryId = 1;
        std::vector<uint8_t> readBuf(kChunkSizeBytes);
        std::unordered_map<std::string, int> extCounts;
        bool failed = false;

        bool walked = FsWalkDetail::WalkTopLevelPaths(
            topLevelPaths,
            targetOs,
            opts.cancelFlag,
            [&](FsWalkDetail::WalkedEntry const& e) -> bool {
                if (!waitIfPaused()) return false;
                auto mfSt = flushDeferredManifest();
                if (mfSt == EmitStatus::Cancelled) return false;
                if (mfSt == EmitStatus::Failed)
                {
                    failed = true;
                    result.error = "emit_manifest_failed";
                    return false;
                }

                uint32_t entryId = nextEntryId++;
                FileTreeEntryPayload tree{};
                tree.transferId = transferId;
                tree.entryId = entryId;
                tree.kind = e.isDir ? "dir" : "file";
                tree.relPath = e.relPath;
                tree.sizeBytes = e.sizeBytes;
                tree.posixMode = e.posixMode;
                tree.mtimeMs = e.mtimeMs;

                auto treeSt = emitJsonWithPauseRetry(
                    PeerProtocol::PeerMessageType::FileTreeEntry,
                    SerializeFileTreeEntry(tree));
                if (treeSt == EmitStatus::Cancelled) return false;
                if (treeSt == EmitStatus::Failed)
                {
                    failed = true;
                    result.error = "emit_tree_entry_failed";
                    return false;
                }

                if (e.isDir)
                {
                    ++result.dirsSent;
                    return true;
                }
                ++extCounts[ExtractSafeExtension(e.relPath)];

                std::ifstream fin(e.sourcePath, std::ios::binary);
                if (!fin.is_open())
                {
                    failed = true;
                    result.error = "open_source_file_failed";
                    return false;
                }

                PeerProtocol::CryptoDetail::Sha256Context sha;
                uint64_t fileBytesSent = 0;

                while (fin)
                {
                    if (!waitIfPaused()) return false;
                    auto defSt = flushDeferredManifest();
                    if (defSt == EmitStatus::Cancelled) return false;
                    if (defSt == EmitStatus::Failed)
                    {
                        failed = true;
                        result.error = "emit_manifest_failed";
                        return false;
                    }

                    size_t wantChunk = kChunkSizeBytes;
                    if (opts.chunkSizeProvider)
                    {
                        size_t provided = opts.chunkSizeProvider();
                        if (provided > 0)
                        {
                            wantChunk = std::clamp<size_t>(provided, 1u, kChunkSizeBytes);
                        }
                    }

                    fin.read(reinterpret_cast<char*>(readBuf.data()), static_cast<std::streamsize>(wantChunk));
                    std::streamsize got = fin.gcount();
                    if (got > 0)
                    {
                        auto len = static_cast<size_t>(got);
                        sha.Update(readBuf.data(), len);
                        auto chunkFrame = EncodeFileChunkData(entryId, readBuf.data(), len);
                        auto chunkSt = emitRawWithPauseRetry(PeerProtocol::PeerMessageType::FileChunkData, chunkFrame);
                        if (chunkSt == EmitStatus::Cancelled) return false;
                        if (chunkSt == EmitStatus::Failed)
                        {
                            failed = true;
                            result.error = "emit_chunk_failed";
                            return false;
                        }
                        fileBytesSent += len;
                        result.bytesSent += len;
                        if (opts.onProgress)
                        {
                            opts.onProgress(
                                result.bytesSent,
                                knownTotalBytes.load(std::memory_order_acquire),
                                result.filesSent,
                                knownTotalFiles.load(std::memory_order_acquire),
                                manifestFinalFlag.load(std::memory_order_acquire));
                        }
                    }
                    if (fin.eof()) break;
                    if (fin.fail())
                    {
                        failed = true;
                        result.error = "read_source_file_failed";
                        return false;
                    }
                }

                FileStreamEndPayload fileEnd{};
                fileEnd.transferId = transferId;
                fileEnd.scope = "file";
                fileEnd.entryId = entryId;
                fileEnd.ok = true;
                fileEnd.sha256 = PeerProtocol::BytesToHex(sha.Finalize());
                fileEnd.totalBytes = fileBytesSent;
                fileEnd.totalFiles = 1;

                auto endSt = emitJsonWithPauseRetry(
                    PeerProtocol::PeerMessageType::FileStreamEnd,
                    SerializeFileStreamEnd(fileEnd));
                if (endSt == EmitStatus::Cancelled) return false;
                if (endSt == EmitStatus::Failed)
                {
                    failed = true;
                    result.error = "emit_file_end_failed";
                    return false;
                }

                ++result.filesSent;
                if (opts.onProgress)
                {
                    opts.onProgress(
                        result.bytesSent,
                        knownTotalBytes.load(std::memory_order_acquire),
                        result.filesSent,
                        knownTotalFiles.load(std::memory_order_acquire),
                        manifestFinalFlag.load(std::memory_order_acquire));
                }
                return true;
            });

        if (failed || isCancelled())
        {
            walkerCancel.store(true, std::memory_order_release);
        }
        joinStatThread();
        if (!failed && !isCancelled())
        {
            auto defSt = flushDeferredManifest();
            if (defSt == EmitStatus::Failed)
            {
                failed = true;
                result.error = "emit_manifest_failed";
            }
        }

        bool cancelled = isCancelled();
        result.cancelled = cancelled;
        result.ok = walked && !failed && !cancelled;
        result.topExts = FormatTopExtensions(extCounts);

        // W3: 当流因取消提前终止时，严禁再发送 0x29 FileStreamEnd(ok=false)，防止对端将取消误判为失败
        if (!cancelled)
        {
            FileStreamEndPayload transferEnd{};
            transferEnd.transferId = transferId;
            transferEnd.scope = "transfer";
            transferEnd.entryId = 0;
            transferEnd.ok = result.ok;
            transferEnd.sha256 = "";
            transferEnd.totalBytes = result.bytesSent;
            transferEnd.totalFiles = result.filesSent;
            auto const status = emitJsonWithPauseRetry(
                PeerProtocol::PeerMessageType::FileStreamEnd,
                SerializeFileStreamEnd(transferEnd));
            if (result.ok && status != EmitStatus::Ok)
            {
                result.ok = false;
                result.cancelled = status == EmitStatus::Cancelled;
                result.error = "emit_transfer_end_failed";
            }
        }

        return result;
    }

    // 兼容旧版 6 参数签名
    inline FileSendResult StreamFilesToPeer(
        std::string const& transferId,
        std::vector<std::filesystem::path> const& topLevelPaths,
        std::string const& targetOs,
        EmitFrameFn const& emitFrame,
        std::atomic<bool> const* cancelFlag = nullptr,
        SendProgressFn const& onProgress = nullptr)
    {
        StreamFilesOptions opts{};
        opts.cancelFlag = cancelFlag;
        opts.onProgress = onProgress;
        return StreamFilesToPeer(transferId, topLevelPaths, targetOs, emitFrame, opts);
    }

    // =========================================================================
    // 7. 接收端原子暂存（.midisplay-part）、SHA-256 校验与冲突安全落盘器
    // =========================================================================

    class FileTransferReceiver
    {
    public:
        using FreeSpaceProvider = std::function<std::optional<uint64_t>(std::filesystem::path const&)>;
        using LogCallback = std::function<void(std::string const&)>;

        FileTransferReceiver(
            std::string transferId,
            std::filesystem::path destDir,
            bool sanitizeForWindows = true,
            FreeSpaceProvider freeSpaceProvider = nullptr,
            std::mutex* destRenameMutex = nullptr,
            LogCallback onLog = nullptr)
            : m_transferId(std::move(transferId))
            , m_destDir(std::move(destDir))
            , m_sanitizeForWindows(sanitizeForWindows)
            , m_freeSpaceProvider(std::move(freeSpaceProvider))
            , m_destRenameMutex(destRenameMutex)
            , m_onLog(std::move(onLog))
        {
        }

        void SetLogCallback(LogCallback cb)
        {
            m_onLog = std::move(cb);
        }

        ~FileTransferReceiver()
        {
            if (!m_completed)
            {
                CleanupStaging();
            }
        }

        FileTransferReceiver(FileTransferReceiver const&) = delete;
        FileTransferReceiver& operator=(FileTransferReceiver const&) = delete;

        bool OnManifest(FileStreamManifestPayload const& manifest)
        {
            if (m_aborted || m_completed || manifest.transferId != m_transferId) return false;
            if (!manifest.ok)
            {
                FailAndCleanup(manifest.error.empty() ? "source_error" : manifest.error);
                return false;
            }
            m_receivedManifest = true;
            m_manifestFinal = manifest.manifestFinal;
            m_totalFiles = manifest.totalFiles;
            m_totalBytes = manifest.totalBytes;

            // 确保目标目录存在后再执行剩余空间预检
            std::error_code dirEc;
            std::filesystem::create_directories(m_destDir, dirEc);
            if (dirEc)
            {
                FailAndCleanup("create_dest_dir_failed");
                return false;
            }

            if (m_totalBytes > 0)
            {
                auto freeBytes = QueryFreeSpace(m_destDir);
                if (freeBytes.has_value() && *freeBytes < m_totalBytes + kDiskSpaceSafetyMarginBytes)
                {
                    FailAndCleanup("insufficient_space");
                    return false;
                }
            }
            return true;
        }

        bool OnTreeEntry(FileTreeEntryPayload const& entry)
        {
            if (m_aborted || m_completed || entry.transferId != m_transferId) return false;
            if (m_hasOpenFile)
            {
                FailAndCleanup("unexpected_overlapping_file");
                return false;
            }

            auto segsOpt = ValidateAndSanitizeRelPath(entry.relPath, m_sanitizeForWindows);
            if (!segsOpt || segsOpt->empty())
            {
                FailAndCleanup("invalid_rel_path");
                return false;
            }
            auto const& segs = *segsOpt;
            auto rawSegs = SplitRawValidatedSegments(entry.relPath);
            if (rawSegs.size() != segs.size())
            {
                FailAndCleanup("invalid_rel_path");
                return false;
            }

            std::error_code dirEc;
            std::filesystem::create_directories(m_destDir, dirEc);
            if (dirEc)
            {
                FailAndCleanup("create_dest_dir_failed");
                return false;
            }

            if (entry.kind == "dir")
            {
                auto mapped = ResolveOrAllocateDirectory(rawSegs, segs, segs.size());
                auto targetPath = BuildStagedTargetPath(mapped);
                std::error_code ec;
                std::filesystem::create_directories(targetPath, ec);
                if (ec)
                {
                    FailAndCleanup("create_staged_dir_failed");
                    return false;
                }
                ++m_dirsDone;
                if (entry.mtimeMs > 0)
                {
                    m_dirMtimes.emplace_back(targetPath, entry.mtimeMs);
                }
                return true;
            }

            if (entry.kind != "file")
            {
                FailAndCleanup("unknown_entry_kind");
                return false;
            }

            // 普通文件（防顶层及任意深度子目录同名/大小写/清洗撞名静默截断覆盖）
            std::filesystem::path targetPath;
            if (segs.size() == 1)
            {
                auto allocatedRoot = AllocateTopLevelStagedName(segs[0], /*isDir=*/false);
                auto const& root = CreateStagedRoot(allocatedRoot, /*isDir=*/false);
                targetPath = root.stagingPath;
            }
            else
            {
                auto parentMapped = ResolveOrAllocateDirectory(rawSegs, segs, segs.size() - 1);
                auto parentPath = BuildStagedTargetPath(parentMapped);
                auto foldedParentPrefix = JoinFoldedSegments(parentMapped);
                auto allocatedLeaf = AllocateChildName(segs.back(), /*isDir=*/false, parentPath, foldedParentPrefix);
                targetPath = parentPath / Utf8ToFsPath(allocatedLeaf);
            }

            if (targetPath.has_parent_path())
            {
                std::error_code ec;
                std::filesystem::create_directories(targetPath.parent_path(), ec);
                if (ec)
                {
                    FailAndCleanup("create_parent_dir_failed");
                    return false;
                }
            }

            if (ExistsOnDisk(targetPath))
            {
                FailAndCleanup("file_collision_unexpected");
                return false;
            }

            m_openFile.open(targetPath, std::ios::binary | std::ios::trunc);
            if (!m_openFile.is_open())
            {
                FailAndCleanup("open_staged_file_failed");
                return false;
            }

            m_hasOpenFile = true;
            m_activeEntryId = entry.entryId;
            m_activeFilePath = targetPath;
            m_activeExpectedBytes = entry.sizeBytes;
            m_activeWrittenBytes = 0;
            m_activePosixMode = entry.posixMode;
            m_activeMtimeMs = entry.mtimeMs;
            m_activeSha.Reset();
            ++m_extCounts[ExtractSafeExtension(entry.relPath)];
            return true;
        }

        bool OnChunkData(uint8_t const* payload, size_t len)
        {
            if (m_aborted || m_completed || !m_hasOpenFile) return false;
            uint32_t entryId = 0;
            uint8_t const* data = nullptr;
            size_t dataLen = 0;
            if (!DecodeFileChunkData(payload, len, entryId, data, dataLen) || entryId != m_activeEntryId
                || !md_transfer_accept_chunk(m_activeWrittenBytes, dataLen, m_activeExpectedBytes))
            {
                FailAndCleanup("invalid_chunk_frame");
                return false;
            }
            if (dataLen > 0)
            {
                m_openFile.write(reinterpret_cast<char const*>(data), static_cast<std::streamsize>(dataLen));
                if (!m_openFile.good())
                {
                    FailAndCleanup("write_staged_file_failed");
                    return false;
                }
                m_activeSha.Update(data, dataLen);
                m_activeWrittenBytes += dataLen;
                m_bytesDone += dataLen;
            }
            return true;
        }

        bool OnStreamEnd(FileStreamEndPayload const& end)
        {
            if (m_aborted || m_completed || end.transferId != m_transferId) return false;

            if (end.scope == "file")
            {
                if (!m_hasOpenFile || end.entryId != m_activeEntryId)
                {
                    FailAndCleanup("unexpected_file_end");
                    return false;
                }
                m_openFile.flush();
                bool streamOk = m_openFile.good();
                m_openFile.close();
                m_hasOpenFile = false;

                if (!streamOk || !end.ok || m_openFile.fail() || end.totalBytes != m_activeWrittenBytes || m_activeWrittenBytes != m_activeExpectedBytes)
                {
                    FailAndCleanup("file_transfer_not_ok");
                    return false;
                }

                auto actualSha = PeerProtocol::BytesToHex(m_activeSha.Finalize());
                if (end.sha256.size() != 64 || actualSha != end.sha256)
                {
                    FailAndCleanup("sha256_mismatch");
                    return false;
                }

#ifndef _WIN32
                if ((m_activePosixMode & 0111u) != 0)
                {
                    std::error_code permEc;
                    std::filesystem::permissions(
                        m_activeFilePath,
                        std::filesystem::perms::owner_exec | std::filesystem::perms::group_exec | std::filesystem::perms::others_exec,
                        std::filesystem::perm_options::add,
                        permEc);
                }
#endif
                ApplyUnixMsMtimeBestEffort(m_activeFilePath, m_activeMtimeMs);
                ++m_filesDone;
                return true;
            }

            if (end.scope == "transfer")
            {
                if (m_hasOpenFile || !end.ok || !m_receivedManifest ||
                    !md_transfer_validate_end(m_bytesDone, m_filesDone, end.totalBytes, end.totalFiles,
                        m_totalBytes, m_totalFiles, m_manifestFinal))
                {
                    FailAndCleanup(end.ok ? "unclosed_file_on_transfer_end" : "source_transfer_failed");
                    return false;
                }

                // 逆序回写目录修改时间（子目录先于父目录）
                for (auto it = m_dirMtimes.rbegin(); it != m_dirMtimes.rend(); ++it)
                {
                    ApplyUnixMsMtimeBestEffort(it->first, it->second);
                }

                // 原子重命名每一个顶层暂存项到永不覆盖的最终路径（并发落盘同一目录时通过共享互斥锁串行化）
                m_finalizedPaths.clear();
                {
                    std::unique_lock<std::mutex> renameLock;
                    if (m_destRenameMutex)
                    {
                        renameLock = std::unique_lock<std::mutex>(*m_destRenameMutex);
                    }
                    for (auto const& key : m_stagedOrder)
                    {
                        auto const& root = m_stagedRoots.at(key);
                        int retryCount = 0;
                        auto committedPath = CommitStagedRootNoOverwriteWithRetry(
                            root.stagingPath,
                            m_destDir,
                            root.preferredName,
                            root.isDir,
                            [](std::filesystem::path const& src, std::filesystem::path const& dst) {
                                return TryAtomicRenameNoOverwrite(src, dst);
                            },
                            &retryCount,
                            kMaxAtomicRenameCollisionRetries);
                        if (!committedPath.has_value())
                        {
                            if (renameLock.owns_lock()) renameLock.unlock();
                            FailAndCleanup("atomic_rename_failed");
                            return false;
                        }
                        if (retryCount > 0)
                        {
                            m_collisionRenameCount += retryCount;
                        }
                        m_finalizedPaths.push_back(std::move(*committedPath));
                    }
                }

                m_completed = true;
                return true;
            }

            return false;
        }

        void AbortAndCleanup(std::string reason)
        {
            if (m_completed) return;
            FailAndCleanup(std::move(reason));
        }

        bool IsCompleted() const noexcept { return m_completed; }
        bool IsAborted() const noexcept { return m_aborted; }
        std::string const& ErrorReason() const noexcept { return m_errorReason; }
        bool ManifestFinal() const noexcept { return m_manifestFinal; }
        int TotalFiles() const noexcept { return m_totalFiles; }
        int FilesDone() const noexcept { return m_filesDone; }
        int DirsDone() const noexcept { return m_dirsDone; }
        int CollisionRenameCount() const noexcept { return m_collisionRenameCount; }
        std::string TopExtensionsSummary(size_t maxEntries = 5) const { return FormatTopExtensions(m_extCounts, maxEntries); }
        uint64_t TotalBytes() const noexcept { return m_totalBytes; }
        uint64_t BytesDone() const noexcept { return m_bytesDone; }
        std::vector<std::filesystem::path> const& FinalizedPaths() const noexcept { return m_finalizedPaths; }

    private:
        struct StagedRoot
        {
            std::string preferredName;
            std::filesystem::path stagingPath;
            bool isDir{ false };
        };

        static bool ExistsOnDisk(std::filesystem::path const& p)
        {
            std::error_code ec;
            auto st = std::filesystem::symlink_status(p, ec);
            return !ec && std::filesystem::exists(st);
        }

        static std::vector<std::string> SplitRawValidatedSegments(std::string_view relPath)
        {
            std::vector<std::string> result;
            size_t pos = 0;
            while (pos <= relPath.size())
            {
                size_t slash = relPath.find('/', pos);
                if (slash == std::string_view::npos)
                {
                    result.emplace_back(relPath.substr(pos));
                    break;
                }
                result.emplace_back(relPath.substr(pos, slash - pos));
                pos = slash + 1;
            }
            return result;
        }

        static std::string JoinFoldedSegments(std::vector<std::string> const& segs)
        {
            std::string out;
            for (size_t i = 0; i < segs.size(); ++i)
            {
                if (i > 0) out.push_back('/');
                out += CaseFoldPathSegment(segs[i]);
            }
            return out;
        }

        std::filesystem::path MakeStagingPath(std::string const& rootName) const
        {
            std::string stageName = "." + rootName + "." + m_transferId + ".midisplay-part";
            return m_destDir / Utf8ToFsPath(stageName);
        }

        std::filesystem::path BuildStagedTargetPath(std::vector<std::string> const& mappedSegs) const
        {
            auto rootKey = CaseFoldPathSegment(mappedSegs[0]);
            std::filesystem::path target = m_stagedRoots.at(rootKey).stagingPath;
            for (size_t i = 1; i < mappedSegs.size(); ++i)
            {
                target /= Utf8ToFsPath(mappedSegs[i]);
            }
            return target;
        }

        StagedRoot& CreateStagedRoot(std::string const& allocatedName, bool isDir)
        {
            std::string foldedKey = CaseFoldPathSegment(allocatedName);
            StagedRoot root{};
            root.preferredName = allocatedName;
            root.stagingPath = MakeStagingPath(allocatedName);
            root.isDir = isDir;
            m_stagedOrder.push_back(foldedKey);
            return m_stagedRoots.emplace(std::move(foldedKey), std::move(root)).first->second;
        }

        std::string AllocateTopLevelStagedName(std::string const& preferredName, bool isDir)
        {
            std::string baseFold = CaseFoldPathSegment(preferredName);
            if (m_allocatedFoldedRelPaths.find(baseFold) == m_allocatedFoldedRelPaths.end()
                && !ExistsOnDisk(MakeStagingPath(preferredName)))
            {
                m_allocatedFoldedRelPaths.insert(std::move(baseFold));
                return preferredName;
            }

            auto [stem, ext] = SplitStemAndExtension(preferredName, isDir);
            for (uint64_t idx = 1; idx < 1000000; ++idx)
            {
                std::string cand = stem + " (" + std::to_string(idx) + ")" + ext;
                std::string fold = CaseFoldPathSegment(cand);
                if (m_allocatedFoldedRelPaths.find(fold) == m_allocatedFoldedRelPaths.end()
                    && !ExistsOnDisk(MakeStagingPath(cand)))
                {
                    m_allocatedFoldedRelPaths.insert(std::move(fold));
                    ++m_collisionRenameCount;
                    return cand;
                }
            }
            std::string fallback = stem + " (" + GenerateRandomHex(4) + ")" + ext;
            m_allocatedFoldedRelPaths.insert(CaseFoldPathSegment(fallback));
            ++m_collisionRenameCount;
            return fallback;
        }

        std::string AllocateChildName(
            std::string const& preferredName,
            bool isDir,
            std::filesystem::path const& parentDiskPath,
            std::string const& foldedParentPrefix)
        {
            std::string baseFold = foldedParentPrefix + "/" + CaseFoldPathSegment(preferredName);
            if (m_allocatedFoldedRelPaths.find(baseFold) == m_allocatedFoldedRelPaths.end()
                && !ExistsOnDisk(parentDiskPath / Utf8ToFsPath(preferredName)))
            {
                m_allocatedFoldedRelPaths.insert(std::move(baseFold));
                return preferredName;
            }

            auto [stem, ext] = SplitStemAndExtension(preferredName, isDir);
            for (uint64_t idx = 1; idx < 1000000; ++idx)
            {
                std::string cand = stem + " (" + std::to_string(idx) + ")" + ext;
                std::string fold = foldedParentPrefix + "/" + CaseFoldPathSegment(cand);
                if (m_allocatedFoldedRelPaths.find(fold) == m_allocatedFoldedRelPaths.end()
                    && !ExistsOnDisk(parentDiskPath / Utf8ToFsPath(cand)))
                {
                    m_allocatedFoldedRelPaths.insert(std::move(fold));
                    ++m_collisionRenameCount;
                    return cand;
                }
            }
            std::string fallback = stem + " (" + GenerateRandomHex(4) + ")" + ext;
            m_allocatedFoldedRelPaths.insert(foldedParentPrefix + "/" + CaseFoldPathSegment(fallback));
            ++m_collisionRenameCount;
            return fallback;
        }

        std::vector<std::string> ResolveOrAllocateDirectory(
            std::vector<std::string> const& rawSegs,
            std::vector<std::string> const& sanSegs,
            size_t depth)
        {
            std::vector<std::string> mapped;
            std::string rawPrefix;
            for (size_t level = 0; level < depth; ++level)
            {
                if (level > 0) rawPrefix.push_back('/');
                rawPrefix += rawSegs[level];

                auto it = m_incomingDirMappedRel.find(rawPrefix);
                if (it != m_incomingDirMappedRel.end())
                {
                    mapped = it->second;
                    continue;
                }

                if (level == 0)
                {
                    auto allocatedRoot = AllocateTopLevelStagedName(sanSegs[0], /*isDir=*/true);
                    CreateStagedRoot(allocatedRoot, /*isDir=*/true);
                    mapped = { std::move(allocatedRoot) };
                    m_incomingDirMappedRel.emplace(rawPrefix, mapped);
                }
                else
                {
                    auto parentDiskPath = BuildStagedTargetPath(mapped);
                    auto foldedParentPrefix = JoinFoldedSegments(mapped);
                    auto allocatedChild = AllocateChildName(sanSegs[level], /*isDir=*/true, parentDiskPath, foldedParentPrefix);
                    mapped.push_back(std::move(allocatedChild));
                    m_incomingDirMappedRel.emplace(rawPrefix, mapped);
                }
            }
            return mapped;
        }

        std::optional<uint64_t> QueryFreeSpace(std::filesystem::path const& dir) const
        {
            if (m_freeSpaceProvider)
            {
                return m_freeSpaceProvider(dir);
            }
            std::error_code ec;
            auto info = std::filesystem::space(dir, ec);
            if (ec) return std::nullopt;
            return static_cast<uint64_t>(info.available);
        }

        void EmitLog(std::string const& line) const
        {
            if (m_onLog)
            {
                m_onLog(line);
            }
        }

        void FailAndCleanup(std::string reason)
        {
            bool wasAborted = m_aborted;
            m_aborted = true;
            if (m_errorReason.empty()) m_errorReason = std::move(reason);
            if (!wasAborted)
            {
                EmitLog("[XFER #" + m_transferId + "] fail dir=rx reason=" + m_errorReason
                    + " done=" + std::to_string(m_bytesDone) + "/" + std::to_string(m_totalBytes));
            }
            CleanupStaging();
        }

        void CleanupStaging()
        {
            if (m_openFile.is_open())
            {
                m_openFile.close();
            }
            m_hasOpenFile = false;
            for (auto const& [_, root] : m_stagedRoots)
            {
                std::error_code ec;
                std::filesystem::remove_all(root.stagingPath, ec);
            }
        }

        std::string m_transferId;
        std::filesystem::path m_destDir;
        bool m_sanitizeForWindows{ true };
        FreeSpaceProvider m_freeSpaceProvider;
        std::mutex* m_destRenameMutex{ nullptr };
        LogCallback m_onLog;

        bool m_receivedManifest{ false };
        bool m_manifestFinal{ false };
        int m_totalFiles{ 0 };
        int m_filesDone{ 0 };
        int m_dirsDone{ 0 };
        int m_collisionRenameCount{ 0 };
        uint64_t m_totalBytes{ 0 };
        uint64_t m_bytesDone{ 0 };

        bool m_hasOpenFile{ false };
        uint32_t m_activeEntryId{ 0 };
        std::filesystem::path m_activeFilePath;
        uint64_t m_activeExpectedBytes{ 0 };
        uint64_t m_activeWrittenBytes{ 0 };
        uint32_t m_activePosixMode{ 0644 };
        int64_t m_activeMtimeMs{ 0 };
        std::ofstream m_openFile;
        PeerProtocol::CryptoDetail::Sha256Context m_activeSha;

        std::vector<std::string> m_stagedOrder;
        std::unordered_map<std::string, StagedRoot> m_stagedRoots;
        std::unordered_map<std::string, std::vector<std::string>> m_incomingDirMappedRel;
        std::unordered_set<std::string> m_allocatedFoldedRelPaths;
        std::unordered_map<std::string, int> m_extCounts;
        std::vector<std::pair<std::filesystem::path, int64_t>> m_dirMtimes;
        std::vector<std::filesystem::path> m_finalizedPaths;

        bool m_completed{ false };
        bool m_aborted{ false };
        std::string m_errorReason;
    };

    // =========================================================================
    // 8. EWMA 速率 / ETA 平滑与 250ms 胶囊显隐 / 4.5s 自动收起状态机
    // =========================================================================

    enum class TransferDirection : int
    {
        None = 0,
        Sending = 1,
        Receiving = 2,
    };

    enum class TransferPhase : int
    {
        Idle = 0,
        Running = 1,
        Completed = 2,
        Failed = 3,
        Cancelled = 4,
        Paused = 5,
    };

    inline constexpr bool IsOngoing(TransferPhase phase) noexcept
    {
        return phase == TransferPhase::Running || phase == TransferPhase::Paused;
    }

    inline constexpr bool IsRunning(TransferPhase phase) noexcept
    {
        return phase == TransferPhase::Running;
    }

    inline constexpr bool IsPaused(TransferPhase phase) noexcept
    {
        return phase == TransferPhase::Paused;
    }

    inline constexpr bool IsTerminal(TransferPhase phase) noexcept
    {
        return phase == TransferPhase::Completed
            || phase == TransferPhase::Failed
            || phase == TransferPhase::Cancelled;
    }

    enum class PasteTargetKind : int
    {
        Desktop = 0,
        Explorer = 1,
        OtherApp = 2,
    };

    struct TransferProgressSnapshot
    {
        std::string transferId;
        uint32_t slotId{ 0 };
        uint64_t sequence{ 0 };
        TransferDirection direction{ TransferDirection::None };
        TransferPhase phase{ TransferPhase::Idle };
        PasteTargetKind targetKind{ PasteTargetKind::OtherApp };
        std::string headline;
        std::string destDirUtf8;
        std::string firstFinalizedPathUtf8;
        std::string errorMessage;

        bool manifestFinal{ false };
        int filesDone{ 0 };
        int totalFiles{ 0 };
        uint64_t bytesDone{ 0 };
        uint64_t totalBytes{ 0 };
        int percent{ 0 };
        double ewmaBytesPerSec{ 0.0 };
        int etaSeconds{ -1 };

        bool isDragDrop{ false };
        bool fallbackDefaultNotice{ false };
        bool capsuleVisible{ false };
        bool capsuleCollapsed{ false };
        bool completedUnder250ms{ false };
        uint64_t startedAtMs{ 0 };
        uint64_t completedAtMs{ 0 };

        uint64_t CompleteBannerHoldMs() const noexcept
        {
            return completedUnder250ms ? kFastCompleteBannerHoldMs : kCompleteBannerHoldMs;
        }
    };

    using TransferSnapshot = TransferProgressSnapshot;

    class TransferProgressTracker
    {
    public:
        static constexpr double kEwmaAlpha = 0.30;

        void Begin(
            std::string transferId,
            TransferDirection direction,
            std::string headline,
            PasteTargetKind targetKind,
            std::string destDirUtf8,
            uint64_t nowMs,
            int initialTotalFiles,
            uint64_t initialTotalBytes,
            bool manifestFinal,
            uint32_t slotId = 0,
            bool isDragDrop = false)
        {
            m_snap = {};
            m_snap.transferId = std::move(transferId);
            m_snap.slotId = slotId;
            m_snap.sequence = 1;
            m_snap.direction = direction;
            m_snap.phase = TransferPhase::Running;
            m_snap.targetKind = targetKind;
            m_snap.headline = std::move(headline);
            m_snap.destDirUtf8 = std::move(destDirUtf8);
            m_snap.manifestFinal = manifestFinal;
            m_snap.totalFiles = initialTotalFiles;
            m_snap.totalBytes = initialTotalBytes;
            m_snap.isDragDrop = isDragDrop;
            m_snap.startedAtMs = nowMs;
            m_snap.capsuleVisible = true;
            m_snap.capsuleCollapsed = false;
            m_lastSampleMs = nowMs;
            m_lastSampleBytes = 0;
            m_capsuleShownAtMs = nowMs;
            m_hasEwma = false;
        }

        void Update(
            uint64_t nowMs,
            uint64_t bytesDone,
            uint64_t totalBytes,
            int filesDone,
            int totalFiles,
            bool manifestFinal)
        {
            if (m_snap.phase == TransferPhase::Paused)
            {
                UpdateWhilePaused(bytesDone, totalBytes, filesDone, totalFiles, manifestFinal);
                return;
            }
            if (m_snap.phase != TransferPhase::Running) return;

            m_snap.bytesDone = bytesDone;
            if (totalBytes > 0 || manifestFinal) m_snap.totalBytes = totalBytes;
            m_snap.filesDone = filesDone;
            if (totalFiles > 0 || manifestFinal) m_snap.totalFiles = totalFiles;
            m_snap.manifestFinal = manifestFinal;
            RecomputePercent();

            // EWMA 速率采样（>= 50ms 才更新，避免抖动）
            if (nowMs > m_lastSampleMs && (nowMs - m_lastSampleMs) >= 50)
            {
                uint64_t dtMs = nowMs - m_lastSampleMs;
                uint64_t dBytes = (bytesDone >= m_lastSampleBytes) ? (bytesDone - m_lastSampleBytes) : 0;
                double instBps = (static_cast<double>(dBytes) * 1000.0) / static_cast<double>(dtMs);
                if (!m_hasEwma)
                {
                    m_snap.ewmaBytesPerSec = instBps;
                    m_hasEwma = true;
                }
                else
                {
                    m_snap.ewmaBytesPerSec = kEwmaAlpha * instBps + (1.0 - kEwmaAlpha) * m_snap.ewmaBytesPerSec;
                }
                m_lastSampleMs = nowMs;
                m_lastSampleBytes = bytesDone;
            }

            if (m_snap.manifestFinal && m_snap.totalBytes > m_snap.bytesDone && m_snap.ewmaBytesPerSec > 1.0)
            {
                double rem = static_cast<double>(m_snap.totalBytes - m_snap.bytesDone) / m_snap.ewmaBytesPerSec;
                m_snap.etaSeconds = static_cast<int>(std::ceil(rem));
            }
            else
            {
                m_snap.etaSeconds = -1;
            }

            ++m_snap.sequence;
            TickCapsuleVisibility(nowMs);
        }

        // 暂停态吸收在途 1~2 个分片：更新字节与百分比，但绝不将状态改回 Running，速度保持 0
        void UpdateWhilePaused(
            uint64_t bytesDone,
            uint64_t totalBytes,
            int filesDone,
            int totalFiles,
            bool manifestFinal)
        {
            if (m_snap.phase != TransferPhase::Paused) return;
            m_snap.bytesDone = (std::max)(m_snap.bytesDone, bytesDone);
            if (totalBytes > 0 || manifestFinal) m_snap.totalBytes = totalBytes;
            m_snap.filesDone = (std::max)(m_snap.filesDone, filesDone);
            if (totalFiles > 0 || manifestFinal) m_snap.totalFiles = totalFiles;
            m_snap.manifestFinal = manifestFinal || m_snap.manifestFinal;
            RecomputePercent();
            m_snap.ewmaBytesPerSec = 0.0;
            m_snap.etaSeconds = -1;
            m_lastSampleBytes = m_snap.bytesDone;
            ++m_snap.sequence;
        }

        bool MarkPaused(uint64_t nowMs)
        {
            if (m_snap.phase != TransferPhase::Running) return false;
            m_snap.phase = TransferPhase::Paused;
            m_snap.ewmaBytesPerSec = 0.0;
            m_snap.etaSeconds = -1;
            m_snap.capsuleVisible = true;
            m_snap.capsuleCollapsed = false;
            m_lastSampleMs = nowMs;
            m_lastSampleBytes = m_snap.bytesDone;
            m_hasEwma = false;
            ++m_snap.sequence;
            return true;
        }

        bool MarkResumed(uint64_t nowMs)
        {
            if (m_snap.phase != TransferPhase::Paused) return false;
            m_snap.phase = TransferPhase::Running;
            m_snap.ewmaBytesPerSec = 0.0;
            m_snap.etaSeconds = -1;
            m_snap.capsuleVisible = true;
            m_snap.capsuleCollapsed = false;
            m_lastSampleMs = nowMs;
            m_lastSampleBytes = m_snap.bytesDone;
            m_hasEwma = false;
            ++m_snap.sequence;
            return true;
        }

        void TickCapsuleVisibility(uint64_t nowMs)
        {
            if (!IsOngoing(m_snap.phase)) return;
            // 传输期间（含暂停态）全程常驻，绝不自动隐藏或折叠
            m_snap.capsuleVisible = true;
            m_snap.capsuleCollapsed = false;
            if (m_capsuleShownAtMs == 0)
            {
                m_capsuleShownAtMs = nowMs;
            }
        }

        // 传输进行中再次按下 Ctrl+V：保持胶囊常驻可见
        void RevealCapsule(uint64_t nowMs)
        {
            if (!IsOngoing(m_snap.phase)) return;
            m_snap.capsuleVisible = true;
            m_snap.capsuleCollapsed = false;
            m_capsuleShownAtMs = nowMs;
        }

        bool DismissTerminalCapsule()
        {
            if (IsTerminal(m_snap.phase))
            {
                Reset();
                return true;
            }
            return false;
        }

        bool MarkCompleted(uint64_t nowMs, std::string firstFinalizedPathUtf8 = {}, bool fallbackDefaultNotice = false)
        {
            uint64_t elapsed = (nowMs >= m_snap.startedAtMs) ? (nowMs - m_snap.startedAtMs) : 0;
            m_snap.phase = TransferPhase::Completed;
            m_snap.manifestFinal = true;
            m_snap.percent = 100;
            m_snap.etaSeconds = 0;
            m_snap.completedAtMs = nowMs;
            m_snap.completedUnder250ms = (elapsed < kFastTransferThresholdMs);
            m_snap.fallbackDefaultNotice = fallbackDefaultNotice;
            if (!firstFinalizedPathUtf8.empty())
            {
                m_snap.firstFinalizedPathUtf8 = std::move(firstFinalizedPathUtf8);
            }
            // 无论是否 < 250ms，均保持胶囊可见（小文件停留 1s，普通/大文件停留 3s，由宿主定时器收起）
            m_snap.capsuleVisible = true;
            m_snap.capsuleCollapsed = false;
            m_capsuleShownAtMs = nowMs;
            ++m_snap.sequence;
            return m_snap.completedUnder250ms;
        }

        void MarkFailed(uint64_t nowMs, std::string errorMessage)
        {
            m_snap.phase = TransferPhase::Failed;
            m_snap.errorMessage = std::move(errorMessage);
            m_snap.ewmaBytesPerSec = 0.0;
            m_snap.etaSeconds = -1;
            m_snap.completedAtMs = nowMs;
            m_snap.capsuleVisible = true;
            m_snap.capsuleCollapsed = false;
            m_capsuleShownAtMs = nowMs;
            ++m_snap.sequence;
        }

        void MarkCancelled(uint64_t nowMs)
        {
            m_snap.phase = TransferPhase::Cancelled;
            m_snap.ewmaBytesPerSec = 0.0;
            m_snap.etaSeconds = -1;
            m_snap.completedAtMs = nowMs;
            m_snap.capsuleVisible = false;
            m_snap.capsuleCollapsed = true;
            ++m_snap.sequence;
        }

        void Reset()
        {
            m_snap = {};
            m_lastSampleMs = 0;
            m_lastSampleBytes = 0;
            m_capsuleShownAtMs = 0;
            m_hasEwma = false;
        }

        TransferProgressSnapshot const& Snapshot() const noexcept { return m_snap; }

    private:
        void RecomputePercent() noexcept
        {
            if (m_snap.manifestFinal && m_snap.totalBytes > 0)
            {
                double pct = (static_cast<double>(m_snap.bytesDone) * 100.0) / static_cast<double>(m_snap.totalBytes);
                m_snap.percent = std::clamp(static_cast<int>(std::lround(pct)), 0, 100);
            }
            else if (m_snap.manifestFinal && m_snap.totalBytes == 0 && m_snap.totalFiles > 0)
            {
                double pct = (static_cast<double>(m_snap.filesDone) * 100.0) / static_cast<double>(m_snap.totalFiles);
                m_snap.percent = std::clamp(static_cast<int>(std::lround(pct)), 0, 100);
            }
            else
            {
                m_snap.percent = 0;
            }
        }

        TransferProgressSnapshot m_snap{};
        uint64_t m_lastSampleMs{ 0 };
        uint64_t m_lastSampleBytes{ 0 };
        uint64_t m_capsuleShownAtMs{ 0 };
        bool m_hasEwma{ false };
    };

    // =========================================================================
    // 9. Priority + DRR Bulk 帧调度器（跨平台零 Win32 依赖，抗队头阻塞 + 背压 + 瞬时让渡）
    // =========================================================================

    enum class BulkPriority : uint8_t
    {
        P0 = 0,   // 0x21..0x23 剪贴板 Blob、0x26 Manifest、0x27 TreeEntry、0x29 StreamEnd
        P1 = 1,   // 小文件 (manifestFinal && totalBytes <= 32MB) 或任意新流前 2MB 突发
        P2 = 2,   // 大文件常规分片（多流 DRR 字节公平交替）
        Auto = 255,
    };

    struct BulkFrame
    {
        PeerProtocol::PeerMessageType msgType{ PeerProtocol::PeerMessageType::FileChunkData };
        uint16_t streamId{ 0 };
        BulkPriority priority{ BulkPriority::Auto };
        std::vector<uint8_t> payload;
    };

    class BulkFrameScheduler
    {
    public:
        static constexpr size_t kDrrQuantumBytes = kSmallChunkSizeBytes; // 64 KB DRR 量子

        explicit BulkFrameScheduler(size_t maxQueuedPerStream = kMaxBulkQueuedFramesPerStream)
            : m_maxQueuedPerStream(maxQueuedPerStream > 0 ? maxQueuedPerStream : 1u)
        {
        }

        static bool IsControlOrMetaBulkMessage(PeerProtocol::PeerMessageType msgType) noexcept
        {
            switch (msgType)
            {
            case PeerProtocol::PeerMessageType::ClipboardBlobStart:
            case PeerProtocol::PeerMessageType::ClipboardBlobChunk:
            case PeerProtocol::PeerMessageType::ClipboardBlobEnd:
            case PeerProtocol::PeerMessageType::FileStreamManifest:
            case PeerProtocol::PeerMessageType::FileTreeEntry:
            case PeerProtocol::PeerMessageType::FileStreamEnd:
                return true;
            default:
                return false;
            }
        }

        static bool IsFileTransferBulkMessage(PeerProtocol::PeerMessageType msgType) noexcept
        {
            switch (msgType)
            {
            case PeerProtocol::PeerMessageType::FileStreamManifest:
            case PeerProtocol::PeerMessageType::FileTreeEntry:
            case PeerProtocol::PeerMessageType::FileChunkData:
            case PeerProtocol::PeerMessageType::FileStreamEnd:
                return true;
            default:
                return false;
            }
        }

        void SetStreamMetadata(uint16_t streamId, bool manifestFinal, uint64_t totalBytes)
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto& st = EnsureStreamLocked(streamId);
            st.isFileStream = true;
            st.activeFileStream = true;
            st.removeWhenDrained = false;
            st.isSmallFile = manifestFinal && (totalBytes <= kSmallFilePriorityThresholdBytes);
        }

        void UnblockStream(uint16_t streamId)
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto it = m_streams.find(streamId);
            if (it != m_streams.end())
            {
                it->second.blocked = false;
                m_notFullCv.notify_all();
            }
        }

        void RemoveStream(uint16_t streamId)
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto it = m_streams.find(streamId);
            if (it == m_streams.end()) return;
            if (!it->second.queue.empty())
            {
                it->second.removeWhenDrained = true;
                it->second.activeFileStream = false;
                ++it->second.purgeEpoch;
                m_notFullCv.notify_all();
                return;
            }
            it->second.blocked = true;
            it->second.activeFileStream = false;
            ++it->second.purgeEpoch;
            RemoveFromOrderLocked(streamId);
            m_streams.erase(it);
            m_notFullCv.notify_all();
        }

        // 暂停或取消指定流时，立即移除该流所有尚未发出的排队帧（按原 FIFO 顺序返回供暂停无损续传或取消丢弃）
        // 并立即唤醒所有阻塞在 Enqueue 的发送线程。
        std::vector<BulkFrame> PurgeStream(uint16_t streamId, bool rejectFutureUntilUnblocked = false)
        {
            std::vector<BulkFrame> purged;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                auto it = m_streams.find(streamId);
                if (it == m_streams.end())
                {
                    if (rejectFutureUntilUnblocked)
                    {
                        auto& st = EnsureStreamLocked(streamId);
                        st.blocked = true;
                        ++st.purgeEpoch;
                    }
                    return purged;
                }
                auto& st = it->second;
                if (rejectFutureUntilUnblocked)
                {
                    st.blocked = true;
                }
                ++st.purgeEpoch;
                st.deficitBytes = 0;
                st.activeFileStream = false;
                purged.reserve(st.queue.size());
                while (!st.queue.empty())
                {
                    BulkFrame f = std::move(st.queue.front());
                    st.queue.pop_front();
                    if (f.msgType == PeerProtocol::PeerMessageType::FileChunkData)
                    {
                        uint64_t dataBytes = f.payload.size() > 4 ? static_cast<uint64_t>(f.payload.size() - 4) : 0;
                        st.bytesEnqueued = (st.bytesEnqueued >= dataBytes) ? (st.bytesEnqueued - dataBytes) : 0;
                    }
                    purged.push_back(std::move(f));
                }
                RemoveFromOrderLocked(streamId);
            }
            m_notFullCv.notify_all();
            return purged;
        }

        // 通道断线时清空全部排队帧并唤醒所有阻塞入队者返回 false（不永久关闭调度器，便于 Bulk 重连后继续使用）
        // 同时将当前活跃文件流置 blocked = true，避免通道瞬断重连后继续写入导致对端字节缺口
        void FlushAndFailWaiters()
        {
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                ++m_globalFlushEpoch;
                for (auto it = m_streams.begin(); it != m_streams.end();)
                {
                    auto& st = it->second;
                    if (st.activeFileStream)
                    {
                        st.blocked = true;
                    }
                    st.queue.clear();
                    st.deficitBytes = 0;
                    st.activeFileStream = false;
                    ++st.purgeEpoch;
                    if (st.removeWhenDrained)
                    {
                        it = m_streams.erase(it);
                    }
                    else
                    {
                        ++it;
                    }
                }
                m_rrOrder.clear();
            }
            m_notFullCv.notify_all();
        }

        void Shutdown()
        {
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_shutdown = true;
                for (auto& [sid, st] : m_streams)
                {
                    st.queue.clear();
                    ++st.purgeEpoch;
                }
                m_rrOrder.clear();
            }
            m_notEmptyCv.notify_all();
            m_notFullCv.notify_all();
        }

        void ResetForRestart()
        {
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_shutdown = false;
                m_streams.clear();
                m_rrOrder.clear();
            }
            m_notEmptyCv.notify_all();
            m_notFullCv.notify_all();
        }

        // 阻塞入队（单流最多排队 m_maxQueuedPerStream 帧）；
        // 被 PurgeStream / FlushAndFailWaiters / Shutdown 唤醒时立即返回 false。
        bool Enqueue(BulkFrame frame)
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            if (m_shutdown) return false;

            uint16_t const streamId = frame.streamId;
            uint64_t startStreamEpoch = 0;
            uint64_t const startGlobalEpoch = m_globalFlushEpoch;
            {
                auto& initSt = EnsureStreamLocked(streamId);
                if (initSt.blocked) return false;
                initSt.removeWhenDrained = false;
                startStreamEpoch = initSt.purgeEpoch;
            }

            for (;;)
            {
                auto it = m_streams.find(streamId);
                if (m_shutdown
                    || it == m_streams.end()
                    || it->second.blocked
                    || it->second.purgeEpoch != startStreamEpoch
                    || m_globalFlushEpoch != startGlobalEpoch)
                {
                    return false;
                }
                if (it->second.queue.size() < m_maxQueuedPerStream)
                {
                    break;
                }
                m_notFullCv.wait(lock);
            }

            auto it = m_streams.find(streamId);
            if (m_shutdown
                || it == m_streams.end()
                || it->second.blocked
                || it->second.purgeEpoch != startStreamEpoch
                || m_globalFlushEpoch != startGlobalEpoch)
            {
                return false;
            }

            auto& stream = it->second;
            stream.removeWhenDrained = false;
            if (IsFileTransferBulkMessage(frame.msgType))
            {
                stream.isFileStream = true;
                stream.activeFileStream = true;
            }

            // 自动探测 0x26 FileStreamManifest 的小文件特征（manifestFinal && totalBytes <= 32MB）
            if (frame.msgType == PeerProtocol::PeerMessageType::FileStreamManifest && !frame.payload.empty())
            {
                std::string_view sv(reinterpret_cast<char const*>(frame.payload.data()), frame.payload.size());
                if (auto mf = ParseFileStreamManifest(sv))
                {
                    stream.isSmallFile = mf->manifestFinal && (mf->totalBytes <= kSmallFilePriorityThresholdBytes);
                }
            }

            // 解析最终调度优先级（P0 > P1 > P2）
            BulkPriority resolved = frame.priority;
            if (resolved == BulkPriority::Auto)
            {
                if (IsControlOrMetaBulkMessage(frame.msgType))
                {
                    resolved = BulkPriority::P0;
                }
                else if (frame.msgType == PeerProtocol::PeerMessageType::FileChunkData)
                {
                    if (stream.isSmallFile || stream.bytesEnqueued < kStreamBurstPriorityBytes)
                    {
                        resolved = BulkPriority::P1;
                    }
                    else
                    {
                        resolved = BulkPriority::P2;
                    }
                }
                else
                {
                    resolved = BulkPriority::P0;
                }
            }
            frame.priority = resolved;

            if (frame.msgType == PeerProtocol::PeerMessageType::FileChunkData)
            {
                uint64_t dataBytes = frame.payload.size() > 4 ? static_cast<uint64_t>(frame.payload.size() - 4) : 0;
                stream.bytesEnqueued += dataBytes;
            }

            bool wasEmpty = stream.queue.empty();
            stream.queue.push_back(std::move(frame));
            if (wasEmpty)
            {
                AppendOrderIfMissingLocked(stream.streamId);
            }

            lock.unlock();
            m_notEmptyCv.notify_one();
            return true;
        }

        // 阻塞出队：严格遵循跨流 P0 > P1 > P2 抢占、同流严格 FIFO 保序、同级 P2 DRR 字节公平交替
        std::optional<BulkFrame> Dequeue()
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_notEmptyCv.wait(lock, [&]() {
                return m_shutdown || !m_rrOrder.empty();
            });
            if (m_shutdown && m_rrOrder.empty())
            {
                return std::nullopt;
            }
            if (m_shutdown)
            {
                return std::nullopt;
            }
            auto result = PopNextLocked();
            lock.unlock();
            if (result.has_value())
            {
                m_notFullCv.notify_all();
            }
            return result;
        }

        // 非阻塞出队（便于单测确定性校验调度顺序）
        std::optional<BulkFrame> TryDequeue()
        {
            std::optional<BulkFrame> result;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_rrOrder.empty()) return std::nullopt;
                result = PopNextLocked();
            }
            if (result.has_value())
            {
                m_notFullCv.notify_all();
            }
            return result;
        }

        // 活跃文件流数 > 1 或存在 P0/P1 排队帧时返回 true（64KB 分片），否则 false（256KB 分片）
        bool ShouldUseSmallChunks() const
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            size_t activeFileStreams = 0;
            for (auto const& [sid, st] : m_streams)
            {
                if (st.activeFileStream && !st.blocked)
                {
                    ++activeFileStreams;
                }
                for (auto const& f : st.queue)
                {
                    if (f.priority == BulkPriority::P0 || f.priority == BulkPriority::P1)
                    {
                        return true;
                    }
                }
            }
            return activeFileStreams > 1u;
        }

        size_t QueuedCountForStream(uint16_t streamId) const
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto it = m_streams.find(streamId);
            return (it != m_streams.end()) ? it->second.queue.size() : 0u;
        }

        size_t TotalQueuedFrames() const
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            size_t total = 0;
            for (auto const& [sid, st] : m_streams)
            {
                total += st.queue.size();
            }
            return total;
        }

    private:
        struct StreamState
        {
            uint16_t streamId{ 0 };
            bool isFileStream{ false };
            bool activeFileStream{ false };
            bool isSmallFile{ false };
            bool blocked{ false };
            bool removeWhenDrained{ false };
            uint64_t bytesEnqueued{ 0 };
            uint64_t purgeEpoch{ 0 };
            size_t deficitBytes{ 0 };
            std::deque<BulkFrame> queue;
        };

        StreamState& EnsureStreamLocked(uint16_t streamId)
        {
            auto it = m_streams.find(streamId);
            if (it != m_streams.end()) return it->second;
            StreamState st{};
            st.streamId = streamId;
            return m_streams.emplace(streamId, std::move(st)).first->second;
        }

        void AppendOrderIfMissingLocked(uint16_t streamId)
        {
            if (std::find(m_rrOrder.begin(), m_rrOrder.end(), streamId) == m_rrOrder.end())
            {
                m_rrOrder.push_back(streamId);
            }
        }

        void RemoveFromOrderLocked(uint16_t streamId)
        {
            m_rrOrder.erase(std::remove(m_rrOrder.begin(), m_rrOrder.end(), streamId), m_rrOrder.end());
        }

        static bool IsTransferEndFrame(BulkFrame const& frame)
        {
            if (frame.msgType != PeerProtocol::PeerMessageType::FileStreamEnd || frame.payload.empty())
            {
                return false;
            }
            std::string_view sv(reinterpret_cast<char const*>(frame.payload.data()), frame.payload.size());
            auto end = ParseFileStreamEnd(sv);
            return end.has_value() && end->scope == "transfer";
        }

        std::optional<BulkFrame> PopFromStreamLocked(size_t orderIndex, bool deductDeficit)
        {
            uint16_t sid = m_rrOrder[orderIndex];
            auto it = m_streams.find(sid);
            if (it == m_streams.end() || it->second.queue.empty())
            {
                m_rrOrder.erase(m_rrOrder.begin() + static_cast<ptrdiff_t>(orderIndex));
                return std::nullopt;
            }
            auto& st = it->second;
            BulkFrame out = std::move(st.queue.front());
            st.queue.pop_front();

            size_t const frameCost = (std::max)(size_t{ 1 }, out.payload.size());
            if (deductDeficit)
            {
                st.deficitBytes = (st.deficitBytes >= frameCost) ? (st.deficitBytes - frameCost) : 0u;
            }
            if (IsTransferEndFrame(out))
            {
                st.activeFileStream = false;
            }

            m_rrOrder.erase(m_rrOrder.begin() + static_cast<ptrdiff_t>(orderIndex));
            if (st.queue.empty())
            {
                st.deficitBytes = 0;
                if (st.removeWhenDrained)
                {
                    m_streams.erase(it);
                }
            }
            else
            {
                // 轮转至队尾，保证同优先级流公平交替
                m_rrOrder.push_back(sid);
            }
            return out;
        }

        std::optional<BulkFrame> PopNextLocked()
        {
            // 清理空流项
            m_rrOrder.erase(
                std::remove_if(m_rrOrder.begin(), m_rrOrder.end(), [&](uint16_t sid) {
                    auto it = m_streams.find(sid);
                    return it == m_streams.end() || it->second.queue.empty();
                }),
                m_rrOrder.end());
            if (m_rrOrder.empty()) return std::nullopt;

            // 1. 严格优先扫描队头为 P0 的流（跨流抢占，同流内严格保序）
            for (size_t i = 0; i < m_rrOrder.size(); ++i)
            {
                auto& st = m_streams.at(m_rrOrder[i]);
                if (st.queue.front().priority == BulkPriority::P0)
                {
                    return PopFromStreamLocked(i, /*deductDeficit=*/false);
                }
            }

            // 2. 扫描队头为 P1 的流（小文件 / 前 2MB 突发，轮询公平调度）
            for (size_t i = 0; i < m_rrOrder.size(); ++i)
            {
                auto& st = m_streams.at(m_rrOrder[i]);
                if (st.queue.front().priority == BulkPriority::P1)
                {
                    return PopFromStreamLocked(i, /*deductDeficit=*/false);
                }
            }

            // 3. P2 大文件流采用 DRR（Deficit Round-Robin，量子 64KB）字节级公平交替
            // 最多循环 8 轮（512KB > 256KB 最大分片），必定终止
            for (int round = 0; round < 8 && !m_rrOrder.empty(); ++round)
            {
                size_t const n = m_rrOrder.size();
                for (size_t step = 0; step < n; ++step)
                {
                    uint16_t sid = m_rrOrder.front();
                    auto& st = m_streams.at(sid);
                    size_t const frameCost = (std::max)(size_t{ 1 }, st.queue.front().payload.size());
                    st.deficitBytes += kDrrQuantumBytes;
                    if (st.deficitBytes >= frameCost)
                    {
                        return PopFromStreamLocked(0, /*deductDeficit=*/true);
                    }
                    // 本轮额度不足以发出一整帧：保留累计 deficit 并轮转到队尾
                    m_rrOrder.pop_front();
                    m_rrOrder.push_back(sid);
                }
            }

            // 兜底：若存在极端异常大帧，直接弹出队头
            return PopFromStreamLocked(0, /*deductDeficit=*/false);
        }

        size_t m_maxQueuedPerStream{ kMaxBulkQueuedFramesPerStream };
        mutable std::mutex m_mutex;
        std::condition_variable m_notEmptyCv;
        std::condition_variable m_notFullCv;
        bool m_shutdown{ false };
        uint64_t m_globalFlushEpoch{ 0 };
        std::unordered_map<uint16_t, StreamState> m_streams;
        std::deque<uint16_t> m_rrOrder;
    };
} // namespace ClipboardSync
