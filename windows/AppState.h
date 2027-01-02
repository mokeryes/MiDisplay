#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "AlphaDimmingOverlay.h"
#include "AudioMixerEngine.h"
#include "AudioMixerProtocol.h"
#include "AudioOutputMonitor.h"
#include "BleClient.h"
#include "BleProtocol.h"
#include "BrightnessScreenOff.h"
#include "ClipboardAndFileSync.h"
#include "Config.h"
#include "DdcMonitor.h"
#include "DdcProtocol.h"
#include "DisplayConvergence.h"
#include "DisplayIdentifyRouting.h"
#include "DisplayHandoff.h"
#include "DiagnosticReportBuilder.h"
#include "HotkeyConfig.h"
#include "LocalSeamWarp.h"
#include "OffHostDisconnect.h"
#include "PeerLayout.h"
#include "PeerLink.h"
#include "PeerProtocol.h"
#include "PhysicalTopology.h"
#include "PortHostSync.h"
#include "ScreenCalibrationOverlay.h"
#include "SoftKvmEngine.h"
#include "SoftKvmProtocol.h"
#include "SystemDisplay.h"
#include "TrayProtocol.h"
#include "VolumeKeyPolicy.h"
#include "VolumeSyncQueue.h"
#include "WmiBuiltinBrightness.h"

// 多显示器 + BLE/ADB 双通道主备状态协调器。
// 约定：所有状态变更都发生在托盘线程；后台线程只使用传入的快照，结果通过消息队列回到托盘线程落状态。
class AppState : public std::enable_shared_from_this<AppState>
{
public:
    using Dispatch = std::function<void(std::function<void()>)>;
    explicit AppState(Dispatch dispatch);
    ~AppState();

    AppState(AppState const&) = delete;
    AppState& operator=(AppState const&) = delete;

    TrayProtocol::Snapshot Snapshot() const;

    // 全部显示器独立详情（端口列表/归属/画面模式/控光/状态摘要，不再局限于当前选中屏）
    struct MonitorDetailItem
    {
        int slotIndex{ -1 };
        std::string monitorId;
        std::wstring stableKey;
        bool isSmart{ false };
        bool isDdc{ false };
        bool online{ false };
        bool ddcBlindWrite{ false };
        bool ddcProbing{ false };
        bool supportsDdcInput{ false };
        bool supportsContrast{ false };
        int contrast{ 50 };
        uint16_t anchoredLocalInputCode{ 0 };
        uint16_t peerAnchoredInputCode{ 0 };
        bool hasPeerDdcMatch{ false };
        uint32_t activeDdcInputEncoded{ 0 };
        std::vector<TrayProtocol::DdcInputItem> ddcInputs;
        std::array<int, 4> portHostOs{ 0, 0, 0, 0 };
        int pictureMode{ -1 };
        int localDimming{ -1 };
        bool isHdrActive{ false };
        std::wstring statusSummary;
        bool canRepairBleViaAdb{ false };
        bool bleRepairing{ false };
        std::wstring bleRepairMessage;
        bool canRelayPullBackToLocal{ false };
    };
    std::vector<MonitorDetailItem> GetAllMonitorDetails() const;

    void CancelDrags();

    // 退出 / 崩溃安全兜底：还原全部 Gamma 消隐，并尽力恢复本会话软熄屏显示器的背光（幂等，析构中自动兜底调用）
    void PrepareForShutdown();

    void AddChangeHandler(std::function<void()> handler);

    bool Online() const;
    bool IsMonitorOnline(std::string const& monitorId) const;
    bool AdbMissing() const;
    bool Configured() const;
    std::optional<int> CurrentSource() const;
    double Volume() const;
    double VolumeMax() const;
    double Backlight() const;
    bool Muted() const;
    bool CanCaptureVolumeKeys() const;
    // 按音量键控制目标（含"鼠标所在屏幕"路由 + 智能音频输出路由）判断是否应接管
    bool CanCaptureVolumeKeysForTarget() const;
    bool VolumeTargetFollowsCursor() const;
    // 供 WH_KEYBOARD_LL 低级钩子即时判定音量键归属（零堆分配、零 COM 阻塞）
    struct VolumeHookEvalResult
    {
        AudioVolumeRoutingMode routingMode{ AudioVolumeRoutingMode::FollowActiveOutputDevice };
        AudioOutputCategory activeAudioCategory{ AudioOutputCategory::Unknown };
        bool cursorOnExternalMonitor{ false };
        bool monitorSupportsVolume{ false };
        bool deferToSoftKvm{ false };
    };
    VolumeHookEvalResult EvaluateVolumeCaptureAtPoint(POINT cursorPt) const noexcept;
    void RefreshAudioOutputAsync();
    void SetAudioRoutingMode(AudioVolumeRoutingMode mode);
    bool SelectedIsPortrait() const;
    std::wstring CurrentSourceName() const;
    std::wstring TrayTooltip() const;

    void SelectMonitor(int index);
    void Refresh(bool fromTimer = false);
    void DeviceChanged();
    // 系统睡眠唤醒（WM_POWERBROADCAST）：立即打破 BLE 退避重连并刷新显示器拓扑与状态
    void HandleSystemWake();
    void HandleSystemSuspend();
    void HandleVolumeKey(VolumeKeyAction action);
    void ResetVolumeAcceleration() { m_volumeAccelerator.Reset(); }
    // HUD 反馈回调（音量 / 亮度 / 软熄屏倒计时 / 热键切源 / 屏幕识别）；载荷通过 Snapshot().hud* 字段发布
    std::function<void()> OnHudFeedback;
    std::function<bool(std::vector<DisplayIdentify::Target> const&)> OnDisplayIdentify;
    // 用户提示横幅回调（kind: 0=文件, 1=设备, 2=告警/系统提示；page: 控制中心目标页）
    std::function<void(uint32_t /*kind*/, std::wstring const& /*title*/, std::wstring const& /*detail*/, uint32_t /*page*/)> OnUserNotice;
    // 旧版回调，仅在 OnHudFeedback 未设置时触发
    std::function<void()> OnVolumeKeyFeedback;
    // 异机软断开防抖 / HPD 重试 / 15s 离线逃生阀精准单次唤醒定时器调度回调（nullopt 表示取消定时器）
    std::function<void(std::optional<uint32_t>)> OnScheduleOffHostTimer;
    // 跨机文件传输进度胶囊 / 3s 完成态清理定时节拍按需启停回调
    std::function<void(bool)> OnTransferTimerNeeded;
    std::function<bool(bool)> OnMouseSpeedTimerNeeded;
    std::function<void()> OnMouseSpeedChanged;

    // —— 物理屏幕拓扑 ——
    // 重新枚举物理屏幕并与显示器配置做一对一智能匹配（显示器热插拔 / WM_DISPLAYCHANGE 时调用）
    void RefreshPhysicalDisplays();
    bool CanSwapDisplayBindings() const;
    void SwapDisplayBindings();
    bool CanRebuildDisplayTopology() const;
    bool RebuildDisplayTopology();
    // index < 100：显示器索引；index >= 100：物理屏幕索引（index - 100），在对应物理屏幕正中央弹出识别卡片
    void IdentifyMonitor(int index);
    std::string IdentifyDisplays(std::vector<DisplayIdentify::Selection> const& selection);

    // —— 全局热键（均在托盘线程回调）——
    Hotkeys::HotkeyConfig const& HotkeyConfig() const { return m_hotkeyConfig; }
    void ReloadHotkeyConfig();
    void HandleInputHotkey(Hotkeys::HotkeyAction action);
    // direction: +1 亮度加 / -1 亮度减
    void HandleBrightnessKeyDown(int direction, bool isRepeat);
    void HandleBrightnessKeyUp(int direction);
    void HandleBrightnessHoldPoll(uint64_t elapsedMs);

    // —— 面板模块可见性 ——
    void SetShowPictureControls(bool show);
    void SetShowDisplayCard(bool show);

    // —— Phase 5 跨设备三栏音频混合器 ——
    void StartAudioMixer();
    void HandleAudioMixerCommand(TrayProtocol::AudioMixerCommandPayload const& payload);
    void SetShowAudioMixerInPanel(bool show);
    void SetAutoSpeakerAec(bool enabled);
    void ToggleAllAudioHosts();
    void SetAudioExpandedColumn(int column);
    void SetAudioRouterViewMode(int mode);
    void SetAudioRouterExpanded(bool expanded);
    void SetAudioMicExpanded(bool expanded);
    void RescanVirtualMic();
    bool SetAudioEndpointAcousticOffsetMs(std::string const& endpointGlobalId, double offsetMs);
    uint16_t GetLiveAudioMicLevelPermille() const;
    bool ShouldPollLiveAudioMicLevel() const;
    bool ShouldSendAudioMicLevelToPeer() const;
    void TickAudioMicLevelSync();

