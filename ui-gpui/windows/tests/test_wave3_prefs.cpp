#include "bridge_arrangement.hpp"
#include "bridge_displays.hpp"
#include "bridge_preferences.hpp"
#include "ipc_protocol.hpp"

#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace
{

using namespace MiDisplay::GpuiIpc;

// Minimal strict RFC 8259 JSON validator verifying escaping, syntax, and UTF-8 structural validity.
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
        if ((b & 0x80u) == 0u) i += 1u;
        else if ((b & 0xE0u) == 0xC0u) i += 2u;
        else if ((b & 0xF0u) == 0xE0u) i += 3u;
        else if ((b & 0xF8u) == 0xF0u) i += 4u;
        else i += 1u;
        ++count;
    }
    assert(i == s.size());
    return count;
}

std::string SerializePrefs(const PreferencesStateDto& dto)
{
    JsonWriter w;
    SerializePreferencesSection(w, dto);
    std::string json = w.Take();
    assert(IsValidJson(json));
    return json;
}

CommandJson MakePrefCmd(
    std::string_view op,
    uint32_t value = 0u,
    std::string_view text = {},
    uint64_t req = 1u)
{
    CommandJson cmd{};
    cmd.version = kProtocolVersion;
    cmd.session = 4242u;
    cmd.generation = 1u;
    cmd.key = 0u;
    cmd.request = req;
    cmd.op = std::string(op);
    cmd.value = value;
    cmd.text = std::string(text);
    return cmd;
}

struct MockPreferencesBackend final : IPreferencesBackend
{
    std::vector<std::string> calls;
    bool returnValue{ true };
    std::string lastTargetKey;
    std::string lastHotkeySpec;
    bool lastHotkeyIsUp{ false };
    std::string lastExportPath;
    bool lastBoolValue{ false };

    bool RefreshSystemStatus() override
    {
        calls.push_back("refresh");
        return returnValue;
    }
    bool SetLaunchAtLogin(bool enabled) override
    {
        lastBoolValue = enabled;
        calls.push_back(enabled ? "login:1" : "login:0");
        return returnValue;
    }
    bool OpenStartupSettings() override
    {
        calls.push_back("approval");
        return returnValue;
    }
    bool SetCaptureBrightnessKeys(bool enabled) override
    {
        lastBoolValue = enabled;
        calls.push_back(enabled ? "brightness:1" : "brightness:0");
        return returnValue;
    }
    bool SetScrollReverse(bool trackpad, bool enabled) override
    {
        lastBoolValue = enabled;
        calls.push_back(trackpad ? "trackpadReverse" : "wheelReverse");
        return returnValue;
    }
    bool SetBrightnessTarget(std::string_view targetKey) override
    {
        lastTargetKey = std::string(targetKey);
        calls.push_back("target:" + lastTargetKey);
        return returnValue;
    }
    bool RecordBrightnessHotkey(bool isUp, std::string_view capturedSpec) override
    {
        lastHotkeyIsUp = isUp;
        lastHotkeySpec = std::string(capturedSpec);
        calls.push_back(std::string(isUp ? "recordUp:" : "recordDown:") + lastHotkeySpec);
        return returnValue;
    }
    bool ClearBrightnessHotkey(bool isUp) override
    {
        lastHotkeyIsUp = isUp;
        calls.push_back(isUp ? "clearUp" : "clearDown");
        return returnValue;
    }
    bool SetHudEnabled(bool enabled) override
    {
        lastBoolValue = enabled;
        calls.push_back(enabled ? "hud:1" : "hud:0");
        return returnValue;
    }
    bool SetFilesNoticeEnabled(bool enabled) override
    {
        lastBoolValue = enabled;
        calls.push_back(enabled ? "files:1" : "files:0");
        return returnValue;
    }
    bool SetDevicesNoticeEnabled(bool enabled) override
    {
        lastBoolValue = enabled;
        calls.push_back(enabled ? "devices:1" : "devices:0");
        return returnValue;
    }
    bool ConfigureInputServiceAccess() override
    {
        calls.push_back("access");
        return returnValue;
    }
    bool OpenBluetoothSettings() override
    {
        calls.push_back("bluetooth");
        return returnValue;
    }
    bool AllowFirewallRules() override
    {
        calls.push_back("network");
        return returnValue;
    }
    bool SetDebugLogging(bool enabled) override
    {
        lastBoolValue = enabled;
        calls.push_back(enabled ? "debug:1" : "debug:0");
        return returnValue;
    }
    bool OpenLogsFolder() override
    {
        calls.push_back("logs");
        return returnValue;
    }
    bool ExportCombinedLog(std::string_view targetPath) override
    {
        lastExportPath = std::string(targetPath);
        calls.push_back("export:" + lastExportPath);
        return returnValue;
    }
    bool ClearLogs() override
    {
        calls.push_back("clear");
        return returnValue;
    }
    bool CheckForUpdates() override
    {
        calls.push_back("check");
        return returnValue;
    }
    bool InstallAvailableUpdate() override
    {
        calls.push_back("install");
        return returnValue;
    }
    bool CancelUpdateDownload() override
    {
        calls.push_back("cancel");
        return returnValue;
    }
    bool PreviewHud() override
    {
        calls.push_back("preview");
        return returnValue;
    }
    bool PreviewNotice() override
    {
        calls.push_back("test");
        return returnValue;
    }
};

