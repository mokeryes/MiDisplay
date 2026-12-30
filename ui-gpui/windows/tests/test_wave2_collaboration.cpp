#include "bridge_collaboration.hpp"
#include "bridge_preferences.hpp"
#include "InputServiceProtocol.h"
#include "bridge_displays.hpp"
#include "ipc_protocol.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace
{

using namespace MiDisplay::GpuiIpc;

// Minimal strict RFC 8259 JSON validator (verifies syntax, escapes, and absence of unescaped control chars).
class StrictJsonValidator
{
public:
    explicit StrictJsonValidator(std::string_view input) : s_(input) {}

    bool Validate()
    {
        SkipWs();
        if (!ParseValue(0)) return false;
        SkipWs();
        return pos_ == s_.size();
    }

private:
    void SkipWs()
    {
        while (pos_ < s_.size() &&
               (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\r' || s_[pos_] == '\n'))
        {
            ++pos_;
        }
    }

    bool ParseValue(int depth)
    {
        if (depth > 64 || pos_ >= s_.size()) return false;
        char const c = s_[pos_];
        if (c == '{') return ParseObject(depth + 1);
        if (c == '[') return ParseArray(depth + 1);
        if (c == '"') return ParseString();
        if (c == 't') return Consume("true");
        if (c == 'f') return Consume("false");
        if (c == 'n') return Consume("null");
        if (c == '-' || (c >= '0' && c <= '9')) return ParseNumber();
        return false;
    }

    bool Consume(std::string_view lit)
    {
        if (s_.substr(pos_, lit.size()) != lit) return false;
        pos_ += lit.size();
        return true;
    }

    bool ParseString()
    {
        if (pos_ >= s_.size() || s_[pos_] != '"') return false;
        ++pos_;
        while (pos_ < s_.size())
        {
            unsigned char const ch = static_cast<unsigned char>(s_[pos_++]);
            if (ch == '"') return true;
            if (ch < 0x20u) return false;
            if (ch == '\\')
            {
                if (pos_ >= s_.size()) return false;
                char const esc = s_[pos_++];
                switch (esc)
                {
                case '"':
                case '\\':
                case '/':
                case 'b':
                case 'f':
                case 'n':
                case 'r':
                case 't':
                    break;
                case 'u':
                    if (pos_ + 4 > s_.size()) return false;
                    for (int i = 0; i < 4; ++i)
                    {
                        if (detail::HexDigit(s_[pos_++]) < 0) return false;
                    }
                    break;
                default:
                    return false;
                }
            }
        }
        return false;
    }

    bool ParseNumber()
    {
        if (pos_ < s_.size() && s_[pos_] == '-') ++pos_;
        if (pos_ >= s_.size()) return false;
        if (s_[pos_] == '0')
        {
            ++pos_;
        }
        else if (s_[pos_] >= '1' && s_[pos_] <= '9')
        {
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
        }
        else
        {
            return false;
        }
        if (pos_ < s_.size() && s_[pos_] == '.')
        {
            ++pos_;
            if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9') return false;
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E'))
        {
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
            if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9') return false;
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
        }
        return true;
    }

    bool ParseArray(int depth)
    {
        ++pos_;
        SkipWs();
        if (pos_ < s_.size() && s_[pos_] == ']')
        {
            ++pos_;
            return true;
        }
        while (true)
        {
            if (!ParseValue(depth)) return false;
            SkipWs();
            if (pos_ >= s_.size()) return false;
            if (s_[pos_] == ',')
            {
                ++pos_;
                SkipWs();
                continue;
            }
            if (s_[pos_] == ']')
            {
                ++pos_;
                return true;
            }
            return false;
        }
    }

    bool ParseObject(int depth)
    {
        ++pos_;
        SkipWs();
        if (pos_ < s_.size() && s_[pos_] == '}')
        {
            ++pos_;
            return true;
        }
        while (true)
        {
            if (!ParseString()) return false;
            SkipWs();
            if (pos_ >= s_.size() || s_[pos_] != ':') return false;
            ++pos_;
            SkipWs();
            if (!ParseValue(depth)) return false;
            SkipWs();
            if (pos_ >= s_.size()) return false;
            if (s_[pos_] == ',')
            {
                ++pos_;
                SkipWs();
                continue;
            }
            if (s_[pos_] == '}')
            {
                ++pos_;
                return true;
            }
            return false;
        }
    }

    std::string_view s_;
    size_t pos_{ 0u };
};

bool IsValidJson(std::string_view json)
{
    return StrictJsonValidator(json).Validate();
}

size_t CountUtf8Scalars(std::string_view s)
{
    size_t count = 0u;
    size_t i = 0u;
    while (i < s.size())
    {
        unsigned char const b = static_cast<unsigned char>(s[i]);
        if (b < 0x80u) i += 1u;
        else if ((b & 0xE0u) == 0xC0u) i += 2u;
        else if ((b & 0xF0u) == 0xE0u) i += 3u;
        else i += 4u;
        ++count;
    }
    return count;
}

bool HasAction(const PeerEntryDto& row, std::string_view action)
{
    for (const auto& a : row.actions)
    {
        if (a == action) return true;
    }
    return false;
}

const PeerEntryDto* FindByStableKey(const std::vector<PeerEntryDto>& rows, std::string_view key)
{
    for (const auto& r : rows)
    {
        if (r.stableKey == key) return &r;
    }
    return nullptr;
}

CommandJson MakePeerCmd(std::string_view op, uint32_t value, std::string_view text = {})
{
    CommandJson cmd{};
    cmd.version = kProtocolVersion;
    cmd.session = 42u;
    cmd.generation = 1u;
    cmd.key = 0u;
    cmd.request = 1u;
    cmd.op = std::string(op);
    cmd.value = value;
    cmd.text = std::string(text);
    return cmd;
}

struct MockCollabBackend final : ICollaborationBackend
{
    std::vector<std::string> calls;
    uint32_t lastHistoryId{ 0u };
    std::string lastArg;
    bool copyResult{ true };

    bool ScanPeers() override { calls.push_back("scan"); return true; }
    bool ConnectManualIp(std::string_view ip) override
    {
        calls.push_back("manual");
        lastArg = std::string(ip);
        return true;
    }
    bool AllowFirewallRules() override { calls.push_back("network"); return true; }
    bool ClearClipboardHistory() override { calls.push_back("clear"); return true; }

    bool ConnectNearbyPeer(std::string_view hostId) override
    {
        calls.push_back("connect");
        lastArg = std::string(hostId);
        return true;
    }
    bool DisconnectActivePeer() override { calls.push_back("disconnect"); return true; }
    bool ReconnectActivePeer() override { calls.push_back("reconnect"); return true; }
    bool ApprovePendingTrust(std::string_view hostId) override
    {
        calls.push_back("approve");
        lastArg = std::string(hostId);
        return true;
    }
    bool RejectPendingTrust(std::string_view hostId) override
    {
        calls.push_back("reject");
        lastArg = std::string(hostId);
        return true;
    }
    bool ResumeTrustedSlot(std::string_view hostId) override
    {
        calls.push_back("resumeSlot");
        lastArg = std::string(hostId);
        return true;
    }
    bool ForgetTrustedSlot(std::string_view hostId) override
    {
        calls.push_back("forget");
        lastArg = std::string(hostId);
        return true;
    }
    bool PullRelayDisplay(std::string_view displayKey) override
    {
        calls.push_back("pull");
        lastArg = std::string(displayKey);
        return true;
    }
    bool PushRelayDisplay(std::string_view displayKey) override
    {
        calls.push_back("push");
        lastArg = std::string(displayKey);
        return true;
    }
    bool ToggleKvmCrossing() override { calls.push_back("cross"); return true; }
    bool SetCrossMouseSpeed(uint32_t percent) override { calls.push_back(std::to_string(percent)); return true; }
    bool LockKvmCursor() override { calls.push_back("lock"); return true; }
    bool UnlockKvmCursor() override { calls.push_back("unlock"); return true; }
    bool ReclaimKvmCursor() override { calls.push_back("reclaim"); return true; }
    bool ToggleAutoFollowDisplaySwitch() override { calls.push_back("follow"); return true; }
    bool ResetKvmHotkey() override { calls.push_back("resetKey"); return true; }
    bool StartOrApplyKvmHotkeyRecord(std::string_view spec) override
    {
        calls.push_back("record");
        lastArg = std::string(spec);
        return true;
    }
    bool StopKvmHotkeyRecord() override { calls.push_back("stopKey"); return true; }
    bool RequestOrUpdateInputService() override { calls.push_back("permission"); return true; }
    bool RefreshInputService() override { calls.push_back("check"); return true; }
    bool ToggleClipboardSync() override { calls.push_back("sync"); return true; }
    bool PasteArmedRemoteFiles() override { calls.push_back("paste"); return true; }
    bool DiscardArmedRemoteFiles() override { calls.push_back("discard"); return true; }
    bool OpenDefaultDirectory() override { calls.push_back("open"); return true; }
    bool ChooseDefaultDirectory(std::string_view path) override
    {
        calls.push_back("choose");
        lastArg = std::string(path);
        return true;
    }
    bool CopyClipboardHistory(uint32_t historyId) override
    {
        calls.push_back("copy");
        lastHistoryId = historyId;
        return copyResult;
    }
    bool PauseTransfer(std::string_view transferId) override
    {
        calls.push_back("pause");
        lastArg = std::string(transferId);
        return true;
    }
    bool ResumeTransfer(std::string_view transferId) override
    {
        calls.push_back("resume");
        lastArg = std::string(transferId);
        return true;
    }
    bool CancelTransfer(std::string_view transferId) override
    {
        calls.push_back("cancel");
        lastArg = std::string(transferId);
        return true;
    }
    bool DismissTransfer(std::string_view transferId) override
    {
        calls.push_back("dismiss");
        lastArg = std::string(transferId);
        return true;
    }
    bool RevealTransfer(std::string_view transferId) override
    {
        calls.push_back("reveal");
        lastArg = std::string(transferId);
        return true;
    }
};

struct DisplayHostAdapter final : IHostBackend
{
    CollaborationController& controller;
    ICollaborationBackend& collab;
    DisplayHostAdapter(CollaborationController& c, ICollaborationBackend& b)
        : controller(c), collab(b) {}

    bool SelectDisplay(int) override { return true; }
    bool SetBrightness(int, int) override { return true; }
    bool SetBuiltinBrightness(int) override { return true; }
    bool SwitchInput(int, bool, uint32_t) override { return true; }
    bool SetDisplayPower(int, bool) override { return true; }
    bool RefreshDisplays() override { return true; }
    bool WakeAllDisplays() override { return true; }
    std::string DispatchCollaborationCommandResult(const CommandJson& cmd) override
    {
        return controller.HandleCommand(cmd, collab);
    }
};

CollaborationHostSnapshot MakeFullSnapshot()
{
    CollaborationHostSnapshot in{};
    in.scanning = true;
    in.status = "已连接 · 有线直连 1.2ms";
    in.peerOwnerId = "mac-owner";

    in.active = ActivePeerInput{
        "mac-owner",
        "MacBook Pro 16",
        "macOS",
        true,
        false,
        "ethernet",
        "有线直连 · 1.2 ms · 加密通道",
        "已连接",
    };

    in.pendingTrust = PendingTrustInput{
        "win-guest",
        "Workstation-02",
        "192.168.1.45",
        "Windows",
        1700000123456LL,
    };

    in.trusted.push_back(TrustedSlotInput{ "mac-owner", "MacBook Pro 16", "mac", false });
    in.trusted.push_back(TrustedSlotInput{ "win-office", "Office-PC", "windows", false });

    // Owner should be filtered out from nearby!
    in.nearby.push_back(NearbyPeerInput{ "mac-owner", "MacBook Pro 16", "macOS", true, true });
    in.nearby.push_back(NearbyPeerInput{ "mac-mini", "Mac mini", "macOS", true, true });
    in.nearby.push_back(NearbyPeerInput{ "win-laptop", "Surface", "Windows", false, false });

    in.relay.push_back(RelayDisplayInput{ "DISP-1", "Redmi G Pro 27U", "MacBook Pro 16", true, false });
    in.relay.push_back(RelayDisplayInput{ "DISP-2", "Dell U2723QE", "MacBook Pro 16", false, true });
    in.relay.push_back(RelayDisplayInput{ "DISP-3", "Idle Monitor", "MacBook Pro 16", false, false });

    in.kvm.crossingActive = true;
    in.kvm.cursorLockedOnPeer = false;
    in.kvm.isPooled = true;
    in.kvm.pollingHz = 1000u;
    in.kvm.hotkeyDisplay = "Ctrl+Alt+K";
    in.kvm.recordingHotkey = false;
    in.kvm.autoFollowDisplaySwitch = true;
    in.kvm.peerIsMac = true;
    in.kvm.serviceInstalled = true;
    in.kvm.serviceRunning = true;
    in.kvm.serviceConnected = true;
    in.kvm.serviceUpdateState = 0;

    in.clipboardAndSharing.syncEnabled = true;
    in.clipboardAndSharing.hasArmedRemoteFiles = true;
    in.clipboardAndSharing.armedToken = "tok-99";
    in.clipboardAndSharing.armedFirstName = "Design.fig";
    in.clipboardAndSharing.armedItemCount = 3u;
    in.clipboardAndSharing.defaultDirectoryDisplay = R"(C:\Users\demo\Downloads\MiDisplay)";

    // 10 clipboard summaries including image entries (must never leak binary PNG bytes)
    for (uint32_t i = 1u; i <= 10u; ++i)
    {
        ClipboardHistorySummaryInput c{};
        c.historyId = 500u + i;
        c.isImage = (i % 3u == 0u);
        c.textPreview = c.isImage ? std::string("\x89PNG\r\n\x1a\nRAW_BINARY_SECRET_PAYLOAD", 34u)
                                  : ("Clip text #" + std::to_string(i));
        c.peerName = "MacBook Pro 16";
        c.timeLabel = "21:55";
        in.clipboardAndSharing.clipboardHistory.push_back(std::move(c));
    }

    // 8 active + 20 finished (interleaved to verify active-first ordering)
    for (int i = 0; i < 8; ++i)
    {
        FileTransferInput t{};
        t.transferId = "act-" + std::to_string(i);
        t.titleWithCount = "ActiveFile-" + std::to_string(i) + ".zip";
        t.isSending = (i % 2 == 0);
        t.sizeSummary = "120 MB";
        t.phase = (i == 2) ? "paused" : ((i == 0) ? "preparing" : "active");
        t.percent = (i == 0) ? 140 : (i == 2 ? -5 : 42 + i);
        t.speedText = "85 MB/s";
        t.etaText = "1s";
        t.fallbackToDefault = (i == 1);
        t.fallbackPathSummary = "已回退到默认目录";
        t.peerName = "MacBook Pro 16";
        t.timeLabel = "21:56";
        in.clipboardAndSharing.transfers.push_back(std::move(t));
    }
    for (int i = 0; i < 20; ++i)
    {
        FileTransferInput t{};
        t.transferId = "fin-" + std::to_string(i);
        t.titleWithCount = "Finished-" + std::to_string(i) + ".bin";
        t.isSending = (i == 1);
        t.sizeSummary = "10 MB";
        if (i == 0)
        {
            t.phase = "completed";
            t.canReveal = true;
        }
        else if (i == 1)
        {
            t.phase = "completed";
            t.canReveal = true; // Sending: reveal MUST still be forbidden!
        }
        else if (i == 2)
        {
            t.phase = "failed";
            t.failureReason = "网络中断";
            t.canReveal = true; // Failed: reveal MUST be forbidden!
        }
        else if (i == 3)
        {
            t.phase = "cancelled";
        }
        else
        {
            t.phase = "completed";
            t.canReveal = false;
        }
        t.peerName = "MacBook Pro 16";
        t.timeLabel = "21:50";
        in.clipboardAndSharing.transfers.push_back(std::move(t));
    }

    in.firewall = FirewallInput{ true, false, "防火墙规则已放行" };
    return in;
}

void TestFullTenListProjectionAndParity()
{
    StableIdTable ids;
    CollaborationController controller;
    auto snap = MakeFullSnapshot();
    const CollaborationStateDto state = controller.BuildState(snap, ids);

    assert(state.scanning);
    assert(state.status == "已连接 · 有线直连 1.2ms");

    // 1. Active
    assert(state.active.size() == 1u);
    assert(state.active[0].host == 1);
    assert(state.active[0].link == "ethernet");
    assert(state.active[0].actions.size() == 1u && state.active[0].actions[0] == "disconnect");

    // 2. Pending
    assert(state.pending.size() == 1u);
    assert(state.pending[0].host == 0);
    assert(state.pending[0].detail == "请求连接 · 192.168.1.45");
    assert(state.pending[0].actions.size() == 2u);
    assert(state.pending[0].actions[0] == "reject" && state.pending[0].actions[1] == "approve");

    // 3. Trusted (owner marked current)
    assert(state.trusted.size() == 2u);
    assert(state.trusted[0].host == 1 && state.trusted[0].detail == "当前设备");
    assert(state.trusted[0].actions.size() == 1u && state.trusted[0].actions[0] == "forget");
    assert(state.trusted[1].host == 0 && state.trusted[1].detail == "已信任");
    assert(HasAction(state.trusted[1], "forget") && HasAction(state.trusted[1], "resumeSlot"));

    // 4. Nearby excludes active owner
    assert(state.nearby.size() == 2u);
    assert(state.nearby[0].title == "Mac mini" && state.nearby[0].detail == "有线直连" && state.nearby[0].link == "ethernet");
    assert(state.nearby[1].title == "Surface" && state.nearby[1].detail == "局域网" && state.nearby[1].link == "wifi");
    assert(HasAction(state.nearby[0], "connect") && HasAction(state.nearby[1], "connect"));

    // 5. Relay
    assert(state.relay.size() == 3u);
    assert(state.relay[0].actions.size() == 1u && state.relay[0].actions[0] == "pull");
    assert(state.relay[1].actions.size() == 1u && state.relay[1].actions[0] == "push");
    assert(state.relay[2].actions.empty());

    // 6. Keyboard (exact 6 rows)
    assert(state.keyboard.size() == 6u);
    assert(state.keyboard[0].stableKey == "cross" && state.keyboard[0].enabled == true);
    assert(state.keyboard[1].stableKey == "cursor" && HasAction(state.keyboard[1], "lock") && HasAction(state.keyboard[1], "reclaim"));
    assert(state.keyboard[2].stableKey == "shortcut" && state.keyboard[2].detail == "Ctrl+Alt+K");
    assert(HasAction(state.keyboard[2], "resetKey") && HasAction(state.keyboard[2], "record"));
    assert(state.keyboard[3].stableKey == "follow" && state.keyboard[3].enabled == true);
    assert(state.keyboard[4].stableKey == "mapping" && state.keyboard[4].actions.empty());
    assert(state.keyboard[4].detail.find("Control") != std::string::npos);
    assert(state.keyboard[5].stableKey == "permission");
    assert(state.keyboard[5].title == "系统输入服务 (UAC / 任务管理器)");
    assert(state.keyboard[5].detail == "运行中 · SYSTEM（支持 UAC / 任务管理器）");
    assert(state.keyboard[5].actions.size() == 1u && state.keyboard[5].actions[0] == "check");

    // 7. Sharing + armed remote files
    assert(state.sharing.size() == 2u);
    assert(state.sharing[0].stableKey == "sync" && state.sharing[0].enabled == true);
    assert(state.sharing[1].stableKey == "index/tok-99" && state.sharing[1].title == "Design.fig");
    assert(HasAction(state.sharing[1], "discard") && HasAction(state.sharing[1], "paste"));

    // 8. Directory
    assert(state.directory.size() == 1u);
    assert(state.directory[0].detail == R"(C:\Users\demo\Downloads\MiDisplay)");
    assert(HasAction(state.directory[0], "open") && HasAction(state.directory[0], "choose"));

    // 9. Clipboard (10 summaries, zero binary PNG leakage)
    assert(state.clipboard.size() == 10u);
    assert(state.clipboard[0].stableKey == "clip:501");
    assert(state.clipboard[2].title == "图片");
    assert(state.clipboard[2].stableKey == "clip:503");

    // 10. Transfers (8 active first + 20 finished)
    assert(state.transfers.size() == 28u);
    for (size_t i = 0; i < 8u; ++i)
    {
        assert(state.transfers[i].isActiveTransfer);
        assert(state.transfers[i].progress.has_value());
    }
    assert(*state.transfers[0].progress == 100); // clamped from 140
    assert(*state.transfers[2].progress == 0);   // clamped from -5
    assert(HasAction(state.transfers[2], "resume") && HasAction(state.transfers[2], "cancel"));
    assert(HasAction(state.transfers[0], "pause") && HasAction(state.transfers[0], "cancel"));
    assert(state.transfers[1].detail.find("已回退到默认目录") != std::string::npos);

    for (size_t i = 8u; i < 28u; ++i)
    {
        assert(!state.transfers[i].isActiveTransfer);
        assert(!state.transfers[i].progress.has_value());
        assert(HasAction(state.transfers[i], "dismiss"));
    }
    assert(HasAction(state.transfers[8], "reveal"));   // fin-0: completed receiving with canReveal
    assert(!HasAction(state.transfers[9], "reveal"));  // fin-1: completed sending
    assert(!HasAction(state.transfers[10], "reveal")); // fin-2: failed receiving
    assert(!HasAction(state.transfers[11], "reveal")); // fin-3: cancelled

    // Validate serialized JSON + zero PNG leakage
    JsonWriter w;
    assert(!SerializeCollaborationSection(w, state, SnapshotTrimLevel::Full, &ids));
    const std::string json = w.Take();
    assert(IsValidJson(json));
    assert(json.find("RAW_BINARY_SECRET_PAYLOAD") == std::string::npos);
    assert(json.find(R"(\u001a)") == std::string::npos);
    assert(json.find("PNG") == std::string::npos);

    // Stable IDs across rebuilds
    const auto state2 = controller.BuildState(snap, ids);
    assert(state2.active[0].id == state.active[0].id);
    assert(state2.clipboard[0].id == state.clipboard[0].id);
    assert(state2.transfers[0].id == state.transfers[0].id);
}

void TestPeerMouseSpeed()
{
    CollaborationController controller;
    CollaborationHostSnapshot in{};
    MockCollabBackend backend;
    auto set = [&](uint32_t value) {
        return controller.HandleCommand(MakePeerCmd("peer.mouse_speed", value), backend);
    };
    in.active.emplace();
    in.active->connected = true;
    in.kvm.crossingActive = true;
    const auto legacy = controller.BuildState(in);
    assert(!legacy.mouseSpeed && !legacy.sourceMouseSpeed && set(100) == "denied");

    in.kvm.mouseSpeed = 100;
    in.kvm.sourceMouseSpeed = 69;
    const auto state = controller.BuildState(in);
    JsonWriter writer;
    SerializeCollaborationSection(writer, state);
    const auto json = writer.Take();
    assert(IsValidJson(json));
    assert(json.find(R"("mouse_speed":100)") != std::string::npos);
    assert(json.find(R"("source_mouse_speed":69)") != std::string::npos);
    assert(set(25) == "ok" && set(69) == "ok" && set(200) == "ok");
    assert(set(24) == "denied" && set(201) == "denied");
    auto wrong = MakePeerCmd("peer.mouse_speed", 125);
    wrong.key = 1;
    assert(controller.HandleCommand(wrong, backend) == "denied");
    in.active->connected = false;
    controller.BuildState(in);
    assert(set(100) == "denied");
    in.active->connected = true;
    in.kvm.crossingActive = false;
    controller.BuildState(in);
    assert(set(100) == "denied");
    assert((backend.calls == std::vector<std::string>{ "25", "69", "200" }));
}

void TestCrossSwitchTracksCursorLockAndSessionStop()
{
    StableIdTable ids;
    CollaborationController controller;
    CollaborationHostSnapshot in{};
    auto check = [&](bool expected) {
        const auto state = controller.BuildState(in, ids);
        const auto* cross = FindByStableKey(state.keyboard, "cross");
        const auto* cursor = FindByStableKey(state.keyboard, "cursor");
        assert(cross && cross->enabled == expected && HasAction(*cross, "cross"));
        assert(cursor && HasAction(*cursor, "reclaim"));
        assert(HasAction(*cursor, "lock") == (in.kvm.isPooled && !in.kvm.cursorLockedOnPeer));
        assert(HasAction(*cursor, "unlock") == (in.kvm.isPooled && in.kvm.cursorLockedOnPeer));
        if (in.kvm.cursorLockedOnPeer) assert(cursor->detail == "已锁定在当前屏幕");

        JsonWriter writer;
        detail::WritePeerEntry(writer, *cross, 0u, &ids);
        const auto json = writer.Take();
        assert(json.find(expected ? R"("enabled":true)" : R"("enabled":false)") != std::string::npos);
    };

    in.kvm.isPooled = true;
    in.kvm.crossingActive = true;
    check(true);
    // PooledCursorLocked keeps crossingActive set, even with local focus.
    in.kvm.cursorLockedOnPeer = true;
    check(false);
    in.kvm.cursorLockedOnPeer = false;
    check(true);
    in.kvm.isPooled = false;
    in.kvm.crossingActive = false;
    check(false);
}

void TestK06InputServiceAndKvmVariantsAndCaps()
{
    StableIdTable ids;
    CollaborationController controller;
    CollaborationHostSnapshot in{};
    in.status = std::string(100, 'A');
    // UTF-8 multibyte status > 128 scalars
    std::string longStatus;
    for (int i = 0; i < 160; ++i) longStatus += "屏";
    in.status = longStatus;

    // Disconnected active peer -> link MUST be empty, actions ["reconnect", "disconnect"], connecting disables nearby connect
    in.active = ActivePeerInput{ "win-2", "RemoteWin", "windows", false, true, "ethernet", "", "重连中" };
    in.kvm.serviceConnected = true;
    in.kvm.serviceUpdateState = 2;
    in.kvm.recordingHotkey = true;
    in.kvm.cursorLockedOnPeer = true;
    in.kvm.isPooled = true;

    // Excess trusted (25), nearby (30 + owner), relay (20), clipboard (15), transfers (12 active + 25 finished)
    for (int i = 0; i < 25; ++i)
    {
        in.trusted.push_back(TrustedSlotInput{ "t-" + std::to_string(i), "T" + std::to_string(i), "windows", false });
    }
    in.nearby.push_back(NearbyPeerInput{ "win-2", "RemoteWin", "windows", false, true }); // owner
    for (int i = 0; i < 30; ++i)
    {
        in.nearby.push_back(NearbyPeerInput{ "n-" + std::to_string(i), "N" + std::to_string(i), "linux", false, false });
    }
    for (int i = 0; i < 20; ++i)
    {
        in.relay.push_back(RelayDisplayInput{ "d-" + std::to_string(i), "D" + std::to_string(i), "RemoteWin", true, false });
    }
    std::string longTitle;
    for (int i = 0; i < 120; ++i) longTitle += "字";
    for (uint32_t i = 0; i < 15; ++i)
    {
        in.clipboardAndSharing.clipboardHistory.push_back(
            ClipboardHistorySummaryInput{ i + 1u, false, longTitle, "", "12:00" });
    }
    for (int i = 0; i < 25; ++i)
    {
        FileTransferInput f{};
        f.transferId = "f-" + std::to_string(i);
        f.titleWithCount = "F";
        f.phase = "completed";
        in.clipboardAndSharing.transfers.push_back(f);
    }
    for (int i = 0; i < 12; ++i)
    {
        FileTransferInput a{};
        a.transferId = "a-" + std::to_string(i);
        a.titleWithCount = "A";
        a.phase = "active";
        a.percent = 50;
        in.clipboardAndSharing.transfers.push_back(a);
    }

    // Case A: K06 update needed
    auto sA = controller.BuildState(in, ids);
    assert(CountUtf8Scalars(sA.status) == 128u);
    assert(sA.active[0].link.empty());
    assert(sA.active[0].host == 0);
    assert(HasAction(sA.active[0], "reconnect") && HasAction(sA.active[0], "disconnect"));
    assert(sA.trusted.size() == 20u);
    assert(sA.nearby.size() == 24u);
    assert(sA.nearby[0].host == -1); // unknown OS
    assert(sA.nearby[0].actions.empty()); // disabled while connecting
    assert(sA.relay.size() == 16u);
    assert(sA.clipboard.size() == 10u);
    assert(CountUtf8Scalars(sA.clipboard[0].title) == 96u);
    assert(sA.transfers.size() == 28u); // 8 active + 20 finished
    assert(sA.transfers[0].isActiveTransfer && sA.transfers[7].isActiveTransfer);
    assert(!sA.transfers[8].isActiveTransfer && !sA.transfers[27].isActiveTransfer);
    assert(sA.keyboard[1].actions[0] == "unlock");
    assert(sA.keyboard[2].actions.size() == 1u && sA.keyboard[2].actions[0] == "stopKey");
    assert(sA.keyboard[4].detail == "按当前系统键位发送");
    assert(sA.keyboard[5].detail == "服务需更新版本");
    assert(HasAction(sA.keyboard[5], "permission") && HasAction(sA.keyboard[5], "check"));

    // Case B: K06 busy
    in.kvm.serviceConnected = false;
    in.kvm.serviceBusy = true;
    auto sB = controller.BuildState(in, ids);
    assert(sB.keyboard[5].detail == "正在配置系统输入服务…");
    assert(sB.keyboard[5].actions.size() == 1u && sB.keyboard[5].actions[0] == "check");

    // Case C: K06 UIPI blocked hint, no installed service
    in.kvm.serviceUpdateState = 0;
    in.kvm.serviceBusy = false;
    in.kvm.serviceUipiBlockedHint = true;
    auto sC = controller.BuildState(in, ids);
    assert(sC.keyboard[5].detail == "检测到管理员窗口/UAC受限 · 建议启用系统输入服务");
    assert(HasAction(sC.keyboard[5], "permission") && HasAction(sC.keyboard[5], "check"));

    // Case D: K06 not enabled, no UIPI hint
    in.kvm.serviceUipiBlockedHint = false;
    auto sD = controller.BuildState(in, ids);
    assert(sD.keyboard[5].detail == "未启用 · 遇到管理员窗口或 UAC 时受限");
    assert(HasAction(sD.keyboard[5], "permission") && HasAction(sD.keyboard[5], "check"));

    // Case E: 150-scalar detail truncation on invalid UTF-8 input
    in.active->connectionMetadata = std::string(180, 'x');
    in.active->connected = true;
    in.active->transport = "unknown";
    auto sE = controller.BuildState(in, ids);
    assert(CountUtf8Scalars(sE.active[0].detail) == 150u);
    assert(sE.active[0].link == "unknown");

    // Invalid UTF-8 byte sequence replaced cleanly (JSON stays valid!)
    std::string badUtf8 = "Hello";
    badUtf8.push_back(static_cast<char>(0xFF));
    badUtf8.push_back(static_cast<char>(0xC0));
    badUtf8.append("World");
    in.clipboardAndSharing.clipboardHistory[0].textPreview = badUtf8;
    auto sF = controller.BuildState(in, ids);
    JsonWriter w;
    SerializeCollaborationSection(w, sF, SnapshotTrimLevel::Full, &ids);
    assert(IsValidJson(w.Take()));
}

void TestInputServiceUpgradeAcrossPages()
{
    namespace Service = MiDisplay::InputService;
    CollaborationController peers;
    PreferencesController prefs;
    StableIdTable ids;
    MockCollabBackend backend;
    CollaborationHostSnapshot in{};
    auto& k = in.kvm;
    k.serviceInstalled = k.serviceRunning = true;
    k.serviceUpdateState = static_cast<int32_t>(Service::ServiceVersionPolicy::EvaluateServiceVersion(
        true, 1u, Service::kProtocolVersion, "", ""));
    assert(k.serviceUpdateState == 3);

    auto check = [&](bool access, std::string_view detail, std::string_view action) {
        const auto model = peers.BuildState(in, ids);
        const auto* row = FindByStableKey(model.keyboard, "permission");
        assert(row && row->detail == detail && row->permissionLabel == action);
        assert(HasAction(*row, "permission") == !action.empty());
        assert(HasAction(*row, "check"));
        PreferencesHostSnapshot input{};
        input.inputService = k.InputService();
        const auto page = prefs.BuildState(input, ids);
        assert(page.inputService.access == access);
        assert(page.inputService.detail == row->detail && page.inputService.actionLabel == action);
        JsonWriter pw, cw;
        SerializePreferencesSection(pw, page);
        SerializeCollaborationSection(cw, model, SnapshotTrimLevel::Full, &ids);
        auto settings = pw.Take();
        auto collaboration = cw.Take();
        assert(IsValidJson(settings) && IsValidJson(collaboration));
        assert(settings.find(access ? R"("access":true)" : R"("access":false)") != std::string::npos);
        assert(settings.find(R"("inputService":{"detail":")" + row->detail + R"(","action":")" +
                             row->permissionLabel + R"("})") != std::string::npos);
        assert((collaboration.find(R"("permissionLabel":")" + row->permissionLabel + R"(")") != std::string::npos)
               == !action.empty());
        return row->id;
    };

    const auto id = check(false, "服务版本不兼容 · 需要更新", "更新服务");
    const auto request = MakePeerCmd("peer.permission", id);
    assert(peers.HandleCommand(request, backend) == "ok");
    k.serviceBusy = true;
    check(false, "正在配置系统输入服务…", "");
    assert(peers.HandleCommand(request, backend) == "denied");
    k.serviceBusy = false; // User cancelled elevation, retry is still available.
    check(false, "服务版本不兼容 · 需要更新", "更新服务");
    k.serviceUpdateState = 1;
    check(false, "服务正在运行 · 尚未连接", "修复服务");
    k.serviceRunning = false;
    check(false, "服务已安装 · 未运行", "修复服务");
    k.serviceRunning = k.serviceConnected = true;
    check(true, "运行中 · SYSTEM（支持 UAC / 任务管理器）", "");
    assert(peers.HandleCommand(request, backend) == "denied");
    k.serviceUpdateState = 2;
    check(true, "服务需更新版本", "更新服务");
}

void TestOrderedTrimmingInSnapshotSerializer()
{
    DisplayBridge displayBridge;
    SnapshotBuildInput dispIn{};
    dispIn.session = 888u;
    dispIn.selectedSlot = -1;
    dispIn.physicalDisplayCount = 1;
    DisplayDto d{};
    d.stableId = "builtin";
    d.name = "Main Panel";
    d.builtin = true;
    d.width = 2560;
    d.height = 1440;
    d.hz = 120;
    d.light = 75;
    d.online = true;
    dispIn.displays.push_back(d);
    displayBridge.UpdateState(dispIn);

    // Construct state that exceeds 128 KiB via 20 finished transfers (4.5 KB each = ~90 KB)
    // plus 10 clipboard items (5 KB each = ~50 KB). Note: Use CollaborationStateDto directly
    // to test serializer trimming independent of 150-scalar truncation in BuildState.
    CollaborationStateDto collab{};
    collab.status = "OK";
    PeerEntryDto active{};
    active.id = 9001u;
    active.title = "ActiveTransfer.iso";
    active.detail = "45% · 120 MB/s";
    active.progress = 45;
    active.isActiveTransfer = true;
    active.actions = { "pause", "cancel" };
    collab.transfers.push_back(active);

    const std::string bigTransfer(4500u, 'T');
    for (int i = 0; i < 20; ++i)
    {
        PeerEntryDto fin{};
        fin.id = 9100u + static_cast<uint32_t>(i);
        fin.title = "Finished-" + std::to_string(i);
        fin.detail = bigTransfer;
        fin.isActiveTransfer = false;
        fin.actions = { "dismiss" };
        collab.transfers.push_back(std::move(fin));
    }

    const std::string bigClip(5000u, 'C');
    for (int i = 0; i < 10; ++i)
    {
        PeerEntryDto clip{};
        clip.id = 8100u + static_cast<uint32_t>(i);
        clip.title = "Clip-" + std::to_string(i);
        clip.detail = bigClip;
        clip.actions = { "copy" };
        collab.clipboard.push_back(std::move(clip));
    }

    CollaborationBridge bridge;
    SnapshotSections sections{};
    sections.collaboration = bridge.BindSection(collab);

    // Level 1: drops finished transfers, keeps active transfer AND clipboard, overflow = true
    auto json1 = displayBridge.BuildSnapshotJson(sections);
    assert(json1.has_value());
    assert(json1->size() <= kMaxGpuiSnapshotJsonBytes);
    assert(IsValidJson(*json1));
    assert(json1->find(R"("overflow":true)") != std::string::npos);
    assert(json1->find("ActiveTransfer.iso") != std::string::npos);
    assert(json1->find("Finished-0") == std::string::npos);
    assert(json1->find("Clip-0") != std::string::npos);

    // Level 2: inflate clipboard past 128 KiB -> drops clipboard too, STILL keeps active transfer!
    const std::string hugeClip(15000u, 'K');
    for (auto& c : collab.clipboard)
    {
        c.detail = hugeClip;
    }
    auto json2 = displayBridge.BuildSnapshotJson(sections);
    assert(json2.has_value());
    assert(json2->size() <= kMaxGpuiSnapshotJsonBytes);
    assert(IsValidJson(*json2));
    assert(json2->find(R"("overflow":true)") != std::string::npos);
    assert(json2->find("ActiveTransfer.iso") != std::string::npos);
    assert(json2->find("Clip-0") == std::string::npos);
}

void TestSharedHistoryAndPeerIdentity()
{
    StableIdTable ids;
    CollaborationController controller;
    MockCollabBackend backend;
    auto snap = MakeFullSnapshot();
    auto& c = snap.clipboardAndSharing;
    c.localName = "mpc";
    auto& text = c.clipboardHistory[0];
    text.local = true;
    text.peerName.clear();
    text.stamp = 12345u;
    auto& offer = c.clipboardHistory[1];
    offer.armed = true;
    offer.kind = "video";
    offer.thumbnail = "offer-still";
    c.armedItemCount = 1u;
    offer.stamp = 12344u;
    c.clipboardHistory[2].thumbnail = "fixture-base64";
    c.clipboardHistory[4].previewOnly = true;
    c.clipboardHistory[3].kind = "video";
    c.clipboardHistory[3].thumbnail.assign(4097u, 'A');
    const auto s = controller.BuildState(snap, ids);
    assert(s.active[0].device && s.active[0].device == s.trusted[0].device);
    assert(s.active[0].id != s.trusted[0].id && s.active[0].device != s.trusted[1].device);
    assert(s.clipboard.size() == 9u && !FindByStableKey(s.clipboard, "clip:502"));
    assert(s.sharing.back().host == 1 && s.sharing.back().stamp == offer.stamp);
    assert(s.sharing.back().kind == "video" && HasAction(s.sharing.back(), "paste"));
    assert(s.clipboard[0].host == 0 && s.clipboard[0].kind == "text");
    assert(s.clipboard[0].stamp == text.stamp && s.clipboard[0].detail == "mpc · 21:55");
    assert(s.clipboard[1].host == 1 && HasAction(s.clipboard[1], "copy"));
    assert(s.clipboard[3].kind == "text" && s.clipboard[3].actions.empty());
    assert(s.clipboard[2].kind == "video" && s.clipboard[2].actions.empty());
    assert(controller.HandleCommand(MakePeerCmd("peer.copy", s.clipboard[2].id), backend) == "denied");
    JsonWriter writer;
    SerializeCollaborationSection(writer, s, SnapshotTrimLevel::Full, &ids);
    const auto json = writer.Take();
    assert(IsValidJson(json) && json.find("fixture-base64") != std::string::npos);
    assert(json.find("offer-still") != std::string::npos);
    assert(json.find(std::string(4097u, 'A')) == std::string::npos);
    c.hasArmedRemoteFiles = false;
    const auto archived = controller.BuildState(snap, ids);
    assert(archived.clipboard.size() == 10u && archived.clipboard[1].actions.empty());
}

void TestStrictActionAllowlistAndBackendDispatch()
{
    StableIdTable ids;
    CollaborationController controller;
    MockCollabBackend backend;

    // 1. No pending trust yet: peer.approve MUST be denied!
    CollaborationHostSnapshot noPending = MakeFullSnapshot();
    noPending.pendingTrust = std::nullopt;
    controller.BuildState(noPending, ids);
    assert(controller.HandleCommand(MakePeerCmd("peer.approve", 999999u), backend) == "denied");
    assert(controller.HandleCommand(MakePeerCmd("peer.approve", 0u), backend) == "denied");
    assert(controller.HandleCommand(MakePeerCmd("audio.mute", 0u), backend) == "denied");
    assert(controller.HandleCommand(MakePeerCmd("peer.", 0u), backend) == "denied");

    // 2. Global ops (must use value == 0)
    assert(controller.HandleCommand(MakePeerCmd("peer.scan", 0u), backend) == "ok");
    assert(controller.HandleCommand(MakePeerCmd("peer.manual", 0u, "fe80::1%eth0"), backend) == "ok");
    assert(backend.lastArg == "fe80::1%eth0");
    assert(controller.HandleCommand(MakePeerCmd("peer.network", 0u), backend) == "ok");
    assert(controller.HandleCommand(MakePeerCmd("peer.clear", 0u), backend) == "ok");
    assert(controller.HandleCommand(MakePeerCmd("peer.network", 123u), backend) == "denied");
    assert(backend.calls.size() == 4u);
    assert(backend.calls[2] == "network");

    // 3. Full snapshot action whitelist checks
    const auto state = controller.BuildState(MakeFullSnapshot(), ids);
    const auto* active = FindByStableKey(state.active, "active/mac-owner");
    const auto* pending = FindByStableKey(state.pending, "trust/win-guest/1700000123456");
    const auto* trustedOther = FindByStableKey(state.trusted, "slot/win-office");
    const auto* trustedCurrent = FindByStableKey(state.trusted, "slot/mac-owner");
    const auto* nearby = FindByStableKey(state.nearby, "host/mac-mini");
    const auto* relayPull = FindByStableKey(state.relay, "relay/mac-ownerDISP-1");
    const auto* relayPush = FindByStableKey(state.relay, "relay/mac-ownerDISP-2");
    const auto* kvmCross = FindByStableKey(state.keyboard, "cross");
    const auto* kvmCursor = FindByStableKey(state.keyboard, "cursor");
    const auto* kvmShortcut = FindByStableKey(state.keyboard, "shortcut");
    const auto* kvmFollow = FindByStableKey(state.keyboard, "follow");
    const auto* kvmMapping = FindByStableKey(state.keyboard, "mapping");
    const auto* kvmPerm = FindByStableKey(state.keyboard, "permission");
    const auto* shareSync = FindByStableKey(state.sharing, "sync");
    const auto* shareArmed = FindByStableKey(state.sharing, "index/tok-99");
    const auto* dirRow = FindByStableKey(state.directory, "directory");
    const auto* clip0 = FindByStableKey(state.clipboard, "clip:501");
    const auto* trActive = FindByStableKey(state.transfers, "file/act-1");
    const auto* trPaused = FindByStableKey(state.transfers, "file/act-2");
    const auto* trDoneRecv = FindByStableKey(state.transfers, "file/fin-0");
    const auto* trDoneSend = FindByStableKey(state.transfers, "file/fin-1");
    const auto* trFailed = FindByStableKey(state.transfers, "file/fin-2");
    assert(active && pending && trustedOther && trustedCurrent && nearby && relayPull && relayPush);
    assert(kvmCross && kvmCursor && kvmShortcut && kvmFollow && kvmMapping && kvmPerm);
    assert(shareSync && shareArmed && dirRow && clip0 && trActive && trPaused && trDoneRecv && trDoneSend && trFailed);

    // Disallowed ops on wrong entries
    assert(controller.HandleCommand(MakePeerCmd("peer.reconnect", active->id), backend) == "denied");
    assert(controller.HandleCommand(MakePeerCmd("peer.resumeSlot", trustedCurrent->id), backend) == "denied");
    assert(controller.HandleCommand(MakePeerCmd("peer.push", relayPull->id), backend) == "denied");
    assert(controller.HandleCommand(MakePeerCmd("peer.pull", relayPush->id), backend) == "denied");
    assert(controller.HandleCommand(MakePeerCmd("peer.cross", kvmMapping->id), backend) == "denied");
    assert(controller.HandleCommand(MakePeerCmd("peer.permission", kvmPerm->id), backend) == "denied"); // connected & up-to-date
    assert(controller.HandleCommand(MakePeerCmd("peer.reveal", trDoneSend->id), backend) == "denied");
    assert(controller.HandleCommand(MakePeerCmd("peer.reveal", trFailed->id), backend) == "denied");
    assert(controller.HandleCommand(MakePeerCmd("peer.reveal", trActive->id), backend) == "denied");
    assert(controller.HandleCommand(MakePeerCmd("peer.resume", trActive->id), backend) == "denied");
    assert(controller.HandleCommand(MakePeerCmd("peer.pause", trPaused->id), backend) == "denied");
    assert(controller.HandleCommand(MakePeerCmd("peer.copy", trDoneRecv->id), backend) == "denied");

    // Allowed ops dispatch with exact targets
    assert(controller.HandleCommand(MakePeerCmd("peer.disconnect", active->id), backend) == "ok");
    assert(controller.HandleCommand(MakePeerCmd("peer.approve", pending->id), backend) == "ok");
    assert(backend.lastArg == "win-guest");
    assert(controller.HandleCommand(MakePeerCmd("peer.reject", pending->id), backend) == "ok");
    assert(controller.HandleCommand(MakePeerCmd("peer.resumeSlot", trustedOther->id), backend) == "ok");
    assert(backend.lastArg == "win-office");
    assert(controller.HandleCommand(MakePeerCmd("peer.forget", trustedCurrent->id), backend) == "ok");
    assert(backend.lastArg == "mac-owner");
    assert(controller.HandleCommand(MakePeerCmd("peer.connect", nearby->id), backend) == "ok");
    assert(backend.lastArg == "mac-mini");
    assert(controller.HandleCommand(MakePeerCmd("peer.pull", relayPull->id), backend) == "ok");
    assert(backend.lastArg == "DISP-1");
    assert(controller.HandleCommand(MakePeerCmd("peer.push", relayPush->id), backend) == "ok");
    assert(backend.lastArg == "DISP-2");
    assert(controller.HandleCommand(MakePeerCmd("peer.cross", kvmCross->id), backend) == "ok");
    assert(controller.HandleCommand(MakePeerCmd("peer.lock", kvmCursor->id), backend) == "ok");
    assert(controller.HandleCommand(MakePeerCmd("peer.reclaim", kvmCursor->id), backend) == "ok");
    assert(controller.HandleCommand(MakePeerCmd("peer.resetKey", kvmShortcut->id), backend) == "ok");
    assert(controller.HandleCommand(MakePeerCmd("peer.record", kvmShortcut->id, "3:75"), backend) == "ok");
    assert(backend.lastArg == "3:75");
    assert(controller.HandleCommand(MakePeerCmd("peer.follow", kvmFollow->id), backend) == "ok");
    assert(controller.HandleCommand(MakePeerCmd("peer.check", kvmPerm->id), backend) == "ok");
    assert(controller.HandleCommand(MakePeerCmd("peer.sync", shareSync->id), backend) == "ok");
    assert(controller.HandleCommand(MakePeerCmd("peer.paste", shareArmed->id), backend) == "ok");
    assert(controller.HandleCommand(MakePeerCmd("peer.discard", shareArmed->id), backend) == "ok");
    assert(controller.HandleCommand(MakePeerCmd("peer.open", dirRow->id), backend) == "ok");
    assert(controller.HandleCommand(MakePeerCmd("peer.choose", dirRow->id, R"(D:\Recv)"), backend) == "ok");
    assert(backend.lastArg == R"(D:\Recv)");
    assert(controller.HandleCommand(MakePeerCmd("peer.copy", clip0->id), backend) == "ok");
    assert(backend.lastHistoryId == 501u);
    backend.copyResult = false;
    assert(controller.HandleCommand(MakePeerCmd("peer.copy", clip0->id), backend) == "denied");
    backend.copyResult = true;
    assert(controller.HandleCommand(MakePeerCmd("peer.pause", trActive->id), backend) == "ok");
    assert(backend.lastArg == "act-1");
    assert(controller.HandleCommand(MakePeerCmd("peer.resume", trPaused->id), backend) == "ok");
    assert(backend.lastArg == "act-2");
    assert(controller.HandleCommand(MakePeerCmd("peer.cancel", trActive->id), backend) == "ok");
    assert(controller.HandleCommand(MakePeerCmd("peer.dismiss", trDoneRecv->id), backend) == "ok");
    assert(controller.HandleCommand(MakePeerCmd("peer.reveal", trDoneRecv->id), backend) == "ok");
    assert(backend.lastArg == "fin-0");

    // 4. K06 peer.permission allowed when service needs update or is not connected; stale pending denied after rebuild
    auto updSnap = MakeFullSnapshot();
    updSnap.pendingTrust = std::nullopt;
    updSnap.kvm.serviceUpdateState = 2;
    updSnap.kvm.recordingHotkey = true;
    updSnap.kvm.cursorLockedOnPeer = true;
    const auto updState = controller.BuildState(updSnap, ids);
    assert(controller.HandleCommand(MakePeerCmd("peer.approve", pending->id), backend) == "denied");
    const auto* permUpd = FindByStableKey(updState.keyboard, "permission");
    const auto* shortcutRec = FindByStableKey(updState.keyboard, "shortcut");
    const auto* cursorLocked = FindByStableKey(updState.keyboard, "cursor");
    assert(permUpd && shortcutRec && cursorLocked);
    assert(controller.HandleCommand(MakePeerCmd("peer.permission", permUpd->id), backend) == "ok");
    assert(controller.HandleCommand(MakePeerCmd("peer.stopKey", shortcutRec->id), backend) == "ok");
    assert(controller.HandleCommand(MakePeerCmd("peer.unlock", cursorLocked->id), backend) == "ok");

    // 5. Integration through DisplayBridge -> returns "ok" cleanly (P0-4 parity with Mac)!
    DisplayBridge displayBridge;
    SnapshotBuildInput dispIn{};
    dispIn.session = 42u;
    dispIn.physicalDisplayCount = 1;
    displayBridge.UpdateState(dispIn);
    DisplayHostAdapter adapter(controller, backend);
    JsonWriter cmdW;
    cmdW.BeginObject();
    cmdW.KeyUint("version", 1u);
    cmdW.KeyUint("session", 42u);
    cmdW.KeyUint("generation", displayBridge.Generation());
    cmdW.KeyUint("key", 0u);
    cmdW.KeyUint("request", 1u);
    cmdW.KeyString("op", "peer.copy");
    cmdW.KeyUint("value", clip0->id);
    cmdW.EndObject();
    const auto res = displayBridge.HandleCommandJson(cmdW.Take(), adapter, 42u);
    assert(res.status == "ok" && res.ack == 1u);
    assert(backend.lastHistoryId == 501u);
}

} // namespace

int main()
{
    TestFullTenListProjectionAndParity();
    TestCrossSwitchTracksCursorLockAndSessionStop();
    TestPeerMouseSpeed();
    TestK06InputServiceAndKvmVariantsAndCaps();
    TestInputServiceUpgradeAcrossPages();
    TestOrderedTrimmingInSnapshotSerializer();
    TestSharedHistoryAndPeerIdentity();
    TestStrictActionAllowlistAndBackendDispatch();
    std::printf("test_wave2_collaboration: all 8 suites passed\n");
    return 0;
}
