#include "bridge_arrangement.hpp"
#include "bridge_displays.hpp"
#include "bridge_preferences.hpp"
#include "ipc_protocol.hpp"

#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <fstream>
#include <sstream>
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

CommandJson MakeCmd(std::string_view op, uint32_t key, uint32_t value)
{
    CommandJson c{};
    c.version = kProtocolVersion;
    c.session = 100u;
    c.generation = 1u;
    c.key = key;
    c.request = 1u;
    c.op = std::string(op);
    c.value = value;
    return c;
}

void TestPreferenceLevelDetailAndTargetRect()
{
    PreferencesController ctrl;

    // 1. Legacy 7-argument call omits detail and targetRect in JSON.
    assert(ctrl.PresentLevel("Redmi 27U", 72, false, false, false, false, true));
    {
        JsonWriter w;
        SerializePreferencesSection(w, ctrl.LastState());
        const std::string json = w.Take();
        assert(StrictJsonValidator(json).Validate());
        assert(json.find("\"label\":\"Redmi 27U\"") != std::string::npos);
        assert(json.find("\"value\":72") != std::string::npos);
        assert(json.find("\"detail\":") == std::string::npos);
        assert(json.find("\"targetRect\":") == std::string::npos);
        assert(!ExtractLevelTargetRectFromSnapshotJson(json).has_value());
    }

    // 2. Extended 9-argument call serializes detail and targetRect (including negative multi-monitor coords).
    const std::array<int32_t, 4> leftMonitorRect{ -2560, -140, 0, 1300 };
    assert(ctrl.PresentLevel(
        "Dell U2723QE",
        64,
        false,
        false,
        false,
        false,
        true,
        "来自 MacBook 同步",
        leftMonitorRect));
    {
        JsonWriter w;
        SerializePreferencesSection(w, ctrl.LastState());
        const std::string json = w.Take();
        assert(StrictJsonValidator(json).Validate());
        assert(json.find("\"detail\":\"来自 MacBook 同步\"") != std::string::npos);
        assert(json.find("\"targetRect\":[-2560,-140,0,1300]") != std::string::npos);

        auto parsed = ExtractLevelTargetRectFromSnapshotJson(json);
        assert(parsed.has_value());
        assert(*parsed == leftMonitorRect);
    }

    // 3. ExtractLevelTargetRectFromSnapshotJson handles decoy strings, null level, and degenerate rects.
    {
        const std::string decoy =
            R"({"displays":[{"name":"fake \"level\":{\"targetRect\":[1,2,3,4]}"}],"preferences":{"level":{"label":"ok","value":50,"volume":false,"muted":false,"targetRect":[1920,0,3840,1080]}}})";
        auto parsed = ExtractLevelTargetRectFromSnapshotJson(decoy);
        assert(parsed.has_value());
        assert((*parsed == std::array<int32_t, 4>{ 1920, 0, 3840, 1080 }));
    }
    {
        const std::string nullLevel = R"({"preferences":{"level":null}})";
        assert(!ExtractLevelTargetRectFromSnapshotJson(nullLevel).has_value());
    }
    {
        const std::string emptyRect =
            R"({"preferences":{"level":{"label":"x","value":10,"volume":false,"muted":false,"targetRect":[100,100,100,200]}}})";
        assert(!ExtractLevelTargetRectFromSnapshotJson(emptyRect).has_value());
    }
    ctrl.DismissLevel();
    {
        JsonWriter w;
        SerializePreferencesSection(w, ctrl.LastState());
        assert(!ExtractLevelTargetRectFromSnapshotJson(w.Take()).has_value());
    }
}

