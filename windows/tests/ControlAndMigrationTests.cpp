#include "../ControlRpcDispatcher.h"
#include "../LaunchOptions.h"
#include "../LegacyRegistryExporter.h"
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
        Config::GpuiPreferencesBits currentUiPrefs{};
        std::vector<Config::GpuiPreferencesBits> mirroredUiPrefs;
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
        Config::GpuiPreferencesBits ReadCurrentGpuiPreferences() const override
        {
            return currentUiPrefs;
        }
        void MirrorGpuiPreferencesIfNeeded(Config::GpuiPreferencesBits const& bits) override
        {
            currentUiPrefs = bits;
            mirroredUiPrefs.push_back(bits);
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
            t.Check(helloCtrl.Get("result")->Get("actor")->AsString() == "human", "Control channel human actor");

            // Agent channel unconditionally forces AiAgent even if context claims Human
            RequestContext agentCtx{ ChannelKind::Agent, 999u, ActorKind::Human };
            auto helloAgent = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":3,"method":"rpc.hello","params":{"protocol_version":1}})", agentCtx),
                "rpc.hello agent");
            t.Check(helloAgent.Get("result")->Get("channel")->AsString() == "agent", "Agent channel reported");
            t.Check(helloAgent.Get("result")->Get("actor")->AsString() == "agent", "Agent channel forces AiAgent");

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

        t.Case("Phase 1 daemon.*, config.* (with GpuiPreferences mirror), display.*, state.snapshot & events", [&] {
            MockControlEngineHost host;
            ControlRpcDispatcher rpc(host);
            std::vector<std::string> emittedEvents;
            rpc.SetEventSink([&](std::string const& ev) { emittedEvents.push_back(ev); });

            // daemon.status & daemon.permissions
            auto st = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":10,"method":"daemon.status","params":{}})"),
                "daemon.status");
            t.Check(st.Get("result")->Get("mode")->AsString() == "headless"
                && st.Get("result")->Get("no_lan_bind")->AsBool()
                && !st.Get("result")->Get("ui_connected")->AsBool(),
                "daemon.status reports headless mode");

            auto perms = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":11,"method":"daemon.permissions","params":{"refresh":true}})"),
                "daemon.permissions");
            t.Check(perms.Get("result")->Get("input_service")->AsString() == "installed", "permissions reported");

            // config.set triggers GpuiPreferences mirroring & preserves untouched bits on partial update
            host.currentUiPrefs.embossDepth = 77u;
            host.currentUiPrefs.soft = true;
            host.currentUiPrefs.dark = true;
            host.currentUiPrefs.reducedMotion = true;
            host.currentUiPrefs.showDisplayPower = false;
            auto partialUiSet = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":119,"method":"config.set","params":{"entries":{"ui.panel.show_audio_mixer":false}}})"),
                "config.set partial UI bit");
            t.Check(partialUiSet.Get("result")->Get("updated")->AsArray()->size() == 1u, "1 UI key updated");
            t.Check(host.mirroredUiPrefs.size() == 1u
                && host.mirroredUiPrefs.back().soft
                && host.mirroredUiPrefs.back().dark
                && host.mirroredUiPrefs.back().embossDepth == 77u
                && host.mirroredUiPrefs.back().reducedMotion
                && !host.mirroredUiPrefs.back().showDisplayPower
                && !host.mirroredUiPrefs.back().showAudioMixer
                && host.mirroredUiPrefs.back().showPictureControls,
                "Partial UI config.set seeds existing GpuiPreferences without clobbering untouched bits");

            auto cfgSet = ParseJsonOrThrow(
                rpc.DispatchJson(R"({"jsonrpc":"2.0","id":12,"method":"config.set","params":{"entries":{"ui.theme":"soft","ui.appearance":"dark","ui.emboss_depth":65}}})"),
                "config.set");
            t.Check(cfgSet.Get("result")->Get("updated")->AsArray()->size() == 3u, "3 config keys updated");
            t.Check(host.mirroredUiPrefs.size() == 2u
                && host.mirroredUiPrefs.back().soft
                && host.mirroredUiPrefs.back().dark
                && host.mirroredUiPrefs.back().embossDepth == 65u
                && !host.mirroredUiPrefs.back().showAudioMixer,
                "Phase 1 GpuiPreferences mirror preserves earlier showAudioMixer=false while updating depth");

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

            // Verify MergeGpuiPreferencesFromConfigJson preserves reducedMotion while applying migrated UI theme
            auto parsedCfg = PeerProtocol::Json::Parse(*cfgRaw);
            t.Check(parsedCfg.has_value(), "Config JSON parses cleanly");
            Config::GpuiPreferencesBits base{};
            base.reducedMotion = true;
            auto merged = MergeGpuiPreferencesFromConfigJson(*parsedCfg, base);
            t.Check(merged.soft && merged.dark && merged.embossDepth == 68u
                && !merged.showAudioMixer && merged.reducedMotion,
                "MergeGpuiPreferencesFromConfigJson mirrors theme/appearance/depth/panel while preserving reducedMotion");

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
}

int RunControlAndMigrationTests(bool verbose = true)
{
    TestRunner runner;
    runner.verbose = verbose;
    TestLaunchOptionsParsing(runner);
    TestLegacyRegistryExporter(runner);
    TestControlRpcDispatcher(runner);
#ifdef MIDISPLAY_TEST_LINK_RUST_CORE
    TestRustControlBridgeLiveFfi(runner);
#endif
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
