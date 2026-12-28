#include "bridge_arrangement.hpp"
#include "bridge_audio.hpp"
#include "bridge_collaboration.hpp"
#include "bridge_displays.hpp"
#include "bridge_preferences.hpp"
#include "ipc_protocol.hpp"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace
{

using namespace MiDisplay::GpuiIpc;

// Minimal strict RFC 8259 JSON syntax validator to guarantee no snapshot is ever truncated or malformed.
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
        while (pos_ < s_.size() && (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\r' || s_[pos_] == '\n'))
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
        ++pos_; // '['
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
        ++pos_; // '{'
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

std::string MakeCmd(
    uint32_t version,
    uint64_t session,
    uint32_t generation,
    uint32_t key,
    uint64_t request,
    std::string_view op,
    uint32_t value)
{
    JsonWriter w;
    w.BeginObject();
    w.KeyUint("version", version);
    w.KeyUint("session", session);
    w.KeyUint("generation", generation);
    w.KeyUint("key", key);
    w.KeyUint("request", request);
    w.KeyString("op", op);
    w.KeyUint("value", value);
    w.EndObject();
    return w.Take();
}

struct MockHostBackend final : IHostBackend
{
    int lastSelectSlot{ -1 };
    int lastBrightSlot{ -1 };
    int lastBrightValue{ -1 };
    int lastBuiltinBright{ -1 };
    int lastInputSlot{ -1 };
    bool lastInputSmart{ false };
    uint32_t lastInputCode{ 0u };
    int lastPowerSlot{ -1 };
    bool lastPowerOn{ false };
    int refreshCount{ 0 };
    int wakeAllCount{ 0 };
    std::vector<std::string> moduleDispatches;

    bool SelectDisplay(int monitorSlot) override
    {
        lastSelectSlot = monitorSlot;
        return true;
    }
    bool SetBrightness(int monitorSlot, int value) override
    {
        lastBrightSlot = monitorSlot;
        lastBrightValue = value;
        return true;
    }
    bool SetBuiltinBrightness(int value) override
    {
        lastBuiltinBright = value;
        return true;
    }
    bool SwitchInput(int monitorSlot, bool isSmart, uint32_t portCode) override
    {
        lastInputSlot = monitorSlot;
        lastInputSmart = isSmart;
        lastInputCode = portCode;
        return true;
    }
    bool SetDisplayPower(int monitorSlot, bool powerOn) override
    {
        lastPowerSlot = monitorSlot;
        lastPowerOn = powerOn;
        return true;
    }
    bool RefreshDisplays() override
    {
        ++refreshCount;
        return true;
    }
    bool WakeAllDisplays() override
    {
        ++wakeAllCount;
        return true;
    }
    bool DispatchArrangementCommand(const CommandJson& cmd) override
    {
        moduleDispatches.push_back(cmd.op);
        return true;
    }
    bool DispatchCollaborationCommand(const CommandJson& cmd) override
    {
        moduleDispatches.push_back(cmd.op);
        return true;
    }
    bool DispatchAudioCommand(const CommandJson& cmd) override
    {
        moduleDispatches.push_back(cmd.op);
        return true;
    }
    bool DispatchPreferencesCommand(const CommandJson& cmd) override
    {
        moduleDispatches.push_back(cmd.op);
        return true;
    }
};

SnapshotBuildInput MakeTwoMonitorAndBuiltinInput(uint64_t session)
{
    SnapshotBuildInput in{};
    in.session = session;
    in.selectedSlot = 0;
    in.physicalDisplayCount = 2;

    DisplayDto d0{};
    d0.stableId = "smart-0:DISP-A";
    d0.slotIndex = 0;
    d0.monitorId = "smart-0";
    d0.name = "MiDisplay \"Pro\" 4K\nStudio";
    d0.builtin = false;
    d0.width = 3840;
    d0.height = 2160;
    d0.hz = 160;
    d0.mmW = 600;
    d0.mmH = 338;
    d0.channel = "智能背光";
    d0.light = 65;
    d0.off = false;
    d0.canOff = true;
    d0.input = 29u;
    d0.writable = true;
    d0.online = true;
    d0.isSmart = true;
    d0.ports = {
        PortDto{ 29u, "DP", 0 },
        PortDto{ 23u, "HDMI 1", 1 },
    };
    d0.detail.smart = true;
    d0.detail.connected = true;
    in.displays.push_back(d0);

    DisplayDto d1{};
    d1.stableId = "ddc-1:DISP-B";
    d1.slotIndex = 1;
    d1.monitorId = "ddc-1";
    d1.name = "Secondary DDC";
    d1.builtin = false;
    d1.width = 2560;
    d1.height = 1440;
    d1.hz = 120;
    d1.mmW = 597;
    d1.mmH = 336;
    d1.channel = "DDC/CI";
    d1.light = -1;
    d1.off = false;
    d1.canOff = false; // Simulate last-screen protection on this slot
    d1.input = 0u;
    d1.writable = false;
    d1.online = false; // Offline display
    d1.isSmart = false;
    d1.detail.ddc = true;
    d1.detail.connected = false;
    in.displays.push_back(d1);

    DisplayDto builtin{};
    builtin.stableId = "builtin";
    builtin.slotIndex = -1;
    builtin.name = "Built-in Panel";
    builtin.builtin = true;
    builtin.width = 2560;
    builtin.height = 1600;
    builtin.hz = 120;
    builtin.mmW = 345;
    builtin.mmH = 215;
    builtin.channel = "内置亮度";
    builtin.light = 80;
    builtin.off = false;
    builtin.canOff = false;
    builtin.online = true;
    in.displays.push_back(builtin);

    return in;
}

void TestCommandJsonParsingAndSecurity()
{
    // 1. Valid command with whitespace & escapes
    auto ok = ParseCommandJson(
        " { \"version\": 1, \"session\": 987654, \"generation\": 3, "
        "\"key\": 2, \"request\": 42, \"op\": \"light\", \"value\": 85 } ");
    assert(ok.has_value());
    assert(ok->version == 1u);
    assert(ok->session == 987654u);
    assert(ok->generation == 3u);
    assert(ok->key == 2u);
    assert(ok->request == 42u);
    assert(ok->op == "light");
    assert(ok->value == 85u);

    // Unicode escape in op
    auto escOk = ParseCommandJson(
        R"({"version":1,"session":1,"generation":1,"key":0,"request":1,"op":"all\u0021","value":0})");
    assert(escOk.has_value());
    assert(escOk->op == "all!");

    // 2. Empty and > 4096 bytes rejected
    assert(!ParseCommandJson("").has_value());
    std::string huge(kMaxGpuiCommandJsonBytes + 1u, ' ');
    assert(!ParseCommandJson(huge).has_value());

    // 3. Malformed / smuggling / overflow / missing / trailing garbage rejected
    const char* badPayloads[] = {
        "{}",
        "[]",
        "not json",
        // Missing required key "value"
        R"({"version":1,"session":1,"generation":1,"key":1,"request":1,"op":"light"})",
        // Duplicate key
        R"({"version":1,"version":1,"session":1,"generation":1,"key":1,"request":1,"op":"light","value":10})",
        // Unknown key
        R"({"version":1,"session":1,"generation":1,"key":1,"request":1,"op":"light","value":10,"extra":1})",
        // Trailing garbage
        R"({"version":1,"session":1,"generation":1,"key":1,"request":1,"op":"light","value":10} trailing)",
        // Negative value for unsigned field
        R"({"version":1,"session":1,"generation":1,"key":1,"request":1,"op":"light","value":-1})",
        // Float value for unsigned field
        R"({"version":1,"session":1,"generation":1,"key":1,"request":1,"op":"light","value":1.5})",
        // Leading zero
        R"({"version":1,"session":1,"generation":1,"key":1,"request":1,"op":"light","value":01})",
        // uint32 overflow on value (4294967296)
        R"({"version":1,"session":1,"generation":1,"key":1,"request":1,"op":"light","value":4294967296})",
        // uint64 overflow on request (18446744073709551616)
        R"({"version":1,"session":1,"generation":1,"key":1,"request":18446744073709551616,"op":"light","value":1})",
        // Unknown escape sequence
        R"({"version":1,"session":1,"generation":1,"key":1,"request":1,"op":"bad\xescape","value":1})",
        // Unescaped control char
        "{\"version\":1,\"session\":1,\"generation\":1,\"key\":1,\"request\":1,\"op\":\"bad\nline\",\"value\":1}",
        // Empty op
        R"({"version":1,"session":1,"generation":1,"key":1,"request":1,"op":"","value":1})",
        // Broken UTF-16 surrogate escape
        R"({"version":1,"session":1,"generation":1,"key":1,"request":1,"op":"\uD800","value":1})",
        // Wrong type for value
        R"({"version":1,"session":1,"generation":1,"key":1,"request":1,"op":"light","value":"50"})",
    };
    for (const char* bad : badPayloads)
    {
        assert(!ParseCommandJson(bad).has_value());
    }
}

void TestJsonWriterEscapingAndUtf8()
{
    JsonWriter w;
    w.BeginObject();
    w.KeyString("ctrl", std::string("a\"b\\c\b\f\n\r\t") + std::string(1, '\x07'));
    // Valid 3-byte UTF-8 ("屏幕") + invalid lone continuation byte 0xFF
    std::string mixed = "屏幕";
    mixed.push_back(static_cast<char>(0xFF));
    w.KeyString("utf8", mixed);
    w.EndObject();
    const std::string out = w.Take();
    assert(IsValidJson(out));
    assert(out.find(R"(\u0007)") != std::string::npos);
    assert(out.find("屏幕\xEF\xBF\xBD") != std::string::npos);
}

void TestStableIdTableInvariants()
{
    StableIdTable table;
    assert(table.Intern("") == 0u);
    assert(table.Size() == 0u);

    uint32_t const idA = table.Intern("display:A");
    uint32_t const idB = table.Intern("display:B");
    assert(idA != 0u && idB != 0u && idA != idB);
    assert(table.Intern("display:A") == idA);
    assert(table.FindId("display:B") == idB);
    assert(table.FindId("missing") == 0u);
    assert(table.FindKey(idA) == std::optional<std::string_view>("display:A"));
    assert(!table.FindKey(0u).has_value());
    assert(!table.FindKey(999u).has_value());
}

void TestG3EndToEndCommandsReplayProtectionAndAck()
{
    constexpr uint64_t kSession = 12345u;
    DisplayBridge bridge;
    MockHostBackend backend;

    auto input = MakeTwoMonitorAndBuiltinInput(kSession);
    bridge.UpdateState(input);
    const uint32_t gen1 = bridge.Generation();
    assert(gen1 == 1u);
    assert(bridge.Displays().size() == 3u);

    const uint32_t keySmart = bridge.Displays()[0].key;
    const uint32_t keyOffline = bridge.Displays()[1].key;
    const uint32_t keyBuiltin = bridge.Displays()[2].key;
    assert(keySmart != 0u && keyOffline != 0u && keyBuiltin != 0u);
    assert(keySmart != keyOffline && keyOffline != keyBuiltin && keySmart != keyBuiltin);

    // Re-updating with same topology keeps generation and keys identical.
    bridge.UpdateState(input);
    assert(bridge.Generation() == gen1);
    assert(bridge.Displays()[0].key == keySmart);

    // Emitted snapshot must be valid JSON and within 128 KiB.
    auto snap0 = bridge.BuildSnapshotJson();
    assert(snap0.has_value());
    assert(snap0->size() <= kMaxGpuiSnapshotJsonBytes);
    assert(IsValidJson(*snap0));

    // Wrong session -> denied, does not pollute pendingAck or lastRequestId
    auto rBadSession = bridge.HandleCommandJson(
        MakeCmd(1, kSession + 1u, gen1, keySmart, 1, "select", 0), backend, kSession);
    assert(rBadSession.status == "denied" && rBadSession.ack == 0u);
    assert(bridge.LastRequestId() == 0u);

    // Wrong version -> denied
    auto rBadVer = bridge.HandleCommandJson(
        MakeCmd(2, kSession, gen1, keySmart, 1, "select", 0), backend, kSession);
    assert(rBadVer.status == "denied" && rBadVer.ack == 0u);

    // 1) select
    auto r1 = bridge.HandleCommandJson(
        MakeCmd(1, kSession, gen1, keySmart, 1, "select", 0), backend, kSession);
    assert(r1.status == "ok" && r1.ack == 1u);
    assert(backend.lastSelectSlot == 0);

    // Replay of request=1 must be rejected!
    auto rReplay = bridge.HandleCommandJson(
        MakeCmd(1, kSession, gen1, keySmart, 1, "select", 0), backend, kSession);
    assert(rReplay.status == "denied");

    // 2) light (external + builtin + out-of-range + offline)
    auto r2 = bridge.HandleCommandJson(
        MakeCmd(1, kSession, gen1, keySmart, 2, "light", 77), backend, kSession);
    assert(r2.status == "ok" && r2.ack == 2u);
    assert(backend.lastBrightSlot == 0 && backend.lastBrightValue == 77);

    auto r3 = bridge.HandleCommandJson(
        MakeCmd(1, kSession, gen1, keyBuiltin, 3, "light", 55), backend, kSession);
    assert(r3.status == "ok" && r3.ack == 3u);
    assert(backend.lastBuiltinBright == 55);

    auto rBadLight = bridge.HandleCommandJson(
        MakeCmd(1, kSession, gen1, keySmart, 4, "light", 101), backend, kSession);
    assert(rBadLight.status == "denied" && rBadLight.ack == 4u);

    auto rOfflineLight = bridge.HandleCommandJson(
        MakeCmd(1, kSession, gen1, keyOffline, 5, "light", 50), backend, kSession);
    assert(rOfflineLight.status == "denied" && rOfflineLight.ack == 5u);

    // 3) input (valid port + invalid port + offline)
    auto r6 = bridge.HandleCommandJson(
        MakeCmd(1, kSession, gen1, keySmart, 6, "input", 23), backend, kSession);
    assert(r6.status == "ok" && r6.ack == 6u);
    assert(backend.lastInputSlot == 0 && backend.lastInputSmart && backend.lastInputCode == 23u);

    auto rBadPort = bridge.HandleCommandJson(
        MakeCmd(1, kSession, gen1, keySmart, 7, "input", 999), backend, kSession);
    assert(rBadPort.status == "denied" && rBadPort.ack == 7u);

    // 4) power: last-screen protection -> "protected", allowed soft off -> "ok"
    auto rProtected = bridge.HandleCommandJson(
        MakeCmd(1, kSession, gen1, keyOffline, 8, "power", 0), backend, kSession);
    assert(rProtected.status == "protected" && rProtected.ack == 8u);
    auto snapProtected = bridge.BuildSnapshotJson();
    assert(snapProtected.has_value() && IsValidJson(*snapProtected));
    assert(snapProtected->find(R"("ack":8,"result":"protected")") != std::string::npos);

    auto rPowerOff = bridge.HandleCommandJson(
        MakeCmd(1, kSession, gen1, keySmart, 9, "power", 0), backend, kSession);
    assert(rPowerOff.status == "ok" && rPowerOff.ack == 9u);
    assert(backend.lastPowerSlot == 0 && !backend.lastPowerOn);

    // 5) refresh & 6) all
    auto rRefresh = bridge.HandleCommandJson(
        MakeCmd(1, kSession, gen1, 0, 10, "refresh", 0), backend, kSession);
    assert(rRefresh.status == "refresh" && rRefresh.ack == 10u && backend.refreshCount == 1);

    auto rAll = bridge.HandleCommandJson(
        MakeCmd(1, kSession, gen1, 0, 11, "all", 0), backend, kSession);
    assert(rAll.status == "ok" && rAll.ack == 11u && backend.wakeAllCount == 1);

    // Next snapshot carries ack=11, result="ok"
    auto snapAck = bridge.BuildSnapshotJson();
    assert(snapAck.has_value() && IsValidJson(*snapAck));
    assert(snapAck->find(R"("ack":11,"result":"ok")") != std::string::npos);
    bridge.ClearPendingAck();
    assert(bridge.PendingAck() == 0u);

    // Per-key replay watermark (P0-1): cross-key out-of-order requests from 45ms queues succeed,
    // while same-key stale/duplicate requests are rejected.
    auto rKeyBHigh = bridge.HandleCommandJson(
        MakeCmd(1, kSession, gen1, keyBuiltin, 50, "light", 60), backend, kSession);
    assert(rKeyBHigh.status == "ok" && rKeyBHigh.ack == 50u);
    assert(bridge.LastRequestId() == 50u);
    assert(bridge.LastRequestIdForKey(keyBuiltin) == 50u);

    auto rKeyALower = bridge.HandleCommandJson(
        MakeCmd(1, kSession, gen1, keySmart, 20, "light", 44), backend, kSession);
    assert(rKeyALower.status == "ok" && rKeyALower.ack == 20u);
    assert(backend.lastBrightSlot == 0 && backend.lastBrightValue == 44);
    assert(bridge.LastRequestId() == 50u);
    assert(bridge.LastRequestIdForKey(keySmart) == 20u);

    auto rKeyAReplay = bridge.HandleCommandJson(
        MakeCmd(1, kSession, gen1, keySmart, 20, "light", 11), backend, kSession);
    assert(rKeyAReplay.status == "denied" && rKeyAReplay.ack == 20u);
    auto rKeyAOld = bridge.HandleCommandJson(
        MakeCmd(1, kSession, gen1, keySmart, 19, "light", 12), backend, kSession);
    assert(rKeyAOld.status == "denied" && rKeyAOld.ack == 19u);
    auto rKeyBReplay = bridge.HandleCommandJson(
        MakeCmd(1, kSession, gen1, keyBuiltin, 50, "light", 13), backend, kSession);
    assert(rKeyBReplay.status == "denied" && rKeyBReplay.ack == 50u);
    auto rKeyANext = bridge.HandleCommandJson(
        MakeCmd(1, kSession, gen1, keySmart, 21, "light", 52), backend, kSession);
    assert(rKeyANext.status == "ok" && rKeyANext.ack == 21u);
    assert(bridge.LastRequestIdForKey(keySmart) == 21u);

    // Topology change bumps generation -> old generation command returns "stale"
    input.displays.pop_back(); // remove builtin
    bridge.UpdateState(input);
    assert(bridge.Generation() == gen1 + 1u);
    auto rStale = bridge.HandleCommandJson(
        MakeCmd(1, kSession, gen1, keySmart, 22, "light", 30), backend, kSession);
    assert(rStale.status == "stale" && rStale.ack == 22u);
    auto snapStale = bridge.BuildSnapshotJson();
    assert(snapStale.has_value() && IsValidJson(*snapStale));
    assert(snapStale->find(R"("ack":22,"result":"stale")") != std::string::npos);

    // P2-1: stale refresh with key==0 and fresh request (12 > key0's 11, even though keySmart is at 22)
    // still executes and returns "refresh"
    const int refreshBefore = backend.refreshCount;
    auto rStaleRefresh = bridge.HandleCommandJson(
        MakeCmd(1, kSession, gen1, 0, 12, "refresh", 0), backend, kSession);
    assert(rStaleRefresh.status == "refresh" && rStaleRefresh.ack == 12u);
    assert(backend.refreshCount == refreshBefore + 1);
    auto rStaleRefreshReplay = bridge.HandleCommandJson(
        MakeCmd(1, kSession, gen1, 0, 12, "refresh", 0), backend, kSession);
    assert(rStaleRefreshReplay.status == "denied");
    assert(backend.refreshCount == refreshBefore + 1);
    auto rStaleRefreshNonZeroKey = bridge.HandleCommandJson(
        MakeCmd(1, kSession, gen1, keySmart, 23, "refresh", 0), backend, kSession);
    assert(rStaleRefreshNonZeroKey.status == "stale" && rStaleRefreshNonZeroKey.ack == 23u);
    assert(backend.refreshCount == refreshBefore + 1);

    // P1-4: sessions above UINT32_MAX must be rejected by envelope validator and serializer
    constexpr uint64_t kOverU32Session = 0x1'0000'0000ULL;
    CommandJson overSessionCmd{ 1u, kOverU32Session, bridge.Generation(), 0u, 1u, "refresh", 0u, {}, {} };
    assert(ValidateCommandEnvelope(overSessionCmd, kOverU32Session, bridge.Generation(), 0u).status ==
           EnvelopeStatus::Denied);
    assert(!SnapshotSerializer::Serialize(kOverU32Session, 1u, bridge.Displays(), false, 0u, "ok").has_value());

    // Verify SecureWipeString clears sensitive buffer in place.
    std::string secretToken = "ble-secret-token-value";
    SecureWipeString(secretToken);
    for (char ch : secretToken)
    {
        assert(ch == '\0');
    }

    // Session restart resets replay window so request=1 works again.
    bridge.ResetSessionReplayWindow();
    assert(bridge.LastRequestId() == 0u);
    assert(bridge.LastRequestIdForKey(keySmart) == 0u);
    assert(bridge.LastRequestIdForKey(keyBuiltin) == 0u);
    auto rAfterReset = bridge.HandleCommandJson(
        MakeCmd(1, kSession, bridge.Generation(), 0, 1, "refresh", 0), backend, kSession);
    assert(rAfterReset.status == "refresh" && rAfterReset.ack == 1u);
}

void TestOverflowGracefulTrimmingAndHardCap()
{
    constexpr uint64_t kSession = 777u;
    DisplayBridge bridge;
    bridge.UpdateState(MakeTwoMonitorAndBuiltinInput(kSession));

    CollaborationBridge collabBridge;
    CollaborationStateDto collab{};
    collab.status = "Connected";

    // Active transfer (must survive trim level 1)
    PeerEntryDto activeTransfer{};
    activeTransfer.id = 9001u;
    activeTransfer.title = "Active-ISO.bin";
    activeTransfer.detail = "45% · 120 MB/s";
    activeTransfer.progress = 45;
    activeTransfer.isActiveTransfer = true;
    activeTransfer.actions = { "pause", "cancel" };
    collab.transfers.push_back(activeTransfer);

    // Large inactive transfer history (~90 KiB) pushing total over 128 KiB
    const std::string bigBlob(5000u, 'T');
    for (int i = 0; i < 20; ++i)
    {
        PeerEntryDto done{};
        done.id = 9100u + static_cast<uint32_t>(i);
        done.title = "Done-" + std::to_string(i);
        done.detail = bigBlob;
        done.isActiveTransfer = false;
        done.actions = { "reveal", "dismiss" };
        collab.transfers.push_back(std::move(done));
    }

    // Large clipboard history (~60 KiB) so trimming transfers alone (~62 KiB) keeps it under 128 KiB,
    // or if clipboard is bigger it trims clipboard too!
    const std::string clipBlob(5000u, 'C');
    for (int i = 0; i < 12; ++i)
    {
        PeerEntryDto clip{};
        clip.id = 8100u + static_cast<uint32_t>(i);
        clip.title = "Clip-" + std::to_string(i);
        clip.detail = clipBlob;
        clip.actions = { "copy" };
        collab.clipboard.push_back(std::move(clip));
    }

    SnapshotSections sections{};
    sections.collaboration = collabBridge.BindSection(collab);

    // Case 1: Full > 128 KiB, level 1 trims inactive transfers -> fits under 128 KiB with overflow=true
    auto trimmed1 = bridge.BuildSnapshotJson(sections);
    assert(trimmed1.has_value());
    assert(trimmed1->size() <= kMaxGpuiSnapshotJsonBytes);
    assert(IsValidJson(*trimmed1));
    assert(trimmed1->find(R"("overflow":true)") != std::string::npos);
    assert(trimmed1->find("Active-ISO.bin") != std::string::npos);
    assert(trimmed1->find("Done-0") == std::string::npos);
    assert(trimmed1->find("Clip-0") != std::string::npos);

    // Case 2: Make clipboard history itself > 130 KiB so level 2 also trims clipboard -> still valid JSON!
    for (int i = 0; i < 20; ++i)
    {
        PeerEntryDto clip{};
        clip.id = 8200u + static_cast<uint32_t>(i);
        clip.title = "ClipExtra-" + std::to_string(i);
        clip.detail = clipBlob;
        collab.clipboard.push_back(std::move(clip));
    }
    auto trimmed2 = bridge.BuildSnapshotJson(sections);
    assert(trimmed2.has_value());
    assert(trimmed2->size() <= kMaxGpuiSnapshotJsonBytes);
    assert(IsValidJson(*trimmed2));
    assert(trimmed2->find(R"("overflow":true)") != std::string::npos);
    assert(trimmed2->find("Active-ISO.bin") != std::string::npos);
    assert(trimmed2->find("Clip-0") == std::string::npos);

    // Case 3: Un-trimmable core payload > 128 KiB -> must return std::nullopt (NEVER half-JSON!)
    collab.status = std::string(kMaxGpuiSnapshotJsonBytes + 1024u, 'X');
    auto rejected = bridge.BuildSnapshotJson(sections);
    assert(!rejected.has_value());
}

void TestModularBridgesAudioHostInvariantAndTrayAdapter()
{
    // 1) Audio host-slot invariant: hosts[0] = Windows (bit 1), hosts[1] = Mac (bit 2)
    static_assert(kWindowsHostIndex == 0u);
    static_assert(kMacHostIndex == 1u);
    static_assert(kWindowsHostBit == 1u);
    static_assert(kMacHostBit == 2u);

    AudioStateDto audio{};
    AudioTrackDto winHost{};
    winHost.id = 1u;
    winHost.name = "Windows";
    winHost.icon = "win";
    winHost.volume = 100u;
    winHost.bits = kWindowsHostBit;

    AudioTrackDto macHost{};
    macHost.id = 2u;
    macHost.name = "Mac";
    macHost.icon = "mac";
    macHost.volume = 90u;
    macHost.bits = kMacHostBit;

    audio.hosts[kWindowsHostIndex] = winHost;
    audio.hosts[kMacHostIndex] = macHost;

    AudioTrackDto outTrack{};
    outTrack.id = 10u;
    outTrack.name = "Monitor Speakers";
    outTrack.icon = "speaker";
    outTrack.volume = 60u;
    outTrack.bits = kWindowsHostBit | kMacHostBit;
    outTrack.active = true;
    audio.outputs.push_back(outTrack);

    AudioTrackDto inTrack{};
    inTrack.id = 20u;
    inTrack.name = "USB Mic";
    inTrack.icon = "mic";
    inTrack.volume = 75u;
    inTrack.bits = kMacHostBit;
    inTrack.active = true;
    audio.inputs.push_back(inTrack);

    audio.master.id = 0u;
    audio.master.name = "Master";
    audio.master.volume = 60u;
    audio.sync = AudioSyncTelemetryDto{
        "rustSyncV3", "sync", "opus", true, true, 420, -110, "ok:+12.4ms"
    };

    assert(ValidateAudioTrackUniqueness(audio));
    // Duplicate Track.id must fail validation!
    AudioStateDto badAudio = audio;
    badAudio.inputs.push_back(outTrack);
    assert(!ValidateAudioTrackUniqueness(badAudio));
    // Zero Track.id must fail validation!
    AudioStateDto zeroIdAudio = audio;
    zeroIdAudio.outputs[0].id = 0u;
    assert(!ValidateAudioTrackUniqueness(zeroIdAudio));

    // 2) Arrangement, Collaboration, Preferences bridges & combined snapshot
    ArrangementStateDto layout{};
    layout.tiles.push_back(LayoutTileDto{ 1u, "win-1", "Main", 0u, 0, 0, 600, 338 });
    layout.tiles.push_back(LayoutTileDto{ 2u, "mac-1", "MacBook", 1u, 600, 0, 345, 215 });
    layout.warp = true;
    layout.available = true;
    auto delta = UnpackLayoutMoveDelta((static_cast<uint32_t>(static_cast<uint16_t>(int16_t(-42))) << 16) |
                                       static_cast<uint16_t>(int16_t(17)));
    assert(delta.first == -42 && delta.second == 17);

    CollaborationStateDto collab{};
    collab.status = "Ready";

    PreferencesStateDto prefs{};
    prefs.version = "2.1.0";
    prefs.network = "已放行";
    prefs.brightnessUpKey = "Ctrl+Alt+Up";
    prefs.brightnessDownKey = "Ctrl+Alt+Down";
    prefs.engine = EngineDiagnosticsDto{
        "1.0 (0x00010000)", "rustSyncV3", "rustCoreV3", "rustCoreV3", "v3-blake3-lz4", 1000u, 350
    };

    DisplayBridge displayBridge;
    ArrangementBridge arrangementBridge;
    CollaborationBridge collaborationBridge;
    AudioBridge audioBridge;
    PreferencesBridge preferencesBridge;

    // 3) TrayProtocol::Snapshot -> SnapshotBuildInput pure C++20 adapter
    TrayProtocol::Snapshot traySnap{};
    traySnap.monitorCount = 1;
    traySnap.selectedMonitor = 0;
    traySnap.backlight = 68;
    traySnap.source = 29;
    traySnap.physicalDisplayCount = 2;
    traySnap.selectedCanSoftDisconnect = true;
    std::memcpy(traySnap.monitors[0].id, "smart-win", 10);
    std::wcsncpy(traySnap.monitors[0].name, L"MiDisplay Win", 39);
    std::wcsncpy(traySnap.monitors[0].stableKey, L"DISPLAY1", 95);
    traySnap.monitors[0].online = true;
    traySnap.monitors[0].backend = TrayProtocol::DisplayBackend::Smart;
    traySnap.monitors[0].supportedInputsMask = 0x03u;
    traySnap.portHostOs[0] = 2; // Win
    traySnap.portHostOs[1] = 1; // Mac
    std::wcsncpy(traySnap.physicalDisplays[0].stableKey, L"DISPLAY1", 95);
    traySnap.physicalDisplays[0].bounds = RECT{ 0, 0, 3840, 2160 };
    traySnap.physicalDisplays[0].orientedWidthMm = 600.0;
    traySnap.physicalDisplays[0].orientedHeightMm = 338.0;
    traySnap.physicalDisplays[0].isPrimary = true;

    auto adapted = BuildFromTraySnapshot(traySnap, 555u);
    assert(adapted.has_value());
    assert(adapted->displays.size() == 1u);
    assert(adapted->displays[0].name == "MiDisplay Win");
    assert(adapted->displays[0].width == 3840u && adapted->displays[0].height == 2160u);
    assert(adapted->displays[0].ports.size() == 2u);
    assert(adapted->displays[0].ports[0].host == 0);
    assert(adapted->displays[0].ports[1].host == 1);

    displayBridge.UpdateState(*adapted);

    SnapshotSections allSections{};
    allSections.collaboration = collaborationBridge.BindSection(collab);
    allSections.audio = audioBridge.BindSection(audio);
    allSections.layout = arrangementBridge.BindSection(layout);
    allSections.preferences = preferencesBridge.BindSection(prefs);

    auto fullJson = displayBridge.BuildSnapshotJson(allSections);
    assert(fullJson.has_value());
    assert(fullJson->size() <= kMaxGpuiSnapshotJsonBytes);
    assert(IsValidJson(*fullJson));
    assert(fullJson->find(R"("brightnessUpKey":"Ctrl+Alt+Up")") != std::string::npos);
    assert(fullJson->find(R"("backend":"rustSyncV3")") != std::string::npos);
    assert(fullJson->find(R"("transferProtocol":"v3-blake3-lz4")") != std::string::npos);

    // 4) Module command routing through DisplayBridge + individual bridge routers
    MockHostBackend backend;
    const uint32_t gen = displayBridge.Generation();
    assert(displayBridge.HandleCommandJson(MakeCmd(1, 555u, gen, 0, 1, "layout.start", 0), backend, 555u).Accepted());
    assert(displayBridge.HandleCommandJson(MakeCmd(1, 555u, gen, 0, 2, "peer.scan", 0), backend, 555u).Accepted());
    assert(displayBridge.HandleCommandJson(MakeCmd(1, 555u, gen, 10, 3, "audio.mute", 0), backend, 555u).Accepted());
    assert(displayBridge.HandleCommandJson(MakeCmd(1, 555u, gen, 0, 4, "pref.recordBrightnessUp", 0), backend, 555u).Accepted());
    assert(backend.moduleDispatches.size() == 4u);

    CommandJson cLayout{ 1u, 555u, gen, 0u, 5u, "layout.undo", 0u, {}, {} };
    CommandJson cPeer{ 1u, 555u, gen, 0u, 6u, "peer.connect", 1u, {}, {} };
    CommandJson cAudio{ 1u, 555u, gen, 10u, 7u, "audio.route", 1u, {}, {} };
    CommandJson cPref{ 1u, 555u, gen, 0u, 8u, "pref.refresh", 0u, {}, {} };
    assert(arrangementBridge.TryDispatchArrangementCommand(cLayout, backend));
    assert(!arrangementBridge.TryDispatchArrangementCommand(cPeer, backend));
    assert(collaborationBridge.TryDispatchCollaborationCommand(cPeer, backend));
    assert(!collaborationBridge.TryDispatchCollaborationCommand(cAudio, backend));
    assert(audioBridge.TryDispatchAudioCommand(cAudio, backend));
    assert(!audioBridge.TryDispatchAudioCommand(cPref, backend));
    assert(preferencesBridge.TryDispatchPreferencesCommand(cPref, backend));
    assert(!preferencesBridge.TryDispatchPreferencesCommand(cLayout, backend));
}

void TestLayoutCommitMovesProtocol()
{
    // 1. Valid round-trip including negative, zero, positive, and INT32 extremes
    CommandJson cmd{ 1u, 123u, 4u, 0u, 42u, "layout.commit", 0u };
    cmd.moves = {
        LayoutMoveEntry{ 1u, -340, -600 },
        LayoutMoveEntry{ 2u, 0, 0 },
        LayoutMoveEntry{ 3u, 940, 144 },
        LayoutMoveEntry{ 4u, (std::numeric_limits<int32_t>::min)(), (std::numeric_limits<int32_t>::max)() },
    };
    auto built = BuildCommandJson(cmd);
    assert(built.has_value());
    assert(built->size() <= kMaxGpuiCommandJsonBytes);
    assert(IsValidJson(*built));
    auto parsed = ParseCommandJson(*built);
    assert(parsed.has_value());
    assert(parsed->op == "layout.commit");
    assert(parsed->moves == cmd.moves);

    // 2. Empty moves array parses cleanly (semantic rejection happens in HandleCommand)
    auto emptyMoves = ParseCommandJson(
        R"({"version":1,"session":1,"generation":1,"key":0,"request":1,"op":"layout.commit","value":0,"moves":[]})");
    assert(emptyMoves.has_value());
    assert(emptyMoves->moves.empty());

    // 3. "-0" parses cleanly as 0
    auto negZero = ParseCommandJson(
        R"({"version":1,"session":1,"generation":1,"key":0,"request":2,"op":"layout.commit","value":0,"moves":[{"id":1,"x":-0,"y":0}]})");
    assert(negZero.has_value());
    assert(negZero->moves.size() == 1u && negZero->moves[0].x == 0 && negZero->moves[0].y == 0);

    // 4. Max 32 tiles succeeds and fits within 4096 bytes
    CommandJson maxCmd{ 1u, 99u, 2u, 0u, 100u, "layout.commit", 0u };
    for (uint32_t i = 1u; i <= kMaxLayoutCommitMoves; ++i)
    {
        maxCmd.moves.push_back(LayoutMoveEntry{ i, static_cast<int32_t>(i) * -1000, static_cast<int32_t>(i) * 500 });
    }
    auto maxJson = BuildCommandJson(maxCmd);
    assert(maxJson.has_value());
    assert(maxJson->size() <= kMaxGpuiCommandJsonBytes);
    auto maxParsed = ParseCommandJson(*maxJson);
    assert(maxParsed.has_value());
    assert(maxParsed->moves == maxCmd.moves);

    // 5. BuildCommandJson rejections
    {
        CommandJson tooMany = maxCmd;
        tooMany.moves.push_back(LayoutMoveEntry{ 33u, 0, 0 });
        assert(!BuildCommandJson(tooMany).has_value());

        CommandJson wrongOp = cmd;
        wrongOp.op = "layout.move";
        assert(!BuildCommandJson(wrongOp).has_value());

        CommandJson withText = cmd;
        withText.text = "bad";
        assert(!BuildCommandJson(withText).has_value());

        CommandJson withText2 = cmd;
        withText2.text2 = "bad";
        assert(!BuildCommandJson(withText2).has_value());

        CommandJson withIdentify = cmd;
        withIdentify.identify.push_back(DisplayIdentify::Request{ 1u, 0u, 1u, "A" });
        assert(!BuildCommandJson(withIdentify).has_value());
    }

    // 6. ParseCommandJson rejections
    std::string raw33 = R"({"version":1,"session":1,"generation":1,"key":0,"request":1,"op":"layout.commit","value":0,"moves":[)";
    for (uint32_t i = 1u; i <= 33u; ++i)
    {
        if (i > 1u) raw33.push_back(',');
        raw33.append(R"({"id":)" + std::to_string(i) + R"(,"x":0,"y":0})");
    }
    raw33.append("]}");
    assert(!ParseCommandJson(raw33).has_value());

    // Oversized > 4096 bytes rejected (padded with spaces)
    std::string oversized = *built;
    oversized.resize(kMaxGpuiCommandJsonBytes + 1u, ' ');
    assert(!ParseCommandJson(oversized).has_value());

    const char* badPayloads[] = {
        // Unknown key inside move object
        R"({"version":1,"session":1,"generation":1,"key":0,"request":1,"op":"layout.commit","value":0,"moves":[{"id":1,"x":0,"y":0,"z":1}]})",
        // Missing "y"
        R"({"version":1,"session":1,"generation":1,"key":0,"request":1,"op":"layout.commit","value":0,"moves":[{"id":1,"x":0}]})",
        // Missing "x"
        R"({"version":1,"session":1,"generation":1,"key":0,"request":1,"op":"layout.commit","value":0,"moves":[{"id":1,"y":0}]})",
        // Missing "id"
        R"({"version":1,"session":1,"generation":1,"key":0,"request":1,"op":"layout.commit","value":0,"moves":[{"x":0,"y":0}]})",
        // Duplicate key inside move object
        R"({"version":1,"session":1,"generation":1,"key":0,"request":1,"op":"layout.commit","value":0,"moves":[{"id":1,"id":2,"x":0,"y":0}]})",
        R"({"version":1,"session":1,"generation":1,"key":0,"request":1,"op":"layout.commit","value":0,"moves":[{"id":1,"x":0,"x":1,"y":0}]})",
        // Duplicate top-level "moves"
        R"({"version":1,"session":1,"generation":1,"key":0,"request":1,"op":"layout.commit","value":0,"moves":[],"moves":[]})",
        // Float / scientific / leading zero / plus sign / overflow
        R"({"version":1,"session":1,"generation":1,"key":0,"request":1,"op":"layout.commit","value":0,"moves":[{"id":1,"x":12.5,"y":0}]})",
        R"({"version":1,"session":1,"generation":1,"key":0,"request":1,"op":"layout.commit","value":0,"moves":[{"id":1,"x":-0.0,"y":0}]})",
        R"({"version":1,"session":1,"generation":1,"key":0,"request":1,"op":"layout.commit","value":0,"moves":[{"id":1,"x":1e2,"y":0}]})",
        R"({"version":1,"session":1,"generation":1,"key":0,"request":1,"op":"layout.commit","value":0,"moves":[{"id":1,"x":-01,"y":0}]})",
        R"({"version":1,"session":1,"generation":1,"key":0,"request":1,"op":"layout.commit","value":0,"moves":[{"id":1,"x":01,"y":0}]})",
        R"({"version":1,"session":1,"generation":1,"key":0,"request":1,"op":"layout.commit","value":0,"moves":[{"id":1,"x":+10,"y":0}]})",
        R"({"version":1,"session":1,"generation":1,"key":0,"request":1,"op":"layout.commit","value":0,"moves":[{"id":1,"x":2147483648,"y":0}]})",
        R"({"version":1,"session":1,"generation":1,"key":0,"request":1,"op":"layout.commit","value":0,"moves":[{"id":1,"x":-2147483649,"y":0}]})",
        R"({"version":1,"session":1,"generation":1,"key":0,"request":1,"op":"layout.commit","value":0,"moves":[{"id":-1,"x":0,"y":0}]})",
        // Wrong type / trailing comma / bare minus
        R"({"version":1,"session":1,"generation":1,"key":0,"request":1,"op":"layout.commit","value":0,"moves":[{"id":1,"x":"0","y":0}]})",
        R"({"version":1,"session":1,"generation":1,"key":0,"request":1,"op":"layout.commit","value":0,"moves":[{"id":1,"x":-,"y":0}]})",
        R"({"version":1,"session":1,"generation":1,"key":0,"request":1,"op":"layout.commit","value":0,"moves":[{"id":1,"x":0,"y":0},]})",
        R"({"version":1,"session":1,"generation":1,"key":0,"request":1,"op":"layout.commit","value":0,"moves":[{"id":1,"x":0,"y":0,}]})",
        // "moves" attached to non-"layout.commit" op
        R"({"version":1,"session":1,"generation":1,"key":0,"request":1,"op":"layout.move","value":0,"moves":[{"id":1,"x":0,"y":0}]})",
        // Mutual exclusion with text, text2, identify (even when empty array)
        R"({"version":1,"session":1,"generation":1,"key":0,"request":1,"op":"layout.commit","value":0,"text":"a","moves":[{"id":1,"x":0,"y":0}]})",
        R"({"version":1,"session":1,"generation":1,"key":0,"request":1,"op":"layout.commit","value":0,"text2":"b","moves":[{"id":1,"x":0,"y":0}]})",
        R"({"version":1,"session":1,"generation":1,"key":0,"request":1,"op":"layout.commit","value":0,"text":"a","moves":[]})",
        R"({"version":1,"session":1,"generation":1,"key":0,"request":1,"op":"layout.commit","value":0,"identify":[],"moves":[]})",
        R"({"version":1,"session":1,"generation":1,"key":0,"request":1,"op":"layout.identify","value":0,"identify":[{"monitor":1,"screen":0,"number":1,"name":"A"}],"moves":[]})",
    };
    for (const char* bad : badPayloads)
    {
        assert(!ParseCommandJson(bad).has_value());
    }
}

} // namespace

int main()
{
    TestCommandJsonParsingAndSecurity();
    TestJsonWriterEscapingAndUtf8();
    TestStableIdTableInvariants();
    TestG3EndToEndCommandsReplayProtectionAndAck();
    TestOverflowGracefulTrimmingAndHardCap();
    TestModularBridgesAudioHostInvariantAndTrayAdapter();
    TestLayoutCommitMovesProtocol();
    std::printf("bridge_protocol_tests: all 7 suites passed\n");
    return 0;
}
