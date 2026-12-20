#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <winrt/Microsoft.UI.Windowing.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>

#include "TrayProtocol.h"
#include "UIBaseComponents.h"
#include "UIP3ShellModel.h"
#include "UIP3ThemeRuntime.h"
#include "UIP4AudioPage.h"
#include "UIP4ClipFilesPage.h"
#include "UIP4DisplayPage.h"
#include "UIP4KvmPage.h"
#include "UIP4LayoutPage.h"
#include "UIP4LinkKvmTransferModel.h"
#include "UIP4PeerPage.h"
#include "UIP4SystemSettingsPages.h"
#include "UITransition.h"

// P3 Shell-05 / Shell-06 / Shell-07 + P4a M1 Display page (Display-01..11) + M2 Layout page (Layout-01..04).
// Single reused resizable WinUI 3 Window behind UITransition::Policy.
class UIP3ControlCenterWindow
{
public:
    struct Callbacks
    {
        std::function<void(UITransition::Action)> dispatchUI;
        std::function<void(std::wstring const& id, int value)> previewBrightness;
        std::function<void(TrayProtocol::Command, int)> postCommand;
        std::function<void(TrayProtocol::Command, int)> syncCommand;
        std::function<void()> returnToQuickPanel;
        // P4a: device config saved by the Display page (legacy OnSaved == Request(Command::DeviceChanged)).
        std::function<void()> notifyDeviceChanged;
        // P4a G01: single-screen target-ID bound trial switch (SwitchDdcInputByTargetPayload).
        std::function<bool(std::wstring const& targetId, uint8_t vcpOpcode, uint16_t code, uint64_t requestId)> switchDdcInputByTarget;
        // P4a: PeerApplyLayoutId = 3 WM_COPYDATA delivery.
        std::function<bool(TrayProtocol::PeerApplyLayoutPayload const&)> applyLayout;
        // P4a L09: jump from the Peer / Synergy context to Layout preserving Return-to-Source.
        std::function<void()> openLayoutFromPeer;
        // P4b M3: PeerConnectIpId = 2 WM_COPYDATA delivery.
        std::function<bool(std::string const& ip, uint16_t ctrlPort)> connectPeerIp;
        // P4b M5: TransferActionGuard-protected per-task transfer actions.
        UIP4TransferActionBridge transferBridge;
        std::function<bool()> getKvmEmergencyReclaimed;
        std::function<int64_t()> getPendingTrustReceivedAtMs;
        // P4c M6/M7: Audio mixer IPC, synchronous volume key capture, and silent upgrade exit hook.
        std::function<bool(TrayProtocol::AudioMixerCommandPayload const&)> sendAudioCommand;
        std::function<bool(bool enabled)> setCaptureVolumeKeys;
        std::function<void()> onExitForUpgrade;
        std::function<bool(UITransition::Page)> isPageMigrated;
        std::function<bool()> canGoBack;
        std::function<bool()> canGoForward;
        // P5 Shell-07: live theme switching IPC requests routed to TrayHost (UI never writes registry)
        std::function<bool(std::string const& themeId, UITheme::AppearanceMode mode)> requestThemeApply;
        std::function<bool()> requestThemeRestoreDefault;
        std::function<bool()> requestThemeCancelPending;
    };

    UIP3ControlCenterWindow(
        TrayProtocol::Snapshot const& state,
        UIP3ThemeRuntime& themeRuntime,
        UIP3Shell::ControlCenterNavState& navState,
        UIP3Shell::BrightnessFlowController& brightnessFlow,
        Callbacks callbacks);
    ~UIP3ControlCenterWindow();

    UIP3ControlCenterWindow(UIP3ControlCenterWindow const&) = delete;
    UIP3ControlCenterWindow& operator=(UIP3ControlCenterWindow const&) = delete;

    void PresentRoute(
        UITransition::Route const& route,
        UITransition::Summary const& summary,
        uint64_t revision,
        bool stealFocus = true);
    void ApplyState(UITransition::Summary const& summary, uint64_t revision, bool dragInterrupted = false);
    void RefreshThemeFromRuntime();
    void RefreshToolbar();
    void Show();
    void Hide();
    bool IsVisible() const;

private:
    void BuildUi();
    void ApplyThemeVisuals();
    void ApplyTitleBarTheme();
    void ConfigureWindowSize(bool center);
    void CenterOnScreen();

    void RebuildSidebar(bool force = false);
    void UpdateToolbarAndNotices();
    void SwitchVisiblePage(UITransition::Page page, bool forceRebuild = false, bool dragInterrupted = false);
    void RebuildHomePage();
    void RebuildThemePage();
    void AnnounceThemeIfUpdated();
    winrt::Microsoft::UI::Xaml::Controls::Border BuildThemeSwatchPreview(UITheme::ThemeSnapshot const& cardSnap);
    void CancelActiveInteractions();
    bool HasActiveInteraction() const;

    std::wstring BuildHomeSignature() const;
    std::wstring BuildThemeSignature() const;

