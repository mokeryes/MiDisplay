#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <winrt/Microsoft.UI.Xaml.Controls.h>

#include "TrayProtocol.h"
#include "UIBaseComponents.h"
#include "UIP3ShellModel.h"
#include "UIP3ThemeRuntime.h"
#include "UIP4DisplayLayoutModel.h"
#include "UITransition.h"

// P4a M2 Layout-01: proportional physical-mm layout canvas (WinUI Canvas).
// - Powered by UIP4DisplayLayout::LayoutCanvasEngine (local + peer displays, rotation, negative coordinates,
//   mixed DPI, empty / single-PC / cross-PC).
// - readOnly == true is used by the Control Center Home overview (Shell-06): ZERO drag, ZERO nudge, ZERO commit.
// - readOnly == false: pointer coarse drag with magnetic snap preview, de-overlap on release, keyboard fine-nudge
//   with explicit Finish / Cancel (INTERACTION.md section 10). Commit goes through callbacks.onCommit
//   (PeerApplyLayoutId = 3 / WM_COPYDATA by the host).
// WinUI 3 safety: every handler captures [this, alive = m_alive]; every event_token is revoked in the destructor
// and before rebuilding dynamic subtrees; ReleasePointerCaptures() on cancel / unplug / disable / teardown.
class UIP4LayoutCanvasView
{
public:
    struct Callbacks
    {
        // Edited full unified display list (physical mm). Host posts PeerApplyLayoutPayload via WM_COPYDATA.
        std::function<bool(TrayProtocol::PeerApplyLayoutPayload const&)> onCommit;
        // Selection changed (display key); optional.
        std::function<void(std::wstring const& displayKey)> onSelectionChanged;
        // Click on a display in readOnly mode (Home overview): navigation intent only; optional.
        std::function<void(std::wstring const& displayKey)> onActivateReadOnly;
    };

    UIP4LayoutCanvasView(
        TrayProtocol::Snapshot const& state,
        UIP3ThemeRuntime& themeRuntime,
        bool readOnly,
        double preferredHeightDip,
        Callbacks callbacks);
    ~UIP4LayoutCanvasView();

    UIP4LayoutCanvasView(UIP4LayoutCanvasView const&) = delete;
    UIP4LayoutCanvasView& operator=(UIP4LayoutCanvasView const&) = delete;

    winrt::Microsoft::UI::Xaml::Controls::StackPanel Root() const { return m_root; }

    // Re-project from m_state.unifiedDisplays. Ignored while an interactive drag / nudge session is active
    // (the user's draft is never overwritten by a snapshot); a topology change (key set changed) cancels the session.
    void SyncFromSnapshot();
    void ApplyThemeVisuals();
    // Cancel any active drag / nudge draft, release pointer capture. Safe to call at any time (idempotent).
    void CancelInteraction();
    bool IsInteracting() const;
    std::wstring SelectedDisplayKey() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_root{ nullptr };
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
};

// P4a M2 Control Center page "排列与校准": Layout-01..Layout-04 (Layout-05 is the real-screen overlay in the tray process).
class UIP4LayoutPage
{
public:
    struct Callbacks
    {
        std::function<void(UITransition::Action)> dispatchUI;
        std::function<void(TrayProtocol::Command, int)> postCommand;
        // WM_COPYDATA PeerApplyLayoutId = 3 delivery (returns false when the tray is unreachable).
        std::function<bool(TrayProtocol::PeerApplyLayoutPayload const&)> applyLayout;
        // Ask the shell to refresh toolbar (return-to-source / notices) after nav state changed.
        std::function<void()> refreshToolbar;
    };

    UIP4LayoutPage(
        TrayProtocol::Snapshot const& state,
        UIP3ThemeRuntime& themeRuntime,
        UIP3Shell::ControlCenterNavState& navState,
        Callbacks callbacks);
    ~UIP4LayoutPage();

    UIP4LayoutPage(UIP4LayoutPage const&) = delete;
    UIP4LayoutPage& operator=(UIP4LayoutPage const&) = delete;

    winrt::Microsoft::UI::Xaml::Controls::StackPanel Root() const { return m_root; }

    // Called whenever the page becomes (or stays) the visible route, and on every snapshot while visible.
    // force == true rebuilds dynamic sections; otherwise only signature-changed sections are rebuilt.
    void Present(UITransition::Summary const& summary, uint64_t revision, bool force);
    void ApplyThemeVisuals();
    // Cancel canvas drag / nudge drafts and release all pointer captures (page hidden, window hidden, display unplugged).
    void CancelTransientInteractions();
    // True while a canvas drag / keyboard-nudge draft exists (the shell uses this so Esc cancels the draft first
    // instead of hiding the Control Center).
    bool HasActiveInteraction() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_root{ nullptr };
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
};
