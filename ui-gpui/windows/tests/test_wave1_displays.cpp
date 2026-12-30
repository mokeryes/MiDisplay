#include "bridge_displays.hpp"
#include "bridge_types.hpp"
#include "ipc_protocol.hpp"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>
#include <string_view>
#include <vector>

namespace
{

using namespace MiDisplay::GpuiIpc;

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

std::string MakeCmd(
    uint32_t version,
    uint64_t session,
    uint32_t generation,
    uint32_t key,
    uint64_t request,
    std::string_view op,
    uint32_t value,
    std::string_view text = {},
    std::string_view text2 = {})
{
    CommandJson cmd{};
    cmd.version = version;
    cmd.session = session;
    cmd.generation = generation;
    cmd.key = key;
    cmd.request = request;
    cmd.op = std::string(op);
    cmd.value = value;
    cmd.text = std::string(text);
    cmd.text2 = std::string(text2);
    auto json = BuildCommandJson(cmd);
    assert(json.has_value());
    return *json;
}

struct RecordedDispatch
{
    bool hasTarget{ false };
    DisplayTargetRef target{};
    CommandJson cmd{};
};

struct Wave1MockBackend final : IHostBackend
{
    int selectCalls{ 0 };
    int legacyInputCalls{ 0 };
    int hardwareCalls{ 0 };
    int cancelCalls{ 0 };
    int powerCalls{ 0 };
    int lastSelectSlot{ -99 };
    int lastPowerSlot{ -99 };
    std::vector<RecordedDispatch> displayOps;
    std::string nextDisplayResult{ "ok" };
    std::string nextLayoutResult{ "layoutDenied" };
    std::string nextPeerResult{ "copied" };
    std::string nextAudioResult{ "unconfirmed" };
    std::string nextPrefResult{ "refresh" };

    bool SelectDisplay(int slot) override
    {
        ++selectCalls;
        lastSelectSlot = slot;
        return true;
    }
    bool SetBrightness(int, int) override { return true; }
    bool SetBuiltinBrightness(int) override { return true; }
    bool SwitchInput(int, bool, uint32_t) override { ++legacyInputCalls; return true; }
    bool SwitchHardwareInput(uint32_t id, uint32_t input) override
    {
        ++hardwareCalls;
        return id == 81 && input == 29;
    }
    bool CancelHardwareInput(uint32_t id) override
    {
        ++cancelCalls;
        return id == 302;
    }
    bool SetDisplayPower(int slot, bool) override
    {
        ++powerCalls;
        lastPowerSlot = slot;
        return true;
    }
    bool RefreshDisplays() override { return true; }
    bool WakeAllDisplays() override { return true; }

    std::string DispatchDisplayManagementCommand(
        const DisplayTargetRef* target,
        const CommandJson& cmd) override
    {
        RecordedDispatch rec{};
        rec.hasTarget = (target != nullptr);
        if (target)
        {
            rec.target = *target;
        }
        rec.cmd = cmd;
        displayOps.push_back(std::move(rec));
        if (cmd.op == "report" && nextDisplayResult == "ok")
        {
            return "copied";
        }
        return nextDisplayResult;
    }

    std::string DispatchArrangementCommandResult(const CommandJson&) override
    {
        return nextLayoutResult;
    }
    std::string DispatchCollaborationCommandResult(const CommandJson&) override
    {
        return nextPeerResult;
    }
    std::string DispatchAudioCommandResult(const CommandJson&) override
    {
        return nextAudioResult;
    }
    std::string DispatchPreferencesCommandResult(const CommandJson&) override
    {
        return nextPrefResult;
    }
};

struct LegacyBoolOnlyBackend final : IHostBackend
{
    bool SelectDisplay(int) override { return true; }
    bool SetBrightness(int, int) override { return true; }
    bool SetBuiltinBrightness(int) override { return true; }
    bool SwitchInput(int, bool, uint32_t) override { return true; }
    bool SetDisplayPower(int, bool) override { return true; }
    bool RefreshDisplays() override { return true; }
    bool WakeAllDisplays() override { return true; }
    bool DispatchArrangementCommand(const CommandJson&) override { return true; }
    bool DispatchCollaborationCommand(const CommandJson&) override { return false; }
};

SnapshotBuildInput MakeWave1Fixture(uint64_t session)
{
    SnapshotBuildInput base{};
    base.session = session;
    base.selectedSlot = 0;
    base.physicalDisplayCount = 4;

    // 0: smart online display A
    DisplayDto smartA{};
    smartA.stableId = "smart-a";
    smartA.slotIndex = 0;
    smartA.monitorId = "m-smart-a";
    smartA.name = "Smart A";
    smartA.width = 3840;
    smartA.height = 2160;
    smartA.hz = 160;
    smartA.online = true;
    smartA.isSmart = true;
    smartA.writable = true;
    smartA.canOff = true;
    smartA.ports = { PortDto{ 29u, "DP", 0 }, PortDto{ 23u, "HDMI 1", 1 } };
    smartA.detail.kind = "display";
    smartA.detail.smart = true;
    smartA.detail.connected = true;
    smartA.detail.hasTools = true;
    smartA.detail.tools.address = "192.168.1.50:5555";
    smartA.detail.tools.adb = true;
    smartA.detail.tools.ble = true;
    smartA.detail.tools.paired = true;
    smartA.detail.tools.searching = true;
    smartA.detail.tools.addresses = { ToolChoiceDto{ 101u, "192.168.1.60:5555" } };
    smartA.detail.tools.devices = { ToolChoiceDto{ 201u, "BLE-Mon · -55 dBm" } };
    base.displays.push_back(smartA);

    // 1: smart online display B (move target)
    DisplayDto smartB{};
    smartB.stableId = "smart-b";
    smartB.slotIndex = 1;
    smartB.monitorId = "m-smart-b";
    smartB.name = "Smart B";
    smartB.width = 3840;
    smartB.height = 2160;
    smartB.online = true;
    smartB.isSmart = true;
    smartB.writable = true;
    smartB.ports = { PortDto{ 24u, "HDMI 2", 0 } };
    smartB.detail.kind = "display";
    smartB.detail.smart = true;
    smartB.detail.connected = true;
    base.displays.push_back(smartB);

    // 2: DDC display
    DisplayDto ddc{};
    ddc.stableId = "ddc-1";
    ddc.slotIndex = 2;
    ddc.monitorId = "m-ddc-1";
    ddc.name = "Studio DDC";
    ddc.width = 5120;
    ddc.height = 2880;
    ddc.online = true;
    ddc.supportsDdcInput = true;
    ddc.writable = true;
    ddc.ports = { PortDto{ (0x60u << 16) | 0x0Fu, "DP", 0 }, PortDto{ (0x60u << 16) | 0x11u, "HDMI 1", 1 } };
    ddc.detail.kind = "display";
    ddc.detail.ddc = true;
    ddc.detail.connected = true;
    ddc.detail.contrast = 70;
    ddc.detail.tools.backend = "DDC/CI";
    ddc.detail.tools.capabilities = "亮度 · 对比度 · 切源";
    ddc.detail.tools.inches = "27.0";
    ddc.detail.tools.feedback = "ok";
    ddc.detail.tools.gamma = true;
    ddc.detail.tools.peer = true;
    ddc.detail.tools.ports = { ToolChoiceDto{ 15u, "DP · 0x0F · 本机" }, ToolChoiceDto{ 17u, "HDMI 1 · 0x11" } };
    ddc.detail.tools.candidates = { ToolChoiceDto{ 18u, "HDMI 2 · 0x12" } };
    base.displays.push_back(ddc);

    // 3: Smart soft-off display (to test off gating)
    DisplayDto smartOff{};
    smartOff.stableId = "smart-off";
    smartOff.slotIndex = 3;
    smartOff.monitorId = "m-smart-off";
    smartOff.name = "Smart Off";
    smartOff.online = true;
    smartOff.off = true;
    smartOff.isSmart = true;
    smartOff.detail.kind = "display";
    smartOff.detail.smart = true;
    smartOff.detail.connected = true;
    base.displays.push_back(smartOff);

    // 4: Built-in display
    DisplayDto builtin{};
    builtin.stableId = "builtin";
    builtin.slotIndex = -1;
    builtin.name = "Built-in Panel";
    builtin.builtin = true;
    builtin.light = 80;
    builtin.online = true;
    builtin.detail.kind = "display";
    builtin.detail.main = true;
    builtin.detail.connected = true;
    base.displays.push_back(builtin);

    // Merge virtual + offline catalogue entries via BuildDisplayCatalogInput
    DisplayDto virt{};
    virt.stableId = "virtual-1";
    virt.name = "Virtual Sidecar";
    virt.width = 1920;
    virt.height = 1080;
    virt.detail.connected = true;
    virt.detail.smart = true; // Should be cleared by helper

    DisplayDto offline{};
    offline.stableId = "offline-1";
    offline.name = "Saved Smart Profile";
    offline.detail.tools.address = "10.0.0.8:5555";
    offline.detail.connected = false;
    offline.detail.status = "离线";

    return BuildDisplayCatalogInput(base, { virt }, { offline });
}

void TestCommandJsonTextFieldsAndBounds()
{
    // Legacy payload without text/text2 parses identically with empty strings.
    auto legacy = ParseCommandJson(
        R"({"version":1,"session":10,"generation":2,"key":3,"request":4,"op":"light","value":50})");
    assert(legacy.has_value());
    assert(legacy->text.empty() && legacy->text2.empty());

    // Aggregate initialization with trailing text fields defaulted.
    CommandJson agg{ 1u, 10u, 2u, 3u, 4u, "address", 0u, {}, {} };
    assert(agg.text.empty() && agg.text2.empty());

    // Parsing text + text2 with quotes, backslashes, newline, Unicode escapes, surrogate pair (emoji).
    auto parsed = ParseCommandJson(
        R"({"version":1,"session":10,"generation":2,"key":3,"request":5,"op":"portAdd","value":0,"text":"0xF4:0x0090","text2":"Line1\n\"Quote\"\\\u4e2d\u6587\uD83D\uDE00"})");
    assert(parsed.has_value());
    assert(parsed->text == "0xF4:0x0090");
    assert(parsed->text2 == "Line1\n\"Quote\"\\中文\xF0\x9F\x98\x80");

