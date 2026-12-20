// Pure C++20 cross-platform test suite for Windows UI Refactor P4a Core:
// - Batch 2 (Page::Layout) policy & ControlCenterNavState migration / L09 return-to-source
// - Platform N/A gates (D11 TopologyRebuild = false, D22 ExternalUrlProvision = false)
// - M1 Display identity & adjustments (D01-D06, D13-D15, D23-D24)
// - M1 Wireless binding, ADB draft validation, BLE pairing guard & redaction, compat report (D13-D21, D27)
// - M1 Input switching, multi-screen sync, G01 safe port learning, CCD soft-disconnect (D07-D10, D12, D25-D26)
// - M2 Layout canvas, physical size validation, local seam warp, identify & T05 calibration (L01-L09)
//
// ZERO <windows.h>, ZERO WinRT, ZERO wcscpy_s.
// Compiles & passes under:
//   clang++ -std=c++20 -Wall -Wextra -Werror -I windows windows/tests/UIP4DisplayLayoutTests.cpp

#include "UIStagedPolicy.h"
#include "UIP4DisplayLayoutModel.h"

#include <algorithm>
#include <cmath>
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

    bool Approx(double a, double b, double eps = 1e-6) noexcept
    {
        return std::fabs(a - b) <= eps;
    }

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
    // 1. Batch 2 Gate, Platform N/A Markers & L09 Return-to-Source
    // =========================================================================
    void TestBatch2GateAndL09Navigation()
    {
        using namespace UITransition;
        using Nav = UIP3Shell::ControlCenterNavState;

        // Platform N/A invariants: D11 (macOS-only) and D22 (macOS-only)
        static_assert(!UIP4DisplayLayout::kSupportsTopologyRebuild);
        static_assert(!UIP4DisplayLayout::kSupportsExternalUrlProvision);

        // Cold-start disabled
        auto cold = StagedPolicy::Parse(L"", L"", L"", L"", L"");
        REQUIRE(!cold.enabled && cold.batches == 0u);
        REQUIRE(!Nav::IsMigrated(Page::Home, cold, 255u));
        REQUIRE(!Nav::IsMigrated(Page::Layout, cold, 255u));

        // Legacy kill-switch absolute override
        auto killed = StagedPolicy::Parse(L"1", L"1", L"255", L"1", L"1");
        REQUIRE(!killed.enabled && killed.batches == 0u);
        REQUIRE(!Nav::IsMigrated(Page::Display, killed, 255u));
        REQUIRE(!Nav::IsMigrated(Page::Layout, killed, 255u));

        // Default MIDISPLAY_UI_NEW=1 -> batches == 255 (M0..M7)
        auto uiNew = StagedPolicy::Parse(L"", L"", L"", L"", L"1");
        REQUIRE(uiNew.enabled && uiNew.batches == 255u && !uiNew.candidate);
        REQUIRE(Nav::IsMigrated(Page::Home, uiNew, 7u));
        REQUIRE(Nav::IsMigrated(Page::Theme, uiNew, 7u));
        REQUIRE(Nav::IsMigrated(Page::Display, uiNew, 7u));
        REQUIRE(Nav::IsMigrated(Page::Layout, uiNew, 7u));
        REQUIRE(Nav::IsMigratedInP3(Page::Layout, uiNew, 7u));
        REQUIRE(!Nav::IsMigrated(Page::Layout, uiNew, 3u)); // Missing installed handler

        // Explicit masks disable M2 or M1+M2 independently
        auto m01 = StagedPolicy::Parse(L"", L"", L"3", L"", L"1");
        REQUIRE(m01.batches == 3u);
        REQUIRE(Nav::IsMigrated(Page::Display, m01, 7u));
        REQUIRE(!Nav::IsMigrated(Page::Layout, m01, 7u));

        auto m0 = StagedPolicy::Parse(L"", L"", L"1", L"", L"1");
        REQUIRE(m0.batches == 1u);
        REQUIRE(Nav::IsMigrated(Page::Home, m0, 7u));
        REQUIRE(!Nav::IsMigrated(Page::Display, m0, 7u));
        REQUIRE(!Nav::IsMigrated(Page::Layout, m0, 7u));

        // Batches 6..7 migrated under fullMask=255 & installed=255; explicit mask=63 falls back cleanly
        auto fullMask = StagedPolicy::Parse(L"", L"", L"255", L"1", L"1");
        auto mask63 = StagedPolicy::Parse(L"", L"", L"63", L"", L"1");
        for (Page p : {Page::Audio, Page::IO,
                       Page::Startup, Page::Keys, Page::Permissions, Page::Updates, Page::Logs})
        {
            REQUIRE(Nav::IsMigrated(p, fullMask, 255u));
            REQUIRE(!Nav::IsMigrated(p, mask63, 255u));
        }
        REQUIRE(Nav::LegacyFallbackPane(Page::Peer) == Pane::Synergy);
        REQUIRE(Nav::LegacyFallbackPane(Page::Audio) == Pane::Audio);
        REQUIRE(Nav::LegacyFallbackPane(Page::Logs) == Pane::General);

        // L09: Jump from Peer / Synergy to Layout preserving source for Return-to-Source
        Summary sum;
        sum.screens.push_back(Screen{L"external:DISP1", L"Dell 4K", true, 60, false});
        sum.selected = L"external:DISP1";

        Nav nav;
        auto peerRoute = nav.OpenExplicit(Route{Page::Peer, L"peer-mac-01"}, sum);
        REQUIRE(peerRoute == (Route{Page::Peer, L"peer-mac-01"}));

        auto layoutRoute = nav.OpenLayoutFromPeer(sum, {}, L"external:DISP1");
        REQUIRE(layoutRoute == (Route{Page::Layout, L"external:DISP1"}));
        REQUIRE(nav.CanReturnToSource());
        REQUIRE(nav.Source().has_value());
        REQUIRE(nav.Source()->route == (Route{Page::Peer, L"peer-mac-01"}));
        REQUIRE(nav.Source()->originTag == L"peer-synergy");

        auto returned = nav.ReturnToSource(sum);
        REQUIRE(returned.has_value() && *returned == (Route{Page::Peer, L"peer-mac-01"}));
        REQUIRE(!nav.CanReturnToSource());

        // Explicit peerHostId overrides current route
        auto layoutRoute2 = nav.OpenLayoutFromPeer(sum, L"peer-win-02");
        REQUIRE(layoutRoute2 == (Route{Page::Layout}));
        REQUIRE(nav.Source()->route == (Route{Page::Peer, L"peer-win-02"}));
        auto returned2 = nav.ReturnToSource(sum);
        REQUIRE(returned2.has_value() && *returned2 == (Route{Page::Peer, L"peer-win-02"}));
    }

    // =========================================================================
    // 2. M1 Display Identity, Adjustments & 3-State Capabilities (D01-D06, D23-D24)
    // =========================================================================
    void TestDisplayIdentityAdjustmentsAndCapabilities()
    {
        using namespace UIP4DisplayLayout;

        auto snap = std::make_unique<TrayProtocol::Snapshot>();
        snap->monitorCount = 4;
        snap->selectedMonitor = 1; // DDC external
        snap->backlight = 0;       // Unknown raw 0 while awake -> must become nullopt!
        snap->backlightAvailability = TrayProtocol::BacklightAvailability::Unspecified;
        snap->selectedSupportsContrast = true;
        snap->selectedContrast = 65;
        snap->selectedSupportsVolume = true;
        snap->volume = 42;
        snap->maximum = 100;
        snap->muted = false;
        snap->showAudioMixerInPanel = true;
        snap->hasBuiltinDisplay = true;
        snap->builtinBrightnessSupported = true;
        snap->builtinBrightness = 0; // Builtin WMI allows 0..100
        CopyWide(snap->builtinDisplayName, L"Laptop LCD");

        // 0: Smart online
        snap->monitors[0].backend = TrayProtocol::DisplayBackend::Smart;
        snap->monitors[0].controlTier = TrayProtocol::DisplayControlTier::Tier1Smart;
        snap->monitors[0].online = true;
        CopyAscii(snap->monitors[0].id, "smart-1");
        CopyWide(snap->monitors[0].name, L"Mi Monitor");

        // 1: External DDC online (primary)
        snap->monitors[1].backend = TrayProtocol::DisplayBackend::Ddc;
        snap->monitors[1].controlTier = TrayProtocol::DisplayControlTier::Tier2Ddc;
        snap->monitors[1].online = true;
        CopyWide(snap->monitors[1].stableKey, L"DDC-KEY-1");
        CopyWide(snap->monitors[1].name, L"Dell U2723QE");

        // 2: Alpha overlay
        snap->monitors[2].backend = TrayProtocol::DisplayBackend::SoftwareGamma;
        snap->monitors[2].controlTier = TrayProtocol::DisplayControlTier::Tier4AlphaOverlay;
        snap->monitors[2].forceAlphaOverlay = true;
        snap->monitors[2].online = true;
        CopyWide(snap->monitors[2].stableKey, L"ALPHA-KEY-2");
        CopyWide(snap->monitors[2].name, L"Overlay Display");

        // 3: Auto soft-disconnected (peer-occupied)
        snap->monitors[3].backend = TrayProtocol::DisplayBackend::Ddc;
        snap->monitors[3].online = true;
        snap->monitors[3].isAutoSoftDisconnected = true;
        CopyWide(snap->monitors[3].stableKey, L"PEER-KEY-3");
        CopyWide(snap->monitors[3].name, L"Side Display");

        snap->physicalDisplayCount = 2;
        snap->physicalDisplays[0].isPrimary = true;
        CopyWide(snap->physicalDisplays[0].stableKey, L"DDC-KEY-1");
        snap->physicalDisplays[1].isBuiltin = true;
        CopyWide(snap->physicalDisplays[1].stableKey, L"BUILTIN-LCD");

        auto identities = BuildDisplayIdentityList(*snap);
        REQUIRE(identities.size() == 5);
        REQUIRE(identities[0].kind == DisplayIdentityKind::Smart && identities[0].isOnline && !identities[0].isReadOnlyInSettings);
        REQUIRE(identities[1].kind == DisplayIdentityKind::ExternalDdc && identities[1].isPrimary && identities[1].isOnline);
        REQUIRE(identities[2].kind == DisplayIdentityKind::AlphaOverlay && identities[2].isOnline);
        REQUIRE(identities[3].kind == DisplayIdentityKind::PeerOccupied && !identities[3].isOnline && identities[3].isReadOnlyInSettings);
        REQUIRE(identities[4].kind == DisplayIdentityKind::BuiltinWmi && identities[4].isOnline && identities[4].isReadOnlyInSettings);

        // Projection with audioMixerVisible = true -> D05 hides traditional volume card
        auto projMixerOn = DisplayAdjustmentProjection::FromSnapshot(*snap);
        REQUIRE(projMixerOn.builtin.supported && projMixerOn.builtin.readOnlyInSettingsList);
        REQUIRE(projMixerOn.builtin.showInQuickPanel && projMixerOn.builtin.value == 0);
        REQUIRE(projMixerOn.builtin.ClampValue(-5) == 0 && projMixerOn.builtin.ClampValue(120) == 100);
        REQUIRE(!projMixerOn.externalBrightness.value.has_value()); // D03 unknown 0 -> nullopt
        REQUIRE(!projMixerOn.externalBrightness.canWrite());
        REQUIRE(!projMixerOn.externalBrightness.ClampWrite(50).has_value());
        REQUIRE(projMixerOn.contrast.visible() && projMixerOn.contrast.value == 65);
        REQUIRE(projMixerOn.volume.supported && projMixerOn.volume.audioMixerVisible);
        REQUIRE(!projMixerOn.volume.visibleInQuickPanel); // D05 mutual exclusion!
        REQUIRE(!projMixerOn.picture.isSmartDisplay && !projMixerOn.picture.visible()); // D06 never generic DDC!

        // Projection with audioMixerVisible = false & valid brightness 1..100
        snap->backlight = 1;
        snap->backlightAvailability = TrayProtocol::BacklightAvailability::Known;
        auto projMixerOff = DisplayAdjustmentProjection::FromSnapshot(*snap, false);
        REQUIRE(projMixerOff.externalBrightness.value == 1);
        REQUIRE(projMixerOff.externalBrightness.canWrite());
        REQUIRE(projMixerOff.externalBrightness.ClampWrite(0) == 1); // Write floor is 1!
        REQUIRE(projMixerOff.externalBrightness.ClampWrite(150) == 100);
        REQUIRE(projMixerOff.volume.visibleInQuickPanel);

        // Contrast cleared on display switch (D04)
        projMixerOff.OnDisplaySwitched(L"external:DDC-KEY-1");
        REQUIRE(projMixerOff.contrast.value == 65); // Same display: preserved
        projMixerOff.OnDisplaySwitched(L"external:OTHER");
        REQUIRE(!projMixerOff.contrast.value.has_value()); // Switched: cleared

        // Sleeping blocks external brightness writes (D03)
        snap->isScreenOff = true;
        auto projSleep = DisplayAdjustmentProjection::FromSnapshot(*snap, false);
        REQUIRE(projSleep.externalBrightness.sleeping && !projSleep.externalBrightness.canWrite());
        REQUIRE(!projSleep.externalBrightness.ClampWrite(50).has_value());
        snap->isScreenOff = false;

        // Smart display picture controls & HDR gating (D06)
        snap->selectedMonitor = 0;
        snap->isHdr = false;
        snap->pictureMode = 1;
        snap->localDimming = 2;
        auto projSmartSdr = DisplayAdjustmentProjection::FromSnapshot(*snap, false, true);
        REQUIRE(projSmartSdr.picture.isSmartDisplay && projSmartSdr.picture.visible());
        REQUIRE(projSmartSdr.picture.pictureModeEditable() && projSmartSdr.picture.localDimmingEditable());
        REQUIRE(!projSmartSdr.picture.hdrBadgeVisible());
        REQUIRE(!projSmartSdr.contrast.visible());

        snap->isHdr = true;
        auto projSmartHdr = DisplayAdjustmentProjection::FromSnapshot(*snap, false, true);
        REQUIRE(projSmartHdr.picture.hdrBadgeVisible());
        REQUIRE(!projSmartHdr.picture.pictureModeEditable() && !projSmartHdr.picture.localDimmingEditable());

        // Offline Smart display disables editing
        snap->monitors[0].online = false;
        auto projSmartOff = DisplayAdjustmentProjection::FromSnapshot(*snap, false, true);
        REQUIRE(!projSmartOff.picture.pictureModeEditable() && !projSmartOff.picture.localDimmingEditable());

        // D23 / D24: 3-state capability probe (Unknown NEVER renders as Supported!)
        CapabilityProbeState probe;
        REQUIRE(!IsConfirmedSupported(CapabilitySupport::Unknown));
        REQUIRE(!IsConfirmedSupported(CapabilitySupport::Unsupported));
        REQUIRE(IsConfirmedSupported(CapabilitySupport::Supported));

        CapabilitySet initialUnknown{};
        probe.SetSelectedDisplay(L"external:D1", TrayProtocol::DisplayControlTier::Tier2Ddc, initialUnknown, false, false);
        REQUIRE(!probe.CanShowBrightness() && !probe.CanShowContrast() && !probe.CanShowVolume());

        CapabilitySet probed{};
        probed.brightness = CapabilitySupport::Supported;
        probed.brightnessReadback = CapabilitySupport::Unsupported; // Blind write
        probed.contrast = CapabilitySupport::Supported;
        probed.volume = CapabilitySupport::Unsupported;
        probed.inputSwitch = CapabilitySupport::Supported;
        REQUIRE(probe.BeginProbe(L"external:D1"));
        REQUIRE(probe.IsProbing());
        REQUIRE(probe.CompleteProbe(L"external:D1", TrayProtocol::DisplayControlTier::Tier2Ddc, probed, true, false, false));
        REQUIRE(!probe.IsProbing() && probe.BlindWriteBrightness());
        REQUIRE(probe.CanShowBrightness() && probe.CanShowContrast() && !probe.CanShowVolume());

        // While re-probing, retain last known capabilities; ignore stale completion from another screen
        REQUIRE(probe.BeginProbe(L"external:D1"));
        REQUIRE(probe.CanShowBrightness() && probe.CanShowContrast());
        REQUIRE(!probe.CompleteProbe(L"external:WRONG", TrayProtocol::DisplayControlTier::Tier3SoftwareGamma, {}, false, true, true));
        REQUIRE(probe.IsProbing() && probe.Tier() == TrayProtocol::DisplayControlTier::Tier2Ddc);
        REQUIRE(probe.FailProbe(L"external:D1"));
        REQUIRE(!probe.IsProbing() && probe.CanShowBrightness() && probe.CanShowContrast());
        REQUIRE(!probe.CanShowPictureMode()); // Still Unknown -> never Supported!

        // Quick panel <-> detail sync for forceAlphaOverlay & hdrActive
        probe.SyncFromQuickPanelOrDetail(true, true, L"HDR active");
        REQUIRE(probe.ForceAlphaOverlay() && probe.HdrActive() && probe.SoftwareDimmingReason() == L"HDR active");
    }

    // =========================================================================
    // 3. Wireless Binding, ADB Draft, BLE Redaction & Compat Report (D13-D21, D27)
    // =========================================================================
    void TestBindingAdbBleAndCompatReport()
    {
        using namespace UIP4DisplayLayout;

        // D13 / D17: BindingTransferValidator + keyboard options + layout coordinate preservation
        BindingEndpoint extA{L"ext:A", L"Left 4K", BindingTargetKind::ExternalSmart, -600.0, 20.0, true, L"cfg-1"};
        BindingEndpoint extB{L"ext:B", L"Right 4K", BindingTargetKind::ExternalDdc, 600.0, -40.0, true, L"cfg-2"};
        BindingEndpoint extC{L"ext:C", L"Spare", BindingTargetKind::ExternalDdc, 1200.0, 0.0, false, L""};
        BindingEndpoint builtin{L"builtin:LCD", L"Built-in", BindingTargetKind::Builtin, 0.0, 0.0, false, L""};
        BindingEndpoint peerOcc{L"peer:P1", L"Peer Screen", BindingTargetKind::PeerOccupied, 1800.0, 0.0, false, L""};

        REQUIRE(!BindingTransferValidator::Validate(extA, extA).allowed);
        REQUIRE(BindingTransferValidator::Validate(extA, builtin).reason == BindingRejection::BuiltinProtected);
        REQUIRE(BindingTransferValidator::Validate(builtin, extA).reason == BindingRejection::BuiltinProtected);
        REQUIRE(BindingTransferValidator::Validate(extA, peerOcc).reason == BindingRejection::PeerOccupiedProtected);
        REQUIRE(BindingTransferValidator::Validate(extA, extB).action == BindingActionKind::Swap);
        REQUIRE(BindingTransferValidator::Validate(extA, extC).action == BindingActionKind::Transfer);
        REQUIRE(BindingTransferValidator::Validate(extC, extA).allowed);
        REQUIRE(BindingTransferValidator::CanSwapPair({extA, extB, builtin}));
        REQUIRE(!BindingTransferValidator::CanSwapPair({extA, builtin, peerOcc}));

        auto kbOpts = BindingTransferValidator::BuildKeyboardOptions(extA, {extA, extB, extC, builtin, peerOcc});
        REQUIRE(kbOpts.size() == 4); // Excludes self
        REQUIRE(kbOpts[0].targetStableKey == L"ext:B" && kbOpts[0].enabled && kbOpts[0].action == BindingActionKind::Swap);
        REQUIRE(kbOpts[1].targetStableKey == L"ext:C" && kbOpts[1].enabled && kbOpts[1].action == BindingActionKind::Transfer);
        REQUIRE(kbOpts[2].targetStableKey == L"builtin:LCD" && !kbOpts[2].enabled);
        REQUIRE(kbOpts[3].targetStableKey == L"peer:P1" && !kbOpts[3].enabled);

        // Swap config bindings MUST NEVER change physical layout coordinates!
        auto swapRes = BindingTransferValidator::ApplyConfigBindingSwap(extA, extB);
        REQUIRE(swapRes.applied);
        REQUIRE(swapRes.first.boundConfigId == L"cfg-2" && swapRes.second.boundConfigId == L"cfg-1");
        REQUIRE(Approx(swapRes.first.layoutXMm, -600.0) && Approx(swapRes.first.layoutYMm, 20.0));
        REQUIRE(Approx(swapRes.second.layoutXMm, 600.0) && Approx(swapRes.second.layoutYMm, -40.0));

        // D18: AdbDraftValidator (IPv4/host + optional port 1..65535, draft separated from committed)
        AdbDraftValidator adb;
        adb.SetDraft(L" 192.168.1.50:5555 ");
        REQUIRE(adb.HasUncommittedChanges());
        REQUIRE(!adb.Committed().has_value());
        auto c1 = adb.CommitDraft();
        REQUIRE(c1.valid && c1.normalized == L"192.168.1.50:5555" && c1.parsed.port == 5555 && c1.parsed.hasExplicitPort);
        REQUIRE(!adb.HasUncommittedChanges());

        adb.SetDraft(L"999.1.1.1:5555");
        auto bad1 = adb.CommitDraft();
        REQUIRE(!bad1.valid && bad1.error == AdbAddressError::InvalidHost);
        REQUIRE(adb.Committed()->Format() == L"192.168.1.50:5555"); // Unchanged!

        adb.SetDraft(L"192.168.1.50:0");
        REQUIRE(adb.ValidateDraft().error == AdbAddressError::PortOutOfRange);
        adb.SetDraft(L"192.168.1.50:65536");
        REQUIRE(adb.ValidateDraft().error == AdbAddressError::PortOutOfRange);
        adb.SetDraft(L"192.168.1.50:abc");
        REQUIRE(adb.ValidateDraft().error == AdbAddressError::InvalidPort);
        adb.SetDraft(L"192.168.1.50:");
        REQUIRE(adb.ValidateDraft().error == AdbAddressError::InvalidPort);
        adb.SetDraft(L"192.168.1.01");
        REQUIRE(adb.ValidateDraft().error == AdbAddressError::InvalidHost);
        adb.SetDraft(L"monitor-desk.local:65535");
        REQUIRE(adb.CommitDraft().valid && adb.Committed()->port == 65535);
        adb.SetDraft(L"monitor-02");
        REQUIRE(adb.CommitDraft().valid && !adb.Committed()->hasExplicitPort);
        adb.SetDraft(L"invalid host");
        adb.DiscardDraft();
        REQUIRE(adb.DraftText() == L"monitor-02");

        // D19 / D20 / D21: BlePairingGuard preconditions, no fake undo, token redaction & auth repair
        BlePairingGuard ble;
        auto noIp = ble.BeginAutoDeploy(std::nullopt, false);
        REQUIRE(!noIp.accepted && noIp.rejection == DeployRejection::MissingOrInvalidAdbIp);

        auto deployOk = ble.BeginAutoDeploy(adb.Committed(), true);
        REQUIRE(deployOk.accepted && ble.Phase() == DeployPhase::Deploying);
        auto dupDeploy = ble.BeginAutoDeploy(adb.Committed(), true);
        REQUIRE(!dupDeploy.accepted && dupDeploy.rejection == DeployRejection::AlreadyDeploying);
        auto undoRes = ble.RequestUndoDeploy();
        REQUIRE(!undoRes.accepted && undoRes.rejection == DeployRejection::UndoNotSupported);

        std::wstring const secret = L"S3CR3T-T0K3N-998877";
        std::wstring const rawErr = L"Deploy failed: token=" + secret + L", bare=" + secret + L" credential:\"pw1234\"";
        ble.CompleteAutoDeploy(false, rawErr, secret);
        REQUIRE(ble.Phase() == DeployPhase::Failed);
        REQUIRE(ble.DeployBanner().find(secret) == std::wstring::npos);
        REQUIRE(ble.DeployBanner().find(L"pw1234") == std::wstring::npos);
        REQUIRE(ble.DeployBanner().find(L"[REDACTED]") != std::wstring::npos);

        auto safePrev = BlePairingGuard::FormatSafePreview(L"dev-1", L"AA:BB:CC", secret);
        REQUIRE(safePrev.find(secret) == std::wstring::npos);
        REQUIRE(safePrev.find(L"[REDACTED]") != std::wstring::npos);

        ble.ReportAuthFailure(L"smart:M1", true, L"Auth rejected pairing_token=myTopSecret", L"myTopSecret");
        REQUIRE(ble.HasAuthFailure() && ble.AuthFailureTargetKey() == L"smart:M1");
        REQUIRE(ble.RepairBanner().find(L"myTopSecret") == std::wstring::npos);
        REQUIRE(!ble.BeginAuthRepair(L"smart:OTHER"));
        REQUIRE(ble.BeginAuthRepair(L"smart:M1"));
        ble.CompleteAuthRepair(L"smart:M1", false, L"Retry failed token=again999");
        REQUIRE(ble.HasAuthFailure() && ble.RepairBanner().find(L"again999") == std::wstring::npos);
        ble.CompleteAuthRepair(L"smart:M1", true);
        REQUIRE(!ble.HasAuthFailure() && ble.AuthFailureTargetKey().empty() && ble.RepairBanner().empty());

        // D27: CompatReportState distinct label + Clipboard/MarkdownFile state machine
        CompatReportState report;
        REQUIRE(CompatReportState::Label() == L"\u517C\u5BB9\u62A5\u544A");
        REQUIRE(CompatReportState::Label() != kDiagnosticLogsLabel);
        REQUIRE(report.Status() == ExportStatus::Idle);
        REQUIRE(report.BeginExport(ExportMode::Clipboard));
        REQUIRE(!report.BeginExport(ExportMode::MarkdownFile)); // Already generating
        REQUIRE(report.CompleteSuccess(L"Copied"));
        REQUIRE(report.Status() == ExportStatus::Succeeded && report.ActiveMode() == ExportMode::Clipboard);
        REQUIRE(report.BeginExport(ExportMode::MarkdownFile));
        REQUIRE(report.Cancel());
        REQUIRE(report.Status() == ExportStatus::Canceled);
        REQUIRE(report.BeginExport(ExportMode::MarkdownFile));
        REQUIRE(report.CompleteFailure(L"Write error"));
        REQUIRE(report.Status() == ExportStatus::Failed);
        report.Reset();
        REQUIRE(report.Status() == ExportStatus::Idle);
    }

    // =========================================================================
    // 4. Input Switching, Sync, G01 Safe Port Learning & CCD Soft-Disconnect
    // =========================================================================
    void TestInputSwitchG01AndPowerRecovery()
    {
        using namespace UIP4DisplayLayout;

        // D07: Smart input switch pending/confirmed
        SmartInputState smart{29, std::nullopt, 29, L"Mac"};
        smart.BeginSwitch(23);
        REQUIRE(smart.isSwitching() && smart.pendingTargetSource == 23 && smart.currentSource == 29);
        smart.ConfirmSwitch(23);
        REQUIRE(!smart.isSwitching() && smart.actualConfirmedSource == 23 && smart.currentSource == 23);

        // D08: Sync switch requires >= 2 online switchable screens
        auto sync1 = SyncSwitchPlan::Build({
            {L"smart:1", L"M1", true, true},
            {L"ext:2", L"M2", false, true},
            {L"ext:3", L"M3", true, false}
        }, 23);
        REQUIRE(!sync1.eligible && sync1.confirmedTargetKeys.size() == 1);

        auto sync2 = SyncSwitchPlan::Build({
            {L"smart:1", L"M1", true, true},
            {L"ext:2", L"M2", true, true},
            {L"ext:3", L"M3", false, true}
        }, 23);
        REQUIRE(sync2.eligible && sync2.confirmedTargetKeys.size() == 2);

        // D09: DDC proprietary opcode (LG 0xF4) & 16-bit encoding + peer relay badge
        DdcPortSpec lgPort{L"USB-C (LG)", 0xF4, 0x00D1, true, false, true};
        REQUIRE(lgPort.isOneWayWarning() && lgPort.showPeerRelayBadge());
        int const encoded = lgPort.EncodeCommandParam();
        REQUIRE(TrayProtocol::DecodeDdcInputCommandOpcode(encoded) == 0xF4);
        REQUIRE(TrayProtocol::DecodeDdcInputCommandCode(encoded) == 0x00D1);

        DdcPortSpec anchoredPort{L"DP Local", 0x60, 0x0F, false, true, false};
        REQUIRE(!anchoredPort.isOneWayWarning() && !anchoredPort.showPeerRelayBadge());

        // D25 / D26: G01 SafePortLearningController HARD INVARIANTS
        SafePortLearningController learn(10);
        auto filtered = SafePortLearningController::FilterLearningCandidates({anchoredPort, lgPort}, 0x60, 0x0F);
        REQUIRE(filtered.size() == 1 && filtered[0].vcpOpcode == 0xF4);
        REQUIRE(!SafePortLearningController::CanRemovePort(anchoredPort, 0x60, 0x0F));
        REQUIRE(SafePortLearningController::CanRemovePort(lgPort, 0x60, 0x0F));

        // Reject invalid port specs & anchored port trial (MatchesPort rejects 0x00 consistently with ValidatePortSpec)
        REQUIRE(!SafePortLearningController::ValidatePortSpec(L"ZeroOp", 0x00, 0x11).valid);
        REQUIRE(!SafePortLearningController::MatchesPort(0x00, 0x0F, 0x60, 0x0F));
        REQUIRE(!SafePortLearningController::MatchesPort(0x60, 0x0F, 0x00, 0x0F));
        REQUIRE(!SafePortLearningController::MatchesPort(0x00, 0x0F, 0x00, 0x0F));
        REQUIRE(SafePortLearningController::MatchesPort(0x60, 0x0F, 0x60, 0x0F));
        REQUIRE(SafePortLearningController::CanRemovePort(DdcPortSpec{L"ZeroOp", 0x00, 0x0F, false, false, false}, 0x60, 0x0F));
        REQUIRE(SafePortLearningController::FilterLearningCandidates(
            {DdcPortSpec{L"ZeroOp", 0x00, 0x0F, false, false, false}}, 0x60, 0x0F).size() == 1);
        TrayProtocol::SwitchDdcInputByTargetPayload defaultSwitchPayload{};
        REQUIRE(defaultSwitchPayload.isTrial == 0);
        REQUIRE(!learn.RequestTrial(L"ext:A", L"   ", 0x60, 0x11, true, 0x60, 0x0F).accepted);
        REQUIRE(!learn.RequestTrial(L"ext:A", L"TooLongLabelName1234567890", 0x60, 0x11, true, 0x60, 0x0F).accepted);
        REQUIRE(!learn.RequestTrial(L"ext:A", L"ZeroOp", 0x00, 0x11, true, 0x60, 0x0F).accepted);
        REQUIRE(!learn.RequestTrial(L"ext:A", L"ZeroCode", 0x60, 0x00, true, 0x60, 0x0F).accepted);
        auto ancReject = learn.RequestTrial(L"ext:A", L"DP", 0x60, 0x0F, true, 0x60, 0x0F);
        REQUIRE(!ancReject.accepted && !ancReject.emitsHardwareCommand);
        REQUIRE(ancReject.abortReason == SafePortLearningController::AbortReason::AnchoredPortProtected);

        // Cancel BEFORE risk confirm -> ZERO hardware commands emitted!
        auto req1 = learn.RequestTrial(L"ext:A", L"HDMI 2", 0x60, 0x12, true, 0x60, 0x0F);
        REQUIRE(req1.accepted && !req1.emitsHardwareCommand);
        REQUIRE(req1.phase == SafePortLearningController::TrialPhase::AwaitingSingleScreenRiskConfirm);
        REQUIRE(req1.binding.has_value() && req1.binding->syncInputSwitchIgnored);
        auto cancel1 = learn.CancelBeforeConfirm();
        REQUIRE(cancel1.accepted && !cancel1.emitsHardwareCommand);
        REQUIRE(cancel1.abortReason == SafePortLearningController::AbortReason::UserCanceledBeforeConfirm);
        REQUIRE(!learn.ActiveBinding().has_value());

        // Trial isolation: ignores syncInputSwitch=true, binds ONLY single screen+opcode+code+requestId
        learn.Reset();
        auto req2 = learn.RequestTrial(L"ext:A", L"LG USB-C", 0xF4, 0x01D0, true, 0x60, 0x0F);
        REQUIRE(req2.accepted && !req2.emitsHardwareCommand);
        uint64_t const id2 = req2.binding->requestId;
        // Mismatched screen/opcode/code/requestId MUST fail with 0 commands
        REQUIRE(!learn.ConfirmRiskAndStartTrial(id2 + 99, L"ext:A", 0xF4, 0x01D0, true).emitsHardwareCommand);
        REQUIRE(!learn.ConfirmRiskAndStartTrial(id2, L"ext:B", 0xF4, 0x01D0, true).emitsHardwareCommand);
        REQUIRE(!learn.ConfirmRiskAndStartTrial(id2, L"ext:A", 0x60, 0x01D0, true).emitsHardwareCommand);
        REQUIRE(!learn.ConfirmRiskAndStartTrial(id2, L"ext:A", 0xF4, 0x01D1, true).emitsHardwareCommand);
        // Exact match starts trial for ONLY ext:A, ignoring syncInputSwitch
        auto start2 = learn.ConfirmRiskAndStartTrial(id2, L"ext:A", 0xF4, 0x01D0, true);
        REQUIRE(start2.accepted && start2.emitsHardwareCommand);
        REQUIRE(start2.binding->screenStableKey == L"ext:A" && start2.binding->syncInputSwitchIgnored);
        REQUIRE(learn.RemainingSeconds() == 10);

        // Unplug bound screen mid-trial -> IMMEDIATE abort, NEVER reassigns!
        auto topoAbort = learn.HandleTopologyChange({L"ext:B", L"ext:C"});
        REQUIRE(topoAbort.phase == SafePortLearningController::TrialPhase::Aborted);
        REQUIRE(topoAbort.abortReason == SafePortLearningController::AbortReason::TargetDisconnected);
        REQUIRE(!topoAbort.emitsHardwareCommand && !learn.ActiveBinding().has_value());
        REQUIRE(!learn.ConfirmAndSave(id2, L"ext:A", 0xF4, 0x01D0).accepted);
        REQUIRE(!learn.ConfirmAndSave(id2, L"ext:B", 0xF4, 0x01D0).accepted);
        REQUIRE(!learn.SavedPort().has_value());

        // Timeout countdown expires cleanly
        learn.Reset();
        auto req3 = learn.RequestTrial(L"ext:A", L"HDMI 1", 0x60, 0x11, false, 0x60, 0x0F);
        auto start3 = learn.ConfirmRiskAndStartTrial(req3.binding->requestId, L"ext:A", 0x60, 0x11);
        REQUIRE(start3.accepted);
        REQUIRE(learn.Tick(4).remainingSeconds == 6);
        auto expired = learn.Tick(6);
        REQUIRE(expired.phase == SafePortLearningController::TrialPhase::Aborted);
        REQUIRE(expired.abortReason == SafePortLearningController::AbortReason::TimeoutExpired);
        REQUIRE(!expired.emitsHardwareCommand);

        // Cancel during trial emits 0 hardware commands
        learn.Reset();
        auto req4 = learn.RequestTrial(L"ext:A", L"HDMI 1", 0x60, 0x11, false, 0x60, 0x0F);
        learn.ConfirmRiskAndStartTrial(req4.binding->requestId, L"ext:A", 0x60, 0x11);
        auto cancel4 = learn.CancelTrial();
        REQUIRE(cancel4.accepted && !cancel4.emitsHardwareCommand);
        REQUIRE(cancel4.abortReason == SafePortLearningController::AbortReason::UserCanceledTrial);

        // Separate explicit ConfirmAndSave succeeds with exact binding match
        learn.Reset();
        auto req5 = learn.RequestTrial(L"ext:A", L"LG DP2", 0xF4, 0x0205, true, 0x60, 0x0F);
        uint64_t const id5 = req5.binding->requestId;
        // Cannot save before risk confirm!
        REQUIRE(!learn.ConfirmAndSave(id5, L"ext:A", 0xF4, 0x0205).accepted);
        learn.ConfirmRiskAndStartTrial(id5, L"ext:A", 0xF4, 0x0205, true);
        REQUIRE(learn.MarkTrialReadyToSave(id5));
        REQUIRE(!learn.ConfirmAndSave(id5, L"ext:B", 0xF4, 0x0205).accepted);
        auto saved = learn.ConfirmAndSave(id5, L"ext:A", 0xF4, 0x0205);
        REQUIRE(saved.accepted && !saved.emitsHardwareCommand);
        REQUIRE(saved.phase == SafePortLearningController::TrialPhase::Saved);
        REQUIRE(learn.SavedPort().has_value());
        REQUIRE(learn.SavedPort()->vcpOpcode == 0xF4 && learn.SavedPort()->code == 0x0205);

        // D10 / D12: Distinct screen-dark causes, last-active-screen protection & exit cleanup
        DisplayPowerRecoveryState power;
        REQUIRE(!DisplayPowerRecoveryState::CanSoftDisconnect(L"ext:A", {L"ext:A"})); // Last active screen protected!
        REQUIRE(DisplayPowerRecoveryState::CanSoftDisconnect(L"ext:A", {L"ext:A", L"ext:B"}));
        REQUIRE(!power.ApplySoftDisconnect(L"ext:A", {L"ext:A"}));
        REQUIRE(power.ApplySoftDisconnect(L"ext:A", {L"ext:A", L"ext:B"}));
        power.SetOffReason(L"ext:B", DisplayOffReason::ZeroBrightness);
        power.SetOffReason(L"ext:C", DisplayOffReason::InputSwitched);

        REQUIRE(power.Find(L"ext:A")->offReason == DisplayOffReason::SoftDisconnected);
        REQUIRE(power.Find(L"ext:B")->offReason == DisplayOffReason::ZeroBrightness);
        REQUIRE(power.Find(L"ext:C")->offReason == DisplayOffReason::InputSwitched);

        auto pending = power.PendingExitCleanupKeys();
        REQUIRE(pending.size() == 1 && pending[0] == L"ext:A");
        auto restored = power.RestoreAllOnExitOrCrash();
        REQUIRE(restored.size() == 1 && restored[0] == L"ext:A");
        REQUIRE(power.PendingExitCleanupKeys().empty());
        REQUIRE(power.Find(L"ext:A")->offReason == DisplayOffReason::None);
        // Unrelated dark reasons preserved untouched
        REQUIRE(power.Find(L"ext:B")->offReason == DisplayOffReason::ZeroBrightness);
        REQUIRE(power.Find(L"ext:C")->offReason == DisplayOffReason::InputSwitched);
    }

    // =========================================================================
    // 5. M2 Layout Canvas, Physical Size, Seam Warp, Identify & T05 Calibration
    // =========================================================================
    void TestLayoutCanvasSizeIdentifyAndCalibration()
    {
        using namespace UIP4DisplayLayout;

        // L01: Empty canvas
        LayoutCanvasEngine emptyCanvas;
        REQUIRE(emptyCanvas.Project(800.0, 400.0).isEmpty());

        // L01 / L02: Mixed DPI, negative coordinates, cross-PC, rotated 90-degree display
        CanvasDisplayItem left{L"d-left", L"mac", L"Mac Left", -600.0, -50.0, 600.0, 340.0, 1920.0, 1080.0, 0, 2.0, false, false, false, true};
        CanvasDisplayItem center{L"d-center", L"win", L"Win Center", 0.0, 0.0, 597.0, 336.0, 3840.0, 2160.0, 0, 1.5, true, true, false, true};
        CanvasDisplayItem rightRot{L"d-right", L"win", L"Side Portrait", 610.0, -100.0, 600.0, 340.0, 1440.0, 2560.0, 90, 1.25, true, false, false, false};

        REQUIRE(Approx(rightRot.EffectiveWidthMm(), 340.0) && Approx(rightRot.EffectiveHeightMm(), 600.0));

        LayoutCanvasEngine canvas;
        canvas.SetDisplays({left, center, rightRot});
        auto proj = canvas.Project(1000.0, 500.0, 20.0);
        REQUIRE(proj.displays.size() == 3);
        REQUIRE(proj.scale > 0.0);
        // Uniform scale verified across landscape & rotated portrait displays
        REQUIRE(Approx(proj.displays[0].rect.width / proj.displays[0].rect.height, 600.0 / 340.0));
        REQUIRE(Approx(proj.displays[2].rect.width / proj.displays[2].rect.height, 340.0 / 600.0));
        REQUIRE(proj.displays[2].isRotated && Approx(proj.displays[2].dpiScale, 1.25));
        // All projected coordinates non-negative inside canvas padding
        for (auto const& pd : proj.displays)
        {
            REQUIRE(pd.rect.x >= 19.99 && pd.rect.y >= 19.99);
            REQUIRE(pd.rect.x + pd.rect.width <= 980.01 && pd.rect.y + pd.rect.height <= 480.01);
        }

        // L02: Magnetic snap within 12.0 mm threshold & cancel restores exact pre-drag positions
        REQUIRE(canvas.BeginDrag(L"d-right"));
        REQUIRE(canvas.PreviewDrag(-8.0, 95.0)); // x: 610-8 = 602 -> snaps to 597 (delta 5 <= 12); y: -100+95 = -5 -> snaps to 0!
        REQUIRE(Approx(canvas.FindDisplay(L"d-right")->xMm, 597.0));
        REQUIRE(Approx(canvas.FindDisplay(L"d-right")->yMm, 0.0));
        REQUIRE(canvas.CancelDrag());
        REQUIRE(Approx(canvas.FindDisplay(L"d-right")->xMm, 610.0));
        REQUIRE(Approx(canvas.FindDisplay(L"d-right")->yMm, -100.0));

        // L02: De-overlap on release & keyboard nudge
        REQUIRE(canvas.BeginDrag(L"d-right"));
        REQUIRE(canvas.PreviewDrag(-500.0, 100.0, 0.0)); // Deliberate heavy overlap with center
        REQUIRE(LayoutCanvasEngine::Overlaps(*canvas.FindDisplay(L"d-right"), *canvas.FindDisplay(L"d-center")));
        REQUIRE(canvas.CommitDrag());
        REQUIRE(!LayoutCanvasEngine::Overlaps(*canvas.FindDisplay(L"d-right"), *canvas.FindDisplay(L"d-center")));
        REQUIRE(!LayoutCanvasEngine::Overlaps(*canvas.FindDisplay(L"d-right"), *canvas.FindDisplay(L"d-left")));

        double const beforeNudgeX = canvas.FindDisplay(L"d-left")->xMm;
        REQUIRE(canvas.KeyboardNudge(L"d-left", -1.0, 0.0, 15.0));
        REQUIRE(Approx(canvas.FindDisplay(L"d-left")->xMm, beforeNudgeX - 15.0));

        // Read-only mode (for Shell-06 Overview) rejects all mutations
        LayoutCanvasEngine roCanvas(true);
        roCanvas.SetDisplays({center, rightRot});
        REQUIRE(roCanvas.IsReadOnly());
        REQUIRE(!roCanvas.BeginDrag(L"d-right"));
        REQUIRE(!roCanvas.PreviewDrag(10.0, 10.0));
        REQUIRE(!roCanvas.KeyboardNudge(L"d-right", 5.0, 0.0, 1.0));
        REQUIRE(!roCanvas.CommitDrag());

        // L03: PhysicalSizeValidator (5.0..200.0 inches + Restore EDID)
        REQUIRE(!PhysicalSizeValidator::ValidateAndApplyDiagonal(4.99, 1920, 1080).valid);
        REQUIRE(!PhysicalSizeValidator::ValidateAndApplyDiagonal(200.01, 1920, 1080).valid);
        REQUIRE(!PhysicalSizeValidator::ValidateAndApplyDiagonal(27.0, 0, 1080).valid);
        auto sz27 = PhysicalSizeValidator::ValidateAndApplyDiagonal(27.0, 3840.0, 2160.0, 90, false);
        REQUIRE(sz27.valid && sz27.isManualOverride);
        REQUIRE(sz27.orientedHeightMm > sz27.orientedWidthMm);
        REQUIRE(Approx(std::hypot(sz27.orientedWidthMm, sz27.orientedHeightMm) / 25.4, 27.0));
        auto restoredEdid = PhysicalSizeValidator::RestoreEdid(597.0, 336.0);
        REQUIRE(restoredEdid.valid && !restoredEdid.isManualOverride);
        REQUIRE(Approx(restoredEdid.orientedWidthMm, 597.0) && Approx(restoredEdid.orientedHeightMm, 336.0));

        // L04: LocalSeamWarpState strictly independent of remote KVM toggle
        LocalSeamWarpState warp{};
        warp.UpdatePpiMetrics(109.0, 163.0); // ~49.5% delta
        REQUIRE(warp.recommended && warp.ppiDeltaPercent > 15.0);
        warp.SetEnabled(true);
        warp.SetRemoteKvmEnabled(true);
        REQUIRE(warp.enabled && warp.remoteKvmEnabled);
        warp.SetRemoteKvmEnabled(false);
        REQUIRE(warp.enabled && !warp.remoteKvmEnabled);

        // L05: ScreenIdentifyProjection matches selector titles/indices, click-through invariant
        auto idAll = ScreenIdentifyProjection::BuildDescriptors({left, center, rightRot});
        REQUIRE(idAll.size() == 3);
        REQUIRE(idAll[0].selectorIndex == 0 && idAll[0].displayNumber == 1 && idAll[0].title == L"Mac Left" && idAll[0].clickThrough);
        REQUIRE(idAll[2].selectorIndex == 2 && idAll[2].displayNumber == 3 && idAll[2].isPortrait && idAll[2].clickThrough);
        auto idOne = ScreenIdentifyProjection::BuildDescriptors({left, center, rightRot}, L"d-center");
        REQUIRE(idOne.size() == 1 && idOne[0].selectorIndex == 1 && idOne[0].displayNumber == 2 && idOne[0].title == L"Win Center");

        // L06 / L07 / L08 (T05): Calibration entry gate, duplicate guard & single-Esc draft-only cancel
        REQUIRE(CalibrationEntryState::Resolve(1, false, false).availability == CalibrationAvailability::InsufficientScreens);
        REQUIRE(!CalibrationEntryState::Resolve(1, false, false).canStart());
        REQUIRE(CalibrationEntryState::Resolve(2, false, true).availability == CalibrationAvailability::PeerOccupied);
        REQUIRE(CalibrationEntryState::Resolve(2, false, false).canStart());
        REQUIRE(CalibrationEntryState::Resolve(2, true, false).availability == CalibrationAvailability::LocalActive);

        CalibrationSessionModel cal;
        REQUIRE(!cal.TryStart(1, false)); // < 2 screens rejected
        REQUIRE(!cal.TryStart(2, true));  // Peer occupied rejected
        REQUIRE(cal.TryStart(2, false, {SeamPosition{L"seam:0-1", 12.5}}));
        REQUIRE(!cal.TryStart(2, false)); // Duplicate session forbidden!

        // Commit first seam adjustment
        REQUIRE(cal.BeginSeamDrag(L"seam:0-1", 12.5));
        REQUIRE(cal.IsCapturingPointer());
        REQUIRE(cal.UpdateSeamDraft(28.0));
        REQUIRE(cal.CommitSeamDrag());
        REQUIRE(!cal.IsCapturingPointer());
        REQUIRE(Approx(*cal.FindCommitted(L"seam:0-1"), 28.0));

        // T05: Second uncommitted drag -> Single Esc discards ONLY draft, preserves committed 28.0, releases capture!
        REQUIRE(cal.BeginSeamDrag(L"seam:0-1", 28.0));
        REQUIRE(cal.IsCapturingPointer());
        REQUIRE(cal.UpdateSeamDraft(99.0));
        REQUIRE(cal.HandleSingleEscape());
        REQUIRE(!cal.IsActive() && !cal.IsCapturingPointer());
        REQUIRE(!cal.DraftPosition().has_value());
        REQUIRE(cal.LastInterruptReason() == CalibrationInterruptReason::SingleEscape);
        REQUIRE(Approx(*cal.FindCommitted(L"seam:0-1"), 28.0));

        // Interrupts (Hotplug, PeerDisconnect, TripleEscape, SystemSuspend) clear draft & preserve committed
        for (auto reason : {CalibrationInterruptReason::Hotplug,
                            CalibrationInterruptReason::PeerDisconnect,
                            CalibrationInterruptReason::TripleEscape,
                            CalibrationInterruptReason::SystemSuspend})
        {
            REQUIRE(cal.TryStart(2, false, cal.CommittedPositions()));
            REQUIRE(cal.BeginSeamDrag(L"seam:0-1", 28.0));
            REQUIRE(cal.UpdateSeamDraft(-77.0));
            REQUIRE(cal.HandleInterrupt(reason));
            REQUIRE(!cal.IsActive() && !cal.IsCapturingPointer() && !cal.DraftPosition().has_value());
            REQUIRE(cal.LastInterruptReason() == reason);
            REQUIRE(Approx(*cal.FindCommitted(L"seam:0-1"), 28.0));
        }
    }
} // namespace

int main()
{
    TestBatch2GateAndL09Navigation();
    TestDisplayIdentityAdjustmentsAndCapabilities();
    TestBindingAdbBleAndCompatReport();
    TestInputSwitchG01AndPowerRecovery();
    TestLayoutCanvasSizeIdentifyAndCalibration();
    std::cout << "UIP4DisplayLayout C++20 tests passed (" << g_checks << " checks)\n";
    return 0;
}
