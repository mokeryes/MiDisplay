#pragma once

#include <cstdint>
#include <functional>
#include <memory>

#include <winrt/Microsoft.UI.Xaml.Controls.h>

#include "TrayProtocol.h"
#include "UIP3ThemeRuntime.h"
#include "UIP4AudioSettingsModel.h"
#include "UITransition.h"

// P4c M7 System, General Settings, Permissions, Updates & Diagnostics WinUI 3 Pages:
//   - UIP4StartupPage     (Page::Startup,     System-02, S02; NO macOS Dock toggle S03)
//   - UIP4KeysPage        (Page::Keys,        System-03, S04/S05/S06; isolated from K02)
//   - UIP4PermissionsPage (Page::Permissions, System-01, G04; Windows N08 + K06 only)
//   - UIP4UpdatesPage     (Page::Updates,     System-04, S08/S09; NO macOS S10 modal)
//   - UIP4LogsPage        (Page::Logs,        System-05, S11 logs vs D27 compat report)
//
// WinUI 3 safety: ZERO bare-this captures; every callback captures [this, alive = m_alive]
// and checks if (!alive || !*alive) return; hotkey suspension and update downloads are cleaned up in dtor.

class UIP4StartupPage
{
public:
    struct Callbacks
    {
        std::function<void(TrayProtocol::Command, int)> postCommand;
    };

    UIP4StartupPage(
        TrayProtocol::Snapshot const& state,
        UIP3ThemeRuntime& themeRuntime,
        Callbacks callbacks);
    ~UIP4StartupPage();

    UIP4StartupPage(UIP4StartupPage const&) = delete;
    UIP4StartupPage& operator=(UIP4StartupPage const&) = delete;

    winrt::Microsoft::UI::Xaml::Controls::StackPanel Root() const { return m_root; }

    void Present(bool force = false);
    void ApplyThemeVisuals();

private:
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_root{ nullptr };
};

class UIP4KeysPage
{
public:
    struct Callbacks
    {
        std::function<void(TrayProtocol::Command, int)> postCommand;
        std::function<void(TrayProtocol::Command, int)> syncCommand;
        std::function<void(UITransition::Page)> openPage;
        std::function<HWND()> ownerHwndProvider;
    };

    UIP4KeysPage(
        TrayProtocol::Snapshot const& state,
        UIP3ThemeRuntime& themeRuntime,
        Callbacks callbacks);
    ~UIP4KeysPage();

    UIP4KeysPage(UIP4KeysPage const&) = delete;
    UIP4KeysPage& operator=(UIP4KeysPage const&) = delete;

    winrt::Microsoft::UI::Xaml::Controls::StackPanel Root() const { return m_root; }

    void Present(bool force = false);
    void ApplyThemeVisuals();

    // Hotkey recorder coordination with Control Center PreviewKeyDown / page leave / hide.
    bool IsRecording() const;
    bool HandlePreviewKeyDown(uint16_t vk, uint32_t softKvmModMask, bool isAutoRepeat);
    void CancelRecordingIfActive();

private:
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_root{ nullptr };
};

class UIP4PermissionsPage
{
public:
    struct Callbacks
    {
        std::function<void(TrayProtocol::Command, int)> postCommand;
        std::function<void(UITransition::Page)> openPage;
    };

    UIP4PermissionsPage(
        TrayProtocol::Snapshot const& state,
        UIP3ThemeRuntime& themeRuntime,
        Callbacks callbacks);
    ~UIP4PermissionsPage();

    UIP4PermissionsPage(UIP4PermissionsPage const&) = delete;
    UIP4PermissionsPage& operator=(UIP4PermissionsPage const&) = delete;

    winrt::Microsoft::UI::Xaml::Controls::StackPanel Root() const { return m_root; }

    void Present(bool force = false);
    void ApplyThemeVisuals();

private:
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_root{ nullptr };
};

class UIP4UpdatesPage
{
public:
    struct Callbacks
    {
        std::function<void()> onExitForUpgrade;
    };

    UIP4UpdatesPage(
        TrayProtocol::Snapshot const& state,
        UIP3ThemeRuntime& themeRuntime,
        Callbacks callbacks);
    ~UIP4UpdatesPage();

    UIP4UpdatesPage(UIP4UpdatesPage const&) = delete;
    UIP4UpdatesPage& operator=(UIP4UpdatesPage const&) = delete;

    winrt::Microsoft::UI::Xaml::Controls::StackPanel Root() const { return m_root; }

    void Present(bool force = false);
    void ApplyThemeVisuals();

private:
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_root{ nullptr };
};

class UIP4LogsPage
{
public:
    struct Callbacks
    {
        std::function<void(TrayProtocol::Command, int)> postCommand;
        std::function<void(UITransition::Page)> openPage;
        std::function<HWND()> ownerHwndProvider;
    };

    UIP4LogsPage(
        TrayProtocol::Snapshot const& state,
        UIP3ThemeRuntime& themeRuntime,
        Callbacks callbacks);
    ~UIP4LogsPage();

    UIP4LogsPage(UIP4LogsPage const&) = delete;
    UIP4LogsPage& operator=(UIP4LogsPage const&) = delete;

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
