#pragma once

#include <functional>
#include <memory>
#include <string>

#include <winrt/Microsoft.UI.Xaml.Controls.h>

#include "TrayProtocol.h"
#include "UIP3ThemeRuntime.h"
#include "UIP4AudioSettingsModel.h"
#include "UITransition.h"

// P4c M6 Audio Routing & Mixer WinUI 3 Components and Pages:
//   - UIP4AudioDeckView   (Reusable Audio-01..Audio-06 + D14 slot for QuickPanel Audio Tab & Page::Audio)
//   - UIP4AudioRoutePage  (Control Center Page::Audio: Audio-01..Audio-06 + A15 protection readout + D14)
//   - UIP4AudioIOPage     (Control Center Page::IO: Audio-07 mic input/distribution + Audio-08 AEC/VMic/A14)
//
// All pure business projections, 4-DIP gesture state machine, dial instance keys, and
// hostId/outputEndpointId payload builders come from UIP4AudioSettingsModel.h.
// WinUI 3 safety: ZERO bare-this captures; every callback captures [this, alive = m_alive]
// and validates if (!alive || !*alive) return; every winrt::event_token is revoked on rebuild & dtor.

class UIP4AudioDeckView
{
public:
    struct Callbacks
    {
        std::function<bool(TrayProtocol::AudioMixerCommandPayload const&)> sendAudioCommand;
        std::function<void(TrayProtocol::Command, int)> postCommand;
        std::function<void(UITransition::Page)> openPage;
        std::function<void()> onLayoutChanged;
    };

    UIP4AudioDeckView(
        TrayProtocol::Snapshot const& state,
        UIP3ThemeRuntime& themeRuntime,
        std::string windowId,
        bool compactMode,
        Callbacks callbacks);
    ~UIP4AudioDeckView();

    UIP4AudioDeckView(UIP4AudioDeckView const&) = delete;
    UIP4AudioDeckView& operator=(UIP4AudioDeckView const&) = delete;

    winrt::Microsoft::UI::Xaml::Controls::StackPanel Root() const { return m_root; }

    void Present(bool force = false);
    void ApplyThemeVisuals();
    bool HasActiveInteraction() const;
    void CancelActiveInteractions();

private:
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_root{ nullptr };
};

class UIP4AudioRoutePage
{
public:
    struct Callbacks
    {
        std::function<bool(TrayProtocol::AudioMixerCommandPayload const&)> sendAudioCommand;
        std::function<void(TrayProtocol::Command, int)> postCommand;
        std::function<void(UITransition::Page)> openPage;
    };

    UIP4AudioRoutePage(
        TrayProtocol::Snapshot const& state,
        UIP3ThemeRuntime& themeRuntime,
        Callbacks callbacks);
    ~UIP4AudioRoutePage();

    UIP4AudioRoutePage(UIP4AudioRoutePage const&) = delete;
    UIP4AudioRoutePage& operator=(UIP4AudioRoutePage const&) = delete;

    winrt::Microsoft::UI::Xaml::Controls::StackPanel Root() const { return m_root; }

    void Present(bool force = false);
    void ApplyThemeVisuals();
    bool HasActiveInteraction() const;
    void CancelActiveInteractions();

private:
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_root{ nullptr };
};

class UIP4AudioIOPage
{
public:
    struct Callbacks
    {
        std::function<bool(TrayProtocol::AudioMixerCommandPayload const&)> sendAudioCommand;
        std::function<void(TrayProtocol::Command, int)> postCommand;
        std::function<bool(bool enabled)> setCaptureVolumeKeys;
        std::function<void(UITransition::Page)> openPage;
    };

    UIP4AudioIOPage(
        TrayProtocol::Snapshot const& state,
        UIP3ThemeRuntime& themeRuntime,
        Callbacks callbacks);
    ~UIP4AudioIOPage();

    UIP4AudioIOPage(UIP4AudioIOPage const&) = delete;
    UIP4AudioIOPage& operator=(UIP4AudioIOPage const&) = delete;

    winrt::Microsoft::UI::Xaml::Controls::StackPanel Root() const { return m_root; }

    void Present(bool force = false);
    void ApplyThemeVisuals();
    bool HasActiveInteraction() const;
    void CancelActiveInteractions();

private:
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_root{ nullptr };
};