    // 声学 Log-Chirp 标定与音频同步 / 核心引擎真实遥测
    struct AcousticCalibrationPollResult
    {
        int state{ -1 };   // 0 = 进行中, 1 = 完成, -1 = 失败
        int32_t delayUs{ 0 };
        float snrDb{ 0.0f };
    };
    struct AudioSyncTelemetry
    {
        std::string backend{ "rustSyncV3" };
        std::string mode{ "bypass" };
        std::string codec{ "idle" };
        bool secure{ false };
        bool clockSynced{ false };
        int64_t clockOffsetUs{ 0 };
        int32_t syncErrorUs{ 0 };
    };
    struct EngineDiagnostics
    {
        uint32_t coreAbiVersion{ 0 };
        bool audioRustV3{ true };
        bool kvmRustV3{ true };
        bool transferRustV3{ true };
        bool transferProtocolV3{ false };
        uint32_t kvmPollingHz{ 0 };
        bool peerConnected{ false };
        int32_t peerRttUs{ -1 };
    };
    bool StartAcousticChirpCalibration(std::string const& outputGlobalId);
    AcousticCalibrationPollResult PollAcousticChirpCalibration();
    AudioSyncTelemetry GetAudioSyncTelemetry() const;
    EngineDiagnostics GetEngineDiagnostics() const;

    void SwitchSource(int sourceId);
    struct HardwareInputSnapshot
    {
        std::vector<DisplayHandoff::Panel> panels;
        bool busy{};
        std::string status;
        uint32_t cancelId{};
    };
    HardwareInputSnapshot GetHardwareInputs() const;
    bool SwitchHardwareInput(uint32_t key, uint32_t source);
    bool CancelHardwareInput(uint32_t cancelId);
    void SwitchDdcInput(DdcProtocol::DdcInputPortSpec spec);
    void SwitchDdcInput(uint16_t inputCode) { SwitchDdcInput(DdcProtocol::DdcInputPortSpec::Standard(inputCode)); }
    void SwitchAllDisplaysInput(int encodedParam);
    void ReprobeDdc(int monitorIndex = -1);

    // —— 严格显示器托管：GPUI 检查器直控（旋转 / 分辨率模式 / 刷新率）——
    // 每个调用：武装 OS 布局回调抑制窗口 → ApplyDisplayModeAndRotation(saveToDatabase = true，绝不改动每显示器 DPI 缩放)
    // → 以 CanonicalNowMs() 权威写入 rememberedDisplayOrigins（mergedGroup 兄弟旋转 / 物理尺寸 / 中心 / 转置分辨率联动）
    // → SavePeerAuthoritativeLayout + 广播 0x11 → 刷新本机显示器；多屏（>= 2）时重新投影 OS 原点。失败返回 false。
    bool ApplyInspectorDisplayRotation(std::wstring const& stableKey, int degrees);
    bool ApplyInspectorDisplayMode(std::wstring const& stableKey, uint32_t packedModeId);
    bool ApplyInspectorDisplayRefreshRate(std::wstring const& stableKey, int hz);
    void ReloadExternalDisplayPrefs();
    void ReloadManualDisplaySizes();

    // —— P1: Tier 0 内屏亮度 / Tier 4 Alpha 遮罩 / VCP 0x12 对比度 / 单屏物理软开关 / 接缝重映射 / 诊断报告 ——
    void BeginContrastDrag();
    void SetContrast(int target);
    void SetBuiltinBrightness(int target);
    void PublishBuiltinBrightnessHud(
        int percent,
        std::optional<SystemDisplay::DisplayInfo> const& display = std::nullopt);
    void PublishSliderBrightnessHud(int monitorSlot, int percent);
    bool SetBrightnessForSlot(int monitorSlot, int value, bool* outHandledRemotely = nullptr);
    void SetForceAlphaOverlay(bool enabled);
    enum class SoftDisconnectResult
    {
        Ok = 0,
        Protected = 1,
        NotFound = 2,
        Failed = 3,
    };
    void ToggleDisplaySoftDisconnect(int index);
    bool ToggleDisplaySoftDisconnectByKey(std::wstring const& stableKey);
    SoftDisconnectResult SetDisplaySoftDisconnectedByKey(
        std::wstring const& stableKey,
        bool disconnect,
        bool syncTopologyActivePort = true,
        std::optional<int> expectedRotationDegrees = std::nullopt,
        std::unordered_set<std::wstring> const& excludedMonitorKeys = {});
    void SetLocalSeamWarpEnabled(bool enabled);
    void SwitchToTrustedPeerSlot(int slotIndex);
    void RemoveTrustedPeerSlot(int slotIndex);
    std::string BuildDiagnosticReportMarkdown() const;
    void CopyDiagnosticReportToClipboard();
    void ExportDiagnosticReportToFile();
    void OnDiagnosticLogsCleared();
    void SetDiagnosticFeedback(std::wstring const& message);

    void BeginVolumeDrag();
    void SetVolume(int target);

    void BeginBacklightDrag();
    void SetBacklight(int target);

    void ToggleMute();

    // 画面模式（modeIndex: 0=标准 1=游戏 2=电影，按当前 SDR/HDR 自动选择目标值）与 MiniLED 精密控光（0=关 1=低 2=中 3=高）。
    // 主通道为 BLE 时旧版 APK 返回 unknown_command 会透明回退 ADB（BLE 保持在线）。
    void SetPictureMode(int modeIndex);
    void SetLocalDimming(int level);

    // 多屏同步切源：开启且配置 >= 2 台显示器时，SwitchSource 并发对所有在线显示器切源
    bool SyncInputSwitch() const { return m_syncInputSwitch; }
    void SetSyncInputSwitch(bool enabled);

    // 当前选中显示器 BLE 鉴权失败且配置了有效无线 ADB 时，一键从显示器同步/修复 Token 并重连 BLE
    bool CanRepairBleViaAdb() const;
    void RepairBleAuthViaAdb();

    // —— 异机分屏自动软断开拓扑 ——
    void ReloadOffHostAutoDisconnectSetting();
    void TickOffHostDisconnect();

    // —— Peer Link 双机协同与双向 DDC 中继 (Synergy v2) ——
    void StartPeerLink();
    void ScanPeersNow();
    void ConnectPeerByDiscoveredIndex(int discoveredIndex);
    void ConnectPeerByIp(std::string const& ip);
    void RespondPendingPeerTrust(bool allow);
    void UnpairPeer();
    void ApplyCanvasUnifiedLayout(
        std::vector<PeerProtocol::UnifiedDisplayPlacement> const& editedDisplays,
        bool applyToSystem);
    void ReloadAndSyncPeerLayout();
    void RelayDdcBackToLocal(int monitorIndex = -1);

    // —— 物理连接拓扑（0x10/0x11 同步、疑似同屏合并、端口连线与活跃端口软断开闭环）——
    enum class PhysicalTopologyActivateOutcome
    {
        Applied = 0,
        Protected = 1,
        Denied = 2,
        SwitchUnavailable = 3,
    };
    PhysicalTopology::ResolvedPhysicalTopology BuildResolvedPhysicalTopology() const;
    bool RenameSharedDisplay(std::string const& monitorKey, std::string const& name);
    std::optional<std::string> LastMergedTopologyGroupId() const { return m_lastMergedTopologyGroupId; }
    void PruneStaleUndoMergeGroupId(PhysicalTopology::ResolvedPhysicalTopology const& resolved);
    bool HandlePhysicalTopologyMerge(
        uint32_t suspectGroupId,
        std::string const& monitorKeyA,
        std::string const& monitorKeyB);
    bool HandlePhysicalTopologySplit(std::string const& monitorKey);
    bool HandlePhysicalTopologySeparate(uint32_t suspectGroupId);
    bool HandlePhysicalTopologyWire(
        std::string const& monitorKey,
        std::string const& portId,
        uint32_t targetHostUiId);
    PhysicalTopologyActivateOutcome HandlePhysicalTopologyActivate(
        std::string const& monitorKey,
        std::string const& portId,
        uint32_t mode,
        bool* outSwitchUnavailable = nullptr);
    PhysicalTopologyActivateOutcome HandlePhysicalTopologyActivate(
        std::string const& monitorKey,
        std::string const& portId);
    bool HandleTopologyLight(std::string const& topoMonitorKey, int value);
    bool HandlePhysicalTopologyPortLabel(
        std::string const& monitorKey,
        std::string const& portId,
        std::string const& label);
    bool HandlePhysicalTopologyPortAdd(std::string const& monitorKey, uint32_t kindCode);
    bool HandlePhysicalTopologyPortRemove(std::string const& monitorKey, std::string const& portId);

    // —— 统一剪贴板与无限大小跨机文件/文件夹流式传输 ——
    void StartClipboardAndFileSync(HWND listenerHwnd);
    void HandleClipboardUpdate();
    bool HandleClipboardHotkey(int hotkeyId);
    void TickClipboardTransfer();
    void SetClipboardSyncEnabled(bool enabled);
    void ReloadClipboardSyncPrefs();
    void PasteRemoteFilesToDefault();
    void PasteRemoteFilesToDirectory(std::wstring const& destDir);
    void DismissRemoteFileIndex();
    void PauseFileTransfer(uint32_t slotId = 0);
    void ResumeFileTransfer(uint32_t slotId = 0);
    void CancelFileTransfer(uint32_t slotId = 0);
    void DismissTransferCapsule(uint32_t slotId = 0);
    std::vector<ClipboardAndFileSync::ClipboardHistorySummary> GetClipboardHistorySummaries() const;
    std::vector<ClipboardSync::TransferSnapshot> GetTransferSnapshots() const;
    bool CopyClipboardHistoryEntry(uint32_t entryId);
    void ClearClipboardHistory();
    void SetClipboardHistoryChangedCallback(std::function<void()> cb);