    // AppendTextFieldsToCommandJson round-trip + valid JSON.
    const std::string raw = R"({"version":1,"session":99,"generation":3,"key":7,"request":8,"op":"pair","value":0})";
    auto attached = AppendTextFieldsToCommandJson(raw, "DEV-001", "tok-\"secret\"\\1\n2");
    assert(attached.has_value());
    assert(attached->size() <= kMaxGpuiCommandJsonBytes);
    assert(IsValidJson(*attached));
    auto reparsed = ParseCommandJson(*attached);
    assert(reparsed.has_value());
    assert(reparsed->op == "pair");
    assert(reparsed->text == "DEV-001");
    assert(reparsed->text2 == "tok-\"secret\"\\1\n2");

    // Replacing existing text fields also clears stale text2 when omitted.
    auto replaced = AppendTextFieldsToCommandJson(*attached, "192.168.1.9:5555");
    assert(replaced.has_value());
    assert(replaced->find("\"text2\"") == std::string::npos);
    auto reparsedReplaced = ParseCommandJson(*replaced);
    assert(reparsedReplaced.has_value());
    assert(reparsedReplaced->text == "192.168.1.9:5555");
    assert(reparsedReplaced->text2.empty());

    // Invalid types, duplicate text keys, and over-4KiB payloads must be rejected.
    assert(!ParseCommandJson(
        R"({"version":1,"session":1,"generation":1,"key":1,"request":1,"op":"address","value":0,"text":123})").has_value());
    assert(!ParseCommandJson(
        R"({"version":1,"session":1,"generation":1,"key":1,"request":1,"op":"address","value":0,"text2":null})").has_value());
    assert(!ParseCommandJson(
        R"({"version":1,"session":1,"generation":1,"key":1,"request":1,"op":"address","value":0,"text":"a","text":"b"})").has_value());
    assert(!ParseCommandJson(
        R"({"version":1,"session":1,"generation":1,"key":1,"request":1,"op":"address","value":0,"text2":"a","text2":"b"})").has_value());

    // Over 4 KiB raw payload rejected by ParseCommandJson and AppendTextFieldsToCommandJson.
    std::string bigText(kMaxGpuiCommandJsonBytes, 'A');
    assert(!AppendTextFieldsToCommandJson(raw, bigText).has_value());
    std::string escapedBoom(1000u, '"'); // Expands to 2000 bytes; paired with 2200 -> > 4 KiB
    assert(!AppendTextFieldsToCommandJson(raw, escapedBoom, std::string(1200u, '"')).has_value());
    std::string overRaw = R"({"version":1,"session":1,"generation":1,"key":1,"request":1,"op":"address","value":0,"text":")" +
        std::string(kMaxGpuiCommandJsonBytes, 'x') + R"("})";
    assert(!ParseCommandJson(overRaw).has_value());

    // Exact boundary: serialized JSON of length <= 4096 accepted, 4097 rejected.
    const std::string baseJson = MakeCmd(1, 1, 1, 1, 1, "address", 0);
    const size_t overhead = baseJson.size() + std::string_view(R"(,"text":"")").size();
    const std::string exactFit(kMaxGpuiCommandJsonBytes - overhead, 'z');
    auto fitJson = AppendTextFieldsToCommandJson(baseJson, exactFit);
    assert(fitJson.has_value() && fitJson->size() == kMaxGpuiCommandJsonBytes);
    assert(ParseCommandJson(*fitJson).has_value());
    auto oneTooLong = AppendTextFieldsToCommandJson(baseJson, exactFit + "z");
    assert(!oneTooLong.has_value());
}

void TestToolsSerializationAll20FieldsAndCaps()
{
    DisplayBridge bridge;
    DisplayDto ddc{};
    ddc.stableId = "ddc-full";
    ddc.slotIndex = 0;
    ddc.name = "Full Tools";
    ddc.online = true;
    ddc.detail.kind = "display";
    ddc.detail.ddc = true;
    ddc.detail.connected = true;
    ddc.detail.hasTools = true;
    auto& t = ddc.detail.tools;
    t.address = "192.168.0.2:5555";
    t.feedback = "已连接";
    t.backend = "DDC/CI";
    t.capabilities = "亮度 · 对比度";
    t.inches = "31.5";
    t.ble = true;
    t.paired = true;
    t.adb = true;
    t.scanning = true;
    t.searching = true;
    t.busy = true;
    t.available = true;
    t.repair = true;
    t.gamma = true;
    t.alpha = true;
    t.peer = true;
    for (uint32_t i = 0; i < 80u; ++i)
    {
        t.addresses.push_back(ToolChoiceDto{ i, "addr-" + std::to_string(i) }); // i=0 skipped, 1..63 kept (63 items)
        t.devices.push_back(ToolChoiceDto{ i + 1u, "dev-" + std::to_string(i + 1u) });
        t.ports.push_back(ToolChoiceDto{ i + 1u, "port-" + std::to_string(i + 1u) });
        t.candidates.push_back(ToolChoiceDto{ i + 1u, "cand-" + std::to_string(i + 1u) });
    }

    // Also include a non-smart, non-DDC display without hasTools to verify "tools" is omitted there.
    DisplayDto plain{};
    plain.stableId = "plain-builtin";
    plain.builtin = true;
    plain.name = "Plain";
    plain.detail.kind = "display";

    SnapshotBuildInput in{};
    in.session = 42u;
    in.displays = { ddc, plain };
    bridge.UpdateState(in);

    auto jsonOpt = bridge.BuildSnapshotJson();
    assert(jsonOpt.has_value());
    const std::string& json = *jsonOpt;
    assert(json.size() <= kMaxGpuiSnapshotJsonBytes);
    assert(IsValidJson(json));

    // Verify all 20 exact camelCase keys exist inside "tools"
    const char* requiredKeys[] = {
        R"("tools":{)",
        R"("address":"192.168.0.2:5555")",
        R"("feedback":"已连接")",
        R"("backend":"DDC/CI")",
        R"("capabilities":"亮度 · 对比度")",
        R"("inches":"31.5")",
        R"("ble":true)",
        R"("paired":true)",
        R"("adb":true)",
        R"("scanning":true)",
        R"("searching":true)",
        R"("busy":true)",
        R"("available":true)",
        R"("repair":true)",
        R"("gamma":true)",
        R"("alpha":true)",
        R"("peer":true)",
        R"("addresses":[)",
        R"("devices":[)",
        R"("ports":[)",
        R"("candidates":[)",
    };
    for (const char* k : requiredKeys)
    {
        assert(json.find(k) != std::string::npos);
    }

    // Verify capping at 64 entries and skipping id==0 in addresses
    assert(json.find(R"("label":"addr-0")") == std::string::npos);
    assert(json.find(R"("label":"addr-63")") != std::string::npos);
    assert(json.find(R"("label":"addr-64")") == std::string::npos);
    assert(json.find(R"("label":"port-64")") != std::string::npos);
    assert(json.find(R"("label":"port-65")") == std::string::npos);
    assert(json.find(R"("label":"dev-64")") != std::string::npos);
    assert(json.find(R"("label":"dev-65")") == std::string::npos);
    assert(json.find(R"("label":"cand-64")") != std::string::npos);
    assert(json.find(R"("label":"cand-65")") == std::string::npos);

    // Exactly one "tools" object (omitted for plain builtin)
    size_t first = json.find(R"("tools":)");
    assert(first != std::string::npos);
    assert(json.find(R"("tools":)", first + 1u) == std::string::npos);
}

