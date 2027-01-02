#include "../ControlRpcDispatcher.h"
#include "../LaunchOptions.h"
#include "../LegacyRegistryExporter.h"
#include "../TransferAndClipboardHistory.h"
#ifdef MIDISPLAY_TEST_LINK_RUST_CORE
#include "../RustControlBridge.h"
#include <filesystem>
#endif

#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace
{
    using namespace MiDisplay;
    using namespace MiDisplay::ControlRpc;
    using PeerProtocol::Json::Array;
    using PeerProtocol::Json::Object;
    using PeerProtocol::Json::Value;

    struct TestRunner
    {
        int passed{ 0 };
        bool verbose{ true };

        void Check(bool condition, std::string const& message)
        {
            if (!condition)
            {
                throw std::runtime_error(message);
            }
        }

        template <typename Fn>
        void Case(char const* name, Fn&& fn)
        {
            fn();
            ++passed;
            if (verbose)
            {
                std::cout << "  [PASS] " << name << '\n';
            }
        }
    };

    Value ParseJsonOrThrow(std::optional<std::string> const& raw, std::string const& context)
    {
        if (!raw.has_value())
        {
            throw std::runtime_error("Expected JSON response for: " + context);
        }
        auto parsed = PeerProtocol::Json::Parse(*raw);
        if (!parsed.has_value())
        {
            throw std::runtime_error("Malformed JSON response for: " + context + " -> " + *raw);
        }
        return std::move(*parsed);
    }

    // Read-only assertion wrapper verifying LegacyRegistryExporter never attempts mutation
    class CountingLegacySource final : public Config::ILegacyRegistrySource
    {
    public:
        Config::InMemoryLegacyRegistrySource inner;
        mutable size_t reads{ 0u };

        std::optional<std::string> ReadStringUtf8(std::string_view k) const override
        {
            ++reads;
            return inner.ReadStringUtf8(k);
        }
        std::optional<uint32_t> ReadDword(std::string_view k) const override
        {
            ++reads;
            return inner.ReadDword(k);
        }
        std::map<std::string, std::string> ReadStringsWithPrefixUtf8(std::string_view p) const override
        {
            ++reads;
            return inner.ReadStringsWithPrefixUtf8(p);
        }
        std::optional<bool> ReadLaunchAtLogin() const override
        {
            ++reads;
            return inner.ReadLaunchAtLogin();
        }
    };

    class MockControlEngineHost final : public IControlEngineHost
    {
    public:
        DaemonStatusInfo status{};
        PermissionsInfo permissions{};
        std::vector<DisplayDescriptor> displays;
        std::string selectedId;
        bool sessionLocked{ false };
        bool peerConnected{ false };

        bool shutdownRequested{ false };
        bool lastShutdownGraceful{ false };
        bool lastShutdownRestore{ false };
        bool restartRequested{ false };
        bool reloaded{ false };

        std::map<std::string, Value> configStore;
        PreferencesInfo preferencesInfo{};
        std::vector<std::pair<std::string, int>> brightnessWrites;
        std::vector<std::pair<std::string, bool>> powerWrites;
        std::vector<std::tuple<std::string, uint32_t, uint32_t, bool>> inputWrites;
        std::vector<std::pair<std::string, int>> pictureWrites;
        std::vector<std::pair<std::string, int>> dimmingWrites;
        std::vector<std::pair<std::string, int>> contrastWrites;
        std::vector<std::pair<std::string, int>> rotationWrites;
        std::vector<std::pair<std::string, int>> hzWrites;
        std::vector<std::pair<std::string, std::string>> renameWrites;
        std::vector<std::tuple<std::string, uint32_t, std::string>> portHostWrites;
        int wakeAllCalls{ 0 };
        int refreshCalls{ 0 };
        int swapCalls{ 0 };
        int rebuildCalls{ 0 };
        int identifyCalls{ 0 };

        MockControlEngineHost()
        {
            status.pid = 4242u;
            status.version = "2.5.0-test";
            status.commit = "abc1234";
            status.hostId = "A1B2C3D4";
            status.uptimeSeconds = 12.5;
            status.daemonMode = true;
            status.noLanBind = true;
            status.uiConnected = false;
            status.configPath = "C:\\Temp\\config.toml";
            status.statePath = "C:\\Temp\\state.json";
            status.ipcPath = "\\\\.\\pipe\\MiDisplayEngine_S1_deadbeef";
            status.agentIpcPath = "\\\\.\\pipe\\MiDisplayAgent_S1_deadbeef";
            status.memoryRssBytes = 9u * 1024u * 1024u;
            status.coreAbiVersion = 65536u;

            permissions.inputServiceState = "installed";
            permissions.firewallAllowed = true;
            permissions.bluetoothReady = true;
            permissions.launchAtLogin = false;

            DisplayDescriptor d1{};
            d1.id = "disp:edid:REDMI-27U-0001";
            d1.smartId = "smart:550e8400-e29b-41d4-a716-446655440000";
            d1.rawStableKey = "edid:REDMI-27U-0001";
            d1.name = "Desk Primary";
            d1.alias = "MainDesk";
            d1.systemName = "Redmi G Pro 27U";
            d1.online = true;
            d1.poweredOn = true;
            d1.isSelected = true;
            d1.isCursorScreen = true;
            d1.isSmart = true;
            d1.hasBleToken = true;
            d1.channel = "bluetooth";
            d1.brightness = 70;
            d1.contrast = 50;
            d1.volume = 35;
            d1.activeSource = 29;
            d1.widthPx = 3840;
            d1.heightPx = 2160;
            d1.refreshHz = 160;
            d1.slotIndex = 0;

            DisplayDescriptor d2{};
            d2.id = "disp:edid:DELL-U2723QE-0002";
            d2.rawStableKey = "edid:DELL-U2723QE-0002";
            d2.name = "Side Monitor";
            d2.alias = "Side";
            d2.systemName = "DELL U2723QE";
            d2.online = true;
            d2.poweredOn = true;
            d2.isDdc = true;
            d2.channel = "ddc";
            d2.brightness = 55;
            d2.widthPx = 3840;
            d2.heightPx = 2160;
            d2.refreshHz = 60;
            d2.slotIndex = 1;

            DisplayDescriptor d3{};
            d3.id = "disp:builtin:INTERNAL-PANEL";
            d3.rawStableKey = "builtin:INTERNAL-PANEL";
            d3.name = "Laptop Panel";
            d3.systemName = "Internal LCD";
            d3.builtin = true;
            d3.online = true;
            d3.poweredOn = true;
            d3.channel = "builtin_wmi";
            d3.brightness = 80;
            d3.widthPx = 2560;
            d3.heightPx = 1600;
            d3.refreshHz = 120;
            d3.slotIndex = 2;

            displays = { d1, d2, d3 };
            selectedId = d1.id;

            configStore["ui.theme"] = Value("glass");
            configStore["ui.appearance"] = Value("system");
            configStore["ui.emboss_depth"] = Value(50);
            configStore["daemon.debug_logging"] = Value(false);
        }

        DaemonStatusInfo GetDaemonStatus() const override { return status; }
        PermissionsInfo GetPermissions(bool) override { return permissions; }
        ActionOutcome OpenPermissionSettings(std::string_view kind) override
        {
            if (status.daemonMode)
            {
                return ActionOutcome::Fail(RpcError::Make(kErrGuiNotConnected, "GUI_NOT_CONNECTED", "Headless mode"));
            }
            if (kind == "bluetooth") return ActionOutcome::Ok();
            return ActionOutcome::Fail(RpcError::Make(kErrSessionOrPlatform, "UNSUPPORTED_PLATFORM", "Unsupported"));
        }
        ActionOutcome RequestShutdown(bool graceful, bool restoreDisplays) override
        {
            shutdownRequested = true;
            lastShutdownGraceful = graceful;
            lastShutdownRestore = restoreDisplays;
            return ActionOutcome::Ok();
        }
        ActionOutcome RequestRestart(bool, bool) override
        {
            restartRequested = true;
            return ActionOutcome::Ok();
        }

        Value GetConfigRedacted(std::optional<std::string_view> key) const override
        {
            if (key.has_value())
            {
                auto it = configStore.find(std::string(*key));
                return it != configStore.end() ? it->second : Value(nullptr);
            }
            Object root;
            root["schema_version"] = Value(1);
            for (auto const& [k, v] : configStore) root[k] = v;
            return Value(std::move(root));
        }
        ActionOutcome SetConfigEntries(std::map<std::string, Value> const& entries, bool dryRun) override
        {
            if (!dryRun)
            {
                for (auto const& [k, v] : entries) configStore[k] = v;
            }
            return ActionOutcome::Ok();
        }
        ActionOutcome UnsetConfigKeys(std::vector<std::string> const& keys) override
        {
            for (auto const& k : keys) configStore.erase(k);
            return ActionOutcome::Ok();
        }
        ActionOutcome ValidateConfig(std::optional<std::string_view> tomlText) const override
        {
            Object res;
            bool const bad = tomlText.has_value() && tomlText->find("= [unterminated") != std::string_view::npos;
            res["valid"] = Value(!bad);
            Array errs;
            if (bad) errs.push_back(Value("TOML syntax error"));
            res["errors"] = Value(std::move(errs));
            return ActionOutcome::Ok(std::move(res));
        }
        ActionOutcome ReloadConfig() override { reloaded = true; return ActionOutcome::Ok(); }
        ActionOutcome ExportConfig(std::string_view format) const override
        {
            Object res;
            res["format"] = Value(std::string(format));
            res["content"] = Value("schema_version = 1\n");
            return ActionOutcome::Ok(std::move(res));
        }
        ActionOutcome ImportConfig(std::string_view, std::string_view, bool, bool) override { return ActionOutcome::Ok(); }
        ConfigMigrationInfo MigrateLegacyConfig(bool checkOnly, bool force) override
        {
            ConfigMigrationInfo info{};
            info.hasLegacyData = true;
            info.alreadyMigrated = false;
            info.performedNow = (!checkOnly || force);
            info.legacyPreserved = true;
            info.exportedKeyCount = 44u;
            return info;
        }
        PreferencesInfo GetPreferencesInfo() const override
        {
            return preferencesInfo;
        }

        std::vector<DisplayDescriptor> ListDisplays() const override { return displays; }
        std::string SelectedDisplayId() const override { return selectedId; }
        bool IsSessionLocked() const override { return sessionLocked; }
        bool IsPeerControlConnected() const override { return peerConnected; }

        ActionOutcome RefreshDisplays(std::optional<std::string_view>) override { ++refreshCalls; return ActionOutcome::Ok(); }
        ActionOutcome SelectDisplay(DisplayDescriptor const& target) override
        {
            selectedId = target.id;
            for (auto& d : displays) d.isSelected = (d.id == target.id);
            return ActionOutcome::Ok();
        }
        ActionOutcome SetDisplayBrightness(DisplayDescriptor const& target, int value) override
        {
            brightnessWrites.emplace_back(target.id, value);
            for (auto& d : displays) if (d.id == target.id) d.brightness = value;
            return ActionOutcome::Ok();
        }
        ActionOutcome SetDisplayPower(DisplayDescriptor const& target, bool on) override
        {
            powerWrites.emplace_back(target.id, on);
            for (auto& d : displays) if (d.id == target.id) d.poweredOn = on;
            return ActionOutcome::Ok();
        }
        ActionOutcome WakeAllDisplays() override
        {
            ++wakeAllCalls;
            for (auto& d : displays) d.poweredOn = true;
            return ActionOutcome::Ok();
        }
        ActionOutcome SetDisplayInput(DisplayDescriptor const& target, uint32_t op, uint32_t code, bool syncAll) override
        {
            inputWrites.emplace_back(target.id, op, code, syncAll);
            return ActionOutcome::Ok();
        }
        ActionOutcome SetDisplayPictureMode(DisplayDescriptor const& target, int modeIndex) override
        {
            pictureWrites.emplace_back(target.id, modeIndex);
            return ActionOutcome::Ok();
        }
        ActionOutcome SetDisplayLocalDimming(DisplayDescriptor const& target, int level) override
        {
            dimmingWrites.emplace_back(target.id, level);
            return ActionOutcome::Ok();
        }
        ActionOutcome SetDisplayContrast(DisplayDescriptor const& target, int value) override
        {
            contrastWrites.emplace_back(target.id, value);
            return ActionOutcome::Ok();
        }
        ActionOutcome SetDisplayRotation(DisplayDescriptor const& target, int degrees) override
        {
            rotationWrites.emplace_back(target.id, degrees);
            return ActionOutcome::Ok();
        }
        ActionOutcome SetDisplayMode(
            DisplayDescriptor const&, std::optional<uint32_t>, std::optional<int>, std::optional<int>, std::optional<bool>) override
        {
            return ActionOutcome::Ok();
        }
        ActionOutcome SetDisplayRefreshRate(DisplayDescriptor const& target, int hz) override
        {
            hzWrites.emplace_back(target.id, hz);
            return ActionOutcome::Ok();
        }
        ActionOutcome IdentifyDisplays(
            std::vector<DisplayDescriptor> const&,
            std::vector<std::tuple<std::string, uint32_t, std::string>> const&) override
        {
            ++identifyCalls;
            return ActionOutcome::Ok();
        }
        ActionOutcome RenameDisplay(DisplayDescriptor const& target, std::string_view name) override
        {
            renameWrites.emplace_back(target.id, std::string(name));
            return ActionOutcome::Ok();
        }
        ActionOutcome SetDisplayPortHost(DisplayDescriptor const& target, uint32_t portCode, std::string_view host) override
        {
            portHostWrites.emplace_back(target.id, portCode, std::string(host));
            return ActionOutcome::Ok();
        }
        ActionOutcome SwapDisplayBindings(DisplayDescriptor const&, DisplayDescriptor const&) override
        {
            ++swapCalls;
            return ActionOutcome::Ok();
        }
        ActionOutcome RebuildDisplayTopology(std::optional<DisplayDescriptor> const&, bool) override
        {
            ++rebuildCalls;
            return ActionOutcome::Ok();
        }

        // --- Phase 2 domain mock state & implementations ---
        EngineHistory::TransferAndClipboardHistoryStore historyStore;
        DisplayHandoffStateInfo handoffState{};
        UiStatusInfo uiStatus{};
        LayoutStateInfo layoutState{};
        TopologyStateInfo topologyState{};
        PeerStatusInfo peerStatus{};
        KvmStatusInfo kvmStatus{};
        ClipboardStatusInfo clipboardStatus{};
        AudioStatusInfo audioStatus{};
        HotkeyListInfo hotkeyList{};
        DiagReportInfo diagReport{};
        UpdateStatusInfo updateStatus{};
        AgentStatusInfo agentStatus{};
        int backendMutationCount{ 0 };

        DisplayHandoffStateInfo GetDisplayHandoffState() const override { return handoffState; }
        ActionOutcome CancelDisplayHandoff(std::optional<uint32_t>) override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome ProbeDisplayDdc(DisplayDescriptor const&) override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome SetDisplayBackend(DisplayDescriptor const&, std::string_view backend) override
        {
            if (backend != "auto" && backend != "gamma" && backend != "alpha")
                return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Invalid backend"));
            ++backendMutationCount;
            return ActionOutcome::Ok();
        }
        ActionOutcome SetDisplayInches(DisplayDescriptor const&, std::optional<double> inches) override
        {
            if (inches && (*inches < 5.0 || *inches > 200.0))
                return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Out of range"));
            ++backendMutationCount;
            return ActionOutcome::Ok();
        }
        ActionOutcome AddDisplayDdcPort(DisplayDescriptor const&, uint32_t, uint32_t, std::string_view) override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome EditDisplayDdcPort(DisplayDescriptor const&, uint32_t, uint32_t, std::string_view) override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome RemoveDisplayDdcPort(DisplayDescriptor const&, uint32_t, uint32_t) override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome ResetDisplayDdcPorts(DisplayDescriptor const&) override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome LearnDisplayDdcPort(DisplayDescriptor const&, uint32_t, uint32_t) override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome SaveDisplayDdcPort(DisplayDescriptor const&, uint32_t, uint32_t, std::string_view) override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome PullDisplayDdc(DisplayDescriptor const&) override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome StartSmartMonitorScan() override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome SetSmartMonitorAdbAddress(DisplayDescriptor const&, std::string_view) override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome SetSmartMonitorAdbEnabled(DisplayDescriptor const&, bool) override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome TestSmartMonitorAdb(DisplayDescriptor const&) override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome BindSmartMonitorAdb(DisplayDescriptor const&, std::string_view) override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome MoveSmartMonitorAdb(DisplayDescriptor const&, DisplayDescriptor const&) override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome UnbindSmartMonitorAdb(DisplayDescriptor const&) override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome RestartAdbServer() override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome StartBleDiscovery() override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome StopBleDiscovery() override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome PairSmartMonitorBle(
            DisplayDescriptor const& target,
            std::string_view,
            std::string_view,
            std::string_view tokenSecret) override
        {
            if (tokenSecret.empty())
                return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Token required"));
            ++backendMutationCount;
            Object res;
            res["smart_id"] = Value(target.smartId.empty() ? target.id : target.smartId);
            res["has_ble_token"] = Value(true); // NEVER echo raw BLE token
            return ActionOutcome::Ok(std::move(res));
        }
        ActionOutcome DeploySmartMonitorBle(DisplayDescriptor const&) override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome RepairSmartMonitorBle(DisplayDescriptor const&) override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome SetSmartMonitorBleEnabled(DisplayDescriptor const&, bool) override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome ForgetSmartMonitor(DisplayDescriptor const&) override { ++backendMutationCount; return ActionOutcome::Ok(); }

        UiStatusInfo GetUiStatus() const override { return uiStatus; }
        ActionOutcome LaunchUi(std::optional<std::string_view> surface) override
        {
            uiStatus.connected = true;
            uiStatus.pid = 7777u;
            if (surface && !surface->empty()) uiStatus.activePage = std::string(*surface);
            return ActionOutcome::Ok();
        }
        ActionOutcome OpenUiSurface(std::string_view surface, bool launchUi) override
        {
            if (!uiStatus.connected && !launchUi)
                return ActionOutcome::Fail(RpcError::Make(kErrGuiNotConnected, "GUI_NOT_CONNECTED", "GUI offline"));
            uiStatus.connected = true;
            uiStatus.activePage = std::string(surface);
            return ActionOutcome::Ok();
        }
        ActionOutcome CloseUiSurface(std::optional<std::string_view>) override
        {
            if (!uiStatus.connected)
                return ActionOutcome::Fail(RpcError::Make(kErrGuiNotConnected, "GUI_NOT_CONNECTED", "GUI offline"));
            return ActionOutcome::Ok();
        }
        ActionOutcome ToggleUiSurface(std::string_view surface, bool launchUi) override { return OpenUiSurface(surface, launchUi); }
        ActionOutcome QuitUi() override { uiStatus.connected = false; return ActionOutcome::Ok(); }
        ActionOutcome PreviewHud(bool launchUi) override { return OpenUiSurface("hud", launchUi); }
        ActionOutcome TestNotice(
            bool launchUi,
            std::optional<std::string_view> = std::nullopt,
            std::optional<std::string_view> = std::nullopt) override
        {
            return OpenUiSurface("notice", launchUi);
        }

        LayoutStateInfo GetLayoutState() const override { return layoutState; }
        ActionOutcome ApplyLayoutMoves(std::vector<LayoutMoveSpec> const& moves, bool, bool) override
        {
            if (moves.empty()) return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "moves required"));
            layoutState.canUndo = true;
            ++backendMutationCount;
            return ActionOutcome::Ok();
        }
        ActionOutcome UndoLayout() override
        {
            if (!layoutState.canUndo) return ActionOutcome::Fail(RpcError::Make(kErrConflict, "CONFLICT", "Nothing to undo"));
            layoutState.canUndo = false;
            return ActionOutcome::Ok();
        }
        ActionOutcome SetLocalSeamWarp(bool enabled) override { layoutState.localSeamWarpEnabled = enabled; return ActionOutcome::Ok(); }
        ActionOutcome StartCalibration() override { layoutState.calibrationActive = true; return ActionOutcome::Ok(); }
        ActionOutcome FinishCalibration() override { layoutState.calibrationActive = false; return ActionOutcome::Ok(); }
        ActionOutcome CancelCalibration() override { layoutState.calibrationActive = false; return ActionOutcome::Ok(); }

        TopologyStateInfo GetTopologyState() const override { return topologyState; }
        ActionOutcome MergeTopologyMonitors(std::optional<uint32_t>, std::string_view, std::string_view) override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome SeparateTopologySuspect(uint32_t) override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome SplitTopologyMonitor(std::string_view) override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome WireTopologyPort(std::string_view, std::string_view, std::string_view) override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome ActivateTopologyPort(std::string_view, std::string_view, std::string_view) override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome SetTopologyMonitorBrightness(std::string_view, int) override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome AddTopologyPort(std::string_view, std::string_view) override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome LabelTopologyPort(std::string_view, std::string_view, std::string_view) override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome RemoveTopologyPort(std::string_view, std::string_view) override { ++backendMutationCount; return ActionOutcome::Ok(); }

        PeerStatusInfo GetPeerStatus() const override { return peerStatus; }
        ActionOutcome ScanPeers() override { peerStatus.scanning = true; return ActionOutcome::Ok(); }
        ActionOutcome ConnectPeer(std::optional<std::string_view>, std::optional<std::string_view>) override { peerStatus.status = "connecting"; return ActionOutcome::Ok(); }
        ActionOutcome DisconnectPeer() override { peerStatus.status = "disconnected"; peerStatus.controlConnected = false; return ActionOutcome::Ok(); }
        ActionOutcome ReconnectPeer() override { peerStatus.status = "connecting"; return ActionOutcome::Ok(); }
        ActionOutcome ResumeTrustedPeerSlot(std::string_view) override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome ApprovePendingPeer(std::optional<std::string_view>) override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome RejectPendingPeer(std::optional<std::string_view>) override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome ForgetTrustedPeer(std::string_view) override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome PeerDdcPull(std::optional<std::string_view>) override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome PeerDdcPush(std::optional<std::string_view>, std::optional<uint32_t>) override { ++backendMutationCount; return ActionOutcome::Ok(); }

        KvmStatusInfo GetKvmStatus() const override { return kvmStatus; }
        ActionOutcome SetKvmCrossing(bool enabled) override { kvmStatus.crossingActive = enabled; return ActionOutcome::Ok(); }
        ActionOutcome SetKvmLock(bool locked) override { kvmStatus.cursorLocked = locked; return ActionOutcome::Ok(); }
        ActionOutcome ReclaimKvmCursor() override { kvmStatus.cursorLocked = false; return ActionOutcome::Ok(); }
        ActionOutcome SetKvmFocusFollow(bool enabled) override { kvmStatus.switchFocusFollow = enabled; return ActionOutcome::Ok(); }
        ActionOutcome SetKvmMouseSpeed(std::optional<std::string_view>, uint32_t pct) override { kvmStatus.mouseSpeedPercent = pct; return ActionOutcome::Ok(); }
        ActionOutcome FocusKvmHost(std::string_view hostId) override { kvmStatus.activeFocusHostId = std::string(hostId); return ActionOutcome::Ok(); }

        ClipboardStatusInfo GetClipboardStatus() const override { return clipboardStatus; }
        std::vector<EngineHistory::ClipboardEntry> GetClipboardHistory(size_t limit) const override { return historyStore.GetClipboardEntries(limit); }
        ActionOutcome SetClipboardEnabled(bool enabled) override { clipboardStatus.enabled = enabled; return ActionOutcome::Ok(); }
        ActionOutcome SetClipboardPasteDir(std::string_view path) override { clipboardStatus.defaultPasteDirectory = std::string(path); return ActionOutcome::Ok(); }
        ActionOutcome PasteArmedRemoteFiles(std::optional<std::string_view>) override { clipboardStatus.remoteFileArmed = false; return ActionOutcome::Ok(); }
        ActionOutcome DiscardArmedRemoteFiles() override { clipboardStatus.remoteFileArmed = false; return ActionOutcome::Ok(); }
        ActionOutcome CopyClipboardHistoryItem(uint32_t id) override
        {
            return historyStore.FindClipboardPayload(id).has_value()
                ? ActionOutcome::Ok()
                : ActionOutcome::Fail(RpcError::Make(kErrTargetResolution, "NOT_FOUND", "Not copyable"));
        }
        ActionOutcome ClearClipboardHistory() override { (void)historyStore.ClearClipboardHistory(); return ActionOutcome::Ok(); }
        ActionOutcome OpenClipboardPasteDir(std::optional<std::string_view> path) override
        {
            ++backendMutationCount;
            Object res;
            res["path"] = Value(path && !path->empty() ? std::string(*path) : clipboardStatus.defaultPasteDirectory);
            return ActionOutcome::Ok(std::move(res));
        }

        std::vector<EngineHistory::TransferEntry> ListTransfers(bool includeFinished) const override { return historyStore.ListTransfers(includeFinished); }
        ActionOutcome PauseTransfer(std::string_view) override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome ResumeTransfer(std::string_view) override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome CancelTransfer(std::string_view) override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome DismissTransfer(std::string_view id) override { (void)historyStore.DismissTransfer(id); return ActionOutcome::Ok(); }
        ActionOutcome RevealTransfer(std::string_view id) override
        {
            return historyStore.FindRevealPaths(id).has_value()
                ? ActionOutcome::Ok()
                : ActionOutcome::Fail(RpcError::Make(kErrTargetResolution, "NOT_FOUND", "Reveal path unavailable"));
        }

        AudioStatusInfo GetAudioStatus() const override { return audioStatus; }
        ActionOutcome RescanAudioDevices() override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome CalibrateAudioEndpoint(std::optional<std::string_view>) override { audioStatus.sync.calibrationStatus = "running"; return ActionOutcome::Ok(); }
        ActionOutcome DisconnectAudioOutput(std::string_view) override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome SetAudioRoute(std::string_view, std::string_view, bool) override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome SetAudioVolume(std::string_view, int vol) override { audioStatus.masterVolume = static_cast<uint32_t>(vol); return ActionOutcome::Ok(); }
        ActionOutcome SetAudioMute(std::string_view, bool muted) override { audioStatus.masterMuted = muted; return ActionOutcome::Ok(); }
        ActionOutcome SetAudioFocus(std::string_view targetId) override { audioStatus.focusedOutputId = std::string(targetId); return ActionOutcome::Ok(); }
        ActionOutcome SetAudioOptions(AudioOptionsUpdate const& opts) override
        {
            if (opts.aec) audioStatus.autoSpeakerAec = *opts.aec;
            if (opts.viewMode) audioStatus.viewMode = *opts.viewMode;
            return ActionOutcome::Ok();
        }

        HotkeyListInfo GetHotkeys() const override { return hotkeyList; }
        ActionOutcome SetHotkey(std::string_view slot, std::optional<std::string_view> combo, std::optional<std::string_view>) override
        {
            if (combo && !ParseCanonicalHotkeyCombo(*combo).has_value())
                return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Invalid combo"));
            hotkeyList.slots.push_back(HotkeySlotInfo{ std::string(slot), combo ? std::string(*combo) : "", true, "" });
            return ActionOutcome::Ok();
        }
        ActionOutcome ClearHotkey(std::string_view) override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome ResetHotkeys(std::optional<std::string_view>) override { hotkeyList.slots.clear(); return ActionOutcome::Ok(); }

        DiagReportInfo BuildDiagReport(bool) const override { return diagReport; }
        ActionOutcome ExportDiagReport(std::optional<std::string_view>, bool) override { ++backendMutationCount; return ActionOutcome::Ok(); }
        ActionOutcome ClearDiagLogs() override { diagReport.totalLogBytes = 0u; return ActionOutcome::Ok(); }
        ActionOutcome OpenDiagLogs() override { ++backendMutationCount; return ActionOutcome::Ok(); }

        UpdateStatusInfo GetUpdateStatus() const override { return updateStatus; }
        ActionOutcome CheckForUpdates() override { updateStatus.phase = "checking"; return ActionOutcome::Ok(); }
        ActionOutcome InstallUpdate(bool) override { updateStatus.phase = "downloading"; return ActionOutcome::Ok(); }
        ActionOutcome CancelUpdate() override { updateStatus.phase = "idle"; return ActionOutcome::Ok(); }

        AgentStatusInfo GetAgentStatus() const override { return agentStatus; }
        ActionOutcome SetAgentOff(std::optional<std::string_view>) override { agentStatus.authLevel = "off"; agentStatus.sessionState = "idle"; return ActionOutcome::Ok(); }
        ActionOutcome PauseAgent(std::optional<std::string_view>) override { agentStatus.sessionState = "paused_by_human"; return ActionOutcome::Ok(); }
        ActionOutcome RevokeAgent(std::optional<std::string_view>) override { agentStatus.sessionState = "idle"; return ActionOutcome::Ok(); }
        ActionOutcome RequestAgentElevation(std::string_view targetLevel, bool resumeOnly) override
        {
            if (!resumeOnly && targetLevel != "observe" && targetLevel != "observe_only" && targetLevel != "interactive")
            {
                return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Invalid target_level"));
            }
            // Strict Spec §4.2: NEVER directly elevate from RPC/CLI
            return ActionOutcome::Fail(RpcError::Make(
                kErrPermissionDenied, "HUMAN_CONFIRM_REQUIRED",
                "Out-of-band human confirmation required"));
        }
        ActionOutcome ExportAgentAudit(std::optional<std::string_view>) override
        {
            Object res;
            res["jsonl"] = Value("{\"seq\":1}\n");
            return ActionOutcome::Ok(std::move(res));
        }
        ActionOutcome VerifyAgentAudit(std::optional<std::string_view>, std::optional<std::string_view>) override
        {
            Object res;
            res["valid"] = Value(true);
            res["entries"] = Value(1);
            res["tail_seq"] = Value(1);
            res["tail_hash"] = Value("deadbeef");
            return ActionOutcome::Ok(std::move(res));
        }
    };

    void TestLaunchOptionsParsing(TestRunner& t)
    {
        t.Case("LaunchOptions: default args vs --daemon --no-lan-bind --config-dir", [&] {
            auto def = LaunchOptions::ParseArgsUtf8({});
            t.Check(!def.daemonMode && !def.noLanBind && !def.loginLaunch && !def.invalidArgs, "Defaults are clean");
            t.Check(!def.HasIsolatedConfigDir(), "No isolated dir by default");
            t.Check(LaunchOptions::BuildInstanceMutexNameUtf8(def) == "Local\\MiDisplay.Tray.SingleInstance",
                "Default mutex preserves legacy single-instance contract");

            auto iso = LaunchOptions::ParseArgsUtf8(
                { "--daemon", "--no-lan-bind", "--config-dir", "C:\\Temp\\MiDisplay-E2E\\" });
            t.Check(iso.daemonMode && iso.noLanBind && !iso.invalidArgs, "Daemon + no-lan-bind parsed");
            t.Check(iso.HasIsolatedConfigDir() && iso.configDirFromCli, "Isolated dir from CLI");
            std::string const h1 = LaunchOptions::ComputeConfigDirHash8("C:\\Temp\\MiDisplay-E2E\\");
            std::string const h2 = LaunchOptions::ComputeConfigDirHash8("c:/temp/midisplay-e2e");
            t.Check(LaunchOptions::IsValidHash8(h1) && h1 == h2, "Canonical hash8 normalizes slashes & case");
            t.Check(LaunchOptions::BuildInstanceMutexNameUtf8(iso) == ("Local\\MiDisplay.Engine." + h1),
                "Isolated mutex follows Spec §2.1 Local\\MiDisplay.Engine.<hash8>");
            t.Check(LaunchOptions::BuildInstanceMutexNameUtf8(iso, "1234abcd") == "Local\\MiDisplay.Engine.1234abcd",
                "External BLAKE3 hash8 overrides fallback when valid");
        });

        t.Case("LaunchOptions: --config-dir=..., MIDISPLAY_CONFIG_DIR fallback, and invalid flags", [&] {
            auto eq = LaunchOptions::ParseArgsUtf8({ "--headless", "--login", "--config-dir=/tmp/md-test" });
            t.Check(eq.daemonMode && eq.loginLaunch && eq.configDirUtf8 == "/tmp/md-test" && !eq.invalidArgs,
                "--headless + --login + --config-dir= parsed");

            auto envFallback = LaunchOptions::ParseArgsUtf8({ "--daemon" }, std::string("D:\\EnvDir"));
            t.Check(envFallback.configDirUtf8 == "D:\\EnvDir" && !envFallback.configDirFromCli,
                "Env MIDISPLAY_CONFIG_DIR fallback works when CLI omits --config-dir");

            auto cliWins = LaunchOptions::ParseArgsUtf8({ "--config-dir", "D:\\CliDir" }, std::string("D:\\EnvDir"));
            t.Check(cliWins.configDirUtf8 == "D:\\CliDir" && cliWins.configDirFromCli,
                "CLI --config-dir overrides env MIDISPLAY_CONFIG_DIR");

            auto missingArg = LaunchOptions::ParseArgsUtf8({ "--config-dir" });
            t.Check(missingArg.invalidArgs, "Missing --config-dir value flagged invalid");

            auto flagAsDir = LaunchOptions::ParseArgsUtf8({ "--config-dir", "--no-lan-bind" });
            t.Check(flagAsDir.invalidArgs, "Flag immediately after --config-dir rejected");
        });
    }

    void TestLegacyRegistryExporter(TestRunner& t)
    {
        t.Case("GpuiPreferences bitfield codec matches ui-gpui/src/model.rs", [&] {
            Config::GpuiPreferencesBits bits{};
            bits.embossDepth = 73u;
            bits.soft = true;
            bits.dark = true;
            bits.showPictureControls = true;
            bits.showAudioMixer = false;
            bits.showDisplayPower = true;
            bits.showTopologyRebuild = false;
            bits.reducedMotion = true;

            uint32_t const encoded = Config::EncodeGpuiPreferences(bits);
            t.Check(encoded <= Config::kMaxValidGpuiPreferencesRaw, "Encoded value fits < 16384");
            auto decoded = Config::DecodeGpuiPreferences(encoded);
            t.Check(decoded.has_value() && *decoded == bits, "Bitfield roundtrip exact match");
            t.Check(!Config::DecodeGpuiPreferences(16384u).has_value(), "Reject out-of-range raw GpuiPreferences");
        });

        t.Case("LegacyRegistryExporter exports ALL §2.5 keys read-only and redacts secrets on request", [&] {
            CountingLegacySource src;
            auto& s = src.inner.strings;
            auto& d = src.inner.dwords;
            src.inner.launchAtLogin = true;

            // Populate every §2.5 Windows Registry key
            BleProtocol::MonitorProfileData m{};
            m.id = "550e8400-e29b-41d4-a716-446655440000";
            m.name = "Redmi G Pro 27U";
            m.bleEnabled = true;
            m.bleDeviceId = "A3F91C02";
            m.bleToken = "SUPER-SECRET-BLE-TOKEN-999";
            m.bleAddress = "AA:BB:CC:DD:EE:FF";
            m.adbEnabled = true;
            m.adbAddress = "192.168.1.50:5555";
            m.linkedDisplayKey = "edid:REDMI-27U";
            m.manualDisplayOverride = true;
            m.lastKnownLocalPort = 29;
            s["Monitors"] = BleProtocol::SerializeMonitorProfilesJson({ m });
            s["SelectedMonitorId"] = m.id;
            s["HostId"] = "A1B2C3D4";
            s["ExternalDisplaysJson"] = R"([{"displayKey":"edid:DELL","forceSoftwareGamma":false}])";
            s["DisplayAliasesJson"] = R"({"edid:DELL":"Side Display"})";
            s["PortHostOverridesJson"] = R"({"edid:REDMI-27U":{"29":1,"23":0}})";
            s["ManualDiagonalInchesMap"] = "edid:REDMI-27U\t27.0\nedid:DELL\t31.5";
            s["ForceAlphaOverlayKeys"] = "edid:HDR-OLED-1\nedid:HDR-OLED-2";
            d["OffHostAutoDisconnectEnabled"] = 1u;
            d["SyncInputSwitch"] = 1u;
            s["PeerLinkJson"] = R"({"localHostId":"A1B2C3D4","localIdPrivHex":"REAL-PEER-PRIV-KEY-HEX-0123456789","identityPrivateKeyHex":"deadbeefcafebabe","nested":[{"secretToken":"NESTED-SECRET-XYZ"}],"trustedPeer":{"peerHostId":"E5F60718"}})";
            s["TrustedPeerSlots"] = "E5F60718\tMacBook-Pro\tmacOS\t192.168.1.10";
            d["LocalSeamWarpEnabled"] = 1u;
            s["HotkeysJson"] = R"({"volumeTarget":{"mode":"cursor"}})";
            d["CaptureVolumeKeys"] = 1u;
            d["GpuiBrightnessKeysEnabled"] = 1u;
            s["SoftKvmJson"] = R"({"enabled":true,"followFocusOnInputSwitch":true})";
            // Hex-encoded CrossMouseSpeed.<hex("A1B2C3D4")>.<hex("E5F60718")>
            std::string const cmsKey = "CrossMouseSpeed."
                + PeerProtocol::BytesToHex(reinterpret_cast<uint8_t const*>("A1B2C3D4"), 8u) + "."
                + PeerProtocol::BytesToHex(reinterpret_cast<uint8_t const*>("E5F60718"), 8u);
            s[cmsKey] = R"({"crossMouseSpeedScale":1.25,"crossMouseSpeedUpdatedAtMs":1000,"crossMouseSpeedUpdatedBy":"A1B2C3D4"})";
            d["KvmEngineV3Enabled"] = 1u;
            d["ClipboardSyncEnabled"] = 1u;
            s["DefaultPasteDirectory"] = "C:\\Users\\Demo\\Downloads\\MiDisplay";
            d["AudioVolumeRoutingMode"] = 1u;
            d["AutoSpeakerAec"] = 1u;
            d["AudioRouterViewMode"] = 2u;
            d["AudioRouterExpanded"] = 1u;
            d["AudioMicExpanded"] = 0u;
            d["AudioExpandedColumn"] = 2u;
            s["AudioFocusedOutputId"] = "local:Speakers";
            s["AudioEndpointAcousticOffsets"] = "local:Speakers\t14.5";
            Config::GpuiPreferencesBits gpBits{};
            gpBits.embossDepth = 42u;
            gpBits.soft = true;
            gpBits.dark = true;
            d["GpuiPreferences"] = Config::EncodeGpuiPreferences(gpBits);
            d["GpuiHudEnabled"] = 1u;
            d["GpuiFilesNoticeEnabled"] = 0u;
            d["GpuiDevicesNoticeEnabled"] = 1u;
            d["ShowMonitorVolumeOsd"] = 1u;
            d["ShowPictureControlsInPanel"] = 1u;
            d["ShowDisplayCardInPanel"] = 1u;
            d["ShowAudioMixerInPanel"] = 1u;
            d["DebugLogging"] = 1u;
            d["FirstRunSystemAuthPrompted"] = 1u;
            s["AudioMuteRecovery"] = "ep-1\t0";
            s["AudioSessionMuteRecovery"] = "ep-1\tsess-99";
            s["AudioDefaultRenderRecoveryUid"] = "{0.0.0.00000000}.{abc}";

            auto const snap = Config::ReadLegacyRegistrySnapshot(src);
            t.Check(snap.hasLegacyData, "Legacy data detected");
            t.Check(snap.presentKeyCount >= 40u, "All §2.5 keys counted");
            t.Check(src.reads > 0u, "Read-only source queried");

            // Full export (includeSecrets = true) for internal migration
            std::string const fullJson = Config::ExportLegacyRegistryJson(snap, true);
            t.Check(fullJson.find("SUPER-SECRET-BLE-TOKEN-999") != std::string::npos,
                "Internal migration export retains BLE token under secrets");
            t.Check(fullJson.find("REAL-PEER-PRIV-KEY-HEX-0123456789") != std::string::npos,
                "Internal migration export retains real localIdPrivHex peer private key");
            t.Check(fullJson.find("deadbeefcafebabe") != std::string::npos,
                "Internal migration export retains peer private key");
            auto fullParsed = PeerProtocol::Json::Parse(fullJson);
            t.Check(fullParsed.has_value() && fullParsed->IsObject(), "Full export is valid JSON");
            auto const* reg = fullParsed->Get("registry");
            t.Check(reg && reg->IsObject(), "Export contains registry object");
            for (char const* requiredKey : {
                "Monitors", "SelectedMonitorId", "HostId", "ExternalDisplaysJson",
                "DisplayAliasesJson", "PortHostOverridesJson", "ManualDiagonalInchesMap",
                "ForceAlphaOverlayKeys", "OffHostAutoDisconnectEnabled", "SyncInputSwitch",
                "PeerLinkJson", "TrustedPeerSlots", "LocalSeamWarpEnabled", "HotkeysJson",
                "CaptureVolumeKeys", "GpuiBrightnessKeysEnabled", "SoftKvmJson", "CrossMouseSpeed",
                "KvmEngineV3Enabled", "ClipboardSyncEnabled", "DefaultPasteDirectory",
                "AudioVolumeRoutingMode", "AutoSpeakerAec", "AudioRouterViewMode",
                "AudioRouterExpanded", "AudioMicExpanded", "AudioExpandedColumn",
                "AudioFocusedOutputId", "AudioEndpointAcousticOffsets", "GpuiPreferences",
                "GpuiHudEnabled", "GpuiFilesNoticeEnabled", "GpuiDevicesNoticeEnabled",
                "ShowMonitorVolumeOsd", "ShowPictureControlsInPanel", "ShowDisplayCardInPanel",
                "ShowAudioMixerInPanel", "DebugLogging", "LaunchAtLogin",
                "FirstRunSystemAuthPrompted", "AudioMuteRecovery",
                "AudioSessionMuteRecovery", "AudioDefaultRenderRecoveryUid"
            })
            {
                t.Check(reg->Get(requiredKey) != nullptr, std::string("Missing exported §2.5 key: ") + requiredKey);
            }
            auto const* cmsObj = reg->Get("CrossMouseSpeed");
            t.Check(cmsObj && cmsObj->Get("A1B2C3D4.E5F60718") != nullptr,
                "CrossMouseSpeed.<hex>.<hex> decoded into host-pair map");
            auto const* gpObj = reg->Get("GpuiPreferences");
            t.Check(gpObj && gpObj->Get("theme")->AsString() == "soft"
                && gpObj->Get("appearance")->AsString() == "dark"
                && gpObj->Get("emboss_depth")->AsInt64() == 42,
                "GpuiPreferences decoded accurately");

            // Redacted export (includeSecrets = false) MUST NEVER leak secrets
            std::string const redactedJson = Config::ExportLegacyRegistryJson(snap, false);
            t.Check(redactedJson.find("SUPER-SECRET-BLE-TOKEN-999") == std::string::npos,
                "Redacted export never leaks BLE token");
            t.Check(redactedJson.find("REAL-PEER-PRIV-KEY-HEX-0123456789") == std::string::npos,
                "Redacted export never leaks real PeerLinkJson localIdPrivHex private key");
            t.Check(redactedJson.find("deadbeefcafebabe") == std::string::npos,
                "Redacted export never leaks peer private key");
            t.Check(redactedJson.find("NESTED-SECRET-XYZ") == std::string::npos,
                "Redacted export recurses arrays and strips nested secrets");
            t.Check(redactedJson.find("\"has_localIdPrivHex\":true") != std::string::npos,
                "Redacted export retains has_localIdPrivHex boolean indicator");
            t.Check(redactedJson.find("\"has_token\":true") != std::string::npos,
                "Redacted export retains has_token boolean indicator");
        });
    }

    void TestControlRpcDispatcher(TestRunner& t)
    {
        t.Case("JSON-RPC framing: parse error, invalid envelope, 4 MiB cap, and rpc.hello dual channel", [&] {
            MockControlEngineHost host;
            ControlRpcDispatcher rpc(host);

            auto badJson = ParseJsonOrThrow(rpc.DispatchJson("{not-json"), "parse error");
            t.Check(badJson.Get("error")->Get("code")->AsInt64() == kErrParseError, "Malformed JSON -> -32700");

            std::string oversized(kMaxFrameBytes + 16u, ' ');
            auto tooBig = ParseJsonOrThrow(rpc.DispatchJson(oversized), "oversized frame");
            t.Check(tooBig.Get("error")->Get("code")->AsInt64() == kErrInvalidRequest, ">4 MiB frame -> -32600");

            auto unknownMethod = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":1,"method":"unknown.op","params":{}})"),
                "unknown method");
            t.Check(unknownMethod.Get("error")->Get("code")->AsInt64() == kErrMethodNotFound, "Unknown method -> -32601");

            // Control channel hello
            auto helloCtrl = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":2,"method":"rpc.hello","params":{"protocol_version":1,"client_kind":"cli"}})"),
                "rpc.hello control");
            t.Check(helloCtrl.Get("result")->Get("platform")->AsString() == "windows", "Platform is windows");
            t.Check(helloCtrl.Get("result")->Get("channel")->AsString() == "control", "Control channel reported");
            t.Check(helloCtrl.Get("result")->Get("effective_actor")->AsString() == "human", "Control channel human actor");

            // Agent channel unconditionally forces AiAgent even if context claims Human
            RequestContext agentCtx{ ChannelKind::Agent, 999u, ActorKind::Human };
            auto helloAgent = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":3,"method":"rpc.hello","params":{"protocol_version":1}})", agentCtx),
                "rpc.hello agent");
            t.Check(helloAgent.Get("result")->Get("channel")->AsString() == "agent", "Agent channel reported");
            t.Check(helloAgent.Get("result")->Get("effective_actor")->AsString() == "agent", "Agent channel forces AiAgent");

            // Agent channel denied daemon.stop and mutating display/config/daemon ops (fail-closed AgentGate)
            auto agentStop = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":4,"method":"daemon.stop","params":{}})", agentCtx),
                "agent daemon.stop");
            t.Check(agentStop.Get("error")->Get("code")->AsInt64() == kErrPermissionDenied
                && agentStop.Get("error")->Get("data")->Get("code")->AsString() == "AGENT_GATE_DENIED",
                "Agent channel blocked from stopping daemon");

            auto agentBrightness = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":40,"method":"display.set_brightness","params":{"target":"@selected","value":50}})", agentCtx),
                "agent display.set_brightness");
            t.Check(agentBrightness.Get("error")->Get("code")->AsInt64() == kErrPermissionDenied
                && agentBrightness.Get("error")->Get("data")->Get("code")->AsString() == "AGENT_GATE_DENIED",
                "Agent channel blocked from display.set_brightness");

            auto agentPower = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":41,"method":"display.set_power","params":{"target":"Side","on":false}})", agentCtx),
                "agent display.set_power");
            t.Check(agentPower.Get("error")->Get("code")->AsInt64() == kErrPermissionDenied
                && agentPower.Get("error")->Get("data")->Get("code")->AsString() == "AGENT_GATE_DENIED",
                "Agent channel blocked from display.set_power");

            auto agentReload = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":42,"method":"config.reload","params":{}})", agentCtx),
                "agent config.reload");
            t.Check(agentReload.Get("error")->Get("code")->AsInt64() == kErrPermissionDenied
                && agentReload.Get("error")->Get("data")->Get("code")->AsString() == "AGENT_GATE_DENIED",
                "Agent channel blocked from config.reload");

            auto agentOpenPerm = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":43,"method":"daemon.open_permission_settings","params":{}})", agentCtx),
                "agent daemon.open_permission_settings");
            t.Check(agentOpenPerm.Get("error")->Get("code")->AsInt64() == kErrPermissionDenied
                && agentOpenPerm.Get("error")->Get("data")->Get("code")->AsString() == "AGENT_GATE_DENIED",
                "Agent channel blocked from daemon.open_permission_settings");

            // Control channel with explicit AiAgent actor (--actor agent) also fails closed on mutations
            RequestContext ctrlAgentCtx{ ChannelKind::Control, 999u, ActorKind::AiAgent };
            auto ctrlAgentSwap = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":44,"method":"display.swap_binding","params":{"target_a":"@selected","target_b":"Side"}})", ctrlAgentCtx),
                "ctrl-agent display.swap_binding");
            t.Check(ctrlAgentSwap.Get("error")->Get("code")->AsInt64() == kErrPermissionDenied
                && ctrlAgentSwap.Get("error")->Get("data")->Get("code")->AsString() == "AGENT_GATE_DENIED",
                "Control channel with AiAgent actor blocked from display.swap_binding");

            auto ctrlAgentMigWrite = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":45,"method":"config.migrate","params":{"check_only":false}})", ctrlAgentCtx),
                "ctrl-agent config.migrate write");
            t.Check(ctrlAgentMigWrite.Get("error")->Get("code")->AsInt64() == kErrPermissionDenied
                && ctrlAgentMigWrite.Get("error")->Get("data")->Get("code")->AsString() == "AGENT_GATE_DENIED",
                "AiAgent actor blocked from config.migrate(check_only=false)");

            // Read-only methods remain allowed for AiAgent (display.list, display.get, config.migrate check_only=true)
            auto agentList = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":46,"method":"display.list","params":{}})", agentCtx),
                "agent display.list");
            t.Check(agentList.Get("result") != nullptr && agentList.Get("result")->Get("displays")->AsArray()->size() == 3u,
                "Agent channel permitted read-only display.list");

            auto agentMigCheck = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":47,"method":"config.migrate","params":{"check_only":true}})", agentCtx),
                "agent config.migrate check_only");
            t.Check(agentMigCheck.Get("result") != nullptr && agentMigCheck.Get("result")->Get("legacy_preserved")->AsBool(),
                "Agent channel permitted read-only config.migrate(check_only=true)");
        });

        t.Case("5-step display selector resolution (@cursor/@selected/@builtin/@all, ID, alias, prefix, ambiguity)", [&] {
            MockControlEngineHost host;
            auto const& list = host.displays;

            // @cursor active vs locked
            auto c1 = ResolveDisplaySelector(list, "@cursor", false, false, host.selectedId);
            t.Check(c1.Ok() && c1.targets.size() == 1u && c1.targets[0].id == list[0].id, "@cursor resolves cursor screen");
            auto cLocked = ResolveDisplaySelector(list, "@cursor", false, true, host.selectedId);
            t.Check(!cLocked.Ok() && cLocked.error->machineCode == "CURSOR_UNAVAILABLE",
                "@cursor while locked returns CURSOR_UNAVAILABLE without fallback");

            // @selected & @builtin & @all
            auto sel = ResolveDisplaySelector(list, "@selected", false, false, host.selectedId);
            t.Check(sel.Ok() && sel.targets[0].id == list[0].id, "@selected resolves selected display");
            auto bi = ResolveDisplaySelector(list, "@builtin", false, false, host.selectedId);
            t.Check(bi.Ok() && bi.targets[0].builtin, "@builtin resolves internal panel");
            auto allDisallowed = ResolveDisplaySelector(list, "@all", false, false, host.selectedId);
            t.Check(!allDisallowed.Ok() && allDisallowed.error->machineCode == "INVALID_PARAMS",
                "@all rejected when allowAll == false");
            auto allAllowed = ResolveDisplaySelector(list, "@all", true, false, host.selectedId);
            t.Check(allAllowed.Ok() && allAllowed.targets.size() == 3u, "@all returns all displays when allowed");

            // Exact canonical ID, smartId, alias, and >=4-char prefix
            auto bySmart = ResolveDisplaySelector(list, "550e8400-e29b-41d4-a716-446655440000", false);
            t.Check(bySmart.Ok() && bySmart.targets[0].id == list[0].id, "Stripped smart UUID matches exact");
            auto byAlias = ResolveDisplaySelector(list, "maindesk", false);
            t.Check(byAlias.Ok() && byAlias.targets[0].id == list[0].id, "Case-insensitive alias match");
            auto byPrefix = ResolveDisplaySelector(list, "edid:DELL", false);
            t.Check(byPrefix.Ok() && byPrefix.targets[0].id == list[1].id, "Unique >=4-char prefix matches");
            auto tooShortPrefix = ResolveDisplaySelector(list, "edi", false);
            t.Check(!tooShortPrefix.Ok() && tooShortPrefix.error->machineCode == "NOT_FOUND",
                "<4-char prefix does not fuzzy-match");

            // Ambiguous prefix returns AMBIGUOUS_TARGET with candidates[] nested under error.data.details (Rust RpcErrorData parity)
            auto ambig = ResolveDisplaySelector(list, "edid:", false);
            t.Check(!ambig.Ok() && ambig.error->machineCode == "AMBIGUOUS_TARGET"
                && ambig.error->extraData.has_value()
                && ambig.error->extraData->at("candidates").AsArray()->size() == 2u,
                "Ambiguous prefix returns AMBIGUOUS_TARGET with candidates list");

            ControlRpcDispatcher rpc(host);
            auto ambigResp = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":55,"method":"display.get","params":{"target":"edid:"}})"),
                "ambiguous display.get JSON-RPC");
            auto const* errData = ambigResp.Get("error") ? ambigResp.Get("error")->Get("data") : nullptr;
            auto const* errDetails = errData ? errData->Get("details") : nullptr;
            auto const* cands = errDetails ? errDetails->Get("candidates") : nullptr;
            t.Check(errData != nullptr && errData->Get("code")->AsString() == "AMBIGUOUS_TARGET"
                && errData->Get("candidates") == nullptr
                && cands != nullptr && cands->IsArray() && cands->AsArray()->size() == 2u,
                "Serialized AMBIGUOUS_TARGET nests candidates[] under error.data.details matching Rust RpcErrorData");

            auto ambigDirect = rpc.DispatchMethod("display.get", R"({"target":"edid:"})");
            auto ambigDirectParsed = PeerProtocol::Json::Parse(ambigDirect.json);
            t.Check(!ambigDirect.ok && ambigDirectParsed.has_value()
                && ambigDirectParsed->Get("data") != nullptr
                && ambigDirectParsed->Get("data")->Get("details") != nullptr
                && ambigDirectParsed->Get("data")->Get("details")->Get("candidates") != nullptr
                && ambigDirectParsed->Get("data")->Get("details")->Get("candidates")->AsArray()->size() == 2u,
                "DispatchMethod AMBIGUOUS_TARGET nests candidates[] under data.details");
        });

        t.Case("Phase 1/2 daemon.*, config.* (pure config.toml), display.*, state.snapshot & events", [&] {
            MockControlEngineHost host;
            ControlRpcDispatcher rpc(host);
            std::vector<std::string> emittedEvents;
            rpc.SetEventSink([&](std::string const& ev) { emittedEvents.push_back(ev); });

            // daemon.status & daemon.permissions (canonical DaemonSnapshot + PermissionsSnapshot)
            auto st = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":10,"method":"daemon.status","params":{}})"),
                "daemon.status");
            t.Check(st.Get("result")->Get("mode")->AsString() == "headless"
                && st.Get("result")->Get("uptime_s")->IsInt()
                && st.Get("result")->Get("rust_core")->IsString()
                && st.Get("result")->Get("host_id")->AsString() == "host:A1B2C3D4"
                && !st.Get("result")->Get("ui_connected")->AsBool(),
                "daemon.status matches frozen DaemonSnapshot schema");

            auto perms = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":11,"method":"daemon.permissions","params":{"refresh":true}})"),
                "daemon.permissions");
            t.Check(perms.Get("result")->Get("input_service")->Get("state")->AsString() == "installed"
                && perms.Get("result")->Get("bluetooth_authorized")->AsBool(),
                "daemon.permissions matches frozen PermissionsSnapshot schema");

            // config.set updates config.toml cleanly without Phase 1 Registry mirroring
            auto partialUiSet = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":119,"method":"config.set","params":{"entries":{"ui.panel.show_audio_mixer":false}}})"),
                "config.set partial UI bit");
            t.Check(partialUiSet.Get("result")->Get("updated")->AsArray()->size() == 1u
                && host.configStore["ui.panel.show_audio_mixer"].AsBool(true) == false,
                "config.set updates UI key directly in config store");

            auto cfgSet = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":12,"method":"config.set","params":{"entries":{"ui.theme":"soft","ui.appearance":"dark","ui.emboss_depth":65}}})"),
                "config.set");
            t.Check(cfgSet.Get("result")->Get("updated")->AsArray()->size() == 3u
                && host.configStore["ui.theme"].AsString() == "soft"
                && host.configStore["ui.emboss_depth"].AsInt64() == 65,
                "3 config keys updated in pure config.toml store");

            // config.set rejects invalid enum/range with INVALID_CONFIG
            auto badCfg = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":13,"method":"config.set","params":{"entries":{"ui.emboss_depth":150}}})"),
                "config.set invalid");
            t.Check(badCfg.Get("error")->Get("data")->Get("code")->AsString() == "INVALID_CONFIG",
                "Out-of-range emboss_depth rejected with INVALID_CONFIG");

            // config.migrate check_only
            auto mig = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":14,"method":"config.migrate","params":{"check_only":true}})"),
                "config.migrate");
            t.Check(mig.Get("result")->Get("legacy_preserved")->AsBool()
                && mig.Get("result")->Get("exported_key_count")->AsInt64() == 44,
                "config.migrate reports read-only preservation");

            // display.list, display.set_brightness (delta & @all), display.set_input, display.set_power protection
            auto dList = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":15,"method":"display.list","params":{}})"),
                "display.list");
            t.Check(dList.Get("result")->Get("displays")->AsArray()->size() == 3u, "3 displays listed");

            auto bDelta = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":16,"method":"display.set_brightness","params":{"target":"@selected","delta":10}})"),
                "display.set_brightness delta");
            t.Check(host.brightnessWrites.back().second == 80, "Delta +10 applied to brightness 70 -> 80");

            auto bAll = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":17,"method":"display.set_brightness","params":{"target":"@all","value":45}})"),
                "display.set_brightness @all");
            t.Check(bAll.Get("result")->Get("applied")->AsArray()->size() == 3u, "@all brightness applied to 3 displays");

            auto inp = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":18,"method":"display.set_input","params":{"target":"@selected","input":"dp"}})"),
                "display.set_input");
            t.Check(!host.inputWrites.empty() && std::get<2>(host.inputWrites.back()) == 29u,
                "Smart monitor 'dp' resolves to source code 29");

            auto inpDdc = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":19,"method":"display.set_input","params":{"target":"Side","input":"dp"}})"),
                "display.set_input ddc");
            t.Check(std::get<2>(host.inputWrites.back()) == 15u, "DDC monitor 'dp' resolves to VCP 0x60 code 15");

            // Power off 2 displays -> ok; power off last active display -> CONFLICT (-32005)
            auto pOff1 = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":20,"method":"display.set_power","params":{"target":"Side","on":false}})"),
                "power off 1");
            t.Check(pOff1.Get("result")->Get("powered_on")->AsBool() == false, "Power off 1st screen succeeded");
            auto pOff2 = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":21,"method":"display.set_power","params":{"target":"@builtin","on":false}})"),
                "power off 2");
            t.Check(pOff2.Get("result")->Get("powered_on")->AsBool() == false, "Power off 2nd screen succeeded");
            auto pOffLast = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":22,"method":"display.set_power","params":{"target":"@selected","on":false}})"),
                "power off last");
            t.Check(pOffLast.Get("error")->Get("code")->AsInt64() == kErrConflict
                && pOffLast.Get("error")->Get("data")->Get("code")->AsString() == "CONFLICT",
                "Anti-zero-screen protection blocks powering off last active display");

            // Rename length validation + valid rename
            auto badRename = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":23,"method":"display.rename","params":{"target":"Side","name":"ThisNameIsWayTooLongForLimit"}})"),
                "display.rename too long");
            t.Check(badRename.Get("error")->Get("code")->AsInt64() == kErrInvalidParams, ">16 char rename rejected");
            auto okRename = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":24,"method":"display.rename","params":{"target":"Side","name":"Studio Right"}})"),
                "display.rename ok");
            t.Check(okRename.Get("result")->Get("name")->AsString() == "Studio Right", "Valid rename accepted");

            // state.snapshot & events.subscribe with include_snapshot + event structural flag check
            auto sub = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":25,"method":"events.subscribe","params":{"topics":["display","config"],"include_snapshot":true}})"),
                "events.subscribe");
            t.Check(sub.Get("result")->Get("snapshot")->Get("schema_version")->AsInt64() == 1,
                "events.subscribe include_snapshot returns canonical snapshot");

            t.Check(!emittedEvents.empty(), "Events were emitted during mutations");
            auto ev0 = PeerProtocol::Json::Parse(emittedEvents.front());
            t.Check(ev0.has_value()
                && ev0->Get("method")->AsString() == "event"
                && ev0->Get("params")->Get("structural")->AsBool() == false
                && ev0->Get("params")->Get("seq")->AsInt64() >= 1,
                "Event notification follows Spec §3.4 envelope with structural=false for non-structural updates");

            // Swap binding emits structural=true event
            auto sw = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":26,"method":"display.swap_binding","params":{"target_a":"@selected","target_b":"Side"}})"),
                "display.swap_binding");
            t.Check(sw.Get("result")->Get("swapped")->AsBool(), "swap_binding succeeded");
            auto evLast = PeerProtocol::Json::Parse(emittedEvents.back());
            t.Check(evLast.has_value() && evLast->Get("params")->Get("structural")->AsBool() == true,
                "Topology mutation sets structural=true");

            // Graceful daemon.stop on Control channel
            auto stopResp = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":27,"method":"daemon.stop","params":{"graceful":true,"restore_displays":true}})"),
                "daemon.stop");
            t.Check(stopResp.Get("result")->Get("stopping")->AsBool()
                && host.shutdownRequested && host.lastShutdownGraceful && host.lastShutdownRestore,
                "daemon.stop triggers graceful display-restoring shutdown");

            // Direct DispatchMethod (used by MdControlRpcDispatchFn) + structured event sink
            std::vector<std::tuple<std::string, std::string, bool, std::string>> structuredEvents;
            rpc.SetStructuredEventSink([&](std::string_view topic, std::string_view kind, bool structural, std::string const& payload) {
                structuredEvents.emplace_back(std::string(topic), std::string(kind), structural, payload);
            });
            auto directOk = rpc.DispatchMethod("display.set_brightness", R"({"target":"@selected","value":62})");
            t.Check(directOk.ok && directOk.jsonRpcErrorCode == 0
                && directOk.json.find("\"brightness\":62") != std::string::npos,
                "DispatchMethod returns result JSON directly for md_control_* FFI");
            t.Check(!structuredEvents.empty()
                && std::get<0>(structuredEvents.back()) == "display"
                && std::get<1>(structuredEvents.back()) == "display.brightness_changed"
                && std::get<2>(structuredEvents.back()) == false,
                "StructuredEventSink emits topic/kind/structural/payload for md_control_broadcast_event");

            auto directErr = rpc.DispatchMethod("display.get", R"({"target":"@all"})");
            t.Check(!directErr.ok && directErr.jsonRpcErrorCode == kErrInvalidParams
                && directErr.json.find("\"INVALID_PARAMS\"") != std::string::npos,
                "DispatchMethod returns full RpcError JSON on failure");
        });
    }

    void TestTransferAndClipboardHistoryStore(TestRunner& t)
    {
        using namespace MiDisplay::EngineHistory;

        t.Case("EngineHistory: canonical ID parsing & 10-item clipboard ring + <=4 KiB thumbnails", [&] {
            t.Check(FormatClipboardEntryId(7u) == "clip:7", "Canonical clipboard ID format");
            t.Check(ParseClipboardEntryId("clip:42") == std::optional<uint32_t>(42u), "Parse clip:42");
            t.Check(ParseClipboardEntryId("42") == std::optional<uint32_t>(42u), "Parse bare 42");
            t.Check(!ParseClipboardEntryId("clip:0").has_value(), "Reject clip:0");
            t.Check(!ParseClipboardEntryId("clip:abc").has_value(), "Reject non-numeric clip ID");
            t.Check(FormatTransferEntryId(19u) == "xfer:19", "Canonical transfer ID format");
            t.Check(ParseTransferSlotId("xfer:19") == std::optional<uint32_t>(19u), "Parse xfer:19");
            t.Check(!ParseTransferSlotId("xfer:0").has_value(), "Reject xfer:0");

            TransferAndClipboardHistoryStore store;
            // Local copy before any peer owner must be ignored
            t.Check(store.RecordClipboardText("orphan local", "LOCAL", "MyPC", 100u, /*local=*/true) == 0u,
                "Local clipboard copy ignored when no peer session owner exists");

            // Record 12 text items from peer A -> ring retains newest 10 items
            uint32_t firstId = 0u;
            uint32_t lastId = 0u;
            for (int i = 1; i <= 12; ++i)
            {
                uint32_t const id = store.RecordClipboardText(
                    "Line1\r\nItem #" + std::to_string(i), "PEER_A", "MacBook", 1000u + static_cast<uint64_t>(i), false);
                t.Check(id != 0u, "Text item recorded");
                if (i == 1) firstId = id;
                lastId = id;
            }
            auto entries = store.GetClipboardEntries();
            t.Check(entries.size() == kMaxClipboardHistory && entries.size() == 10u, "Ring strictly capped at 10 items");
            t.Check(entries.front().id == lastId && entries.front().canonicalId == FormatClipboardEntryId(lastId),
                "Newest entry is at front with canonical ID");
            t.Check(entries.front().textPreview == "Line1 Item #12", "CRLF normalized to single space in preview");
            t.Check(!store.FindClipboardPayload(firstId).has_value(), "Evicted item #1 payload removed");
            auto newestPayload = store.FindClipboardPayload(lastId);
            t.Check(newestPayload.has_value() && !newestPayload->isImage && newestPayload->utf8Text == "Line1\r\nItem #12",
                "Newest text payload recoverable for copy_item");

            // Image entry + bounded thumbnail enforcement (<= 4096 bytes)
            uint32_t const imgId = store.RecordClipboardImage({ 0x89u, 'P', 'N', 'G' }, "PEER_A", "MacBook", 2000u, false);
            t.Check(imgId != 0u, "Image entry recorded");
            t.Check(!store.SetClipboardThumbnail(imgId, std::string(kMaxThumbnailBytes + 1u, 'A')),
                "Thumbnails > 4096 bytes strictly rejected");
            t.Check(!store.SetClipboardThumbnail(lastId, "ZmFrZS1qcGVn"),
                "Thumbnails rejected for text entries");
            t.Check(store.SetClipboardThumbnail(imgId, "ZmFrZS1qcGVn"),
                "<= 4096-byte thumbnail attached to image entry");
            auto withImg = store.GetClipboardEntries(3u);
            t.Check(withImg.size() == 3u && withImg[0].id == imgId && withImg[0].isImage
                && withImg[0].thumbnail == "ZmFrZS1qcGVn",
                "Thumbnail metadata returned in summary without raw PNG bytes");

            // Oversized > 2 MiB text stored as previewOnly (not copyable)
            std::string huge(kMaxClipboardPayloadBytes + 64u, 'Z');
            uint32_t const hugeId = store.RecordClipboardText(huge, "PEER_A", "MacBook", 2001u, false);
            t.Check(hugeId != 0u && !store.FindClipboardPayload(hugeId).has_value(),
                ">2 MiB item retained as previewOnly and not copyable");

            // Armed remote file entry + DisarmClipboardTop
            uint32_t const fileId = store.RecordClipboardFiles("video", "clip.mp4", "PEER_A", "MacBook", 2002u, false, true);
            t.Check(fileId != 0u && store.GetClipboardEntries(1u)[0].armed, "Armed file entry marked armed");
            t.Check(store.SetClipboardThumbnail(fileId, "dmlkZW8tdGh1bWI="), "Video file entry accepts thumbnail");
            store.DisarmClipboardTop();
            t.Check(!store.GetClipboardEntries(1u)[0].armed, "DisarmClipboardTop clears armed bit");

            // Switching peer owner or disabling sync clears ring
            t.Check(store.SyncClipboardOwner("PEER_B", true), "Peer switch clears previous peer's clipboard history");
            t.Check(store.ClipboardHistoryCount() == 0u, "History empty after peer switch");
            t.Check(store.RecordClipboardText("Peer B note", "PEER_B", "Studio", 3000u, false) != 0u, "Peer B item recorded");
            t.Check(store.SyncClipboardOwner("PEER_B", false), "Disabling sync clears clipboard history");
            t.Check(store.RecordClipboardText("Blocked", "PEER_B", "Studio", 3001u, false) == 0u, "Writes blocked when sync disabled");
        });

        t.Case("EngineHistory: 20-item transfer archive, peer scope isolation & guarded thumbnails", [&] {
            TransferAndClipboardHistoryStore store;

            // Active transfer starts at t=100, progresses at t=105, completes at t=110
            TransferObservation rx1{};
            rx1.slotId = 1u;
            rx1.isSending = false;
            rx1.phase = TransferPhaseKind::Active;
            rx1.percent = 25;
            rx1.filesDone = 0;
            rx1.totalFiles = 1;
            rx1.bytesDone = 2500u;
            rx1.totalBytes = 10000u;
            rx1.headline = "C:\\Downloads\\photo.png";
            rx1.firstPathUtf8 = "C:\\Downloads\\photo.png";
            rx1.destDirUtf8 = "C:\\Downloads";

            auto r1 = store.ObserveTransfers("PEER_A", "MacBook", true, { rx1 }, 100u);
            t.Check(r1.scopeChanged && r1.pendingThumbnails.empty(), "Initial peer scope initialized; active transfer requests no thumbnail");
            t.Check(store.ActiveTransferCount() == 1u && store.FinishedTransferCount() == 0u, "1 active transfer tracked");

            // Progress tick preserves original start timestamp (100)
            rx1.percent = 60;
            (void)store.ObserveTransfers("PEER_A", "MacBook", true, { rx1 }, 105u);
            auto activeList = store.ListTransfers(/*includeFinished=*/false);
            t.Check(activeList.size() == 1u && activeList[0].stampEpochSec == 100u && activeList[0].title == "photo.png",
                "Active transfer preserves start stamp and basename");

            // Complete rx1 -> archived + thumbnail request emitted
            rx1.phase = TransferPhaseKind::Completed;
            rx1.percent = 100;
            rx1.filesDone = 1;
            rx1.bytesDone = 10000u;
            auto rDone = store.ObserveTransfers("PEER_A", "MacBook", true, { rx1 }, 110u);
            t.Check(rDone.archiveChanged && rDone.pendingThumbnails.size() == 1u,
                "Completed received image emits 1 thumbnail request");
            auto const& req = rDone.pendingThumbnails[0];
            t.Check(req.slotId == 1u && req.canonicalId == "xfer:1" && req.firstPathUtf8 == "C:\\Downloads\\photo.png",
                "Thumbnail request carries exact guard tuple");

            // Guarded thumbnail attachment: reject wrong generation/stamp/path/>4KiB, accept exact match
            t.Check(!store.SetTransferThumbnail(req.generation + 1u, req.slotId, req.stampEpochSec, req.firstPathUtf8, "b2s="),
                "Stale generation thumbnail rejected");
            t.Check(!store.SetTransferThumbnail(req.generation, req.slotId, req.stampEpochSec + 1u, req.firstPathUtf8, "b2s="),
                "Mismatched stamp thumbnail rejected");
            t.Check(!store.SetTransferThumbnail(req.generation, req.slotId, req.stampEpochSec, "C:\\Other\\photo.png", "b2s="),
                "Mismatched path thumbnail rejected");
            t.Check(!store.SetTransferThumbnail(req.generation, req.slotId, req.stampEpochSec, req.firstPathUtf8, std::string(kMaxThumbnailBytes + 1u, 'X')),
                "Oversized >4 KiB transfer thumbnail rejected");
            t.Check(store.SetTransferThumbnail(req.generation, req.slotId, req.stampEpochSec, req.firstPathUtf8, "anBlZy1wcmV2aWV3"),
                "Exact-match bounded transfer thumbnail accepted");

            // Truncated POD path must NOT emit thumbnail request
            TransferObservation truncRx = rx1;
            truncRx.slotId = 2u;
            truncRx.pathTruncated = true;
            auto rTrunc = store.ObserveTransfers("PEER_A", "MacBook", true, { truncRx }, 111u);
            t.Check(rTrunc.pendingThumbnails.empty(), "Truncated path never requests Shell thumbnail");

            // Archive 22 more completed transfers -> strictly capped at 20 newest items
            for (uint32_t s = 3u; s <= 24u; ++s)
            {
                TransferObservation done{};
                done.slotId = s;
                done.isSending = true;
                done.phase = TransferPhaseKind::Completed;
                done.percent = 100;
                done.totalFiles = 1;
                done.headline = "doc-" + std::to_string(s) + ".pdf";
                done.destDirUtf8 = "C:\\Downloads";
                auto r = store.ObserveTransfers("PEER_A", "MacBook", true, { done }, 200u + s);
                t.Check(r.pendingThumbnails.empty(), "Sending PDF never requests thumbnail");
            }
            t.Check(store.FinishedTransferCount() == kMaxFinishedTransfers && store.FinishedTransferCount() == 20u,
                "Completed transfer archive strictly capped at 20 items");
            auto allArchived = store.ListTransfers(true);
            t.Check(allArchived.front().slotId == 24u && allArchived.back().slotId == 5u,
                "Archive retains newest 20 items in newest-first order");

            // Simulating UI disconnect/reconnect: engine retains full archive + reveal paths
            auto paths24 = store.FindRevealPaths("xfer:24");
            t.Check(paths24.has_value() && paths24->second == "C:\\Downloads", "Reveal path preserved in engine");
            t.Check(store.DismissTransfer("xfer:24") && store.FinishedTransferCount() == 19u,
                "DismissTransfer removes entry from archive");

            // Peer switch: old completed slot 23 must NEVER be re-archived under PEER_B,
            // and surviving live slot 25 from PEER_A stays controllable with redacted metadata & NO reveal paths!
            TransferObservation oldCompleted{};
            oldCompleted.slotId = 23u;
            oldCompleted.phase = TransferPhaseKind::Completed;
            oldCompleted.headline = "secret-from-peer-a.png";
            oldCompleted.firstPathUtf8 = "C:\\Secret\\a.png";

            TransferObservation oldLive{};
            oldLive.slotId = 25u;
            oldLive.phase = TransferPhaseKind::Active;
            oldLive.percent = 40;
            oldLive.headline = "old-live.zip";
            oldLive.firstPathUtf8 = "C:\\Secret\\old-live.zip";

            auto rSwitch = store.ObserveTransfers("PEER_B", "Studio", true, { oldLive, oldCompleted }, 500u);
            t.Check(rSwitch.scopeChanged && store.FinishedTransferCount() == 0u,
                "Peer switch clears old archive and refuses to re-archive old terminal slot 23");
            auto liveAfterSwitch = store.ListTransfers(true);
            t.Check(liveAfterSwitch.size() == 1u
                && liveAfterSwitch[0].slotId == 25u
                && liveAfterSwitch[0].isPreviousScope
                && liveAfterSwitch[0].peerName == "先前连接"
                && !liveAfterSwitch[0].canReveal
                && !store.FindRevealPaths("xfer:25").has_value(),
                "Surviving live slot from prior peer stays controllable without leaking metadata or reveal paths");

            // Fresh slot 26 started under PEER_B archives normally!
            TransferObservation freshB{};
            freshB.slotId = 26u;
            freshB.phase = TransferPhaseKind::Completed;
            freshB.percent = 100;
            freshB.totalFiles = 1;
            freshB.headline = "new-b.jpg";
            freshB.firstPathUtf8 = "C:\\Downloads\\new-b.jpg";
            freshB.destDirUtf8 = "C:\\Downloads";
            auto rFresh = store.ObserveTransfers("PEER_B", "Studio", true, { freshB }, 510u);
            t.Check(rFresh.archiveChanged && store.FinishedTransferCount() == 1u
                && rFresh.pendingThumbnails.size() == 1u
                && store.ListTransfers(true).front().peerName == "Studio",
                "Fresh transfer slot under new peer archives cleanly with thumbnail request");
        });
    }

    void TestCanonicalHotkeyParser(TestRunner& t)
    {
        t.Case("Hotkey parser: canonical combos, function keys, legacy <mods>:<vk> & invalid rejection", [&] {
            auto k1 = ParseCanonicalHotkeyCombo("Ctrl+Alt+K");
            t.Check(k1.has_value()
                && k1->win32Modifiers == (Hotkeys::kModControl | Hotkeys::kModAlt)
                && k1->vk == 'K',
                "Parses Ctrl+Alt+K");
            t.Check(FormatCanonicalHotkeyCombo(k1->win32Modifiers, k1->vk) == "Ctrl+Alt+K",
                "Formats Ctrl+Alt+K canonically");

            auto kSpaced = ParseCanonicalHotkeyCombo("Ctrl + Cmd + K");
            t.Check(kSpaced.has_value()
                && kSpaced->win32Modifiers == (Hotkeys::kModControl | Hotkeys::kModWin)
                && kSpaced->vk == 'K',
                "Parses spaced Ctrl + Cmd + K (Cmd -> Win)");

            auto kFn = ParseCanonicalHotkeyCombo("F15");
            t.Check(kFn.has_value() && kFn->win32Modifiers == 0u && kFn->vk == (Hotkeys::kVkF1 + 14u),
                "Parses bare F15 function key");
            t.Check(FormatCanonicalHotkeyCombo(kFn->win32Modifiers, kFn->vk) == "F15", "Formats F15");

            auto kPg = ParseCanonicalHotkeyCombo("Ctrl+Shift+PageUp");
            t.Check(kPg.has_value() && kPg->vk == Hotkeys::kVkPrior, "Parses Ctrl+Shift+PageUp");

            auto kLegacy = ParseCanonicalHotkeyCombo("3:75"); // kModAlt(1)|kModControl(2) + 'K'(75)
            t.Check(kLegacy.has_value()
                && kLegacy->win32Modifiers == (Hotkeys::kModAlt | Hotkeys::kModControl)
                && kLegacy->vk == 'K',
                "Parses legacy Win32 <mods>:<vk>");

            t.Check(!ParseCanonicalHotkeyCombo("").has_value(), "Reject empty combo");
            t.Check(!ParseCanonicalHotkeyCombo("K").has_value(), "Reject bare non-F key");
            t.Check(!ParseCanonicalHotkeyCombo("Shift+K").has_value(), "Reject Shift-only non-F key");
            t.Check(!ParseCanonicalHotkeyCombo("Ctrl+Ctrl+K").has_value(), "Reject duplicate modifier");
            t.Check(!ParseCanonicalHotkeyCombo("K+Ctrl").has_value(), "Reject modifier after key");
            t.Check(!ParseCanonicalHotkeyCombo("Ctrl+A+B").has_value(), "Reject multiple keys");
            t.Check(!ParseCanonicalHotkeyCombo("Ctrl+NotAKey").has_value(), "Reject unknown key token");
        });
    }

    void TestPhase2DomainBackends(TestRunner& t)
    {
        t.Case("Phase 2 IControlEngineHost backing contracts across all 12 new domains + display tools", [&] {
            MockControlEngineHost host;
            auto const& disp0 = host.displays[0];
            auto const& disp1 = host.displays[1];

            // Display DDC / ADB / BLE / handoff tools
            t.Check(host.CancelDisplayHandoff(std::nullopt).ok, "CancelDisplayHandoff ok");
            t.Check(host.ProbeDisplayDdc(disp1).ok, "ProbeDisplayDdc ok");
            t.Check(host.SetDisplayBackend(disp1, "gamma").ok, "SetDisplayBackend ok");
            t.Check(!host.SetDisplayBackend(disp1, "bogus").ok, "SetDisplayBackend rejects invalid backend");
            t.Check(host.SetDisplayInches(disp1, 27.0).ok, "SetDisplayInches ok");
            t.Check(!host.SetDisplayInches(disp1, 2.0).ok, "SetDisplayInches rejects <5.0");
            t.Check(host.AddDisplayDdcPort(disp1, 0x60u, 0x11u, "HDMI 1").ok, "AddDisplayDdcPort ok");
            t.Check(host.EditDisplayDdcPort(disp1, 0x60u, 0x11u, "Work HDMI").ok, "EditDisplayDdcPort ok");
            t.Check(host.LearnDisplayDdcPort(disp1, 0x60u, 0x12u).ok, "LearnDisplayDdcPort ok");
            t.Check(host.SaveDisplayDdcPort(disp1, 0x60u, 0x12u, "HDMI 2").ok, "SaveDisplayDdcPort ok");
            t.Check(host.RemoveDisplayDdcPort(disp1, 0x60u, 0x12u).ok, "RemoveDisplayDdcPort ok");
            t.Check(host.ResetDisplayDdcPorts(disp1).ok, "ResetDisplayDdcPorts ok");
            t.Check(host.PullDisplayDdc(disp1).ok, "PullDisplayDdc ok");
            t.Check(host.StartSmartMonitorScan().ok, "StartSmartMonitorScan ok");
            t.Check(host.SetSmartMonitorAdbAddress(disp0, "192.168.1.50:5555").ok, "SetSmartMonitorAdbAddress ok");
            t.Check(host.SetSmartMonitorAdbEnabled(disp0, true).ok, "SetSmartMonitorAdbEnabled ok");
            t.Check(host.TestSmartMonitorAdb(disp0).ok, "TestSmartMonitorAdb ok");
            t.Check(host.BindSmartMonitorAdb(disp0, "192.168.1.50:5555").ok, "BindSmartMonitorAdb ok");
            t.Check(host.MoveSmartMonitorAdb(disp0, disp1).ok, "MoveSmartMonitorAdb ok");
            t.Check(host.UnbindSmartMonitorAdb(disp0).ok, "UnbindSmartMonitorAdb ok");
            t.Check(host.RestartAdbServer().ok, "RestartAdbServer ok");
            t.Check(host.StartBleDiscovery().ok && host.StopBleDiscovery().ok, "BLE discovery start/stop ok");
            auto pairOut = host.PairSmartMonitorBle(disp0, "A3F91C02", "", "SUPER-SECRET-TOKEN");
            t.Check(pairOut.ok && pairOut.data.has_value()
                && pairOut.data->at("has_ble_token").AsBool()
                && PeerProtocol::Json::Stringify(Value(*pairOut.data)).find("SUPER-SECRET-TOKEN") == std::string::npos,
                "PairSmartMonitorBle NEVER echoes raw BLE token");
            t.Check(host.DeploySmartMonitorBle(disp0).ok && host.RepairSmartMonitorBle(disp0).ok
                && host.SetSmartMonitorBleEnabled(disp0, true).ok && host.ForgetSmartMonitor(disp0).ok,
                "BLE deploy/repair/enable/forget ok");

            // UI domain: fails closed with GUI_NOT_CONNECTED when disconnected and launchUi=false
            auto uiDenied = host.OpenUiSurface("panel", /*launchUi=*/false);
            t.Check(!uiDenied.ok && uiDenied.error->jsonRpcCode == kErrGuiNotConnected
                && uiDenied.error->machineCode == "GUI_NOT_CONNECTED",
                "OpenUiSurface returns GUI_NOT_CONNECTED when offline and launchUi=false");
            t.Check(host.OpenUiSurface("panel", /*launchUi=*/true).ok && host.GetUiStatus().connected,
                "OpenUiSurface with launchUi=true connects UI");
            t.Check(host.PreviewHud(false).ok && host.TestNotice(false).ok && host.QuitUi().ok && !host.GetUiStatus().connected,
                "UI preview/notice/quit lifecycle works");

            // Layout & Topology
            t.Check(host.ApplyLayoutMoves({ LayoutMoveSpec{ "H1|D1", 100.0, 0.0 } }, true, true).ok
                && host.GetLayoutState().canUndo && host.UndoLayout().ok && !host.GetLayoutState().canUndo,
                "Layout move + undo works");
            t.Check(host.SetLocalSeamWarp(true).ok && host.StartCalibration().ok
                && host.FinishCalibration().ok && host.CancelCalibration().ok,
                "Layout seam warp + calibration ok");
            t.Check(host.MergeTopologyMonitors(std::nullopt, "topo:ep:A", "topo:ep:B").ok
                && host.SeparateTopologySuspect(1u).ok && host.SplitTopologyMonitor("topo:grp:1").ok
                && host.WireTopologyPort("topo:grp:1", "p1", "mac").ok
                && host.ActivateTopologyPort("topo:grp:1", "p1", "hardware").ok
                && host.SetTopologyMonitorBrightness("topo:grp:1", 65).ok
                && host.AddTopologyPort("topo:grp:1", "dp").ok
                && host.LabelTopologyPort("topo:grp:1", "p1", "DP 1").ok
                && host.RemoveTopologyPort("topo:grp:1", "p1").ok,
                "All 9 topology mutators ok");

            // Peer & KVM
            t.Check(host.ScanPeers().ok && host.ConnectPeer(std::nullopt, "192.168.1.20").ok
                && host.ApprovePendingPeer(std::nullopt).ok && host.RejectPendingPeer(std::nullopt).ok
                && host.ResumeTrustedPeerSlot("host:E5F60718").ok && host.ForgetTrustedPeer("host:E5F60718").ok
                && host.ReconnectPeer().ok && host.DisconnectPeer().ok
                && host.PeerDdcPull(std::nullopt).ok && host.PeerDdcPush(std::nullopt, 15u).ok,
                "All peer backing methods ok");
            t.Check(host.SetKvmCrossing(true).ok && host.SetKvmLock(true).ok
                && host.ReclaimKvmCursor().ok && host.SetKvmFocusFollow(true).ok
                && host.SetKvmMouseSpeed(std::nullopt, 120u).ok && host.FocusKvmHost("host:E5F60718").ok
                && host.GetKvmStatus().mouseSpeedPercent == std::optional<uint32_t>(120u),
                "All KVM backing methods ok");

            // Clipboard & Transfer backed by engine-owned historyStore
            t.Check(host.historyStore.RecordClipboardText("hello world", "PEER_A", "Mac", 100u) == 1u,
                "Seeded engine clipboard history");
            t.Check(host.GetClipboardHistory(10u).size() == 1u && host.CopyClipboardHistoryItem(1u).ok
                && host.SetClipboardEnabled(true).ok && host.SetClipboardPasteDir("C:\\Downloads").ok
                && host.PasteArmedRemoteFiles("C:\\OneShotTemp").ok
                && host.GetClipboardStatus().defaultPasteDirectory == "C:\\Downloads"
                && host.DiscardArmedRemoteFiles().ok
                && host.ClearClipboardHistory().ok && host.GetClipboardHistory(10u).empty(),
                "All clipboard backing methods ok (one-shot paste preserves defaultPasteDirectory)");
            t.Check(host.PauseTransfer("xfer:1").ok && host.ResumeTransfer("xfer:1").ok
                && host.CancelTransfer("xfer:1").ok && host.DismissTransfer("xfer:1").ok
                && !host.RevealTransfer("xfer:999").ok,
                "All transfer backing methods ok");

            // Audio, Hotkey, Diag, Update
            AudioOptionsUpdate aOpts{};
            aOpts.aec = true;
            aOpts.viewMode = "matrix";
            t.Check(host.RescanAudioDevices().ok && host.CalibrateAudioEndpoint(std::nullopt).ok
                && host.DisconnectAudioOutput("audio:local:Spk").ok
                && host.SetAudioRoute("host:A1", "audio:local:Spk", true).ok
                && host.SetAudioVolume("master", 65).ok && host.SetAudioMute("master", true).ok
                && host.SetAudioFocus("audio:local:Spk").ok && host.SetAudioOptions(aOpts).ok
                && host.GetAudioStatus().masterVolume == 65u && host.GetAudioStatus().masterMuted,
                "All audio backing methods ok");
            t.Check(host.SetHotkey("kvm_toggle", "Ctrl+Alt+K", std::nullopt).ok
                && !host.SetHotkey("kvm_toggle", "BareKey", std::nullopt).ok
                && host.ClearHotkey("brightness_up").ok && host.ResetHotkeys(std::nullopt).ok,
                "All hotkey backing methods ok");
            t.Check(host.ExportDiagReport(std::nullopt, true).ok && host.ClearDiagLogs().ok && host.OpenDiagLogs().ok,
                "All diag backing methods ok");
            t.Check(host.CheckForUpdates().ok && host.InstallUpdate(false).ok && host.CancelUpdate().ok,
                "All update backing methods ok");

            // Agent: strict §4.2 non-escalation check (accepts both observe & observe_only)
            auto elev = host.RequestAgentElevation("interactive", false);
            auto elevObs = host.RequestAgentElevation("observe_only", false);
            t.Check(!elev.ok && elev.error->jsonRpcCode == kErrPermissionDenied
                && elev.error->machineCode == "HUMAN_CONFIRM_REQUIRED"
                && !elevObs.ok && elevObs.error->machineCode == "HUMAN_CONFIRM_REQUIRED",
                "RequestAgentElevation strictly refuses CLI/RPC elevation with HUMAN_CONFIRM_REQUIRED");
            t.Check(host.SetAgentOff("safety").ok && host.PauseAgent("human").ok && host.RevokeAgent("done").ok
                && host.ExportAgentAudit(std::nullopt).ok && host.VerifyAgentAudit(std::nullopt, std::nullopt).ok,
                "Safe agent downgrade/pause/revoke/audit operations ok");
        });
    }