struct HostAdapter final : IHostBackend
{
    PreferencesController* controller{ nullptr };
    IPreferencesBackend* prefsBackend{ nullptr };

    bool SelectDisplay(int) override { return false; }
    bool SetBrightness(int, int) override { return false; }
    bool SetBuiltinBrightness(int) override { return false; }
    bool SwitchInput(int, bool, uint32_t) override { return false; }
    bool SetDisplayPower(int, bool) override { return false; }
    bool RefreshDisplays() override { return false; }
    bool WakeAllDisplays() override { return false; }

    std::string DispatchPreferencesCommandResult(const CommandJson& cmd) override
    {
        return controller->HandleCommand(cmd, *prefsBackend);
    }
};

void TestFormatAbiAndEngineDiagnostics()
{
    assert(FormatAbiVersion(0x00010000u) == "1.0 (0x00010000)");
    assert(FormatAbiVersion(0x00000000u) == "0.0 (0x00000000)");
    assert(FormatAbiVersion(0x0002000Au) == "2.10 (0x0002000A)");
    assert(FormatAbiVersion(0xFFFFFFFFu) == "65535.65535 (0xFFFFFFFF)");

    PreferencesController controller;
    StableIdTable ids;

    // 1) Engine omitted -> JSON omits "engine"
    PreferencesHostSnapshot in{};
    auto dtoNoEngine = controller.BuildState(in, ids);
    assert(!dtoNoEngine.dock);
    assert(!dtoNoEngine.engine.has_value());
    const std::string jsonNoEngine = SerializePrefs(dtoNoEngine);
    assert(jsonNoEngine.find(R"("dock":false)") != std::string::npos);
    assert(jsonNoEngine.find(R"("engine")") == std::string::npos);
    assert(jsonNoEngine.find(R"("level")") == std::string::npos);
    assert(jsonNoEngine.find(R"("banner")") == std::string::npos);

    // 2) Connected V3 engine
    EngineDiagnosticsInput eng{};
    eng.coreAbiVersion = 0x00010000u;
    eng.audioRustV3 = true;
    eng.kvmRustV3 = true;
    eng.transferRustV3 = true;
    eng.transferProtocolV3 = true;
    eng.kvmPollingHz = 1000u;
    eng.peerConnected = true;
    eng.peerRttUs = 1250;
    in.engine = eng;

    auto dtoV3 = controller.BuildState(in, ids);
    assert(dtoV3.engine.has_value());
    assert(dtoV3.engine->abiVersion == "1.0 (0x00010000)");
    assert(dtoV3.engine->audioBackend == "rustSyncV3");
    assert(dtoV3.engine->kvmBackend == "rustCoreV3");
    assert(dtoV3.engine->transferBackend == "rustCoreV3");
    assert(dtoV3.engine->transferProtocol == "v3-blake3-lz4");
    assert(dtoV3.engine->kvmPollingHz == 1000u);
    assert(dtoV3.engine->peerRttUs == 1250);

    const std::string jsonV3 = SerializePrefs(dtoV3);
    assert(jsonV3.find(R"json("abiVersion":"1.0 (0x00010000)")json") != std::string::npos);
    assert(jsonV3.find(R"("audioBackend":"rustSyncV3")") != std::string::npos);
    assert(jsonV3.find(R"("kvmBackend":"rustCoreV3")") != std::string::npos);
    assert(jsonV3.find(R"("transferBackend":"rustCoreV3")") != std::string::npos);
    assert(jsonV3.find(R"("transferProtocol":"v3-blake3-lz4")") != std::string::npos);
    assert(jsonV3.find(R"("kvmPollingHz":1000)") != std::string::npos);
    assert(jsonV3.find(R"("peerRttUs":1250)") != std::string::npos);

    // 3) Disconnected forces peerRttUs == -1 even when input carries positive RTT; legacy backends map cleanly
    eng.audioRustV3 = false;
    eng.kvmRustV3 = false;
    eng.transferRustV3 = false;
    eng.transferProtocolV3 = false;
    eng.kvmPollingHz = 250u;
    eng.peerConnected = false;
    eng.peerRttUs = 420;
    in.engine = eng;

    auto dtoLegacy = controller.BuildState(in, ids);
    assert(dtoLegacy.engine.has_value());
    assert(dtoLegacy.engine->audioBackend == "legacy");
    assert(dtoLegacy.engine->kvmBackend == "legacy");
    assert(dtoLegacy.engine->transferBackend == "legacy");
    assert(dtoLegacy.engine->transferProtocol == "v2-legacy");
    assert(dtoLegacy.engine->kvmPollingHz == 250u);
    assert(dtoLegacy.engine->peerRttUs == -1);
    assert(SerializePrefs(dtoLegacy).find(R"("peerRttUs":-1)") != std::string::npos);

    // 4) Connected with negative RTT normalizes to -1; zero RTT stays 0
    eng.peerConnected = true;
    eng.peerRttUs = -50;
    in.engine = eng;
    assert(controller.BuildState(in, ids).engine->peerRttUs == -1);
    eng.peerRttUs = 0;
    in.engine = eng;
    assert(controller.BuildState(in, ids).engine->peerRttUs == 0);
}