    TrayProtocol::Snapshot const& m_state;
    UIP3ThemeRuntime& m_themeRuntime;
    UIP3Shell::ControlCenterNavState& m_navState;
    UIP3Shell::BrightnessFlowController& m_brightnessFlow;
    Callbacks m_callbacks;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);

    UITransition::Summary m_summary{};
    uint64_t m_revision{ 0 };
    bool m_hasCenteredOnce{ false };
    UITransition::Page m_lastVisiblePage{ UITransition::Page::Home };

    winrt::Microsoft::UI::Xaml::Window m_window{ nullptr };
    winrt::Microsoft::UI::Windowing::AppWindow m_appWindow{ nullptr };
    winrt::event_token m_closingToken{};
    winrt::event_token m_actualThemeChangedToken{};
    winrt::event_token m_loadedToken{};
    winrt::event_token m_previewKeyDownToken{};
    HWND m_hwnd{ nullptr };

    // Root chrome
    winrt::Microsoft::UI::Xaml::Controls::ScrollViewer m_contentScroll{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Grid m_root{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Grid m_airBackdrop{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Grid m_dragRegion{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_windowTitleText{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_pageTitle{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Border m_toolbarDivider{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Border m_sidebarDivider{ nullptr };

    // Shell-05 Toolbar buttons
    std::unique_ptr<UIBase::Base02Button> m_backBtn;
    std::unique_ptr<UIBase::Base02Button> m_forwardBtn;
    std::unique_ptr<UIBase::Base02Button> m_returnSourceBtn;
    std::unique_ptr<UIBase::Base02Button> m_refreshBtn;

    // Left sidebar & right content area
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_sidebarStack{ nullptr };
    std::vector<UIBase::Base02Button> m_sidebarButtons;
    winrt::Microsoft::UI::Xaml::Controls::Border m_missingTargetNoticeHost{ nullptr };
    std::optional<UIBase::Base10InlineNotice> m_missingTargetNotice;
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_homePageHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_displayPageHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_layoutPageHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_peerPageHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_kvmPageHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_clipPageHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_filesPageHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_audioPageHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_ioPageHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_themePageHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_startupPageHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_keysPageHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_permissionsPageHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_updatesPageHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_logsPageHost{ nullptr };

    // Owned widget handles for dynamically rebuilt Home & Theme pages (keeps weak_ptr handlers alive)
    std::vector<UIBase::Base01Group> m_homeGroups;
    std::vector<UIBase::Base03SettingsRow> m_homeRows;
    std::vector<UIBase::Base09StatusReadout> m_homeReadouts;
    std::vector<UIBase::Base10InlineNotice> m_homeNotices;
    std::vector<UIBase::Base11ProgressIndicator> m_homeProgress;
    std::vector<UIBase::Base02Button> m_homeButtons;
    winrt::Microsoft::UI::Xaml::Controls::Border m_homeCanvasSlot{ nullptr };

    std::vector<UIBase::Base01Group> m_themeGroups;
    std::vector<UIBase::Base03SettingsRow> m_themeRows;
    std::vector<UIBase::Base04ToggleControl> m_themeToggles;
    std::vector<UIBase::Base09StatusReadout> m_themeReadouts;
    std::vector<UIBase::Base10InlineNotice> m_themeNotices;
    std::vector<UIBase::Base02Button> m_themeButtons;
    std::vector<UIBase::Base05OptionGroup> m_themeOptionGroups;
    std::vector<UIBase::Base06RangeSliderControl> m_themePreviewSliders;
    std::vector<UIBase::Base11ProgressIndicator> m_themePreviewProgress;
    uint64_t m_lastAnnouncedThemeSeq{ 0 };
    bool m_previewSampleToggleVal{ true };
    double m_previewSampleSliderVal{ 64.0 };
    std::wstring m_previewSampleStatusText{ L"示例按钮待点击" };

    // P4a + P4b + P4c native pages (own their persistent widgets; kept alive across snapshots)
    std::unique_ptr<UIP4DisplayPage> m_displayPage;
    std::unique_ptr<UIP4LayoutPage> m_layoutPage;
    std::unique_ptr<UIP4PeerPage> m_peerPage;
    std::unique_ptr<UIP4KvmPage> m_kvmPage;
    std::unique_ptr<UIP4ClipboardPage> m_clipPage;
    std::unique_ptr<UIP4FilesPage> m_filesPage;
    std::unique_ptr<UIP4AudioRoutePage> m_audioPage;
    std::unique_ptr<UIP4AudioIOPage> m_ioPage;
    std::unique_ptr<UIP4StartupPage> m_startupPage;
    std::unique_ptr<UIP4KeysPage> m_keysPage;
    std::unique_ptr<UIP4PermissionsPage> m_permissionsPage;
    std::unique_ptr<UIP4UpdatesPage> m_updatesPage;
    std::unique_ptr<UIP4LogsPage> m_logsPage;
    UIP4LinkKvmTransfer::EmergencyReclaimGuard m_emergencyReclaimGuard{};

    // Shell-06 Home overview: strictly read-only Layout-01 canvas (ZERO drag / nudge / commit)
    std::unique_ptr<UIP4LayoutCanvasView> m_homeCanvas;

    std::wstring m_lastSidebarSig;
    std::wstring m_lastMissingNoticeSig;
    std::wstring m_lastHomeSig;
    std::wstring m_lastThemePageSig;
    uint64_t m_lastThemeSequence{ 0 };
};