#ifdef MIDISPLAY_TEST_LINK_RUST_CORE
    void TestRustControlBridgeLiveFfi(TestRunner& t)
    {
        t.Case("RustControlBridge live FFI: LegacyRegistryExporter -> md_control_* -> ControlRpcDispatcher", [&] {
            namespace fs = std::filesystem;
            std::error_code ec;
            fs::path const tempDir = fs::temp_directory_path(ec)
                / ("midisplay-win-bridge-test-" + std::to_string(reinterpret_cast<uintptr_t>(&t)));
            fs::remove_all(tempDir, ec);
            fs::create_directories(tempDir, ec);
            struct DirCleanup { fs::path p; ~DirCleanup() { std::error_code e; fs::remove_all(p, e); } } cleanup{ tempDir };

            MockControlEngineHost mockHost;
            ControlRpcDispatcher rpc(mockHost);

            struct FfiCtx { ControlRpcDispatcher* rpc; } ffiCtx{ &rpc };
            auto dispatchCb = [](
                void* ud, uint8_t ch, uint8_t actor, uint32_t, uint32_t pid,
                char const* method, uint8_t const* paramsPtr, size_t paramsLen, MdByteSlice* out) -> int32_t {
                auto* ctx = static_cast<FfiCtx*>(ud);
                std::string_view params(
                    paramsPtr ? reinterpret_cast<char const*>(paramsPtr) : "", paramsLen);
                return DispatchMethodToMdByteSlice(*ctx->rpc, ch, actor, pid, method ? method : "", params, out);
            };

            RustControlHost::Options opt{};
            opt.configDirOverrideUtf8 = tempDir.string();
            opt.engineVersionUtf8 = "2.5.0-bridge-test";
            opt.hostIdUtf8 = "A1B2C3D4";
            opt.headlessMode = true;
            opt.enableFileWatcher = false;
            opt.userData = &ffiCtx;
            opt.onRpcDispatch = +dispatchCb;

            MdStatus st = MD_OK;
            auto hostOpt = RustControlHost::Create(opt, &st);
            t.Check(hostOpt.has_value() && st == MD_OK, "RustControlHost::Create succeeded");
            auto& ctrl = *hostOpt;

            auto paths = ctrl.GetPaths();
            t.Check(paths.has_value() && paths->isolated
                && paths->configDirHash8.size() == 8u
                && !paths->controlEndpoint.empty() && !paths->agentEndpoint.empty(),
                "md_control_get_paths_json returned isolated endpoints and 8-char hash8");

            // Export full §2.5 Windows Registry snapshot via LegacyRegistryExporter and migrate via Rust C ABI
            CountingLegacySource src;
            BleProtocol::MonitorProfileData m{};
            m.id = "550e8400-e29b-41d4-a716-446655440000";
            m.name = "Redmi G Pro 27U";
            m.bleEnabled = true;
            m.bleDeviceId = "A3F91C02";
            m.bleToken = "BRIDGE-SECRET-TOKEN-42";
            m.bleAddress = "AA:BB:CC:DD:EE:FF";
            m.adbEnabled = true;
            m.adbAddress = "127.0.0.1:1";
            m.linkedDisplayKey = "edid:REDMI-27U";
            src.inner.strings["Monitors"] = BleProtocol::SerializeMonitorProfilesJson({ m });
            src.inner.strings["SelectedMonitorId"] = m.id;
            src.inner.strings["PortHostOverridesJson"] = R"({"edid:REDMI-27U":{"29":1,"23":0}})";
            src.inner.strings["DisplayAliasesJson"] = R"({"edid:REDMI-27U":"MainDesk"})";
            src.inner.dwords["SyncInputSwitch"] = 1u;
            Config::GpuiPreferencesBits gp{};
            gp.embossDepth = 68u;
            gp.soft = true;
            gp.dark = true;
            gp.showAudioMixer = false;
            src.inner.dwords["GpuiPreferences"] = Config::EncodeGpuiPreferences(gp);

            auto const snap = Config::ReadLegacyRegistrySnapshot(src);
            std::string const legacyJson = Config::ExportLegacyRegistryJson(snap, /*includeSecrets=*/true);
            auto migReport = ctrl.MigrateLegacyWindowsJson(legacyJson, /*checkOnly=*/false, /*force=*/false, &st);
            t.Check(migReport.has_value() && st == MD_OK, "md_control_config_migrate_legacy_json succeeded");

            auto cfgRaw = ctrl.ConfigGetJson();
            t.Check(cfgRaw.has_value(), "md_control_config_get_json succeeded");
            t.Check(cfgRaw->find("BRIDGE-SECRET-TOKEN-42") == std::string::npos,
                "Migrated config.toml NEVER leaks BLE token");
            t.Check(cfgRaw->find("127.0.0.1:1") != std::string::npos,
                "Migrated smart monitor ADB address landed in config.toml");

            auto tok = ctrl.GetBleToken(m.id);
            t.Check(tok.has_value() && *tok == "BRIDGE-SECRET-TOKEN-42",
                "Migrated BLE token round-tripped cleanly via secrets.json");
            t.Check(ctrl.SetBleToken(m.id, "") && !ctrl.GetBleToken(m.id).has_value(),
                "Clearing BLE token deletes stale entry from secrets.json");

            // Verify migrated config.toml stored theme/appearance/depth/panel cleanly (no Registry mirroring)
            auto parsedCfg = PeerProtocol::Json::Parse(*cfgRaw);
            t.Check(parsedCfg.has_value()
                && parsedCfg->Get("ui") != nullptr
                && parsedCfg->Get("ui")->Get("theme")->AsString() == "soft"
                && parsedCfg->Get("ui")->Get("appearance")->AsString() == "dark"
                && parsedCfg->Get("ui")->Get("emboss_depth")->AsInt64() == 68
                && parsedCfg->Get("ui")->Get("panel")->Get("show_audio_mixer")->AsBool(true) == false,
                "Migrated UI theme/appearance/depth/panel reside cleanly in config.toml");

            // Phase 3 §6.3: pre_update_ui_connected atomic state.json roundtrip & clear via RustControlHost
            t.Check(ctrl.StateMergeJson(R"({"pre_update_ui_connected":true})") == MD_OK,
                "StateMergeJson persists pre_update_ui_connected=true");
            auto stTrueRaw = ctrl.StateGetJson();
            auto stTrue = ParseJsonOrThrow(stTrueRaw, "state.json pre_update_ui_connected=true");
            t.Check(stTrue.Get("pre_update_ui_connected") != nullptr
                && stTrue.Get("pre_update_ui_connected")->IsBool()
                && stTrue.Get("pre_update_ui_connected")->AsBool() == true,
                "StateGetJson reads pre_update_ui_connected=true");

            t.Check(ctrl.StateMergeJson(R"({"pre_update_ui_connected":false})") == MD_OK,
                "StateMergeJson persists pre_update_ui_connected=false");
            auto stFalse = ParseJsonOrThrow(ctrl.StateGetJson(), "state.json pre_update_ui_connected=false");
            t.Check(stFalse.Get("pre_update_ui_connected") != nullptr
                && stFalse.Get("pre_update_ui_connected")->IsBool()
                && stFalse.Get("pre_update_ui_connected")->AsBool() == false,
                "StateGetJson reads pre_update_ui_connected=false");

            t.Check(ctrl.StateMergeJson(R"({"pre_update_ui_connected":null})") == MD_OK,
                "StateMergeJson clears pre_update_ui_connected to null");
            auto stCleared = ParseJsonOrThrow(ctrl.StateGetJson(), "state.json pre_update_ui_connected cleared");
            t.Check(stCleared.Get("pre_update_ui_connected") == nullptr
                || stCleared.Get("pre_update_ui_connected")->IsNull(),
                "Cleared pre_update_ui_connected is absent/null after consumption");

            // Verify new Phase 2 C ABI: md_control_ui_status_json & md_control_send_ui_directive
            auto uiSt = ctrl.GetUiStatus();
            t.Check(uiSt.has_value() && !uiSt->connected && uiSt->clients.empty(),
                "md_control_ui_status_json reports connected=false when no GUI client is attached");

            std::string dirResult;
            MdStatus const dirSt = ctrl.SendUiDirective("ui.open", R"({"surface":"panel"})", &dirResult);
            t.Check(dirSt == MD_ERR_NOT_INITIALIZED
                && dirResult.find("GUI_NOT_CONNECTED") != std::string::npos,
                "md_control_send_ui_directive returns MD_ERR_NOT_INITIALIZED + GUI_NOT_CONNECTED when GUI offline");

            // Verify DispatchMethodToMdByteSlice roundtrip, AgentGate denial, AMBIGUOUS_TARGET details & invalid TOML
            MdByteSlice outSlice{};
            std::string const params = R"({"target":"@selected","value":55})";
            int32_t const rc = DispatchMethodToMdByteSlice(
                rpc, MD_CONTROL_CHANNEL_CONTROL, MD_CONTROL_ACTOR_HUMAN, 1234u,
                "display.set_brightness", params, &outSlice);
            ScopedMdByteSlice owned(outSlice);
            t.Check(rc == 0 && owned.View().find("\"brightness\":55") != std::string_view::npos,
                "DispatchMethodToMdByteSlice returned ok result slice");

            MdByteSlice agentErrSlice{};
            int32_t const agentRc = DispatchMethodToMdByteSlice(
                rpc, MD_CONTROL_CHANNEL_AGENT, MD_CONTROL_ACTOR_HUMAN, 1234u,
                "display.set_brightness", params, &agentErrSlice);
            ScopedMdByteSlice ownedAgentErr(agentErrSlice);
            auto agentErrParsed = PeerProtocol::Json::Parse(ownedAgentErr.View());
            t.Check(agentRc == 1 && agentErrParsed.has_value()
                && agentErrParsed->Get("code") != nullptr
                && agentErrParsed->Get("code")->AsInt64() == kErrPermissionDenied
                && agentErrParsed->Get("data") != nullptr
                && agentErrParsed->Get("data")->Get("code") != nullptr
                && agentErrParsed->Get("data")->Get("code")->AsString() == "AGENT_GATE_DENIED",
                "DispatchMethodToMdByteSlice enforces AgentGate fail-closed on MD_CONTROL_CHANNEL_AGENT");

            MdByteSlice ambigSlice{};
            int32_t const ambigRc = DispatchMethodToMdByteSlice(
                rpc, MD_CONTROL_CHANNEL_CONTROL, MD_CONTROL_ACTOR_HUMAN, 1234u,
                "display.get", R"({"target":"edid:"})", &ambigSlice);
            ScopedMdByteSlice ownedAmbig(ambigSlice);
            auto ambigParsed = PeerProtocol::Json::Parse(ownedAmbig.View());
            t.Check(ambigRc == 1 && ambigParsed.has_value()
                && ambigParsed->Get("code") != nullptr
                && ambigParsed->Get("code")->AsInt64() == kErrTargetResolution
                && ambigParsed->Get("data") != nullptr
                && ambigParsed->Get("data")->Get("code")->AsString() == "AMBIGUOUS_TARGET"
                && ambigParsed->Get("data")->Get("details") != nullptr
                && ambigParsed->Get("data")->Get("details")->Get("candidates") != nullptr
                && ambigParsed->Get("data")->Get("details")->Get("candidates")->AsArray()->size() == 2u,
                "DispatchMethodToMdByteSlice preserves data.details.candidates[] for Rust RpcErrorData");

            MdStatus badTomlStatus = MD_OK;
            auto badTomlReport = RustControlHost::ConfigValidateToml("schema_version = [broken toml", &badTomlStatus);
            t.Check(badTomlStatus != MD_OK && badTomlReport.has_value(),
                "ConfigValidateToml retains JSON error report even on MD_ERR_PROTO");
            auto badTomlParsed = PeerProtocol::Json::Parse(*badTomlReport);
            t.Check(badTomlParsed.has_value() && badTomlParsed->Get("valid") != nullptr
                && badTomlParsed->Get("valid")->AsBool(true) == false,
                "Invalid TOML report has valid=false");

            t.Check(ctrl.StartIpc() == MD_OK, "md_control_start_ipc succeeded");
            uint64_t seq = 0u;
            t.Check(ctrl.BroadcastEvent("display", "display.brightness_changed", false, R"({"brightness":55})", &seq) == MD_OK
                && seq >= 1u, "md_control_broadcast_event succeeded");
            t.Check(ctrl.ConfigFlush() == MD_OK, "md_control_config_flush succeeded");
            t.Check(ctrl.StopIpc() == MD_OK, "md_control_stop_ipc succeeded");
        });
    }