void TestUpdatePhasesAndStateGuards()
{
    PreferencesController controller;
    StableIdTable ids;
    MockPreferencesBackend backend;

    struct PhaseCase
    {
        UpdatePhase phase;
        std::string version;
        double progress;
        std::string error;
        std::string expectedUpdate;
        std::string expectedAction;
        bool allowCheck;
        bool allowInstall;
        bool allowCancel;
    };

    const std::vector<PhaseCase> cases = {
        { UpdatePhase::Idle, "", 0.0, "", "检查是否有新版本", "check", true, false, false },
        { UpdatePhase::Checking, "", 0.0, "", "正在检查更新", "", false, false, false },
        { UpdatePhase::UpToDate, "2.1.0", 0.0, "", "已是最新版本 · 2.1.0", "check", true, false, false },
        { UpdatePhase::UpToDate, "", 0.0, "", "已是最新版本", "check", true, false, false },
        { UpdatePhase::Available, "2.2.0", 0.0, "", "可用版本 · 2.2.0", "install", true, true, false },
        { UpdatePhase::Downloading, "2.2.0", 0.456, "", "正在下载 2.2.0 · 45%", "cancel", false, false, true },
        { UpdatePhase::Downloading, "2.2.0", -0.3, "", "正在下载 2.2.0 · 0%", "cancel", false, false, true },
        { UpdatePhase::Downloading, "2.2.0", 1.7, "", "正在下载 2.2.0 · 100%", "cancel", false, false, true },
        { UpdatePhase::Downloading, "2.2.0", std::numeric_limits<double>::quiet_NaN(), "", "正在下载 2.2.0 · 0%", "cancel", false, false, true },
        { UpdatePhase::Verifying, "2.2.0", 1.0, "", "正在校验 2.2.0", "", false, false, false },
        { UpdatePhase::Installing, "2.2.0", 1.0, "", "正在安装 2.2.0", "", false, false, false },
        { UpdatePhase::Failed, "", 0.0, "校验失败：SHA-256 不匹配", "校验失败：SHA-256 不匹配", "check", true, false, false },
    };

    for (const auto& tc : cases)
    {
        PreferencesHostSnapshot in{};
        in.update.phase = tc.phase;
        in.update.version = tc.version;
        in.update.progress = tc.progress;
        in.update.errorMessage = tc.error;

        auto dto = controller.BuildState(in, ids);
        assert(dto.update == tc.expectedUpdate);
        assert(dto.action == tc.expectedAction);
        assert(IsValidJson(SerializePrefs(dto)));

        backend.calls.clear();
        assert(controller.HandleCommand(MakePrefCmd("pref.check"), backend) == (tc.allowCheck ? "ok" : "denied"));
        assert(controller.HandleCommand(MakePrefCmd("pref.install"), backend) == (tc.allowInstall ? "ok" : "denied"));
        assert(controller.HandleCommand(MakePrefCmd("pref.cancel"), backend) == (tc.allowCancel ? "ok" : "denied"));

        size_t expectedCalls = (tc.allowCheck ? 1u : 0u) +
                               (tc.allowInstall ? 1u : 0u) +
                               (tc.allowCancel ? 1u : 0u);
        assert(backend.calls.size() == expectedCalls);
    }
}