void TestHardwareInputWithoutDesktop()
{
    DisplayBridge bridge;
    Wave1MockBackend backend;
    SnapshotBuildInput empty{};
    empty.session = 112;
    bridge.UpdateState(empty);
    assert(bridge.Displays().empty());
    const auto gen = bridge.Generation();
    struct Panel {
        uint32_t key; std::string name; uint32_t source; std::vector<uint32_t> inputs; bool online;
    };
    struct Hardware {
        std::vector<Panel> panels; bool busy; std::string status; uint32_t cancelId;
    };
    Hardware hw{ { Panel{81, "portrait", 23, { 23, 29 }, true} }, true, "Waiting", 302 };
    SnapshotSections sections{};
    sections.hardware = [&](JsonWriter& w) { WriteHardwareInputs(w, hw); };
    auto json = bridge.BuildSnapshotJson(sections);
    assert(json && StrictJsonValidator(*json).Validate());
    assert(json->find(R"("hardware":{"busy":true,"cancelId":302,"status":"Waiting","panels":[{"id":81,"name":"portrait","online":true,"input":23,"ports":[23,29]}]})") != std::string::npos);
    auto dispatch = [&](uint32_t id, const char* op, uint32_t value, uint64_t seq) {
        return bridge.HandleCommandJson(MakeCmd(1, empty.session, gen, id, seq, op, value), backend, empty.session);
    };
    assert(!dispatch(81, "input", 29, 1).Accepted());
    assert(!dispatch(0, "hw.input", 29, 2).Accepted());
    assert(!dispatch(81, "hw.input", 0xffff, 3).Accepted());
    assert(dispatch(81, "hw.input", 29, 4).Accepted());
    assert(!dispatch(81, "hw.input", 29, 4).Accepted());
    assert(!dispatch(302, "hw.cancel", 23, 5).Accepted());
    assert(dispatch(302, "hw.cancel", 0, 6).Accepted());
    bridge.UpdateState(MakeWave1Fixture(empty.session));
    assert(dispatch(81, "hw.input", 29, 7).status == "stale");
    assert(backend.selectCalls == 0 && backend.legacyInputCalls == 0);
    assert(backend.hardwareCalls == 1 && backend.cancelCalls == 1);
}

void TestCatalogueAndAllG4Ops()
{
    constexpr uint64_t kSession = 2026u;
    DisplayBridge bridge;
    Wave1MockBackend backend;

    auto input = MakeWave1Fixture(kSession);
    bridge.UpdateState(input);
    const uint32_t gen = bridge.Generation();
    assert(bridge.Displays().size() == 7u);

    const uint32_t kSmartA = bridge.Displays()[0].key;
    const uint32_t kSmartB = bridge.Displays()[1].key;
    const uint32_t kDdc = bridge.Displays()[2].key;
    const uint32_t kSmartOff = bridge.Displays()[3].key;
    const uint32_t kBuiltin = bridge.Displays()[4].key;
    const uint32_t kVirtual = bridge.Displays()[5].key;
    const uint32_t kOffline = bridge.Displays()[6].key;

    // Catalogue invariants enforced by BuildDisplayCatalogInput
    assert(bridge.Displays()[5].dto.detail.kind == "virtual");
    assert(!bridge.Displays()[5].dto.detail.smart);
    assert(!bridge.Displays()[5].dto.detail.hasTools);
    assert(bridge.Displays()[6].dto.detail.kind == "offline");
    assert(bridge.Displays()[6].dto.detail.smart);
    assert(bridge.Displays()[6].dto.off);
    assert(bridge.Displays()[6].dto.channel == "未接视频线");
    assert(bridge.Displays()[6].dto.detail.hasTools);

    auto snap = bridge.BuildSnapshotJson();
    assert(snap.has_value() && IsValidJson(*snap));
    assert(snap->find(R"("kind":"virtual")") != std::string::npos);
    assert(snap->find(R"("kind":"offline")") != std::string::npos);

    uint64_t req = 1u;
    auto send = [&](uint32_t key, std::string_view op, uint32_t val, std::string_view t1 = {}, std::string_view t2 = {}) {
        return bridge.HandleCommandJson(MakeCmd(1, kSession, gen, key, req++, op, val, t1, t2), backend, kSession);
    };

    // select must succeed for virtual and offline catalogue items without invoking SelectDisplay(-1)
    assert(send(kVirtual, "select", 0).status == "ok");
    assert(send(kOffline, "select", 0).status == "ok");
    assert(backend.selectCalls == 0);

    // 1. Global / target-optional ops
    assert(send(0, "sync", 1).status == "ok");
    assert(!backend.displayOps.back().hasTarget);
    assert(send(kSmartA, "sync", 0).status == "ok");
    assert(backend.displayOps.back().hasTarget && backend.displayOps.back().target.key == kSmartA);
    assert(send(0, "sync", 2).status == "denied");
    assert(send(99999, "sync", 0).status == "denied");

    assert(send(0, "swap", 0).status == "ok");
    assert(send(0, "swap", 1).status == "denied");
    assert(send(0, "rebuild", 0).status == "ok");
    assert(send(0, "endDiscovery", 0).status == "ok");
    assert(send(0, "report", 0).status == "copied");
    assert(bridge.BuildSnapshotJson()->find(R"("result":"copied")") != std::string::npos);
    assert(send(kSmartA, "report", 0).status == "copied");
    assert(send(0, "scan", 0).status == "ok");
    assert(send(kSmartA, "permissions", 0).status == "ok");
    assert(send(0, "restart", 0).status == "ok");
    assert(send(0, "restart", 2).status == "denied");

    // 2. Display-targeted management ops
    assert(send(kSmartA, "picture", 2).status == "ok");
    assert(send(kSmartA, "picture", 3).status == "denied");
    assert(send(kSmartOff, "picture", 1).status == "denied");
    assert(send(kDdc, "picture", 1).status == "denied");
    assert(send(kOffline, "picture", 1).status == "denied");

    assert(send(kSmartA, "dimming", 3).status == "ok");
    assert(send(kSmartA, "dimming", 4).status == "denied");
    assert(send(kSmartOff, "dimming", 1).status == "denied");

    assert(send(kDdc, "contrast", 85).status == "ok");
    assert(send(kDdc, "contrast", 101).status == "denied");
    assert(send(kSmartA, "contrast", 50).status == "denied");

    assert(send(kDdc, "probe", 0).status == "ok");
    assert(send(kBuiltin, "probe", 0).status == "denied");
    assert(send(kVirtual, "probe", 0).status == "denied");

    assert(send(kBuiltin, "identify", 0).status == "ok");
    assert(send(kDdc, "identify", 0).status == "ok");
    assert(send(kVirtual, "identify", 0).status == "denied");
    assert(send(kOffline, "identify", 0).status == "denied");

    assert(send(kSmartA, "mac", 23).status == "ok");
    assert(send(kSmartA, "win", 29).status == "ok");
    assert(send(kSmartA, "auto", 23).status == "ok");
    assert(send(kSmartA, "mac", 999).status == "denied");
    assert(send(kSmartA, "mac", 0).status == "denied");
    assert(send(kBuiltin, "win", 29).status == "denied");
    assert(send(kOffline, "auto", 29).status == "denied");

    // 3. DDC tools ops
    assert(send(kDdc, "backend", 0).status == "ok");
    assert(send(kDdc, "backend", 1).status == "ok");
    assert(send(kDdc, "backend", 2).status == "ok");
    assert(send(kDdc, "backend", 3).status == "denied");
    assert(send(kBuiltin, "backend", 0).status == "denied");
    assert(send(kVirtual, "backend", 0).status == "denied");

    assert(send(kDdc, "inches", 0, "27.0").status == "ok");
    assert(backend.displayOps.back().cmd.text == "27.0");
    assert(send(kOffline, "inches", 0, "27.0").status == "denied");
    assert(send(kDdc, "portAdd", 0, "0x1B", "USB-C").status == "ok");
    assert(backend.displayOps.back().cmd.text == "0x1B");
    assert(backend.displayOps.back().cmd.text2 == "USB-C");
    assert(send(kDdc, "portEdit", (0x60u << 16) | 0x0Fu, "Main DP").status == "ok");
    assert(send(kDdc, "portRemove", (0x60u << 16) | 0x11u).status == "ok");
    assert(send(kDdc, "portReset", 0).status == "ok");
    assert(send(kDdc, "learn", 18).status == "ok");
    assert(send(kDdc, "savePort", 18).status == "ok");
    assert(send(kDdc, "pull", 0).status == "ok");
    assert(send(kBuiltin, "pull", 0).status == "denied");

    // 4. Smart tools ops
    assert(send(kSmartA, "test", 0).status == "ok");
    assert(send(kSmartA, "address", 0, "192.168.1.99:5555").status == "ok");
    assert(backend.displayOps.back().cmd.text == "192.168.1.99:5555");
    assert(send(kSmartA, "bind", 101).status == "ok");
    assert(send(kSmartB, "move", kSmartA).status == "ok");
    assert(send(kSmartA, "move", kSmartA).status == "denied"); // self-move rejected
    assert(send(kSmartA, "move", 0).status == "denied");
    assert(send(kSmartA, "move", 88888).status == "denied");
    assert(send(kSmartA, "move", kBuiltin).status == "denied");
    assert(send(kSmartA, "move", kOffline).status == "denied");
    assert(send(kOffline, "move", kSmartA).status == "denied");
    assert(send(kSmartA, "unbind", 0).status == "ok");
    assert(send(kSmartA, "adb", 0).status == "ok");
    assert(send(kSmartA, "adb", 1).status == "ok");
    assert(send(kSmartA, "adb", 2).status == "denied");
    assert(send(kSmartA, "ble", 0).status == "ok");
    assert(send(kSmartA, "ble", 1).status == "ok");
    assert(send(kSmartA, "ble", 2).status == "denied");
    assert(send(kSmartA, "discover", 0).status == "ok");
    assert(send(kSmartA, "pair", 201, "DEV-X", "TOK-Y").status == "ok");
    assert(send(kSmartA, "deploy", 0).status == "ok");
    assert(send(kSmartA, "repair", 0).status == "ok");
    assert(send(kOffline, "profileName", 0, "Living Room").status == "ok");
    assert(send(kBuiltin, "address", 0, "1.2.3.4").status == "denied");

    // forget allowed ONLY on kind == "offline"
    assert(send(kSmartA, "forget", 0).status == "denied");
    assert(send(kVirtual, "forget", 0).status == "denied");
    assert(send(kBuiltin, "forget", 0).status == "denied");
    assert(send(kOffline, "forget", 0).status == "ok");

    // Backend empty/invalid result normalizes to "denied"
    backend.nextDisplayResult = "";
    assert(send(kSmartA, "test", 0).status == "denied");
    backend.nextDisplayResult = "notARealToken";
    assert(send(kSmartA, "test", 0).status == "denied");
    backend.nextDisplayResult = "blind";
    assert(send(kSmartA, "test", 0).status == "blind");
    backend.nextDisplayResult = "mismatch";
    assert(send(kSmartA, "test", 0).status == "mismatch");
    backend.nextDisplayResult = "software";
    assert(send(kSmartA, "test", 0).status == "software");
    backend.nextDisplayResult = "restore";
    assert(send(kSmartA, "test", 0).status == "restore");

    // 5. Rich domain result propagation for layout.*, peer.*, audio.*, pref.*
    auto rLayout = send(0, "layout.apply", 0);
    assert(rLayout.status == "layoutDenied");
    assert(bridge.BuildSnapshotJson()->find(R"("result":"layoutDenied")") != std::string::npos);

    auto rPeer = send(0, "peer.report", 0);
    assert(rPeer.status == "copied");
    assert(bridge.BuildSnapshotJson()->find(R"("result":"copied")") != std::string::npos);

    auto rAudio = send(0, "audio.mute", 0);
    assert(rAudio.status == "unconfirmed");

    auto rPref = send(0, "pref.refresh", 0);
    assert(rPref.status == "refresh");

    // Legacy bool-only backend fallback compatibility
    LegacyBoolOnlyBackend legacyBackend;
    assert(bridge.HandleCommandJson(MakeCmd(1, kSession, gen, 0, req++, "layout.start", 0), legacyBackend, kSession).status == "ok");
    assert(bridge.HandleCommandJson(MakeCmd(1, kSession, gen, 0, req++, "peer.scan", 0), legacyBackend, kSession).status == "denied");

    // Changing a display's kind bumps generation so stale dialogs invalidate.
    input.displays[0].detail.kind = "offline";
    bridge.UpdateState(input);
    assert(bridge.Generation() == gen + 1u);
}