struct Wave5ArrangementHost final : IArrangementHost
{
    bool IdentifyAllScreens() override { return true; }
    bool SetLocalSeamWarp(bool) override { return true; }
    bool StartCalibration() override { return true; }
    bool FinishCalibration() override { return true; }
    bool CancelCalibration() override { return true; }
    bool IsPeerConnected() const override { return true; }
    std::string LocalHostId() const override { return "win-host"; }
    bool CanStartCalibration() const override { return true; }
    bool IsCalibrationActive() const override { return false; }
    bool IsCalibrationInitiator() const override { return false; }
    bool ApplyAndCommitLayout(const std::vector<LayoutPlacementMm>&, bool, bool) override { return true; }

    TopologyActivateResult nextResult{ TopologyActivateResult::Ok };
    uint32_t lastPortId{ 0u };
    uint32_t lastMode{ 0u };
    int activateExCalls{ 0 };

    uint32_t lastLightMonitorId{ 0u };
    uint32_t lastLightValue{ 0u };
    int lightCalls{ 0 };
    bool nextLightOk{ true };

    TopologyActivateResult TopologyActivateEx(uint32_t portId, uint32_t mode) override
    {
        ++activateExCalls;
        lastPortId = portId;
        lastMode = mode;
        return nextResult;
    }

    bool TopologyLight(uint32_t monitorId, uint32_t value) override
    {
        ++lightCalls;
        lastLightMonitorId = monitorId;
        lastLightValue = value;
        return nextLightOk;
    }
};

struct LegacyArrangementHost final : IArrangementHost
{
    bool IdentifyAllScreens() override { return true; }
    bool SetLocalSeamWarp(bool) override { return true; }
    bool StartCalibration() override { return true; }
    bool FinishCalibration() override { return true; }
    bool CancelCalibration() override { return true; }
    bool IsPeerConnected() const override { return false; }
    std::string LocalHostId() const override { return "win-host"; }
    bool CanStartCalibration() const override { return false; }
    bool IsCalibrationActive() const override { return false; }
    bool IsCalibrationInitiator() const override { return false; }
    bool ApplyAndCommitLayout(const std::vector<LayoutPlacementMm>&, bool, bool) override { return true; }

    bool nextOk{ true };
    bool nextProtected{ false };
    bool TopologyActivate(uint32_t, bool& outProtected) override
    {
        outProtected = nextProtected;
        return nextOk;
    }
};