void TestFirewallStatusAndS05BrightnessHotkeys()
{
    PreferencesController controller;
    StableIdTable ids;
    MockPreferencesBackend backend;

    // Firewall states: allowed / checking / needs allow
    PreferencesHostSnapshot in{};
    in.firewallAllowed = false;
    in.firewallChecking = false;
    assert(controller.BuildState(in, ids).network == "需要放行");

    in.firewallChecking = true;
    assert(controller.BuildState(in, ids).network == "检测中");

    in.firewallAllowed = true;
    assert(controller.BuildState(in, ids).network == "已放行");

    // S05 brightness hotkey display and recording prompt override
    in.brightnessUpKey = "Ctrl+Alt+Up";
    in.brightnessDownKey = "Ctrl+Alt+Down";
    auto dto = controller.BuildState(in, ids);
    assert(dto.brightnessUpKey == "Ctrl+Alt+Up");
    assert(dto.brightnessDownKey == "Ctrl+Alt+Down");
    const std::string jsonKeys = SerializePrefs(dto);
    assert(jsonKeys.find(R"("brightnessUpKey":"Ctrl+Alt+Up")") != std::string::npos);
    assert(jsonKeys.find(R"("brightnessDownKey":"Ctrl+Alt+Down")") != std::string::npos);

    in.recordingBrightnessUp = true;
    in.recordingBrightnessDown = false;
    auto dtoRecUp = controller.BuildState(in, ids);
    assert(dtoRecUp.brightnessUpKey == "请按下快捷键 · Esc 取消");
    assert(dtoRecUp.brightnessDownKey == "Ctrl+Alt+Down");

    in.recordingBrightnessUp = false;
    in.recordingBrightnessDown = true;
    auto dtoRecDown = controller.BuildState(in, ids);
    assert(dtoRecDown.brightnessUpKey == "Ctrl+Alt+Up");
    assert(dtoRecDown.brightnessDownKey == "请按下快捷键 · Esc 取消");

    // S05 commands (begin capture with empty text, apply captured "modMask:vk", and clear)
    assert(controller.HandleCommand(MakePrefCmd("pref.recordBrightnessUp", 0u, ""), backend) == "ok");
    assert(backend.lastHotkeyIsUp && backend.lastHotkeySpec.empty());
    assert(controller.HandleCommand(MakePrefCmd("pref.recordBrightnessUp", 0u, "3:38"), backend) == "ok");
    assert(backend.lastHotkeyIsUp && backend.lastHotkeySpec == "3:38");
    assert(controller.HandleCommand(MakePrefCmd("pref.clearBrightnessUp"), backend) == "ok");
    assert(backend.lastHotkeyIsUp);

    assert(controller.HandleCommand(MakePrefCmd("pref.recordBrightnessDown", 0u, ""), backend) == "ok");
    assert(!backend.lastHotkeyIsUp && backend.lastHotkeySpec.empty());
    assert(controller.HandleCommand(MakePrefCmd("pref.recordBrightnessDown", 0u, "3:40"), backend) == "ok");
    assert(!backend.lastHotkeyIsUp && backend.lastHotkeySpec == "3:40");
    assert(controller.HandleCommand(MakePrefCmd("pref.clearBrightnessDown"), backend) == "ok");
    assert(!backend.lastHotkeyIsUp);
}

