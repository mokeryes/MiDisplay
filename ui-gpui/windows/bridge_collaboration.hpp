#pragma once

#include "bridge_types.hpp"
#include "ipc_protocol.hpp"
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace MiDisplay::GpuiIpc
{

// M2 skeleton for G5 cross-device collaboration, Soft KVM, clipboard, and parallel file transfers.
// TODO(M3-Win Wave 2): Populate full 10-list projection (firewall N08, InputService K06,
// 10 clipboard summaries, 8 concurrent + 20 history transfer slots) and peer.* command execution.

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
};

namespace detail
{

inline void WritePeerEntry(JsonWriter& w, const PeerEntryDto& e, uint32_t fallbackId, StableIdTable* idTable)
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
    w.KeyString("link", e.link);
    w.Key("actions");
    w.BeginArray();
    for (const auto& a : e.actions)
    {
        w.String(a);
    }
    w.EndArray();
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
    StableIdTable* idTable)
{
    w.Key(key);
    w.BeginArray();
    for (size_t i = 0; i < list.size(); ++i)
    {
        WritePeerEntry(w, list[i], idBase + static_cast<uint32_t>(i), idTable);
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
    detail::WritePeerList(w, "sharing", state.sharing, 600u, idTable);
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
            detail::WritePeerEntry(w, state.clipboard[i], 800u + static_cast<uint32_t>(i), idTable);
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
        detail::WritePeerEntry(w, t, 900u + static_cast<uint32_t>(i), idTable);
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
        // TODO(M3-Win Wave 2): Route peer.* actions to AppState PeerLink/SoftKvm/Clipboard/Firewall.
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

} // namespace MiDisplay::GpuiIpc