void TestCatalogOverflowAndTrayToolsMapping()
{
    SnapshotBuildInput base{};
    base.session = 88u;
    for (int i = 0; i < 15; ++i)
    {
        DisplayDto d{};
        d.stableId = "d-" + std::to_string(i);
        d.slotIndex = i;
        d.name = "D" + std::to_string(i);
        d.detail.kind = "display";
        base.displays.push_back(std::move(d));
    }
    DisplayDto v{};
    v.stableId = "v-1";
    v.name = "V1";
    DisplayDto o1{};
    o1.stableId = "o-1";
    o1.name = "O1";
    auto merged = BuildDisplayCatalogInput(base, { v }, { o1 });
    assert(merged.displays.size() == kMaxGpuiDisplays);
    assert(merged.overflow);

    // TrayProtocol::Snapshot populates smart/ddc tools fields accurately.
    TrayProtocol::Snapshot s{};
    s.monitorCount = 2;
    s.selectedMonitor = 1;
    s.physicalDisplayCount = 2;
    std::memcpy(s.monitors[0].id, "smart0", 7);
    std::wcsncpy(s.monitors[0].name, L"Smart0", 39);
    std::wcsncpy(s.monitors[0].stableKey, L"S0", 95);
    s.monitors[0].backend = TrayProtocol::DisplayBackend::Smart;
    s.monitors[0].online = true;
    s.selectedMonitor = 0;
    s.canRepairBleViaAdb = true;
    s.bleRepairing = true;
    std::wcsncpy(s.bleRepairMessage, L"Repairing", 95);

    auto adaptedSmart = BuildFromTraySnapshot(s, 99u);
    assert(adaptedSmart.has_value());
    assert(adaptedSmart->displays[0].detail.hasTools);
    assert(adaptedSmart->displays[0].detail.tools.repair);
    assert(adaptedSmart->displays[0].detail.tools.busy);
    assert(adaptedSmart->displays[0].detail.tools.feedback == "Repairing");

    s.selectedMonitor = 1;

    std::memcpy(s.monitors[1].id, "ddc1", 5);
    std::wcsncpy(s.monitors[1].name, L"Ddc1", 39);
    std::wcsncpy(s.monitors[1].stableKey, L"D1", 95);
    s.monitors[1].backend = TrayProtocol::DisplayBackend::Ddc;
    s.monitors[1].online = true;
    s.monitors[1].supportsDdcInput = true;
    s.monitors[1].forceAlphaOverlay = true;
    s.canRelayPullBackToLocal = true;
    s.ddcInputCount = 1;
    s.ddcInputs[0].vcpOpcode = 0x60;
    s.ddcInputs[0].code = 0x0F;
    s.ddcInputs[0].isLocalAnchored = true;
    std::wcsncpy(s.ddcInputs[0].label, L"DP", 23);
    std::wcsncpy(s.physicalDisplays[1].stableKey, L"D1", 95);
    s.physicalDisplays[1].isSmartMonitor = false;
    s.physicalDisplays[1].manualDiagonalInches = 27.5;
    s.source = -1;

    auto adapted = BuildFromTraySnapshot(s, 99u);
    assert(adapted.has_value());
    assert(adapted->displays.size() == 2u);
    assert(adapted->displays[1].detail.hasTools);
    assert(adapted->displays[1].detail.tools.alpha);
    assert(adapted->displays[1].detail.tools.peer);
    assert(adapted->displays[1].detail.tools.inches == "27.5");
    assert(adapted->displays[1].detail.tools.ports.size() == 1u);
    assert(adapted->displays[1].detail.tools.ports[0].label.find("本机") != std::string::npos);
    // P1-2: DDC dto.input resolves local anchored encoded port when rawInput <= 0.
    assert(adapted->displays[1].input == ((0x60u << 16) | 0x0Fu));

    // P1-2: rawInput matching a port's code takes precedence over isLocalAnchored.
    s.ddcInputCount = 3;
    s.ddcInputs[1].vcpOpcode = 0x60;
    s.ddcInputs[1].code = 0x11;
    s.ddcInputs[1].isLocalAnchored = false;
    std::wcsncpy(s.ddcInputs[1].label, L"HDMI 1", 23);
    s.ddcInputs[2].vcpOpcode = 0xF4;
    s.ddcInputs[2].code = 0x90;
    s.ddcInputs[2].isLocalAnchored = false;
    std::wcsncpy(s.ddcInputs[2].label, L"Custom", 23);
    s.source = 0x11;
    auto adaptedByCode = BuildFromTraySnapshot(s, 99u);
    assert(adaptedByCode.has_value());
    assert(adaptedByCode->displays[1].input == ((0x60u << 16) | 0x11u));

    // P1-2: exact encoded rawInput match selects custom VCP opcode port.
    s.source = static_cast<int>((0xF4u << 16) | 0x90u);
    auto adaptedByExact = BuildFromTraySnapshot(s, 99u);
    assert(adaptedByExact.has_value());
    assert(adaptedByExact->displays[1].input == ((0xF4u << 16) | 0x90u));
}

