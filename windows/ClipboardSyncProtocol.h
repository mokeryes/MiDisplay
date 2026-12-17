#pragma once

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
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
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

namespace ClipboardSync
{
    // —— 协议常量 ——
    inline constexpr size_t kInlineTextLimitBytes = 768u * 1024u;          // 768 KB
    inline constexpr size_t kChunkSizeBytes = 256u * 1024u;                // 262144 B = 256 KB
    inline constexpr uint64_t kDiskSpaceSafetyMarginBytes = 16ULL * 1024ULL * 1024ULL; // 16 MB
    inline constexpr uint64_t kMaxClipboardBlobBytes = 256ULL * 1024ULL * 1024ULL;     // 256 MB 剪贴板内存安全上限
    inline constexpr uint64_t kFastTransferThresholdMs = 250;
    inline constexpr uint64_t kFastCompleteBannerHoldMs = 1000;
    inline constexpr uint64_t kProgressFeedbackIntervalMs = 200;
    inline constexpr uint64_t kCompleteBannerHoldMs = 3000;
    inline constexpr uint64_t kFailedBannerHoldMs = 6000;
    inline constexpr uint64_t kSenderCompleteAckTimeoutMs = 15000;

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
        std::string action; // "cancel" | "progress" | "complete_ack"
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

    // 0x20 ClipboardText
    inline std::string SerializeClipboardText(ClipboardTextPayload const& pkt)
    {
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
        auto const* clk = root->Get("clock");
        auto const* host = root->Get("originHostId");
        auto const* txt = root->Get("text");
        if (!clk || !host || !txt || !host->IsString() || !txt->IsString()) return std::nullopt;
        out.clock = Detail::NonNegativeU64(clk);
        out.originHostId = host->AsString();
        out.text = txt->AsString();
        return out;
    }

    // 0x21 ClipboardBlobStart
    inline std::string SerializeClipboardBlobStart(ClipboardBlobStartPayload const& pkt)
    {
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
        auto const* clk = root->Get("clock");
        auto const* host = root->Get("originHostId");
        auto const* mime = root->Get("mime");
        auto const* total = root->Get("totalBytes");
        auto const* sha = root->Get("sha256");
        if (!clk || !host || !mime || !total || !sha) return std::nullopt;
        out.clock = Detail::NonNegativeU64(clk);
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
        if (auto const* p = root->Get("clock")) out.clock = Detail::NonNegativeU64(p);
        if (auto const* p = root->Get("ok")) out.ok = p->AsBool();
        else return std::nullopt;
        return out;
    }

