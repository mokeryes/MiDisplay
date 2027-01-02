#pragma once

// MiDisplay Phase 1 Canonical JSON-RPC 2.0 Control Dispatcher (Spec §§3, 4, 7.1).
//
// Pure C++20 (zero Win32 headers required) so it compiles and unit-tests cleanly under both
// Windows MSVC (/std:c++20 /MD) and macOS clang++ (-std=c++20).
//
// Covers all Phase 1 canonical domains:
//   - rpc.hello
//   - daemon.* (status, stop, restart, permissions, open_permission_settings)
//   - config.* (get, set, unset, validate, reload, export, import, migrate)
//   - display.* (list, get, refresh, select, set_brightness, set_power, wake_all,
//                set_input, set_picture, set_dimming, set_contrast, set_rotation,
//                set_mode, set_refresh_rate, identify, rename, set_port_host,
//                swap_binding, rebuild_topology)
//   - state.snapshot
//   - events.subscribe / events.unsubscribe + canonical event notification framing

#include "LegacyRegistryExporter.h"
#include "PeerProtocol.h"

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
        bool online{ false };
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
        bool hidpi{ false };
        int slotIndex{ -1 };
        std::vector<PortDescriptor> ports;
        std::vector<DisplayModeDescriptor> modes;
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

        // Short-term Phase 1 mirroring of GpuiPreferences so existing MiDisplayUI.exe stays in sync.
        virtual Config::GpuiPreferencesBits ReadCurrentGpuiPreferences() const = 0;
        virtual void MirrorGpuiPreferencesIfNeeded(Config::GpuiPreferencesBits const& bits) = 0;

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
        PeerProtocol::Json::Value HandleStateSnapshot(
            PeerProtocol::Json::Object const& params,
            std::optional<RpcError>& outErr);
        PeerProtocol::Json::Value HandleEventsMethod(
            std::string_view action,
            PeerProtocol::Json::Object const& params,
            std::optional<RpcError>& outErr);

        static PeerProtocol::Json::Value SerializeDisplay(DisplayDescriptor const& d);
        static PeerProtocol::Json::Value SerializeDaemonStatus(DaemonStatusInfo const& s);
        void MaybeMirrorUiConfigToRegistry(std::map<std::string, PeerProtocol::Json::Value> const& entries);

        IControlEngineHost& m_host;
        EventSink m_eventSink;
        StructuredEventSink m_structuredEventSink;
        std::atomic<uint64_t> m_eventSeq{ 0u };
        std::atomic<uint64_t> m_snapshotRevision{ 1u };
    };
} // namespace MiDisplay::ControlRpc
