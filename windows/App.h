#pragma once

#include <memory>

#include <winrt/Microsoft.UI.Dispatching.h>
#include <winrt/Microsoft.UI.Xaml.h>
#include <winrt/Microsoft.UI.Xaml.Markup.h>
#include <winrt/Microsoft.UI.Xaml.XamlTypeInfo.h>

#include "ContextMenuWindow.h"
#include "MainWindow.h"
#include "SettingsWindow.h"
#include "TransferCapsuleHud.h"
#include "TrayProtocol.h"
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
    winrt::Microsoft::UI::Xaml::XamlTypeInfo::XamlControlsXamlMetaDataProvider m_metadataProvider;
    static LRESULT CALLBACK MessageProc(HWND, UINT, WPARAM, LPARAM);
    LRESULT Request(UINT message, LPARAM value = 0);
    void PostCommand(TrayProtocol::Command cmd, int value = 0);
    void DispatchUI(UITransition::Action action);
    bool SendCopyData(ULONG_PTR dataId, void const* payload, size_t size);
    void RequestExit();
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
    std::unique_ptr<MainWindow> m_panel;
    std::unique_ptr<ContextMenuWindow> m_contextMenu;
    std::unique_ptr<SettingsWindow> m_settings;
    std::unique_ptr<VolumeHud> m_hud;
    std::unique_ptr<TransferHud::TransferCapsuleHud> m_transferCapsule;
};
