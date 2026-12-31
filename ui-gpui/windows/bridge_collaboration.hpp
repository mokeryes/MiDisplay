#pragma once

#include "bridge_types.hpp"
#include "ipc_protocol.hpp"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace MiDisplay::GpuiIpc
{

inline constexpr size_t kMaxCollabTitleScalars = 96u;
inline constexpr size_t kMaxCollabDetailScalars = 150u;
inline constexpr size_t kMaxCollabStatusScalars = 128u;
inline constexpr size_t kMaxTrustedPeers = 20u;
inline constexpr size_t kMaxNearbyPeers = 24u;
inline constexpr size_t kMaxRelayDisplays = 16u;
inline constexpr size_t kMaxClipboardHistory = 10u;
inline constexpr size_t kMaxActiveTransfers = 8u;
inline constexpr size_t kMaxFinishedTransfers = 20u;

struct PeerEntryDto
{
    uint32_t id{ 0u };
    std::string stableKey;
    std::string title;
    std::string detail;
    int host{ -1 }; // -1 = none, 0 = Windows, 1 = Mac
    std::string link;
    std::vector<std::string> actions;
    std::optional<bool> enabled;
    std::optional<int32_t> progress;
    bool isActiveTransfer{ false };
    std::string permissionLabel;
    uint32_t device{ 0 };
    std::string kind{};
    std::string thumbnail{};
    uint64_t stamp{ 0 };
};

struct CollaborationStateDto
{
    std::vector<PeerEntryDto> active;
    std::vector<PeerEntryDto> nearby;
    std::vector<PeerEntryDto> trusted;
    std::vector<PeerEntryDto> relay;
    std::vector<PeerEntryDto> keyboard;
    std::vector<PeerEntryDto> sharing;
    std::vector<PeerEntryDto> pending;
    std::vector<PeerEntryDto> clipboard;
    std::vector<PeerEntryDto> transfers;
    std::vector<PeerEntryDto> directory;
    bool scanning{ false };
    std::string status;
    std::optional<uint32_t> mouseSpeed;
    std::optional<uint32_t> sourceMouseSpeed;
};

// Pure C++20 host collaboration snapshot inputs (zero <windows.h> dependency).
struct ActivePeerInput
{
    std::string hostId;
    std::string hostName;
    std::string os; // "windows" | "macos"
    bool connected{ false };
    bool connecting{ false };
    std::string transport; // "ethernet" | "wifi" | "unknown" | ""
    std::string connectionMetadata;
    std::string statusText;
};

struct PendingTrustInput
{
    std::string hostId;
    std::string hostName;
    std::string ip;
    std::string os;
    int64_t receivedAtMs{ 0 };
};

struct TrustedSlotInput
{
    std::string hostId;
    std::string hostName;
    std::string os;
    bool isCurrent{ false };
};

struct NearbyPeerInput
{
    std::string hostId;
    std::string hostName;
    std::string os;
    bool directLinkLocal{ false };
    bool wired{ false };
};

struct RelayDisplayInput
{
    std::string displayKey;
    std::string displayName;
    std::string peerHostName;
    bool canPullBack{ false };
    bool canPushToPeer{ false };
};

struct KvmInputState
{
    bool crossingActive{ false };
    bool cursorLockedOnPeer{ false };
    bool isPooled{ false };
    uint32_t pollingHz{ 0u }; // 0 / 250 / 500 / 1000
    std::string lastStatusNotice;
    std::string hotkeyDisplay;
    bool recordingHotkey{ false };
    std::string recordingHint;
    bool autoFollowDisplaySwitch{ false };
    bool peerIsMac{ false };
    // K06 Windows MiDisplayInputService status
    bool serviceInstalled{ false };
    bool serviceRunning{ false };
    bool serviceConnected{ false };
    int32_t serviceUpdateState{ 0 }; // ServiceUpdateState: absent, current, compatible, incompatible
    bool serviceUipiBlockedHint{ false };
    bool serviceBusy{ false };
    std::optional<uint32_t> mouseSpeed;
    std::optional<uint32_t> sourceMouseSpeed;

    InputServicePresentation InputService() const
    {
        if (serviceBusy) return { false, "正在配置系统输入服务…", {} };
        // A protocol mismatch can prevent HelloAck entirely. Check the
        // version reported by the host even when the pipe is disconnected.
        if (serviceUpdateState == 3)
            return { false, "服务版本不兼容 · 需要更新", "更新服务" };
        if (serviceUpdateState == 2)
            return { serviceConnected, "服务需更新版本", "更新服务" };
        if (serviceConnected)
            return { true, "运行中 · SYSTEM（支持 UAC / 任务管理器）", {} };
        if (serviceInstalled)
            return { false, serviceRunning ? "服务正在运行 · 尚未连接" : "服务已安装 · 未运行", "修复服务" };
        return { false, serviceUipiBlockedHint
            ? "检测到管理员窗口/UAC受限 · 建议启用系统输入服务"
            : "未启用 · 遇到管理员窗口或 UAC 时受限", "启用服务" };
    }
};

struct ClipboardHistorySummaryInput
{
    uint32_t historyId{ 0u };
    bool isImage{ false };
    std::string textPreview;
    std::string peerName;
    std::string timeLabel;
    std::string kind{};
    std::string thumbnail{};
    bool local{ false };
    uint64_t stamp{ 0 };
    bool armed{ false };
    bool previewOnly{ false };
};

struct FileTransferInput
{
    std::string transferId;
    std::string titleWithCount;
    bool isSending{ false };
    std::string sizeSummary;
    std::string phase; // "preparing" | "active" | "paused" | "completed" | "failed" | "cancelled"
    int32_t percent{ 0 };
    std::string speedText;
    std::string etaText;
    std::string failureReason;
    bool fallbackToDefault{ false };
    std::string fallbackPathSummary;
    std::string peerName;
    std::string timeLabel;
    bool canReveal{ false };
    uint64_t stamp{ 0 };
    std::string kind{};
    std::string thumbnail{};
};

struct ClipboardAndSharingInput
{
    bool syncEnabled{ false };
    bool hasArmedRemoteFiles{ false };
    std::string armedToken;
    std::string armedFirstName;
    uint32_t armedItemCount{ 0u };
    std::string defaultDirectoryDisplay;
    std::vector<ClipboardHistorySummaryInput> clipboardHistory;
    std::vector<FileTransferInput> transfers;
    std::string localName{};
};

// N08 Windows firewall status input.
struct FirewallInput
{
    bool allowed{ false };
    bool busy{ false };
    std::string statusText;
};

struct CollaborationHostSnapshot
{
    bool scanning{ false };
    std::string status;
    std::string peerOwnerId;
    std::optional<ActivePeerInput> active;
    std::optional<PendingTrustInput> pendingTrust;
    std::vector<TrustedSlotInput> trusted;
    std::vector<NearbyPeerInput> nearby;
    std::vector<RelayDisplayInput> relay;
    KvmInputState kvm;
    ClipboardAndSharingInput clipboardAndSharing;
    FirewallInput firewall;
};

// Abstract Win32-free backend for every peer.* action validated by CollaborationController.
struct ICollaborationBackend
{
    virtual ~ICollaborationBackend() = default;

    // Global ops (cmd.value == 0)
    virtual bool ScanPeers() { return false; }
    virtual bool ConnectManualIp(std::string_view ip)
    {
        (void)ip;
        return false;
    }
    virtual bool AllowFirewallRules() { return false; } // N08
    virtual bool ClearClipboardHistory() { return false; }

    // Peer link & trust ops
    virtual bool ConnectNearbyPeer(std::string_view hostId)
    {
        (void)hostId;
        return false;
    }
    virtual bool DisconnectActivePeer() { return false; }
    virtual bool ReconnectActivePeer() { return false; }
    virtual bool ApprovePendingTrust(std::string_view hostId)
    {
        (void)hostId;
        return false;
    }
    virtual bool RejectPendingTrust(std::string_view hostId)
    {
        (void)hostId;
        return false;
    }
    virtual bool ResumeTrustedSlot(std::string_view hostId)
    {
        (void)hostId;
        return false;
    }
    virtual bool ForgetTrustedSlot(std::string_view hostId)
    {
        (void)hostId;
        return false;
    }

    // Shared display DDC relay ops
    virtual bool PullRelayDisplay(std::string_view displayKey)
    {
        (void)displayKey;
        return false;
    }
    virtual bool PushRelayDisplay(std::string_view displayKey)
    {
        (void)displayKey;
        return false;
    }

    // Soft KVM & K06 MiDisplayInputService ops
    virtual bool ToggleKvmCrossing() { return false; }
    virtual bool SetCrossMouseSpeed(uint32_t) { return false; }
    virtual bool LockKvmCursor() { return false; }
    virtual bool UnlockKvmCursor() { return false; }
    virtual bool ReclaimKvmCursor() { return false; }
    virtual bool ToggleAutoFollowDisplaySwitch() { return false; }
    virtual bool ResetKvmHotkey() { return false; }
    virtual bool StartOrApplyKvmHotkeyRecord(std::string_view spec)
    {
        (void)spec;
        return false;
    }
    virtual bool StopKvmHotkeyRecord() { return false; }
    virtual bool RequestOrUpdateInputService() { return false; } // K06
    virtual bool RefreshInputService() { return false; }         // K06

    // Clipboard & sharing ops
    virtual bool ToggleClipboardSync() { return false; }
    virtual bool PasteArmedRemoteFiles() { return false; }
    virtual bool DiscardArmedRemoteFiles() { return false; }
    virtual bool OpenDefaultDirectory() { return false; }
    virtual bool ChooseDefaultDirectory(std::string_view path)
    {
        (void)path;
        return false;
    }
    virtual bool CopyClipboardHistory(uint32_t historyId)
    {
        (void)historyId;
        return false;
    }

    // File transfer ops
    virtual bool PauseTransfer(std::string_view transferId)
    {
        (void)transferId;
        return false;
    }
    virtual bool ResumeTransfer(std::string_view transferId)
    {
        (void)transferId;
        return false;
    }
    virtual bool CancelTransfer(std::string_view transferId)
    {
        (void)transferId;
        return false;
    }
    virtual bool DismissTransfer(std::string_view transferId)
    {
        (void)transferId;
        return false;
    }
    virtual bool RevealTransfer(std::string_view transferId)
    {
        (void)transferId;
        return false;
    }
};

namespace detail
{

namespace collab
{

inline std::string ToLowerAscii(std::string_view src)
{
    std::string out;
    out.reserve(src.size());
    for (char ch : src)
    {
        if (ch >= 'A' && ch <= 'Z')
        {
            out.push_back(static_cast<char>(ch - 'A' + 'a'));
        }
        else
        {
            out.push_back(ch);
        }
    }
    return out;
}

inline int EncodeHostOs(std::string_view os)
{
    if (os.empty())
    {
        return -1;
    }
    const std::string lower = ToLowerAscii(os);
    if (lower == "windows")
    {
        return 0;
    }
    if (lower == "macos" || lower == "mac")
    {
        return 1;
    }
    return -1;
}

inline std::string NormalizeActiveLink(std::string_view transport, bool connected)
{
    if (!connected)
    {
        return {};
    }
    const std::string lower = ToLowerAscii(transport);
    if (lower == "ethernet" || lower == "wired")
    {
        return "ethernet";
    }
    if (lower == "wifi" || lower == "wi-fi" || lower == "wireless")
    {
        return "wifi";
    }
    return "unknown";
}

inline std::string TruncateUtf8Scalars(std::string_view src, size_t maxScalars)
{
    std::string out;
    out.reserve((std::min)(src.size(), maxScalars * 4u));
    size_t i = 0u;
    size_t count = 0u;
    const size_t n = src.size();
    while (i < n && count < maxScalars)
    {
        unsigned char const b0 = static_cast<unsigned char>(src[i]);
        size_t seqLen = 1u;
        if (b0 < 0x80u)
        {
            seqLen = 1u;
        }
        else if ((b0 & 0xE0u) == 0xC0u && i + 1u < n &&
                 (static_cast<unsigned char>(src[i + 1u]) & 0xC0u) == 0x80u)
        {
            unsigned char const b1 = static_cast<unsigned char>(src[i + 1u]);
            uint32_t const cp = ((b0 & 0x1Fu) << 6) | (b1 & 0x3Fu);
            if (cp >= 0x80u)
            {
                seqLen = 2u;
            }
            else
            {
                out.append("\xEF\xBF\xBD");
                ++i;
                ++count;
                continue;
            }
        }
        else if ((b0 & 0xF0u) == 0xE0u && i + 2u < n &&
                 (static_cast<unsigned char>(src[i + 1u]) & 0xC0u) == 0x80u &&
                 (static_cast<unsigned char>(src[i + 2u]) & 0xC0u) == 0x80u)
        {
            unsigned char const b1 = static_cast<unsigned char>(src[i + 1u]);
            unsigned char const b2 = static_cast<unsigned char>(src[i + 2u]);
            uint32_t const cp = ((b0 & 0x0Fu) << 12) | ((b1 & 0x3Fu) << 6) | (b2 & 0x3Fu);
            if (cp >= 0x800u && !(cp >= 0xD800u && cp <= 0xDFFFu))
            {
                seqLen = 3u;
            }
            else
            {
                out.append("\xEF\xBF\xBD");
                ++i;
                ++count;
                continue;
            }
        }
        else if ((b0 & 0xF8u) == 0xF0u && i + 3u < n &&
                 (static_cast<unsigned char>(src[i + 1u]) & 0xC0u) == 0x80u &&
                 (static_cast<unsigned char>(src[i + 2u]) & 0xC0u) == 0x80u &&
                 (static_cast<unsigned char>(src[i + 3u]) & 0xC0u) == 0x80u)
        {
            unsigned char const b1 = static_cast<unsigned char>(src[i + 1u]);
            unsigned char const b2 = static_cast<unsigned char>(src[i + 2u]);
            unsigned char const b3 = static_cast<unsigned char>(src[i + 3u]);
            uint32_t const cp = ((b0 & 0x07u) << 18) | ((b1 & 0x3Fu) << 12) |
                                ((b2 & 0x3Fu) << 6) | (b3 & 0x3Fu);
            if (cp >= 0x10000u && cp <= 0x10FFFFu)
            {
                seqLen = 4u;
            }
            else
            {
                out.append("\xEF\xBF\xBD");
                ++i;
                ++count;
                continue;
            }
        }
        else
        {
            out.append("\xEF\xBF\xBD");
            ++i;
            ++count;
            continue;
        }
        out.append(src.data() + i, seqLen);
        i += seqLen;
        ++count;
    }
    return out;
}

inline std::string JoinNonEmpty(const std::vector<std::string>& parts, std::string_view sep)
{
    std::string out;
    bool first = true;
    for (const auto& p : parts)
    {
        if (p.empty())
        {
            continue;
        }
        if (!first)
        {
            out.append(sep);
        }
        out.append(p);
        first = false;
    }
    return out;
}

inline bool IsOngoingPhase(std::string_view phaseLower) noexcept
{
    return phaseLower == "preparing" || phaseLower == "active" || phaseLower == "paused";
}

inline bool ContainsAction(const std::vector<std::string>& actions, std::string_view op) noexcept
{
    for (const auto& a : actions)
    {
        if (a == op)
        {
            return true;
        }
    }
    return false;
}

} // namespace collab

inline void WritePeerEntry(JsonWriter& w, const PeerEntryDto& e, uint32_t fallbackId, StableIdTable* idTable, size_t* previewBudget = nullptr)
{
    uint32_t id = e.id;
    if (id == 0u && idTable && !e.stableKey.empty())
    {
        id = idTable->Intern("peer:" + e.stableKey);
    }
    if (id == 0u)
    {
        id = fallbackId;
    }
    w.BeginObject();
    w.KeyUint("id", id);
    w.KeyString("title", e.title);
    w.KeyString("detail", e.detail);
    w.KeyInt("host", e.host);
    if (e.device) w.KeyUint("device", e.device);
    if (e.stamp) w.KeyUint("stamp", e.stamp);
    if (!e.kind.empty()) w.KeyString("kind", e.kind);
    if (previewBudget && !e.thumbnail.empty() && e.thumbnail.size() <= 4096u &&
        e.thumbnail.size() <= *previewBudget)
    {
        w.KeyString("thumbnail", e.thumbnail);
        *previewBudget -= e.thumbnail.size();
    }
    w.KeyString("link", e.link);
    w.Key("actions");
    w.BeginArray();
    for (const auto& a : e.actions)
    {
        w.String(a);
    }
    w.EndArray();
    if (!e.permissionLabel.empty()) w.KeyString("permissionLabel", e.permissionLabel);
    if (e.enabled.has_value())
    {
        w.KeyBool("enabled", *e.enabled);
    }
    if (e.progress.has_value())
    {
        w.KeyInt("progress", *e.progress);
    }
    w.EndObject();
}

inline void WritePeerList(
    JsonWriter& w,
    std::string_view key,
    const std::vector<PeerEntryDto>& list,
    uint32_t idBase,
    StableIdTable* idTable, size_t* previewBudget = nullptr)
{
    w.Key(key);
    w.BeginArray();
    for (size_t i = 0; i < list.size(); ++i)
    {
        WritePeerEntry(w, list[i], idBase + static_cast<uint32_t>(i), idTable, previewBudget);
    }
    w.EndArray();
}

} // namespace detail

// Serializes the 10-group collaboration section; applies ordered history trimming when exceeding 128 KiB.
inline bool SerializeCollaborationSection(
    JsonWriter& w,
    const CollaborationStateDto& state,
    SnapshotTrimLevel trimLevel = SnapshotTrimLevel::Full,
    StableIdTable* idTable = nullptr)
{
    bool trimmed = false;

    w.BeginObject();
    detail::WritePeerList(w, "active", state.active, 100u, idTable);
    detail::WritePeerList(w, "nearby", state.nearby, 200u, idTable);
    detail::WritePeerList(w, "trusted", state.trusted, 300u, idTable);
    detail::WritePeerList(w, "relay", state.relay, 400u, idTable);
    detail::WritePeerList(w, "keyboard", state.keyboard, 500u, idTable);
    if (state.mouseSpeed) w.KeyUint("mouse_speed", *state.mouseSpeed);
    if (state.sourceMouseSpeed) w.KeyUint("source_mouse_speed", *state.sourceMouseSpeed);

    // Only bounded, re-encoded previews enter the GUI process. Drop them before
    // sacrificing controls when the 128 KiB snapshot needs to be trimmed.
    size_t previewBudget = trimLevel == SnapshotTrimLevel::Full ? 40u * 1024u : 0u;
    detail::WritePeerList(w, "sharing", state.sharing, 600u, idTable, &previewBudget);
    detail::WritePeerList(w, "pending", state.pending, 700u, idTable);

    // Clipboard history is trimmed on level 2 (TrimInactiveTransfersAndClipboard).
    w.Key("clipboard");
    w.BeginArray();
    if (trimLevel == SnapshotTrimLevel::TrimInactiveTransfersAndClipboard)
    {
        if (!state.clipboard.empty())
        {
            trimmed = true;
        }
    }
    else
    {
        for (size_t i = 0; i < state.clipboard.size(); ++i)
        {
            detail::WritePeerEntry(w, state.clipboard[i], 800u + static_cast<uint32_t>(i), idTable, &previewBudget);
        }
    }
    w.EndArray();

    // Inactive/finished transfer history is trimmed on level >= 1 (keeping active transfers intact).
    w.Key("transfers");
    w.BeginArray();
    for (size_t i = 0; i < state.transfers.size(); ++i)
    {
        const auto& t = state.transfers[i];
        const bool isActive = t.isActiveTransfer || t.progress.has_value();
        if (trimLevel != SnapshotTrimLevel::Full && !isActive)
        {
            trimmed = true;
            continue;
        }
        detail::WritePeerEntry(w, t, 900u + static_cast<uint32_t>(i), idTable, &previewBudget);
    }
    w.EndArray();

    detail::WritePeerList(w, "directory", state.directory, 1000u, idTable);
    w.KeyBool("scanning", state.scanning);
    w.KeyString("status", state.status);
    w.EndObject();
    return trimmed;
}

class CollaborationBridge
{
public:
    static bool IsCollaborationCommand(std::string_view op) noexcept
    {
        return op.rfind("peer.", 0) == 0;
    }

    bool TryDispatchCollaborationCommand(const CommandJson& cmd, IHostBackend& backend) const
    {
        if (!IsCollaborationCommand(cmd.op))
        {
            return false;
        }
        return backend.DispatchCollaborationCommand(cmd);
    }

    std::function<bool(JsonWriter&, SnapshotTrimLevel)> BindSection(
        const CollaborationStateDto& state,
        StableIdTable* idTable = nullptr) const
    {
        return [&state, idTable](JsonWriter& w, SnapshotTrimLevel trim) {
            return SerializeCollaborationSection(w, state, trim, idTable);
        };
    }
};

// Stateful pure C++20 G5 collaboration projection builder and strict action-allowlist dispatcher.
class CollaborationController
{
public:
    enum class EntryGroup : uint8_t
    {
        Active = 0,
        Pending = 1,
        Trusted = 2,
        Nearby = 3,
        Relay = 4,
        Keyboard = 5,
        Sharing = 6,
        Directory = 7,
        Clipboard = 8,
        Transfer = 9,
    };

    struct EntryBinding
    {
        EntryGroup group{ EntryGroup::Active };
        std::string token;
        std::string originalId;
        uint32_t historyId{ 0u };
        std::vector<std::string> allowedActions;
    };

    CollaborationController() = default;

    CollaborationStateDto BuildState(const CollaborationHostSnapshot& in)
    {
        return BuildState(in, internalIds_);
    }

    CollaborationStateDto BuildState(const CollaborationHostSnapshot& in, StableIdTable& ids)
    {
        CollaborationStateDto model{};
        std::unordered_map<uint32_t, EntryBinding> nextBindings;

        auto makeRow = [&](EntryGroup group,
                           std::string_view token,
                           std::string_view title,
                           std::string_view detailText,
                           std::vector<std::string> actions,
                           std::string_view os = {},
                           std::string_view link = {},
                           std::optional<bool> enabled = std::nullopt,
                           std::optional<int32_t> progress = std::nullopt,
                           bool isActiveTransfer = false,
                           std::string_view originalId = {},
                           uint32_t historyId = 0u) -> PeerEntryDto {
            std::string tokenStr(token);
            const uint32_t id = ids.Intern("peer:" + tokenStr);
            PeerEntryDto row{};
            row.id = id;
            row.stableKey = tokenStr;
            row.title = detail::collab::TruncateUtf8Scalars(title, kMaxCollabTitleScalars);
            row.detail = detail::collab::TruncateUtf8Scalars(detailText, kMaxCollabDetailScalars);
            row.host = detail::collab::EncodeHostOs(os);
            row.link = std::string(link);
            row.actions = actions;
            row.enabled = enabled;
            row.progress = progress;
            row.isActiveTransfer = isActiveTransfer;
            if (!originalId.empty() && (group == EntryGroup::Active ||
                group == EntryGroup::Nearby || group == EntryGroup::Trusted))
            {
                // Same physical peer, different action handles. Never merge by display name.
                row.device = ids.Intern("peer:host/" + std::string(originalId));
            }

            nextBindings[id] = EntryBinding{
                group,
                std::move(tokenStr),
                std::string(originalId),
                historyId,
                std::move(actions),
            };
            return row;
        };

        const std::string owner = !in.peerOwnerId.empty()
            ? in.peerOwnerId
            : (in.active.has_value() ? in.active->hostId : std::string{});
        const bool isConnecting = in.active.has_value() && in.active->connecting;
        const std::string activePeerName = in.active.has_value() ? in.active->hostName : std::string{};

        model.scanning = in.scanning;
        if (in.firewall.busy && in.status.empty())
        {
            model.status = detail::collab::TruncateUtf8Scalars("正在配置防火墙规则…", kMaxCollabStatusScalars);
        }
        else if (!in.status.empty())
        {
            model.status = detail::collab::TruncateUtf8Scalars(in.status, kMaxCollabStatusScalars);
        }
        else if (!in.firewall.statusText.empty())
        {
            model.status = detail::collab::TruncateUtf8Scalars(in.firewall.statusText, kMaxCollabStatusScalars);
        }
        else if (in.active.has_value() && !in.active->statusText.empty())
        {
            model.status = detail::collab::TruncateUtf8Scalars(in.active->statusText, kMaxCollabStatusScalars);
        }

        // 1. active
        if (in.active.has_value() && (!in.active->hostId.empty() || !in.active->hostName.empty()))
        {
            const auto& a = *in.active;
            const std::string activeDetail = a.connected
                ? (!a.connectionMetadata.empty()
                       ? a.connectionMetadata
                       : (!a.statusText.empty() ? a.statusText : in.status))
                : (!a.statusText.empty() ? a.statusText : in.status);
            std::vector<std::string> actions = a.connected
                ? std::vector<std::string>{ "disconnect" }
                : std::vector<std::string>{ "reconnect", "disconnect" };
            model.active.push_back(makeRow(
                EntryGroup::Active,
                "active/" + owner,
                a.hostName,
                activeDetail,
                std::move(actions),
                a.os,
                detail::collab::NormalizeActiveLink(a.transport, a.connected),
                std::nullopt,
                std::nullopt,
                false,
                a.hostId));
        }

        // 2. pending trust request
        if (in.pendingTrust.has_value() &&
            (!in.pendingTrust->hostId.empty() || !in.pendingTrust->hostName.empty() || !in.pendingTrust->ip.empty()))
        {
            const auto& t = *in.pendingTrust;
            model.pending.push_back(makeRow(
                EntryGroup::Pending,
                "trust/" + t.hostId + "/" + std::to_string(t.receivedAtMs),
                t.hostName,
                "请求连接 · " + t.ip,
                { "reject", "approve" },
                t.os,
                {},
                std::nullopt,
                std::nullopt,
                false,
                t.hostId));
        }

        // 3. trusted slots (<= 20)
        std::unordered_set<std::string> seenTrusted;
        for (const auto& s : in.trusted)
        {
            if (model.trusted.size() >= kMaxTrustedPeers)
            {
                break;
            }
            if (s.hostId.empty() || !seenTrusted.insert(s.hostId).second)
            {
                continue;
            }
            const bool isCurrent = s.isCurrent || (!owner.empty() && s.hostId == owner);
            model.trusted.push_back(makeRow(
                EntryGroup::Trusted,
                "slot/" + s.hostId,
                s.hostName,
                isCurrent ? "当前设备" : "已信任",
                isCurrent ? std::vector<std::string>{ "forget" }
                          : std::vector<std::string>{ "forget", "resumeSlot" },
                s.os,
                {},
                std::nullopt,
                std::nullopt,
                false,
                s.hostId));
        }

        // 4. nearby peers (<= 24, excluding active owner)
        std::unordered_set<std::string> seenNearby;
        for (const auto& n : in.nearby)
        {
            if (model.nearby.size() >= kMaxNearbyPeers)
            {
                break;
            }
            if (n.hostId.empty() || (!owner.empty() && n.hostId == owner) || !seenNearby.insert(n.hostId).second)
            {
                continue;
            }
            model.nearby.push_back(makeRow(
                EntryGroup::Nearby,
                "host/" + n.hostId,
                n.hostName,
                n.directLinkLocal ? "有线直连" : "局域网",
                isConnecting ? std::vector<std::string>{} : std::vector<std::string>{ "connect" },
                n.os,
                n.wired ? "ethernet" : "wifi",
                std::nullopt,
                std::nullopt,
                false,
                n.hostId));
        }

        // 5. relay displays (<= 16)
        std::unordered_set<std::string> seenRelay;
        for (const auto& r : in.relay)
        {
            if (model.relay.size() >= kMaxRelayDisplays)
            {
                break;
            }
            if (r.displayKey.empty() || !seenRelay.insert(r.displayKey).second)
            {
                continue;
            }
            std::vector<std::string> actions;
            if (r.canPullBack)
            {
                actions.push_back("pull");
            }
            else if (r.canPushToPeer)
            {
                actions.push_back("push");
            }
            model.relay.push_back(makeRow(
                EntryGroup::Relay,
                "relay/" + owner + r.displayKey,
                r.displayName,
                r.peerHostName,
                std::move(actions),
                {},
                {},
                std::nullopt,
                std::nullopt,
                false,
                r.displayKey));
        }

        // 6. keyboard (exact 6 rows including K06 Windows MiDisplayInputService)
        const auto& k = in.kvm;
        model.mouseSpeed = k.mouseSpeed;
        model.sourceMouseSpeed = k.sourceMouseSpeed;
        mouseSpeedEnabled_ = in.active && in.active->connected && k.crossingActive && k.mouseSpeed.has_value();
        const std::string crossDetail = !k.lastStatusNotice.empty()
            ? k.lastStatusNotice
            : ("鼠标采样率 · " + std::to_string(k.pollingHz) + " Hz");
        model.keyboard.push_back(makeRow(
            EntryGroup::Keyboard,
            "cross",
            "跨屏会话",
            crossDetail,
            { "cross" },
            {},
            {},
            // Locking the cursor blocks crossing without ending the pooled session.
            k.crossingActive && !k.cursorLockedOnPeer));

        model.keyboard.push_back(makeRow(
            EntryGroup::Keyboard,
            "cursor",
            "指针控制",
            k.cursorLockedOnPeer ? "已锁定在当前屏幕" : "在相邻屏幕间移动指针",
            k.isPooled
                ? std::vector<std::string>{ k.cursorLockedOnPeer ? "unlock" : "lock", "reclaim" }
                : std::vector<std::string>{ "reclaim" }));

        const std::string shortcutDetail = k.recordingHotkey
            ? (!k.recordingHint.empty() ? k.recordingHint : "请按下快捷键 · Esc 取消")
            : k.hotkeyDisplay;
        model.keyboard.push_back(makeRow(
            EntryGroup::Keyboard,
            "shortcut",
            "跨屏快捷键",
            shortcutDetail,
            k.recordingHotkey
                ? std::vector<std::string>{ "stopKey" }
                : std::vector<std::string>{ "resetKey", "record" }));

        model.keyboard.push_back(makeRow(
            EntryGroup::Keyboard,
            "follow",
            "切源跟随焦点",
            "切换显示器信号源时同步键鼠焦点",
            { "follow" },
            {},
            {},
            k.autoFollowDisplaySwitch));

        const bool peerIsMac = k.peerIsMac ||
            (in.active.has_value() && detail::collab::EncodeHostOs(in.active->os) == 1);
        model.keyboard.push_back(makeRow(
            EntryGroup::Keyboard,
            "mapping",
            "按键映射",
            peerIsMac
                ? "Ctrl / Win / Alt 对应 Mac 的 Control / Command / Option 键"
                : "按当前系统键位发送",
            {}));

        auto service = k.InputService();
        auto permission = makeRow(
            EntryGroup::Keyboard,
            "permission",
            "系统输入服务 (UAC / 任务管理器)",
            service.detail,
            service.actionLabel.empty() ? std::vector<std::string>{ "check" }
                                        : std::vector<std::string>{ "permission", "check" });
        permission.permissionLabel = std::move(service.actionLabel);
        model.keyboard.push_back(std::move(permission));

        // 7. sharing
        const auto& c = in.clipboardAndSharing;
        model.sharing.push_back(makeRow(
            EntryGroup::Sharing,
            "sync",
            "剪贴板与文件同步",
            "文字、图片、文件和文件夹共用此开关",
            { "sync" },
            {},
            {},
            c.syncEnabled));
        if (c.hasArmedRemoteFiles)
        {
            model.sharing.push_back(makeRow(
                EntryGroup::Sharing,
                "index/" + c.armedToken,
                !c.armedFirstName.empty() ? c.armedFirstName : "待接收文件",
                "共 " + std::to_string(c.armedItemCount) + " 项 · 待粘贴",
                { "discard", "paste" },
                {},
                {},
                std::nullopt,
                std::nullopt,
                false,
                c.armedToken));
        }

        // 8. directory
        model.directory.push_back(makeRow(
            EntryGroup::Directory,
            "directory",
            "默认接收目录",
            c.defaultDirectoryDisplay,
            { "open", "choose" }));

        const int remote = in.active ? detail::collab::EncodeHostOs(in.active->os) : -1;
        if (c.hasArmedRemoteFiles)
        {
            auto& index = model.sharing.back();
            index.host = remote;
            index.detail = detail::collab::JoinNonEmpty({activePeerName, index.detail}, " · ");
        }
        // 9. clipboard summaries (<= 10, zero raw PNG bytes ever)
        std::unordered_set<uint32_t> seenClips;
        for (const auto& clip : c.clipboardHistory)
        {
            if (model.clipboard.size() >= kMaxClipboardHistory)
            {
                break;
            }
            if (!seenClips.insert(clip.historyId).second)
            {
                continue;
            }
            const bool indexed = !clip.kind.empty() && clip.kind != "text" && !clip.isImage;
            if (indexed && clip.armed && c.hasArmedRemoteFiles)
            {
                auto& offer = model.sharing.back();
                offer.kind = clip.kind;
                offer.thumbnail = clip.thumbnail;
                offer.stamp = clip.stamp;
                offer.detail = detail::collab::JoinNonEmpty({
                    !clip.peerName.empty() ? clip.peerName : activePeerName, clip.timeLabel,
                    "共 " + std::to_string(c.armedItemCount) + " 项", "待粘贴" }, " · ");
                continue;
            }
            const std::string title = clip.isImage ? std::string("图片") : clip.textPreview;
            const std::string peer = !clip.peerName.empty() ? clip.peerName :
                (clip.local ? c.localName : activePeerName);
            const std::string clipDetail = detail::collab::JoinNonEmpty({ peer, clip.timeLabel }, " · ");
            model.clipboard.push_back(makeRow(
                EntryGroup::Clipboard,
                "clip:" + std::to_string(clip.historyId),
                title,
                clipDetail,
                (indexed || clip.previewOnly) ? std::vector<std::string>{} : std::vector<std::string>{"copy"},
                {},
                {},
                std::nullopt,
                std::nullopt,
                false,
                std::to_string(clip.historyId),
                clip.historyId));
            auto& item = model.clipboard.back();
            item.host = clip.local ? 0 : remote;
            item.kind = clip.kind.empty() ? (clip.isImage ? "image" : "text") : clip.kind;
            item.stamp = clip.stamp;
            item.thumbnail = clip.thumbnail;
        }

        // 10. transfers (up to 8 active first + up to 20 finished, total <= 28)
        std::unordered_set<std::string> seenTransfers;
        std::vector<const FileTransferInput*> activeTransfers;
        std::vector<const FileTransferInput*> finishedTransfers;
        for (const auto& t : c.transfers)
        {
            if (t.transferId.empty() || !seenTransfers.insert(t.transferId).second)
            {
                continue;
            }
            const std::string phaseLower = detail::collab::ToLowerAscii(t.phase);
            if (detail::collab::IsOngoingPhase(phaseLower))
            {
                if (activeTransfers.size() < kMaxActiveTransfers)
                {
                    activeTransfers.push_back(&t);
                }
            }
            else
            {
                if (finishedTransfers.size() < kMaxFinishedTransfers)
                {
                    finishedTransfers.push_back(&t);
                }
            }
        }

        auto appendTransfer = [&](const FileTransferInput& t, bool ongoing) {
            const std::string phaseLower = detail::collab::ToLowerAscii(t.phase);
            std::vector<std::string> info;
            if (t.fallbackToDefault)
            {
                info.push_back(!t.fallbackPathSummary.empty() ? t.fallbackPathSummary : "已回退到默认目录");
            }
            info.push_back(t.isSending ? "发送" : "接收");
            if (!t.sizeSummary.empty())
            {
                info.push_back(t.sizeSummary);
            }

            std::vector<std::string> actions;
            std::optional<int32_t> progress;
            if (ongoing)
            {
                const int32_t pct = std::clamp(t.percent, 0, 100);
                progress = pct;
                if (phaseLower == "paused")
                {
                    info.push_back("已暂停");
                    actions = { "resume", "cancel" };
                }
                else
                {
                    info.push_back(std::to_string(pct) + "%");
                    actions = { "pause", "cancel" };
                }
                if (!t.speedText.empty())
                {
                    info.push_back(t.speedText);
                }
                if (!t.etaText.empty())
                {
                    info.push_back(t.etaText);
                }
            }
            else
            {
                actions.push_back("dismiss");
                if (phaseLower == "completed")
                {
                    info.push_back("已完成");
                    if (!t.isSending && t.canReveal)
                    {
                        actions.push_back("reveal");
                    }
                }
                else if (phaseLower == "failed")
                {
                    info.push_back(t.failureReason.empty() ? "失败" : ("失败 · " + t.failureReason));
                }
                else if (phaseLower == "cancelled")
                {
                    info.push_back("已取消");
                }
                else if (!t.phase.empty())
                {
                    info.push_back(t.phase);
                }
            }

            const std::string peer = t.isSending && !c.localName.empty() ? c.localName :
                (!t.peerName.empty() ? t.peerName : activePeerName);
            const std::string stamp = detail::collab::JoinNonEmpty({ peer, t.timeLabel }, " · ");
            if (!stamp.empty())
            {
                info.push_back(stamp);
            }

            model.transfers.push_back(makeRow(
                EntryGroup::Transfer,
                "file/" + t.transferId,
                t.titleWithCount,
                detail::collab::JoinNonEmpty(info, " · "),
                std::move(actions),
                {},
                {},
                std::nullopt,
                progress,
                ongoing,
                t.transferId));
            auto& item = model.transfers.back();
            item.host = t.isSending ? 0 : remote;
            item.kind = t.kind;
            item.stamp = t.stamp;
            item.thumbnail = t.thumbnail;
        };

        for (const auto* t : activeTransfers)
        {
            appendTransfer(*t, true);
        }
        for (const auto* t : finishedTransfers)
        {
            appendTransfer(*t, false);
        }

        lastState_ = model;
        lastFirewall_ = in.firewall;
        lastBindings_ = std::move(nextBindings);
        return model;
    }

    std::string HandleCommand(const CommandJson& cmd, ICollaborationBackend& backend) const
    {
        if (!CollaborationBridge::IsCollaborationCommand(cmd.op))
        {
            return "denied";
        }
        const std::string_view op = std::string_view(cmd.op).substr(5u);
        if (op.empty())
        {
            return "denied";
        }

        // Scalar percentages must not be resolved as stable peer row IDs.
        if (op == "mouse_speed")
        {
            if (!mouseSpeedEnabled_ || cmd.key != 0 || cmd.value < 25 || cmd.value > 200) return "denied";
            return backend.SetCrossMouseSpeed(cmd.value) ? "ok" : "denied";
        }

        // Global peer.* actions (must have value == 0)
        if (cmd.value == 0u)
        {
            if (op == "scan")
            {
                return backend.ScanPeers() ? "ok" : "denied";
            }
            if (op == "manual")
            {
                return backend.ConnectManualIp(cmd.text) ? "ok" : "denied";
            }
            if (op == "network")
            {
                return backend.AllowFirewallRules() ? "ok" : "denied";
            }
            if (op == "clear")
            {
                return backend.ClearClipboardHistory() ? "ok" : "denied";
            }
            return "denied";
        }

        // Entry-targeted actions: strictly validate ID existence and emitted action allowlist
        auto it = lastBindings_.find(cmd.value);
        if (it == lastBindings_.end())
        {
            return "denied";
        }
        const EntryBinding& b = it->second;
        if (!detail::collab::ContainsAction(b.allowedActions, op))
        {
            return "denied";
        }

        switch (b.group)
        {
        case EntryGroup::Active:
            if (op == "disconnect") return backend.DisconnectActivePeer() ? "ok" : "denied";
            if (op == "reconnect") return backend.ReconnectActivePeer() ? "ok" : "denied";
            break;
        case EntryGroup::Pending:
            if (op == "approve") return backend.ApprovePendingTrust(b.originalId) ? "ok" : "denied";
            if (op == "reject") return backend.RejectPendingTrust(b.originalId) ? "ok" : "denied";
            break;
        case EntryGroup::Trusted:
            if (op == "resumeSlot") return backend.ResumeTrustedSlot(b.originalId) ? "ok" : "denied";
            if (op == "forget") return backend.ForgetTrustedSlot(b.originalId) ? "ok" : "denied";
            break;
        case EntryGroup::Nearby:
            if (op == "connect") return backend.ConnectNearbyPeer(b.originalId) ? "ok" : "denied";
            break;
        case EntryGroup::Relay:
            if (op == "pull") return backend.PullRelayDisplay(b.originalId) ? "ok" : "denied";
            if (op == "push") return backend.PushRelayDisplay(b.originalId) ? "ok" : "denied";
            break;
        case EntryGroup::Keyboard:
            if (op == "cross") return backend.ToggleKvmCrossing() ? "ok" : "denied";
            if (op == "lock") return backend.LockKvmCursor() ? "ok" : "denied";
            if (op == "unlock") return backend.UnlockKvmCursor() ? "ok" : "denied";
            if (op == "reclaim") return backend.ReclaimKvmCursor() ? "ok" : "denied";
            if (op == "follow") return backend.ToggleAutoFollowDisplaySwitch() ? "ok" : "denied";
            if (op == "resetKey") return backend.ResetKvmHotkey() ? "ok" : "denied";
            if (op == "record") return backend.StartOrApplyKvmHotkeyRecord(cmd.text) ? "ok" : "denied";
            if (op == "stopKey") return backend.StopKvmHotkeyRecord() ? "ok" : "denied";
            if (op == "permission") return backend.RequestOrUpdateInputService() ? "ok" : "denied";
            if (op == "check") return backend.RefreshInputService() ? "ok" : "denied";
            break;
        case EntryGroup::Sharing:
            if (op == "sync") return backend.ToggleClipboardSync() ? "ok" : "denied";
            if (op == "paste") return backend.PasteArmedRemoteFiles() ? "ok" : "denied";
            if (op == "discard") return backend.DiscardArmedRemoteFiles() ? "ok" : "denied";
            break;
        case EntryGroup::Directory:
            if (op == "open") return backend.OpenDefaultDirectory() ? "ok" : "denied";
            if (op == "choose") return backend.ChooseDefaultDirectory(cmd.text) ? "ok" : "denied";
            break;
        case EntryGroup::Clipboard:
            if (op == "copy") return backend.CopyClipboardHistory(b.historyId) ? "ok" : "denied";
            break;
        case EntryGroup::Transfer:
            if (op == "pause") return backend.PauseTransfer(b.originalId) ? "ok" : "denied";
            if (op == "resume") return backend.ResumeTransfer(b.originalId) ? "ok" : "denied";
            if (op == "cancel") return backend.CancelTransfer(b.originalId) ? "ok" : "denied";
            if (op == "dismiss") return backend.DismissTransfer(b.originalId) ? "ok" : "denied";
            if (op == "reveal") return backend.RevealTransfer(b.originalId) ? "ok" : "denied";
            break;
        }
        return "denied";
    }

    std::function<bool(JsonWriter&, SnapshotTrimLevel)> BindLastState() const
    {
        return [this](JsonWriter& w, SnapshotTrimLevel trim) {
            return SerializeCollaborationSection(w, lastState_, trim, nullptr);
        };
    }

    const CollaborationStateDto& LastState() const noexcept { return lastState_; }
    const FirewallInput& LastFirewall() const noexcept { return lastFirewall_; }
    const EntryBinding* FindBinding(uint32_t entryId) const noexcept
    {
        auto it = lastBindings_.find(entryId);
        return it == lastBindings_.end() ? nullptr : &it->second;
    }

    StableIdTable& IdTable() noexcept { return internalIds_; }
    const StableIdTable& IdTable() const noexcept { return internalIds_; }

private:
    bool mouseSpeedEnabled_{ false };
    StableIdTable internalIds_;
    CollaborationStateDto lastState_;
    FirewallInput lastFirewall_;
    std::unordered_map<uint32_t, EntryBinding> lastBindings_;
};

} // namespace MiDisplay::GpuiIpc