void TestBrightnessTargetsResolutionAndUnknownRejection()
{
    PreferencesController controller;
    StableIdTable ids;
    MockPreferencesBackend backend;

    PreferencesHostSnapshot in{};
    in.selectedBrightnessTargetKey = "monitor:DISPLAY2";
    in.monitorTargets = {
        { "DISPLAY1", "MiDisplay 27U" },
        { "DISPLAY2", "" },             // empty label falls back to stableKey
        { "", "ShouldSkip" },           // empty stableKey skipped
        { "DISPLAY1", "DuplicateSkip" }, // duplicate skipped
    };

    auto dto = controller.BuildState(in, ids);
    assert(dto.targets.size() == 5u);
    assert(dto.targets[0].id == ids.FindId("target:cursor"));
    assert(dto.targets[0].label == "跟随鼠标");
    assert(dto.targets[1].id == ids.FindId("target:selected"));
    assert(dto.targets[1].label == "跟随面板");
    assert(dto.targets[2].id == ids.FindId("target:all"));
    assert(dto.targets[2].label == "全部在线屏");
    assert(dto.targets[3].id == ids.FindId("target:monitor:DISPLAY1"));
    assert(dto.targets[3].label == "MiDisplay 27U");
    assert(dto.targets[4].id == ids.FindId("target:monitor:DISPLAY2"));
    assert(dto.targets[4].label == "DISPLAY2");
    assert(dto.selected == dto.targets[4].id);

    // Every emitted target ID resolves back to the exact targetKey
    assert(controller.HandleCommand(MakePrefCmd("pref.target", dto.targets[0].id), backend) == "ok");
    assert(backend.lastTargetKey == "cursor");
    assert(controller.HandleCommand(MakePrefCmd("pref.target", dto.targets[1].id), backend) == "ok");
    assert(backend.lastTargetKey == "selected");
    assert(controller.HandleCommand(MakePrefCmd("pref.target", dto.targets[2].id), backend) == "ok");
    assert(backend.lastTargetKey == "all");
    assert(controller.HandleCommand(MakePrefCmd("pref.target", dto.targets[3].id), backend) == "ok");
    assert(backend.lastTargetKey == "monitor:DISPLAY1");
    assert(controller.HandleCommand(MakePrefCmd("pref.target", dto.targets[4].id), backend) == "ok");
    assert(backend.lastTargetKey == "monitor:DISPLAY2");

    // Zero or unknown target ID rejected
    backend.calls.clear();
    assert(controller.HandleCommand(MakePrefCmd("pref.target", 0u), backend) == "denied");
    assert(controller.HandleCommand(MakePrefCmd("pref.target", 999999u), backend) == "denied");
    assert(backend.calls.empty());

    // Disconnected selected monitor falls back to cursor and old ID is rejected
    in.selectedBrightnessTargetKey = "monitor:OFFLINE";
    uint32_t const oldDisp2Id = dto.targets[4].id;
    in.monitorTargets = { { "DISPLAY1", "MiDisplay 27U" } }; // remove DISPLAY2
    auto dtoAfter = controller.BuildState(in, ids);
    assert(dtoAfter.selected == dtoAfter.targets[0].id);
    assert(controller.HandleCommand(MakePrefCmd("pref.target", oldDisp2Id), backend) == "denied");
}