    // —— 跨屏键鼠共享 (Soft KVM Symmetric v2) ——
    void StartSoftKvm();
    void ReloadSoftKvmConfig();
    void SetSoftKvmHotkeySuspended(bool suspended);
    void SetSoftKvmBrightnessHotkeyMatcher(SoftKvm::BrightnessHotkeyMatcher const& matcher);
    void SetCaptureVolumeKeys(bool enabled);
    bool KvmEngineV3Enabled() const noexcept { return m_kvmEngineV3Enabled; }
    void SetKvmEngineV3Enabled(bool enabled);
    void SetElevatedStartupTaskEnabled(bool enabled);
    void SetInputServiceEnabled(bool enabled);
    void UpdateInputService();
    void AllowFirewallRules();
    void RefreshSystemPermissionsAsync();
    void ToggleKvmCrossing();
    void ToggleKvmCursorLock();
    void ReclaimKvmCursor();
    bool KvmCrossingActive() const noexcept;
    bool KvmCursorLockedOnPeer() const noexcept;
    bool KvmCanToggle() const noexcept;
    std::optional<uint32_t> CrossMouseSpeedPercent() const noexcept;
    std::optional<uint32_t> SourceMouseSpeedPercent() const noexcept;
    bool SetCrossMouseSpeedPercent(uint32_t percent);
    void RefreshSystemMouseSpeed();
    void FlushMouseSpeedChanges(bool force = false);
    int KvmPollingRateHz() const noexcept;
    std::string KvmActiveFocusHostId() const;
    MiDisplay::Synergy::RustSynergyBridge* SynergyBridge() noexcept;
    MiDisplay::Synergy::RustSynergyBridge const* SynergyBridge() const noexcept;
    std::wstring KvmPeerDisplayName() const;
    int ActiveTransferProgressPercent() const;

    // —— 方案 #1 实屏红/蓝光晕物理校准与画布粗排统一会话 ——
    void SetScreenCalibration(bool active);
    void FinishScreenCalibration();
    void CancelScreenCalibration(std::string const& reason = "user_cancel", bool notifyPeer = true);
    void AbortScreenCalibration(std::string const& reason, bool notifyPeer, bool preserveActiveSession = false);
    bool CanStartScreenCalibration() const;
    bool IsLocalSeamWarpEnabled() const;
    bool IsLocalSeamWarpRecommended() const;
    std::optional<PeerProtocol::UnifiedWorkspaceLayout> CurrentUnifiedLayout() const;
    std::string LocalPeerHostId() const;
    bool IsPeerControlConnected() const;
    bool IsScreenCalibrationActive() const noexcept { return m_calibrationActive; }
    bool IsScreenCalibrationInitiator() const noexcept
    {
        return m_calibrationActive && !m_peerConfig.localHostId.empty()
            && m_calibrationInitiatorHostId == m_peerConfig.localHostId;
    }

private:
    struct MonitorEntry : public std::enable_shared_from_this<MonitorEntry>
    {
        Config::MonitorProfile profile;
        uint32_t handoffKey{};
        int lastVerifiedReturnInput{};
        uint64_t connectionGeneration{ 0 };
        // 切源请求代次：仅最新一次切源的异步回调可更新 currentSource / 安排端口重对账
        uint64_t sourceSwitchGeneration{ 0 };

        // —— 五级显示器能力模型（Tier 0 ~ Tier 4，兼容旧 DisplayBackendKind）——
        SystemDisplay::DisplayBackendKind backendKind{ SystemDisplay::DisplayBackendKind::Smart };
        SystemDisplay::DisplayControlTier controlTier{ SystemDisplay::DisplayControlTier::Tier1Smart };
        bool isSyntheticExternal{ false }; // 非智能外接屏由系统物理拓扑自动合成，绝不写入 Smart Monitors 配置表
        DdcProtocol::ExternalDisplayPref extPref{};
        bool ddcProbed{ false };
        bool ddcProbing{ false };
        bool ddcHardwareSupported{ false };
        bool hdrActive{ false };
        bool gammaRampFailed{ false };
        bool isDisplayLinkOrVirtual{ false };
        bool forceAlphaOverlay{ false };
        double manualDiagonalInches{ 0.0 };
        DdcProtocol::VcpFeatureCache ddcBrightness{};
        DdcProtocol::VcpFeatureCache ddcContrast{};
        DdcProtocol::VcpFeatureCache ddcVolume{};
        DdcProtocol::AudioMuteState ddcMute{};
        bool ddcInputSupported{ false };
        std::vector<uint8_t> ddcCapInputCodes;
        std::vector<uint16_t> ddcCapInputCodes16;
        std::optional<DdcProtocol::DdcInputPortSpec> anchoredLocalInputSpec;
        std::vector<DdcProtocol::InputPortOption> ddcResolvedInputs;
        uint64_t ddcVolumeDebounceToken{ 0 };
        std::atomic<bool> ddcVolumeDebounceActive{ false };
        std::atomic<int64_t> ddcVolumeDebounceDeadlineMs{ 0 };
        int64_t ddcLastVolumeWriteMs{ 0 };
        uint64_t ddcContrastWriteToken{ 0 };

        // 物理屏幕绑定（由 ApplyDisplayMapping 一对一匹配填充）
        bool hasPhysicalDisplay{ false };
        std::wstring physicalDisplayKey;
        std::wstring gdiDeviceName;
        std::wstring systemName;     // 系统友好屏幕名（用户未命名时回退）
        RECT physicalBounds{};
        bool isPortrait{ false };
        int screenIndex{ 0 };        // 1-based，对应展示排序后的物理屏幕序号
        SystemDisplay::DisplayTransportFamily physicalTransportFamily{ SystemDisplay::DisplayTransportFamily::Unknown };

        // 异机分屏自动软断开拓扑钉住状态（软断开后屏幕从 QDC_ONLY_ACTIVE_PATHS 隐藏，必须保留绑定与端口租约）
        bool isAutoSoftDisconnected{ false };
        std::wstring pinnedDisplayKey;
        std::wstring pinnedSystemName;
        bool pinnedIsPortrait{ false };
        SystemDisplay::DisplayTransportFamily pinnedTransportFamily{ SystemDisplay::DisplayTransportFamily::Unknown };
        std::optional<int> pinnedLocalPort;
        std::optional<int> pendingLocalSwitchTarget;
        std::chrono::steady_clock::time_point pendingLocalSwitchExpiresAt{};

        // 端口-主机 OS 租约同步（Choice B 粘性状态）
        std::optional<int> lockedLocalPort;
        bool publishedPortHostLease{ false };
        bool blePortHostUnsupported{ false };
        bool apkUpgradeAttempted{ false };
        // 显示器原始（未叠加 PeerLink 声明的）端口映射与叠加对端声明后的 UI 展示映射
        std::unordered_map<int, BleProtocol::ConnectedHostOS> rawPortHosts;
        std::unordered_map<int, BleProtocol::ConnectedHostOS> portHosts;
        std::optional<std::vector<int>> pluggedPorts;
        // 显示器真实上报的硬件插拔端口列表（在本地人工补回 pinnedLocalPort 之前保存）
        std::optional<std::vector<int>> rawHardwarePluggedPorts;
        std::atomic<bool> portHostAdbSyncing{ false };

        // 端口能力掩码（默认 0x07 = DP/HDMI1/HDMI2，无幽灵 USB-C 30）与含 hostId 的 BLE 端口租约
        uint8_t supportedInputsMask{ BleProtocol::kDefaultSupportedInputsMask };
        std::vector<PortHostSync::PortHostLease> blePortLeases;
        // 在线 PeerLink 声明归属对端的端口集合（只读内存镜像，用于 Soft KVM 同构/异构切源交接与诊断摘要）
        std::unordered_set<int> peerClaimedPorts;
        // 同端口 Claim 9 秒节流（阻断 STATE -> claim -> STATE 乒乓）
        std::chrono::steady_clock::time_point lastPortHostClaimAt{};
        std::optional<int> lastClaimedPort;

        // 传输通道 EWMA 平滑延迟（0.7 * prev + 0.3 * sample）与 BLE 周期 STATE 拉取节拍
        std::optional<double> bleSmoothedMs;
        std::optional<double> adbSmoothedMs;
        std::chrono::steady_clock::time_point lastBleStatePollAt{};

        // 3 秒长按亮度减 0% 软熄屏
        Brightness::BrightnessScreenOffStateMachine screenOff;
        bool isScreenOff{ false };
        uint64_t backlightWriteToken{ 0 };

        BleProtocol::TransportHealth bleHealth;
        BleProtocol::TransportHealth adbHealth;
        BleProtocol::TransportSelection selection;

        BleStatus bleStatus{ BleStatus::Stopped };
        std::wstring bleError;
        bool adbMissing{ false };
        std::wstring adbError;

        std::optional<int> currentSource;
        double volume{ 0 };
        double volumeMax{ 100 };
        double backlight{ 0 };