void TestUnpairedPhysicalDisplaysAndRouting()
{
    constexpr uint64_t kSession = 777u;

    // 1. Fresh install: zero configured monitors, no builtin panel, 1 active + 1 soft-disconnected unpaired smart display.
    TrayProtocol::Snapshot s{};
    s.monitorCount = 0;
    s.hasBuiltinDisplay = false;
    s.physicalDisplayCount = 2;
    s.syncInputSwitch = true;
    s.canSwapDisplayBindings = true;

    std::wcsncpy(s.physicalDisplays[0].stableKey, L"PHYS_SMART_1", 95);
    std::wcsncpy(s.physicalDisplays[0].title, L"Redmi G Pro 27U", 47);
    s.physicalDisplays[0].bounds = RECT{ 0, 0, 3840, 2160 };
    s.physicalDisplays[0].orientedWidthMm = 597.0;
    s.physicalDisplays[0].orientedHeightMm = 336.0;
    s.physicalDisplays[0].isPrimary = true;
    s.physicalDisplays[0].isBuiltin = false;
    s.physicalDisplays[0].isSmartMonitor = true;
    s.physicalDisplays[0].isHdrActive = true;
    s.physicalDisplays[0].isSoftDisconnected = false;
    s.physicalDisplays[0].manualDiagonalInches = 27.0;
    s.physicalDisplays[0].refreshRateHz = 160;

    std::wcsncpy(s.physicalDisplays[1].stableKey, L"PHYS_SMART_2", 95);
    std::wcsncpy(s.physicalDisplays[1].title, L"", 47); // empty title fallback check
    s.physicalDisplays[1].bounds = RECT{ 3840, 0, 3840 - 10, 1080 }; // negative width clamped to 0
    s.physicalDisplays[1].orientedWidthMm = 527.0;
    s.physicalDisplays[1].orientedHeightMm = 296.0;
    s.physicalDisplays[1].isPrimary = false;
    s.physicalDisplays[1].isBuiltin = false;
    s.physicalDisplays[1].isSmartMonitor = true;
    s.physicalDisplays[1].isSoftDisconnected = true;
    s.physicalDisplays[1].refreshRateHz = 144;

    auto adapted = BuildFromTraySnapshot(s, kSession);
    assert(adapted.has_value());
    assert(adapted->displays.size() == 2u);

    // Fix 2: activePhysicalCount == 1 -> sole remaining active screen has canOff == false,
    // while soft-disconnected screen STILL has off == true, canOff == true, and recovery status text!
    const auto& d0 = adapted->displays[0];
    assert(d0.slotIndex == -1);
    assert(!d0.builtin);
    assert(d0.stableId == "phys:PHYS_SMART_1");
    assert(d0.name == "Redmi G Pro 27U");
    assert(d0.width == 3840u && d0.height == 2160u);
    assert(d0.hz == 160u);
    assert(d0.mmW == 597u && d0.mmH == 336u);
    assert(d0.light == -1 && d0.input == 0u);
    assert(!d0.off && !d0.canOff);
    assert(!d0.writable && !d0.online && d0.isSmart && !d0.supportsDdcInput);
    assert(d0.channel == "智能背光 · 未配对");
    assert(d0.detail.kind == "display");
    assert(d0.detail.main && d0.detail.smart && !d0.detail.ddc && !d0.detail.connected);
    assert(d0.detail.hdr && d0.detail.hasTools);
    assert(d0.detail.sync && d0.detail.swap && !d0.detail.multi);
    assert(d0.detail.status == "未配对 · 请连接蓝牙或无线 ADB");
    assert(d0.detail.tools.inches == "27.0");

    const auto& d1 = adapted->displays[1];
    assert(d1.slotIndex == -1);
    assert(d1.stableId == "phys:PHYS_SMART_2");
    assert(d1.name == "外接显示器");
    assert(d1.width == 0u && d1.height == 1080u);
    assert(d1.hz == 144u);
    assert(d1.off && d1.canOff);
    assert(d1.detail.smart && d1.detail.hasTools);
    assert(d1.detail.status == "已软断开 · 点击可恢复连接");

    // 2. Routing commands to slotIndex == -1 targets never calls SelectDisplay(-1) or SetDisplayPower(-1, ...).
    DisplayBridge bridge;
    bridge.UpdateState(*adapted);
    const uint32_t gen = bridge.Generation();
    const uint32_t kPhys1 = bridge.Displays()[0].key;
    const uint32_t kPhys2 = bridge.Displays()[1].key;
    Wave1MockBackend backend;
    uint64_t req = 1u;
    auto send = [&](uint32_t key, std::string_view op, uint32_t val, std::string_view t1 = {}, std::string_view t2 = {}) {
        return bridge.HandleCommandJson(MakeCmd(1, kSession, gen, key, req++, op, val, t1, t2), backend, kSession);
    };

    assert(send(kPhys1, "select", 0).status == "ok");
    assert(backend.selectCalls == 0);

    assert(send(kPhys1, "scan", 0).status == "ok");
    assert(backend.displayOps.back().cmd.op == "scan");

    assert(send(kPhys1, "bind", 101).status == "ok");
    assert(backend.displayOps.back().cmd.op == "bind");
    assert(backend.displayOps.back().target.slotIndex == -1);
    assert(backend.displayOps.back().target.stableId == "phys:PHYS_SMART_1");

    assert(send(kPhys1, "pair", 0, "ABCD1234", "secret-token").status == "ok");
    assert(backend.displayOps.back().cmd.op == "pair");
    assert(backend.displayOps.back().target.smart);

    assert(send(kPhys1, "identify", 0).status == "ok");
    assert(backend.displayOps.back().cmd.op == "identify");
    assert(backend.displayOps.back().target.slotIndex == -1);

    assert(send(kPhys1, "profileName", 0, "Desk Smart").status == "ok");
    assert(backend.displayOps.back().cmd.op == "profileName");
    assert(backend.displayOps.back().cmd.text == "Desk Smart");

    assert(send(kPhys1, "inches", 0, "32.0").status == "ok");
    assert(backend.displayOps.back().cmd.op == "inches");
    assert(backend.displayOps.back().cmd.text == "32.0");

    // Sole active screen (activePhysicalCount == 1): power(0) returns "protected" (anti-headless guard)!
    assert(send(kPhys1, "power", 0).status == "protected");
    assert(backend.powerCalls == 0);
    assert(send(kPhys1, "power", 1).status == "denied"); // already awake

    // Power on on soft-disconnected screen (off == true, canOff == true, slotIndex == -1) routes to DispatchDisplayManagementCommand.
    assert(send(kPhys2, "power", 1).status == "ok");
    assert(backend.powerCalls == 0);
    assert(backend.displayOps.back().cmd.op == "power");
    assert(backend.displayOps.back().cmd.value == 1u);
    assert(backend.displayOps.back().target.stableId == "phys:PHYS_SMART_2");
    assert(send(kPhys2, "power", 0).status == "denied"); // already off

    // 2b. With 2 active + 1 soft-disconnected unpaired displays: active screens have canOff == true and power(0) dispatches.
    TrayProtocol::Snapshot twoActive = s;
    twoActive.physicalDisplayCount = 3;
    std::wcsncpy(twoActive.physicalDisplays[2].stableKey, L"PHYS_DDC_3", 95);
    std::wcsncpy(twoActive.physicalDisplays[2].title, L"Dell 4K", 47);
    twoActive.physicalDisplays[2].isSmartMonitor = false;
    twoActive.physicalDisplays[2].isSoftDisconnected = false;
    auto twoActiveAdapted = BuildFromTraySnapshot(twoActive, kSession);
    assert(twoActiveAdapted.has_value());
    assert(twoActiveAdapted->displays.size() == 3u);
    assert(!twoActiveAdapted->displays[0].off && twoActiveAdapted->displays[0].canOff);
    assert(twoActiveAdapted->displays[1].off && twoActiveAdapted->displays[1].canOff);
    assert(twoActiveAdapted->displays[1].detail.status == "已软断开 · 点击可恢复连接");
    assert(!twoActiveAdapted->displays[2].off && twoActiveAdapted->displays[2].canOff);
    assert(twoActiveAdapted->displays[2].detail.status == "未就绪");

    DisplayBridge bridge2;
    bridge2.UpdateState(*twoActiveAdapted);
    Wave1MockBackend backend2;
    auto pOffRes = bridge2.HandleCommandJson(
        MakeCmd(1, kSession, bridge2.Generation(), bridge2.Displays()[0].key, 1u, "power", 0u),
        backend2,
        kSession);
    assert(pOffRes.status == "ok");
    assert(backend2.powerCalls == 0);
    assert(backend2.displayOps.back().cmd.op == "power");
    assert(backend2.displayOps.back().cmd.value == 0u);
    assert(backend2.displayOps.back().target.stableId == "phys:PHYS_SMART_1");

    // 3. Single unpaired physical display: canOff == false, power(0) returns "protected".
    TrayProtocol::Snapshot single{};
    single.monitorCount = 0;
    single.hasBuiltinDisplay = false;
    single.physicalDisplayCount = 1;
    std::wcsncpy(single.physicalDisplays[0].stableKey, L"ONLY_ONE", 95);
    std::wcsncpy(single.physicalDisplays[0].title, L"Solo Smart", 47);
    single.physicalDisplays[0].isSmartMonitor = true;
    auto singleAdapted = BuildFromTraySnapshot(single, kSession);
    assert(singleAdapted.has_value());
    assert(singleAdapted->displays.size() == 1u);
    assert(!singleAdapted->displays[0].canOff);

    DisplayBridge singleBridge;
    singleBridge.UpdateState(*singleAdapted);
    Wave1MockBackend singleBackend;
    auto singleRes = singleBridge.HandleCommandJson(
        MakeCmd(1, kSession, singleBridge.Generation(), singleBridge.Displays()[0].key, 1u, "power", 0u),
        singleBackend,
        kSession);
    assert(singleRes.status == "protected");
    assert(singleBackend.powerCalls == 0);
    assert(singleBackend.displayOps.empty());

    // 4. Deduplication: skip configured monitor stableKey, zero-initialized stableKey, builtin, and duplicates.
    TrayProtocol::Snapshot dedup{};
    dedup.monitorCount = 1;
    dedup.hasBuiltinDisplay = true;
    std::wcsncpy(dedup.builtinDisplayName, L"Laptop Panel", 47);
    std::memcpy(dedup.monitors[0].id, "cfg-0", 6);
    std::wcsncpy(dedup.monitors[0].name, L"Configured", 39);
    std::wcsncpy(dedup.monitors[0].stableKey, L"BOUND_KEY", 95);
    dedup.monitors[0].backend = TrayProtocol::DisplayBackend::Smart;
    dedup.monitors[0].online = true;

    dedup.physicalDisplayCount = 6;
    std::wcsncpy(dedup.physicalDisplays[0].stableKey, L"BOUND_KEY", 95); // already configured
    dedup.physicalDisplays[0].isSmartMonitor = true;
    // physicalDisplays[1] left zero-initialized (empty stableKey)
    std::wcsncpy(dedup.physicalDisplays[2].stableKey, L"BUILTIN_KEY", 95); // builtin
    dedup.physicalDisplays[2].isBuiltin = true;
    std::wcsncpy(dedup.physicalDisplays[3].stableKey, L"FREE_DDC", 95); // non-smart unpaired
    std::wcsncpy(dedup.physicalDisplays[3].title, L"Dell U2723QE", 47);
    dedup.physicalDisplays[3].isSmartMonitor = false;
    dedup.physicalDisplays[3].forceAlphaOverlay = true;
    std::wcsncpy(dedup.physicalDisplays[4].stableKey, L"FREE_SMART", 95); // smart unpaired
    dedup.physicalDisplays[4].isSmartMonitor = true;
    std::wcsncpy(dedup.physicalDisplays[5].stableKey, L"FREE_SMART", 95); // duplicate physical key
    dedup.physicalDisplays[5].isSmartMonitor = true;

    auto dedupAdapted = BuildFromTraySnapshot(dedup, kSession);
    assert(dedupAdapted.has_value());
    assert(dedupAdapted->displays.size() == 4u); // cfg-0, builtin, FREE_DDC, FREE_SMART
    assert(dedupAdapted->displays[0].slotIndex == 0);
    assert(dedupAdapted->displays[1].builtin);
    assert(dedupAdapted->displays[2].stableId == "phys:FREE_DDC");
    assert(dedupAdapted->displays[2].channel == "外接显示器");
    assert(!dedupAdapted->displays[2].detail.smart && dedupAdapted->displays[2].detail.ddc);
    assert(dedupAdapted->displays[2].detail.status == "未就绪");
    assert(dedupAdapted->displays[2].detail.tools.alpha);
    assert(dedupAdapted->displays[3].stableId == "phys:FREE_SMART");
    assert(dedupAdapted->displays[3].detail.smart && !dedupAdapted->displays[3].detail.ddc);
}