void TestTopologySwitchCapabilitiesAndCommands()
{
    // 1. TopoMonitorDto serializes hardwareSwitchKind, needsSmartPairing, remoteLight cleanly.
    ArrangementStateDto state{};
    TopologyStateDto topo{};
    TopoMonitorDto m1{};
    m1.id = 1u;
    m1.name = "Redmi 27U";
    m1.hardwareSwitchKind = "smart";
    m1.needsSmartPairing = false;
    m1.remoteLight = 84;

    TopoMonitorDto m2{};
    m2.id = 2u;
    m2.name = "Unpaired Smart";
    m2.hardwareSwitchKind = "invalid_garbage"; // must normalize to "none"
    m2.needsSmartPairing = true;
    m2.remoteLight = -1;

    TopoMonitorDto m3{};
    m3.id = 3u;
    m3.name = "Peer DDC";
    m3.hardwareSwitchKind = "peerDdc";
    m3.remoteLight = 150; // must clamp to 100

    topo.monitors = { m1, m2, m3 };
    state.topology = topo;

    JsonWriter w;
    SerializeArrangementSection(w, state);
    const std::string json = w.Take();
    assert(StrictJsonValidator(json).Validate());
    assert(json.find("\"hardwareSwitchKind\":\"smart\"") != std::string::npos);
    assert(json.find("\"needsSmartPairing\":false") != std::string::npos);
    assert(json.find("\"remoteLight\":84") != std::string::npos);
    assert(json.find("\"hardwareSwitchKind\":\"none\"") != std::string::npos);
    assert(json.find("\"needsSmartPairing\":true") != std::string::npos);
    assert(json.find("\"remoteLight\":-1") != std::string::npos);
    assert(json.find("\"hardwareSwitchKind\":\"peerDdc\"") != std::string::npos);
    assert(json.find("\"remoteLight\":100") != std::string::npos);

    // 2. ArrangementController handles layout.topo.activate value 1 & 2, switchUnavailable, and layout.topo.light.
    ArrangementController ctrl;
    Wave5ArrangementHost host;

    assert(ctrl.HandleCommand(MakeCmd("layout.topo.activate", 101u, 1u), host) == "ok");
    assert(host.activateExCalls == 1 && host.lastPortId == 101u && host.lastMode == 1u);

    assert(ctrl.HandleCommand(MakeCmd("layout.topo.activate", 102u, 2u), host) == "ok");
    assert(host.activateExCalls == 2 && host.lastPortId == 102u && host.lastMode == 2u);

    host.nextResult = TopologyActivateResult::SwitchUnavailable;
    assert(ctrl.HandleCommand(MakeCmd("layout.topo.activate", 103u, 1u), host) == "switchUnavailable");

    host.nextResult = TopologyActivateResult::Protected;
    assert(ctrl.HandleCommand(MakeCmd("layout.topo.activate", 103u, 1u), host) == "protected");

    host.nextResult = TopologyActivateResult::Denied;
    assert(ctrl.HandleCommand(MakeCmd("layout.topo.activate", 103u, 1u), host) == "layoutDenied");

    assert(ctrl.HandleCommand(MakeCmd("layout.topo.activate", 103u, 0u), host) == "layoutDenied");
    assert(ctrl.HandleCommand(MakeCmd("layout.topo.activate", 103u, 3u), host) == "layoutDenied");
    assert(ctrl.HandleCommand(MakeCmd("layout.topo.activate", 0u, 1u), host) == "layoutDenied");

    assert(ctrl.HandleCommand(MakeCmd("layout.topo.light", 42u, 65u), host) == "ok");
    assert(host.lightCalls == 1 && host.lastLightMonitorId == 42u && host.lastLightValue == 65u);
    assert(ctrl.HandleCommand(MakeCmd("layout.topo.light", 42u, 100u), host) == "ok");
    assert(ctrl.HandleCommand(MakeCmd("layout.topo.light", 0u, 50u), host) == "denied");
    assert(ctrl.HandleCommand(MakeCmd("layout.topo.light", 42u, 101u), host) == "denied");
    host.nextLightOk = false;
    assert(ctrl.HandleCommand(MakeCmd("layout.topo.light", 42u, 50u), host) == "denied");

    // 3. Legacy IArrangementHost overriding only TopologyActivate still works via default TopologyActivateEx.
    LegacyArrangementHost legacyHost;
    assert(ctrl.HandleCommand(MakeCmd("layout.topo.activate", 10u, 1u), legacyHost) == "ok");
    legacyHost.nextOk = false;
    legacyHost.nextProtected = true;
    assert(ctrl.HandleCommand(MakeCmd("layout.topo.activate", 10u, 2u), legacyHost) == "protected");
    legacyHost.nextProtected = false;
    assert(ctrl.HandleCommand(MakeCmd("layout.topo.activate", 10u, 1u), legacyHost) == "layoutDenied");

    // 4. End-to-end DisplayBridge preserves "switchUnavailable" result token without downgrading to "denied".
    struct BridgeBackend final : IHostBackend
    {
        ArrangementController& ctrl;
        Wave5ArrangementHost& arrHost;
        BridgeBackend(ArrangementController& c, Wave5ArrangementHost& h) : ctrl(c), arrHost(h) {}
        bool SelectDisplay(int) override { return true; }
        bool SetBrightness(int, int) override { return true; }
        bool SetBuiltinBrightness(int) override { return true; }
        bool SwitchInput(int, bool, uint32_t) override { return true; }
        bool SetDisplayPower(int, bool) override { return true; }
        bool RefreshDisplays() override { return true; }
        bool WakeAllDisplays() override { return true; }
        std::string DispatchArrangementCommandResult(const CommandJson& cmd) override
        {
            return ctrl.HandleCommand(cmd, arrHost);
        }
    };

    DisplayBridge bridge;
    SnapshotBuildInput in{};
    in.session = 777u;
    bridge.UpdateState(in);
    BridgeBackend backend(ctrl, host);

    host.nextResult = TopologyActivateResult::SwitchUnavailable;
    CommandJson c1 = MakeCmd("layout.topo.activate", 201u, 1u);
    c1.session = 777u;
    c1.generation = bridge.Generation();
    c1.request = 1u;
    auto res1 = bridge.HandleCommandJson(*BuildCommandJson(c1), backend, 777u);
    assert(res1.status == "switchUnavailable");

    host.nextLightOk = true;
    CommandJson c2 = MakeCmd("layout.topo.light", 42u, 73u);
    c2.session = 777u;
    c2.generation = bridge.Generation();
    c2.request = 2u;
    auto res2 = bridge.HandleCommandJson(*BuildCommandJson(c2), backend, 777u);
    assert(res2.status == "ok");
    assert(host.lastLightMonitorId == 42u && host.lastLightValue == 73u);
}