void TestHudLevelAndBannerStateMachine()
{
    PreferencesController controller;
    StableIdTable ids;
    PreferencesHostSnapshot in{};

    // 1) HUD suppression and clamping
    assert(!controller.PresentLevel("本机", 50, true, false, true, false, true));   // calibration
    assert(!controller.PresentLevel("本机", 50, true, false, false, true, true));   // locked
    assert(!controller.PresentLevel("本机", 50, true, false, false, false, false)); // hud disabled
    assert(!controller.ActiveLevel().has_value());

    assert(controller.PresentLevel("MiDisplay", 150, false, false, false, false, true));
    assert(controller.ActiveLevel().has_value());
    assert(controller.ActiveLevel()->value == 100u);
    assert(!controller.ActiveLevel()->volume);
    assert(!controller.ActiveLevel()->muted);

    assert(controller.PresentLevel("本机音量", -25, true, true, false, false, true));
    assert(controller.ActiveLevel()->value == 0u);
    assert(controller.ActiveLevel()->volume);
    assert(controller.ActiveLevel()->muted);

    auto dtoWithLevel = controller.BuildState(in, ids);
    assert(dtoWithLevel.level.has_value());
    const std::string jsonLevel = SerializePrefs(dtoWithLevel);
    assert(jsonLevel.find(R"("level":{"label":"本机音量","value":0,"volume":true,"muted":true})") != std::string::npos);

    controller.DismissLevel();
    assert(!controller.ActiveLevel().has_value());
    assert(!controller.LastState().level.has_value());

    // 2) Banner suppression by lock / kind preference
    assert(!controller.NotifyBanner(0u, "文件", "已收到", 6u, 0u, 10.0, false, true, true, true));  // locked
    assert(!controller.NotifyBanner(0u, "文件", "已收到", 6u, 0u, 10.0, false, false, false, true)); // files off
    assert(!controller.NotifyBanner(1u, "设备", "已连接", 3u, 0u, 10.0, false, false, true, false)); // devices off
    assert(!controller.ActiveBanner().has_value());

    // kind >= 2 ignores files/devices toggles
    assert(controller.NotifyBanner(2u, "切源", "待确认", 1u, 7u, 0.2, false, false, false, false));
    assert(controller.ActiveBanner().has_value());
    assert(controller.ActiveBanner()->kind == 2u);
    assert(controller.ActiveBanner()->screen == 7u);

    // 3) 1-second duplicate suppression
    assert(!controller.NotifyBanner(2u, "切源", "待确认", 1u, 7u, 0.9, false, false, true, true)); // 0.7s < 1.0s
    assert(controller.NotifyBanner(2u, "切源", "待确认", 1u, 7u, 1.2, false, false, true, true));  // 1.0s allowed
    assert(!controller.NotifyBanner(2u, "切源", "待确认", 1u, 7u, 1.5, false, false, true, true)); // 0.3s < 1.0s
    // Different detail is not suppressed
    assert(controller.NotifyBanner(2u, "切源", "已完成", 1u, 7u, 1.6, false, false, true, true));
    // Dismissing allows immediate re-show of identical banner
    controller.DismissBanner();
    assert(!controller.ActiveBanner().has_value());
    assert(controller.NotifyBanner(2u, "切源", "已完成", 1u, 7u, 1.7, false, false, true, true));

    // 4) UTF-8 safe truncation (title <= 96 scalars, detail <= 128 scalars)
    std::string longTitle;
    for (int i = 0; i < 120; ++i) longTitle.append("屏"); // 3-byte UTF-8
    std::string longDetail;
    for (int i = 0; i < 150; ++i) longDetail.append("\xF0\x9F\x96\xA5"); // 4-byte UTF-8
    assert(controller.NotifyBanner(0u, longTitle, longDetail, 6u, 0u, 5.0, false, false, true, true));
    assert(CountUtf8Scalars(controller.ActiveBanner()->title) == 96u);
    assert(CountUtf8Scalars(controller.ActiveBanner()->detail) == 128u);
    auto dtoBanner = controller.BuildState(in, ids);
    assert(IsValidJson(SerializePrefs(dtoBanner)));

    // 5) Calibration defers banner and flushes cleanly when calibration ends
    assert(!controller.NotifyBanner(1u, "MacBook 已连接", "有线 1.2 ms", 3u, 0u, 10.0, true, false, true, true));
    assert(controller.DeferredBanner().has_value());
    // Active banner stays the previous one while calibrating
    assert(controller.ActiveBanner()->kind == 0u);

    // Still locked -> does not flush yet, keeps deferred banner
    assert(!controller.FlushDeferredBanner(11.0, true));
    assert(controller.DeferredBanner().has_value());

    // Unlocked -> flushes deferred banner into active banner
    assert(controller.FlushDeferredBanner(12.0, false));
    assert(!controller.DeferredBanner().has_value());
    assert(controller.ActiveBanner().has_value());
    assert(controller.ActiveBanner()->kind == 1u);
    assert(controller.ActiveBanner()->title == "MacBook 已连接");
    assert(controller.ActiveBanner()->detail == "有线 1.2 ms");
    assert(controller.ActiveBanner()->page == 3u);

    // Calling flush again returns false
    assert(!controller.FlushDeferredBanner(13.0, false));

    // Deferring identical banner inside 1.0s dedupe window drops on flush
    assert(!controller.NotifyBanner(1u, "MacBook 已连接", "有线 1.2 ms", 3u, 0u, 12.2, true, false, true, true));
    assert(!controller.FlushDeferredBanner(12.5, false));
    assert(!controller.DeferredBanner().has_value());

    // Invalid UTF-8 bytes in banner title are replaced with U+FFFD and counted safely
    std::string badUtf8 = "OK";
    badUtf8.push_back(static_cast<char>(0xFF));
    badUtf8.append("!");
    assert(controller.NotifyBanner(0u, badUtf8, "", 6u, 0u, 20.0, false, false, true, true));
    assert(controller.ActiveBanner()->title == "OK\xEF\xBF\xBD!");
    assert(IsValidJson(SerializePrefs(controller.BuildState(in, ids))));
}