    // 0x24 RemoteFileIndex
    inline std::string SerializeRemoteFileIndex(RemoteFileIndexPayload const& pkt)
    {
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
        auto const* clk = root->Get("clock");
        auto const* host = root->Get("originHostId");
        if (!clk || !host) return std::nullopt;
        out.clock = Detail::NonNegativeU64(clk);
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
        if (out.transferId.empty() || (out.action != "cancel" && out.action != "progress" && out.action != "complete_ack"))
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
        std::string const& CurrentOriginHostId() const noexcept { return m_currentOriginHostId; }
        ClipboardStateKind ActiveKind() const noexcept { return m_activeKind; }

        bool ShouldAcceptRemote(uint64_t msgClock, std::string_view originHostId) const noexcept
        {
            if (msgClock > m_currentClock) return true;
            if (msgClock == m_currentClock && originHostId > m_currentOriginHostId) return true;
            return false;
        }

        uint64_t OnLocalCopyText()
        {
            AdvanceLocalClock();
            m_activeKind = ClipboardStateKind::LocalText;
            m_armedRemoteIndex.reset();
            m_localFileToken.clear();
            m_localFilePaths.clear();
            return m_currentClock;
        }

        uint64_t OnLocalCopyBlob()
        {
            AdvanceLocalClock();
            m_activeKind = ClipboardStateKind::LocalBlob;
            m_armedRemoteIndex.reset();
            m_localFileToken.clear();
            m_localFilePaths.clear();
            return m_currentClock;
        }

        uint64_t OnLocalCopyFiles(std::string token, std::vector<std::filesystem::path> topLevelPaths)
        {
            AdvanceLocalClock();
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
            m_lastSeenPeerClock = (std::max)(m_lastSeenPeerClock, msg.clock);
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
            m_lastSeenPeerClock = (std::max)(m_lastSeenPeerClock, msg.clock);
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
            m_lastSeenPeerClock = (std::max)(m_lastSeenPeerClock, msg.clock);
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

        // 自写抑制守卫：记录本程序写入剪贴板后的 sequenceNumber 与内容哈希，阻断回环广播
        void RecordSelfWrite(uint32_t clipboardSeq, std::string contentHashHex = {})
        {
            m_hasSelfWriteGuard = true;
            m_lastSelfWriteSeq = clipboardSeq;
            m_lastSelfWriteHash = std::move(contentHashHex);
        }

        bool IsSelfWrite(uint32_t clipboardSeq, std::string_view contentHashHex = {}) const noexcept
        {
            if (!m_hasSelfWriteGuard) return false;
            if (clipboardSeq != 0 && m_lastSelfWriteSeq != 0 && clipboardSeq == m_lastSelfWriteSeq)
            {
                return true;
            }
            if (!contentHashHex.empty() && !m_lastSelfWriteHash.empty() && contentHashHex == m_lastSelfWriteHash)
            {
                return true;
            }
            return false;
        }

        void ClearSelfWriteHashOnly()
        {
            m_lastSelfWriteHash.clear();
        }

    private:
        void AdvanceLocalClock()
        {
            m_currentClock = (std::max)(m_currentClock, m_lastSeenPeerClock) + 1;
            m_currentOriginHostId = m_localHostId;
        }

        std::string m_localHostId;
        uint64_t m_currentClock{ 0 };
        std::string m_currentOriginHostId;
        uint64_t m_lastSeenPeerClock{ 0 };
        ClipboardStateKind m_activeKind{ ClipboardStateKind::None };

        std::optional<RemoteFileIndexPayload> m_armedRemoteIndex;
        std::string m_localFileToken;
        std::vector<std::filesystem::path> m_localFilePaths;

        bool m_hasSelfWriteGuard{ false };
        uint32_t m_lastSelfWriteSeq{ 0 };
        std::string m_lastSelfWriteHash;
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
            if (meta.totalBytes > kMaxClipboardBlobBytes || meta.sha256.size() != 64)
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
            if (m_data.size() + len > m_meta.totalBytes || m_data.size() + len > kMaxClipboardBlobBytes)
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

        std::string stem;
        std::string ext;
        if (isDir)
        {
            stem = std::string(preferredUtf8Name);
        }
        else
        {
            size_t dot = preferredUtf8Name.rfind('.');
            // 隐藏点文件（如 ".gitignore"）无扩展名，整体作为 stem
            if (dot != std::string_view::npos && dot > 0)
            {
                stem = std::string(preferredUtf8Name.substr(0, dot));
                ext = std::string(preferredUtf8Name.substr(dot));
            }
            else
            {
                stem = std::string(preferredUtf8Name);
            }
        }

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

    struct FileSendResult
    {
        bool ok{ false };
        bool cancelled{ false };
        int filesSent{ 0 };
        uint64_t bytesSent{ 0 };
        std::string error;
    };

    using EmitFrameFn = std::function<bool(PeerProtocol::PeerMessageType, std::vector<uint8_t> const&)>;
    using SendProgressFn = std::function<void(uint64_t /*bytesSent*/, uint64_t /*totalBytes*/, int /*filesSent*/, int /*totalFiles*/, bool /*manifestFinal*/)>;

    // 源端无限大小流式发送器：
    // - 0ms 立即发送初始 0x26 FileStreamManifest（含目录时 manifestFinal=false 并并发后台统计最终总大小后补发 manifestFinal=true）
    // - 顺序递归发送 0x27 FileTreeEntry -> 0x28 FileChunkData (<=256KB) -> 0x29 FileStreamEnd(file)
    // - 全部完成后发送 0x29 FileStreamEnd(transfer)
    inline FileSendResult StreamFilesToPeer(
        std::string const& transferId,
        std::vector<std::filesystem::path> const& topLevelPaths,
        std::string const& targetOs,
        EmitFrameFn const& emitFrame,
        std::atomic<bool> const* cancelFlag = nullptr,
        SendProgressFn const& onProgress = nullptr)
    {
        FileSendResult result{};
        if (!emitFrame || topLevelPaths.empty())
        {
            result.error = "empty_source";
            return result;
        }

        std::mutex emitMutex;
        auto safeEmitJson = [&](PeerProtocol::PeerMessageType type, std::string const& json) -> bool {
            std::vector<uint8_t> bytes(json.begin(), json.end());
            std::lock_guard<std::mutex> lock(emitMutex);
            return emitFrame(type, bytes);
        };
        auto safeEmitBinary = [&](PeerProtocol::PeerMessageType type, std::vector<uint8_t> const& bytes) -> bool {
            std::lock_guard<std::mutex> lock(emitMutex);
            return emitFrame(type, bytes);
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

        if (!safeEmitJson(PeerProtocol::PeerMessageType::FileStreamManifest, SerializeFileStreamManifest(initManifest)))
        {
            result.error = "emit_manifest_failed";
            return result;
        }
        if (onProgress)
        {
            onProgress(0, initManifest.totalBytes, 0, initManifest.totalFiles, initManifest.manifestFinal);
        }

        // 若包含目录，并发启动快速目录 stat 统计线程，算完立即补发 manifestFinal=true 的 0x26
        std::atomic<bool> walkerCancel{ false };
        std::thread statThread;
        if (hasDirs)
        {
            statThread = std::thread([&]() {
                std::atomic<bool> combinedCancel{ false };
                // 合并外部取消与局部停止信号
                DirectoryTotals totals{};
                bool ok = FsWalkDetail::WalkTopLevelPaths(
                    topLevelPaths,
                    targetOs,
                    cancelFlag ? cancelFlag : &walkerCancel,
                    [&](FsWalkDetail::WalkedEntry const& e) {
                        if (walkerCancel.load(std::memory_order_acquire))
                        {
                            combinedCancel.store(true, std::memory_order_release);
                            return false;
                        }
                        if (!e.isDir)
                        {
                            ++totals.totalFiles;
                            totals.totalBytes += e.sizeBytes;
                        }
                        return true;
                    });
                if (ok && !combinedCancel.load(std::memory_order_acquire)
                    && (!cancelFlag || !cancelFlag->load(std::memory_order_acquire)))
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
                    safeEmitJson(PeerProtocol::PeerMessageType::FileStreamManifest, SerializeFileStreamManifest(finalManifest));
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
        bool failed = false;

        bool walked = FsWalkDetail::WalkTopLevelPaths(
            topLevelPaths,
            targetOs,
            cancelFlag,
            [&](FsWalkDetail::WalkedEntry const& e) -> bool {
                if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) return false;

                uint32_t entryId = nextEntryId++;
                FileTreeEntryPayload tree{};
                tree.transferId = transferId;
                tree.entryId = entryId;
                tree.kind = e.isDir ? "dir" : "file";
                tree.relPath = e.relPath;
                tree.sizeBytes = e.sizeBytes;
                tree.posixMode = e.posixMode;
                tree.mtimeMs = e.mtimeMs;

                if (!safeEmitJson(PeerProtocol::PeerMessageType::FileTreeEntry, SerializeFileTreeEntry(tree)))
                {
                    failed = true;
                    result.error = "emit_tree_entry_failed";
                    return false;
                }

                if (e.isDir)
                {
                    return true;
                }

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
                    if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) return false;
                    fin.read(reinterpret_cast<char*>(readBuf.data()), static_cast<std::streamsize>(readBuf.size()));
                    std::streamsize got = fin.gcount();
                    if (got > 0)
                    {
                        auto len = static_cast<size_t>(got);
                        sha.Update(readBuf.data(), len);
                        auto chunkFrame = EncodeFileChunkData(entryId, readBuf.data(), len);
                        if (!safeEmitBinary(PeerProtocol::PeerMessageType::FileChunkData, chunkFrame))
                        {
                            failed = true;
                            result.error = "emit_chunk_failed";
                            return false;
                        }
                        fileBytesSent += len;
                        result.bytesSent += len;
                        if (onProgress)
                        {
                            onProgress(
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

                if (!safeEmitJson(PeerProtocol::PeerMessageType::FileStreamEnd, SerializeFileStreamEnd(fileEnd)))
                {
                    failed = true;
                    result.error = "emit_file_end_failed";
                    return false;
                }

                ++result.filesSent;
                if (onProgress)
                {
                    onProgress(
                        result.bytesSent,
                        knownTotalBytes.load(std::memory_order_acquire),
                        result.filesSent,
                        knownTotalFiles.load(std::memory_order_acquire),
                        manifestFinalFlag.load(std::memory_order_acquire));
                }
                return true;
            });

        if (failed || (cancelFlag && cancelFlag->load(std::memory_order_acquire)))
        {
            walkerCancel.store(true, std::memory_order_release);
        }
        joinStatThread();

        bool cancelled = (cancelFlag && cancelFlag->load(std::memory_order_acquire));
        result.cancelled = cancelled;
        result.ok = walked && !failed && !cancelled;

        FileStreamEndPayload transferEnd{};
        transferEnd.transferId = transferId;
        transferEnd.scope = "transfer";
        transferEnd.entryId = 0;
        transferEnd.ok = result.ok;
        transferEnd.sha256 = "";
        transferEnd.totalBytes = result.bytesSent;
        transferEnd.totalFiles = result.filesSent;
        safeEmitJson(PeerProtocol::PeerMessageType::FileStreamEnd, SerializeFileStreamEnd(transferEnd));

        return result;
    }

    // =========================================================================
    // 7. 接收端原子暂存（.midisplay-part）、SHA-256 校验与冲突安全落盘器
    // =========================================================================

    class FileTransferReceiver
    {
    public:
        using FreeSpaceProvider = std::function<std::optional<uint64_t>(std::filesystem::path const&)>;

        FileTransferReceiver(
            std::string transferId,
            std::filesystem::path destDir,
            bool sanitizeForWindows = true,
            FreeSpaceProvider freeSpaceProvider = nullptr)
            : m_transferId(std::move(transferId))
            , m_destDir(std::move(destDir))
            , m_sanitizeForWindows(sanitizeForWindows)
            , m_freeSpaceProvider(std::move(freeSpaceProvider))
        {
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

            std::error_code dirEc;
            std::filesystem::create_directories(m_destDir, dirEc);
            if (dirEc)
            {
                FailAndCleanup("create_dest_dir_failed");
                return false;
            }

            std::string const& topName = segs[0];
            bool topIsDir = (entry.kind == "dir") || (segs.size() > 1);
            auto& stagedRoot = EnsureStagedRoot(topName, topIsDir);

            std::filesystem::path targetPath = stagedRoot.stagingPath;
            for (size_t i = 1; i < segs.size(); ++i)
            {
                targetPath /= Utf8ToFsPath(segs[i]);
            }

            if (entry.kind == "dir")
            {
                std::error_code ec;
                std::filesystem::create_directories(targetPath, ec);
                if (ec)
                {
                    FailAndCleanup("create_staged_dir_failed");
                    return false;
                }
                if (entry.mtimeMs > 0)
                {
                    m_dirMtimes.emplace_back(targetPath, entry.mtimeMs);
                }
                return true;
            }

            // 普通文件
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
            return true;
        }

        bool OnChunkData(uint8_t const* payload, size_t len)
        {
            if (m_aborted || m_completed || !m_hasOpenFile) return false;
            uint32_t entryId = 0;
            uint8_t const* data = nullptr;
            size_t dataLen = 0;
            if (!DecodeFileChunkData(payload, len, entryId, data, dataLen) || entryId != m_activeEntryId)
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

                if (!streamOk || !end.ok)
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
                if (m_hasOpenFile || !end.ok)
                {
                    FailAndCleanup(end.ok ? "unclosed_file_on_transfer_end" : "source_transfer_failed");
                    return false;
                }

                // 逆序回写目录修改时间（子目录先于父目录）
                for (auto it = m_dirMtimes.rbegin(); it != m_dirMtimes.rend(); ++it)
                {
                    ApplyUnixMsMtimeBestEffort(it->first, it->second);
                }

                // 原子重命名每一个顶层暂存项到永不覆盖的最终路径
                m_finalizedPaths.clear();
                for (auto const& key : m_stagedOrder)
                {
                    auto const& root = m_stagedRoots.at(key);
                    auto finalPath = ResolveCollisionFreePath(m_destDir, root.preferredName, root.isDir);
                    std::error_code renEc;
                    std::filesystem::rename(root.stagingPath, finalPath, renEc);
                    if (renEc)
                    {
                        FailAndCleanup("atomic_rename_failed");
                        return false;
                    }
                    m_finalizedPaths.push_back(std::move(finalPath));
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

        StagedRoot& EnsureStagedRoot(std::string const& topName, bool isDir)
        {
            auto it = m_stagedRoots.find(topName);
            if (it != m_stagedRoots.end())
            {
                if (isDir) it->second.isDir = true;
                return it->second;
            }
            std::string stageName = "." + topName + "." + m_transferId + ".midisplay-part";
            StagedRoot root{};
            root.preferredName = topName;
            root.stagingPath = m_destDir / Utf8ToFsPath(stageName);
            root.isDir = isDir;
            m_stagedOrder.push_back(topName);
            return m_stagedRoots.emplace(topName, std::move(root)).first->second;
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

        void FailAndCleanup(std::string reason)
        {
            m_aborted = true;
            if (m_errorReason.empty()) m_errorReason = std::move(reason);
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

        bool m_manifestFinal{ false };
        int m_totalFiles{ 0 };
        int m_filesDone{ 0 };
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
    };

    enum class PasteTargetKind : int
    {
        Desktop = 0,
        Explorer = 1,
        OtherApp = 2,
    };

    struct TransferProgressSnapshot
    {
        std::string transferId;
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
            bool manifestFinal)
        {
            m_snap = {};
            m_snap.transferId = std::move(transferId);
            m_snap.direction = direction;
            m_snap.phase = TransferPhase::Running;
            m_snap.targetKind = targetKind;
            m_snap.headline = std::move(headline);
            m_snap.destDirUtf8 = std::move(destDirUtf8);
            m_snap.manifestFinal = manifestFinal;
            m_snap.totalFiles = initialTotalFiles;
            m_snap.totalBytes = initialTotalBytes;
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
            if (m_snap.phase != TransferPhase::Running) return;

            m_snap.bytesDone = bytesDone;
            if (totalBytes > 0 || manifestFinal) m_snap.totalBytes = totalBytes;
            m_snap.filesDone = filesDone;
            if (totalFiles > 0 || manifestFinal) m_snap.totalFiles = totalFiles;
            m_snap.manifestFinal = manifestFinal;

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

            TickCapsuleVisibility(nowMs);
        }

        void TickCapsuleVisibility(uint64_t nowMs)
        {
            if (m_snap.phase != TransferPhase::Running) return;
            // 传输期间全程常驻，绝不自动隐藏或折叠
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
            if (m_snap.phase != TransferPhase::Running) return;
            m_snap.capsuleVisible = true;
            m_snap.capsuleCollapsed = false;
            m_capsuleShownAtMs = nowMs;
        }

        bool DismissTerminalCapsule()
        {
            if (m_snap.phase == TransferPhase::Completed || m_snap.phase == TransferPhase::Failed)
            {
                Reset();
                return true;
            }
            return false;
        }

        bool MarkCompleted(uint64_t nowMs, std::string firstFinalizedPathUtf8 = {})
        {
            uint64_t elapsed = (nowMs >= m_snap.startedAtMs) ? (nowMs - m_snap.startedAtMs) : 0;
            m_snap.phase = TransferPhase::Completed;
            m_snap.manifestFinal = true;
            m_snap.percent = 100;
            m_snap.etaSeconds = 0;
            m_snap.completedAtMs = nowMs;
            m_snap.completedUnder250ms = (elapsed < kFastTransferThresholdMs);
            if (!firstFinalizedPathUtf8.empty())
            {
                m_snap.firstFinalizedPathUtf8 = std::move(firstFinalizedPathUtf8);
            }
            // 无论是否 < 250ms，均保持胶囊可见（小文件停留 1s，普通/大文件停留 3s，由宿主定时器收起）
            m_snap.capsuleVisible = true;
            m_snap.capsuleCollapsed = false;
            m_capsuleShownAtMs = nowMs;
            return m_snap.completedUnder250ms;
        }

        void MarkFailed(uint64_t nowMs, std::string errorMessage)
        {
            m_snap.phase = TransferPhase::Failed;
            m_snap.errorMessage = std::move(errorMessage);
            m_snap.completedAtMs = nowMs;
            m_snap.capsuleVisible = true;
            m_snap.capsuleCollapsed = false;
            m_capsuleShownAtMs = nowMs;
        }

        void MarkCancelled(uint64_t nowMs)
        {
            m_snap.phase = TransferPhase::Cancelled;
            m_snap.completedAtMs = nowMs;
            m_snap.capsuleVisible = false;
            m_snap.capsuleCollapsed = true;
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
        TransferProgressSnapshot m_snap{};
        uint64_t m_lastSampleMs{ 0 };
        uint64_t m_lastSampleBytes{ 0 };
        uint64_t m_capsuleShownAtMs{ 0 };
        bool m_hasEwma{ false };
    };
} // namespace ClipboardSync