void TestPhysicalDisplaySlotRefreshRatePropagation()
{
    TrayProtocol::Snapshot s{};
    s.monitorCount = 2;
    s.hasBuiltinDisplay = true;
    std::wcsncpy(s.builtinDisplayName, L"Laptop OLED", 47);

    std::memcpy(s.monitors[0].id, "smart-1", 8);
    std::wcsncpy(s.monitors[0].name, L"Redmi 27U", 39);
    std::wcsncpy(s.monitors[0].stableKey, L"KEY_BOUND_ACTIVE", 95);
    s.monitors[0].backend = TrayProtocol::DisplayBackend::Smart;
    s.monitors[0].online = true;

    std::memcpy(s.monitors[1].id, "ddc-2", 6);
    std::wcsncpy(s.monitors[1].name, L"Dell SoftOff", 39);
    std::wcsncpy(s.monitors[1].stableKey, L"KEY_BOUND_OFF", 95);
    s.monitors[1].backend = TrayProtocol::DisplayBackend::Ddc;
    s.monitors[1].online = false;
    s.monitors[1].isManualSoftDisconnected = true;

    s.physicalDisplayCount = 5;
    // Built-in panel with 120 Hz
    std::wcsncpy(s.physicalDisplays[0].stableKey, L"KEY_BUILTIN", 95);
    s.physicalDisplays[0].isBuiltin = true;
    s.physicalDisplays[0].refreshRateHz = 120;
    // Bound active monitor with 160 Hz
    std::wcsncpy(s.physicalDisplays[1].stableKey, L"KEY_BOUND_ACTIVE", 95);
    s.physicalDisplays[1].refreshRateHz = 160;
    // Bound soft-disconnected monitor with cached 165 Hz
    std::wcsncpy(s.physicalDisplays[2].stableKey, L"KEY_BOUND_OFF", 95);
    s.physicalDisplays[2].isSmartMonitor = false;
    s.physicalDisplays[2].isSoftDisconnected = true;
    s.physicalDisplays[2].refreshRateHz = 165;
    // Unpaired soft-disconnected physical display with cached 240 Hz
    std::wcsncpy(s.physicalDisplays[3].stableKey, L"KEY_UNPAIRED_OFF", 95);
    std::wcsncpy(s.physicalDisplays[3].title, L"Unpaired Off", 47);
    s.physicalDisplays[3].isSoftDisconnected = true;
    s.physicalDisplays[3].refreshRateHz = 240;
    // Unpaired physical display with negative / unknown refreshRateHz -> stays 0
    std::wcsncpy(s.physicalDisplays[4].stableKey, L"KEY_UNKNOWN_HZ", 95);
    std::wcsncpy(s.physicalDisplays[4].title, L"Unknown Hz", 47);
    s.physicalDisplays[4].refreshRateHz = -1;

    auto adapted = BuildFromTraySnapshot(s, 555u);
    assert(adapted.has_value());
    assert(adapted->displays.size() == 5u);

    // 0: bound active monitor
    assert(adapted->displays[0].slotIndex == 0);
    assert(adapted->displays[0].hz == 160u);
    // 1: bound soft-disconnected monitor
    assert(adapted->displays[1].slotIndex == 1);
    assert(adapted->displays[1].off);
    assert(adapted->displays[1].hz == 165u);
    // 2: built-in display
    assert(adapted->displays[2].builtin);
    assert(adapted->displays[2].hz == 120u);
    // 3: unpaired soft-disconnected physical display
    assert(adapted->displays[3].stableId == "phys:KEY_UNPAIRED_OFF");
    assert(adapted->displays[3].off);
    assert(adapted->displays[3].hz == 240u);
    // 4: negative refreshRateHz clamped to 0
    assert(adapted->displays[4].stableId == "phys:KEY_UNKNOWN_HZ");
    assert(adapted->displays[4].hz == 0u);
}

void TestOffHostSmartMonitorBrightnessAllowed()
{
    constexpr uint64_t kSession = 9901u;
    DisplayBridge bridge;
    Wave1MockBackend backend;

    DisplayDto smartOffHost{};
    smartOffHost.stableId = "smart-shared:KEY_SHARED";
    smartOffHost.slotIndex = 0;
    smartOffHost.name = "Mi Monitor (2)";
    smartOffHost.online = true;
    smartOffHost.off = true; // Soft-disconnected locally while active on peer host
    smartOffHost.isSmart = true;
    smartOffHost.light = 48;
    smartOffHost.detail.kind = "display";
    smartOffHost.detail.smart = true;

    DisplayDto ddcSoftOff{};
    ddcSoftOff.stableId = "ddc-off:KEY_DDC";
    ddcSoftOff.slotIndex = 1;
    ddcSoftOff.name = "DDC Monitor";
    ddcSoftOff.online = true;
    ddcSoftOff.off = true;
    ddcSoftOff.light = 50;
    ddcSoftOff.detail.kind = "display";
    ddcSoftOff.detail.smart = false;
    ddcSoftOff.detail.ddc = true;

    SnapshotBuildInput in{};
    in.session = kSession;
    in.displays = { smartOffHost, ddcSoftOff };
    bridge.UpdateState(in);

    const uint32_t gen = bridge.Generation();
    const uint32_t smartKey = bridge.Displays()[0].key;
    const uint32_t ddcKey = bridge.Displays()[1].key;

    // Smart monitor off-host (online via BLE/ADB while local video is soft-off) MUST allow brightness
    auto smartRes = bridge.HandleCommandJson(
        MakeCmd(1, kSession, gen, smartKey, 101u, "light", 77u),
        backend,
        kSession);
    assert(smartRes.status == "ok");
    assert(smartRes.ack == 101u);

    // Non-smart DDC monitor that is soft-off MUST still be denied
    auto ddcRes = bridge.HandleCommandJson(
        MakeCmd(1, kSession, gen, ddcKey, 102u, "light", 66u),
        backend,
        kSession);
    assert(ddcRes.status == "denied");
    assert(ddcRes.ack == 102u);
}

