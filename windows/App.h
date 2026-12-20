#pragma once

#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include <winrt/Microsoft.UI.Dispatching.h>
#include <winrt/Microsoft.UI.Xaml.h>
#include <winrt/Microsoft.UI.Xaml.Markup.h>
#include <winrt/Microsoft.UI.Xaml.XamlTypeInfo.h>

#include "ContextMenuWindow.h"
#include "MainWindow.h"
#include "SettingsWindow.h"
#include "TransferCapsuleHud.h"
#include "TrayProtocol.h"
#include "UIP3ContextMenu.h"
#include "UIP3ControlCenterWindow.h"
#include "UIP3QuickPanel.h"
#include "UIP3ShellModel.h"
#include "UIP3ThemeRuntime.h"
#include "UIP4LinkKvmTransferModel.h"
#include "UITransition.h"
#include "VolumeHud.h"

class App : public winrt::Microsoft::UI::Xaml::ApplicationT<App, winrt::Microsoft::UI::Xaml::Markup::IXamlMetadataProvider>
{
public:
    explicit App(HWND tray);

    winrt::Microsoft::UI::Xaml::Markup::IXamlType GetXamlType(winrt::Windows::UI::Xaml::Interop::TypeName const& type);
    winrt::Microsoft::UI::Xaml::Markup::IXamlType GetXamlType(winrt::hstring const& name);
    winrt::com_array<winrt::Microsoft::UI::Xaml::Markup::XmlnsDefinition> GetXmlnsDefinitions();

    void OnLaunched(winrt::Microsoft::UI::Xaml::LaunchActivatedEventArgs const&);

private:
    // P4c: Batches 0..7 = all 15 Control Center targets = 255u.
    static constexpr unsigned kP3InstalledBatchesMask =
        (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 4) | (1u << 5) | (1u << 6) | (1u << 7);

    winrt::Microsoft::UI::Xaml::XamlTypeInfo::XamlControlsXamlMetaDataProvider m_metadataProvider;
    static LRESULT CALLBACK MessageProc(HWND, UINT, WPARAM, LPARAM);
    LRESULT Request(UINT message, LPARAM value = 0);
    void PostCommand(TrayProtocol::Command cmd, int value = 0);
    void DispatchUI(UITransition::Action action);
    bool SendCopyData(ULONG_PTR dataId, void const* payload, size_t size);
    void RequestExit();

    bool IsP3ShellActive() const noexcept;
    void RegisterP3Presenters();
    void EnsureP3ThemeRuntime();
    void EnsureP3QuickPanel();
    void EnsureP3ContextMenu();
    void EnsureP3ControlCenter();
    UITransition::Summary ProjectCurrentSummary() const;
    std::optional<int> FindMonitorIndexForId(std::wstring const& id) const;
    bool MatchesCurrentTargetId(std::wstring const& id) const;
    bool SelectScreenById(std::wstring const& id);
    bool SendBrightnessByTargetId(std::wstring const& id, int value, bool isPreview);
    bool SendSwitchDdcInputByTargetId(std::wstring const& id, uint8_t vcpOpcode, uint16_t code, uint64_t requestId);
    bool SendPeerConnectIp(std::string const& ip, uint16_t ctrlPort);
    bool SendAudioMixerCommand(TrayProtocol::AudioMixerCommandPayload const& payload);
    bool SendThemeRequest(uint8_t action, std::string_view themeId, UITheme::AppearanceMode appearance = UITheme::AppearanceMode::System);
    bool SendThemeAck(
        uint64_t sessionId,
        uint64_t sequence,
        uint8_t ackPhase,
        bool ok,
        bool waitingSafePoint = false,
        std::string_view errorCategory = {});
    void ProcessPendingThemePhases();
    void BroadcastThemeChanged();
    bool PerformGuardedTransferAction(
        UIP4LinkKvmTransfer::TransferActionKind action,
        uint32_t slotId,
        std::wstring const& peerHostId,
        uint64_t hostGeneration);
    std::optional<TransferHud::ThemePalette> BuildTransferCapsulePalette() const;
    std::optional<UiPalette> ResolveHudThemePalette();
    void SyncOverlayThemeTokens();
    void UpdateKvmEmergencyReclaimFromSnapshot();
    void UpdatePendingTrustArrivalFromSnapshot();
    void OpenP3LayoutFromPeer();
    void PreviewBrightnessForId(std::wstring const& id, int value);
    void OpenLegacySettingsPane(UITransition::Pane pane);
    void OpenP3ControlCenterNormal();
    void OpenP3ControlCenterRoute(UITransition::Route const& route, bool fromQuickPanel);

    void EnsurePanel();
    void EnsureContextMenu();
    void EnsureSettings();
    void PrewarmResidentViews();
    void Show(TrayProtocol::View view, std::optional<UITransition::Pane> pane = std::nullopt);
    void ShowHud();
    void SyncTransferCapsule();

    HWND m_tray{};
    HWND m_endpoint{};
    bool m_updateQueued{};
    bool m_prewarmed{};
    bool m_wasPendingTrust{};
    TrayProtocol::Snapshot m_state{};
    UITransition::Policy m_policy{};
    UITransition::Presenters m_presenters;
    std::unique_ptr<UITransition::Store> m_transition;
    uint64_t m_delivery{};

    // Legacy views (100% untouched when P3 shell is inactive)
    std::unique_ptr<MainWindow> m_panel;
    std::unique_ptr<ContextMenuWindow> m_contextMenu;
    std::unique_ptr<SettingsWindow> m_settings;
    std::unique_ptr<VolumeHud> m_hud;
    std::unique_ptr<TransferHud::TransferCapsuleHud> m_transferCapsule;

    // P3 shell runtime & native views (instantiated ONLY when IsP3ShellActive() == true)
    std::unique_ptr<UIP3ThemeRuntime> m_p3ThemeRuntime;
    std::unique_ptr<UIP3QuickPanel> m_p3QuickPanel;
    std::unique_ptr<UIP3ContextMenu> m_p3ContextMenu;
    std::unique_ptr<UIP3ControlCenterWindow> m_p3ControlCenter;
    UIP3Shell::BrightnessFlowController m_p3BrightnessFlow{};
    UIP3Shell::QuickPanelSession m_p3QuickSession{};
    UIP3Shell::ControlCenterNavState m_p3NavState{};
    UIP4LinkKvmTransfer::TransferActionGuard m_transferActionGuard{};
    bool m_kvmEmergencyReclaimed{ false };
    bool m_prevKvmCrossingActive{ false };
    bool m_trackedPendingTrust{ false };
    std::string m_trackedPendingTrustHostId;
    int64_t m_pendingTrustReceivedAtMs{ 0 };
    bool m_pendingTrustRouteOnOpen{ false };
    bool m_isHistoryStep{ false };
    std::optional<UITransition::Route> m_pendingHistoryRawRoute;
    bool m_p3PreferBuiltinSelected{ false };
    std::wstring m_p3BuiltinId;
    ULONGLONG m_p3LastPreviewTick{ 0 };
    std::wstring m_p3LastPreviewId;
    int m_p3LastPreviewValue{ -1 };
    uint64_t m_lastOverlayThemeSequence{ 0 };
    bool m_overlayThemeSent{ false };
    uint64_t m_themeObserverToken{ 0 };
    std::deque<TrayProtocol::ThemePhasePayload> m_pendingThemePhases;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
};
