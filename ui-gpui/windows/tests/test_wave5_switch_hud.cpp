#include "bridge_arrangement.hpp"
#include "bridge_displays.hpp"
#include "bridge_preferences.hpp"
#include "ipc_protocol.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <optional>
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
        assert(json.find("\"inputService\":") == std::string::npos);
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
    std::string identifyResult{ "ok" };
    std::string IdentifyAllScreens(std::vector<DisplayIdentify::Request> const&) override { return identifyResult; }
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
    std::string IdentifyAllScreens(std::vector<DisplayIdentify::Request> const&) override { return "ok"; }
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

    host.identifyResult = "identifyPeerUnavailable";
    CommandJson identify = MakeCmd("layout.identify", 0u, 0u);
    identify.session = 777u;
    identify.generation = bridge.Generation();
    identify.request = 3u;
    identify.identify = {{4u, 0u, 2u, "竖屏"}};
    auto result = bridge.HandleCommandJson(*BuildCommandJson(identify), backend, 777u);
    assert(result.status == "identifyPeerUnavailable");
    assert(bridge.BuildSnapshotJson()->find(R"("result":"identifyPeerUnavailable")") != std::string::npos);
}

template <size_t N>
void CopyWide(wchar_t (&dst)[N], wchar_t const* src) noexcept
{
    static_assert(N > 0);
    size_t i = 0;
    if (src)
    {
        for (; i + 1 < N && src[i] != L'\0'; ++i)
        {
            dst[i] = src[i];
        }
    }
    dst[i] = L'\0';
}