void TestUnpairedSmartMonitorSoftwareFallback()
{
    constexpr uint64_t kSession = 9902u;
    TrayProtocol::Snapshot s{};
    s.monitorCount = 4;
    s.selectedMonitor = 0;
    s.backlight = 64;
    s.pictureMode = 2;
    s.localDimming = 3;
    s.ddcInputCount = 1;
    s.ddcInputs[0].vcpOpcode = 0x60;
    s.ddcInputs[0].code = 0x0F;
    std::wcsncpy(s.ddcInputs[0].label, L"DP", 23);

    // 0: Unpaired smart monitor (XMI27B3) running Tier 3 SoftwareGamma fallback
    std::memcpy(s.monitors[0].id, "ext:XMI_GAMMA", 14);
    std::wcsncpy(s.monitors[0].name, L"Redmi G Pro 27U", 39);
    std::wcsncpy(s.monitors[0].stableKey, L"KEY_UNPAIRED_GAMMA", 95);
    s.monitors[0].online = true;
    s.monitors[0].liveLight = 64;
    s.monitors[0].backend = TrayProtocol::DisplayBackend::SoftwareGamma;
    s.monitors[0].controlTier = TrayProtocol::DisplayControlTier::Tier3SoftwareGamma;
    s.monitors[0].supportsDdcInput = true;

    // 1: Unpaired smart monitor running Tier 2 DDC/CI fallback (awake)
    std::memcpy(s.monitors[1].id, "ext:XMI_DDC", 12);
    std::wcsncpy(s.monitors[1].name, L"Redmi 27U DDC", 39);
    std::wcsncpy(s.monitors[1].stableKey, L"KEY_UNPAIRED_DDC", 95);
    s.monitors[1].online = true;
    s.monitors[1].liveLight = 72;
    s.monitors[1].backend = TrayProtocol::DisplayBackend::Ddc;
    s.monitors[1].controlTier = TrayProtocol::DisplayControlTier::Tier2Ddc;

    // 2: Unpaired smart monitor running Tier 4 Alpha fallback, currently soft-off
    std::memcpy(s.monitors[2].id, "ext:XMI_OFF", 12);
    std::wcsncpy(s.monitors[2].name, L"Redmi 27U Off", 39);
    std::wcsncpy(s.monitors[2].stableKey, L"KEY_UNPAIRED_OFF", 95);
    s.monitors[2].online = true;
    s.monitors[2].liveLight = 50;
    s.monitors[2].isManualSoftDisconnected = true;
    s.monitors[2].forceAlphaOverlay = true;
    s.monitors[2].backend = TrayProtocol::DisplayBackend::SoftwareGamma;
    s.monitors[2].controlTier = TrayProtocol::DisplayControlTier::Tier4AlphaOverlay;

    // 3: Paired smart monitor currently off-host (soft-off locally, BLE/ADB online)
    std::memcpy(s.monitors[3].id, "smart-paired", 13);
    std::wcsncpy(s.monitors[3].name, L"Paired 27U", 39);
    std::wcsncpy(s.monitors[3].stableKey, L"KEY_PAIRED_OFFHOST", 95);
    s.monitors[3].online = true;
    s.monitors[3].liveLight = 80;
    s.monitors[3].isAutoSoftDisconnected = true;
    s.monitors[3].backend = TrayProtocol::DisplayBackend::Smart;
    s.monitors[3].controlTier = TrayProtocol::DisplayControlTier::Tier1Smart;

    s.physicalDisplayCount = 4;
    std::wcsncpy(s.physicalDisplays[0].stableKey, L"KEY_UNPAIRED_GAMMA", 95);
    s.physicalDisplays[0].isSmartMonitor = true;
    s.physicalDisplays[0].bounds = { 0, 0, 3840, 2160 };
    s.physicalDisplays[0].manualDiagonalInches = 27.0;

    std::wcsncpy(s.physicalDisplays[1].stableKey, L"KEY_UNPAIRED_DDC", 95);
    s.physicalDisplays[1].isSmartMonitor = true;
    s.physicalDisplays[1].bounds = { 3840, 0, 7680, 2160 };

    std::wcsncpy(s.physicalDisplays[2].stableKey, L"KEY_UNPAIRED_OFF", 95);
    s.physicalDisplays[2].isSmartMonitor = true;
    s.physicalDisplays[2].isSoftDisconnected = true;

    std::wcsncpy(s.physicalDisplays[3].stableKey, L"KEY_PAIRED_OFFHOST", 95);
    s.physicalDisplays[3].isSmartMonitor = true;
    s.physicalDisplays[3].isSoftDisconnected = true;

    auto adapted = BuildFromTraySnapshot(s, kSession);
    assert(adapted.has_value());
    assert(adapted->displays.size() == 4u);

    // Verify slot 0: Unpaired smart monitor on SoftwareGamma fallback
    const auto& d0 = adapted->displays[0];
    assert(!d0.isSmart);
    assert(d0.online);
    assert(!d0.off);
    assert(d0.slotIndex == 0);
    assert(d0.light == 64);
    assert(d0.channel == "软件亮度 · Gamma");
    assert(d0.detail.smart);
    assert(!d0.detail.ddc);
    assert(!d0.detail.connected);
    assert(d0.detail.hasTools);
    assert(d0.detail.picture == -1);
    assert(d0.detail.dimming == -1);
    assert(d0.detail.tools.ports.empty());
    assert(d0.detail.tools.inches == "27.0");

    // Verify slot 1: Unpaired smart monitor on DDC/CI fallback
    const auto& d1 = adapted->displays[1];
    assert(!d1.isSmart);
    assert(d1.slotIndex == 1);
    assert(d1.channel == "DDC/CI");
    assert(d1.detail.smart);
    assert(!d1.detail.ddc);
    assert(!d1.detail.connected);
    assert(d1.detail.hasTools);

    // Verify slot 2: Unpaired smart monitor on Alpha Overlay fallback, soft-off
    const auto& d2 = adapted->displays[2];
    assert(!d2.isSmart);
    assert(d2.off);
    assert(d2.light == -1);
    assert(d2.channel == "软件亮度 · 遮罩");
    assert(d2.detail.smart);
    assert(!d2.detail.ddc);
    assert(!d2.detail.connected);

    // Verify slot 3: Paired off-host smart monitor
    const auto& d3 = adapted->displays[3];
    assert(d3.isSmart);
    assert(d3.online);
    assert(d3.off);
    assert(d3.detail.smart);
    assert(d3.detail.connected);

    DisplayBridge bridge;
    bridge.UpdateState(*adapted);
    Wave1MockBackend backend;
    const uint32_t gen = bridge.Generation();

    // Awake unpaired smart fallback allows light
    auto resAwake = bridge.HandleCommandJson(
        MakeCmd(1, kSession, gen, bridge.Displays()[0].key, 201u, "light", 55u),
        backend,
        kSession);
    assert(resAwake.status == "ok");
    assert(resAwake.ack == 201u);

    // Smart-only picture command is denied on unpaired smart fallback (connected == false)
    auto resPic = bridge.HandleCommandJson(
        MakeCmd(1, kSession, gen, bridge.Displays()[0].key, 202u, "picture", 1u),
        backend,
        kSession);
    assert(resPic.status == "denied");

    // Soft-off unpaired smart fallback MUST deny light
    auto resOff = bridge.HandleCommandJson(
        MakeCmd(1, kSession, gen, bridge.Displays()[2].key, 203u, "light", 40u),
        backend,
        kSession);
    assert(resOff.status == "denied");
    assert(resOff.ack == 203u);

    // Paired off-host smart monitor (isSmart == true && off == true) MUST still allow light
    auto resPaired = bridge.HandleCommandJson(
        MakeCmd(1, kSession, gen, bridge.Displays()[3].key, 204u, "light", 85u),
        backend,
        kSession);
    assert(resPaired.status == "ok");
    assert(resPaired.ack == 204u);
}


DisplayModeOptionDto MakeMode(uint32_t w, uint32_t h, std::vector<uint16_t> rates, bool active)
{
    DisplayModeOptionDto m{};
    m.id = ((w & 0x7FFFu) << 16) | ((h & 0x7FFFu) << 1);
    m.w = w;
    m.h = h;
    m.pxW = w;
    m.pxH = h;
    m.hidpi = false;
    m.rates = std::move(rates);
    m.active = active;
    return m;
}

DisplayDto MakeModeDisplay(const char* id, int slot, bool builtin, bool off, bool online)
{
    DisplayDto d{};
    d.stableId = id;
    d.slotIndex = slot;
    d.monitorId = std::string("m-") + id;
    d.name = id;
    d.builtin = builtin;
    d.width = 3840;
    d.height = 2160;
    d.hz = 160;
    d.online = online;
    d.off = off;
    d.writable = online;
    d.canRotate = !builtin && !off;
    d.rotation = 90;
    d.modes = {
        MakeMode(3840, 2160, { 160, 144, 120, 60 }, true),
        MakeMode(2560, 1440, { 144, 60 }, false),
        MakeMode(1920, 1080, { 60 }, false),
    };
    return d;
}

size_t CountOccurrences(const std::string& hay, std::string_view needle)
{
    size_t n = 0;
    for (size_t pos = hay.find(needle); pos != std::string::npos; pos = hay.find(needle, pos + needle.size())) ++n;
    return n;
}

