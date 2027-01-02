#pragma once

// MiDisplay Phase 2 Canonical 16-Domain JSON-RPC 2.0 Control Dispatcher (Spec §§3, 4, 7.2).
//
// Pure C++20 (zero Win32 headers and zero ui-gpui/ headers required) so it compiles and
// unit-tests cleanly under both Windows MSVC (/std:c++20 /MD) and macOS clang++ (-std=c++20).
//
// Covers all 16 canonical domains & frozen `CanonicalStateSnapshot` (schema_version = 1):
//   - rpc.hello, events.*, state.snapshot
//   - daemon.*, ui.*, config.*, display.* (incl. DDC/ADB/BLE/handoff),
//     layout.*, topology.*, peer.*, kvm.*, clipboard.*, transfer.*,
//     audio.*, hotkey.*, diag.*, update.*, agent.*

#include "HotkeyConfig.h"
#include "LegacyRegistryExporter.h"
#include "PeerProtocol.h"
#include "TransferAndClipboardHistory.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace MiDisplay::ControlRpc
{
    inline constexpr int kProtocolVersion = 1;
    inline constexpr size_t kMaxFrameBytes = 4u * 1024u * 1024u; // 4 MiB (Spec §3.2)

    // Exact JSON-RPC 2.0 numeric error codes (Spec §3.5)
    inline constexpr int kErrParseError = -32700;
    inline constexpr int kErrInvalidRequest = -32600;
    inline constexpr int kErrMethodNotFound = -32601;
    inline constexpr int kErrInvalidParams = -32602;
    inline constexpr int kErrInternalError = -32603;
    inline constexpr int kErrEngineUnavailable = -32001;
    inline constexpr int kErrTargetResolution = -32002;
    inline constexpr int kErrPermissionDenied = -32003;
    inline constexpr int kErrHardwareFailed = -32004;
    inline constexpr int kErrConflict = -32005;
    inline constexpr int kErrGuiNotConnected = -32006;
    inline constexpr int kErrSessionOrPlatform = -32007;
    inline constexpr int kErrCancelled = -32008;

    enum class ChannelKind : uint8_t
    {
        Control = 0, // Main control channel (\\.\pipe\MiDisplayEngine_<SID>[_<hash8>])
        Agent = 1,   // Restricted Agent channel (\\.\pipe\MiDisplayAgent_<SID>[_<hash8>]): server forces AiAgent
    };

    enum class ActorKind : uint8_t
    {
        Human = 0,
        AiAgent = 1,
    };

    struct RequestContext
    {
        ChannelKind channel{ ChannelKind::Control };
        uint32_t clientPid{ 0u };
        // Effective actor resolved by server: ChannelKind::Agent ALWAYS overrides to AiAgent (Spec §§3.2, 4.2).
        ActorKind effectiveActor{ ActorKind::Human };
    };

    struct RpcError
    {
        int jsonRpcCode{ kErrInternalError };
        std::string machineCode{ "INTERNAL_ERROR" };
        std::string message;
        std::optional<PeerProtocol::Json::Object> extraData;

        static RpcError Make(
            int code,
            std::string machine,
            std::string msg,
            std::optional<PeerProtocol::Json::Object> extra = std::nullopt)
        {
            return RpcError{ code, std::move(machine), std::move(msg), std::move(extra) };
        }
    };

    struct PortDescriptor
    {
        uint32_t opcode{ 0x60u };
        uint32_t code{ 0u };
        std::string label;
        std::string host{ "auto" }; // "mac" | "win" | "auto"
        bool active{ false };
        bool detected{ false };
    };

    struct DisplayModeDescriptor
    {
        uint32_t modeId{ 0u };
        int width{ 0 };
        int height{ 0 };
        int hz{ 0 };
        bool hidpi{ false };
        bool current{ false };
    };

    struct DisplayChoiceDescriptor
    {
        std::string id;
        std::string label;
        std::optional<uint8_t> opcode;
        std::optional<uint16_t> code;
        bool anchoredLocal{ false };
    };

    struct DisplayDescriptor
    {
        // Canonical stable ID: "disp:<stable_key>" or "smart:<uuid>" (Spec §3.1)
        std::string id;
        // Optional paired smart monitor canonical ID: "smart:<uuid>"
        std::string smartId;
        // Raw platform stable key (monitorDevicePath / EDID key)
        std::string rawStableKey;
        std::string name;
        std::string alias;
        std::string systemName;
        bool builtin{ false };
        bool isMain{ false };
        bool online{ false };
        bool isConnected{ false };
        bool poweredOn{ true };
        bool isSelected{ false };
        bool isCursorScreen{ false };
        bool isSmart{ false };
        bool isDdc{ false };
        bool hasBleToken{ false };
        std::string channel{ "none" }; // bluetooth | adb | ddc | gamma | builtin_wmi | alpha | none
        int brightness{ 0 };
        int contrast{ 50 };
        int volume{ 0 };
        bool muted{ false };
        std::optional<int> activeSource;
        int pictureMode{ -1 };   // -1=unknown, 0=standard, 1=game, 2=movie
        int localDimming{ -1 };  // -1=unknown, 0=off, 1=low, 2=medium, 3=high
        int rotationDegrees{ 0 };
        int widthPx{ 0 };
        int heightPx{ 0 };
        int refreshHz{ 0 };
        int mmW{ 0 };
        int mmH{ 0 };
        bool hidpi{ false };
        int slotIndex{ -1 };
        bool isOfflineProfile{ false };
        std::string statusSummary;
        std::string phaseText;
        bool isHdr{ false };
        bool ddcBlindWrite{ false };
        bool ddcProbing{ false };
        bool supportsVolume{ false };
        bool supportsInput{ false };
        bool supportsContrast{ false };
        bool canSoftDisconnect{ false };
        bool forceAlphaOverlay{ false };
        bool forceSoftwareGamma{ false };
        std::optional<double> manualDiagonalInches;
        std::string ddcCapabilities;
        std::string ddcFeedback;
        std::vector<DisplayChoiceDescriptor> ddcCustomPorts;
        std::vector<DisplayChoiceDescriptor> ddcLearnCandidates;
        std::string adbAddress;
        bool adbEnabled{ false };
        bool adbScanning{ false };
        bool adbAvailable{ true };
        std::vector<DisplayChoiceDescriptor> discoveredAdbAddresses;
        bool bleEnabled{ false };
        std::string bleDeviceId;
        bool bleSearching{ false };
        std::vector<DisplayChoiceDescriptor> discoveredBleDevices;
        bool canRepairBleViaAdb{ false };
        bool bleRepairing{ false };
        std::string smartFeedback;
        bool canRelayPullBack{ false };
        uint16_t anchoredLocalInputCode{ 0u };
        std::vector<PortDescriptor> ports;
        std::vector<DisplayModeDescriptor> modes;
    };

    struct DisplayHandoffPanelInfo
    {
        uint32_t key{ 0u };
        std::string name;
        std::string displayKey;
        uint32_t source{ 0u };
        uint32_t localSource{ 0u };
        bool online{ false };
        std::vector<uint32_t> inputs;
    };

    struct DisplayHandoffStateInfo
    {
        std::vector<DisplayHandoffPanelInfo> panels;
        bool busy{ false };
        std::string status;
        uint32_t cancelId{ 0u };
    };

    // --- UI Domain DTOs (Spec §3.3) ---
    struct UiClientItem
    {
        uint32_t pid{ 0u };
        std::string clientVersion;
        std::vector<std::string> openWindows;
        std::string activePage;
    };

    struct UiStatusInfo
    {
        bool connected{ false };
        uint32_t pid{ 0u };
        std::vector<UiClientItem> clients;
        std::vector<std::string> openWindows;
        std::string activePage;
    };

    // --- Preferences & Transient HUD/Banner DTOs (CanonicalStateSnapshot.preferences) ---
    struct LabeledTargetItem
    {
        std::string id;
        std::string label;
    };

    struct HudLevelInfo
    {
        std::string label;
        uint32_t value{ 0u };
        bool isVolume{ false };
        bool muted{ false };
        std::string detail;
    };

    struct NoticeBannerInfo
    {
        uint32_t kind{ 0u };
        std::string title;
        std::string detail;
        uint32_t page{ 0u };
        std::string displayId;
    };

    struct PreferencesInfo
    {
        bool launchAtLogin{ false };
        bool launchAtLoginRequiresApproval{ false };
        std::string loginError;
        std::string startupMode{ "engine_and_tray" };
        bool showDockIcon{ false };
        std::string theme{ "glass" };
        std::string appearance{ "system" };
        uint8_t embossDepth{ 50u };
        bool showHud{ true };
        bool showMonitorVolumeOsd{ false };
        bool notifyFiles{ true };
        bool notifyDevices{ true };
        bool debugLogging{ false };
        bool captureBrightnessKeys{ false };
        std::string brightnessUpKey;
        std::string brightnessDownKey;
        std::vector<LabeledTargetItem> brightnessTargets;
        std::string selectedBrightnessTargetId{ "cursor" };
        bool panelShowDisplayCard{ true };
        bool panelShowPictureControls{ true };
        bool panelShowDisplayPower{ true };
        bool panelShowTopologyRebuild{ true };
        bool panelShowAudioMixer{ true };
        bool syncInputSwitch{ false };
        std::optional<HudLevelInfo> hudLevel;
        std::optional<NoticeBannerInfo> banner;
    };

    // --- Layout Domain DTOs (Spec §3.3) ---
    struct LayoutDisplayItem
    {
        std::string id; // "<hostId>|<displayKey>"
        std::string hostId;
        std::string hostOs;
        std::string hostName;
        std::string displayKey;
        std::string name;
        double xMm{ 0.0 };
        double yMm{ 0.0 };
        double widthMm{ 0.0 };
        double heightMm{ 0.0 };
        double logicalW{ 0.0 };
        double logicalH{ 0.0 };
        int rotationDegrees{ 0 };
        bool builtin{ false };
        bool primary{ false };
        bool local{ false };
    };

    struct LayoutMoveSpec
    {
        std::string id;
        double xMm{ 0.0 };
        double yMm{ 0.0 };
    };

    struct LayoutStateInfo
    {
        std::vector<LayoutDisplayItem> displays;
        int64_t updatedAtMs{ 0 };
        bool localSeamWarpEnabled{ false };
        bool localSeamWarpRecommended{ false };
        bool calibrationActive{ false };
        bool calibrationIsInitiator{ false };
        bool canStartCalibration{ false };
        bool canUndo{ false };
    };

    // --- Topology Domain DTOs (Spec §3.3) ---
    struct TopologyHostItem
    {
        std::string id; // "host:<hostId>"
        std::string hostId;
        std::string name;
        std::string os;
        bool local{ false };
        bool online{ false };
    };

    struct TopologyPortItem
    {
        std::string id; // "port:<topo_monitor_id>:<raw_port_id>"
        std::string rawPortId;
        std::string label;
        std::string kind; // "dp" | "hdmi" | "usbc" | ...
        std::string host; // "win" | "mac" | "none"
        bool confirmed{ false };
        bool active{ false };
        bool detected{ false };
        bool canActivate{ false };
    };

    struct TopologyMonitorItem
    {
        std::string id; // "topo:grp:<gid>" | "topo:ep:<hostId>:<displayKey>"
        std::string rawMonitorKey;
        std::string name;
        std::string pnp;
        int week{ 0 };
        int year{ 0 };
        double mmW{ 0.0 };
        double mmH{ 0.0 };
        int pxW{ 0 };
        int pxH{ 0 };
        int hz{ 0 };
        bool portrait{ false };
        bool builtin{ false };
        bool merged{ false };
        bool needsActiveChoice{ false };
        uint32_t suspectGroup{ 0u };
        std::string suspectHint;
        std::string localDisplayId;
        bool off{ false };
        bool offline{ false };
        bool activeOnLocal{ false };
        bool connectedLocally{ false };
        std::string hardwareSwitchKind{ "none" };
        bool needsSmartPairing{ false };
        std::optional<int> remoteLight;
        std::vector<TopologyPortItem> ports;
    };

    struct TopologyStateInfo
    {
        uint32_t suspectCount{ 0u };
        std::optional<std::string> undoMergeMonitorId;
        std::vector<TopologyHostItem> hosts;
        std::vector<TopologyMonitorItem> monitors;
    };

    // --- Peer Domain DTOs (Spec §3.3) ---
    struct PeerDiscoveredItem
    {
        std::string id; // "host:<hostId>"
        std::string hostId;
        std::string name;
        std::string os;
        std::string ip;
        uint16_t ctrlPort{ 49528u };
        bool linkLocal{ false };
        bool wiredHint{ false };
        int rttMs{ -1 };
    };

    struct PeerTrustedSlotItem
    {
        std::string id; // "host:<hostId>"
        std::string hostId;
        std::string name;
        std::string os;
        std::string lastIp;
        bool active{ false };
        bool connected{ false };
    };

    struct PeerPendingTrustItem
    {
        std::string id; // "host:<hostId>"
        std::string hostId;
        std::string name;
        std::string os;
        std::string ip;
    };

    struct PeerRelayDisplayItem
    {
        std::string displayKey;
        std::string displayName;
        std::string peerHostName;
        bool canPullBack{ false };
        bool canPushToPeer{ false };
    };

    struct PeerStatusInfo
    {
        std::string localHostId;
        std::string localHostName;
        std::string localOs{ "windows" };
        std::string localIp;
        std::string status{ "unpaired" }; // unpaired | disconnected | connecting | connected
        bool paired{ false };
        bool controlConnected{ false };
        bool bulkConnected{ false };
        bool scanning{ false };
        bool linkLocal{ false };
        bool wired{ false };
        std::string localTransport{ "unknown" };
        std::string remoteTransport{ "unknown" };
        int rttMs{ -1 };
        std::string peerHostId;
        std::string peerHostName;
        std::string peerOs;
        std::string peerActiveIp;
        std::string errorMessage;
        std::optional<PeerPendingTrustItem> pendingTrust;
        std::vector<PeerTrustedSlotItem> trusted;
        std::vector<PeerDiscoveredItem> discovered;
        std::vector<PeerRelayDisplayItem> relayDisplays;
    };

    // --- KVM Domain DTOs (Spec §3.3) ---
    struct KvmStatusInfo
    {
        bool enabled{ true };
        std::string state{ "disabled" }; // disabled | locked | pooled_local | pooled_remote
        bool crossingActive{ false };
        bool cursorLocked{ false };
        bool isPooled{ false };
        int pollingHz{ 0 };
        std::string toggleHotkey;
        bool switchFocusFollow{ false };
        std::string activeFocusHostId;
        std::string lockedPeerName;
        std::optional<uint32_t> mouseSpeedPercent;
        std::optional<uint32_t> sourceMouseSpeedPercent;
        bool inputServiceInstalled{ false };
        bool inputServiceRunning{ false };
        bool inputServiceConnected{ false };
        uint8_t inputServiceUpdateState{ 0u };
        bool uipiBlockedHint{ false };
        bool inputServiceBusy{ false };
        bool firewallAllowed{ false };
        bool firewallBusy{ false };
    };

    // --- Clipboard Domain DTOs (Spec §3.3) ---
    struct ClipboardStatusInfo
    {
        bool enabled{ true };
        std::string defaultPasteDirectory;
        bool remoteFileArmed{ false };
        int armedItemCount{ 0 };
        bool armedHasDirs{ false };
        uint64_t armedKnownBytes{ 0u };
        std::string armedFirstName;
        size_t historyCount{ 0u };
    };

    // --- Audio Domain DTOs (Spec §3.3) ---
    struct AudioHostItem
    {
        std::string id; // "host:<hostId>"
        std::string hostId;
        std::string name;
        std::string shortName;
        std::string osLabel;
        int volume{ 100 };
        bool muted{ false };
        bool receivesActiveMic{ false };
        bool hasVirtualMicSink{ false };
        bool local{ false };
        bool online{ false };
    };

    struct AudioOutputItem
    {
        std::string id; // "audio:<globalId>"
        std::string globalId;
        std::string hostId;
        std::string name;
        std::string hostShortName;
        std::string kind;
        int volume{ 50 };
        bool muted{ false };
        bool online{ false };
        bool focused{ false };
        bool suspendedByDisconnect{ false };
        bool defaultSystemOutput{ false };
        bool local{ false };
        std::vector<std::string> routedHostIds;
        std::optional<double> acousticOffsetMs;
    };

    struct AudioMicItem
    {
        std::string id; // "audio:<globalId>"
        std::string globalId;
        std::string hostId;
        std::string name;
        std::string hostShortName;
        int volume{ 70 };
        bool muted{ false };
        bool active{ false };
        bool online{ false };
        bool focused{ false };
    };

    struct AudioSyncInfo
    {
        std::string backend{ "rustSyncV3" };
        std::string mode{ "bypass" };
        std::string codec{ "idle" };
        bool secure{ false };
        bool clockSynced{ false };
        int64_t clockOffsetUs{ 0 };
        int32_t syncErrorUs{ 0 };
        std::string calibrationStatus{ "idle" };
        std::string hint;
    };

    struct AudioOptionsUpdate
    {
        std::optional<bool> aec;
        std::optional<bool> captureKeys;
        std::optional<std::string> routingMode; // "follow_active_output" | "always_cursor_monitor"
        std::optional<std::string> viewMode;    // "tape" | "matrix" | "dial"
        std::optional<bool> showInPanel;
        std::optional<bool> routerExpanded;
        std::optional<bool> micExpanded;
        std::optional<std::string> expandedColumn; // "" | "mic" | "hosts" | "outputs"
        std::optional<std::string> endpointId;
        std::optional<double> offsetMs;
    };

    struct AudioStatusInfo
    {
        bool showInPanel{ true };
        bool autoSpeakerAec{ true };
        bool aecCurrentlyActive{ false };
        bool captureVolumeKeys{ true };
        bool volumeHookRunning{ false };
        std::string routingMode{ "follow_active_output" };
        std::string viewMode{ "tape" };
        bool routerExpanded{ false };
        bool micExpanded{ true };
        std::string expandedColumn{ "mic" };
        std::string focusedOutputId;
        std::string focusedMicId;
        std::string activeMicGlobalId;
        uint16_t activeMicLevelPermille{ 0u };
        std::string virtualMicName;
        std::string micHint;
        std::string masterTitle;
        uint32_t masterVolume{ 0u };
        bool masterMuted{ false };
        AudioSyncInfo sync;
        std::vector<AudioHostItem> hosts;
        std::vector<AudioOutputItem> outputs;
        std::vector<AudioMicItem> mics;
    };

    // Canonical audio target normalization shared by Windows host & portable tests:
    // - Master track: "master" or "audio:master"
    // - Audio endpoint: strips optional "audio:" prefix
    // - Audio host: strips optional "audio:" then optional "host:" prefix
    inline bool IsAudioMasterTarget(std::string_view targetId) noexcept
    {
        return targetId == "master" || targetId == "audio:master";
    }

    inline std::string_view StripAudioEntityPrefix(std::string_view raw) noexcept
    {
        if (raw.size() > 6u && raw.compare(0u, 6u, "audio:") == 0)
        {
            raw.remove_prefix(6u);
        }
        return raw;
    }

    inline bool HasAudioHostPrefix(std::string_view raw) noexcept
    {
        std::string_view const s = StripAudioEntityPrefix(raw);
        return s.size() > 5u && s.compare(0u, 5u, "host:") == 0;
    }

    inline std::string_view StripAudioHostIdPrefix(std::string_view raw) noexcept
    {
        std::string_view s = StripAudioEntityPrefix(raw);
        if (s.size() > 5u && s.compare(0u, 5u, "host:") == 0)
        {
            s.remove_prefix(5u);
        }
        return s;
    }

    // --- Hotkey Domain DTOs (Spec §3.3) ---
    struct ParsedHotkeyCombo
    {
        uint32_t win32Modifiers{ 0u }; // Hotkeys::kModControl/Alt/Shift/Win
        uint32_t vk{ 0u };
    };

    // Parses canonical human-readable hotkey specs ("Ctrl+Alt+K", "Ctrl+Cmd+K", "F15",
    // "Ctrl + Shift + PageUp") or Win32 "<mods>:<vk>" specs into (win32Modifiers, vk).
    std::optional<ParsedHotkeyCombo> ParseCanonicalHotkeyCombo(std::string_view spec);
    std::string FormatCanonicalHotkeyCombo(uint32_t win32Modifiers, uint32_t vk);

    struct HotkeySlotInfo
    {
        std::string slot;   // kvm_toggle | brightness_up | brightness_down | input_dp | input_hdmi1 | input_hdmi2 | input_usbc
        std::string combo;  // canonical combo string (e.g. "Ctrl+Alt+K", "" if unbound)
        bool registered{ false };
        std::string target; // cursor | selected | all | monitor:<id> | ""
    };

    struct HotkeyListInfo
    {
        bool captureBrightnessKeys{ false };
        std::string brightnessTarget{ "cursor" };
        std::string inputSwitchTarget{ "all" };
        std::string volumeTarget{ "cursor" };
        std::vector<HotkeySlotInfo> slots;
    };

    // --- Diagnostics Domain DTOs (Spec §3.3) ---
    struct DiagReportInfo
    {
        std::string markdown;
        std::string logDirectory;
        uint64_t totalLogBytes{ 0u };
        bool debugLogging{ false };
        uint32_t coreAbiVersion{ 0u };
        bool audioRustV3{ true };
        bool kvmRustV3{ true };
        bool transferRustV3{ true };
        bool transferProtocolV3{ false };
        uint32_t kvmPollingHz{ 0u };
        bool peerConnected{ false };
        int32_t peerRttUs{ -1 };
    };

    // --- Update Domain DTOs (Spec §3.3) ---
    struct UpdateStatusInfo
    {
        std::string phase{ "idle" }; // idle | checking | up_to_date | available | downloading | installing | failed
        std::string currentVersion;
        std::string availableVersion;
        double progress{ 0.0 };
        std::string errorMessage;
    };

    // --- Agent Domain DTOs (Spec §§3.3, 4.2) ---
    struct AgentStatusInfo
    {
        std::string authLevel{ "off" };     // off | observe | interactive
        std::string sessionState{ "idle" }; // idle | observe_only | active | paused_by_human | awaiting_confirm
        uint64_t leaseId{ 0u };
        uint64_t ttlRemainingMs{ 0u };
        std::string sensitiveBoundary{ "none" };
        uint32_t actionCount{ 0u };
        std::string agentName;
        std::string targetHostId;
        std::string targetDisplayKey;
        bool runtimeAvailable{ false };
    };

    struct AgentAuditVerifyInfo
    {
        bool valid{ false };
        uint32_t entries{ 0u };
        uint64_t tailSeq{ 0u };
        std::string tailHash;
    };

    struct DaemonStatusInfo
    {
        uint32_t pid{ 0u };
        std::string version;
        std::string commit;
        std::string hostId;
        double uptimeSeconds{ 0.0 };
        bool daemonMode{ false };
        bool noLanBind{ false };
        bool uiConnected{ false };
        std::string configPath;
        std::string statePath;
        std::string ipcPath;
        std::string agentIpcPath;
        uint64_t memoryRssBytes{ 0u };
        uint32_t coreAbiVersion{ 0u };
        bool audioRustV3{ true };
        bool kvmRustV3{ true };
        bool transferRustV3{ true };
    };

    struct PermissionsInfo
    {
        std::string inputServiceState{ "not_installed" }; // installed | update_available | not_installed
        bool firewallAllowed{ false };
        bool bluetoothReady{ false };
        bool launchAtLogin{ false };
    };

    struct ConfigMigrationInfo
    {
        bool hasLegacyData{ false };
        bool alreadyMigrated{ false };
        bool performedNow{ false };
        bool legacyPreserved{ true };
        size_t exportedKeyCount{ 0u };
        std::string source{ "windows_registry" };
    };

    struct ActionOutcome
    {
        bool ok{ true };
        std::optional<RpcError> error;
        std::optional<PeerProtocol::Json::Object> data;

        static ActionOutcome Ok(std::optional<PeerProtocol::Json::Object> payload = std::nullopt)
        {
            return ActionOutcome{ true, std::nullopt, std::move(payload) };
        }

        static ActionOutcome Fail(RpcError err)
        {
            return ActionOutcome{ false, std::move(err), std::nullopt };
        }
    };

    struct SelectorResolution
    {
        std::vector<DisplayDescriptor> targets;
        std::optional<RpcError> error;

        bool Ok() const noexcept { return !error.has_value(); }
    };

    // Strict 5-step selector resolution per Spec §3.1:
    // 1. @cursor / @selected / @builtin / @all
    // 2. Exact canonical ID / smartId / stripped ID match
    // 3. Unique case-insensitive alias/name match (AMBIGUOUS_TARGET with candidates if >= 2)
    // 4. Unique case-insensitive >=4-char canonical ID prefix match (AMBIGUOUS_TARGET if >= 2)
    // 5. NOT_FOUND
    SelectorResolution ResolveDisplaySelector(
        std::vector<DisplayDescriptor> const& displays,
        std::string_view selector,
        bool allowAll,
        bool sessionLocked = false,
        std::string_view selectedId = {});

    // Host interface implemented by TrayHost (Windows engine) and by mock backends in unit tests.
    class IControlEngineHost
    {
    public:
        virtual ~IControlEngineHost() = default;

        virtual DaemonStatusInfo GetDaemonStatus() const = 0;
        virtual PermissionsInfo GetPermissions(bool refresh) = 0;
        virtual ActionOutcome OpenPermissionSettings(std::string_view kind) = 0;
        virtual ActionOutcome RequestShutdown(bool graceful, bool restoreDisplays) = 0;
        virtual ActionOutcome RequestRestart(bool graceful, bool restoreDisplays) = 0;

        // 3-tier config operations (redacted: NEVER expose BLE tokens or peer private keys)
        virtual PeerProtocol::Json::Value GetConfigRedacted(std::optional<std::string_view> key) const = 0;
        virtual ActionOutcome SetConfigEntries(
            std::map<std::string, PeerProtocol::Json::Value> const& entries,
            bool dryRun) = 0;
        virtual ActionOutcome UnsetConfigKeys(std::vector<std::string> const& keys) = 0;
        virtual ActionOutcome ValidateConfig(std::optional<std::string_view> tomlText) const = 0;
        virtual ActionOutcome ReloadConfig() = 0;
        virtual ActionOutcome ExportConfig(std::string_view format) const = 0;
        virtual ActionOutcome ImportConfig(
            std::string_view format,
            std::string_view content,
            bool replace,
            bool dryRun) = 0;
        virtual ConfigMigrationInfo MigrateLegacyConfig(bool checkOnly, bool force) = 0;
        virtual PreferencesInfo GetPreferencesInfo() const = 0;

        // Display queries & mutations
        virtual std::vector<DisplayDescriptor> ListDisplays() const = 0;
        virtual std::string SelectedDisplayId() const = 0;
        virtual bool IsSessionLocked() const = 0;
        virtual bool IsPeerControlConnected() const = 0;

        virtual ActionOutcome RefreshDisplays(std::optional<std::string_view> targetId) = 0;
        virtual ActionOutcome SelectDisplay(DisplayDescriptor const& target) = 0;
        virtual ActionOutcome SetDisplayBrightness(DisplayDescriptor const& target, int value) = 0;
        virtual ActionOutcome SetDisplayPower(DisplayDescriptor const& target, bool on) = 0;
        virtual ActionOutcome WakeAllDisplays() = 0;
        virtual ActionOutcome SetDisplayInput(
            DisplayDescriptor const& target,
            uint32_t opcode,
            uint32_t inputCode,
            bool syncAll) = 0;
        virtual ActionOutcome SetDisplayPictureMode(DisplayDescriptor const& target, int modeIndex) = 0;
        virtual ActionOutcome SetDisplayLocalDimming(DisplayDescriptor const& target, int level) = 0;
        virtual ActionOutcome SetDisplayContrast(DisplayDescriptor const& target, int value) = 0;
        virtual ActionOutcome SetDisplayRotation(DisplayDescriptor const& target, int degrees) = 0;
        virtual ActionOutcome SetDisplayMode(
            DisplayDescriptor const& target,
            std::optional<uint32_t> modeId,
            std::optional<int> width,
            std::optional<int> height,
            std::optional<bool> hidpi) = 0;
        virtual ActionOutcome SetDisplayRefreshRate(DisplayDescriptor const& target, int hz) = 0;
        virtual ActionOutcome IdentifyDisplays(
            std::vector<DisplayDescriptor> const& targets,
            std::vector<std::tuple<std::string, uint32_t, std::string>> const& explicitLabels) = 0;
        virtual ActionOutcome RenameDisplay(DisplayDescriptor const& target, std::string_view name) = 0;
        virtual ActionOutcome SetDisplayPortHost(
            DisplayDescriptor const& target,
            uint32_t portCode,
            std::string_view host) = 0;
        virtual ActionOutcome SwapDisplayBindings(
            DisplayDescriptor const& targetA,
            DisplayDescriptor const& targetB) = 0;
        virtual ActionOutcome RebuildDisplayTopology(
            std::optional<DisplayDescriptor> const& target,
            bool proxyViaPeer) = 0;

        // --- Phase 2: Extended display.* DDC / ADB / BLE / handoff tools (Spec §3.3) ---
        virtual DisplayHandoffStateInfo GetDisplayHandoffState() const = 0;
        virtual ActionOutcome CancelDisplayHandoff(std::optional<uint32_t> cancelId) = 0;
        virtual ActionOutcome ProbeDisplayDdc(DisplayDescriptor const& target) = 0;
        virtual ActionOutcome SetDisplayBackend(DisplayDescriptor const& target, std::string_view backend) = 0;
        virtual ActionOutcome SetDisplayInches(DisplayDescriptor const& target, std::optional<double> inches) = 0;
        virtual ActionOutcome AddDisplayDdcPort(
            DisplayDescriptor const& target,
            uint32_t opcode,
            uint32_t code,
            std::string_view label) = 0;
        virtual ActionOutcome EditDisplayDdcPort(
            DisplayDescriptor const& target,
            uint32_t opcode,
            uint32_t code,
            std::string_view label) = 0;
        virtual ActionOutcome RemoveDisplayDdcPort(
            DisplayDescriptor const& target,
            uint32_t opcode,
            uint32_t code) = 0;
        virtual ActionOutcome ResetDisplayDdcPorts(DisplayDescriptor const& target) = 0;
        virtual ActionOutcome LearnDisplayDdcPort(
            DisplayDescriptor const& target,
            uint32_t opcode,
            uint32_t code) = 0;
        virtual ActionOutcome SaveDisplayDdcPort(
            DisplayDescriptor const& target,
            uint32_t opcode,
            uint32_t code,
            std::string_view label) = 0;
        virtual ActionOutcome PullDisplayDdc(DisplayDescriptor const& target) = 0;
        virtual ActionOutcome StartSmartMonitorScan() = 0;
        virtual ActionOutcome SetSmartMonitorAdbAddress(
            DisplayDescriptor const& target,
            std::string_view address) = 0;
        virtual ActionOutcome SetSmartMonitorAdbEnabled(
            DisplayDescriptor const& target,
            bool enabled) = 0;
        virtual ActionOutcome TestSmartMonitorAdb(DisplayDescriptor const& target) = 0;
        virtual ActionOutcome BindSmartMonitorAdb(
            DisplayDescriptor const& target,
            std::string_view address) = 0;
        virtual ActionOutcome MoveSmartMonitorAdb(
            DisplayDescriptor const& fromTarget,
            DisplayDescriptor const& toTarget) = 0;
        virtual ActionOutcome UnbindSmartMonitorAdb(DisplayDescriptor const& target) = 0;
        virtual ActionOutcome RestartAdbServer() = 0;
        virtual ActionOutcome StartBleDiscovery() = 0;
        virtual ActionOutcome StopBleDiscovery() = 0;
        virtual ActionOutcome PairSmartMonitorBle(
            DisplayDescriptor const& target,
            std::string_view deviceId,
            std::string_view peripheralId,
            std::string_view tokenSecret) = 0;
        virtual ActionOutcome DeploySmartMonitorBle(DisplayDescriptor const& target) = 0;
        virtual ActionOutcome RepairSmartMonitorBle(DisplayDescriptor const& target) = 0;
        virtual ActionOutcome SetSmartMonitorBleEnabled(
            DisplayDescriptor const& target,
            bool enabled) = 0;
        virtual ActionOutcome ForgetSmartMonitor(DisplayDescriptor const& target) = 0;

        // --- Phase 2: ui.* domain (Spec §3.3) ---
        virtual UiStatusInfo GetUiStatus() const = 0;
        virtual ActionOutcome LaunchUi(std::optional<std::string_view> surface) = 0;
        virtual ActionOutcome OpenUiSurface(std::string_view surface, bool launchUi) = 0;
        virtual ActionOutcome CloseUiSurface(std::optional<std::string_view> surface) = 0;
        virtual ActionOutcome ToggleUiSurface(std::string_view surface, bool launchUi) = 0;
        virtual ActionOutcome QuitUi() = 0;
        virtual ActionOutcome PreviewHud(bool launchUi) = 0;
        virtual ActionOutcome TestNotice(
            bool launchUi,
            std::optional<std::string_view> title = std::nullopt,
            std::optional<std::string_view> detail = std::nullopt) = 0;

        // --- Phase 2: layout.* domain (Spec §3.3) ---
        virtual LayoutStateInfo GetLayoutState() const = 0;
        virtual ActionOutcome ApplyLayoutMoves(
            std::vector<LayoutMoveSpec> const& moves,
            bool commit,
            bool applyToSystem) = 0;
        virtual ActionOutcome UndoLayout() = 0;
        virtual ActionOutcome SetLocalSeamWarp(bool enabled) = 0;
        virtual ActionOutcome StartCalibration() = 0;
        virtual ActionOutcome FinishCalibration() = 0;
        virtual ActionOutcome CancelCalibration() = 0;

        // --- Phase 2: topology.* domain (Spec §3.3) ---
        virtual TopologyStateInfo GetTopologyState() const = 0;
        virtual ActionOutcome MergeTopologyMonitors(
            std::optional<uint32_t> suspectId,
            std::string_view monitorIdA,
            std::string_view monitorIdB) = 0;
        virtual ActionOutcome SeparateTopologySuspect(uint32_t suspectId) = 0;
        virtual ActionOutcome SplitTopologyMonitor(std::string_view monitorId) = 0;
        virtual ActionOutcome WireTopologyPort(
            std::string_view monitorId,
            std::string_view portId,
            std::string_view host) = 0;
        virtual ActionOutcome ActivateTopologyPort(
            std::string_view monitorId,
            std::string_view portId,
            std::string_view mode) = 0;
        virtual ActionOutcome SetTopologyMonitorBrightness(
            std::string_view monitorId,
            int value) = 0;
        virtual ActionOutcome AddTopologyPort(
            std::string_view monitorId,
            std::string_view kind) = 0;
        virtual ActionOutcome LabelTopologyPort(
            std::string_view monitorId,
            std::string_view portId,
            std::string_view label) = 0;
        virtual ActionOutcome RemoveTopologyPort(
            std::string_view monitorId,
            std::string_view portId) = 0;

        // --- Phase 2: peer.* domain (Spec §3.3) ---
        virtual PeerStatusInfo GetPeerStatus() const = 0;
        virtual ActionOutcome ScanPeers() = 0;
        virtual ActionOutcome ConnectPeer(
            std::optional<std::string_view> hostId,
            std::optional<std::string_view> address) = 0;
        virtual ActionOutcome DisconnectPeer() = 0;
        virtual ActionOutcome ReconnectPeer() = 0;
        virtual ActionOutcome ResumeTrustedPeerSlot(std::string_view hostId) = 0;
        virtual ActionOutcome ApprovePendingPeer(std::optional<std::string_view> hostId) = 0;
        virtual ActionOutcome RejectPendingPeer(std::optional<std::string_view> hostId) = 0;
        virtual ActionOutcome ForgetTrustedPeer(std::string_view hostId) = 0;
        virtual ActionOutcome PeerDdcPull(std::optional<std::string_view> displayId) = 0;
        virtual ActionOutcome PeerDdcPush(
            std::optional<std::string_view> displayId,
            std::optional<uint32_t> inputCode) = 0;

        // --- Phase 2: kvm.* domain (Spec §3.3) ---
        virtual KvmStatusInfo GetKvmStatus() const = 0;
        virtual ActionOutcome SetKvmCrossing(bool enabled) = 0;
        virtual ActionOutcome SetKvmLock(bool locked) = 0;
        virtual ActionOutcome ReclaimKvmCursor() = 0;
        virtual ActionOutcome SetKvmFocusFollow(bool enabled) = 0;
        virtual ActionOutcome SetKvmMouseSpeed(
            std::optional<std::string_view> peerId,
            uint32_t percent) = 0;
        virtual ActionOutcome FocusKvmHost(std::string_view hostId) = 0;

        // --- Phase 2: clipboard.* domain (Spec §3.3) ---
        virtual ClipboardStatusInfo GetClipboardStatus() const = 0;
        virtual std::vector<EngineHistory::ClipboardEntry> GetClipboardHistory(size_t limit) const = 0;
        virtual ActionOutcome SetClipboardEnabled(bool enabled) = 0;
        virtual ActionOutcome SetClipboardPasteDir(std::string_view path) = 0;
        virtual ActionOutcome PasteArmedRemoteFiles(std::optional<std::string_view> destDir) = 0;
        virtual ActionOutcome DiscardArmedRemoteFiles() = 0;
        virtual ActionOutcome CopyClipboardHistoryItem(uint32_t entryId) = 0;
        virtual ActionOutcome ClearClipboardHistory() = 0;
        virtual ActionOutcome OpenClipboardPasteDir(std::optional<std::string_view> path) = 0;

        // --- Phase 2: transfer.* domain (Spec §3.3) ---
        virtual std::vector<EngineHistory::TransferEntry> ListTransfers(bool includeFinished) const = 0;
        virtual ActionOutcome PauseTransfer(std::string_view transferId) = 0;
        virtual ActionOutcome ResumeTransfer(std::string_view transferId) = 0;
        virtual ActionOutcome CancelTransfer(std::string_view transferId) = 0;
        virtual ActionOutcome DismissTransfer(std::string_view transferId) = 0;
        virtual ActionOutcome RevealTransfer(std::string_view transferId) = 0;

        // --- Phase 2: audio.* domain (Spec §3.3) ---
        virtual AudioStatusInfo GetAudioStatus() const = 0;
        virtual ActionOutcome RescanAudioDevices() = 0;
        virtual ActionOutcome CalibrateAudioEndpoint(std::optional<std::string_view> endpointId) = 0;
        virtual ActionOutcome DisconnectAudioOutput(std::string_view endpointId) = 0;
        virtual ActionOutcome SetAudioRoute(
            std::string_view sourceId,
            std::string_view targetId,
            bool enabled) = 0;
        virtual ActionOutcome SetAudioVolume(std::string_view targetId, int volume) = 0;
        virtual ActionOutcome SetAudioMute(std::string_view targetId, bool muted) = 0;
        virtual ActionOutcome SetAudioFocus(std::string_view targetId) = 0;
        virtual ActionOutcome SetAudioOptions(AudioOptionsUpdate const& opts) = 0;

        // --- Phase 2: hotkey.* domain (Spec §3.3) ---
        virtual HotkeyListInfo GetHotkeys() const = 0;
        virtual ActionOutcome SetHotkey(
            std::string_view slot,
            std::optional<std::string_view> combo,
            std::optional<std::string_view> target) = 0;
        virtual ActionOutcome ClearHotkey(std::string_view slot) = 0;
        virtual ActionOutcome ResetHotkeys(std::optional<std::string_view> slot) = 0;

        // --- Phase 2: diag.* domain (Spec §3.3) ---
        virtual DiagReportInfo BuildDiagReport(bool includeDisplayCompat) const = 0;
        virtual ActionOutcome ExportDiagReport(
            std::optional<std::string_view> outputPath,
            bool includeDisplayCompat) = 0;
        virtual ActionOutcome ClearDiagLogs() = 0;
        virtual ActionOutcome OpenDiagLogs() = 0;

        // --- Phase 2: update.* domain (Spec §3.3) ---
        virtual UpdateStatusInfo GetUpdateStatus() const = 0;
        virtual ActionOutcome CheckForUpdates() = 0;
        virtual ActionOutcome InstallUpdate(bool allowCertChange) = 0;
        virtual ActionOutcome CancelUpdate() = 0;

        // --- Phase 2: agent.* domain (Spec §§3.3, 4.2 — strict non-escalation) ---
        virtual AgentStatusInfo GetAgentStatus() const = 0;
        virtual ActionOutcome SetAgentOff(std::optional<std::string_view> reason) = 0;
        virtual ActionOutcome PauseAgent(std::optional<std::string_view> reason) = 0;
        virtual ActionOutcome RevokeAgent(std::optional<std::string_view> reason) = 0;
        // MUST NEVER synthesize MD_INTENT_FLAG_USER_CONFIRMED or elevate directly from RPC/CLI.
        virtual ActionOutcome RequestAgentElevation(
            std::string_view targetLevel,
            bool resumeOnly) = 0;
        virtual ActionOutcome ExportAgentAudit(std::optional<std::string_view> outputPath) = 0;
        virtual ActionOutcome VerifyAgentAudit(
            std::optional<std::string_view> jsonlContent,
            std::optional<std::string_view> inputPath) = 0;
    };

    struct MethodDispatchResult
    {
        bool ok{ true };
        // When ok == true: JSON-RPC result value; when ok == false: full JSON-RPC error object
        // {"code": ..., "message": "...", "data": {"code": "...", ...}}.
        std::string json;
        int jsonRpcErrorCode{ 0 };
    };

    class ControlRpcDispatcher
    {
    public:
        using EventSink = std::function<void(std::string const& notificationJson)>;
        using StructuredEventSink = std::function<void(
            std::string_view topic,
            std::string_view kind,
            bool structural,
            std::string const& payloadJson)>;

        explicit ControlRpcDispatcher(IControlEngineHost& host);

        void SetEventSink(EventSink sink);
        void SetStructuredEventSink(StructuredEventSink sink);
        void IncrementStructuralRevision() noexcept
        {
            m_snapshotRevision.fetch_add(1u, std::memory_order_relaxed);
        }
        void SyncEventSeq(uint64_t seq) noexcept
        {
            uint64_t cur = m_eventSeq.load(std::memory_order_relaxed);
            while (seq > cur && !m_eventSeq.compare_exchange_weak(cur, seq, std::memory_order_relaxed)) {}
        }

        // Dispatch a single NDJSON JSON-RPC 2.0 request frame and return the JSON-RPC 2.0 response line.
        // Returns std::nullopt only for valid JSON-RPC notifications without an "id" field.
        std::optional<std::string> DispatchJson(
            std::string_view requestJson,
            RequestContext ctx = {});

        // Dispatch a pre-parsed method + params JSON directly (used by md_control_* FFI callback
        // `MdControlRpcDispatchFn` where ControlServer owns framing and id correlation).
        MethodDispatchResult DispatchMethod(
            std::string_view method,
            std::string_view paramsJson,
            RequestContext ctx = {});

        // Build and emit a canonical Spec §3.4 server-push JSON-RPC notification.
        std::string EmitEvent(
            std::string_view topic,
            std::string_view kind,
            bool structural,
            PeerProtocol::Json::Object payload,
            uint64_t tsUtcMs = 0u);

        static std::string BuildEventNotificationJson(
            uint64_t seq,
            uint64_t tsUtcMs,
            std::string_view topic,
            std::string_view kind,
            bool structural,
            PeerProtocol::Json::Object payload);

        static bool IsValidTopic(std::string_view topic) noexcept;
        static std::optional<std::pair<uint32_t, uint32_t>> ParseInputCode(
            PeerProtocol::Json::Value const& inputVal,
            bool isSmart);

    private:
        PeerProtocol::Json::Value HandleMethod(
            std::string_view method,
            PeerProtocol::Json::Object const& params,
            RequestContext const& ctx,
            std::optional<RpcError>& outErr);

        PeerProtocol::Json::Value HandleRpcHello(
            PeerProtocol::Json::Object const& params,
            RequestContext const& ctx,
            std::optional<RpcError>& outErr);
        PeerProtocol::Json::Value HandleDaemonMethod(
            std::string_view action,
            PeerProtocol::Json::Object const& params,
            RequestContext const& ctx,
            std::optional<RpcError>& outErr);
        PeerProtocol::Json::Value HandleConfigMethod(
            std::string_view action,
            PeerProtocol::Json::Object const& params,
            RequestContext const& ctx,
            std::optional<RpcError>& outErr);
        PeerProtocol::Json::Value HandleDisplayMethod(
            std::string_view action,
            PeerProtocol::Json::Object const& params,
            RequestContext const& ctx,
            std::optional<RpcError>& outErr);
        PeerProtocol::Json::Value HandleUiMethod(
            std::string_view action,
            PeerProtocol::Json::Object const& params,
            RequestContext const& ctx,
            std::optional<RpcError>& outErr);
        PeerProtocol::Json::Value HandleLayoutMethod(
            std::string_view action,
            PeerProtocol::Json::Object const& params,
            std::optional<RpcError>& outErr);
        PeerProtocol::Json::Value HandleTopologyMethod(
            std::string_view action,
            PeerProtocol::Json::Object const& params,
            std::optional<RpcError>& outErr);
        PeerProtocol::Json::Value HandlePeerMethod(
            std::string_view action,
            PeerProtocol::Json::Object const& params,
            std::optional<RpcError>& outErr);
        PeerProtocol::Json::Value HandleKvmMethod(
            std::string_view action,
            PeerProtocol::Json::Object const& params,
            std::optional<RpcError>& outErr);
        PeerProtocol::Json::Value HandleClipboardMethod(
            std::string_view action,
            PeerProtocol::Json::Object const& params,
            std::optional<RpcError>& outErr);
        PeerProtocol::Json::Value HandleTransferMethod(
            std::string_view action,
            PeerProtocol::Json::Object const& params,
            std::optional<RpcError>& outErr);
        PeerProtocol::Json::Value HandleAudioMethod(
            std::string_view action,
            PeerProtocol::Json::Object const& params,
            std::optional<RpcError>& outErr);
        PeerProtocol::Json::Value HandleHotkeyMethod(
            std::string_view action,
            PeerProtocol::Json::Object const& params,
            std::optional<RpcError>& outErr);
        PeerProtocol::Json::Value HandleDiagMethod(
            std::string_view action,
            PeerProtocol::Json::Object const& params,
            std::optional<RpcError>& outErr);
        PeerProtocol::Json::Value HandleUpdateMethod(
            std::string_view action,
            PeerProtocol::Json::Object const& params,
            std::optional<RpcError>& outErr);
        PeerProtocol::Json::Value HandleAgentMethod(
            std::string_view action,
            PeerProtocol::Json::Object const& params,
            RequestContext const& ctx,
            std::optional<RpcError>& outErr);
        PeerProtocol::Json::Value HandleStateSnapshot(
            PeerProtocol::Json::Object const& params,
            RequestContext const& ctx,
            std::optional<RpcError>& outErr);
        PeerProtocol::Json::Value HandleEventsMethod(
            std::string_view action,
            PeerProtocol::Json::Object const& params,
            RequestContext const& ctx,
            std::optional<RpcError>& outErr);

        static PeerProtocol::Json::Value SerializeDisplay(DisplayDescriptor const& d);
        static PeerProtocol::Json::Value SerializeDaemonStatus(DaemonStatusInfo const& s);
        static PeerProtocol::Json::Value SerializeUiStatus(UiStatusInfo const& s);
        static PeerProtocol::Json::Value SerializeHardwareHandoff(DisplayHandoffStateInfo const& h);
        static PeerProtocol::Json::Value SerializeLayoutSnapshot(LayoutStateInfo const& l);
        static PeerProtocol::Json::Value SerializeTopologySnapshot(TopologyStateInfo const& t);
        static PeerProtocol::Json::Value SerializePeerSnapshot(PeerStatusInfo const& p);
        static PeerProtocol::Json::Value SerializeKvmSnapshot(KvmStatusInfo const& k);
        static PeerProtocol::Json::Value SerializeClipboardSnapshot(
            ClipboardStatusInfo const& st,
            std::vector<EngineHistory::ClipboardEntry> const& history,
            bool includeHistory);
        static PeerProtocol::Json::Value SerializeTransferSnapshot(
            std::vector<EngineHistory::TransferEntry> const& entries,
            std::string const& defaultPasteDir,
            bool protocolV3);
        static PeerProtocol::Json::Value SerializeAudioSnapshot(AudioStatusInfo const& a);
        static PeerProtocol::Json::Value SerializeHotkeysSnapshot(HotkeyListInfo const& hk, AudioStatusInfo const& a);
        static PeerProtocol::Json::Value SerializePreferencesSnapshot(PreferencesInfo const& pref);
        static PeerProtocol::Json::Value SerializePermissionsSnapshot(PermissionsInfo const& p, AudioStatusInfo const& a);
        static PeerProtocol::Json::Value SerializeUpdaterSnapshot(UpdateStatusInfo const& u);
        static PeerProtocol::Json::Value SerializeDiagSnapshot(DiagReportInfo const& d);
        static PeerProtocol::Json::Value SerializeAgentSnapshot(AgentStatusInfo const& ag);

        IControlEngineHost& m_host;
        EventSink m_eventSink;
        StructuredEventSink m_structuredEventSink;
        std::atomic<uint64_t> m_eventSeq{ 0u };
        std::atomic<uint64_t> m_snapshotRevision{ 1u };
    };
} // namespace MiDisplay::ControlRpc