        // 画面模式 / 精密控光（pictureMode: -1=Unknown 0=标准 1=游戏 2=电影；localDimming: -1=Unknown 0..3）
        int pictureMode{ -1 };
        int rawPictureMode{ -1 };
        bool isHdr{ false };
        int localDimming{ -1 };
        std::chrono::steady_clock::time_point pictureHoldUntil{};
        std::chrono::steady_clock::time_point dimmingHoldUntil{};

        // BLE 鉴权一键修复
        bool bleRepairing{ false };
        std::wstring bleRepairMessage;

        int lastKnownVolume{ -1 };
        int lastKnownBacklight{ -1 };
        bool jarReady{ false };
        bool muted{ false };
        int restoreVolume{ 1 };
        uint64_t volumeRevision{ 0 };

        std::unique_ptr<VolumeSyncQueue> adbVolumeQueue;
        bool bleVolumeInFlight{ false };
        std::optional<int> pendingBleVolume;
        uint64_t bleDebounceToken{ 0 };

        std::chrono::steady_clock::time_point volumeHoldUntil{};
        std::chrono::steady_clock::time_point backlightHoldUntil{};
        std::chrono::steady_clock::time_point lastAdbProbeAt{};
        std::atomic<bool> adbPolling{ false };
    };

    struct HudPayload
    {
        TrayProtocol::HudMode mode{ TrayProtocol::HudMode::Volume };
        int value{ 0 };
        int max{ 100 };
        bool muted{ false };
        int remainingSec{ 3 };
        int progressPermille{ 1000 };
        int screenIndex{ 1 };
        bool isPortrait{ false };
        bool hasTargetRect{ false };
        RECT targetRect{};
        std::wstring headline;
        std::wstring subtitle;
        std::wstring badge;
    };

    // 控制目标路由结果：passThrough == true 表示应放行给系统（未命中/不可控屏）
    struct RoutedTarget
    {
        std::vector<std::shared_ptr<MonitorEntry>> entries;
        bool passThrough{ false };
        bool targetBuiltin{ false };
        std::optional<SystemDisplay::DisplayInfo> display;
        bool peerSmartRelay{ false };
        std::string peerSmartGroupId;
        std::string peerSmartDisplayKey;
    };

    MonitorEntry* ActiveEntry();
    MonitorEntry const* ActiveEntry() const;
    MonitorEntry* FindEntry(std::string const& monitorId);

    void Post(std::function<void()> callback);
    void Notify();
    void ReloadProfiles();
    void StartEntry(std::shared_ptr<MonitorEntry> const& entry);
    void StopEntry(std::shared_ptr<MonitorEntry> const& entry);
    void EnsureBleManager();
    void RefreshDdcDisplayKeyMap();
    void EnsureDdcManager();
    void ProbeDdcForEntry(std::shared_ptr<MonitorEntry> const& entry);
    void RefreshDdcResolvedInputs(MonitorEntry& entry) const;
    static bool IsEntryOnline(MonitorEntry const& entry) noexcept;
    static bool IsEntryConfigured(MonitorEntry const& entry) noexcept;
    static bool CanEntryControlVolume(MonitorEntry const& entry) noexcept;
    static bool CanEntryCaptureVolumeKeys(MonitorEntry const& entry) noexcept;
    static TrayProtocol::DisplayBackend ToProtocolBackend(SystemDisplay::DisplayBackendKind kind) noexcept;
    static TrayProtocol::DisplayControlTier ToProtocolTier(SystemDisplay::DisplayControlTier tier) noexcept;
    static TrayProtocol::AudioOutputKind ToProtocolAudioKind(AudioOutputCategory cat) noexcept;
    void RecomputeEntryControlTier(MonitorEntry& entry, SystemDisplay::DisplayInfo const* display = nullptr);
    std::pair<double, double> EffectiveDisplaySizeMm(SystemDisplay::DisplayInfo const& display) const noexcept;
    void RefreshBuiltinBrightnessAsync();
    void RefreshVolumeHookCache();
    void UpdateLocalSeamWarpTopology();
    void SyncLocalSeamWarpMouseHook();
    void StopLocalSeamWarpMouseHook();
    void StartAudioOutputNotificationWatcher();
    void StopAudioOutputNotificationWatcher();
    void UpsertTrustedPeerHistory(std::string const& hostId, std::string const& hostName, std::string const& os, std::string const& lastIp);

    void RecomputeRouting(MonitorEntry& entry, std::optional<BleProtocol::TransportKind> failedPrimary = std::nullopt);
    void MarkPrimaryFailed(MonitorEntry& entry, BleProtocol::TransportKind kind);
    static std::wstring FormatStatusSummary(MonitorEntry const& entry);

    void HandleBleStatus(std::string const& monitorId, BleStatus status, std::optional<int> latencyMs);
    void HandleBleIdentify(std::string const& monitorId, std::optional<std::string> const& deviceId, std::string const& bleAddress);
    void HandleBleState(std::string const& monitorId, BleProtocol::Response const& response);
    void ApplyBleResponseToEntry(MonitorEntry& entry, BleProtocol::Response const& response);

    void ProbeAdbForEntry(std::shared_ptr<MonitorEntry> const& entry, bool fullSync);
    using SourceSwitchCallback = std::function<void(bool ok, int confirmedSource)>;
    void SwitchSourceForEntry(
        std::shared_ptr<MonitorEntry> const& entry,
        int sourceId,
        bool syncPhysicalTopology = true,
        SourceSwitchCallback onComplete = {});
    void SyncPhysicalTopologyAfterSmartSwitch(MonitorEntry const& entry, int sourceId);
    struct HandoffJob;
    bool CanHandoff() const;
    bool SendHandoff(DisplayHandoff::Frame const& frame);
    void PublishHardwareInputs(bool force = false);
    void ReceiveHandoff(DisplayHandoff::Frame const& frame);
    bool ExecuteDirectHardwareSwitch(uint32_t key, uint32_t source, std::string const& requestId);
    bool StartHardwareInput(uint32_t key, uint32_t source, std::string const& requestId,
                            bool confirmedMac = false, DisplayHandoff::Frame const* rebuild = nullptr);
    void FinishHardwareInput(std::shared_ptr<HandoffJob> const& job);
    std::string HardwareDisplayKey(MonitorEntry const& entry) const;
    void SwitchDdcInputForEntry(
        std::shared_ptr<MonitorEntry> const& entry,
        DdcProtocol::DdcInputPortSpec spec,
        DdcMonitor::WriteCallback onComplete = {});
    void SwitchSourceViaAdb(
        std::shared_ptr<MonitorEntry> const& entry,
        int sourceId,
        bool allowBleFallback,
        uint64_t switchGen = 0,
        bool syncPhysicalTopology = true,
        SourceSwitchCallback onComplete = {});
    void SetBacklightViaAdb(std::shared_ptr<MonitorEntry> const& entry, int predicted, bool allowBleFallback);

    std::shared_ptr<MonitorEntry> ActiveEntryShared() const;

    // 物理屏幕拓扑与路由
    bool ApplyDisplayMapping();
    std::wstring ResolveLiveGdiDeviceName(MonitorEntry const& entry) const;
    std::vector<SystemDisplay::MonitorIdentityEntry> BuildIdentityEntries() const;
    std::wstring EntryName(MonitorEntry const& entry) const;
    std::optional<SystemDisplay::DisplayInfo> CachedDisplayAtCursor() const;
    SystemDisplay::DisplayInfo const* FindCachedDisplay(std::wstring const& stableKey) const;
    std::optional<SystemDisplay::DisplayInfo> FindLocalBuiltinDisplay() const;
    std::optional<SystemDisplay::DisplayInfo> FindLocalDisplayByKeyOrGroup(
        std::string const& targetDisplayKey,
        std::string const& physicalGroupId) const;
    std::shared_ptr<MonitorEntry> FindOnlineSmartEntryForGroupOrKey(
        std::string const& physicalGroupId,
        std::string const& targetDisplayKey,
        std::string* outPeerDisplayKey = nullptr,
        std::string* outGroupId = nullptr) const;
    std::optional<std::pair<std::string, std::string>> FindPeerSmartRelayForMonitor(
        PhysicalTopology::ResolvedPhysicalMonitor const& mon) const;
    RoutedTarget ResolveTargetMonitor(
        Hotkeys::ControlTargetConfig const& target,
        bool liveCursor,
        bool isBrightness = false) const;
    RoutedTarget ResolveBrightnessTarget(bool liveCursor) const;