void TestStandaloneVsPeerOnlineCanOffProtection()
{
    TrayProtocol::Snapshot s{};
    s.monitorCount = 1;
    s.selectedMonitor = 0;
    s.physicalDisplayCount = 1;
    std::snprintf(s.monitors[0].id, sizeof(s.monitors[0].id), "mon-1");
    CopyWide(s.monitors[0].name, L"Redmi 27U");
    CopyWide(s.monitors[0].stableKey, L"KEY_1");
    s.monitors[0].online = true;
    CopyWide(s.physicalDisplays[0].stableKey, L"KEY_1");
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

std::optional<std::string> ReadTextNormalized(std::filesystem::path const& p)
{
    std::ifstream in(p, std::ios::binary);
    if (!in.is_open()) return std::nullopt;
    std::ostringstream ss;
    ss << in.rdbuf();
    std::string s = ss.str();
    s.erase(std::remove(s.begin(), s.end(), '\r'), s.end());
    return s;
}

std::string ReadHostCppSource()
{
    const std::filesystem::path candidates[] = {
        std::filesystem::path(__FILE__).parent_path().parent_path() / "host.cpp",
        std::filesystem::path("windows/host.cpp"),
        std::filesystem::path("ui-gpui/windows/host.cpp"),
        std::filesystem::path("../host.cpp"),
        std::filesystem::path("host.cpp"),
    };
    for (const auto& path : candidates)
    {
        if (auto text = ReadTextNormalized(path))
        {
            return std::move(*text);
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
    assert(clipBody.find("21.0f * md_ui_scale() * dpi") != std::string_view::npos);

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
    assert(role16Block.find("~(WS_CAPTION | WS_THICKFRAME)") != std::string_view::npos);
    assert(role16Block.find("| WS_POPUP") != std::string_view::npos);
    assert(role16Block.find("SWP_FRAMECHANGED") != std::string_view::npos);
    assert(role16Block.find("WS_EX_NOACTIVATE") != std::string_view::npos);
    assert(role16Block.find("WS_EX_TRANSPARENT") == std::string_view::npos);
    assert(role16Block.find("MONITOR_DEFAULTTOPRIMARY") != std::string_view::npos);
    assert(role16Block.find("pixelsPerUnit = md_ui_scale() * targetDpi / 96.f") != std::string_view::npos);
    assert(role16Block.find("std::lround(347.f * pixelsPerUnit)") != std::string_view::npos);
    assert(role16Block.find("std::lround(77.f * pixelsPerUnit)") != std::string_view::npos);

    // 5b. role == 3 uses MonitorFromRect + cursor fallback, and SetWindowPos runs strictly BEFORE clipPopup(win, 3) & clipPopup(win, 16).
    const size_t role3Pos = cfgBody.find("else if (role == 3)");
    assert(role3Pos != std::string_view::npos);
    const size_t role4Pos = cfgBody.find("else if (role == 4)", role3Pos);
    assert(role4Pos != std::string_view::npos);
    const std::string_view role3Block = cfgBody.substr(role3Pos, role4Pos - role3Pos);
    // SetWindowPos supplies the capsule size, so the frame must not consume it.
    assert(role3Block.find("~(WS_CAPTION | WS_THICKFRAME)") != std::string_view::npos);
    assert(role3Block.find("| WS_POPUP") != std::string_view::npos);
    assert(role3Block.find("SWP_FRAMECHANGED") != std::string_view::npos);
    assert(role3Block.find("WS_EX_NOACTIVATE | WS_EX_TRANSPARENT") != std::string_view::npos);
    assert(role3Block.find("MonitorFromRect") != std::string_view::npos);
    assert(role3Block.find("GetCursorPos") != std::string_view::npos);
    assert(role3Block.find("pixelsPerUnit = md_ui_scale() * targetDpi / 96.f") != std::string_view::npos);
    assert(role3Block.find("std::lround(356.f * pixelsPerUnit)") != std::string_view::npos);
    assert(role3Block.find("std::lround(68.f * pixelsPerUnit)") != std::string_view::npos);

    const size_t clipHudPos = cfgBody.find("clipPopup(win, 3)", setPosCall);
    const size_t clipNoticePos = cfgBody.find("clipPopup(win, 16)", setPosCall);
    assert(clipHudPos != std::string_view::npos && clipHudPos > setPosCall);
    assert(clipNoticePos != std::string_view::npos && clipNoticePos > setPosCall);
}

std::string ReadRepoFile(std::string_view relPath)
{
    const std::filesystem::path rel(relPath);
    const std::filesystem::path candidates[] = {
        std::filesystem::path(__FILE__).parent_path().parent_path().parent_path().parent_path() / rel,
        rel,
        std::filesystem::path("..") / rel,
        std::filesystem::path("../..") / rel,
        std::filesystem::path("../../..") / rel,
    };
    for (const auto& path : candidates)
    {
        if (auto text = ReadTextNormalized(path))
        {
            return std::move(*text);
        }
    }
    assert(false && "Could not locate repository source file for static contract checks");
    return {};
}

void TestWindowsAppLayerStaticSourceContracts()
{
    // 1. AppState.cpp contracts
    {
        const std::string appSrc = ReadRepoFile("windows/AppState.cpp");
        assert(!appSrc.empty());

        // 1a. BuildResolvedPhysicalTopology passes pairedSmartMonitorIds & pairedSmartLocalDisplayKeys (P1-1)
        const size_t buildTopoPos = appSrc.find("AppState::BuildResolvedPhysicalTopology() const");
        assert(buildTopoPos != std::string::npos);
        const size_t buildTopoEnd = appSrc.find("\nvoid AppState::PruneStaleUndoMergeGroupId", buildTopoPos);
        assert(buildTopoEnd != std::string::npos);
        const std::string_view buildTopoBody = std::string_view(appSrc).substr(buildTopoPos, buildTopoEnd - buildTopoPos);
        assert(buildTopoBody.find("pairedSmartMonitorIds") != std::string_view::npos);
        assert(buildTopoBody.find("pairedSmartLocalDisplayKeys") != std::string_view::npos);
        assert(buildTopoBody.find("physicalDisplayKey") != std::string_view::npos);
        assert(buildTopoBody.find("pinnedDisplayKey") != std::string_view::npos);
        assert(buildTopoBody.find("linkedDisplayKey") != std::string_view::npos);

        // 1b. HandlePhysicalTopologyActivate has NO WillOsSoftDisconnectHitAntiHeadless rejection/rollback,
        // handles mode=1 SwitchUnavailable & mode=2 manual attribution (passing isManualAttributionOnly to ActivatePort),
        // and commits 0x11 BEFORE Reconcile.
        const size_t actPos = appSrc.find("AppState::HandlePhysicalTopologyActivate(\n    std::string const& monitorKey,\n    std::string const& portId,\n    uint32_t mode");
        assert(actPos != std::string::npos);
        const size_t actEnd = appSrc.find("\nbool AppState::HandlePhysicalTopologyPortLabel", actPos);
        assert(actEnd != std::string::npos);
        const std::string_view actBody = std::string_view(appSrc).substr(actPos, actEnd - actPos);
        assert(actBody.find("WillOsSoftDisconnectHitAntiHeadless") == std::string_view::npos);
        assert(actBody.find("return PhysicalTopologyActivateOutcome::Protected") == std::string_view::npos);
        assert(actBody.find("HardwareSwitchKind::None") != std::string_view::npos);
        assert(actBody.find("SwitchUnavailable") != std::string_view::npos);
        assert(actBody.find("PhysicalTopology::ActivatePort(") != std::string_view::npos);
        const size_t activatePortPos = actBody.find("PhysicalTopology::ActivatePort(");
        const size_t commitPos = actBody.find("CommitPhysicalTopology(");
        const size_t reconcilePos = actBody.find("ReconcilePhysicalTopologyActivePorts(");
        assert(activatePortPos != std::string_view::npos && commitPos != std::string_view::npos
            && reconcilePos != std::string_view::npos && activatePortPos < commitPos && commitPos < reconcilePos);
        const std::string_view activatePortCall = actBody.substr(activatePortPos, commitPos - activatePortPos);
        assert(activatePortCall.find("isManualAttributionOnly") != std::string_view::npos);

        // 1b2. SharedLayoutSync passes m_physicalTopology.manualAttributionOnly to ReconcilePhysicalTopologyActivePorts (P0-2)
        const size_t slsPos = appSrc.find("case PeerProtocol::PeerMessageType::SharedLayoutSync:");
        assert(slsPos != std::string::npos);
        const size_t slsEnd = appSrc.find("case PeerProtocol::PeerMessageType::CalibrationStateSync:", slsPos);
        assert(slsEnd != std::string::npos);
        const std::string_view slsBody = std::string_view(appSrc).substr(slsPos, slsEnd - slsPos);
        assert(slsBody.find("m_physicalTopology.manualAttributionOnly") != std::string_view::npos);

        // 1c. P0-1: SwitchDdcInputForEntry forwards WriteCallback onComplete; TryHardwareSwitchForPhysicalPort defers local DDC
        // via PendingLocalDdcSwitch (gated by isLocalInitiated); ReconcilePhysicalTopologyActivePorts skips non-Smart on !isLocalInitiated,
        // defers local DDC soft-disconnect into m_pendingLocalDdcSwitches, and HandlePendingLocalDdcSwitchComplete gates on revision + ok.
        const size_t swDdcPos = appSrc.find("void AppState::SwitchDdcInputForEntry(");
        assert(swDdcPos != std::string::npos);
        const size_t swDdcEnd = appSrc.find("\nvoid AppState::SwitchAllDisplaysInput(", swDdcPos);
        assert(swDdcEnd != std::string::npos);
        const std::string_view swDdcBody = std::string_view(appSrc).substr(swDdcPos, swDdcEnd - swDdcPos);
        assert(swDdcBody.find("DdcMonitor::WriteCallback onComplete") != std::string_view::npos);
        assert(swDdcBody.find("SetInputSourceSpecAsync(") != std::string_view::npos);

        const size_t tryHwPos = appSrc.find("AppState::TryHardwareSwitchForPhysicalPort(");
        assert(tryHwPos != std::string::npos);
        const size_t recPos = appSrc.find("AppState::ReconcilePhysicalTopologyActivePorts(", tryHwPos);
        assert(recPos != std::string::npos);
        const std::string_view tryHwBody = std::string_view(appSrc).substr(tryHwPos, recPos - tryHwPos);
        assert(tryHwBody.find("HardwareSwitchDispatchKind::PendingLocalDdcSwitch") != std::string_view::npos);
        assert(tryHwBody.find("SwitchDdcInputForEntry(") == std::string_view::npos);

        const size_t recEnd = appSrc.find("\nbool AppState::HandlePhysicalTopologyMerge", recPos);
        assert(recEnd != std::string::npos);
        const std::string_view recBody = std::string_view(appSrc).substr(recPos, recEnd - recPos);
        assert(recBody.find("CanExecuteOsSoftDisconnectForSwitch(") != std::string_view::npos);
        assert(recBody.find("m_pendingDdcRelays[") != std::string_view::npos);
        assert(recBody.find("m_pendingLocalDdcSwitches[") != std::string_view::npos);
        assert(recBody.find("HandlePendingLocalDdcSwitchComplete(") != std::string_view::npos);
        assert(recBody.find("HardwareSwitchKind::Smart") != std::string_view::npos);
        assert(recBody.find("shouldRollback") == std::string_view::npos);

        const size_t localDdcDonePos = appSrc.find("void AppState::HandlePendingLocalDdcSwitchComplete(");
        assert(localDdcDonePos != std::string::npos);
        const size_t localDdcDoneEnd = appSrc.find("\nstd::optional<AppState::RelayPullBackCandidate>", localDdcDonePos);
        assert(localDdcDoneEnd != std::string::npos);
        const std::string_view localDdcDoneBody = std::string_view(appSrc).substr(localDdcDonePos, localDdcDoneEnd - localDdcDonePos);
        assert(localDdcDoneBody.find("m_physicalTopology.revision != pending.revision") != std::string_view::npos);
        assert(localDdcDoneBody.find("WillOsSoftDisconnectHitAntiHeadless") != std::string_view::npos);
        assert(localDdcDoneBody.find("SetDisplaySoftDisconnectedByKey(") != std::string_view::npos);
        assert(localDdcDoneBody.find("BuildAntiHeadlessRollbackConfig(") != std::string_view::npos);

        // 1d. Incoming 0x12 checks ddcInputSupported & smart monitors -> replies "ddc_unsupported";
        // after 0x13(ok:true), conditionally executes local soft-disconnect when !activeOnLocal & !manualAttributionOnly (P0-1).
        const size_t ddcReqPos = appSrc.find("void AppState::HandleIncomingDdcRelayRequest(");
        assert(ddcReqPos != std::string::npos);
        const size_t ddcReqEnd = appSrc.find("\nvoid AppState::HandleIncomingDdcRelayAck(", ddcReqPos);
        assert(ddcReqEnd != std::string::npos);
        const std::string_view ddcReqBody = std::string_view(appSrc).substr(ddcReqPos, ddcReqEnd - ddcReqPos);
        assert(ddcReqBody.find("ddc_unsupported") != std::string_view::npos);
        assert(ddcReqBody.find("ddcInputSupported") != std::string_view::npos);
        assert(ddcReqBody.find("IsConfigurableSmartMonitor") != std::string_view::npos);
        const size_t sendAckPos = ddcReqBody.find("SerializeDdcRelayAck(ack)");
        const size_t postAckSoftDiscPos = ddcReqBody.find("SetDisplaySoftDisconnectedByKey(");
        assert(sendAckPos != std::string_view::npos && postAckSoftDiscPos != std::string_view::npos
            && sendAckPos < postAckSoftDiscPos);
        assert(ddcReqBody.find("manualAttributionOnly") != std::string_view::npos);
        assert(ddcReqBody.find("WillOsSoftDisconnectHitAntiHeadless") != std::string_view::npos);

        // 1e. Incoming 0x13 verifies topology revision match before deferred disconnect or rollback
        const size_t ddcAckEnd = appSrc.find("\nvoid AppState::HandlePendingDdcRelayTimeout(", ddcReqEnd);
        assert(ddcAckEnd != std::string::npos);
        const std::string_view ddcAckBody = std::string_view(appSrc).substr(ddcReqEnd, ddcAckEnd - ddcReqEnd);
        assert(ddcAckBody.find("m_physicalTopology.revision != ctx.revision") != std::string_view::npos);
        assert(ddcAckBody.find("RollbackPendingDdcRelay") != std::string_view::npos);

        // 1f. PeerMessageType 0x16 DisplayBrightnessStep & 0x17 DisplayBrightnessHud dispatched + P1-3 peer BLE relay
        assert(appSrc.find("case PeerProtocol::PeerMessageType::DisplayBrightnessStep:") != std::string::npos);
        assert(appSrc.find("case PeerProtocol::PeerMessageType::DisplayBrightnessHud:") != std::string::npos);
        assert(appSrc.find("HandleIncomingDisplayBrightnessStep") != std::string::npos);
        assert(appSrc.find("HandleIncomingDisplayBrightnessHud") != std::string::npos);
        const size_t stepFnPos = appSrc.find("void AppState::HandleIncomingDisplayBrightnessStep(");
        assert(stepFnPos != std::string::npos);
        const size_t stepFnEnd = appSrc.find("\nvoid AppState::HandleIncomingDisplayBrightnessHud(", stepFnPos);
        assert(stepFnEnd != std::string::npos);
        const std::string_view stepFnBody = std::string_view(appSrc).substr(stepFnPos, stepFnEnd - stepFnPos);
        assert(stepFnBody.find("FindPeerSmartRelayForMonitor(") != std::string_view::npos);
        assert(stepFnBody.find("relayStep.relayExecutionOnly = true;") != std::string_view::npos);
        assert(stepFnBody.find("SendDisplayBrightnessStep(relayStep)") != std::string_view::npos);

        // 1g. CursorScreen has NO fallback to selected/ActiveEntryShared and supports targetBuiltin
        const size_t cursorCasePos = appSrc.find("case Hotkeys::ControlTargetMode::CursorScreen:");
        assert(cursorCasePos != std::string::npos);
        const size_t cursorCaseEnd = appSrc.find("\nAppState::RoutedTarget AppState::ResolveBrightnessTarget", cursorCasePos);
        assert(cursorCaseEnd != std::string::npos);
        const std::string_view cursorBody = std::string_view(appSrc).substr(cursorCasePos, cursorCaseEnd - cursorCasePos);
        assert(cursorBody.find("result.entries.push_back(selected)") == std::string_view::npos);
        assert(cursorBody.find("ActiveEntryShared()") == std::string_view::npos);
        assert(cursorBody.find("result.targetBuiltin = true;") != std::string_view::npos);
        assert(cursorBody.find("FindPeerSmartRelayForMonitor") != std::string_view::npos);

        // 1h. HandleBrightnessKeyDown guards PooledRemoteFocus & handles targetBuiltin
        const size_t brightDownPos = appSrc.find("void AppState::HandleBrightnessKeyDown(");
        assert(brightDownPos != std::string::npos);
        const size_t brightDownEnd = appSrc.find("\nvoid AppState::HandleBrightnessKeyUp(", brightDownPos);
        assert(brightDownEnd != std::string::npos);
        const std::string_view brightDownBody = std::string_view(appSrc).substr(brightDownPos, brightDownEnd - brightDownPos);
        assert(brightDownBody.find("IsSoftKvmRemoteFocusActive()") != std::string_view::npos);
        assert(brightDownBody.find("route.targetBuiltin") != std::string_view::npos);
        assert(brightDownBody.find("SetBuiltinBrightness(") != std::string_view::npos);
        assert(brightDownBody.find("PublishBuiltinBrightnessHud(") != std::string_view::npos);
    }

    // 2. SoftKvmEngine.cpp contracts
    {
        const std::string kvmSrc = ReadRepoFile("windows/SoftKvmEngine.cpp");
        assert(!kvmSrc.empty());
        const size_t firstMatch = kvmSrc.find("MatchRemoteBrightnessHotkey(");
        assert(firstMatch != std::string::npos);
        // Must appear in BOTH KeyboardHookProc AND ProcessRelayedHooks!
        const size_t secondMatch = kvmSrc.find("MatchRemoteBrightnessHotkey(", firstMatch + 64u);
        assert(secondMatch != std::string::npos);
        assert(kvmSrc.find("onRemoteBrightnessKey") != std::string::npos);
        assert(kvmSrc.find("Engine::SetBrightnessHotkeyMatcher(") != std::string::npos);
    }

    // 3. TrayHost.cpp contracts
    {
        const std::string traySrc = ReadRepoFile("windows/TrayHost.cpp");
        assert(!traySrc.empty());

        // 3a. TopoMonitorDto fills new fields
        assert(traySrc.find("md.hardwareSwitchKind =") != std::string::npos);
        assert(traySrc.find("md.needsSmartPairing =") != std::string::npos);
        assert(traySrc.find("md.remoteLight =") != std::string::npos);

        // 3b. IArrangementHost implements TopologyActivateEx & TopologyLight (never returning Protected on switch)
        const size_t actExPos = traySrc.find("TopologyActivateResult TopologyActivateEx(");
        assert(actExPos != std::string::npos);
        const size_t topoLightPos = traySrc.find("bool TopologyLight(", actExPos);
        assert(topoLightPos != std::string::npos);
        const std::string_view actExBody = std::string_view(traySrc).substr(actExPos, topoLightPos - actExPos);
        assert(actExBody.find("TopologyActivateResult::SwitchUnavailable") != std::string_view::npos);
        assert(actExBody.find("TopologyActivateResult::Protected") == std::string_view::npos);
        assert(traySrc.find("app.HandleTopologyLight(") != std::string::npos);

        // 3c. UI slider SetBrightness & SetBuiltinBrightness trigger HUD publishing
        assert(traySrc.find("app.SetBrightnessForSlot(") != std::string::npos);
        assert(traySrc.find("app.PublishSliderBrightnessHud(") != std::string::npos);
        assert(traySrc.find("app.PublishBuiltinBrightnessHud(") != std::string::npos);

        // 3d. HandleHudFeedback passes optTargetRect and synchronously calls SendSnapshot() BEFORE Show(View::Hud) / Show(View::Notice)
        const size_t hudFnPos = traySrc.find("void HandleHudFeedback()");
        assert(hudFnPos != std::string::npos);
        const size_t hudFnEnd = traySrc.find("\n        void HandleUserNotice(", hudFnPos);
        assert(hudFnEnd != std::string::npos);
        const std::string_view hudBody = std::string_view(traySrc).substr(hudFnPos, hudFnEnd - hudFnPos);
        assert(hudBody.find("hudHasTargetRect") != std::string_view::npos);
        assert(hudBody.find("optTargetRect") != std::string_view::npos);
        const size_t syncSnapHud = hudBody.find("SendSnapshot()");
        const size_t showHudPos = hudBody.find("Show(View::Hud)");
        assert(syncSnapHud != std::string_view::npos && showHudPos != std::string_view::npos && syncSnapHud < showHudPos);
        const size_t syncSnapNotice = hudBody.find("SendSnapshot()", showHudPos);
        const size_t showNoticePos = hudBody.find("Show(View::Notice)", showHudPos);
        assert(syncSnapNotice != std::string_view::npos && showNoticePos != std::string_view::npos && syncSnapNotice < showNoticePos);

        // 3e. ApplyActiveHotkeys binds default F14/F15 & updates SoftKvm brightness matcher
        const size_t hkPos = traySrc.find("void ApplyActiveHotkeys()");
        assert(hkPos != std::string::npos);
        const size_t hkEnd = traySrc.find("\n        void StartHotkeys()", hkPos);
        assert(hkEnd != std::string::npos);
        const std::string_view hkBody = std::string_view(traySrc).substr(hkPos, hkEnd - hkPos);
        assert(hkBody.find("SoftKvm::kVkF14") != std::string_view::npos);
        assert(hkBody.find("SoftKvm::kVkF15") != std::string_view::npos);
        assert(hkBody.find("SetSoftKvmBrightnessHotkeyMatcher") != std::string_view::npos);

        // 3f. P1-2: PrefsAdapter::PreviewHud resets HudAutoHideTimer, writes Level (without targetRect),
        // synchronously calls SendSnapshot() BEFORE Show(View::PreviewHud)
        const size_t prevHudPos = traySrc.find("bool PreviewHud() override");
        assert(prevHudPos != std::string::npos);
        const size_t prevNoticePos = traySrc.find("bool PreviewNotice() override", prevHudPos);
        assert(prevNoticePos != std::string::npos);
        const std::string_view prevHudBody = std::string_view(traySrc).substr(prevHudPos, prevNoticePos - prevHudPos);
        const size_t killTimerPos = prevHudBody.find("KillTimer(");
        const size_t presentPos = prevHudBody.find("PresentLevel(\"亮度预览\", 72, false, false, false, false, true)");
        const size_t setTimerPos = prevHudBody.find("SetTimer(");
        const size_t snapPos = prevHudBody.find("SendSnapshot()");
        const size_t showPrevPos = prevHudBody.find("Show(View::PreviewHud)");
        assert(killTimerPos != std::string_view::npos);
        assert(presentPos != std::string_view::npos && presentPos > killTimerPos);
        assert(setTimerPos != std::string_view::npos && setTimerPos > presentPos);
        assert(snapPos != std::string_view::npos && snapPos > setTimerPos);
        assert(showPrevPos != std::string_view::npos && showPrevPos > snapPos);
        assert(prevHudBody.find("HudAutoHideTimer") != std::string_view::npos);
    }
}

} // namespace

int main()
{
    TestPreferenceLevelDetailAndTargetRect();
    TestTopologySwitchCapabilitiesAndCommands();
    TestStandaloneVsPeerOnlineCanOffProtection();
    TestHostCppStaticSourceContract();
    TestWindowsAppLayerStaticSourceContracts();
    std::printf("test_wave5_switch_hud: ALL PASSED\n");
    return 0;
}
