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

// P4a M1 Control Center page "显示器控制": Display-01 .. Display-11 (D01-D27, Windows-applicable subset).
// Replaces the temporary P3 brightness-only stub. All business models come from UIP4DisplayLayoutModel.h;
// this class is only the WinUI 3 view + wiring (Config registry writes happen in the UI process exactly like the
// legacy SettingsWindow Monitors pane, followed by callbacks.notifyDeviceChanged()).
// WinUI 3 safety: every handler captures [this, alive = m_alive] and checks it first; every event_token registered
// on a Window / FrameworkElement is revoked in the destructor and before rebuilding dynamic subtrees; owned
// UIBase widget handles are kept alive in member containers while rendered.
class UIP4DisplayPage
{
public:
    struct Callbacks
    {
        std::function<void(UITransition::Action)> dispatchUI;               // SelectScreen etc.
        std::function<void(std::wstring const& id, int value)> previewBrightness;
        std::function<void(TrayProtocol::Command, int)> postCommand;
        // Synchronous "device config changed" request to the tray (legacy OnSaved == Request(Command::DeviceChanged)).
        std::function<void()> notifyDeviceChanged;
        // G01: single-screen, target-ID bound trial switch (TrayProtocol::SwitchDdcInputByTargetPayload,
        // dwData = SwitchDdcInputByTargetId). NEVER routed through Command::SwitchDdcInput / SelectMonitor index.
        std::function<bool(std::wstring const& targetId, uint8_t vcpOpcode, uint16_t code, uint64_t requestId)> switchDdcInputByTarget;
        // Route to Control Center Layout page (cross-links such as "排列与校准").
        std::function<void()> openLayoutPage;
        // Ask the shell to refresh toolbar / missing-target notice after nav state changed.
        std::function<void()> refreshToolbar;
    };

    UIP4DisplayPage(
        TrayProtocol::Snapshot const& state,
        UIP3ThemeRuntime& themeRuntime,
        UIP3Shell::ControlCenterNavState& navState,
        UIP3Shell::BrightnessFlowController& brightnessFlow,
        Callbacks callbacks);
    ~UIP4DisplayPage();

    UIP4DisplayPage(UIP4DisplayPage const&) = delete;
    UIP4DisplayPage& operator=(UIP4DisplayPage const&) = delete;

    winrt::Microsoft::UI::Xaml::Controls::StackPanel Root() const { return m_root; }

    // Called whenever the page becomes (or stays) the visible route, and on every snapshot while visible.
    // dragInterrupted == true => the shared BrightnessFlowController aborted a drag because of hotplug / retarget.
    void Present(UITransition::Summary const& summary, uint64_t revision, bool force, bool dragInterrupted = false);
    void ApplyThemeVisuals();
    // Cancel brightness / contrast / volume drags, abort any safe-port-learning session with ZERO hardware commands
    // (Cancel = 0 commands), release pointer captures. Idempotent; called on hide / unplug / teardown.
    void CancelTransientInteractions();
    // True while a slider drag or a safe-port-learning session is in flight (Esc cancels these first).
    bool HasActiveInteraction() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_root{ nullptr };
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
};
