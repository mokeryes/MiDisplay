#pragma once

#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <winrt/Microsoft.UI.Dispatching.h>
#include <winrt/Microsoft.UI.Windowing.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>

#include "BleClient.h"
#include "Config.h"
#include "DdcProtocol.h"
#include "HotkeyConfig.h"
#include "LiquidGlass.h"
#include "PeerLayout.h"
#include "PeerProtocol.h"
#include "ScreenIpBinding.h"
#include "SoftKvmEngine.h"
#include "SoftKvmProtocol.h"
#include "SystemDisplay.h"
#include "TrayProtocol.h"
#include "UiTheme.h"
#include "Updater.h"

// 1:1 对标 macOS SettingsView 的无边框四页签 Liquid Glass 设置中心（780×680 DIP）。
// 页签 1「显示器与排列」：4A 融合式屏幕排列画布 + 物理屏幕拓扑 + 外接屏 5-Tier/校准/安全端口学习/脱敏报告 + 折叠小米无线添加；
// 页签 2「多机协同」：附近设备/多信任快速切换 + 有线直连提速与防火墙一键放行 + 键鼠/剪贴板/文件拖拽控制；
// 页签 3「音频输入输出」：托盘视图 3 套可视化卡片 + 托盘显示开关 + 自动回声消除 / 虚拟麦克风 / 接管键盘音量键；
// 页签 4「通用与快捷键」：开机自启 + 亮度快捷键录制 + 一键更新 + 诊断日志。
class SettingsWindow
{
public:
    SettingsWindow();
    ~SettingsWindow();

    SettingsWindow(SettingsWindow const&) = delete;
    SettingsWindow& operator=(SettingsWindow const&) = delete;

    void Show();
    void ShowOnSynergyPane();
    void ShowOnAudioPane();
    void ShowOnMonitorsPane() { SwitchPane(Pane::Monitors); Show(); }
    void ShowOnGeneralPane() { SwitchPane(Pane::General); Show(); }
    void Hide();
    void ApplySnapshot(TrayProtocol::Snapshot const& state);

    std::function<void()> OnSaved;
    std::function<bool(bool)> OnCaptureChanged;
    std::function<void(TrayProtocol::Command, int)> OnCommand;
    std::function<bool(TrayProtocol::Command, int)> OnSyncCommand;
    std::function<void(std::string const&)> OnConnectPeerIp;
    std::function<void(TrayProtocol::PeerApplyLayoutPayload const&)> OnApplyUnifiedLayout;
    std::function<void()> OnExitForUpgrade;

    bool IsVisible() const { return m_hwnd != nullptr && IsWindowVisible(m_hwnd) != FALSE; }

private:
    enum class Pane
    {
        Monitors = 0,
        Synergy = 1,
        Audio = 2,
        General = 3,
    };

    enum class SidebarSelectionKind
    {
        None = 0,
        PhysicalDisplay = 1,
        OfflineProfile = 2,
    };

    enum class AdbVisualState
    {
        Off = 0,
        Unverified = 1,
        Connecting = 2,
        Connected = 3,
        Failed = 4,
    };

    struct ScreenRuntimeState
    {
        AdbVisualState adbVisual{ AdbVisualState::Off };
        std::wstring adbMessage;
        int adbLatencyMs{ -1 };
        bool bleProvisioning{ false };
        std::wstring bleStatusMessage;
        bool bleStatusIsError{ false };
        bool bleAdvancedExpanded{ false };
        bool bleManualUnlocked{ false };
    };

    enum class UpdateStage
    {
        Idle = 0,
        Checking = 1,
        UpToDate = 2,
        Available = 3,
        Downloading = 4,
        Verifying = 5,
        Installing = 6,
        Failed = 7,
    };

    struct StatusBadgeInfo
    {
        std::wstring text{ L"未连接" };
        bool online{ false };
        bool error{ false };
    };

    // 窗口初始化、主题与顶栏
    void BuildUi();
    void ApplyTheme();
    void ApplyTitleBarTheme();
    void ConfigureWindowSize(bool center);
    void CenterOnScreen();
    void SwitchPane(Pane pane);