void TestRotationModeRefreshRateSnapshotAndWhitelist()
{
    constexpr uint64_t kSession = 4242u;
    SnapshotBuildInput input{};
    input.session = kSession;
    input.selectedSlot = 0;
    input.physicalDisplayCount = 4;
    input.displays.push_back(MakeModeDisplay("ext-a", 0, false, false, true));    // 0: external smart online
    input.displays.push_back(MakeModeDisplay("builtin", -1, true, false, true));  // 1: builtin
    input.displays.push_back(MakeModeDisplay("ext-off", 1, false, true, true));   // 2: external soft-off
    // 3: offline profile (kind="offline", width/height = 0)
    {
        DisplayDto d = MakeModeDisplay("ext-offline", 2, false, false, false);
        d.detail.kind = "offline";
        d.width = 0;
        d.height = 0;
        input.displays.push_back(std::move(d));
    }
    // 4: no active flag -> current mode resolved by (width, height); 2560x1440 @ {144, 60}
    {
        DisplayDto d = MakeModeDisplay("ext-b", 3, false, false, true);
        d.width = 2560;
        d.height = 1440;
        d.hz = 144;
        d.rotation = 0;
        for (auto& m : d.modes) m.active = false;
        input.displays.push_back(std::move(d));
    }
    // 5: external online without any enumerated modes
    {
        DisplayDto d = MakeModeDisplay("ext-nomodes", 4, false, false, true);
        d.modes.clear();
        d.rotation = 0;
        input.displays.push_back(std::move(d));
    }
    // 6: unpaired active physical display (phys:..., online=false because no ADB/DDC channel, active video mode)
    {
        DisplayDto d = MakeModeDisplay("phys:ext-unpaired", -1, false, false, false);
        d.rotation = 0;
        input.displays.push_back(std::move(d));
    }
    input.physicalDisplayCount = 7;

    DisplayBridge bridge;
    bridge.UpdateState(input);
    const uint32_t gen = bridge.Generation();
    assert(bridge.Displays().size() == 7u);
    const uint32_t kExt = bridge.Displays()[0].key;
    const uint32_t kBuiltin = bridge.Displays()[1].key;
    const uint32_t kOff = bridge.Displays()[2].key;
    const uint32_t kOffline = bridge.Displays()[3].key;
    const uint32_t kNoActive = bridge.Displays()[4].key;
    const uint32_t kNoModes = bridge.Displays()[5].key;
    const uint32_t kUnpairedPhys = bridge.Displays()[6].key;

    // Snapshot serialization of rotation / canRotate / modes.
    auto snap = bridge.BuildSnapshotJson();
    assert(snap.has_value() && IsValidJson(*snap));
    assert(snap->size() <= kMaxGpuiSnapshotJsonBytes);
    assert(snap->find(R"("rotation":90,"canRotate":true,"modes":[{"id":)") != std::string::npos);
    assert(snap->find(R"("w":3840,"h":2160,"pxW":3840,"pxH":2160,"hidpi":false,"rates":[160,144,120,60],"active":true})") != std::string::npos);
    assert(snap->find(R"("rotation":0,"canRotate":true,"detail":)") != std::string::npos); // ext-nomodes: no "modes" key at all
    assert(snap->find(R"("rotation":90,"canRotate":false,"modes":[)") != std::string::npos); // builtin
    assert(CountOccurrences(*snap, "\"modes\":") == 6u);

    Wave1MockBackend backend;
    uint64_t req = 1u;
    auto send = [&](uint32_t key, std::string_view op, uint32_t val, std::string_view t1 = {}, std::string_view t2 = {}) {
        return bridge.HandleCommandJson(MakeCmd(1, kSession, gen, key, req++, op, val, t1, t2), backend, kSession);
    };

    // rotation: allowed on online external physical display for 0/90/180/270 only.
    for (uint32_t deg : { 0u, 90u, 180u, 270u })
    {
        assert(send(kExt, "rotation", deg).status == "ok");
        assert(backend.displayOps.back().hasTarget && backend.displayOps.back().cmd.op == "rotation");
        assert(backend.displayOps.back().cmd.value == deg && backend.displayOps.back().target.key == kExt);
    }
    size_t const opsAfterRotation = backend.displayOps.size();
    assert(send(kExt, "rotation", 45).status == "denied");
    assert(send(kExt, "rotation", 360).status == "denied");
    assert(send(kExt, "rotation", 91).status == "denied");
    assert(send(kExt, "rotation", 90, "x").status == "denied");
    assert(send(kExt, "rotation", 90, {}, "y").status == "denied");
    assert(send(kBuiltin, "rotation", 90).status == "denied");
    assert(send(kOff, "rotation", 90).status == "denied");
    assert(send(kOffline, "rotation", 90).status == "denied");
    assert(send(99999, "rotation", 90).status == "denied");
    assert(backend.displayOps.size() == opsAfterRotation);

    // displayMode: id must exist in the target's modes.
    uint32_t const mode1440 = bridge.Displays()[0].dto.modes[1].id;
    assert(send(kExt, "displayMode", mode1440).status == "ok");
    assert(backend.displayOps.back().cmd.op == "displayMode" && backend.displayOps.back().cmd.value == mode1440);
    size_t const opsAfterMode = backend.displayOps.size();
    assert(send(kExt, "displayMode", 0).status == "denied");
    assert(send(kExt, "displayMode", 12345).status == "denied");
    assert(send(kExt, "displayMode", mode1440, "x").status == "denied");
    assert(send(kNoModes, "displayMode", mode1440).status == "denied");
    assert(send(kOff, "displayMode", mode1440).status == "denied");
    assert(send(kOffline, "displayMode", mode1440).status == "denied");
    assert(send(kBuiltin, "displayMode", mode1440).status == "ok"); // builtin may change its own mode
    assert(backend.displayOps.size() == opsAfterMode + 1u);

    // refreshRate: hz must exist in the active mode's rates (or the mode matching width x height).
    assert(send(kExt, "refreshRate", 144).status == "ok");
    assert(send(kExt, "refreshRate", 60).status == "ok");
    assert(send(kExt, "refreshRate", 160).status == "ok");
    assert(send(kExt, "refreshRate", 30).status == "denied");   // not in 3840x2160 rates
    assert(send(kExt, "refreshRate", 0).status == "denied");
    assert(send(kExt, "refreshRate", 144, "x").status == "denied");
    assert(send(kNoActive, "refreshRate", 144).status == "ok"); // resolved via current (2560, 1440)
    assert(send(kNoActive, "refreshRate", 160).status == "denied"); // 160 only exists in the 4K mode
    assert(send(kNoModes, "refreshRate", 60).status == "denied");
    assert(send(kOff, "refreshRate", 60).status == "denied");
    assert(send(kOffline, "refreshRate", 60).status == "denied");

    // Unpaired active physical display (online=false, active video mode) MUST allow rotation/displayMode/refreshRate.
    assert(send(kUnpairedPhys, "rotation", 90).status == "ok");
    assert(send(kUnpairedPhys, "displayMode", mode1440).status == "ok");
    assert(send(kUnpairedPhys, "refreshRate", 144).status == "ok");
}

void TestModesSnapshotCapsAndSizeLimit()
{
    constexpr uint64_t kSession = 5150u;
    SnapshotBuildInput input{};
    input.session = kSession;
    input.selectedSlot = 0;
    for (int i = 0; i < 8; ++i)
    {
        DisplayDto d = MakeModeDisplay(("cap-" + std::to_string(i)).c_str(), i, false, false, true);
        d.modes.clear();
        for (uint32_t m = 0; m < 40u; ++m)
        {
            std::vector<uint16_t> rates;
            for (uint16_t r = 0; r < 30u; ++r) rates.push_back(static_cast<uint16_t>(240u - r));
            d.modes.push_back(MakeMode(3840u - m * 16u, 2160u - m * 9u, std::move(rates), m == 0u));
        }
        d.rotation = 450; // normalized to 90 on the wire
        input.displays.push_back(std::move(d));
    }
    input.physicalDisplayCount = 8;
    DisplayBridge bridge;
    bridge.UpdateState(input);
    auto snap = bridge.BuildSnapshotJson();
    assert(snap.has_value() && IsValidJson(*snap));
    assert(snap->size() <= kMaxGpuiSnapshotJsonBytes);
    // 24 modes per display, 16 rates per mode.
    assert(CountOccurrences(*snap, "\"pxW\":") == 8u * 24u);
    assert(CountOccurrences(*snap, "\"hidpi\":false") == 8u * 24u);
    assert(CountOccurrences(*snap, "\"rates\":[240,239,238,237,236,235,234,233,232,231,230,229,228,227,226,225]") == 8u * 24u);
    assert(CountOccurrences(*snap, "\"rotation\":90") == 8u);
}

} // namespace

int main()
{
    TestCommandJsonTextFieldsAndBounds();
    TestToolsSerializationAll20FieldsAndCaps();
    TestCatalogueAndAllG4Ops();
    TestCatalogOverflowAndTrayToolsMapping();
    TestUnpairedPhysicalDisplaysAndRouting();
    TestPhysicalDisplaySlotRefreshRatePropagation();
    TestOffHostSmartMonitorBrightnessAllowed();
    TestUnpairedSmartMonitorSoftwareFallback();
    TestHardwareInputWithoutDesktop();
    TestRotationModeRefreshRateSnapshotAndWhitelist();
    TestModesSnapshotCapsAndSizeLimit();
    std::printf("test_wave1_displays: all 11 suites passed\n");
    return 0;
}
