// Pure C++20 cross-platform test suite for Windows UI Refactor P4c Core:
// - Batch 255 progression (M0..M7 all 15 targets permitted under MIDISPLAY_UI_NEW=1; 63/75/223 fallbacks; kill switch)
// - M6 Audio (Audio-01..Audio-09, A01-A15, D14 forward-looking sync slot)
// - M7 System (System-01..System-05, S01-S11 Windows-specific semantics vs macOS)
//
// ZERO <windows.h>, ZERO WinRT, ZERO wcscpy_s.
// Compiles & passes under:
//   clang++ -std=c++20 -Wall -Wextra -Werror -I windows windows/tests/UIP4AudioSettingsTests.cpp

#include "UIStagedPolicy.h"
#include "UIP3ShellModel.h"
#include "UIP4AudioSettingsModel.h"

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
    // 1. Batch 255 Progression & Bitwise Fallback Masks
    // =========================================================================
    void TestBatch255Gating()
    {
        using namespace UITransition;
        using Nav = UIP3Shell::ControlCenterNavState;

        auto cold = StagedPolicy::Parse(L"", L"", L"", L"", L"");
        REQUIRE(!cold.enabled && cold.batches == 0u);
        REQUIRE(!Nav::IsMigrated(Page::Audio, cold, 255u));
        REQUIRE(!Nav::IsMigrated(Page::Logs, cold, 255u));

        auto killed = StagedPolicy::Parse(L"1", L"1", L"255", L"1", L"1");
        REQUIRE(!killed.enabled && killed.batches == 0u && !killed.candidate);
        for (Page p : {Page::Home, Page::Display, Page::Layout, Page::Peer, Page::Kvm,
                       Page::Clip, Page::Files, Page::Audio, Page::IO, Page::Theme,
                       Page::Startup, Page::Keys, Page::Permissions, Page::Updates, Page::Logs})
        {
            REQUIRE(!Nav::IsMigrated(p, killed, 255u));
        }

        // Default MIDISPLAY_UI_NEW=1 -> 255 (all 15 pages)
        auto uiNew = StagedPolicy::Parse(L"", L"", L"", L"", L"1");
        REQUIRE(uiNew.enabled && uiNew.batches == 255u && !uiNew.candidate);
        for (Page p : {Page::Home, Page::Display, Page::Layout, Page::Peer, Page::Kvm,
                       Page::Clip, Page::Files, Page::Audio, Page::IO, Page::Theme,
                       Page::Startup, Page::Keys, Page::Permissions, Page::Updates, Page::Logs})
        {
            REQUIRE(uiNew.Permits(p, 255u));
            REQUIRE(Nav::IsMigrated(p, uiNew, 255u));
        }

        // Fallback mask 63 (M0..M5 only)
        auto mask63 = StagedPolicy::Parse(L"", L"", L"63", L"", L"1");
        REQUIRE(mask63.enabled && mask63.batches == 63u);
        REQUIRE(Nav::IsMigrated(Page::Files, mask63, 255u));
        REQUIRE(!Nav::IsMigrated(Page::Audio, mask63, 255u));
        REQUIRE(!Nav::IsMigrated(Page::IO, mask63, 255u));
        REQUIRE(!Nav::IsMigrated(Page::Startup, mask63, 255u));
        REQUIRE(!Nav::IsMigrated(Page::Logs, mask63, 255u));

        // Fallback mask 75 (M0, M1, M3, M6)
        auto mask75 = StagedPolicy::Parse(L"", L"", L"75", L"", L"1");
        REQUIRE(mask75.enabled && mask75.batches == 75u);
        REQUIRE(Nav::IsMigrated(Page::Audio, mask75, 255u));
        REQUIRE(Nav::IsMigrated(Page::IO, mask75, 255u));
        REQUIRE(!Nav::IsMigrated(Page::Audio, mask75, 63u)); // missing installed bit 6
        REQUIRE(!Nav::IsMigrated(Page::Kvm, mask75, 255u));
        REQUIRE(!Nav::IsMigrated(Page::Clip, mask75, 255u));
        REQUIRE(!Nav::IsMigrated(Page::Startup, mask75, 255u));

        // Fallback mask 223 (M0..M4, M6, M7; disables M5 Clip/Files)
        auto mask223 = StagedPolicy::Parse(L"", L"", L"223", L"", L"1");
        REQUIRE(mask223.enabled && mask223.batches == 223u);
        REQUIRE(Nav::IsMigrated(Page::Audio, mask223, 255u));
        REQUIRE(Nav::IsMigrated(Page::Startup, mask223, 255u));
        REQUIRE(Nav::IsMigrated(Page::Keys, mask223, 255u));
        REQUIRE(Nav::IsMigrated(Page::Permissions, mask223, 255u));
        REQUIRE(Nav::IsMigrated(Page::Updates, mask223, 255u));
        REQUIRE(Nav::IsMigrated(Page::Logs, mask223, 255u));
        REQUIRE(!Nav::IsMigrated(Page::Clip, mask223, 255u));
        REQUIRE(!Nav::IsMigrated(Page::Files, mask223, 255u));

        // Negotiate / Decode round-trip preserves 255
        auto const wire = Negotiate(uiNew, Hello);
        auto const decoded = Decode(wire);
        REQUIRE(decoded.enabled && decoded.batches == 255u && !decoded.candidate);
    }

    // =========================================================================
    // 2. M6 Audio: Visibility (A01<->D05), Gesture (Audio-03), Volume Taxonomy
    // =========================================================================
    void TestAudioVisibilityGestureAndVolumeKind()
    {
        using namespace UIP4AudioSettings;

        // A01 <-> D05 mutual exclusion
        REQUIRE(!AudioDeckVisibilityPolicy::ShouldShowDisplayHardwareVolume(true, true));
        REQUIRE(!AudioDeckVisibilityPolicy::ShouldShowDisplayHardwareVolume(true, false));
        REQUIRE(AudioDeckVisibilityPolicy::ShouldShowDisplayHardwareVolume(false, true));
        REQUIRE(!AudioDeckVisibilityPolicy::ShouldShowDisplayHardwareVolume(false, false));
        REQUIRE(!AudioDeckVisibilityPolicy::HidingCardStopsAudio());

        REQUIRE(AudioDeckVisibilityPolicy::ResolveQuickAudioTabState(false, 2) == QuickAudioTabState::HiddenCardRecovery);
        REQUIRE(AudioDeckVisibilityPolicy::ResolveQuickAudioTabState(false, 0) == QuickAudioTabState::HiddenCardRecovery);
        REQUIRE(AudioDeckVisibilityPolicy::ResolveQuickAudioTabState(true, 0) == QuickAudioTabState::NoDevices);
        REQUIRE(AudioDeckVisibilityPolicy::ResolveQuickAudioTabState(true, -1) == QuickAudioTabState::NoDevices);
        REQUIRE(AudioDeckVisibilityPolicy::ResolveQuickAudioTabState(true, 1) == QuickAudioTabState::ActiveDeck);

        auto snap = std::make_unique<TrayProtocol::Snapshot>();
        snap->showAudioMixerInPanel = true;
        snap->audioOutputCount = 1;
        snap->audioOutputs[0].online = true;
        snap->audioOutputs[0].suspendedByDisconnect = true;
        CopyAscii(snap->audioOutputs[0].globalId, "win:out1");
        REQUIRE(AudioDeckVisibilityPolicy::ResolveQuickAudioTabState(*snap) == QuickAudioTabState::NoDevices);
        snap->audioOutputs[0].suspendedByDisconnect = false;
        REQUIRE(AudioDeckVisibilityPolicy::ResolveQuickAudioTabState(*snap) == QuickAudioTabState::ActiveDeck);
        snap->showAudioMixerInPanel = false;
        REQUIRE(AudioDeckVisibilityPolicy::ResolveQuickAudioTabState(*snap) == QuickAudioTabState::HiddenCardRecovery);

        // Audio-03 4 DIP horizontal drag gesture machine
        AudioMixerGestureMachine gm;
        static_assert(AudioMixerGestureMachine::kHorizontalDragThresholdDip == 4.0);
        static_assert(!AudioMixerGestureMachine::AllowsScrollWheel());

        REQUIRE(!gm.Begin(1, "", 10.0, 10.0, 50)); // empty target rejected
        REQUIRE(gm.CurrentPhase() == AudioMixerGestureMachine::Phase::Idle);
        REQUIRE(!gm.ShouldDeferDestructiveRebuild());

        // < 4.0 DIP release -> ToggleMute
        REQUIRE(gm.Begin(7, "host:win-1", 10.0, 5.0, 50));
        REQUIRE(gm.ShouldDeferDestructiveRebuild());
        REQUIRE(!gm.Begin(8, "host:win-2", 0.0, 0.0, 50)); // concurrent pointer rejected
        REQUIRE(gm.Move(99, 30.0, 5.0, 100.0) == AudioMixerGestureMachine::Outcome::None); // wrong pointer ignored
        REQUIRE(gm.Move(7, 13.9, 5.0, 100.0) == AudioMixerGestureMachine::Outcome::None);
        REQUIRE(!gm.HasCrossedThreshold());
        REQUIRE(gm.Release(99) == AudioMixerGestureMachine::Outcome::None);
        REQUIRE(gm.Release(7) == AudioMixerGestureMachine::Outcome::ToggleMute);
        REQUIRE(gm.CurrentPhase() == AudioMixerGestureMachine::Phase::Idle);
        REQUIRE(!gm.ShouldDeferDestructiveRebuild());

        // Exact 4.0 DIP threshold enters Dragging; dragging back to origin and releasing NEVER emits ToggleMute
        REQUIRE(gm.Begin(2, "out:spk-1", 20.0, 10.0, 60));
        REQUIRE(gm.Move(2, 24.0, 10.0, 100.0) == AudioMixerGestureMachine::Outcome::StartedDrag);
        REQUIRE(gm.CurrentPhase() == AudioMixerGestureMachine::Phase::Dragging);
        REQUIRE(gm.HasCrossedThreshold());
        REQUIRE(gm.CurrentVolume() == 64);
        REQUIRE(gm.Move(2, 20.0, 10.0, 100.0) == AudioMixerGestureMachine::Outcome::UpdatedDrag);
        REQUIRE(gm.CurrentVolume() == 60);
        REQUIRE(gm.Release(2) == AudioMixerGestureMachine::Outcome::EndedDrag);
        REQUIRE(gm.CurrentPhase() == AudioMixerGestureMachine::Phase::Idle);

        // Negative direction drag clamping to 0
        REQUIRE(gm.Begin(3, "out:spk-1", 100.0, 10.0, 10));
        REQUIRE(gm.Move(3, 96.0, 10.0, 100.0) == AudioMixerGestureMachine::Outcome::StartedDrag);
        REQUIRE(gm.CurrentVolume() == 6);
        REQUIRE(gm.Move(3, -50.0, 10.0, 100.0) == AudioMixerGestureMachine::Outcome::UpdatedDrag);
        REQUIRE(gm.CurrentVolume() == 0);
        REQUIRE(gm.OnCaptureLost() == AudioMixerGestureMachine::Outcome::Cancelled);
        REQUIRE(gm.CurrentPhase() == AudioMixerGestureMachine::Phase::Idle);

        // Cancel during Pressing never emits ToggleMute
        REQUIRE(gm.Begin(4, "out:spk-1", 0.0, 0.0, 40));
        REQUIRE(gm.Cancel() == AudioMixerGestureMachine::Outcome::Cancelled);
        REQUIRE(gm.Cancel() == AudioMixerGestureMachine::Outcome::None);
        REQUIRE(gm.CurrentPhase() == AudioMixerGestureMachine::Phase::Idle);

        // Zero/negative track width safety
        REQUIRE(AudioMixerGestureMachine::ComputeDraggedVolume(55, 20.0, 0.0) == 55);
        REQUIRE(AudioMixerGestureMachine::ComputeDraggedVolume(120, 10.0, 100.0) == 100);
        REQUIRE(AudioMixerGestureMachine::ComputeDraggedVolume(-5, -10.0, 100.0) == 0);

        // AudioVolumeKind writability, wheel policy, and Chinese labels
        REQUIRE(IsWritable(AudioVolumeKind::MasterOutput));
        REQUIRE(IsWritable(AudioVolumeKind::MonitorHardwareDdc));
        REQUIRE(IsWritable(AudioVolumeKind::HostSourceRatio));
        REQUIRE(IsWritable(AudioVolumeKind::OutputDeviceVolume));
        REQUIRE(IsWritable(AudioVolumeKind::MicrophoneGain));
        REQUIRE(!IsWritable(AudioVolumeKind::EffectiveOutputLevelReadOnly));

        REQUIRE(!AllowsScrollWheel(AudioVolumeKind::MasterOutput));
        REQUIRE(AllowsScrollWheel(AudioVolumeKind::MonitorHardwareDdc));
        REQUIRE(!AllowsScrollWheel(AudioVolumeKind::HostSourceRatio));
        REQUIRE(!AllowsScrollWheel(AudioVolumeKind::OutputDeviceVolume));
        REQUIRE(!AllowsScrollWheel(AudioVolumeKind::MicrophoneGain));
        REQUIRE(!AllowsScrollWheel(AudioVolumeKind::EffectiveOutputLevelReadOnly));

        for (auto kind : {AudioVolumeKind::MasterOutput, AudioVolumeKind::MonitorHardwareDdc,
                          AudioVolumeKind::HostSourceRatio, AudioVolumeKind::OutputDeviceVolume,
                          AudioVolumeKind::MicrophoneGain, AudioVolumeKind::EffectiveOutputLevelReadOnly})
        {
            REQUIRE(!AudioVolumeKindLabel(kind).empty());
        }
    }

    // =========================================================================
    // 3. M6 Audio: Projection, Disambiguation, Matrix, Dial, Commands, D14
    // =========================================================================
    void TestAudioProjectionMatrixDialAndCommands()
    {
        using namespace UIP4AudioSettings;

        auto snap = std::make_unique<TrayProtocol::Snapshot>();
        snap->showAudioMixerInPanel = true;
        snap->audioRouterExpanded = true;
        snap->audioMicExpanded = false;
        snap->audioViewMode = TrayProtocol::AudioRouterViewMode::Matrix;
        snap->audioExpandedColumn = 2;
        snap->autoSpeakerAecEnabled = true;
        snap->aecCurrentlyActive = false; // preference ON != actually running

        // Hosts
        snap->audioHostCount = 2;
        CopyAscii(snap->audioHosts[0].hostId, "host-win");
        CopyAscii(snap->audioHosts[0].name, "Desktop PC");
        CopyAscii(snap->audioHosts[0].shortName, "WinPC");
        CopyAscii(snap->audioHosts[0].osLabel, "Win 11");
        snap->audioHosts[0].volume = 80;
        snap->audioHosts[0].muted = false;
        snap->audioHosts[0].online = true;
        snap->audioHosts[0].isLocal = true;

        CopyAscii(snap->audioHosts[1].hostId, "host-mac");
        CopyAscii(snap->audioHosts[1].name, "MacBook Pro");
        CopyAscii(snap->audioHosts[1].shortName, "Mac");
        CopyAscii(snap->audioHosts[1].osLabel, "macOS");
        snap->audioHosts[1].volume = 100;
        snap->audioHosts[1].muted = true;
        snap->audioHosts[1].online = true;
        snap->audioHosts[1].hasVirtualMicSink = true;

        // Duplicate output names across two hosts -> disambiguated!
        snap->audioOutputCount = 2;
        CopyAscii(snap->audioOutputs[0].globalId, "win:speakers");
        CopyAscii(snap->audioOutputs[0].hostId, "host-win");
        CopyAscii(snap->audioOutputs[0].name, "Desk Speakers");
        CopyAscii(snap->audioOutputs[0].hostShortName, "WinPC");
        snap->audioOutputs[0].volume = 50;
        snap->audioOutputs[0].online = true;
        snap->audioOutputs[0].routedHostsMask = 0x03u; // both host-win (bit0) and host-mac (bit1)

        CopyAscii(snap->audioOutputs[1].globalId, "mac:speakers");
        CopyAscii(snap->audioOutputs[1].hostId, "host-mac");
        CopyAscii(snap->audioOutputs[1].name, "Desk Speakers");
        CopyAscii(snap->audioOutputs[1].hostShortName, "Mac");
        snap->audioOutputs[1].volume = 70;
        snap->audioOutputs[1].muted = false;
        snap->audioOutputs[1].online = true;
        snap->audioOutputs[1].routedHostsMask = 0x00u;

        CopyAscii(snap->audioFocusedOutputId, "win:speakers");

        // Duplicate mic names; active mic is muted so capturingMicId must stay empty
        snap->audioMicCount = 2;
        CopyAscii(snap->audioMics[0].globalId, "win:mic1");
        CopyAscii(snap->audioMics[0].hostId, "host-win");
        CopyAscii(snap->audioMics[0].name, "USB Mic");
        CopyAscii(snap->audioMics[0].hostShortName, "WinPC");
        snap->audioMics[0].volume = 75;
        snap->audioMics[0].isActive = true;
        snap->audioMics[0].muted = true;
        snap->audioMics[0].online = true;

        CopyAscii(snap->audioMics[1].globalId, "mac:mic1");
        CopyAscii(snap->audioMics[1].hostId, "host-mac");
        CopyAscii(snap->audioMics[1].name, "USB Mic");
        CopyAscii(snap->audioMics[1].hostShortName, "Mac");
        snap->audioMics[1].volume = 60;
        snap->audioMics[1].online = true;

        // Unchecked virtual mic driver
        auto const unchecked = ProjectAudioSnapshot(*snap, false);
        REQUIRE(unchecked.virtualMicState == VirtualMicDriverState::Unchecked);
        REQUIRE(unchecked.autoSpeakerAecEnabled && !unchecked.aecCurrentlyActive);
        REQUIRE(unchecked.viewMode == AudioViewMode::Matrix);
        REQUIRE(unchecked.audioRouterExpanded && !unchecked.audioMicExpanded);
        REQUIRE(unchecked.focusedOutputId == "win:speakers");
        REQUIRE(unchecked.masterVolume == 50 && !unchecked.masterMuted);
        REQUIRE(unchecked.hasOnlineOutput);
        REQUIRE(unchecked.activeMicId == "win:mic1");
        REQUIRE(unchecked.capturingMicId.empty()); // muted!
        REQUIRE(unchecked.mics[0].isSelected && !unchecked.mics[0].isActivelyCapturing);
        REQUIRE(unchecked.mics[0].isDuplicateName && unchecked.mics[1].isDuplicateName);
        REQUIRE(unchecked.mics[0].displayName != unchecked.mics[1].displayName);
        REQUIRE(unchecked.mics[0].displayName.find(L"WinPC") != std::wstring::npos);
        REQUIRE(unchecked.mics[1].displayName.find(L"Mac") != std::wstring::npos);
        REQUIRE(unchecked.outputs[0].isDuplicateName && unchecked.outputs[1].isDuplicateName);
        REQUIRE(unchecked.outputs[0].displayName.find(L"WinPC") != std::wstring::npos);
        REQUIRE(unchecked.outputs[1].displayName.find(L"Mac") != std::wstring::npos);
        REQUIRE(unchecked.outputs[0].effectiveOutputLevelReadOnly == 40); // round(80*50/100)
        REQUIRE(unchecked.outputs[1].effectiveOutputLevelReadOnly == 0);
        REQUIRE(unchecked.activeRoutes.size() == 2);
        REQUIRE(unchecked.IsRouteActive({"host-win", "win:speakers"}));
        REQUIRE(unchecked.IsRouteActive({"host-mac", "win:speakers"}));
        REQUIRE(!unchecked.IsRouteActive({"host-win", "mac:speakers"}));

        // Checked + empty -> Missing; non-empty -> Ready
        auto const missing = ProjectAudioSnapshot(*snap, true);
        REQUIRE(missing.virtualMicState == VirtualMicDriverState::Missing);
        CopyAscii(snap->localVirtualMicName, "VB-Cable Input");
        auto const ready = ProjectAudioSnapshot(*snap, true);
        REQUIRE(ready.virtualMicState == VirtualMicDriverState::Ready);
        REQUIRE(ready.virtualMicName == L"VB-Cable Input");

        // Matrix cell states & accessibility labels (including Pending override)
        std::vector<AudioRouteIdentity> pending{{"host-win", "mac:speakers"}};
        auto const withPending = ProjectAudioSnapshot(*snap, true, std::nullopt, pending);
        REQUIRE(withPending.matrixCells.size() == 4);

        auto const* cWinWin = withPending.FindMatrixCell({"host-win", "win:speakers"});
        auto const* cMacWin = withPending.FindMatrixCell({"host-mac", "win:speakers"});
        auto const* cWinMac = withPending.FindMatrixCell({"host-win", "mac:speakers"});
        auto const* cMacMac = withPending.FindMatrixCell({"host-mac", "mac:speakers"});
        REQUIRE(cWinWin && cWinWin->state == MatrixCellState::Connected);
        REQUIRE(cMacWin && cMacWin->state == MatrixCellState::ConnectedMuted); // host-mac is muted
        REQUIRE(cWinMac && cWinMac->state == MatrixCellState::Pending && cWinMac->isPending);
        REQUIRE(cMacMac && cMacMac->state == MatrixCellState::Disconnected);

        REQUIRE(cWinWin->accessibilityLabel.find(L"WinPC") != std::wstring::npos);
        REQUIRE(cWinWin->accessibilityLabel.find(L"Desk Speakers") != std::wstring::npos);
        REQUIRE(cWinWin->accessibilityLabel.find(L"\u5DF2\u63A5\u901A") != std::wstring::npos);
        REQUIRE(cMacWin->accessibilityLabel.find(L"\u9759\u97F3") != std::wstring::npos);
        REQUIRE(cWinMac->accessibilityLabel.find(L"\u5F85\u786E\u8BA4") != std::wstring::npos);

        // Command builders strictly reject empty/oversized IDs and use stable identities
        REQUIRE(!MakeSetOutputHostRouteCommand({"", "win:speakers"}, true).has_value());
        REQUIRE(!MakeSetOutputHostRouteCommand({"host-win", ""}, true).has_value());
        REQUIRE(!MakeToggleOutputHostRouteCommand({"", ""}).has_value());
        REQUIRE(!MakeDisconnectAllOutputRoutesCommand("").has_value());
        REQUIRE(!MakeSetOutputVolumeCommand("", 50).has_value());
        REQUIRE(!MakeSetHostVolumeCommand(std::string(130, 'x'), 50).has_value());
        REQUIRE(!MakeToggleMicReceiverCommand("").has_value());

        auto setRoute = MakeSetOutputHostRouteCommand({"host-mac", "win:speakers"}, true);
        REQUIRE(setRoute.has_value());
        REQUIRE(setRoute->op == TrayProtocol::AudioUiOp::SetOutputHostRoute);
        REQUIRE(std::string_view(setRoute->targetId) == "win:speakers");
        REQUIRE(std::string_view(setRoute->secondaryId) == "host-mac");
        REQUIRE(setRoute->value == 1);

        auto setVol = MakeSetOutputVolumeCommand("win:speakers", 150, true);
        REQUIRE(setVol.has_value() && setVol->value == 100 && setVol->isPreview);
        auto setHostVol = MakeSetHostVolumeCommand("host-win", -10, false);
        REQUIRE(setHostVol.has_value() && setHostVol->value == 0 && !setHostVol->isPreview);
        auto togRoute = MakeToggleOutputHostRouteCommand({"host-mac", "win:speakers"});
        REQUIRE(togRoute.has_value() && togRoute->op == TrayProtocol::AudioUiOp::ToggleOutputHostRoute);
        auto discAll = MakeDisconnectAllOutputRoutesCommand("win:speakers");
        REQUIRE(discAll.has_value() && discAll->op == TrayProtocol::AudioUiOp::DisconnectAllOutputRoutes);
        REQUIRE(MakeToggleOutputMuteCommand("win:speakers").has_value());
        REQUIRE(MakeSelectFocusedOutputCommand("win:speakers").has_value());
        REQUIRE(MakeToggleHostMuteCommand("host-win").has_value());
        REQUIRE(MakeSelectActiveMicCommand("win:mic1").has_value());
        auto setMicVol = MakeSetMicVolumeCommand("win:mic1", 120, true);
        REQUIRE(setMicVol.has_value() && setMicVol->value == 100 && setMicVol->isPreview);
        REQUIRE(MakeToggleMicMuteCommand("win:mic1").has_value());
        REQUIRE(MakeToggleMicReceiverCommand("host-mac").has_value());
        auto masterVol = MakeSetMasterOutputVolumeCommand(-5, true);
        REQUIRE(masterVol.op == TrayProtocol::AudioUiOp::SetMasterOutputVolume && masterVol.value == 0 && masterVol.isPreview);
        REQUIRE(MakeToggleMasterOutputMuteCommand().op == TrayProtocol::AudioUiOp::ToggleMasterOutputMute);

        // Edge cases: duplicate names with empty hostShortName fallback, stray routed bit, empty focused fallback, all offline
        {
            auto edgeSnap = std::make_unique<TrayProtocol::Snapshot>();
            edgeSnap->audioHostCount = 1;
            CopyAscii(edgeSnap->audioHosts[0].hostId, "h-1");
            CopyAscii(edgeSnap->audioHosts[0].name, "PrimaryBox");
            edgeSnap->audioHosts[0].volume = 100;
            edgeSnap->audioHosts[0].online = true;

            edgeSnap->audioOutputCount = 2;
            CopyAscii(edgeSnap->audioOutputs[0].globalId, "o-1");
            CopyAscii(edgeSnap->audioOutputs[0].hostId, "h-1");
            CopyAscii(edgeSnap->audioOutputs[0].name, "HDMI");
            edgeSnap->audioOutputs[0].volume = 66;
            edgeSnap->audioOutputs[0].online = true;
            edgeSnap->audioOutputs[0].routedHostsMask = 0x05u; // bit2 has no host -> ignored!

            CopyAscii(edgeSnap->audioOutputs[1].globalId, "o-2");
            CopyAscii(edgeSnap->audioOutputs[1].hostId, "h-missing");
            CopyAscii(edgeSnap->audioOutputs[1].name, "HDMI");
            edgeSnap->audioOutputs[1].volume = 33;
            edgeSnap->audioOutputs[1].online = true;
            edgeSnap->audioOutputs[1].suspendedByDisconnect = true;
            edgeSnap->audioOutputs[1].routedHostsMask = 0x01u;

            auto const edgeView = ProjectAudioSnapshot(*edgeSnap);
            REQUIRE(edgeView.activeRoutes.size() == 2); // bit2 ignored
            REQUIRE(edgeView.focusedOutputId == "o-1"); // fallback to first online routed output
            REQUIRE(edgeView.masterVolume == 66);
            REQUIRE(edgeView.outputs[0].displayName.find(L"PrimaryBox") != std::wstring::npos);
            REQUIRE(edgeView.outputs[1].displayName.find(L"h-missing") != std::wstring::npos);
            auto const* suspendedCell = edgeView.FindMatrixCell({"h-1", "o-2"});
            REQUIRE(suspendedCell && suspendedCell->state == MatrixCellState::ConnectedMuted);

            edgeSnap->audioOutputs[0].online = false;
            edgeSnap->audioOutputs[1].online = false;
            auto const allOff = ProjectAudioSnapshot(*edgeSnap);
            REQUIRE(!allOff.hasOnlineOutput && allOff.masterVolume == 0 && !allOff.masterMuted);
        }

        // Dial instance identity (G10) & ±1% stepping
        DialInstanceKey panelDial{"quick-panel", "win:speakers", "dial-knob"};
        DialInstanceKey centerDial{"control-center", "win:speakers", "dial-knob"};
        REQUIRE(panelDial.IsValid() && centerDial.IsValid());
        REQUIRE(panelDial != centerDial);
        REQUIRE(panelDial.CanonicalKey() != centerDial.CanonicalKey());
        REQUIRE(!DialInstanceKey{"", "win:speakers", "dial"}.IsValid());
        REQUIRE(StepDialVolume(50, 1) == 51);
        REQUIRE(StepDialVolume(50, -1) == 49);
        REQUIRE(StepDialVolume(100, 1) == 100);
        REQUIRE(StepDialVolume(0, -1) == 0);
        REQUIRE(!AllowsDialScrollWheel());

        // ViewModeSwitchPlan (Audio-02): zero mutations & independent of global theme
        auto const plan = ViewModeSwitchPlan::Plan(AudioViewMode::Tape, AudioViewMode::Dial, "win:speakers");
        REQUIRE(!plan.emitsRoutingMutations);
        REQUIRE(!plan.emitsVolumeOrMuteMutations);
        REQUIRE(!plan.rebuildsAudioSession);
        REQUIRE(!plan.couplesToGlobalTheme);
        REQUIRE(plan.preservedFocusedOutputId == "win:speakers");
        REQUIRE(FromProtocolViewMode(ToProtocolViewMode(AudioViewMode::Dial)) == AudioViewMode::Dial);

        // VolumeKeyTakeoverState (A14 Windows): failure reverts to real state
        VolumeKeyTakeoverState vk{};
        vk.RequestSet(true);
        REQUIRE(vk.desiredEnabled && vk.isPending && !vk.ShowsActiveTakeover());
        vk.ApplyFailure(false, L"RegisterHotKey failed");
        REQUIRE(!vk.isPending && vk.lastOperationFailed && !vk.ShowsActiveTakeover());
        REQUIRE(vk.errorMessage == L"RegisterHotKey failed");
        vk.ApplyConfirmed(true);
        REQUIRE(!vk.lastOperationFailed && vk.ShowsActiveTakeover() && vk.errorMessage.empty());

        // D14 forward-looking sync slot hidden when all nullopt
        AudioD14SyncSlot emptyD14{};
        REQUIRE(!emptyD14.HasVisibleMetadata());
        AudioD14SyncSlot populatedD14{};
        populatedD14.latencyOffsetMs = 18;
        REQUIRE(populatedD14.HasVisibleMetadata());
        AudioD14SyncSlot btOnly{};
        btOnly.btCalibration = BluetoothCalibrationState::Calibrated;
        REQUIRE(btOnly.HasVisibleMetadata());
        AudioD14SyncSlot soloOnly{};
        soloOnly.syncMode = SoloSyncMode::SoloOutput;
        REQUIRE(soloOnly.HasVisibleMetadata());
    }

    // =========================================================================
    // 4. M6 Audio: Mic Dispatch (G03) & HUD / Headphone Protection (A15)
    // =========================================================================
    void TestMicDispatchAndHudProtection()
    {
        using namespace UIP4AudioSettings;

        // G03: Replacement host at the SAME slot index NEVER inherits mic authorization
        AudioMicDispatchPolicy policy;
        policy.SelectMic("win:mic1", true, false);
        REQUIRE(policy.SelectedMicId() == "win:mic1");
        REQUIRE(policy.CapturingMicId() == "win:mic1");

        REQUIRE(!policy.SetReceiverAuthorized("", true));
        REQUIRE(policy.SetReceiverAuthorized("host-mac-old", true));
        REQUIRE(policy.SetReceiverAuthorized("host-linux-a", true));

        AudioHostView oldMac{};
        oldMac.hostId = "host-mac-old";
        oldMac.online = true;
        oldMac.hasVirtualMicSink = true;
        oldMac.slotIndex = 0;

        AudioHostView linuxHost{};
        linuxHost.hostId = "host-linux-a";
        linuxHost.online = true;
        linuxHost.hasVirtualMicSink = true;
        linuxHost.slotIndex = 1;

        policy.ReconcileReceivers({oldMac, linuxHost}, true);
        REQUIRE(policy.CanSendToHost("host-mac-old"));
        REQUIRE(policy.CanSendToHost("host-linux-a"));
        REQUIRE(!policy.HasPartialOfflineReceivers());

        // host-mac-old disconnects and brand-new host-mac-new takes slotIndex 0!
        AudioHostView newMacReplacement{};
        newMacReplacement.hostId = "host-mac-new";
        newMacReplacement.online = true;
        newMacReplacement.hasVirtualMicSink = true;
        newMacReplacement.slotIndex = 0;

        policy.ReconcileReceivers({newMacReplacement, linuxHost}, true);
        REQUIRE(!policy.IsAuthorized("host-mac-new"));
        REQUIRE(!policy.CanSendToHost("host-mac-new")); // MUST NOT inherit!
        REQUIRE(!policy.CanSendToHost("host-mac-old")); // offline -> stopped sending!
        REQUIRE(policy.CanSendToHost("host-linux-a"));
        REQUIRE(policy.HasPartialOfflineReceivers());
        REQUIRE(policy.OfflineAuthorizedHosts().size() == 1);
        REQUIRE(policy.OfflineAuthorizedHosts()[0] == "host-mac-old");

        // Muting active mic stops capturing immediately while keeping selection
        policy.SelectMic("win:mic1", true, true);
        REQUIRE(policy.SelectedMicId() == "win:mic1");
        REQUIRE(policy.CapturingMicId().empty());
        REQUIRE(!policy.CanSendToHost("host-linux-a"));

        // ReconcileFromSnapshot uses snapshot hosts & active mic without leaking authorization
        {
            auto micSnap = std::make_unique<TrayProtocol::Snapshot>();
            micSnap->audioMicCount = 1;
            CopyAscii(micSnap->audioMics[0].globalId, "win:mic1");
            micSnap->audioMics[0].isActive = true;
            micSnap->audioMics[0].online = true;
            micSnap->audioMics[0].muted = false;
            micSnap->audioHostCount = 2;
            CopyAscii(micSnap->audioHosts[0].hostId, "host-mac-new");
            micSnap->audioHosts[0].online = true;
            CopyAscii(micSnap->audioHosts[1].hostId, "host-linux-a");
            micSnap->audioHosts[1].online = true;
            policy.ReconcileFromSnapshot(*micSnap);
            REQUIRE(policy.CapturingMicId() == "win:mic1");
            REQUIRE(!policy.CanSendToHost("host-mac-new"));
            REQUIRE(policy.CanSendToHost("host-linux-a"));
        }

        // Audio-09 HUD & A15 anti-speaker-blast protection
        auto snap = std::make_unique<TrayProtocol::Snapshot>();
        snap->hudMode = TrayProtocol::HudMode::HoldToScreenOff;
        snap->hudValue = 1;
        snap->hudMax = 0; // falls back to 100
        snap->hudMuted = false;
        snap->hudRemainingSec = 2;
        snap->hudProgressPermille = 1400; // clamped to 1000
        CopyWide(snap->hudHeadline, L"\u957F\u6309\u7184\u5C4F");
        CopyWide(snap->hudSubtitle, L"\u5269\u4F59 2 \u79D2");

        HeadphoneProtectionGuard guard;
        auto const holdHud = ProjectAudioHud(*snap, guard);
        REQUIRE(holdHud.kind == AudioHudKind::HoldToScreenOff);
        REQUIRE(holdHud.maxValue == 100);
        REQUIRE(holdHud.remainingSec == 2);
        REQUIRE(holdHud.progressPermille == 1000);
        REQUIRE(!holdHud.protectionActive);
        REQUIRE(!AudioHudView::CanEmitUnmuteCommand());
        REQUIRE(!AudioHudView::CanMutateDisplayTopology());
        REQUIRE(!AudioHudView::TakesKeyboardFocus());

        // Map remaining HUD modes
        snap->hudMode = TrayProtocol::HudMode::Brightness;
        REQUIRE(ProjectAudioHud(*snap, guard).kind == AudioHudKind::Brightness);
        snap->hudMode = TrayProtocol::HudMode::InputSwitch;
        REQUIRE(ProjectAudioHud(*snap, guard).kind == AudioHudKind::InputSwitch);
        snap->hudMode = TrayProtocol::HudMode::DisplayIdentify;
        REQUIRE(ProjectAudioHud(*snap, guard).kind == AudioHudKind::DisplayIdentify);
        snap->hudMode = TrayProtocol::HudMode::DisplayIdentifyAll;
        REQUIRE(ProjectAudioHud(*snap, guard).kind == AudioHudKind::DisplayIdentifyAll);

        // Protection survives page switch, redraw, theme switch, and autoClear=false reconnect
        guard.Activate();
        guard.OnPageSwitched();
        guard.OnRedraw();
        guard.OnThemeChanged();
        guard.OnHeadphoneReconnected(false);
        REQUIRE(guard.IsActive());

        snap->hudMode = TrayProtocol::HudMode::Volume;
        snap->hudMuted = false;
        snap->hudSubtitle[0] = L'\0';
        auto const protectedHud = ProjectAudioHud(*snap, guard);
        REQUIRE(protectedHud.kind == AudioHudKind::HeadphoneDisconnectProtection);
        REQUIRE(protectedHud.protectionActive);
        REQUIRE(protectedHud.muted); // never renders falsely unmuted!
        REQUIRE(!protectedHud.subtitle.empty());

        guard.DismissAfterUserConfirm();
        REQUIRE(!guard.IsActive());
    }

    // =========================================================================
    // 5. M7 System: Permissions (G04), Startup (S02/S03), Brightness Keys (S04-S06)
    // =========================================================================
    void TestPermissionsStartupAndBrightnessKeys()
    {
        using namespace UIP4AudioSettings;

        // System-01 (G04): unified Windows permissions projection
        auto snap = std::make_unique<TrayProtocol::Snapshot>();
        snap->kvmFirewallAllowed = true;
        snap->kvmInputServiceInstalled = true;
        snap->kvmInputServiceRunning = true;
        snap->kvmInputServiceConnected = true;
        snap->kvmInputServiceUiAccess = true;
        snap->kvmInputServiceUpdateState = 1u;
        snap->kvmProcessElevated = false;

        auto const okPerm = ProjectWindowsPermissions(*snap);
        REQUIRE(!WindowsPermissionsView::EmulatesMacOnboarding());
        REQUIRE(!WindowsPermissionsView::RequestsAllPermissionsOnColdStart());
        REQUIRE(okPerm.firewallStatus == FirewallPermissionStatus::Allowed);
        REQUIRE(okPerm.inputServiceStatus == InputServicePermissionStatus::Ready);
        REQUIRE(okPerm.reportSuccess);
        REQUIRE(!okPerm.lastActionCancelledOrDenied);

        // Cancelled / denied NEVER reports success
        auto const cancelledFw = ProjectWindowsPermissions(*snap, true, false, L"UAC cancelled");
        REQUIRE(cancelledFw.firewallStatus == FirewallPermissionStatus::DeniedOrFailed);
        REQUIRE(!cancelledFw.reportSuccess);
        REQUIRE(cancelledFw.lastActionCancelledOrDenied);

        auto const cancelledSvc = ProjectWindowsPermissions(*snap, false, true, L"Service denied");
        REQUIRE(cancelledSvc.inputServiceStatus == InputServicePermissionStatus::DeniedOrFailed);
        REQUIRE(!cancelledSvc.reportSuccess);

        // UIPI blocked & UpdateRequired states
        snap->kvmUipiBlockedHint = true;
        auto const uipi = ProjectWindowsPermissions(*snap);
        REQUIRE(uipi.inputServiceStatus == InputServicePermissionStatus::UipiBlocked);
        REQUIRE(!uipi.reportSuccess);
        snap->kvmUipiBlockedHint = false;
        snap->kvmInputServiceUpdateState = 3u;
        auto const reqUpdate = ProjectWindowsPermissions(*snap);
        REQUIRE(reqUpdate.inputServiceStatus == InputServicePermissionStatus::UpdateRequired);
        REQUIRE(!reqUpdate.reportSuccess);
        snap->kvmInputServiceUpdateState = 2u;
        auto const compatUpdate = ProjectWindowsPermissions(*snap);
        REQUIRE(compatUpdate.inputServiceStatus == InputServicePermissionStatus::UpdateAvailable);
        REQUIRE(compatUpdate.reportSuccess);

        // System-02 (S02 / S03): OS readback authoritative & Dock hidden on Windows
        WindowsStartupPrefsModel startup;
        REQUIRE(!WindowsStartupPrefsModel::ShowsMacDockPreference());
        REQUIRE(WindowsStartupPrefsModel::SupportsElevatedStartupTask());
        snap->kvmElevatedTaskInstalled = true;
        startup.SyncFromSystem(true, *snap);
        REQUIRE(startup.launchAtLoginConfirmed && startup.elevatedTaskInstalled);
        startup.RequestLaunchAtLogin(false);
        REQUIRE(startup.launchAtLoginPending && startup.launchAtLoginConfirmed);
        startup.ApplyLaunchAtLoginResult(false, false, L"Access denied");
        REQUIRE(!startup.launchAtLoginPending && !startup.launchAtLoginConfirmed && startup.lastWriteFailed);
        startup.RequestElevatedTask(true);
        startup.ApplyElevatedTaskResult(true, true);
        REQUIRE(startup.elevatedTaskInstalled && !startup.lastWriteFailed && startup.errorMessage.empty());

        // Remaining System-01 states (Busy / NotInstalled / InstalledStopped / RunningDisconnected)
        {
            auto permSnap = std::make_unique<TrayProtocol::Snapshot>();
            REQUIRE(ProjectWindowsPermissions(*permSnap).inputServiceStatus == InputServicePermissionStatus::NotInstalled);
            permSnap->kvmFirewallBusy = true;
            permSnap->kvmInputServiceBusy = true;
            auto const busyPerm = ProjectWindowsPermissions(*permSnap);
            REQUIRE(busyPerm.firewallStatus == FirewallPermissionStatus::Busy);
            REQUIRE(busyPerm.inputServiceStatus == InputServicePermissionStatus::Busy);
            REQUIRE(!busyPerm.reportSuccess);
            permSnap->kvmInputServiceBusy = false;
            permSnap->kvmInputServiceInstalled = true;
            REQUIRE(ProjectWindowsPermissions(*permSnap).inputServiceStatus == InputServicePermissionStatus::InstalledStopped);
            permSnap->kvmInputServiceRunning = true;
            REQUIRE(ProjectWindowsPermissions(*permSnap).inputServiceStatus == InputServicePermissionStatus::RunningDisconnected);
        }

        // System-03 (S04 / S05 / S06): Brightness target & isolated recorder guard
        Hotkeys::ControlTargetConfig fixedCfg{Hotkeys::ControlTargetMode::FixedMonitor, "ext:DELL-1"};
        auto const offRes = ResolveBrightnessTarget(fixedCfg, {"ext:OTHER"});
        REQUIRE(offRes.isTargetOffline && offRes.preservesSavedTarget && offRes.blocksSilentFallback);
        auto const onRes = ResolveBrightnessTarget(fixedCfg, {"ext:DELL-1"});
        REQUIRE(!onRes.isTargetOffline);

        // Modifier convention conversion (SoftKvm Ctrl=0x01, Alt=0x02 vs Hotkeys Alt=0x01, Ctrl=0x02)
        REQUIRE(ConvertSoftKvmModToHotkeyMod(kSoftKvmModCtrl) == Hotkeys::kModControl);
        REQUIRE(ConvertSoftKvmModToHotkeyMod(kSoftKvmModAlt) == Hotkeys::kModAlt);
        REQUIRE(ConvertSoftKvmModToHotkeyMod(kSoftKvmModCtrl | kSoftKvmModAlt) ==
                (Hotkeys::kModControl | Hotkeys::kModAlt));

        Hotkeys::HotkeyConfig hkCfg;
        hkCfg.SetBinding(Hotkeys::HotkeyAction::SwitchDp, Hotkeys::HotkeyBinding('1', Hotkeys::kModControl | Hotkeys::kModAlt));
        hkCfg.SetBinding(Hotkeys::HotkeyAction::BrightnessUp, Hotkeys::HotkeyBinding(Hotkeys::kVkF1 + 1u, Hotkeys::kModControl));
        BrightnessHotkeyRecorderGuard recorder(hkCfg);
        REQUIRE(BrightnessHotkeyRecorderGuard::IsIsolatedFromKvmRecorder());

        // Rejects non-brightness actions (isolated from K02 / input switch)
        REQUIRE(!recorder.BeginRecording(Hotkeys::HotkeyAction::SwitchDp));
        REQUIRE(recorder.LastError() == BrightnessHotkeyError::NotBrightnessAction);

        // Rejects conflict with KVM hotkey (SoftKvm Ctrl=0x01 + 'K') while allowing Alt+'K'
        REQUIRE(recorder.BeginRecording(Hotkeys::HotkeyAction::BrightnessDown));
        REQUIRE(recorder.CommitCandidate(Hotkeys::HotkeyBinding('K', Hotkeys::kModControl), kSoftKvmModCtrl, 'K') ==
                BrightnessHotkeyError::ConflictWithKvmHotkey);
        REQUIRE(!recorder.Config().Binding(Hotkeys::HotkeyAction::BrightnessDown).has_value());

        // System reserved hotkey rejected
        REQUIRE(recorder.CommitCandidate(Hotkeys::HotkeyBinding(Hotkeys::kVkF1 + 3u, Hotkeys::kModAlt), kSoftKvmModCtrl, 'K') ==
                BrightnessHotkeyError::SystemReserved);
        REQUIRE(recorder.CommitCandidate(Hotkeys::HotkeyBinding('L', Hotkeys::kModWin), kSoftKvmModCtrl, 'K') ==
                BrightnessHotkeyError::SystemReserved);

        // Conflict with existing BrightnessUp & SwitchDp rejected
        REQUIRE(recorder.CommitCandidate(Hotkeys::HotkeyBinding(Hotkeys::kVkF1 + 1u, Hotkeys::kModControl), kSoftKvmModCtrl, 'K') ==
                BrightnessHotkeyError::ConflictWithBrightnessKey);
        REQUIRE(recorder.CommitCandidate(Hotkeys::HotkeyBinding('1', Hotkeys::kModControl | Hotkeys::kModAlt), kSoftKvmModCtrl, 'K') ==
                BrightnessHotkeyError::ConflictWithInputSwitchKey);

        // Invalid bare non-F key rejected
        REQUIRE(recorder.CommitCandidate(Hotkeys::HotkeyBinding('A', 0u), kSoftKvmModCtrl, 'K') ==
                BrightnessHotkeyError::InvalidKey);

        // Alt+'K' does NOT falsely collide with SoftKVM Ctrl+'K'
        REQUIRE(recorder.CommitCandidate(Hotkeys::HotkeyBinding('K', Hotkeys::kModAlt), kSoftKvmModCtrl, 'K') ==
                BrightnessHotkeyError::None);
        REQUIRE(recorder.Config().Binding(Hotkeys::HotkeyAction::BrightnessDown).has_value());

        // Single Esc cancels recording preserving old binding; 3xEsc passes through!
        REQUIRE(recorder.BeginRecording(Hotkeys::HotkeyAction::BrightnessDown));
        REQUIRE(recorder.HandleEscape(false) == BrightnessRecorderEscapeResult::CancelledRecordingKeepOld);
        REQUIRE(!recorder.IsRecording());
        REQUIRE(recorder.Config().Binding(Hotkeys::HotkeyAction::BrightnessDown)->vk == 'K');

        REQUIRE(recorder.BeginRecording(Hotkeys::HotkeyAction::BrightnessDown));
        REQUIRE(recorder.HandleEscape(true) == BrightnessRecorderEscapeResult::PassthroughTripleEscReclaim);
        REQUIRE(!recorder.IsRecording());
        REQUIRE(recorder.Config().Binding(Hotkeys::HotkeyAction::BrightnessDown)->vk == 'K');

        // Empty clear works
        REQUIRE(recorder.BeginRecording(Hotkeys::HotkeyAction::BrightnessDown));
        REQUIRE(recorder.CommitCandidate(std::nullopt, kSoftKvmModCtrl, 'K') == BrightnessHotkeyError::None);
        REQUIRE(!recorder.Config().Binding(Hotkeys::HotkeyAction::BrightnessDown).has_value());

        // Registration failure feedback
        recorder.RecordRegistrationFailure(Hotkeys::HotkeyAction::BrightnessUp, L"Already registered");
        REQUIRE(recorder.HasRegistrationFailure());
        REQUIRE(recorder.LastError() == BrightnessHotkeyError::RegistrationFailed);
        recorder.ClearRegistrationFailure();
        REQUIRE(!recorder.HasRegistrationFailure());

        // S06 screen-off constraints verification via BrightnessScreenOffStateMachine
        ScreenOffConstraintSpec spec{};
        REQUIRE(spec.dimFloorPercent == 1 && spec.holdDurationMs == 3000 && spec.wakePercent == 10);
        REQUIRE(!spec.summary.empty());
        auto const verify = VerifyScreenOffConstraints();
        REQUIRE(verify.AllPassed());
    }

    // =========================================================================
    // 6. M7 System: Update Flow (S08-S10) & Diagnostics (S11 vs D27)
    // =========================================================================
    void TestUpdateFlowAndDiagnostics()
    {
        using namespace UIP4AudioSettings;

        // System-04 (S08 / S09 / S10)
        WindowsUpdateFlowModel upd(L"2.5.0");
        REQUIRE(!WindowsUpdateFlowModel::ShowsMacSignatureDegradationAlert());
        REQUIRE(upd.Phase() == UpdatePhase::Idle);

        upd.BeginCheck();
        REQUIRE(upd.Phase() == UpdatePhase::Checking && !upd.CanCancel());
        upd.FinishUpToDate();
        REQUIRE(upd.Phase() == UpdatePhase::UpToDate);

        upd.BeginCheck();
        upd.FinishAvailable(L"2.6.0", L"Notes", L"https://github.com/mokeryes/MiDisplay/releases/tag/v2.6.0");
        REQUIRE(upd.Phase() == UpdatePhase::Available);
        REQUIRE(!upd.BeginInstalling()); // cannot skip download & verify
        REQUIRE(!upd.BeginVerifying());

        REQUIRE(upd.BeginDownload());
        REQUIRE(upd.Phase() == UpdatePhase::Downloading && upd.CanCancel() && !upd.HidesCancelButton());
        upd.UpdateDownloadProgress(1000);
        REQUIRE(upd.DownloadProgressPermille() == 1000);
        REQUIRE(!upd.IsVerified()); // 100% downloaded != verified!
        REQUIRE(upd.CancelDownload());
        REQUIRE(upd.Phase() == UpdatePhase::Available && upd.DownloadProgressPermille() == 0);

        REQUIRE(upd.BeginDownload());
        upd.UpdateDownloadProgress(1000);
        REQUIRE(upd.BeginVerifying());
        REQUIRE(upd.Phase() == UpdatePhase::Verifying);
        REQUIRE(!upd.CanCancel() && upd.HidesCancelButton() && !upd.IsVerified());
        REQUIRE(!upd.CancelDownload()); // cannot cancel during verification!

        REQUIRE(upd.BeginInstalling());
        REQUIRE(upd.Phase() == UpdatePhase::Installing);
        REQUIRE(upd.IsVerified() && !upd.CanCancel() && upd.HidesCancelButton());
        REQUIRE(!upd.CancelDownload()); // cannot cancel during install!

        // Installer launch failure retains manual download link & allows retry
        upd.Fail(L"ShellExecute failed", true);
        REQUIRE(upd.Phase() == UpdatePhase::Failed);
        REQUIRE(upd.InstallerLaunchFailed());
        REQUIRE(upd.ShowsManualDownloadLink());
        REQUIRE(!upd.ManualDownloadUrl().empty());
        REQUIRE(upd.BeginDownload());
        REQUIRE(!upd.InstallerLaunchFailed() && upd.ErrorMessage().empty() && upd.CanCancel());

        // Default fallback releases URL when manualUrl omitted
        upd.FinishAvailable(L"2.6.1");
        upd.Fail(L"Network error");
        REQUIRE(upd.ShowsManualDownloadLink());
        REQUIRE(upd.ManualDownloadUrl() == kFallbackReleasesUrl);

        // System-05 (S11 vs D27)
        REQUIRE(FormatLogSize(0) == L"0 KB");
        REQUIRE(FormatLogSize(1) == L"1 KB");
        REQUIRE(FormatLogSize(2048) == L"2 KB");
        REQUIRE(FormatLogSize(1024ull * 1024ull) == L"1.0 MB");
        REQUIRE(FormatLogSize(1536ull * 1024ull) == L"1.5 MB");

        REQUIRE(!IsCompatibilityReportAction(DiagnosticActionKind::ExportLogs));
        REQUIRE(!IsCompatibilityReportAction(DiagnosticActionKind::ConfirmClearLogs));
        REQUIRE(IsCompatibilityReportAction(DiagnosticActionKind::CopyCompatibilityReportD27));
        REQUIRE(IsCompatibilityReportAction(DiagnosticActionKind::ExportCompatibilityReportD27));

        WindowsDiagnosticsModel diag(4096ull, false);
        REQUIRE(diag.FormattedLogSize() == L"4 KB");
        diag.SetVerboseLogging(true);
        REQUIRE(diag.VerboseLoggingEnabled());
        diag.RequestOpenLogDirectory();
        REQUIRE(diag.OpenDirectoryCount() == 1u);

        diag.RecordExportCancelled();
        REQUIRE(diag.LastExportOutcome() == LogExportOutcome::Cancelled);
        diag.RecordExportFailed(L"Disk full");
        REQUIRE(diag.LastExportOutcome() == LogExportOutcome::Failed && diag.LastExportError() == L"Disk full");
        diag.RecordExported(L"C:\\Logs\\export.log");
        REQUIRE(diag.LastExportOutcome() == LogExportOutcome::Exported && diag.LastExportError().empty());

        // Clear logs requires two-step confirmation; cancel never clears!
        REQUIRE(!diag.ConfirmClearLogs());
        diag.RequestClearLogs();
        REQUIRE(diag.CurrentClearState() == ClearLogsState::AwaitingConfirmation);
        diag.CancelClearLogs();
        REQUIRE(diag.CurrentClearState() == ClearLogsState::Cancelled);
        REQUIRE(diag.TotalLogBytes() == 4096ull && diag.ClearExecutionCount() == 0u);
        REQUIRE(!diag.ConfirmClearLogs());

        diag.RequestClearLogs();
        REQUIRE(diag.ConfirmClearLogs());
        REQUIRE(diag.CurrentClearState() == ClearLogsState::Cleared);
        REQUIRE(diag.TotalLogBytes() == 0ull && diag.ClearExecutionCount() == 1u);

        // D27 action does not interfere with S11 log export or clear state
        REQUIRE(!diag.RecordCompatibilityReportD27(DiagnosticActionKind::ExportLogs, true, L"wrong"));
        REQUIRE(diag.RecordCompatibilityReportD27(DiagnosticActionKind::ExportCompatibilityReportD27, true, L"Saved report.md"));
        REQUIRE(diag.LastCompatReportAction() == DiagnosticActionKind::ExportCompatibilityReportD27);
        REQUIRE(diag.LastCompatReportSucceeded());
        REQUIRE(diag.LastExportOutcome() == LogExportOutcome::Exported);
        REQUIRE(diag.CurrentClearState() == ClearLogsState::Cleared);
    }

    // =========================================================================
    // 7. Wave 4 Audit Regressions (CaptureLost Re-entry, Same-Key Rebind, Dial Wrap)
    // =========================================================================
    void TestWave4AuditRegressions()
    {
        using namespace UIP4AudioSettings;

        // P0-02: Releasing gesture BEFORE ReleasePointerCapture means synchronous OnCaptureLost is a no-op
        AudioMixerGestureMachine gm;
        REQUIRE(gm.Begin(11, "out:hp-1", 10.0, 10.0, 50));
        REQUIRE(gm.Move(11, 30.0, 10.0, 100.0) == AudioMixerGestureMachine::Outcome::StartedDrag);
        int const finalVol = gm.CurrentVolume();
        REQUIRE(finalVol == 70);
        REQUIRE(gm.Release(11) == AudioMixerGestureMachine::Outcome::EndedDrag);
        REQUIRE(gm.TargetId().empty());
        // Simulated synchronous PointerCaptureLost right after Release -> strictly None!
        REQUIRE(gm.OnCaptureLost() == AudioMixerGestureMachine::Outcome::None);
        REQUIRE(gm.CurrentPhase() == AudioMixerGestureMachine::Phase::Idle);

        // P1-04: Re-binding the exact same brightness hotkey succeeds cleanly; validation error + Esc resets recording
        Hotkeys::HotkeyConfig hkCfg;
        Hotkeys::HotkeyBinding const existingUp(Hotkeys::kVkF1 + 1u, Hotkeys::kModControl);
        hkCfg.SetBinding(Hotkeys::HotkeyAction::BrightnessUp, existingUp);
        BrightnessHotkeyRecorderGuard recorder(hkCfg);
        REQUIRE(recorder.BeginRecording(Hotkeys::HotkeyAction::BrightnessUp));
        REQUIRE(recorder.CommitCandidate(existingUp, kSoftKvmModCtrl, 'K') == BrightnessHotkeyError::None);
        REQUIRE(!recorder.IsRecording());
        REQUIRE(recorder.Config().Binding(Hotkeys::HotkeyAction::BrightnessUp) == existingUp);

        REQUIRE(recorder.BeginRecording(Hotkeys::HotkeyAction::BrightnessUp));
        REQUIRE(recorder.CommitCandidate(Hotkeys::HotkeyBinding('K', Hotkeys::kModControl), kSoftKvmModCtrl, 'K') ==
                BrightnessHotkeyError::ConflictWithKvmHotkey);
        REQUIRE(recorder.HandleEscape(false) == BrightnessRecorderEscapeResult::CancelledRecordingKeepOld);
        REQUIRE(!recorder.IsRecording());
        REQUIRE(recorder.Config().Binding(Hotkeys::HotkeyAction::BrightnessUp) == existingUp);

        // P2-01: Incremental polar angle folding never reverses sign past ±180°
        auto foldStep = [](double prevDeg, double nextDeg) noexcept {
            double d = nextDeg - prevDeg;
            while (d > 180.0) d -= 360.0;
            while (d < -180.0) d += 360.0;
            return d;
        };
        double accum = 0.0;
        double last = 170.0;
        for (double next : { -170.0, -140.0, -100.0 }) // +20, +30, +40 = +90 deg continuous clockwise
        {
            accum += foldStep(last, next);
            last = next;
        }
        REQUIRE(accum > 89.9 && accum < 90.1);
        REQUIRE(StepDialVolume(50, static_cast<int>(std::lround(accum / 2.8))) == 82);
    }
} // namespace

int main()
{
    TestBatch255Gating();
    TestAudioVisibilityGestureAndVolumeKind();
    TestAudioProjectionMatrixDialAndCommands();
    TestMicDispatchAndHudProtection();
    TestPermissionsStartupAndBrightnessKeys();
    TestUpdateFlowAndDiagnostics();
    TestWave4AuditRegressions();
    std::cout << "UIP4AudioSettings tests passed (" << g_checks << " checks)\n";
    return 0;
}
