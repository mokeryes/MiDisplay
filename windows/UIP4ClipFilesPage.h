#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include <winrt/Microsoft.UI.Xaml.Controls.h>

#include "TrayProtocol.h"
#include "UIP3ThemeRuntime.h"
#include "UIP4LinkKvmTransferModel.h"
#include "UITransition.h"

// P4b M5 Control Center pages:
//   - UIP4ClipboardPage (Page::Clip): C01-C04, File-01, File-02
//   - UIP4FilesPage     (Page::Files): F01-F07, File-01..06
// All pure business projections & anti-crosstalk guards come from UIP4LinkKvmTransferModel.h.
// WinUI 3 safety: every callback captures [this, alive = m_alive] (ZERO bare [this]).

struct UIP4TransferActionBridge
{
    // Returns current TransferActionGuard hostGeneration so projected tasks carry authoritative generation.
    std::function<uint64_t()> getHostGeneration;
    // Executes Pause / Resume / Cancel / RevealResult / Dismiss ONLY after TransferActionGuard::Validate succeeds.
    // Returns true if allowed & dispatched, false if rejected (host switched / slot reused / phase invalid).
    std::function<bool(
        UIP4LinkKvmTransfer::TransferActionKind action,
        uint32_t slotId,
        std::wstring const& peerHostId,
        uint64_t hostGeneration)> performTransferAction;
};

class UIP4ClipboardPage
{
public:
    struct Callbacks
    {
        std::function<void(TrayProtocol::Command, int)> postCommand;
        std::function<void(UITransition::Page)> openPage;
    };

    UIP4ClipboardPage(
        TrayProtocol::Snapshot const& state,
        UIP3ThemeRuntime& themeRuntime,
        Callbacks callbacks);
    ~UIP4ClipboardPage();

    UIP4ClipboardPage(UIP4ClipboardPage const&) = delete;
    UIP4ClipboardPage& operator=(UIP4ClipboardPage const&) = delete;

    winrt::Microsoft::UI::Xaml::Controls::StackPanel Root() const { return m_root; }

    void Present(bool force = false);
    void ApplyThemeVisuals();

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_root{ nullptr };
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
};

class UIP4FilesPage
{
public:
    struct Callbacks
    {
        std::function<void(TrayProtocol::Command, int)> postCommand;
        std::function<void(UITransition::Page)> openPage;
        std::function<HWND()> ownerHwndProvider;
        UIP4TransferActionBridge transferBridge;
    };

    UIP4FilesPage(
        TrayProtocol::Snapshot const& state,
        UIP3ThemeRuntime& themeRuntime,
        Callbacks callbacks);
    ~UIP4FilesPage();

    UIP4FilesPage(UIP4FilesPage const&) = delete;
    UIP4FilesPage& operator=(UIP4FilesPage const&) = delete;

    winrt::Microsoft::UI::Xaml::Controls::StackPanel Root() const { return m_root; }

    void Present(bool force = false);
    void ApplyThemeVisuals();

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_root{ nullptr };
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
};
