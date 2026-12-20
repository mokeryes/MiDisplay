#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include <winrt/Microsoft.UI.Xaml.Controls.h>

#include "TrayProtocol.h"
#include "UIP3ThemeRuntime.h"
#include "UIP4LinkKvmTransferModel.h"

// P4b M3 Control Center page "设备与连接": N01-N08, Peer-01..03, D14.
// All pure business projections & validators come from UIP4LinkKvmTransferModel.h.
// WinUI 3 safety: every callback captures [this, alive = m_alive] (ZERO bare [this]);
// manual IPv4/IPv6 Base-07 input is persistent so snapshot refreshes never clobber typing.
class UIP4PeerPage
{
public:
    struct Callbacks
    {
        std::function<void(TrayProtocol::Command, int)> postCommand;
        // Sends TrayProtocol::PeerConnectIpId = 2 (PeerConnectIpPayload) via WM_COPYDATA.
        std::function<bool(std::string const& ip, uint16_t ctrlPort)> connectPeerIp;
        // L09: Jump to Control Center Layout page while preserving Peer Return-to-Source.
        std::function<void()> openLayoutFromPeer;
        // N02: Authoritative monotonic steady_clock arrival timestamp (ms) recorded by App.
        std::function<int64_t()> getPendingTrustReceivedAtMs;
    };

    UIP4PeerPage(
        TrayProtocol::Snapshot const& state,
        UIP3ThemeRuntime& themeRuntime,
        Callbacks callbacks);
    ~UIP4PeerPage();

    UIP4PeerPage(UIP4PeerPage const&) = delete;
    UIP4PeerPage& operator=(UIP4PeerPage const&) = delete;

    winrt::Microsoft::UI::Xaml::Controls::StackPanel Root() const { return m_root; }

    void Present(bool force = false);
    void ApplyThemeVisuals();

    // Esc & page-leave confirmation guard (leaving page never approves trust requests!).
    bool HasActiveConfirmation() const;
    void CancelActiveConfirmation();

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_root{ nullptr };
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
};