    // 端口-主机 OS 租约同步（BLE PORT_HOST 优先，旧 APK / 无 BLE 回退 ADB Settings.Global）
    void RefreshInactiveAvailableDisplays();
    bool ShouldRetainInactiveDisplay(SystemDisplay::InactiveAvailableDisplay const& inact) const;
    SystemDisplay::InactiveAvailableDisplay const* FindMatchedInactiveDisplay(MonitorEntry const& entry) const;
    std::vector<PeerProtocol::PeerSmartPortClaim> FindPeerSmartPortClaimsForEntry(MonitorEntry const& entry) const;
    std::string PeerSyntheticPortHostToken() const;
    void RefreshEntryPeerClaimedPorts(MonitorEntry& entry) const;
    std::unordered_set<int> CollectOtherHostOccupiedPorts(
        std::vector<PortHostSync::PortHostLease> const& existingLeases,
        std::vector<PeerProtocol::PeerSmartPortClaim> const& peerClaims,
        std::unordered_map<int, BleProtocol::ConnectedHostOS> const& rawPortHosts) const;
    std::unordered_set<int> CollectOtherHostOccupiedPorts(MonitorEntry const& entry) const;
    std::optional<int> ResolveTrustedInactiveLocalPort(
        MonitorEntry const& entry,
        SystemDisplay::InactiveAvailableDisplay const& inactive,
        std::vector<int> const& supportedPorts,
        std::unordered_set<int> const& otherHostOccupied) const;
    std::unordered_map<int, BleProtocol::ConnectedHostOS> ApplyPeerClaimsOverlayToPortHosts(
        MonitorEntry const& entry,
        std::unordered_map<int, BleProtocol::ConnectedHostOS> baseMap) const;
    void PersistLastKnownLocalPortIfChanged(MonitorEntry& entry);
    void UpdateRuntimeDiagnosticSummary() const;
    void ReconcilePortHostForEntry(std::shared_ptr<MonitorEntry> const& entry, bool queryWhenIdle = false);
    void ReconcileAllPortHosts(bool queryWhenIdle = false);
    void SchedulePostSwitchPortHostReconcile(std::shared_ptr<MonitorEntry> const& entry);
    void SyncPortHostViaAdb(std::shared_ptr<MonitorEntry> const& entry);
    void TryBackgroundUpgradeMonitorApk(std::shared_ptr<MonitorEntry> const& entry);
    bool IsSmartMonitorConfirmedActiveOnPeer(MonitorEntry const& entry) const;
    void ReconcileOffHostDisconnect();
    void SyncRustDisplaySyncDiagnostics(
        std::vector<OffHostDisconnect::MonitorEvaluationInput> const& inputs,
        uint64_t nowMs);
    static void ClearEntrySoftDisconnectPin(MonitorEntry& entry) noexcept;
    uint64_t MonotonicNowMs() const noexcept;
    void FillHudTarget(HudPayload& hud, MonitorEntry const* entry, std::optional<SystemDisplay::DisplayInfo> const& display) const;
    void PublishHud();
    void PublishVolumeHud(std::shared_ptr<MonitorEntry> const& entry, std::optional<SystemDisplay::DisplayInfo> const& display);
    void PublishBrightnessHud(std::shared_ptr<MonitorEntry> const& entry, int level, std::optional<SystemDisplay::DisplayInfo> const& display);
    void PublishDisplayIdentify(SystemDisplay::DisplayInfo const& display, std::wstring const& headline, std::wstring const& subtitle);
    void PublishHoldHud(std::shared_ptr<MonitorEntry> const& entry, int remainingSec, double progress, std::optional<SystemDisplay::DisplayInfo> const& display);
    void PublishInputSwitchHud(
        std::shared_ptr<MonitorEntry> const& entry,
        std::wstring const& headline,
        std::wstring const& badge,
        std::optional<SystemDisplay::DisplayInfo> const& display);
    void PublishRemoteBrightnessHud(PeerProtocol::DisplayBrightnessHud const& hud);
    void NotifyUser(
        uint32_t kind,
        std::wstring const& title,
        std::wstring const& detail,
        uint32_t page = 1u);
    void SchedulePeerTopologyBrightnessSync();
    void PersistAnchoredVcp60IfNeeded(std::wstring const& displayKey, uint16_t inputCode);
    bool IsSoftKvmRemoteFocusActive() const noexcept;
    bool SendDisplayBrightnessStep(PeerProtocol::DisplayBrightnessStep const& step);
    bool SendDisplayBrightnessHud(PeerProtocol::DisplayBrightnessHud const& hud);
    void HandleIncomingDisplayBrightnessStep(PeerProtocol::DisplayBrightnessStep const& step);
    void HandleIncomingDisplayBrightnessHud(PeerProtocol::DisplayBrightnessHud const& hud);
    void HandleRemoteBrightnessKeyFromSoftKvm(int direction, bool isRepeat, bool released);
    std::string ResolveVolumeKeyTargetHostId() const;
    void HandleVolumeKeyForTargetHost(VolumeKeyAction action, std::string const& targetHostId);
    void HandleRemoteVolumeKeyFromSoftKvm(uint32_t vk, bool isRepeat, bool isRemoteFocus);

    // 软熄屏
    void ApplyScreenOffAction(
        std::shared_ptr<MonitorEntry> const& entry,
        Brightness::ScreenOffAction const& action,
        std::optional<SystemDisplay::DisplayInfo> const& display);
    void SyncScreenOffFlag(MonitorEntry& entry);
    void ReconcileScreenOff(MonitorEntry& entry, int reportedBacklight);
    void ClearScreenOffForExternalWake(MonitorEntry& entry);
    void RestoreGamma(MonitorEntry const& entry);
    void SetBacklightForEntry(
        std::shared_ptr<MonitorEntry> const& entry,
        int target,
        bool force,
        std::chrono::milliseconds debounce);
    void SendBacklight(std::shared_ptr<MonitorEntry> const& entry, int predicted);
    void ApplyVolumeForEntry(std::shared_ptr<MonitorEntry> const& entry, int target, std::chrono::milliseconds debounce);
    void ToggleMuteForEntry(std::shared_ptr<MonitorEntry> const& entry);
    static void ApplyPictureRaw(MonitorEntry& entry, int raw);
    void RequestBleState(std::shared_ptr<MonitorEntry> const& entry);
    // 物理已连接且 BLE 为主通道时按 ~10s 节拍拉取 STATE（HDR / 音量 / 静音 / 亮度 / 双机状态持续同步）；节拍内幂等跳过
    void RequestBleStateIfDue(std::shared_ptr<MonitorEntry> const& entry);
    void SetPictureModeForEntry(std::shared_ptr<MonitorEntry> const& entry, int modeIndex);
    void SetPictureModeViaAdb(std::shared_ptr<MonitorEntry> const& entry, int modeIndex, bool allowBleFallback);
    void SetLocalDimmingForEntry(std::shared_ptr<MonitorEntry> const& entry, int level);
    void SetLocalDimmingViaAdb(std::shared_ptr<MonitorEntry> const& entry, int level, bool allowBleFallback);

    void ApplyVolume(int target, std::chrono::milliseconds debounce = {});
    void EnqueueAdbVolume(std::shared_ptr<MonitorEntry> const& entry, int target, std::chrono::milliseconds debounce);
    void EnqueueBleVolume(std::shared_ptr<MonitorEntry> const& entry, int target, std::chrono::milliseconds debounce);
    void DispatchNextBleVolume(std::shared_ptr<MonitorEntry> const& entry);
    void SendBleVolume(std::shared_ptr<MonitorEntry> const& entry, uint64_t generation, int target, bool showOsd);
    void SendBleMute(std::shared_ptr<MonitorEntry> const& entry, uint64_t generation, bool showOsd);

    // Peer Link 双机协同内部协调
    PeerProtocol::PeerHostTopology BuildLocalPeerTopology() const;
    PhysicalTopology::ResolvedPhysicalTopology BuildResolvedPhysicalTopology(
        PeerProtocol::PeerHostTopology const& localTopo) const;
    bool CanIdentifyPeerDisplays() const;
    int64_t CanonicalNowMs() const;
    void SendPeerTopologyIfConnected(uint64_t clipboardClockRequest = 0, uint64_t clipboardClockReply = 0);
    void SendPeerLayoutIfConnected(bool applyToSystem = false);
    void ArmSwitchOsLayoutSuppression(uint64_t durationMs = 6000ULL);
    std::unordered_map<std::string, int> BuildObservedActiveRotations() const;
    void SeedKnownDisplayRotationsFromCanonicalOrigins();
    void RecordConfirmedSwitchedGroupId(uint64_t revision, std::string const& groupId);
    std::unordered_set<std::string> const& ConfirmedSwitchedGroupIdsForRevision(uint64_t revision) const;
    std::unordered_set<std::string> CollectPendingHardwareSwitchGroupIds(
        std::unordered_set<std::string> const& extraDeferredGroupIds = {}) const;
    bool IsLocalDesktopSandwiched() const;
    void ReconcileLevelTriggeredActiveDisplays(
        char const* reasonTag,
        std::unordered_set<std::string> const& extraDeferredGroupIds = {});
    void ScheduleOrRunConvergedOsProjection(char const* reasonTag);
    // 阶段 1 & 2（>= 1 块活跃屏即生效）：把每块活跃本机屏对齐到规范托管的 (旋转, 像素分辨率, 刷新率)。
    // 返回是否至少修正了一块屏（调用方负责随后 RefreshPhysicalDisplays）。
    bool EnforceModeAndRotationCustody(char const* reasonTag);
    // 本机活跃屏的第 2 层模式托管提示，key = "hostId#displayKey"。
    // seedNativeForNewKeys：从未记录过的新端点以原生 / 最大像素 + 最高刷新率播种（其余取当前真实模式）。
    std::unordered_map<std::string, PeerProtocol::DisplayModeCustody> BuildLocalModeHints(bool seedNativeForNewKeys);
    bool ApplyInspectorDisplayChange(
        std::wstring const& stableKey,
        std::optional<int> rotationDegrees,
        std::optional<uint32_t> packedModeId,
        std::optional<int> refreshRateHz,
        char const* reasonTag);
    void CommitInspectorDisplayChangeAuthoritatively(std::wstring const& stableKey, char const* reasonTag);
    void SyncLocalOsLayoutChangeToUnified(
        bool refreshLocalPositionsFromOs = true,
        char const* reasonTag = "os_change");
    // 以当前真实本机活跃拓扑清洗 m_peerConfig.unifiedLayout 中陈旧的本机屏（保留 updatedAtMs / 作者）；返回是否发生改动
    bool SanitizeUnifiedLayoutAgainstLocalTopology();
    bool ApplyUnifiedLayoutToLocalSystem(
        PeerProtocol::UnifiedWorkspaceLayout const& layout,
        bool useCcd = false,
        bool saveToDatabase = true,
        uint64_t suppressMs = PeerProtocol::kOsLayoutSuppressionMs,
        bool forcePersist = false);
    void SyncSoftKvmContext();
    void SelectMouseSpeedPeer(std::string const& peerId);
    void PublishMouseSpeed();
    void ScheduleMouseSpeedChange(bool local);
    void SyncSoftKvmPollingQuality();
    void MaybePromptFirstRunSystemAuth();
    void MaybeNotifySoftKvmAfterSwitchAway(MonitorEntry const& entry, int sourceId, bool isDdcSwitch = false);