#endif
    void TestPhase2All16DomainsAndCanonicalSnapshot(TestRunner& t)
    {
        t.Case("Phase 2: All 16 JSON-RPC domains, CLI param aliases, AgentGate parity & CanonicalStateSnapshot v1", [&] {
            MockControlEngineHost host;
            host.status.daemonMode = false;
            host.layoutState.displays.push_back(LayoutDisplayItem{
                "A1B2C3D4|edid:REDMI-27U-0001", "A1B2C3D4", "windows", "Workstation",
                "edid:REDMI-27U-0001", "Desk Primary", 0.0, 0.0, 597.0, 336.0, 3840.0, 2160.0, 0, false, true, true
            });
            host.topologyState.hosts.push_back(TopologyHostItem{ "host:A1B2C3D4", "A1B2C3D4", "Workstation", "windows", true, true });
            TopologyMonitorItem topoMon{};
            topoMon.id = "topo:grp:1";
            topoMon.rawMonitorKey = "grp:1";
            topoMon.name = "Merged Primary";
            topoMon.localDisplayId = "disp:edid:REDMI-27U-0001";
            host.topologyState.monitors.push_back(std::move(topoMon));
            host.peerStatus.localHostId = "A1B2C3D4";
            host.peerStatus.localHostName = "Workstation";
            host.peerStatus.status = "connected";
            host.peerStatus.controlConnected = true;
            host.peerStatus.peerHostId = "E5F60718";
            host.peerStatus.peerHostName = "MacBook Pro";
            host.peerStatus.peerOs = "macos";
            host.kvmStatus.crossingActive = true;
            host.kvmStatus.pollingHz = 1000;
            host.kvmStatus.toggleHotkey = "Ctrl+Alt+K";
            host.clipboardStatus.enabled = true;
            host.clipboardStatus.defaultPasteDirectory = "C:\\Downloads\\MiDisplay";
            (void)host.historyStore.RecordClipboardText("Secret clipboard note", "E5F60718", "MacBook Pro", 1700000000u, false);
            (void)host.historyStore.RecordClipboardFiles("file", "archive.zip", "E5F60718", "MacBook Pro", 1700000005u, false, true);
            EngineHistory::TransferObservation xferObs{};
            xferObs.slotId = 7u;
            xferObs.isSending = false;
            xferObs.phase = EngineHistory::TransferPhaseKind::Completed;
            xferObs.percent = 100;
            xferObs.bytesDone = 2048u;
            xferObs.totalBytes = 2048u;
            xferObs.headline = "photo.jpg";
            xferObs.firstPathUtf8 = "C:\\Downloads\\MiDisplay\\photo.jpg";
            (void)host.historyStore.ObserveTransfers("E5F60718", "MacBook Pro", true, { xferObs }, 1700000010u);
            host.audioStatus.hosts.push_back(AudioHostItem{
                "host:A1B2C3D4", "A1B2C3D4", "Workstation", "Win", "windows", 100, false, false, false, true, true
            });
            host.audioStatus.hosts.push_back(AudioHostItem{
                "host:E5F60718", "E5F60718", "MacBook Pro", "Mac", "macos", 100, false, false, false, false, true
            });
            host.audioStatus.outputs.push_back(AudioOutputItem{
                "audio:out1", "out1", "A1B2C3D4", "Desk Speakers", "Win", "speaker", 75, false, true, true, false, true, true,
                { "host:A1B2C3D4", "host:E5F60718" }, 12.5
            });
            host.audioStatus.viewMode = "tape";
            host.audioStatus.routingMode = "follow_active_output";
            host.audioStatus.activeMicLevelPermille = 500u;
            host.hotkeyList.slots.push_back(HotkeySlotInfo{ "kvm_toggle", "Ctrl+Alt+K", true, "" });
            host.updateStatus.currentVersion = "2.5.0-test";
            host.updateStatus.phase = "idle";
            host.agentStatus.authLevel = "observe";
            host.agentStatus.sessionState = "observe_only";

            ControlRpcDispatcher rpc(host);

            // 1. Extended display.* DDC/ADB/BLE/Handoff/Forget + CLI param aliases
            auto ph = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":201,"method":"display.set_port_host","params":{"target":"@selected","port":"dp","host":"mac"}})"),
                "display.set_port_host string port");
            t.Check(ph.Get("result")->Get("port")->AsInt64() == 29, "set_port_host parses string 'dp' -> 29");

            auto hzFloat = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":202,"method":"display.set_refresh_rate","params":{"target":"@selected","hz":144.0}})"),
                "display.set_refresh_rate float hz");
            t.Check(hzFloat.Get("result")->Get("refresh_hz")->AsInt64() == 144, "set_refresh_rate accepts float hz");

            auto ddcAdd = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":203,"method":"display.ddc_port_add","params":{"target":"Side","opcode":96,"code":17,"label":"HDMI 1"}})"),
                "display.ddc_port_add");
            t.Check(ddcAdd.Get("result")->Get("code")->AsInt64() == 17, "ddc_port_add succeeded");

            auto ddcEdit = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":204,"method":"display.ddc_port_edit","params":{"target":"Side","port":"0x60:17","label":"Console"}})"),
                "display.ddc_port_edit string port");
            t.Check(ddcEdit.Get("result")->Get("code")->AsInt64() == 17, "ddc_port_edit accepts '0x60:17' port spec");

            auto bleDry = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":205,"method":"display.ble_pair","params":{"target":"@selected","device_id":"A3F91C02","has_token":true,"dry_run":true}})"),
                "display.ble_pair dry_run");
            t.Check(bleDry.Get("result")->Get("dry_run")->AsBool()
                && bleDry.Get("result")->Get("has_token")->AsBool(),
                "display.ble_pair dry_run succeeds with has_token without plaintext secret");

            auto blePair = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":206,"method":"display.ble_pair","params":{"target":"@selected","device_id":"A3F91C02","token_secret":"TOP-SECRET-BLE-TOKEN"}})"),
                "display.ble_pair");
            std::string const blePairStr = PeerProtocol::Json::Stringify(blePair);
            t.Check(blePair.Get("result")->Get("paired")->AsBool()
                && blePairStr.find("TOP-SECRET-BLE-TOKEN") == std::string::npos,
                "display.ble_pair succeeds and NEVER echoes plaintext BLE token");

            // 2. ui.* including ui.launch and GUI_NOT_CONNECTED
            auto uiOpenFail = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":207,"method":"ui.open","params":{"surface":"panel"}})"),
                "ui.open offline");
            t.Check(uiOpenFail.Get("error")->Get("code")->AsInt64() == kErrGuiNotConnected
                && uiOpenFail.Get("error")->Get("data")->Get("code")->AsString() == "GUI_NOT_CONNECTED",
                "ui.open returns GUI_NOT_CONNECTED when GUI offline and launch_ui=false");

            // ui.launch MUST succeed even when engine is in headless --daemon mode (Spec §§1.3, 5.3)
            host.status.daemonMode = true;
            auto uiLaunch = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":208,"method":"ui.launch","params":{"surface":"center"}})"),
                "ui.launch in daemon mode");
            t.Check(uiLaunch.Get("result")->Get("launched")->AsBool() && host.uiStatus.connected,
                "ui.launch spawns MiDisplayUI on demand even in --daemon mode");
            host.status.daemonMode = false;

            auto uiSt = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":209,"method":"ui.status","params":{}})"),
                "ui.status");
            t.Check(uiSt.Get("result")->Get("connected")->AsBool(), "ui.status reports connected=true");

            // 3. layout.*, topology.*, peer.*, kvm.*, clipboard.*, transfer.*, audio.*, hotkey.*, diag.*, update.*, agent.*
            auto layMove = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":210,"method":"layout.move","params":{"moves":[{"id":"Desk Primary","dx_mm":50,"dy_mm":-20}]}})"),
                "layout.move relative");
            t.Check(layMove.Get("result")->Get("applied")->AsBool(), "layout.move accepts relative dx_mm/dy_mm");

            auto topoMerge = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":211,"method":"topology.merge","params":{"ids":["topo:ep:win:1","topo:ep:mac:1"]}})"),
                "topology.merge");
            t.Check(topoMerge.Get("result")->Get("merged")->AsBool(), "topology.merge accepts ids[]");

            auto topoRename = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":2111,"method":"display.rename","params":{"target":"topo:grp:1","name":"工作主屏"}})"),
                "display.rename topology monitor");
            t.Check(topoRename.Get("result")->Get("name")->AsString() == "工作主屏",
                "display.rename resolves topo:... monitor IDs emitted by gpui-ipc");

            auto openPasteDir = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":2141,"method":"clipboard.open_paste_dir","params":{"path":"C:\\Downloads\\MiDisplay"}})"),
                "clipboard.open_paste_dir");
            t.Check(openPasteDir.Get("result")->Get("opened")->AsBool(),
                "clipboard.open_paste_dir succeeds for Human caller");

            auto agOpenPasteDir = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":2221,"method":"clipboard.open_paste_dir","params":{}})",
                    RequestContext{ ChannelKind::Agent, 9999u, ActorKind::Human }),
                "Agent clipboard.open_paste_dir denied");
            t.Check(agOpenPasteDir.Get("error")->Get("data")->Get("code")->AsString() == "AGENT_GATE_DENIED",
                "Agent channel denies clipboard.open_paste_dir fail-closed");

            auto peerResume = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":212,"method":"peer.resume_slot","params":{"slot":"host:E5F60718"}})"),
                "peer.resume_slot");
            t.Check(peerResume.Get("result")->Get("resumed")->AsBool(), "peer.resume_slot accepts CLI 'slot' param");

            auto kvmSpeed = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":213,"method":"kvm.set_mouse_speed","params":{"peer_id":"host:E5F60718","percent":125}})"),
                "kvm.set_mouse_speed");
            t.Check(kvmSpeed.Get("result")->Get("percent")->AsInt64() == 125, "kvm.set_mouse_speed updates speed");

            auto clipHist = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":214,"method":"clipboard.history","params":{"limit":5}})"),
                "clipboard.history");
            auto const* clipArr = clipHist.Get("result")->Get("history")->AsArray();
            t.Check(clipArr != nullptr && clipArr->size() == 2u,
                "Human caller reads clipboard.history (text + preview-only file offer)");
            // Most recent entry is preview-only file offer -> must NOT advertise "copy" action;
            // older text entry IS copyable -> advertises ["copy"].
            t.Check(clipArr->at(0).Get("actions")->AsArray()->empty()
                && clipArr->at(1).Get("actions")->AsArray()->size() == 1u
                && clipArr->at(1).Get("actions")->AsArray()->front().AsString() == "copy",
                "Clipboard history advertises 'copy' ONLY for copyable text/image items (never previewOnly file offers)");

            auto xferList = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":215,"method":"transfer.list","params":{"include_finished":true}})"),
                "transfer.list all");
            t.Check(xferList.Get("result")->Get("finished")->AsArray()->size() == 1u
                && xferList.Get("result")->Get("finished")->AsArray()->front().Get("id")->AsString() == "xfer:7",
                "transfer.list returns archived finished transfer with canonical xfer:7 ID");

            auto audVol = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":216,"method":"audio.set_volume","params":{"target_id":"audio:out1","volume":60}})"),
                "audio.set_volume");
            t.Check(audVol.Get("result")->Get("volume")->AsInt64() == 60, "audio.set_volume succeeded");

            // Audio canonical target prefix normalization helpers (used by WindowsControlEngineHost)
            t.Check(IsAudioMasterTarget("master") && IsAudioMasterTarget("audio:master") && !IsAudioMasterTarget("audio:out1"),
                "IsAudioMasterTarget accepts both 'master' and 'audio:master'");
            t.Check(HasAudioHostPrefix("host:A1B2C3D4") && HasAudioHostPrefix("audio:host:A1B2C3D4") && !HasAudioHostPrefix("audio:out1"),
                "HasAudioHostPrefix recognizes both 'host:...' and 'audio:host:...'");
            t.Check(StripAudioHostIdPrefix("audio:host:A1B2C3D4") == "A1B2C3D4"
                && StripAudioHostIdPrefix("host:A1B2C3D4") == "A1B2C3D4"
                && StripAudioHostIdPrefix("A1B2C3D4") == "A1B2C3D4"
                && StripAudioEntityPrefix("audio:out1") == "out1",
                "StripAudioHostIdPrefix normalizes audio:host:..., host:..., and bare IDs");

            auto audMasterVol = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":2162,"method":"audio.set_volume","params":{"target_id":"audio:master","volume":42}})"),
                "audio.set_volume audio:master");
            t.Check(audMasterVol.Get("result")->Get("volume")->AsInt64() == 42, "audio.set_volume accepts audio:master");

            auto audHostMute = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":2163,"method":"audio.set_mute","params":{"target_id":"audio:host:A1B2C3D4","muted":true}})"),
                "audio.set_mute audio:host:...");
            t.Check(audHostMute.Get("result")->Get("muted")->AsBool() == true, "audio.set_mute accepts audio:host:...");

            auto audRouteMicToHost = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":2164,"method":"audio.set_route","params":{"source_id":"audio:mic1","target_id":"audio:host:E5F60718","enabled":true}})"),
                "audio.set_route mic -> audio:host");
            t.Check(audRouteMicToHost.Get("result")->Get("enabled")->AsBool() == true, "audio.set_route mic -> audio:host succeeded");

            auto audRouteHostToMic = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":2165,"method":"audio.set_route","params":{"source_id":"audio:host:E5F60718","target_id":"audio:mic1","enabled":false}})"),
                "audio.set_route audio:host -> mic");
            t.Check(audRouteHostToMic.Get("result")->Get("enabled")->AsBool() == false, "audio.set_route audio:host -> mic succeeded");

            auto audSt = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":2161,"method":"audio.status","params":{}})"),
                "audio.status route_bits normalization");
            auto const* audOuts = audSt.Get("result")->Get("outputs")->AsArray();
            t.Check(audOuts != nullptr && audOuts->size() == 1u
                && audOuts->front().Get("route_bits")->AsInt64() == 3
                && audOuts->front().Get("effective_host_indices")->AsArray()->size() == 2u,
                "audio.status matches host:-prefixed routedHostIds against bare hostId (route_bits=3, 2 effective_host_indices)");

            auto hkList = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":217,"method":"hotkey.list","params":{}})"),
                "hotkey.list");
            t.Check(hkList.Get("result")->Get("slots")->AsArray()->size() == 1u, "hotkey.list returned slots");

            auto diagRep = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":218,"method":"diag.report","params":{"include_display_compat":true}})"),
                "diag.report");
            t.Check(diagRep.Get("result")->Get("engine")->Get("audio_backend")->AsString() == "rustSyncV3",
                "diag.report returns canonical engine diagnostics");

            auto updSt = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":219,"method":"update.status","params":{}})"),
                "update.status");
            t.Check(updSt.Get("result")->Get("state")->AsString() == "idle", "update.status returned canonical state");

            // 4. STRICT §4.2: agent.request_elevation / request_resume ALWAYS fail with HUMAN_CONFIRM_REQUIRED
            auto elevObs = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":220,"method":"agent.request_elevation","params":{"target_level":"observe_only"}})"),
                "agent.request_elevation observe_only");
            t.Check(elevObs.Get("error")->Get("code")->AsInt64() == kErrPermissionDenied
                && elevObs.Get("error")->Get("data")->Get("code")->AsString() == "HUMAN_CONFIRM_REQUIRED",
                "agent.request_elevation(observe_only) strictly fails with HUMAN_CONFIRM_REQUIRED");

            auto elevRes = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":221,"method":"agent.request_resume","params":{}})"),
                "agent.request_resume");
            t.Check(elevRes.Get("error")->Get("code")->AsInt64() == kErrPermissionDenied
                && elevRes.Get("error")->Get("data")->Get("code")->AsString() == "HUMAN_CONFIRM_REQUIRED",
                "agent.request_resume strictly fails with HUMAN_CONFIRM_REQUIRED");

            // 5. Fail-closed AgentGate parity across all 16 domains (matches protocol.rs:106-143)
            RequestContext agentCtx{ ChannelKind::Agent, 9999u, ActorKind::Human }; // channel forces AiAgent
            auto agClipHist = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":222,"method":"clipboard.history","params":{}})", agentCtx),
                "Agent clipboard.history denied");
            t.Check(agClipHist.Get("error")->Get("data")->Get("code")->AsString() == "AGENT_GATE_DENIED",
                "Agent channel strictly denies sensitive clipboard.history");

            auto agUiLaunch = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":223,"method":"ui.launch","params":{}})", agentCtx),
                "Agent ui.launch denied");
            t.Check(agUiLaunch.Get("error")->Get("data")->Get("code")->AsString() == "AGENT_GATE_DENIED",
                "Agent channel strictly denies ui.launch");

            auto agAuditWrite = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":224,"method":"agent.audit_export","params":{"output_path":"/tmp/out.jsonl"}})", agentCtx),
                "Agent audit_export with output_path denied");
            t.Check(agAuditWrite.Get("error")->Get("data")->Get("code")->AsString() == "AGENT_GATE_DENIED",
                "Agent channel denies agent.audit_export when output_path is non-empty");

            auto agAuditStdout = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":225,"method":"agent.audit_export","params":{"output_path":null}})", agentCtx),
                "Agent audit_export without output_path allowed");
            t.Check(agAuditStdout.Get("result") != nullptr,
                "Agent channel allows read-only agent.audit_export when output_path is null/empty");

            auto agLayoutRead = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":226,"method":"layout.get","params":{}})", agentCtx),
                "Agent layout.get allowed");
            t.Check(agLayoutRead.Get("result") != nullptr, "Agent channel allows read-only layout.get");

            auto agSnap = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":227,"method":"state.snapshot","params":{}})", agentCtx),
                "Agent state.snapshot redacts clipboard history");
            t.Check(agSnap.Get("result")->Get("clipboard")->Get("history")->AsArray()->empty(),
                "Agent state.snapshot redacts sensitive clipboard.history items");

            // 6. Full 16-domain CanonicalStateSnapshot v1 schema verification (Human)
            auto fullSnap = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":228,"method":"state.snapshot","params":{}})"),
                "Full CanonicalStateSnapshot v1");
            auto const* r = fullSnap.Get("result");
            t.Check(r != nullptr
                && r->Get("schema_version")->AsInt64() == 1
                && r->Get("host_id")->AsString() == "host:A1B2C3D4"
                && r->Get("platform")->AsString() == "windows"
                && r->Get("displays")->IsArray()
                && r->Get("displays")->AsArray()->size() == 3u
                && r->Get("daemon")->Get("uptime_s")->IsInt()
                && r->Get("daemon")->Get("rust_core")->IsString()
                && r->Get("ui")->Get("connected")->AsBool()
                && r->Get("hardware")->Get("panels")->IsArray()
                && r->Get("layout")->Get("tiles")->AsArray()->size() == 1u
                && r->Get("topology")->Get("hosts")->AsArray()->size() == 1u
                && r->Get("peer")->Get("local_host_id")->AsString() == "host:A1B2C3D4"
                && r->Get("kvm")->Get("polling_hz")->AsInt64() == 1000
                && r->Get("clipboard")->Get("history")->AsArray()->size() == 2u
                && r->Get("transfer")->Get("finished")->AsArray()->size() == 1u
                && r->Get("audio")->Get("mic_level")->IsNumber()
                && r->Get("audio")->Get("outputs")->AsArray()->front().Get("route_bits")->AsInt64() == 3
                && r->Get("hotkeys")->Get("slots")->AsArray()->size() == 1u
                && r->Get("preferences")->Get("panel")->Get("show_audio_mixer")->IsBool()
                && r->Get("permissions")->Get("input_service")->Get("state")->AsString() == "installed"
                && r->Get("updater")->Get("state")->AsString() == "idle"
                && r->Get("diag")->Get("engine")->Get("audio_backend")->AsString() == "rustSyncV3"
                && r->Get("agent")->Get("auth_level")->AsString() == "observe_only",
                "CanonicalStateSnapshot v1 emits all 16 frozen domains with exact wire types");
        });
    }

    void RunControlAndMigrationTestsInternal(TestRunner& runner)
    {
        TestLaunchOptionsParsing(runner);
        TestLegacyRegistryExporter(runner);
        TestControlRpcDispatcher(runner);
        TestTransferAndClipboardHistoryStore(runner);
        TestCanonicalHotkeyParser(runner);
        TestPhase2DomainBackends(runner);
        TestPhase2All16DomainsAndCanonicalSnapshot(runner);
#ifdef MIDISPLAY_TEST_LINK_RUST_CORE
        TestRustControlBridgeLiveFfi(runner);
#endif
    }
}

int RunControlAndMigrationTests(bool verbose = true)
{
    TestRunner runner;
    runner.verbose = verbose;
    RunControlAndMigrationTestsInternal(runner);
    return runner.passed;
}

#ifndef CONTROL_AND_MIGRATION_TESTS_EMBEDDED
int main()
{
    try
    {
        std::cout << "Running Windows LaunchOptions, LegacyRegistryExporter & Phase 1 ControlRpcDispatcher Tests:\n";
        int const count = RunControlAndMigrationTests(true);
        std::cout << "All " << count << " test groups passed.\n";
        return 0;
    }
    catch (std::exception const& error)
    {
        std::cerr << "FAILED: " << error.what() << '\n';
        return 1;
    }
}
#endif