void TestStandaloneVsPeerOnlineCanOffProtection()
{
    TrayProtocol::Snapshot s{};
    s.monitorCount = 1;
    s.selectedMonitor = 0;
    s.physicalDisplayCount = 1;
    std::snprintf(s.monitors[0].id, sizeof(s.monitors[0].id), "mon-1");
    std::wcsncpy(s.monitors[0].name, L"Redmi 27U", 39);
    std::wcsncpy(s.monitors[0].stableKey, L"KEY_1", 95);
    s.monitors[0].online = true;
    std::wcsncpy(s.physicalDisplays[0].stableKey, L"KEY_1", 95);
    s.physicalDisplays[0].bounds = RECT{ 0, 0, 3840, 2160 };
    s.physicalDisplays[0].isSoftDisconnected = false;

    // 1. Standalone offline with sole remaining active screen -> canOff == false (protected).
    s.peerControlConnected = false;
    s.peerStatus = TrayProtocol::PeerLinkStatus::Disconnected;
    auto standalone = BuildFromTraySnapshot(s, 100u);
    assert(standalone.has_value());
    assert(standalone->displays.size() == 1u);
    assert(!standalone->displays[0].canOff);

    // 2. Peer online with 1 local active screen -> canOff == true (no false anti-headless lock).
    s.peerControlConnected = true;
    s.peerStatus = TrayProtocol::PeerLinkStatus::Connected;
    auto online = BuildFromTraySnapshot(s, 100u);
    assert(online.has_value());
    assert(online->displays.size() == 1u);
    assert(online->displays[0].canOff);
}

std::string ReadHostCppSource()
{
    const char* candidates[] = {
        "ui-gpui/windows/host.cpp",
        "../host.cpp",
        "host.cpp",
    };
    for (const char* path : candidates)
    {
        std::ifstream in(path, std::ios::binary);
        if (in.is_open())
        {
            std::ostringstream ss;
            ss << in.rdbuf();
            return ss.str();
        }
    }
    assert(false && "Could not locate ui-gpui/windows/host.cpp for static contract checks");
    return {};
}

