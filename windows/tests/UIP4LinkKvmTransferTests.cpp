// Pure C++20 cross-platform test suite for Windows UI Refactor P4b Core:
// - Batch 63 gating (M0..M5 enabled by default under MIDISPLAY_UI_NEW=1; Batches 6..7 blocked)
// - M3 Link & Shared Displays (N01-N08, Peer-01..03, D14 multi-node & activeAgentSession)
// - M4 Cross-Screen KVM & Emergency Reclaim (K01-K08, Base-08, 8-state input service, 3xEsc/800ms)
// - M5 Clipboard Sync & File Transfer (C01-C04, F01-F08, TransferActionGuard anti-crosstalk)
//
// ZERO <windows.h>, ZERO WinRT, ZERO wcscpy_s.
// Compiles & passes under:
//   clang++ -std=c++20 -Wall -Wextra -Werror -I windows windows/tests/UIP4LinkKvmTransferTests.cpp

#include "UIStagedPolicy.h"
#include "TransferCapsuleHud.h"
#include "UIP3ShellModel.h"
#include "UIP4LinkKvmTransferModel.h"

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace
{
    int g_checks = 0;

    void Require(bool cond, int line, char const* expr)
    {
        ++g_checks;
        if (!cond)
        {
            std::cerr << "FAIL at line " << line << ": " << expr << "\n";
            std::abort();
        }
    }

#define REQUIRE(...) Require(static_cast<bool>(__VA_ARGS__), __LINE__, #__VA_ARGS__)

    template <size_t N>
    void CopyWide(wchar_t (&dst)[N], std::wstring_view src)
    {
        std::fill(std::begin(dst), std::end(dst), L'\0');
        size_t const len = (std::min)(N - 1, src.size());
        for (size_t i = 0; i < len; ++i) dst[i] = src[i];
        dst[len] = L'\0';
    }

    template <size_t N>
    void CopyAscii(char (&dst)[N], std::string_view src)
    {
        std::fill(std::begin(dst), std::end(dst), '\0');
        size_t const len = (std::min)(N - 1, src.size());
        for (size_t i = 0; i < len; ++i) dst[i] = src[i];
        dst[len] = '\0';
    }

    // =========================================================================
    // 1. Batch 63 Policy & ControlCenterNavState Migration Gate
    // =========================================================================
    void TestBatch63Gating()
    {
        using namespace UITransition;
        using Nav = UIP3Shell::ControlCenterNavState;

        static_assert(!UIP4LinkKvmTransfer::kSupportsMacLocalNetworkSettings);

        auto uiNew = StagedPolicy::Parse(L"", L"", L"", L"", L"1");
        REQUIRE(uiNew.enabled && uiNew.batches == 255u && !uiNew.candidate);

        auto killed = StagedPolicy::Parse(L"1", L"1", L"255", L"1", L"1");
        REQUIRE(!killed.enabled && killed.batches == 0u);
        REQUIRE(!Nav::IsMigrated(Page::Peer, killed, 255u));
        REQUIRE(!Nav::IsMigrated(Page::Kvm, killed, 255u));
        REQUIRE(!Nav::IsMigrated(Page::Clip, killed, 255u));
        REQUIRE(!Nav::IsMigrated(Page::Files, killed, 255u));

        // Batches 0..5 permitted by default under MIDISPLAY_UI_NEW=1
        for (Page p : {Page::Home, Page::Theme, Page::Display, Page::Layout,
                       Page::Peer, Page::Kvm, Page::Clip, Page::Files})
        {
            REQUIRE(Nav::IsMigrated(p, uiNew, 63u));
        }

        // Batches 6..7 migrated with mask=255 & installed=255; explicit mask=63 falls back cleanly
        auto full = StagedPolicy::Parse(L"", L"", L"255", L"1", L"1");
        auto mask63 = StagedPolicy::Parse(L"", L"", L"63", L"", L"1");
        for (Page p : {Page::Audio, Page::IO, Page::Startup, Page::Keys,
                       Page::Permissions, Page::Updates, Page::Logs})
        {
            REQUIRE(Nav::IsMigrated(p, full, 255u));
            REQUIRE(!Nav::IsMigrated(p, mask63, 255u));
        }

        // Bitwise overrides & single-batch downgrade
        auto p4a = StagedPolicy::Parse(L"", L"", L"7", L"", L"1");
        REQUIRE(Nav::IsMigrated(Page::Layout, p4a, 63u));
        REQUIRE(!Nav::IsMigrated(Page::Peer, p4a, 63u));
        REQUIRE(!Nav::IsMigrated(Page::Kvm, p4a, 63u));
        REQUIRE(!Nav::IsMigrated(Page::Clip, p4a, 63u));

        auto m3Only = StagedPolicy::Parse(L"", L"", L"11", L"", L"1");
        REQUIRE(Nav::IsMigrated(Page::Peer, m3Only, 63u));
        REQUIRE(!Nav::IsMigrated(Page::Layout, m3Only, 63u));
        REQUIRE(!Nav::IsMigrated(Page::Kvm, m3Only, 63u));
        REQUIRE(!Nav::IsMigrated(Page::Files, m3Only, 63u));

        auto throughM4 = StagedPolicy::Parse(L"", L"", L"31", L"", L"1");
        REQUIRE(Nav::IsMigrated(Page::Peer, throughM4, 63u));
        REQUIRE(Nav::IsMigrated(Page::Kvm, throughM4, 63u));
        REQUIRE(!Nav::IsMigrated(Page::Clip, throughM4, 63u));
        REQUIRE(!Nav::IsMigrated(Page::Files, throughM4, 63u));

        auto m3AndM5 = StagedPolicy::Parse(L"", L"", L"43", L"", L"1");
        REQUIRE(Nav::IsMigrated(Page::Peer, m3AndM5, 63u));
        REQUIRE(!Nav::IsMigrated(Page::Kvm, m3AndM5, 63u));
        REQUIRE(Nav::IsMigrated(Page::Clip, m3AndM5, 63u));
        REQUIRE(Nav::IsMigrated(Page::Files, m3AndM5, 63u));

        // Missing installed handler falls back safely
        REQUIRE(!Nav::IsMigrated(Page::Peer, uiNew, 7u));
        REQUIRE(!Nav::IsMigrated(Page::Kvm, uiNew, 15u));
        REQUIRE(!Nav::IsMigrated(Page::Clip, uiNew, 31u));
        REQUIRE(!Nav::IsMigrated(Page::Files, uiNew, 31u));
    }

    // =========================================================================
    // 2. M3 PeerDirectoryModel & D14 Multi-Node / ActiveAgentSession
    // =========================================================================
    void TestM3PeerDirectoryAndD14()
    {
        using namespace UIP4LinkKvmTransfer;

        auto snap = std::make_unique<TrayProtocol::Snapshot>();
        snap->peerStatus = TrayProtocol::PeerLinkStatus::Connected;
        snap->peerPaired = true;
        snap->peerControlConnected = true;
        snap->peerIsWired = false;
        snap->peerLocalTransport = TrayProtocol::PeerTransportKind::Wired;
        snap->peerRemoteTransport = TrayProtocol::PeerTransportKind::Wifi;
        snap->peerRttMs = 24;
        snap->kvmPollingRateHz = 250;
        CopyAscii(snap->peerLocalHostId, "win-local");
        CopyWide(snap->peerLocalHostName, L"DeskWin");
        CopyAscii(snap->peerHostId, "mac-studio");
        CopyWide(snap->peerHostName, L"Mac Studio");
        CopyAscii(snap->peerOs, "macOS");
        CopyAscii(snap->peerActiveIp, "192.168.10.20");

        // Trusted slots include active peer ("mac-studio") -> MUST be filtered out!
        snap->trustedPeerCount = 3;
        CopyAscii(snap->trustedPeers[0].hostId, "mac-studio");
        CopyWide(snap->trustedPeers[0].hostName, L"Mac Studio");
        snap->trustedPeers[0].isActive = true;
        CopyAscii(snap->trustedPeers[1].hostId, "win-laptop");
        CopyWide(snap->trustedPeers[1].hostName, L"Work Laptop");
        CopyAscii(snap->trustedPeers[1].os, "Windows");
        CopyAscii(snap->trustedPeers[1].lastIp, "192.168.10.35");
        CopyAscii(snap->trustedPeers[2].hostId, "mac-air");
        CopyWide(snap->trustedPeers[2].hostName, L"MacBook Air");
        CopyAscii(snap->trustedPeers[2].os, "macOS");
        CopyAscii(snap->trustedPeers[2].lastIp, "192.168.10.42");

        // Discovered hosts include stale beacon for active peer + 1 new host
        snap->peerDiscoveredCount = 2;
        CopyAscii(snap->peerDiscovered[0].hostId, "mac-studio");
        CopyWide(snap->peerDiscovered[0].hostName, L"Mac Studio");
        CopyAscii(snap->peerDiscovered[0].ip, "192.168.10.20");
        CopyAscii(snap->peerDiscovered[1].hostId, "win-mini");
        CopyWide(snap->peerDiscovered[1].hostName, L"Mini PC");
        CopyAscii(snap->peerDiscovered[1].os, "Windows");
        CopyAscii(snap->peerDiscovered[1].ip, "192.168.10.88");
        snap->peerDiscovered[1].isWiredHint = true;
        snap->peerDiscovered[1].rttMs = 2;

        // Without active agent session -> strictly std::nullopt
        auto dir = ProjectPeerDirectory(*snap);
        REQUIRE(dir.peers.size() == 4); // 1 active + 2 trusted history + 1 discovered
        REQUIRE(dir.ActivePeer() != nullptr);
        REQUIRE(dir.ActivePeer()->hostId == L"mac-studio");
        REQUIRE(dir.ActivePeer()->state == PeerNodeState::Connected);
        REQUIRE(dir.ActivePeer()->rttMs == 24);
        REQUIRE(dir.ActivePeer()->mousePollingRateHz == 250);
        REQUIRE(dir.ActivePeer()->isHighLatencyWarning); // RTT >= 20 & mixed transport
        REQUIRE(!dir.ActivePeer()->isWired);
        REQUIRE(!dir.ActivePeer()->activeAgentSession.has_value());

        auto history = dir.TrustedHistoryPeers();
        REQUIRE(history.size() == 2);
        REQUIRE(history[0].hostId == L"win-laptop" && history[0].trustedSlotIndex == 1);
        REQUIRE(history[1].hostId == L"mac-air" && history[1].trustedSlotIndex == 2);

        auto discovered = dir.DiscoveredPeers();
        REQUIRE(discovered.size() == 1);
        REQUIRE(discovered[0].hostId == L"win-mini" && discovered[0].discoveredIndex == 1 && discovered[0].isWired);

        // With D14 active agent session -> projected on active peer
        ActiveAgentSessionSlot agent{L"sess-42", L"Codex", L"Running"};
        auto dirWithAgent = ProjectPeerDirectory(*snap, agent);
        REQUIRE(dirWithAgent.ActivePeer()->activeAgentSession.has_value());
        REQUIRE(dirWithAgent.ActivePeer()->activeAgentSession->sessionId == L"sess-42");

        // Reconnecting vs Connecting vs Offline states
        snap->peerControlConnected = false;
        snap->peerStatus = TrayProtocol::PeerLinkStatus::Connecting;
        snap->peerPaired = true;
        snap->kvmPollingRateHz = 0;
        auto reconnecting = ProjectPeerDirectory(*snap);
        REQUIRE(reconnecting.ActivePeer()->state == PeerNodeState::Reconnecting);
        REQUIRE(!reconnecting.ActivePeer()->mousePollingRateHz.has_value());

        snap->peerPaired = false;
        auto connecting = ProjectPeerDirectory(*snap);
        REQUIRE(connecting.ActivePeer()->state == PeerNodeState::Connecting);

        snap->peerStatus = TrayProtocol::PeerLinkStatus::Disconnected;
        auto offline = ProjectPeerDirectory(*snap);
        REQUIRE(offline.ActivePeer()->state == PeerNodeState::Offline);
    }

    // =========================================================================
    // 3. N01 ManualConnectValidator & N02 PendingTrustRequestModel
    // =========================================================================
    void TestM3ManualConnectAndTrust()
    {
        using namespace UIP4LinkKvmTransfer;

        // Valid IPv4 (with and without port)
        auto v4 = ManualConnectValidator::Validate(L"192.168.1.10");
        REQUIRE(v4.isValid && !v4.isIpv6 && v4.normalizedHost == L"192.168.1.10" && v4.port == 49528u);

        auto v4Port = ManualConnectValidator::Validate(L"  10.0.0.5:50000  ");
        REQUIRE(v4Port.isValid && !v4Port.isIpv6 && v4Port.normalizedHost == L"10.0.0.5" && v4Port.port == 50000u);

        // Valid IPv6 (bare, %scope, bracketed, bracketed with port, embedded IPv4)
        auto v6Bare = ManualConnectValidator::Validate(L"fe80::1");
        REQUIRE(v6Bare.isValid && v6Bare.isIpv6 && v6Bare.normalizedHost == L"fe80::1" && v6Bare.scopeId.empty() && v6Bare.port == 49528u);

        auto v6Scope = ManualConnectValidator::Validate(L"fe80::1%eth0");
        REQUIRE(v6Scope.isValid && v6Scope.isIpv6 && v6Scope.normalizedHost == L"fe80::1" && v6Scope.scopeId == L"eth0");

        auto v6Bracket = ManualConnectValidator::Validate(L"[fe80::a1b2%12]:49599");
        REQUIRE(v6Bracket.isValid && v6Bracket.isIpv6 && v6Bracket.normalizedHost == L"fe80::a1b2" &&
                v6Bracket.scopeId == L"12" && v6Bracket.port == 49599u);

        auto v6Loop = ManualConnectValidator::Validate(L"[::1]");
        REQUIRE(v6Loop.isValid && v6Loop.isIpv6 && v6Loop.normalizedHost == L"::1" && v6Loop.port == 49528u);

        auto v6Mapped = ManualConnectValidator::Validate(L"::ffff:192.0.2.1");
        REQUIRE(v6Mapped.isValid && v6Mapped.isIpv6);

        // Rejected invalid inputs
        for (std::wstring_view bad : {
                 L"", L"   ", L"192.168.1", L"192.168.1.256", L"01.2.3.4",
                 L"192.168.1.1:0", L"192.168.1.1:70000", L"192.168.1.1:abc", L"192.168.1.1:",
                 L"[fe80::1", L"[fe80::1]extra", L"[fe80::1]:0", L"fe80::1%", L"fe80::1%a%b",
                 L"2001::db8::1", L"12345::1", L"1.2.3.4.5", L"192.168.1.1 80"})
        {
            REQUIRE(!ManualConnectValidator::Validate(bad).isValid);
        }

        // Draft explicit commit semantics
        ManualConnectValidator validator;
        validator.SetDraft(L"192.168.1.50");
        REQUIRE(!validator.LastCommitted().has_value());
        auto committed = validator.Commit();
        REQUIRE(committed.has_value() && committed->normalizedHost == L"192.168.1.50");

        validator.SetDraft(L"bad-address");
        REQUIRE(!validator.Commit().has_value());
        REQUIRE(validator.LastCommitted()->normalizedHost == L"192.168.1.50"); // Previous commit retained

        // N02 PendingTrustRequestModel
        auto snap = std::make_unique<TrayProtocol::Snapshot>();
        snap->hasPendingTrust = true;
        CopyAscii(snap->pendingTrustHostId, "mac-new");
        CopyWide(snap->pendingTrustHostName, L"New MacBook");
        CopyAscii(snap->pendingTrustOs, "macOS");
        CopyAscii(snap->pendingTrustIp, "192.168.1.99");

        auto req = PendingTrustRequestModel::FromSnapshot(*snap, 1000, 5000);
        REQUIRE(req.hasRequest && req.hostId == L"mac-new" && req.expiresAtMs == 6000);
        REQUIRE(req.CanApprove(5999));
        REQUIRE(!req.IsExpired(5999));
        REQUIRE(req.RequestApprove(5999) == TrustDecisionAction::Approve);
        REQUIRE(req.OnWindowOrPageDismissed() == TrustDecisionAction::NoAction);

        // Expired -> approval forbidden
        REQUIRE(req.IsExpired(6000));
        REQUIRE(!req.CanApprove(6000));
        REQUIRE(req.RequestApprove(6000) == TrustDecisionAction::NoAction);
        REQUIRE(req.RequestReject() == TrustDecisionAction::Reject);

        // N02 default 60s TTL measured strictly from authoritative arrival time
        // (simulating user opening Page::Peer 45s or 60s after App received the request)
        int64_t const arrivalMs = 100000;
        auto reqDefaultTtl = PendingTrustRequestModel::FromSnapshot(*snap, arrivalMs);
        REQUIRE(reqDefaultTtl.receivedAtMs == arrivalMs);
        REQUIRE(reqDefaultTtl.expiresAtMs == arrivalMs + kDefaultTrustRequestTtlMs);
        REQUIRE(reqDefaultTtl.CanApprove(arrivalMs + 45000));
        REQUIRE(!reqDefaultTtl.IsExpired(arrivalMs + kDefaultTrustRequestTtlMs - 1));
        REQUIRE(reqDefaultTtl.CanApprove(arrivalMs + kDefaultTrustRequestTtlMs - 1));
        REQUIRE(reqDefaultTtl.IsExpired(arrivalMs + kDefaultTrustRequestTtlMs));
        REQUIRE(!reqDefaultTtl.CanApprove(arrivalMs + kDefaultTrustRequestTtlMs));
        REQUIRE(reqDefaultTtl.RequestApprove(arrivalMs + kDefaultTrustRequestTtlMs) == TrustDecisionAction::NoAction);
    }

    // =========================================================================
    // 4. N03/N04 PeerUnpair Semantics, N06/N07 Shared Display Relay, N08 Firewall
    // =========================================================================
    void TestM3UnpairRelayAndFirewall()
    {
        using namespace UIP4LinkKvmTransfer;

        // N03: Windows PeerUnpair real semantics guardrail
        auto unpair = BuildUnpairWarningPrompt(L"Mac Studio");
        REQUIRE(unpair.kind == PeerDisconnectKind::UnpairActivePeerKeepingHistorySlots);
        REQUIRE(unpair.sendsUnpairNotify);
        REQUIRE(unpair.preservesHistorySlots);
        REQUIRE(unpair.requiresExplicitConfirm);
        REQUIRE(unpair.message.find(L"PeerUnpair") != std::wstring::npos);
        REQUIRE(unpair.message.find(L"Mac Studio") != std::wstring::npos);

        // N04: Remove trusted slot & switch notice
        auto removePrompt = BuildRemoveTrustedSlotPrompt(L"Work Laptop", L"win-laptop");
        REQUIRE(removePrompt.kind == PeerDisconnectKind::RemoveTrustedSlot);
        REQUIRE(!removePrompt.sendsUnpairNotify);
        REQUIRE(!removePrompt.preservesHistorySlots);
        REQUIRE(removePrompt.requiresExplicitConfirm);
        REQUIRE(removePrompt.message.find(L"Work Laptop") != std::wstring::npos);
        REQUIRE(removePrompt.message.find(L"win-laptop") != std::wstring::npos);

        auto switchNotice = BuildSwitchTrustedSlotNotice(L"MacBook Air");
        REQUIRE(switchNotice.find(L"MacBook Air") != std::wstring::npos);

        // N06/N07: Shared display ownership & yield disambiguation
        auto snap = std::make_unique<TrayProtocol::Snapshot>();
        snap->monitorCount = 4;
        snap->selectedMonitor = 2;
        snap->isScreenOff = true;
        snap->monitors[0].isAutoSoftDisconnected = true;
        snap->monitors[0].online = true;
        CopyWide(snap->monitors[0].name, L"Shared DP");
        CopyWide(snap->monitors[0].stableKey, L"M0");
        snap->monitors[1].isManualSoftDisconnected = true;
        snap->monitors[1].online = true;
        CopyWide(snap->monitors[1].name, L"Manual Off");
        CopyWide(snap->monitors[1].stableKey, L"M1");
        snap->monitors[2].online = true;
        CopyWide(snap->monitors[2].name, L"Dimmed Zero");
        CopyWide(snap->monitors[2].stableKey, L"M2");
        snap->monitors[3].online = true;
        CopyWide(snap->monitors[3].name, L"Active Local");
        CopyWide(snap->monitors[3].stableKey, L"M3");

        snap->canRelayPullBackToLocal = false;
        CopyWide(snap->relayPullBackMonitorName, L"Shared DP");
        auto noRelay = ProjectSharedDisplayRelay(*snap);
        REQUIRE(noRelay.ownership == SharedDisplayOwnership::RelayUnavailable);
        REQUIRE(!noRelay.oneWayFallbackHint.empty());
        REQUIRE(noRelay.displays[0].yieldState == DisplayYieldState::PeerOccupiedAutoYield);
        REQUIRE(noRelay.displays[1].yieldState == DisplayYieldState::ManualSoftDisconnect);
        REQUIRE(noRelay.displays[2].yieldState == DisplayYieldState::BrightnessZero);
        REQUIRE(noRelay.displays[3].yieldState == DisplayYieldState::ActiveLocal);

        snap->canRelayPullBackToLocal = true;
        REQUIRE(ProjectSharedDisplayRelay(*snap).ownership == SharedDisplayOwnership::PeerOccupied);
        REQUIRE(ProjectSharedDisplayRelay(*snap, true, false).ownership == SharedDisplayOwnership::PullingBack);
        REQUIRE(ProjectSharedDisplayRelay(*snap, false, true).ownership == SharedDisplayOwnership::Failed);

        // N08: Firewall 4 states
        snap->kvmFirewallAllowed = false;
        snap->kvmFirewallBusy = false;
        REQUIRE(ProjectFirewallAccessState(*snap) == FirewallAccessState::NotAllowed);
        REQUIRE(ProjectFirewallAccessState(*snap, true) == FirewallAccessState::Failed);
        snap->kvmFirewallAllowed = true;
        REQUIRE(ProjectFirewallAccessState(*snap) == FirewallAccessState::Allowed);
        snap->kvmFirewallBusy = true;
        REQUIRE(ProjectFirewallAccessState(*snap) == FirewallAccessState::Busy);
        REQUIRE(DescribeFirewallPorts().find(L"49527") != std::wstring::npos);
    }

    // =========================================================================
    // 5. M4 KVM Five-State, Hotkey Recorder, KeyMap, InputService 8-State, 3xEsc
    // =========================================================================
    void TestM4KvmAndEmergencyReclaim()
    {
        using namespace UIP4LinkKvmTransfer;

        // K01: Five distinct states
        auto snap = std::make_unique<TrayProtocol::Snapshot>();
        snap->peerControlConnected = false;
        snap->kvmEnabled = true;
        snap->kvmState = 2;
        REQUIRE(ResolveKvmSessionMode(*snap) == KvmSessionMode::NoPeer);
        REQUIRE(!CanToggleCursorLock(KvmSessionMode::NoPeer));

        snap->peerControlConnected = true;
        snap->kvmEnabled = false;
        REQUIRE(ResolveKvmSessionMode(*snap) == KvmSessionMode::Disabled);
        REQUIRE(!CanToggleCursorLock(KvmSessionMode::Disabled));

        snap->kvmEnabled = true;
        snap->kvmCrossingActive = true;
        snap->kvmState = 2;
        REQUIRE(ResolveKvmSessionMode(*snap) == KvmSessionMode::Open);
        REQUIRE(CanToggleCursorLock(KvmSessionMode::Open));

        snap->kvmCursorLockedOnPeer = true;
        snap->kvmState = 1;
        REQUIRE(ResolveKvmSessionMode(*snap) == KvmSessionMode::LockedCurrentScreen);
        REQUIRE(CanToggleCursorLock(KvmSessionMode::LockedCurrentScreen));

        REQUIRE(ResolveKvmSessionMode(*snap, true) == KvmSessionMode::Reclaimed);
        REQUIRE(!CanToggleCursorLock(KvmSessionMode::Reclaimed));

        REQUIRE(OnPeerDisconnectedOrSwitched(KvmSessionMode::Open, false) == KvmSessionMode::NoPeer);
        REQUIRE(OnPeerDisconnectedOrSwitched(KvmSessionMode::LockedCurrentScreen, true) == KvmSessionMode::Disabled);

        // K02: Hotkey recorder & Base-08 Esc passthrough
        KvmHotkeyRecorderMachine rec;
        REQUIRE(rec.Committed() == (KvmHotkeySpec{kModCtrl | kModAlt, kVkK}));
        rec.BeginRecording();
        REQUIRE(rec.IsRecording());

        REQUIRE(rec.CommitCandidate({0u, kVkEscape}) == HotkeyValidationError::BareEscapeForbidden);
        REQUIRE(rec.CommitCandidate({0u, 0x70u}) == HotkeyValidationError::MissingModifier); // F1 without modifier
        REQUIRE(rec.CommitCandidate({kModCtrl, kVkControl}) == HotkeyValidationError::ModifierOnly);
        REQUIRE(rec.CommitCandidate({kModAlt, kVkF4}) == HotkeyValidationError::SystemReserved);
        REQUIRE(rec.CommitCandidate({kModCtrl | kModAlt, kVkDelete}) == HotkeyValidationError::SystemReserved);
        REQUIRE(rec.CommitCandidate({kModWin, kVkL}) == HotkeyValidationError::SystemReserved);
        REQUIRE(rec.CommitCandidate({kModAlt, kVkTab}) == HotkeyValidationError::SystemReserved);
        REQUIRE(rec.CommitCandidate({kModCtrl | kModShift, kVkEscape}) == HotkeyValidationError::SystemReserved);

        std::vector<KvmHotkeySpec> existing{{kModCtrl | kModShift, 0x4Du}};
        REQUIRE(rec.CommitCandidate({kModCtrl | kModShift, 0x4Du}, existing) == HotkeyValidationError::ConflictWithExisting);
        REQUIRE(rec.Committed() == kDefaultKvmToggleHotkey); // Unchanged after errors

        // Single Esc cancels recording keeping old value
        REQUIRE(rec.HandleEscape(false) == RecorderEscapeResult::CancelledRecordingKeepOld);
        REQUIRE(!rec.IsRecording());
        REQUIRE(rec.Committed() == kDefaultKvmToggleHotkey);

        // Triple Esc emergency reclaim passes through even while recording (Base-08)
        rec.BeginRecording();
        REQUIRE(rec.HandleEscape(true) == RecorderEscapeResult::PassthroughEmergencyReclaim);
        REQUIRE(!rec.IsRecording());
        REQUIRE(rec.Committed() == kDefaultKvmToggleHotkey);

        // Valid commit & page leave & restore default
        rec.BeginRecording();
        REQUIRE(rec.CommitCandidate({kModCtrl | kModShift, 0x50u}, existing) == HotkeyValidationError::None);
        REQUIRE(rec.Committed() == (KvmHotkeySpec{kModCtrl | kModShift, 0x50u}));
        rec.BeginRecording();
        rec.CancelOnPageLeave();
        REQUIRE(!rec.IsRecording());
        rec.RestoreDefault();
        REQUIRE(rec.Committed() == kDefaultKvmToggleHotkey);

        // K04: Key mapping table (Win<->Mac vs Win<->Win, strictly read-only)
        auto macMap = BuildKeyMappingRows(L"macOS");
        REQUIRE(macMap.size() >= 4);
        for (auto const& row : macMap) REQUIRE(row.isReadOnly);
        REQUIRE(macMap[0].localKey == L"Win" && macMap[0].remoteKey.find(L"Command") != std::wstring::npos);

        auto winMap = BuildKeyMappingRows(L"Windows");
        REQUIRE(winMap.size() == 4);
        for (auto const& row : winMap) REQUIRE(row.isReadOnly && row.localKey == row.remoteKey);

        // K06: Input service 8-state projection (decoupled from peerControlConnected)
        snap->peerControlConnected = false;
        snap->kvmInputServiceBusy = false;
        snap->kvmInputServiceUpdateState = 0u;
        snap->kvmUipiBlockedHint = false;
        snap->kvmInputServiceInstalled = false;
        snap->kvmInputServiceRunning = false;
        snap->kvmInputServiceConnected = false;
        auto sNotInstalled = ProjectInputServiceDiagnostic(*snap);
        REQUIRE(sNotInstalled.status == InputServiceStatus::NotInstalled && sNotInstalled.decoupledFromPairing && sNotInstalled.canEnableOrStart);

        snap->kvmInputServiceInstalled = true;
        REQUIRE(ProjectInputServiceDiagnostic(*snap).status == InputServiceStatus::InstalledStopped);

        snap->kvmInputServiceRunning = true;
        REQUIRE(ProjectInputServiceDiagnostic(*snap).status == InputServiceStatus::RunningDisconnected);

        snap->kvmInputServiceConnected = true;
        snap->kvmInputServiceUpdateState = 1u;
        auto sAvail = ProjectInputServiceDiagnostic(*snap);
        REQUIRE(sAvail.status == InputServiceStatus::Available && !sAvail.canEnableOrStart && !sAvail.canUpdate);

        snap->kvmInputServiceUpdateState = 2u;
        auto sUpdAvail = ProjectInputServiceDiagnostic(*snap);
        REQUIRE(sUpdAvail.status == InputServiceStatus::UpdateAvailable && sUpdAvail.canUpdate);

        snap->kvmInputServiceUpdateState = 3u;
        auto sUpdReq = ProjectInputServiceDiagnostic(*snap);
        REQUIRE(sUpdReq.status == InputServiceStatus::UpdateRequired && sUpdReq.canUpdate);

        snap->kvmInputServiceUpdateState = 1u;
        snap->kvmUipiBlockedHint = true;
        REQUIRE(ProjectInputServiceDiagnostic(*snap).status == InputServiceStatus::UipiBlocked);

        snap->kvmInputServiceBusy = true;
        REQUIRE(ProjectInputServiceDiagnostic(*snap).status == InputServiceStatus::Busy);

        // K07: 800ms triple independent Esc guard (auto-repeat ignored)
        EmergencyReclaimGuard guard;
        REQUIRE(!guard.RecordEscapeKeyDown(1000, false));
        REQUIRE(!guard.RecordEscapeKeyDown(1050, true));  // auto-repeat ignored
        REQUIRE(!guard.RecordEscapeKeyDown(1100, true));  // auto-repeat ignored
        REQUIRE(guard.PendingPressCount() == 1);
        REQUIRE(!guard.RecordEscapeKeyDown(1500, false));
        REQUIRE(guard.PendingPressCount() == 2);
        REQUIRE(guard.RecordEscapeKeyDown(1800, false));  // 1800 - 1000 == 800ms -> trigger!
        REQUIRE(guard.PendingPressCount() == 0);

        // Exceeding 800ms prunes old press
        REQUIRE(!guard.RecordEscapeKeyDown(2000, false));
        REQUIRE(!guard.RecordEscapeKeyDown(2400, false));
        REQUIRE(!guard.RecordEscapeKeyDown(2801, false)); // 2801 - 2000 == 801ms -> pruned
        REQUIRE(guard.PendingPressCount() == 2);
        REQUIRE(guard.RecordEscapeKeyDown(3200, false));  // 3200 - 2400 == 800ms -> trigger!
    }

    // =========================================================================
    // 6. M5 Clipboard Sync, Armed Index, Paste Dir, TransferActionGuard & Summary
    // =========================================================================
    void TestM5ClipboardAndTransfers()
    {
        using namespace UIP4LinkKvmTransfer;

        // C01: Single shared toggle
        auto snap = std::make_unique<TrayProtocol::Snapshot>();
        snap->clipboardSyncEnabled = true;
        snap->peerControlConnected = false;
        auto polOffline = ProjectClipboardSharePolicy(*snap);
        REQUIRE(polOffline.sharedEnabled && !polOffline.canSyncNow);
        snap->peerControlConnected = true;
        REQUIRE(ProjectClipboardSharePolicy(*snap).canSyncNow);
        snap->clipboardSyncEnabled = false;
        REQUIRE(!ProjectClipboardSharePolicy(*snap).canSyncNow);

        // C03/C04: Armed file index clear never stops active tasks
        snap->remoteFileArmed = true;
        snap->remoteFileItemCount = 3;
        snap->remoteFileHasDirs = true;
        snap->remoteFileKnownBytes = 4096u;
        CopyAscii(snap->peerHostId, "mac-studio");
        CopyWide(snap->remoteFileName, L"design-pack");

        snap->transferCount = 1;
        snap->transfers[0].slotId = 7u;
        snap->transfers[0].direction = 2;
        snap->transfers[0].phase = 1;
        snap->transfers[0].manifestFinal = true;
        snap->transfers[0].bytesDone = 100u;
        snap->transfers[0].totalBytes = 1000u;
        snap->transfers[0].percent = 10;
        CopyWide(snap->transfers[0].firstPath, L"C:\\Downloads\\a.zip");

        auto armed = ArmedFileIndexModel::FromSnapshot(*snap);
        auto tasks = ProjectTransferTasks(*snap, 1u);
        REQUIRE(armed.isVisible && armed.itemCount == 3 && armed.hasDirectories);
        REQUIRE(tasks.size() == 1 && tasks[0].phase == TransferPhase::Running);
        REQUIRE(armed.ClearIndex());
        REQUIRE(!armed.isVisible && armed.itemCount == 0);
        REQUIRE(tasks[0].phase == TransferPhase::Running); // Untouched!

        // F01/F02: Paste directory cancel retains previous directory
        PasteDirectoryModel dir{L"D:\\Inbox", L"C:\\Downloads", false, L""};
        REQUIRE(!dir.ApplySelection(std::nullopt));
        REQUIRE(dir.currentDirectory == L"D:\\Inbox");
        REQUIRE(!dir.ApplySelection(L"   "));
        REQUIRE(dir.currentDirectory == L"D:\\Inbox");
        dir.FallbackToDefault(L"原目录不可写，已回退默认目录");
        REQUIRE(dir.isUsingFallbackDefault && dir.currentDirectory == L"C:\\Downloads" && !dir.fallbackReason.empty());
        REQUIRE(dir.ApplySelection(L"E:\\Drops"));
        REQUIRE(!dir.isUsingFallbackDefault && dir.currentDirectory == L"E:\\Drops" && dir.fallbackReason.empty());

        // Phase predicates: CanRevealResult strictly false before Completed
        TransferTaskItem verifying{};
        verifying.slotId = 1u;
        verifying.peerHostId = L"mac-studio";
        verifying.hostGeneration = 1u;
        verifying.phase = TransferPhase::Verifying;
        verifying.firstPath = L"C:\\Downloads\\done.zip";
        REQUIRE(!verifying.CanPause());
        REQUIRE(!verifying.CanResume());
        REQUIRE(verifying.CanCancel());
        REQUIRE(!verifying.CanRevealResult());
        REQUIRE(!verifying.CanDismiss());

        TransferTaskItem completed = verifying;
        completed.phase = TransferPhase::Completed;
        REQUIRE(completed.CanRevealResult());
        REQUIRE(completed.CanDismiss());
        REQUIRE(!completed.CanCancel());

        // TransferActionGuard: host switch & slotId reuse anti-crosstalk
        TransferActionGuard guard(L"host-A", 1u);
        TransferTaskItem taskA{};
        taskA.slotId = 1u;
        taskA.peerHostId = L"host-A";
        taskA.hostGeneration = 1u;
        taskA.phase = TransferPhase::Running;
        std::vector<TransferTaskItem> listA{taskA};

        REQUIRE(guard.Validate(TransferActionKind::Pause, 0u, L"host-A", 1u, listA) == TransferActionCheck::RejectedInvalidSlot);
        REQUIRE(guard.Validate(TransferActionKind::Pause, 99u, L"host-A", 1u, listA) == TransferActionCheck::RejectedTaskNotFound);
        REQUIRE(guard.Validate(TransferActionKind::Resume, 1u, L"host-A", 1u, listA) == TransferActionCheck::RejectedPhaseNotAllowed);
        REQUIRE(guard.Validate(TransferActionKind::Pause, 1u, L"host-A", 1u, listA) == TransferActionCheck::Allowed);
        REQUIRE(guard.Validate(TransferActionKind::Cancel, 1u, L"host-A", 1u, listA) == TransferActionCheck::Allowed);

        // Switch host-A -> host-B increments generation; host-B reuses slotId=1!
        REQUIRE(guard.OnActivePeerChanged(L"host-B"));
        REQUIRE(guard.HostGeneration() == 2u);
        REQUIRE(!guard.OnActivePeerChanged(L"host-B")); // Same host: no bump
        REQUIRE(guard.HostGeneration() == 2u);

        TransferTaskItem taskBReused{};
        taskBReused.slotId = 1u;
        taskBReused.peerHostId = L"host-B";
        taskBReused.hostGeneration = 2u;
        taskBReused.phase = TransferPhase::Paused;
        std::vector<TransferTaskItem> listB{taskBReused};

        // Stale action from host-A/gen=1 MUST be rejected against host-B/gen=2!
        REQUIRE(guard.Validate(TransferActionKind::Cancel, 1u, L"host-A", 1u, listB) == TransferActionCheck::RejectedHostChanged);
        REQUIRE(guard.Validate(TransferActionKind::Resume, 1u, L"host-B", 1u, listB) == TransferActionCheck::RejectedHostChanged);
        // Same host-B/gen=2, but slot holds stale gen=1 task -> RejectedSlotReused!
        REQUIRE(guard.Validate(TransferActionKind::Cancel, 1u, L"host-B", 2u, listA) == TransferActionCheck::RejectedSlotReused);
        // Fresh host-B/gen=2 Resume on matching taskBReused -> Allowed!
        REQUIRE(guard.Validate(TransferActionKind::Resume, 1u, L"host-B", 2u, listB) == TransferActionCheck::Allowed);

        // Local RevealResult/Dismiss on completed task still works after host switch, yet rejects reused slot
        TransferTaskItem doneA = taskA;
        doneA.phase = TransferPhase::Completed;
        doneA.firstPath = L"C:\\Downloads\\old.zip";
        REQUIRE(guard.Validate(TransferActionKind::RevealResult, 1u, L"host-A", 1u, {doneA}) == TransferActionCheck::Allowed);
        REQUIRE(guard.Validate(TransferActionKind::RevealResult, 1u, L"host-A", 1u, listB) == TransferActionCheck::RejectedSlotReused);

        // TransferQueueSummary: Empty / PausedOnly / Active / Finished + maxRows=3 slice & overflow
        REQUIRE(BuildTransferQueueSummary({}).state == TransferQueueState::Empty);

        auto makeTask = [](uint32_t slotId, TransferDirection dir, TransferPhase phase) {
            TransferTaskItem item{};
            item.slotId = slotId;
            item.peerHostId = L"host-B";
            item.hostGeneration = 2u;
            item.direction = dir;
            item.phase = phase;
            return item;
        };

        TransferTaskItem paused1 = makeTask(1u, TransferDirection::Receiving, TransferPhase::Paused);
        auto pausedSummary = BuildTransferQueueSummary({paused1});
        REQUIRE(pausedSummary.state == TransferQueueState::PausedOnly);
        REQUIRE(!pausedSummary.ShowsOngoingTransfer());

        TransferTaskItem done1 = makeTask(2u, TransferDirection::Sending, TransferPhase::Completed);
        auto finSummary = BuildTransferQueueSummary({done1});
        REQUIRE(finSummary.state == TransferQueueState::Finished);
        REQUIRE(!finSummary.ShowsOngoingTransfer());

        TransferTaskItem run1 = makeTask(3u, TransferDirection::Sending, TransferPhase::Running);
        TransferTaskItem prep1 = makeTask(4u, TransferDirection::Receiving, TransferPhase::Preparing);
        auto multi = BuildTransferQueueSummary({done1, paused1, run1, prep1}, 3u);
        REQUIRE(multi.state == TransferQueueState::Active);
        REQUIRE(multi.ShowsOngoingTransfer());
        REQUIRE(multi.totalCount == 4u && multi.visibleCount == 3u && multi.overflowCount == 1u);
        // Active rows come first, then paused
        REQUIRE(multi.visibleRows[0].slotId == 3u);
        REQUIRE(multi.visibleRows[1].slotId == 4u);
        REQUIRE(multi.visibleRows[2].slotId == 1u);
        REQUIRE(!TransferQueueSummary::OnCapsuleWindowClosed());
    }

    // =========================================================================
    // 7. TransferCapsuleHud Layout: Preparing/Verifying Pause Ban & Identity Lock
    // =========================================================================
    void TestTransferCapsuleLayoutGuards()
    {
        using namespace TransferHud;

        CapsuleModel preparing{};
        preparing.visible = true;
        preparing.slotId = 10u;
        preparing.peerHostId = L"mac-studio";
        preparing.hostGeneration = 3u;
        preparing.direction = Direction::Receiving;
        preparing.phase = Phase::Running;
        preparing.manifestFinal = false;
        preparing.totalBytes = 0u;
        preparing.bytesDone = 0u;

        CapsuleModel verifying{};
        verifying.visible = true;
        verifying.slotId = 11u;
        verifying.peerHostId = L"mac-studio";
        verifying.hostGeneration = 3u;
        verifying.direction = Direction::Receiving;
        verifying.phase = Phase::Running;
        verifying.manifestFinal = true;
        verifying.totalBytes = 4096u;
        verifying.bytesDone = 4096u;
        verifying.percent = 100;

        CapsuleModel running{};
        running.visible = true;
        running.slotId = 12u;
        running.peerHostId = L"mac-studio";
        running.hostGeneration = 3u;
        running.direction = Direction::Sending;
        running.phase = Phase::Running;
        running.manifestFinal = true;
        running.totalBytes = 4096u;
        running.bytesDone = 2048u;
        running.percent = 50;
        REQUIRE(ProgressPercent(running) == 50);
        {
            auto sample = running;
            sample.manifestFinal = false;
            REQUIRE(!ProgressPercent(sample));
            sample.manifestFinal = true;
            sample.percent = 0;
            REQUIRE(ProgressPercent(sample) == 0);
            sample.bytesDone = sample.totalBytes;
            sample.percent = 100;
            REQUIRE(!ProgressPercent(sample)); // verifying
            sample.phase = Phase::Failed;
            sample.percent = 37;
            REQUIRE(ProgressPercent(sample) == 37);
            sample.manifestFinal = false;
            REQUIRE(!ProgressPercent(sample));
            sample.phase = Phase::Completed;
            REQUIRE(ProgressPercent(sample) == 100);
        }

        CapsuleModel paused{};
        paused.visible = true;
        paused.slotId = 13u;
        paused.peerHostId = L"win-laptop";
        paused.hostGeneration = 4u;
        paused.direction = Direction::Receiving;
        paused.phase = Phase::Paused;
        paused.manifestFinal = false;
        paused.totalBytes = 0u;
        paused.bytesDone = 0u;

        CapsuleModel completed{};
        completed.visible = true;
        completed.slotId = 14u;
        completed.peerHostId = L"mac-studio";
        completed.hostGeneration = 3u;
        completed.direction = Direction::Receiving;
        completed.phase = Phase::Completed;
        completed.manifestFinal = true;
        completed.totalBytes = 4096u;
        completed.bytesDone = 4096u;

        REQUIRE(IsPreparing(preparing));
        REQUIRE(!IsVerifying(preparing));
        REQUIRE(!IsPreparing(verifying));
        REQUIRE(IsVerifying(verifying));
        REQUIRE(!IsPreparing(running));
        REQUIRE(!IsVerifying(running));

        // 1. Preparing & Verifying MUST NOT generate pauseResumeBtnRect or actionBtnRect
        auto prepVerifyLayout = ComputeStackLayout({preparing, verifying, running}, 1.0);
        REQUIRE(prepVerifyLayout.visibleCount == 3);
        REQUIRE(prepVerifyLayout.rows[0].slotId == 10u);
        REQUIRE(prepVerifyLayout.rows[0].peerHostId == L"mac-studio");
        REQUIRE(prepVerifyLayout.rows[0].hostGeneration == 3u);
        REQUIRE(prepVerifyLayout.rows[0].pauseResumeBtnRect.Empty());
        REQUIRE(prepVerifyLayout.rows[0].actionBtnRect.Empty());
        REQUIRE(!prepVerifyLayout.rows[0].cancelOrDismissBtnRect.Empty());

        REQUIRE(prepVerifyLayout.rows[1].slotId == 11u);
        REQUIRE(prepVerifyLayout.rows[1].peerHostId == L"mac-studio");
        REQUIRE(prepVerifyLayout.rows[1].hostGeneration == 3u);
        REQUIRE(prepVerifyLayout.rows[1].pauseResumeBtnRect.Empty());
        REQUIRE(prepVerifyLayout.rows[1].actionBtnRect.Empty());
        REQUIRE(!prepVerifyLayout.rows[1].cancelOrDismissBtnRect.Empty());

        // True Running MUST generate pauseResumeBtnRect
        REQUIRE(prepVerifyLayout.rows[2].slotId == 12u);
        REQUIRE(!prepVerifyLayout.rows[2].pauseResumeBtnRect.Empty());
        REQUIRE(prepVerifyLayout.rows[2].actionBtnRect.Empty());

        // 2. Paused MUST generate pauseResumeBtnRect (even if manifest not yet final)
        //    and Completed Receiving MUST generate actionBtnRect (not pauseResumeBtnRect)
        auto pausedDoneLayout = ComputeStackLayout({paused, completed}, 1.0);
        REQUIRE(pausedDoneLayout.visibleCount == 2);
        REQUIRE(pausedDoneLayout.rows[0].slotId == 13u);
        REQUIRE(pausedDoneLayout.rows[0].peerHostId == L"win-laptop");
        REQUIRE(pausedDoneLayout.rows[0].hostGeneration == 4u);
        REQUIRE(!pausedDoneLayout.rows[0].pauseResumeBtnRect.Empty());
        REQUIRE(pausedDoneLayout.rows[0].actionBtnRect.Empty());

        REQUIRE(pausedDoneLayout.rows[1].slotId == 14u);
        REQUIRE(pausedDoneLayout.rows[1].pauseResumeBtnRect.Empty());
        REQUIRE(!pausedDoneLayout.rows[1].actionBtnRect.Empty());
    }
} // namespace

int main()
{
    TestBatch63Gating();
    TestM3PeerDirectoryAndD14();
    TestM3ManualConnectAndTrust();
    TestM3UnpairRelayAndFirewall();
    TestM4KvmAndEmergencyReclaim();
    TestM5ClipboardAndTransfers();
    TestTransferCapsuleLayoutGuards();
    std::cout << "UIP4LinkKvmTransfer C++20 tests passed (" << g_checks << " checks)\n";
    return 0;
}