void TestAllPrefCommandsAndDisplayBridgeRoundTrip()
{
    PreferencesController controller;
    StableIdTable ids;
    MockPreferencesBackend backend;

    PreferencesHostSnapshot in{};
    in.login = true;
    in.approval = true;
    in.brightnessEnabled = true;
    in.trackpadReverse = true;
    in.brightnessHookActive = true;
    in.inputService = { false, "服务版本不兼容 · 需要更新", "更新服务" };
    in.bluetoothRadioReady = true;
    in.firewallAllowed = true;
    in.debugLogging = true;
    in.version = "2.5.0";
    in.logSizeText = "128 KB";
    in.feedback = "已导出日志";
    in.update.phase = UpdatePhase::Available;
    in.update.version = "2.6.0";
    in.monitorTargets = { { "DISP-A", "主屏" } };
    in.selectedBrightnessTargetKey = "cursor";
    in.brightnessUpKey = "Ctrl+Alt+F10";
    in.brightnessDownKey = "Ctrl+Alt+F9";
    in.engine = EngineDiagnosticsInput{ 0x00010000u, true, true, true, true, 1000u, true, 880 };

    auto dto = controller.BuildState(in, ids);
    assert(dto.selected == ids.FindId("target:cursor"));
    assert(SerializePrefs(dto).find(R"("wheel":{"reverse":false,"trackpadReverse":true})") != std::string::npos);

    // Reject non-pref command & pref.dock on Windows
    assert(controller.HandleCommand(MakePrefCmd("audio.mute", 1u), backend) == "denied");
    assert(controller.HandleCommand(MakePrefCmd("pref.dock", 0u), backend) == "denied");
    assert(controller.HandleCommand(MakePrefCmd("pref.dock", 1u), backend) == "denied");
    assert(controller.HandleCommand(MakePrefCmd("pref.unknown", 0u), backend) == "denied");

    // Reject invalid bool switch values (> 1)
    const char* boolOps[] = {
        "pref.login", "pref.brightness", "pref.hud", "pref.files", "pref.devices", "pref.debug",
        "pref.wheelReverse", "pref.trackpadReverse",
    };
    for (const char* op : boolOps)
    {
        assert(controller.HandleCommand(MakePrefCmd(op, 2u), backend) == "denied");
        assert(controller.HandleCommand(MakePrefCmd(op, 1u), backend) == "ok");
        assert(backend.lastBoolValue);
        assert(controller.HandleCommand(MakePrefCmd(op, 0u), backend) == "ok");
        assert(!backend.lastBoolValue);
    }

    assert(controller.HandleCommand(MakePrefCmd("pref.wheelReverse", 1u), backend) == "ok");
    assert(backend.calls.back() == "wheelReverse");
    assert(controller.HandleCommand(MakePrefCmd("pref.trackpadReverse", 0u), backend) == "ok");
    assert(backend.calls.back() == "trackpadReverse");
    assert(controller.HandleCommand(MakePrefCmd("pref.wheelSmooth", 1u), backend) == "denied");

    // Reject non-zero value on parameterless action ops
    assert(controller.HandleCommand(MakePrefCmd("pref.refresh", 1u), backend) == "denied");
    assert(controller.HandleCommand(MakePrefCmd("pref.clear", 1u), backend) == "denied");
    assert(controller.HandleCommand(MakePrefCmd("pref.export", 1u, "C:\\logs.zip"), backend) == "denied");
    assert(controller.HandleCommand(MakePrefCmd("pref.recordBrightnessUp", 1u, "3:38"), backend) == "denied");

    // All remaining valid pref.* commands
    assert(controller.HandleCommand(MakePrefCmd("pref.refresh"), backend) == "ok");
    assert(controller.HandleCommand(MakePrefCmd("pref.approval"), backend) == "ok");
    assert(controller.HandleCommand(MakePrefCmd("pref.access"), backend) == "ok");
    in.inputService = { true, "运行中", {} };
    controller.BuildState(in, ids);
    assert(controller.HandleCommand(MakePrefCmd("pref.access"), backend) == "denied");
    assert(controller.HandleCommand(MakePrefCmd("pref.bluetooth"), backend) == "ok");
    assert(controller.HandleCommand(MakePrefCmd("pref.network"), backend) == "ok");
    assert(controller.HandleCommand(MakePrefCmd("pref.logs"), backend) == "ok");
    assert(controller.HandleCommand(MakePrefCmd("pref.export", 0u, "C:\\Temp\\diag.zip"), backend) == "ok");
    assert(backend.lastExportPath == "C:\\Temp\\diag.zip");
    assert(controller.HandleCommand(MakePrefCmd("pref.clear"), backend) == "ok");
    assert(controller.HandleCommand(MakePrefCmd("pref.check"), backend) == "ok");
    assert(controller.HandleCommand(MakePrefCmd("pref.install"), backend) == "ok");

    // preview & test clear active level/banner immediately
    assert(controller.PresentLevel("测试", 40, false, false, false, false, true));
    assert(controller.NotifyBanner(0u, "测试", "详情", 6u, 0u, 100.0, false, false, true, true));
    assert(controller.ActiveLevel().has_value() && controller.ActiveBanner().has_value());
    assert(controller.HandleCommand(MakePrefCmd("pref.preview"), backend) == "ok");
    assert(!controller.ActiveLevel().has_value());
    assert(!controller.LastState().level.has_value());
    assert(controller.HandleCommand(MakePrefCmd("pref.test"), backend) == "ok");
    assert(!controller.ActiveBanner().has_value());
    assert(!controller.LastState().banner.has_value());

    // Backend failure propagates as "denied"
    backend.returnValue = false;
    assert(controller.HandleCommand(MakePrefCmd("pref.wheelReverse", 1u), backend) == "denied");
    assert(controller.HandleCommand(MakePrefCmd("pref.trackpadReverse", 1u), backend) == "denied");
    assert(controller.HandleCommand(MakePrefCmd("pref.refresh"), backend) == "denied");
    assert(controller.HandleCommand(MakePrefCmd("pref.login", 1u), backend) == "denied");
    backend.returnValue = true;

    // Full DisplayBridge JSON snapshot + command JSON round-trip
    DisplayBridge displayBridge;
    SnapshotBuildInput displayIn{};
    displayIn.session = 4242u;
    displayIn.physicalDisplayCount = 1;
    DisplayDto d{};
    d.stableId = "disp-1";
    d.slotIndex = 0;
    d.name = "Main";
    d.online = true;
    d.light = 70;
    d.width = 2560;
    d.height = 1440;
    d.hz = 144;
    displayIn.displays.push_back(d);
    displayBridge.UpdateState(displayIn);

    SnapshotSections sections{};
    sections.preferences = controller.BindLastState();
    auto snapshot = displayBridge.BuildSnapshotJson(sections);
    assert(snapshot.has_value());
    assert(snapshot->size() <= kMaxGpuiSnapshotJsonBytes);
    assert(IsValidJson(*snapshot));
    assert(snapshot->find(R"("preferences":{)") != std::string::npos);
    assert(snapshot->find(R"("version":"2.5.0")") != std::string::npos);
    assert(snapshot->find(R"("network":"已放行")") != std::string::npos);
    assert(snapshot->find(R"("brightnessUpKey":"Ctrl+Alt+F10")") != std::string::npos);
    assert(snapshot->find(R"json("abiVersion":"1.0 (0x00010000)")json") != std::string::npos);
    assert(snapshot->find(R"("transferProtocol":"v3-blake3-lz4")") != std::string::npos);

    HostAdapter host{};
    host.controller = &controller;
    host.prefsBackend = &backend;
    auto cmdJson = BuildCommandJson(CommandJson{
        kProtocolVersion,
        4242u,
        displayBridge.Generation(),
        0u,
        1u,
        "pref.recordBrightnessUp",
        0u,
        "3:38",
        {},
    });
    assert(cmdJson.has_value());
    auto res = displayBridge.HandleCommandJson(*cmdJson, host, 4242u);
    assert(res.Accepted() && res.ack == 1u);
    assert(backend.lastHotkeyIsUp && backend.lastHotkeySpec == "3:38");

    auto dockJson = BuildCommandJson(CommandJson{
        kProtocolVersion,
        4242u,
        displayBridge.Generation(),
        0u,
        2u,
        "pref.dock",
        1u,
        {},
        {},
    });
    assert(dockJson.has_value());
    auto dockRes = displayBridge.HandleCommandJson(*dockJson, host, 4242u);
    assert(dockRes.status == "denied" && dockRes.ack == 2u);
}

} // namespace

int main()
{
    TestFormatAbiAndEngineDiagnostics();
    TestUpdatePhasesAndStateGuards();
    TestFirewallStatusAndS05BrightnessHotkeys();
    TestBrightnessTargetsResolutionAndUnknownRejection();
    TestHudLevelAndBannerStateMachine();
    TestAllPrefCommandsAndDisplayBridgeRoundTrip();
    std::printf("test_wave3_prefs: all 6 suites passed\n");
    return 0;
}