    // 页签 1：物理屏幕拓扑、4A 排列画布、配置同步与局域网扫描
    void ReloadMonitorsAndDisplays();
    void EnsureValidSelection();
    void StartLanScan();
    void RebuildMonitorsPane();
    void RebuildMonitorsArrangeCard();
    void RebuildLocalSeamWarpCard();
    std::wstring BuildArrangeCanvasSignature() const;
    void RebuildSidebar();
    void RebuildMonitorDetail();
    void RebuildExternalMonitorDetail(SystemDisplay::DisplayInfo const& disp);
    TrayProtocol::PhysicalDisplaySlot const* FindSnapshotPhysicalSlot(std::wstring const& stableKey) const;
    void RefreshLiveIndicatorsFromSnapshot();
    void CommitPendingEdits();
    StatusBadgeInfo ComputeStatusBadge(
        ScreenIpBinding::BindableProfile const* profilePtr,
        ScreenRuntimeState const& rt) const;
    std::wstring BuildSidebarSignature() const;

    ScreenIpBinding::BindableProfile* FindSelectedProfile();
    ScreenIpBinding::BindableProfile const* FindSelectedProfile() const;
    SystemDisplay::DisplayInfo const* FindSelectedPhysicalDisplay() const;
    ScreenIpBinding::BindableProfile& EnsureProfileForCurrentSelection();
    std::wstring CurrentSelectionRuntimeKey() const;
    std::optional<int> FindProfileIndexById(std::string const& profileId) const;
    std::optional<int> FindSnapshotMonitorIndexById(std::string const& profileId) const;
    bool IsProfileWirelessOnline(ScreenIpBinding::BindableProfile const& profile) const;
    bool IsProfileAutoSoftDisconnected(ScreenIpBinding::BindableProfile const& profile) const;
    bool SaveProfilesAndNotify();

    // IP 胶囊绑定 / 拖拽 / 解绑 / 识别
    void HandleIpDropPayload(std::wstring const& payload, std::wstring const& targetDisplayKey);
    void BindPoolIpToDisplay(std::wstring const& targetDisplayKey, std::string const& utf8Ip);
    void HandleUnbindScreenIp(std::wstring const& displayKey);
    void IdentifySelectedDisplay();
    void AddManualMonitorProfile();
    void DeleteSelectedOfflineProfile();

    // 无线 ADB 与蓝牙通道
    void ProbeAdbForKey(std::wstring const& runtimeKey, std::wstring const& rawAddress, bool saveOnValid);
    void StartBleProvisioningForCurrent();
    void ToggleBleDiscovery();
    void StopBleDiscovery();
    void RenderDiscoveredBleDevices(std::vector<BleProtocol::DiscoveredBleDevice> const& devices);
    void SaveManualBleConfigForCurrent();

    // 页签 2：多机协同（零配对码附近设备 + 多信任快速切换 + 防火墙一键放行 + 键鼠/剪贴板/文件控制）
    void RebuildSynergyPane();
    void SyncCanvasDisplaysFromSnapshot();
    void RenderUnifiedCanvas();
    void UpdateUnifiedCanvasPositionsAndSeams();
    void ApplyCanvasMagneticSnap(size_t draggedIdx, double rawXMm, double rawYMm, double& outXMm, double& outYMm) const;
    void ResolveCanvasOverlaps(size_t draggedIdx);
    void CommitUnifiedCanvasApply();
    std::wstring BuildSynergySignature() const;
    void StartKvmTriggerRecording();
    void CancelKvmTriggerRecording();
    void ResetKvmTriggerToDefault();
    void CommitKvmCustomTrigger(uint32_t modMask, uint32_t vk);

    // 页签 3：音频输入输出（方案 A，极简 Apple 风格）
    void RebuildAudioPane();
    void SyncAudioControlsFromSnapshot();

    // 页签 4：通用与快捷键
    void RebuildGeneralPane();
    void SyncGeneralControlsFromConfig();
    void RefreshHotkeyRecorderVisuals();
    void StartHotkeyRecording(Hotkeys::HotkeyAction action);
    void CancelHotkeyRecording();
    void ClearHotkeyBinding(Hotkeys::HotkeyAction action);
    bool HandleHotkeyRecordingKeyDown(winrt::Microsoft::UI::Xaml::Input::KeyRoutedEventArgs const& args);
    void ProcessRecordedKeystroke(uint32_t vk, uint32_t mods);
    void InstallRecordingKeyboardHook();
    void UninstallRecordingKeyboardHook();
    static LRESULT CALLBACK RecordingKeyboardHookProc(int code, WPARAM wParam, LPARAM lParam);