void TestHostCppStaticSourceContract()
{
    const std::string src = ReadHostCppSource();
    assert(!src.empty());

    // 1. DirectComposition windows MUST NEVER call SetLayeredWindowAttributes or OR in WS_EX_LAYERED.
    assert(src.find("SetLayeredWindowAttributes") == std::string::npos);
    assert(src.find("| WS_EX_LAYERED") == std::string::npos);
    assert(src.find("WS_EX_LAYERED |") == std::string::npos);
    assert(src.find("& ~WS_EX_LAYERED") != std::string::npos);

    // 2. Deterministic window titles preserved for TrayMemory.ps1 contract.
    assert(src.find("L\"MiDisplay Panel\"") != std::string::npos);
    assert(src.find("L\"MiDisplay HUD\"") != std::string::npos);
    assert(src.find("L\"MiDisplay Notice\"") != std::string::npos);

    // 3. Dynamic Shcore.dll GetDpiForMonitor lookup (zero hard shcore.lib link dependency).
    assert(src.find("L\"Shcore.dll\"") != std::string::npos);
    assert(src.find("\"GetDpiForMonitor\"") != std::string::npos);

    // 4. clipPopup handles role == 16 with exact 21.0f DPI-scaled radius.
    const size_t clipPos = src.find("bool clipPopup(");
    assert(clipPos != std::string::npos);
    const size_t clipEnd = src.find("\n}\n", clipPos);
    assert(clipEnd != std::string::npos);
    const std::string_view clipBody = std::string_view(src).substr(clipPos, clipEnd - clipPos);
    assert(clipBody.find("role == 16") != std::string_view::npos);
    assert(clipBody.find("21.0f") != std::string_view::npos);

    // 5. configure() checks:
    const size_t cfgPos = src.find("void configure(HWND win, unsigned role)");
    assert(cfgPos != std::string::npos);
    const size_t cfgEnd = src.find("LRESULT CALLBACK receive(", cfgPos);
    assert(cfgEnd != std::string::npos);
    const std::string_view cfgBody = std::string_view(src).substr(cfgPos, cfgEnd - cfgPos);

    // 5a. role == 16 sets WS_EX_NOACTIVATE, NEVER WS_EX_TRANSPARENT, and positions on primary work area.
    const size_t role16Pos = cfgBody.find("else if (role == 16)");
    assert(role16Pos != std::string_view::npos);
    const size_t setPosCall = cfgBody.find("SetWindowPos(", role16Pos);
    assert(setPosCall != std::string_view::npos);
    const std::string_view role16Block = cfgBody.substr(role16Pos, setPosCall - role16Pos);
    assert(role16Block.find("WS_EX_NOACTIVATE") != std::string_view::npos);
    assert(role16Block.find("WS_EX_TRANSPARENT") == std::string_view::npos);
    assert(role16Block.find("MONITOR_DEFAULTTOPRIMARY") != std::string_view::npos);
    assert(role16Block.find("MulDiv(347,") != std::string_view::npos);
    assert(role16Block.find("MulDiv(77,") != std::string_view::npos);

    // 5b. role == 3 uses MonitorFromRect + cursor fallback, and SetWindowPos runs strictly BEFORE clipPopup(win, 3) & clipPopup(win, 16).
    const size_t role3Pos = cfgBody.find("else if (role == 3)");
    assert(role3Pos != std::string_view::npos);
    const size_t role4Pos = cfgBody.find("else if (role == 4)", role3Pos);
    assert(role4Pos != std::string_view::npos);
    const std::string_view role3Block = cfgBody.substr(role3Pos, role4Pos - role3Pos);
    assert(role3Block.find("WS_EX_NOACTIVATE | WS_EX_TRANSPARENT") != std::string_view::npos);
    assert(role3Block.find("MonitorFromRect") != std::string_view::npos);
    assert(role3Block.find("GetCursorPos") != std::string_view::npos);
    assert(role3Block.find("MulDiv(316,") != std::string_view::npos);
    assert(role3Block.find("MulDiv(68,") != std::string_view::npos);

    const size_t clipHudPos = cfgBody.find("clipPopup(win, 3)", setPosCall);
    const size_t clipNoticePos = cfgBody.find("clipPopup(win, 16)", setPosCall);
    assert(clipHudPos != std::string_view::npos && clipHudPos > setPosCall);
    assert(clipNoticePos != std::string_view::npos && clipNoticePos > setPosCall);
}

} // namespace

int main()
{
    TestPreferenceLevelDetailAndTargetRect();
    TestTopologySwitchCapabilitiesAndCommands();
    TestStandaloneVsPeerOnlineCanOffProtection();
    TestHostCppStaticSourceContract();
    std::printf("test_wave5_switch_hud: ALL PASSED\n");
    return 0;
}