    // 方案 #1 实屏校准内部协调
    bool DidPeerIntraHostOriginsChange(
        PeerProtocol::UnifiedWorkspaceLayout const& prevLayout,
        PeerProtocol::UnifiedWorkspaceLayout const& nextLayout) const;
    Calibration::OverlayScene BuildCalibrationOverlayScene(PeerProtocol::UnifiedWorkspaceLayout const& layout) const;
    void RefreshCalibrationOverlayAndKvm(
        PeerProtocol::UnifiedWorkspaceLayout const* previewLayout = nullptr,
        PeerLayout::Point2D const* previewPeerDeltaMm = nullptr);
    void SyncSoftKvmCalibrationSession(bool preserveActiveSession = false);
    void SendCalibrationStateSyncIfConnected(bool active, std::string const& reason);
    void HandleCalibrationStateSyncMessage(std::string_view json);
    void HandleRemoteCalibrationCursorSync(std::vector<uint8_t> const& payload);
    void HandleCalibrationCursorMovedFromEngine(int cursorX, int cursorY, bool dragging);
    void HandleCalibrationHoverChanged(std::string const& hoveredSeamId);
    void HandleCalibrationSeamDragUpdate(std::string const& seamId, double deltaMm);
    void HandleCalibrationSeamDragEnd(std::string const& seamId, double finalDeltaMm);
    void HandleCalibrationEscExit();
    void ClearCalibrationDragTopologyCache() noexcept;
    void CaptureCalibrationBaseline();
    bool IsCalibrationBaselineTopologyCurrent() const;
    void ClearCalibrationBaseline() noexcept;
    bool RestoreCalibrationEntryBaseline(
        std::optional<PeerProtocol::UnifiedWorkspaceLayout> const& entryLayout,
        bool topoCurrent,
        bool hadIntraHostOriginChanges,
        bool notifyPeer);
    void SyncRustCalibrationStart();
    void SyncRustCalibrationConfirm();
    void SyncRustCalibrationCancel(std::string const& reason);
    void CheckCalibrationIdleTimeout();
    void TouchCalibrationActivity() noexcept;
    void HandlePeerStateChanged(PeerLink::StateSnapshot const& snap);
    void HandlePeerControlMessage(PeerProtocol::PeerMessageType msgType, uint16_t streamId, std::vector<uint8_t> const& payload);
    void HandlePeerPairingSucceeded(PeerProtocol::TrustedPeerRecord const& peer);
    void HandlePeerPairingFailed(std::string const& error);
    void HandlePeerRemoteUnpaired();
    void ReconcilePeerDdcMatches();
    void CommitPhysicalTopology(PeerProtocol::PhysicalTopologyConfig next, bool broadcastToPeer = true);
    bool SaveSharedDisplayNames(PeerProtocol::PhysicalTopologyConfig const& next);
    void SyncManualDisplayToggleToPhysicalTopology(std::string const& displayKey, bool enabled);
    enum class HardwareSwitchDispatchKind
    {
        NotAttempted = 0,
        SwitchedLocally = 1,
        PendingPeerDdcRelay = 2,
        PendingLocalDdcSwitch = 3,
    };
    struct HardwareSwitchDispatchResult
    {
        HardwareSwitchDispatchKind kind{ HardwareSwitchDispatchKind::NotAttempted };
        std::string relayRequestId;
        std::string groupId;
        std::vector<std::string> localDisplayKeysForAnchor;
        bool targetIsLocal{ false };
        uint16_t requestedInputCode{ 0u };
        std::wstring displayLabel;
        std::shared_ptr<MonitorEntry> localDdcEntry;
        DdcProtocol::DdcInputPortSpec localDdcSpec{};
    };
    struct PendingLocalDdcSwitch
    {
        uint64_t token{ 0u };
        uint64_t revision{ 0u };
        std::string groupId;
        std::vector<std::string> localDisplayKeysToDisconnect;
        std::vector<std::string> localDisplayKeysForAnchor;
        bool targetIsLocal{ false };
        uint16_t requestedInputCode{ 0u };
        PeerProtocol::PhysicalTopologyConfig prevConfig;
        std::wstring displayLabel;
    };
    struct PendingDdcRelayContext
    {
        std::string requestId;
        uint64_t revision{ 0u };
        std::string groupId;
        std::vector<std::string> localDisplayKeysToDisconnect;
        std::vector<std::string> localDisplayKeysForAnchor;
        bool targetIsLocal{ false };
        uint16_t requestedInputCode{ 0u };
        PeerProtocol::PhysicalTopologyConfig prevConfig;
        std::wstring displayLabel;
        uint64_t deadlineMs{ 0u };
    };
    HardwareSwitchDispatchResult TryHardwareSwitchForPhysicalPort(
        std::vector<std::string> const& monitorEndpointKeys,
        std::string const& localDisplayKeyHint,
        std::string_view portKind,
        std::string_view portLabel,
        std::optional<std::string> const& targetHostId,
        bool isLocalInitiated,
        std::string const& groupIdHint = {});
    PhysicalTopologyActivateOutcome ReconcilePhysicalTopologyActivePorts(
        PeerProtocol::PhysicalTopologyConfig const& prevConfig,
        PeerProtocol::PhysicalTopologyConfig const& nextConfig,
        std::optional<std::string> const& forceGroupId,
        std::optional<std::string> const& targetStandaloneEndpointKey,
        bool isLocalInitiated,
        bool hardwareAlreadyAttempted = false,
        bool hardwareAlreadySwitched = false,
        bool isManualAttributionOnly = false);
    void HandleIncomingDdcRelayRequest(PeerProtocol::DdcRelayRequest const& req, bool allowRetry);
    void HandleIncomingDdcRelayAck(PeerProtocol::DdcRelayAck const& ack);
    void HandlePendingDdcRelayTimeout(std::string const& requestId);
    void RollbackPendingDdcRelay(PendingDdcRelayContext const& ctx, std::string const& errorCode);
    void HandlePendingLocalDdcSwitchComplete(uint64_t token, bool ok);