    // 软件更新与诊断日志
    void StartCheckForUpdates();
    void StartDownloadAndInstallUpdate();
    void CancelUpdateDownload();
    void RebuildUpdateStatusSection();
    void RefreshLogSizeLabel();
    void OpenLogDirectory();
    void ExportDiagnosticLog();
    void ClearDiagnosticLogs();

    // 生命周期与窗口宿主
    std::shared_ptr<std::atomic<bool>> m_alive = std::make_shared<std::atomic<bool>>(true);
    winrt::Microsoft::UI::Dispatching::DispatcherQueue m_dispatcher{ nullptr };
    winrt::Microsoft::UI::Xaml::Window m_window{ nullptr };
    winrt::Microsoft::UI::Windowing::AppWindow m_appWindow{ nullptr };
    HWND m_hwnd{ nullptr };
    UiPalette m_palette{};

    // 根骨架与顶栏
    winrt::Microsoft::UI::Xaml::Controls::Grid m_root{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Grid m_backdrop{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Grid m_dragRegion{ nullptr };
    LiquidGlass::SegmentedCapsule m_paneSegment{};
    winrt::Microsoft::UI::Xaml::Controls::Grid m_monitorsPaneHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::ScrollViewer m_synergyPaneHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_synergyStack{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::ScrollViewer m_audioPaneHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_audioStack{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::ScrollViewer m_generalPaneHost{ nullptr };
    Pane m_activePane{ Pane::Monitors };
    bool m_rebuildingUi{ false };

    // 托盘实时快照
    TrayProtocol::Snapshot m_snapshot{};
    bool m_hasSnapshot{ false };

    // 页签 1 数据与控件
    std::vector<SystemDisplay::DisplayInfo> m_physicalDisplays;
    std::vector<ScreenIpBinding::BindableProfile> m_bindableProfiles;
    std::vector<Config::MonitorProfile> m_lastSavedProfiles;
    bool m_hasSavedProfilesSnapshot{ false };
    std::wstring m_lastSidebarSig;
    std::wstring m_lastStatusBadgeText;
    bool m_lastStatusBadgeOnline{ false };
    bool m_lastStatusBadgeError{ false };
    bool m_statusBadgeInitialized{ false };
    std::vector<std::string> m_unassignedIps;
    std::unordered_set<std::string> m_explicitlyUnboundIps;
    std::unordered_map<std::wstring, ScreenRuntimeState> m_runtimeByKey;
    SidebarSelectionKind m_selectionKind{ SidebarSelectionKind::None };
    std::wstring m_selectedDisplayKey;
    std::string m_selectedOfflineProfileId;
    std::wstring m_dropTargetDisplayKey;
    std::wstring m_draggingPayload;
    bool m_lanScanning{ false };
    bool m_hasAutoScanned{ false };

    winrt::Microsoft::UI::Xaml::Controls::Grid m_monitorsCanvasCardHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Grid m_localSeamWarpCardHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Border m_localSeamWarpRecBadge{ nullptr };
    std::wstring m_lastArrangeCanvasSig;
    bool m_xiaomiWirelessAddExpanded{ false };

    winrt::Microsoft::UI::Xaml::Controls::Grid m_sidebarCardHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_detailStack{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBox m_nameField{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBox m_adbIpField{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBox m_bleDeviceIdField{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBox m_bleTokenField{ nullptr };
    LiquidGlass::InkToggle m_adbToggle{};
    LiquidGlass::InkToggle m_bleToggle{};
    LiquidGlass::InkToggle m_extForceGammaToggle{};
    LiquidGlass::InkToggle m_extForceAlphaToggle{};
    winrt::Microsoft::UI::Xaml::Controls::TextBox m_manualDiagField{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_manualDiagStatusText{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBox m_ddcPortCodeField{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBox m_ddcPortLabelField{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_ddcPortErrorText{ nullptr };
    bool m_portWizardExpanded{ false };
    std::optional<DdcProtocol::DdcInputPortSpec> m_pendingConfirmPortSpec;
    std::wstring m_pendingConfirmPortLabel;
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_diagFeedbackText{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Grid m_statusPillHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_bleScanStatusText{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_bleScanListPanel{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Grid m_bleScanButtonHost{ nullptr };

    bool m_bleScanning{ false };
    std::unique_ptr<BleManager> m_bleScanner;
    std::vector<BleProtocol::DiscoveredBleDevice> m_lastBleDevices;

    // 页签 3（音频输入输出）与页签 4（通用与快捷键）数据与控件
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_generalStack{ nullptr };
    LiquidGlass::InkToggle m_startupToggle{};
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_startupErrorText{ nullptr };
    LiquidGlass::InkToggle m_volumeKeyToggle{};
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_volumeKeyErrorText{ nullptr };

    LiquidGlass::InkToggle m_showAudioInTrayToggle{};
    std::array<winrt::Microsoft::UI::Xaml::Controls::Border, 3> m_audioSchemeCards{ nullptr, nullptr, nullptr };
    std::array<winrt::Microsoft::UI::Xaml::Controls::Border, 3> m_audioSchemeChecks{ nullptr, nullptr, nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_audioAecSubHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_audioVmicSubHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Border m_audioVmicGetBtn{ nullptr };
    TrayProtocol::AudioRouterViewMode m_selectedAudioViewMode{ TrayProtocol::AudioRouterViewMode::Tape };

    Hotkeys::HotkeyConfig m_hotkeyConfig{};
    LiquidGlass::SegmentedCapsule m_mediaTargetSegment{};
    LiquidGlass::InkToggle m_autoSpeakerAecToggle{};
    LiquidGlass::InkToggle m_localSeamWarpToggle{};
    std::optional<Hotkeys::HotkeyAction> m_recordingAction;
    std::wstring m_recordingHint;
    HHOOK m_recordingHook{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_brightnessRecordHintText{ nullptr };

    struct HotkeyRowWidgets
    {
        winrt::Microsoft::UI::Xaml::Controls::Border recordPill{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::TextBlock recordLabel{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::Border clearButton{ nullptr };
    };
    std::unordered_map<size_t, HotkeyRowWidgets> m_hotkeyRows;

    // 软件更新状态与控件
    UpdateStage m_updateStage{ UpdateStage::Idle };
    MiDisplay::Updater::ReleaseAssetInfo m_availableRelease{};
    int m_downloadPercent{ 0 };
    std::uint64_t m_downloadedBytes{ 0 };
    std::uint64_t m_downloadTotalBytes{ 0 };
    std::wstring m_updateErrorMessage;
    std::shared_ptr<std::atomic<bool>> m_updateCancelFlag;
    winrt::Microsoft::UI::Xaml::Controls::Grid m_updateCheckButtonHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_updateStatusContainer{ nullptr };

    // 诊断日志控件
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_logSizeText{ nullptr };
    LiquidGlass::InkToggle m_debugLogToggle{};
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_logNoticeText{ nullptr };

    // 双机协同控件与全屏画布交互状态 (Synergy v2)
    std::wstring m_lastSynergySig;
    bool m_manualIpExpanded{ false };
    winrt::Microsoft::UI::Xaml::Controls::TextBox m_peerManualIpField{ nullptr };
    LiquidGlass::InkToggle m_clipboardSyncToggle{};
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_defaultPasteDirText{ nullptr };
    LiquidGlass::InkToggle m_kvmEnabledToggle{};
    LiquidGlass::InkToggle m_kvmSwapCmdCtrlToggle{};
    LiquidGlass::InkToggle m_kvmFollowSwitchToggle{};
    LiquidGlass::InkToggle m_kvmInputServiceToggle{};
    bool m_recordingKvmTrigger{ false };
    uint32_t m_kvmRecordingSeenMods{ 0 };
    std::wstring m_kvmTriggerHint;

    winrt::Microsoft::UI::Xaml::Controls::Canvas m_synergyCanvas{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_canvasHeaderActions{ nullptr };
    std::vector<TrayProtocol::UnifiedDisplayItem> m_canvasDisplays;
    std::vector<winrt::Microsoft::UI::Xaml::FrameworkElement> m_canvasTileRoots;
    std::vector<winrt::Microsoft::UI::Xaml::Controls::Border> m_canvasSeamBars;
    int64_t m_canvasLoadedUpdatedAtMs{ -1 };
    bool m_canvasDirty{ false };
    double m_canvasScaleDipPerMm{ 0.20 };
    double m_canvasOriginOffsetX{ 0.0 };
    double m_canvasOriginOffsetY{ 0.0 };
    bool m_canvasDragging{ false };
    int m_canvasDragIndex{ -1 };
    double m_canvasDragStartPtrX{ 0.0 };
    double m_canvasDragStartPtrY{ 0.0 };
    double m_canvasDragStartXMm{ 0.0 };
    double m_canvasDragStartYMm{ 0.0 };
};
