#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include <winrt/Microsoft.UI.Xaml.Controls.h>

#include "TrayProtocol.h"
#include "UIP3ThemeRuntime.h"
#include "UIP4LinkKvmTransferModel.h"

// P4b M4 Control Center page "键鼠共享": K01-K08, Peer-04..06.
// All pure business projections & hotkey validation come from UIP4LinkKvmTransferModel.h.
// WinUI 3 safety: every callback captures [this, alive = m_alive] (ZERO bare [this]);
// hotkey suspension (SetHotkeysSuspended) is balanced across start / cancel / page-leave / dtor.
class UIP4KvmPage
{
public:
    struct Callbacks
    {
        std::function<void(TrayProtocol::Command, int)> postCommand;
        std::function<bool()> getKvmEmergencyReclaimed;
    };

    UIP4KvmPage(
        TrayProtocol::Snapshot const& state,
        UIP3ThemeRuntime& themeRuntime,
        Callbacks callbacks);
    ~UIP4KvmPage();

    UIP4KvmPage(UIP4KvmPage const&) = delete;
    UIP4KvmPage& operator=(UIP4KvmPage const&) = delete;

    winrt::Microsoft::UI::Xaml::Controls::StackPanel Root() const { return m_root; }

    void Present(bool force = false);
    void ApplyThemeVisuals();

    // Hotkey recorder coordination with Control Center PreviewKeyDown & EmergencyReclaimGuard.
    bool IsRecordingHotkey() const;
    bool HandleRecorderKeyDown(uint16_t vk, uint32_t modMask, bool isAutoRepeat);
    void CancelRecording();
    void MarkEmergencyReclaimed();

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_root{ nullptr };
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
};