    // —— Phase 5 跨设备音频混合器内部协调 ——
    static std::string FormatPeerUdpTarget(PeerLink::StateSnapshot const& snap);
    AudioMixer::EntityVersionStamp NextAudioStamp();
    std::string LocalAudioHostId() const;
    std::string LocalAudioHostShortName() const;
    std::vector<std::string> OnlineAudioHostIds() const;
    std::vector<AudioMixer::AudioEndpointDescriptor> BuildCombinedAudioCatalog(
        std::vector<AudioMixer::OnlineDisplaySpeakerTarget>* outOnlineTargets = nullptr) const;
    void EnsureAudioMixerDefaults();
    struct ActiveMicLiveState
    {
        bool activeOnline{ false };
        bool isLocal{ false };
        bool muted{ false };
        bool hasEffectiveRoute{ false };
        bool localReceives{ false };
    };
    ActiveMicLiveState EvaluateActiveMicLiveState() const;
    void ApplyPersistedAudioAcousticOffsets();
    void ArmBluetoothMicTransitionGuardIfNeeded(std::string const& micGlobalId);
    bool IsBluetoothHeadsetOutputGuarded(std::string const& endpointGlobalId) const;
    void CaptureMonitorAudioTransferOnConfigChange(
        PeerProtocol::PhysicalTopologyConfig const& prevConfig,
        PeerProtocol::PhysicalTopologyConfig const& nextConfig);
    void ReconcilePhysicalTopologyAudio();
    void LogAudioTopologyBindingDiagnostics(
        std::vector<AudioMixer::AudioEndpointDescriptor> const& catalog,
        std::vector<AudioMixer::OnlineDisplaySpeakerTarget> const& onlineTargets,
        PhysicalTopology::ResolvedPhysicalTopology const& resolved,
        AudioMixer::PhysicalTopologyAudioProjection const& proj) const;
    void SyncAudioMixerRoutingAndHardware();
    void SendLocalAudioHelloOnlyToPeer(bool requestReply, char const* reason);
    void MaybeSelfHealMissingPeerAudioSession(std::string const& reason);
    void SendAudioSessionHandshakeToPeer();
    void SendAudioCatalogSyncToPeer(bool force = false);
    void SendAudioStateSyncToPeer();
    void SendAudioTileMutationToPeer(AudioMixer::AudioTileMutationPacket const& mut);
    void SendAudioStreamSubscriptionToPeer();
    void HandlePeerAudioControlMessage(PeerProtocol::PeerMessageType msgType, std::string_view json);
    void HandleAudioOutputDisconnected(std::string const& endpointGlobalId, bool isPersonalHeadphone);
    void HandleAudioOutputDegradedFallback(std::string const& endpointGlobalId);
    void HandleAudioHardwareVolumeChanged(std::string const& endpointGlobalId, int volume0To100, bool muted);
    void HandleAudioMicHardwareVolumeChanged(std::string const& endpointGlobalId, int volume0To100, bool muted);
    std::pair<std::string, bool> ResolveAudioHostHudIdentity(std::string const& hostId) const;
    void PresentAudioHudNow(
        std::string const& labelUtf8,
        int value0To100,
        bool muted,
        std::optional<SystemDisplay::DisplayInfo> const& targetDisplay);
    void ScheduleAudioHudTrailingFlush(uint64_t delayMs);
    bool PublishAudioMixerVolumeHudForTarget(
        std::string const& targetHostId,
        std::optional<std::string> const& directUnroutedOutputId = std::nullopt,
        bool forceImmediate = false,
        std::string const& preferredFocusedOutputId = {});
    void PublishAudioMixerVolumeHud(std::wstring const& overrideHeadline = {});
    bool SendDdcRelayToPeer(
        std::string const& pnpId,
        uint32_t serialNumber,
        std::string const& targetDisplayKey,
        uint8_t targetInputCode,
        std::string* outRequestId = nullptr);
    struct RelayPullBackCandidate
    {
        std::wstring monitorName;
        std::string pnpId;
        uint32_t serialNumber{ 0 };
        std::string peerDisplayKey;
        uint8_t localAnchoredCode{ 0 };
    };
    std::optional<RelayPullBackCandidate> FindRelayPullBackCandidate(int monitorIndex = -1) const;

    Dispatch m_dispatch;
    std::vector<std::function<void()>> m_handlers;

    std::unique_ptr<Calibration::ScreenCalibrationOverlay> m_calibrationOverlay;
    std::unique_ptr<BleManager> m_bleManager;
    std::unique_ptr<DdcMonitor::Manager> m_ddcManager;
    std::unique_ptr<PeerLink::Manager> m_peerLink;
    std::unique_ptr<ClipboardAndFileSync::Manager> m_clipSync;
    std::function<void()> m_onClipboardHistoryChanged;
    std::unique_ptr<SoftKvm::Engine> m_softKvm;
    SoftKvm::SoftKvmConfig m_softKvmConfig{};
    std::optional<double> m_systemMouseSpeedScale;
    std::string m_mouseSpeedPeerId;
    PeerProtocol::CrossMouseSpeed m_crossMouseSpeed{};
    std::optional<PeerProtocol::PeerHostTopology> m_lastSentMouseTopology;
    uint64_t m_mouseSpeedSaveDeadlineMs{};
    bool m_mouseSpeedPublishPending{};
    bool m_softKvmHotkeySuspended{ false };
    bool m_kvmEngineV3Enabled{ true };

    // —— 方案 #1 实屏校准会话状态（托盘线程真值 + 原子/叶子锁热路径镜像）——
    static constexpr uint64_t kCalibrationIdleTimeoutMs = 10ULL * 60ULL * 1000ULL;
    static constexpr uint64_t kCalibrationCursorSyncIntervalMs = 16ULL;
    static constexpr uint64_t kCalibrationCcdSuppressMs = 4000ULL;
    bool m_calibrationActive{ false };
    uint32_t m_calibrationId{ 0 };
    uint32_t m_calibrationSeq{ 0 };
    std::string m_calibrationInitiatorHostId;
    std::string m_calibrationActiveDriverHostId;
    int64_t m_calibrationTsMs{ 0 };
    bool m_calibrationHasIntraHostOriginChanges{ false };
    uint64_t m_calibrationLastActivityMs{ 0 };
    std::wstring m_calibrationInitiatorGdiDeviceName;
    std::optional<PeerProtocol::UnifiedWorkspaceLayout> m_calibrationDragBaseLayout;
    std::optional<PeerProtocol::UnifiedWorkspaceLayout> m_calibrationEntryLayout;
    std::vector<std::wstring> m_calibrationEntryDisplayKeys;
    std::optional<PeerProtocol::PeerHostTopology> m_calibrationDragCachedLocalTopo;
    std::unordered_map<std::wstring, double> m_calibrationDragCachedDpiByDevice;
    std::string m_calibrationHoveredSeamId;
    std::string m_calibrationDraggingSeamId;
    double m_calibrationDraggingDeltaMm{ 0.0 };

    std::atomic<bool> m_calibrationActiveAtomic{ false };
    std::atomic<uint32_t> m_calibrationIdAtomic{ 0 };
    std::atomic<bool> m_peerControlConnectedAtomic{ false };
    std::atomic<uint64_t> m_calibrationLastActivityMsAtomic{ 0 };
    std::atomic<uint64_t> m_lastCursorSyncSentMsAtomic{ 0 };
    mutable std::mutex m_calibrationCursorMutex;
    std::vector<Calibration::LocalDisplayCalibrationSurfaceSpec> m_calibrationLocalDisplaysCache;
    bool m_hasLastCalCursorPx{ false };
    int m_lastCalCursorX{ 0 };
    int m_lastCalCursorY{ 0 };
    bool m_lastCalCursorDragging{ false };
    PeerLayout::Point2D m_calibrationPreviewPeerDeltaMm{ 0.0, 0.0 };
    bool m_processElevated{ false };
    bool m_elevatedTaskInstalled{ false };
    PeerProtocol::PeerLinkConfig m_peerConfig{};
    PeerProtocol::PhysicalTopologyConfig m_physicalTopology{};
    uint64_t m_lastReconciledTopologyRevision{ 0 };
    std::optional<std::string> m_lastMergedTopologyGroupId;
    PeerLink::StateSnapshot m_peerState{};
    std::optional<PeerProtocol::PeerHostTopology> m_peerTopology;
    std::string m_lastPublishedPeerTopologySig;
    std::unordered_map<std::wstring, uint16_t> m_peerLearnedInputByDisplayKey;
    std::wstring m_peerRelayStatus;
    std::wstring m_diagnosticFeedback;
    uint64_t m_ddcRelayReqSeq{ 0 };
    std::unordered_map<std::string, PendingDdcRelayContext> m_pendingDdcRelays;
    uint64_t m_incomingDdcRelaySeq{ 0 };
    std::unordered_map<std::string, std::string> m_inflightIncomingDdcRelayGroupIdsByReqId;
    mutable std::unordered_map<std::string, uint64_t> m_incomingDdcHardGuardDeadlines;
    uint64_t m_confirmedSwitchedTopologyRevision{ 0 };
    std::unordered_set<std::string> m_confirmedSwitchedGroupIds;
    uint64_t m_localDdcSwitchSeq{ 0 };
    std::unordered_map<uint64_t, PendingLocalDdcSwitch> m_pendingLocalDdcSwitches;
    uint64_t m_peerBrightnessSyncToken{ 0 };
    SoftKvm::BrightnessHotkeyMatcher m_brightnessHotkeyMatcher{};
    bool m_captureVolumeKeysEnabled{ true };
    VolumeStepAccelerator m_remoteBrightnessAccelerator;
    VolumeStepAccelerator m_relayBrightnessAccelerator;
    int m_activeRemoteBrightnessForwardDir{ 0 };
    std::optional<std::pair<std::string, std::string>> m_activePeerSmartRelayTarget;
    bool m_wasPeerControlConnected{ false };
    uint64_t m_lastPeerControlSessionGen{ 0 };
    uint64_t m_displayIdentifySession{ 0 };
    uint64_t m_handoffSession{};
    uint32_t m_nextHandoffKey{};
    std::string m_handoffStatus;
    std::vector<DisplayHandoff::Panel> m_lastHardwarePanels;
    std::unordered_set<std::string> m_handoffRequests;
    std::shared_ptr<HandoffJob> m_handoff;
    std::thread m_handoffThread;
    uint64_t m_lastClipboardClockRequest{ 0 };
    uint64_t m_suppressOsLayoutCallbackUntilMs{ 0 };
    uint64_t m_suppressOsLayoutPushUntilMs{ 0 };
    DisplayConvergence::DisplayWriteGateState m_displayWriteGate{};
    DisplayConvergence::HpdReconnectBackoffTracker m_hpdDisconnectBackoff{};
    bool m_inLevelTriggeredReconcile{ false };
    bool m_deferredProjectionDuringReconcile{ false };
    bool m_pendingOsProjectionAfterConvergence{ false };
    uint64_t m_osProjectionPendingSinceMs{ 0 };
    uint64_t m_osProjectionTimerGeneration{ 0 };
    std::string m_hostId;
    std::vector<std::shared_ptr<MonitorEntry>> m_monitors;
    int m_selectedIndex{ 0 };
    bool m_initialized{ false };
    bool m_syncInputSwitch{ false };
    bool m_showPictureControls{ true };
    bool m_showDisplayCard{ true };
    static constexpr uint64_t kSoftReconnectSyntheticGraceMs = 4000;

    bool m_offHostAutoDisconnectEnabled{ true };
    bool m_reconcilingOffHost{ false };
    bool m_reconcileOffHostPending{ false };
    uint64_t m_lastSoftReconnectAtMs{ 0 };
    uint64_t m_offHostOpSeq{ 0 };
    bool m_shutdownPrepared{ false };
    bool m_systemSuspended{ false };
    uint64_t m_wakeUnplugGraceUntilMs{ 0 };
    std::unordered_map<std::string, bool> m_offHostQueryFailedByMonitorId;
    std::unordered_map<std::string, std::string> m_lastDeferredReconnectSigByMonitorId;
    mutable std::string m_lastDiagSummaryText;

    OffHostDisconnect::Coordinator m_offHostCoordinator;
    std::chrono::steady_clock::time_point m_monotonicEpoch{ std::chrono::steady_clock::now() };

    std::vector<SystemDisplay::DisplayInfo> m_displays;
    mutable std::mutex m_ddcDisplayKeyMapMutex;
    std::unordered_map<std::wstring, std::wstring> m_ddcDisplayKeyMap;
    std::vector<SystemDisplay::InactiveAvailableDisplay> m_inactiveAvailableDisplays;
    bool m_lastInactiveDisplayQueryOk{ true };
    int32_t m_lastInactiveDisplayQueryStatus{ 0 };
    SystemDisplay::DisplayIdentityMapper::Mapping m_displayMapping;
    Hotkeys::HotkeyConfig m_hotkeyConfig;
    HudPayload m_hud;
    VolumeStepAccelerator m_brightnessAccelerator;

    bool m_draggingVolume{ false };
    bool m_draggingBacklight{ false };
    bool m_draggingContrast{ false };
    VolumeStepAccelerator m_volumeAccelerator;

    // —— P1: Tier 0 内屏 WMI / 智能音频路由 / 本地接缝重映射 / 单屏软断开 / 多信任设备槽 / M2 异步提权 ——
    bool m_hasBuiltinDisplay{ false };
    std::wstring m_builtinDisplayName;
    std::wstring m_builtinDisplayKey;
    std::wstring m_builtinGdiDeviceName;
    bool m_builtinBrightnessSupported{ false };
    int m_builtinBrightness{ 100 };
    uint64_t m_builtinWriteToken{ 0 };
    std::atomic<bool> m_builtinQueryInFlight{ false };

    AudioVolumeRoutingMode m_audioRoutingMode{ AudioVolumeRoutingMode::FollowActiveOutputDevice };
    AudioOutputEndpointInfo m_activeAudioOutput{};
    std::atomic<bool> m_audioQueryInFlight{ false };

    struct VolumeHookDisplaySlot
    {
        RECT bounds{};
        bool isBuiltin{ false };
        bool supportsVolumeCapture{ false };
    };
    mutable std::mutex m_volumeHookCacheMutex;
    Hotkeys::ControlTargetMode m_hookTargetMode{ Hotkeys::ControlTargetMode::CursorScreen };
    AudioVolumeRoutingMode m_hookRoutingMode{ AudioVolumeRoutingMode::FollowActiveOutputDevice };
    AudioOutputCategory m_hookAudioCategory{ AudioOutputCategory::Unknown };
    bool m_hookNonCursorSupportsVolume{ false };
    std::vector<VolumeHookDisplaySlot> m_hookDisplaySlots;

    // 音频默认设备变更监听线程（IMMNotificationClient）
    std::thread m_audioWatcherThread;
    std::atomic<DWORD> m_audioWatcherThreadId{ 0 };
    std::atomic<bool> m_audioWatcherStopRequested{ false };

    // 本地接缝重映射引擎与低开销鼠标钩子
    mutable std::mutex m_localSeamWarpMutex;
    LocalSeamWarp::LocalSeamWarpEngine m_localSeamWarp;
    bool m_localSeamWarpEnabled{ false };
    bool m_localSeamWarpRecommended{ false };
    std::thread m_seamWarpMouseThread;
    std::atomic<DWORD> m_seamWarpMouseThreadId{ 0 };
    std::atomic<bool> m_seamWarpHookRunning{ false };
    std::atomic<bool> m_seamWarpStopRequested{ false };

    // 手动单屏物理软断开账本 & 手动对角线覆盖缓存
    std::unordered_set<std::wstring> m_manualSoftDisconnectedKeys;
    std::unordered_map<std::wstring, std::wstring> m_manualSoftDisconnectedNames;
    std::unordered_map<std::wstring, SystemDisplay::DisplayInfo> m_cachedDisplayMetaByKey;
    std::unordered_map<std::wstring, double> m_manualDiagonalInchesByKey;
    std::unordered_set<std::wstring> m_forceAlphaOverlayKeys;

    // 多信任设备历史切换槽
    std::vector<Config::TrustedPeerSlot> m_trustedPeerSlots;

    // M2: 提权计划任务异步防重入标志
    std::atomic<bool> m_elevatedTaskBusy{ false };

    // 系统输入服务（设备管理器 / PIN / UAC）与防火墙协同端口状态及异步防重入标志
    SoftKvm::InputServiceStatus m_inputServiceStatus{};
    bool m_inputServiceBusy{ false };
    bool m_firewallAllowed{ false };
    bool m_firewallBusy{ false };
    std::atomic<bool> m_permissionsProbeInFlight{ false };

    // —— Phase 5 跨设备三栏音频混合器状态（托盘守护进程驻留）——
    std::unique_ptr<AudioMixer::AudioMixerEngine> m_audioEngine;
    bool m_peerAudioSecureMediaActive{ false };
    bool m_peerAudioOpusCapable{ false };
    std::string m_calibratingAudioEndpointId;
    AudioMixer::DistributedAudioMixerState m_audioState{};
    AudioMixer::AudioCatalogSyncPacket m_localAudioCatalog{};
    std::map<std::string, AudioMixer::AudioCatalogSyncPacket> m_remoteAudioCatalogs;
    std::map<std::string, AudioMixer::AudioStreamSubscriptionPacket> m_remoteAudioSubscriptions;
    std::optional<AudioMixer::AudioSessionHelloPacket> m_pendingPeerAudioHello;
    std::map<std::string, AudioMixer::PeerAudioHelloFingerprint> m_peerAudioHelloFingerprints;
    uint64_t m_lastAudioHelloSelfHealMs{ 0 };
    std::array<uint8_t, AudioMixer::kSessionKeyBytes> m_localAudioSessionKey{};
    std::string m_localAudioSessionKeyHex;
    uint64_t m_audioLamportClock{ 1 };
    uint64_t m_audioStateEpoch{ 1 };
    uint64_t m_audioGlobalStepSeq{ 1 };
    bool m_showAudioMixerInPanel{ true };
    bool m_autoSpeakerAecEnabled{ true };
    int m_audioExpandedColumn{ 0 };
    TrayProtocol::AudioRouterViewMode m_audioViewMode{ TrayProtocol::AudioRouterViewMode::Tape };
    bool m_audioRouterExpanded{ false };
    bool m_audioMicExpanded{ true };
    std::string m_audioFocusedOutputId;
    std::string m_focusedMicGlobalId;
    std::string m_audioMicHint;
    std::atomic<uint16_t> m_remoteActiveMicLevelPermille{ 0u };
    uint16_t m_lastSentMicLevelPermille{ 0u };
    uint64_t m_lastSentMicLevelMs{ 0u };
    uint64_t m_btHeadsetMicGuardUntilMs{ 0u };
    std::map<std::string, int> m_masterDragStartVolumes;
    bool m_hasSentAudioSubscription{ false };
    bool m_lastSentWantSystemAudio{ false };
    bool m_lastSentWantActiveMic{ false };
    uint32_t m_lastSentMaxActiveHwLatencyUs{ 0u };
    std::string m_lastSentAudioCatalogSig;
    mutable AudioMixer::AudioTopoDiagDeduper m_audioTopoDiagDeduper;
    std::string m_lastTopoAudioVisibilitySig;
    std::map<std::string, AudioMixer::CoalescedRoutingCoordinator::HwVolumeRequest> m_lastRequestedHwVolumeByUid;
    AudioMixer::AudioEventDedupWindow m_audioStepDedupWindow;
    AudioMixer::AudioHudPresentThrottle m_audioHudThrottle;
    uint64_t m_audioHudTrailingToken{ 0u };
    bool m_audioHudTrailingScheduled{ false };
    std::optional<SystemDisplay::DisplayInfo> m_pendingAudioHudDisplay;
    mutable std::unordered_map<std::string, uint64_t> m_audioOutputSortRank;
    AudioMixer::MonitorAudioTransferManager m_monitorAudioTransfers;
    std::map<std::string, std::string> m_lastTopoActiveEndpointByMonitor;
    std::map<std::string, std::string> m_lastAudioGlobalIdByNormEndpointKey;
};
