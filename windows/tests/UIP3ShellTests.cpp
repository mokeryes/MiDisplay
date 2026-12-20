// Pure C++20 cross-platform test suite for Windows UI Refactor P3 Core:
// - N1 Root Fix (TrayProtocol::StableKeyCapacity, FormatStableKey, Project with real CCD paths)
// - N3 Root Fix (BacklightAvailability, NormalizeScreenBrightness, default 0 non-leakage)
// - P3 Policy Evolution (MIDISPLAY_UI_NEW=1, MIDISPLAY_LEGACY_UI=1, Negotiate/Decode)
// - UITransition::Kind::SelectScreen
// - UIP3Shell Shell-01..Shell-07 state machines, EscPriorityResolver, T03 Hotplug Identity Lock
//
// ZERO <windows.h>, ZERO WinRT, ZERO wcscpy_s.
// Compiles & passes under:
//   clang++ -std=c++20 -Wall -Wextra -Werror -I windows windows/tests/UIP3ShellTests.cpp

#include "UIStagedPolicy.h"
#include "UIP3ShellModel.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <set>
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

    std::wstring MakeCcdPath(size_t targetLen, wchar_t fillChar)
    {
        std::wstring base = L"\\\\?\\DISPLAY#DELA1B2#5&1a2b3c&0&UID4352#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}";
        while (base.size() < targetLen) base.push_back(fillChar);
        base.resize(targetLen);
        return base;
    }

    // =========================================================================
    // 1. N1 Root Fix: StableKeyCapacity & FormatStableKey & Projection
    // =========================================================================
    void TestN1StableKeyAndProjection()
    {
        static_assert(TrayProtocol::StableKeyCapacity == 160);
        static_assert(std::is_trivially_copyable_v<TrayProtocol::Snapshot>);
        static_assert(std::is_standard_layout_v<TrayProtocol::Snapshot>);

        // Empty -> empty
        REQUIRE(TrayProtocol::FormatStableKey(L"").empty());

        // Verbatim for 82, 105, 127, and max verbatim 158
        for (size_t len : {size_t(82), size_t(105), size_t(127), size_t(158)})
        {
            std::wstring raw = MakeCcdPath(len, L'A');
            std::wstring formatted = TrayProtocol::FormatStableKey(raw);
            REQUIRE(formatted.size() == len);
            REQUIRE(formatted == raw);
            // Idempotent
            REQUIRE(TrayProtocol::FormatStableKey(formatted) == formatted);
        }

        // Over 158 chars (159, 180, 220) -> compacted 141-char "h64:<120>#<16hex>"
        for (size_t len : {size_t(159), size_t(180), size_t(220)})
        {
            std::wstring raw = MakeCcdPath(len, L'Z');
            std::wstring formatted = TrayProtocol::FormatStableKey(raw);
            REQUIRE(formatted.size() == 141);
            REQUIRE(formatted.starts_with(L"h64:"));
            REQUIRE(formatted[4 + 120] == L'#');
            REQUIRE(formatted.substr(4, 120) == raw.substr(0, 120));
            for (size_t i = 125; i < 141; ++i)
            {
                wchar_t const c = formatted[i];
                REQUIRE((c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f'));
            }
            // Idempotent when called again
            REQUIRE(TrayProtocol::FormatStableKey(formatted) == formatted);
        }

        // Collision resistance: identical 150-char prefix, differing only in tail after index 150
        std::wstring commonPrefix(150, L'M');
        std::wstring long1 = commonPrefix + L"SUFFIX-ALPHA-0001-EXTRA";
        std::wstring long2 = commonPrefix + L"SUFFIX-ALPHA-0002-EXTRA";
        REQUIRE(long1.size() > 158 && long2.size() > 158);
        std::wstring h1 = TrayProtocol::FormatStableKey(long1);
        std::wstring h2 = TrayProtocol::FormatStableKey(long2);
        REQUIRE(h1.size() == 141 && h2.size() == 141);
        REQUIRE(h1 != h2);
        // Deterministic repeat
        REQUIRE(TrayProtocol::FormatStableKey(long1) == h1);
        REQUIRE(TrayProtocol::FormatStableKey(long2) == h2);

        // Project with 105-char & 127-char CCD paths on external + builtin displays
        {
            auto snap = std::make_unique<TrayProtocol::Snapshot>();
            std::wstring key105 = TrayProtocol::FormatStableKey(MakeCcdPath(105, L'E'));
            std::wstring key127 = TrayProtocol::FormatStableKey(MakeCcdPath(127, L'B'));
            snap->monitorCount = 1;
            snap->selectedMonitor = 0;
            snap->backlight = 68;
            snap->backlightAvailability = TrayProtocol::BacklightAvailability::Known;
            snap->monitors[0].backend = TrayProtocol::DisplayBackend::Ddc;
            snap->monitors[0].online = true;
            CopyWide(snap->monitors[0].name, L"Dell 4K");
            CopyWide(snap->monitors[0].stableKey, key105);

            snap->hasBuiltinDisplay = true;
            snap->builtinBrightnessSupported = true;
            snap->builtinBrightness = 45;
            CopyWide(snap->builtinDisplayName, L"Built-in LCD");
            snap->physicalDisplayCount = 1;
            snap->physicalDisplays[0].isBuiltin = true;
            CopyWide(snap->physicalDisplays[0].stableKey, key127);

            auto summary = UITransition::Project(*snap);
            REQUIRE(summary.screens.size() == 2);
            REQUIRE(summary.selected == L"external:" + key105);
            REQUIRE(summary.screens[0].id == L"external:" + key105);
            REQUIRE(summary.screens[0].brightness == 68);
            REQUIRE(summary.screens[1].id == L"builtin:" + key127);
            REQUIRE(summary.screens[1].brightness == 45);
        }

        // Defensive rejection of raw unformatted overflow (159 and 160 chars)
        {
            auto snap = std::make_unique<TrayProtocol::Snapshot>();
            snap->monitorCount = 1;
            snap->selectedMonitor = 0;
            snap->backlight = 50;
            snap->backlightAvailability = TrayProtocol::BacklightAvailability::Known;
            snap->monitors[0].backend = TrayProtocol::DisplayBackend::Ddc;
            snap->monitors[0].online = true;
            CopyWide(snap->monitors[0].name, L"Overflow");

            std::wstring raw159(TrayProtocol::StableKeyCapacity - 1, L'k');
            CopyWide(snap->monitors[0].stableKey, raw159);
            auto proj159 = UITransition::Project(*snap);
            REQUIRE(proj159.selected.empty());
            REQUIRE(proj159.screens[0].id.empty());

            std::fill(std::begin(snap->monitors[0].stableKey), std::end(snap->monitors[0].stableKey), L'k');
            auto proj160 = UITransition::Project(*snap);
            REQUIRE(proj160.selected.empty());
            REQUIRE(proj160.screens[0].id.empty());
        }
    }

    // =========================================================================
    // 2. N3 Root Fix: BacklightAvailability & NormalizeScreenBrightness
    // =========================================================================
    void TestN3BrightnessNormalization()
    {
        using BA = TrayProtocol::BacklightAvailability;

        REQUIRE(UITransition::MinimumBrightness(L"builtin:LCD") == 0);
        REQUIRE(UITransition::MinimumBrightness(L"smart:A") == 1);
        REQUIRE(UITransition::MinimumBrightness(L"external:K") == 1);

        // Offline -> nullopt even if Known / sleeping
        REQUIRE(!UITransition::NormalizeScreenBrightness(L"smart:A", false, false, 50, BA::Known).has_value());
        REQUIRE(!UITransition::NormalizeScreenBrightness(L"smart:A", false, true, 0, BA::Known).has_value());

        // Sleeping & online -> 0
        REQUIRE(UITransition::NormalizeScreenBrightness(L"smart:A", true, true, 50, BA::Unknown) == 0);
        REQUIRE(UITransition::NormalizeScreenBrightness(L"external:K", true, true, 0, BA::Unspecified) == 0);

        // Unknown / Unsupported -> nullopt regardless of residual rawBrightness
        REQUIRE(!UITransition::NormalizeScreenBrightness(L"smart:A", true, false, 60, BA::Unknown).has_value());
        REQUIRE(!UITransition::NormalizeScreenBrightness(L"smart:A", true, false, 60, BA::Unsupported).has_value());
        REQUIRE(!UITransition::NormalizeScreenBrightness(L"builtin:LCD", true, false, 60, BA::Unknown).has_value());
        REQUIRE(!UITransition::NormalizeScreenBrightness(L"builtin:LCD", true, false, 60, BA::Unsupported).has_value());

        // Unspecified with 0 on non-builtin -> nullopt (KEY N3 FIX!)
        REQUIRE(!UITransition::NormalizeScreenBrightness(L"smart:A", true, false, 0, BA::Unspecified).has_value());
        REQUIRE(!UITransition::NormalizeScreenBrightness(L"external:K", true, false, 0, BA::Unspecified).has_value());

        // Unspecified with 1..100 on non-builtin -> valid (backwards-compat with legacy snapshots)
        REQUIRE(UITransition::NormalizeScreenBrightness(L"smart:A", true, false, 1, BA::Unspecified) == 1);
        REQUIRE(UITransition::NormalizeScreenBrightness(L"smart:A", true, false, 100, BA::Unspecified) == 100);

        // Known with 0 on non-builtin while !sleeping -> nullopt (non-builtin floor is 1)
        REQUIRE(!UITransition::NormalizeScreenBrightness(L"smart:A", true, false, 0, BA::Known).has_value());
        REQUIRE(!UITransition::NormalizeScreenBrightness(L"external:K", true, false, 0, BA::Known).has_value());
        REQUIRE(UITransition::NormalizeScreenBrightness(L"smart:A", true, false, 1, BA::Known) == 1);
        REQUIRE(UITransition::NormalizeScreenBrightness(L"smart:A", true, false, 100, BA::Known) == 100);
        REQUIRE(!UITransition::NormalizeScreenBrightness(L"smart:A", true, false, -1, BA::Known).has_value());
        REQUIRE(!UITransition::NormalizeScreenBrightness(L"smart:A", true, false, 101, BA::Known).has_value());

        // Builtin allows 0..100
        REQUIRE(UITransition::NormalizeScreenBrightness(L"builtin:LCD", true, false, 0, BA::Known) == 0);
        REQUIRE(UITransition::NormalizeScreenBrightness(L"builtin:LCD", true, false, 0, BA::Unspecified) == 0);
        REQUIRE(UITransition::NormalizeScreenBrightness(L"builtin:LCD", true, false, 100, BA::Known) == 100);
        REQUIRE(!UITransition::NormalizeScreenBrightness(L"builtin:LCD", true, false, -1, BA::Known).has_value());
        REQUIRE(!UITransition::NormalizeScreenBrightness(L"builtin:LCD", true, false, 101, BA::Known).has_value());

        // Default-constructed Snapshot{} with online monitor & default backlight == 0 -> nullopt!
        auto snap = std::make_unique<TrayProtocol::Snapshot>();
        snap->monitorCount = 1;
        snap->selectedMonitor = 0;
        snap->monitors[0].online = true;
        CopyAscii(snap->monitors[0].id, "M1");
        CopyWide(snap->monitors[0].name, L"Smart 1");
        auto proj = UITransition::Project(*snap);
        REQUIRE(proj.selected == L"smart:M1");
        REQUIRE(!proj.screens[0].brightness.has_value());

        // Sleeping blocks brightness write via Store::Dispatch
        snap->isScreenOff = true;
        auto sleepProj = UITransition::Project(*snap);
        REQUIRE(sleepProj.screens[0].sleeping && sleepProj.screens[0].brightness == 0);
        UITransition::Store store(1);
        REQUIRE(store.Receive(sleepProj, 1, 1));
        int writes = 0;
        auto sink = [&](UITransition::Action const&) { ++writes; return true; };
        REQUIRE(store.Dispatch(store.Issue({UITransition::Kind::Brightness, {UITransition::Page::Display, L"smart:M1"}, 50}), sink)
                == UITransition::Result::Unavailable);
        REQUIRE(writes == 0);
    }

    // =========================================================================
    // 3. P3 Policy Evolution & SelectScreen
    // =========================================================================
    void TestP3PolicyAndSelectScreen()
    {
        using namespace UITransition;

        // Default launch: 100% legacy
        auto def = StagedPolicy::Parse(L"", L"", L"", L"", L"");
        REQUIRE(!def.enabled && def.batches == 0 && !def.candidate);

        // MIDISPLAY_UI_NEW=1 without mask -> enabled, batches = 255 (M0..M7, all 15 targets)
        auto uiNew = StagedPolicy::Parse(L"", L"", L"", L"", L"1");
        REQUIRE(uiNew.enabled && uiNew.batches == 255u && !uiNew.candidate);
        REQUIRE(uiNew.Permits(Page::Home, 255u));
        REQUIRE(uiNew.Permits(Page::Theme, 255u));
        REQUIRE(uiNew.Permits(Page::Display, 255u));
        REQUIRE(uiNew.Permits(Page::Layout, 255u));
        REQUIRE(uiNew.Permits(Page::Peer, 255u));
        REQUIRE(uiNew.Permits(Page::Kvm, 255u));
        REQUIRE(uiNew.Permits(Page::Clip, 255u));
        REQUIRE(uiNew.Permits(Page::Files, 255u));
        REQUIRE(uiNew.Permits(Page::Audio, 255u));
        REQUIRE(uiNew.Permits(Page::IO, 255u));
        REQUIRE(uiNew.Permits(Page::Startup, 255u));
        REQUIRE(uiNew.Permits(Page::Keys, 255u));
        REQUIRE(uiNew.Permits(Page::Permissions, 255u));
        REQUIRE(uiNew.Permits(Page::Updates, 255u));
        REQUIRE(uiNew.Permits(Page::Logs, 255u));

        // Explicit mask still controls individual batches & rollback (63 / 75 / 223)
        auto p4bOnly = StagedPolicy::Parse(L"", L"", L"63", L"", L"1");
        REQUIRE(p4bOnly.enabled && p4bOnly.batches == 63u);
        REQUIRE(p4bOnly.Permits(Page::Files, 255u));
        REQUIRE(!p4bOnly.Permits(Page::Audio, 255u));
        REQUIRE(!p4bOnly.Permits(Page::IO, 255u));
        REQUIRE(!p4bOnly.Permits(Page::Startup, 255u));
        auto m6Mask = StagedPolicy::Parse(L"", L"", L"75", L"", L"1");
        REQUIRE(m6Mask.enabled && m6Mask.batches == 75u);
        REQUIRE(m6Mask.Permits(Page::Audio, 255u) && m6Mask.Permits(Page::IO, 255u));
        REQUIRE(!m6Mask.Permits(Page::Kvm, 255u) && !m6Mask.Permits(Page::Clip, 255u));
        REQUIRE(!m6Mask.Permits(Page::Startup, 255u) && !m6Mask.Permits(Page::Logs, 255u));
        auto m7NoM5 = StagedPolicy::Parse(L"", L"", L"223", L"", L"1");
        REQUIRE(m7NoM5.enabled && m7NoM5.batches == 223u);
        REQUIRE(m7NoM5.Permits(Page::Audio, 255u) && m7NoM5.Permits(Page::Startup, 255u));
        REQUIRE(m7NoM5.Permits(Page::Keys, 255u) && m7NoM5.Permits(Page::Permissions, 255u));
        REQUIRE(m7NoM5.Permits(Page::Updates, 255u) && m7NoM5.Permits(Page::Logs, 255u));
        REQUIRE(!m7NoM5.Permits(Page::Clip, 255u) && !m7NoM5.Permits(Page::Files, 255u));
        auto p4aOnly = StagedPolicy::Parse(L"", L"", L"7", L"", L"1");
        REQUIRE(p4aOnly.enabled && p4aOnly.batches == 7u);
        REQUIRE(p4aOnly.Permits(Page::Layout, 255u));
        REQUIRE(!p4aOnly.Permits(Page::Peer, 255u));
        auto m3Only = StagedPolicy::Parse(L"", L"", L"11", L"", L"1");
        REQUIRE(m3Only.Permits(Page::Peer, 255u) && !m3Only.Permits(Page::Layout, 255u) && !m3Only.Permits(Page::Kvm, 255u));
        auto throughM4 = StagedPolicy::Parse(L"", L"", L"31", L"", L"1");
        REQUIRE(throughM4.Permits(Page::Peer, 255u) && throughM4.Permits(Page::Kvm, 255u));
        REQUIRE(!throughM4.Permits(Page::Clip, 255u) && !throughM4.Permits(Page::Files, 255u));
        auto m3AndM5 = StagedPolicy::Parse(L"", L"", L"43", L"", L"1");
        REQUIRE(m3AndM5.Permits(Page::Peer, 255u) && m3AndM5.Permits(Page::Clip, 255u) && m3AndM5.Permits(Page::Files, 255u));
        REQUIRE(!m3AndM5.Permits(Page::Kvm, 255u));

        auto m01Only = StagedPolicy::Parse(L"", L"", L"3", L"", L"1");
        REQUIRE(m01Only.enabled && m01Only.batches == 3u);
        REQUIRE(m01Only.Permits(Page::Display, 255u));
        REQUIRE(!m01Only.Permits(Page::Layout, 255u));
        auto m0Only = StagedPolicy::Parse(L"", L"", L"1", L"", L"1");
        REQUIRE(m0Only.enabled && m0Only.batches == 1u);
        REQUIRE(m0Only.Permits(Page::Home, 255u));
        REQUIRE(!m0Only.Permits(Page::Display, 255u));
        REQUIRE(!m0Only.Permits(Page::Layout, 255u));

        // ControlCenterNavState migration gate: all 15 targets (Batches 0..7) are gated solely by policy & installed handlers
        auto allBatches = StagedPolicy::Parse(L"", L"", L"255", L"1", L"1");
        REQUIRE(UIP3Shell::ControlCenterNavState::IsMigrated(Page::Layout, uiNew, 7u));
        REQUIRE(UIP3Shell::ControlCenterNavState::IsMigratedInP3(Page::Layout, uiNew, 7u));
        REQUIRE(!UIP3Shell::ControlCenterNavState::IsMigrated(Page::Layout, uiNew, 3u));
        REQUIRE(!UIP3Shell::ControlCenterNavState::IsMigrated(Page::Layout, m01Only, 7u));
        REQUIRE(UIP3Shell::ControlCenterNavState::IsMigrated(Page::Peer, uiNew, 63u));
        REQUIRE(UIP3Shell::ControlCenterNavState::IsMigrated(Page::Kvm, uiNew, 63u));
        REQUIRE(UIP3Shell::ControlCenterNavState::IsMigrated(Page::Clip, uiNew, 63u));
        REQUIRE(UIP3Shell::ControlCenterNavState::IsMigrated(Page::Files, uiNew, 63u));
        REQUIRE(!UIP3Shell::ControlCenterNavState::IsMigrated(Page::Peer, p4aOnly, 255u));
        REQUIRE(UIP3Shell::ControlCenterNavState::IsMigrated(Page::Peer, m3Only, 255u));
        REQUIRE(!UIP3Shell::ControlCenterNavState::IsMigrated(Page::Kvm, m3Only, 255u));
        REQUIRE(UIP3Shell::ControlCenterNavState::IsMigrated(Page::Kvm, throughM4, 255u));
        REQUIRE(!UIP3Shell::ControlCenterNavState::IsMigrated(Page::Clip, throughM4, 255u));
        REQUIRE(UIP3Shell::ControlCenterNavState::IsMigrated(Page::Clip, m3AndM5, 255u));
        REQUIRE(UIP3Shell::ControlCenterNavState::IsMigrated(Page::Files, m3AndM5, 255u));
        REQUIRE(!UIP3Shell::ControlCenterNavState::IsMigrated(Page::Kvm, m3AndM5, 255u));
        REQUIRE(UIP3Shell::ControlCenterNavState::IsMigrated(Page::Audio, allBatches, 255u));
        REQUIRE(UIP3Shell::ControlCenterNavState::IsMigrated(Page::IO, allBatches, 255u));
        REQUIRE(UIP3Shell::ControlCenterNavState::IsMigrated(Page::Startup, allBatches, 255u));
        REQUIRE(UIP3Shell::ControlCenterNavState::IsMigrated(Page::Keys, allBatches, 255u));
        REQUIRE(UIP3Shell::ControlCenterNavState::IsMigrated(Page::Permissions, allBatches, 255u));
        REQUIRE(UIP3Shell::ControlCenterNavState::IsMigrated(Page::Updates, allBatches, 255u));
        REQUIRE(UIP3Shell::ControlCenterNavState::IsMigrated(Page::Logs, allBatches, 255u));
        REQUIRE(!UIP3Shell::ControlCenterNavState::IsMigrated(Page::Audio, p4bOnly, 255u));
        REQUIRE(!UIP3Shell::ControlCenterNavState::IsMigrated(Page::Startup, p4bOnly, 255u));
        REQUIRE(UIP3Shell::ControlCenterNavState::IsMigrated(Page::Audio, m6Mask, 75u));
        REQUIRE(!UIP3Shell::ControlCenterNavState::IsMigrated(Page::Audio, m6Mask, 63u));
        REQUIRE(!UIP3Shell::ControlCenterNavState::IsMigrated(Page::Startup, m6Mask, 255u));
        REQUIRE(UIP3Shell::ControlCenterNavState::IsMigrated(Page::Logs, m7NoM5, 223u));
        REQUIRE(!UIP3Shell::ControlCenterNavState::IsMigrated(Page::Logs, m7NoM5, 75u));
        REQUIRE(!UIP3Shell::ControlCenterNavState::IsMigrated(Page::Files, m7NoM5, 255u));
        REQUIRE(UIP3Shell::ControlCenterNavState::LegacyFallbackPane(Page::Peer) == Pane::Synergy);

        // MIDISPLAY_UI_NEW=1 with explicit mask & theme=1
        auto uiNewFull = StagedPolicy::Parse(L"", L"", L"255", L"1", L"1");
        REQUIRE(uiNewFull.enabled && uiNewFull.batches == 255u && uiNewFull.candidate);

        // MIDISPLAY_UI_NEW=1 with invalid mask -> batches = 0
        auto uiNewBadMask = StagedPolicy::Parse(L"", L"", L"999", L"", L"1");
        REQUIRE(uiNewBadMask.enabled && uiNewBadMask.batches == 0u);

        // MIDISPLAY_LEGACY_UI=1 unconditional kill switch overrides BOTH P1 and UI_NEW
        auto killed = StagedPolicy::Parse(L"1", L"1", L"255", L"1", L"1");
        REQUIRE(!killed.enabled && killed.batches == 0u && !killed.candidate);
        REQUIRE(!UIP3Shell::ControlCenterNavState::IsMigrated(Page::Audio, killed, 255u));
        REQUIRE(!UIP3Shell::ControlCenterNavState::IsMigrated(Page::Logs, killed, 255u));
        REQUIRE(Negotiate(killed, Hello) == 1u);

        // Negotiate / Decode round-trip for UI_NEW
        auto wire = Negotiate(uiNew, Hello);
        auto decoded = Decode(wire);
        REQUIRE(decoded.enabled && decoded.batches == 255u && !decoded.candidate);

        auto wireFull = Negotiate(uiNewFull, Hello);
        auto decodedFull = Decode(wireFull);
        REQUIRE(decodedFull.enabled && decodedFull.batches == 255u && decodedFull.candidate);

        // Store::Dispatch Kind::SelectScreen
        Store store(42);
        Summary sum;
        sum.screens.push_back(Screen{L"smart:A", L"A", true, 50, false});
        sum.screens.push_back(Screen{L"smart:B", L"B", true, 60, false});
        sum.selected = L"smart:A";
        REQUIRE(store.Receive(sum, 42, 1));
        REQUIRE(store.Revision() == 1);

        std::wstring selectedOut;
        auto sink = [&](Action const& act) {
            if (act.kind == Kind::SelectScreen) selectedOut = act.route.object;
            return true;
        };
        REQUIRE(store.Dispatch(store.Issue({Kind::SelectScreen, Route{Page::Display, L"smart:B"}}), sink) == Result::Accepted);
        REQUIRE(selectedOut == L"smart:B");
        REQUIRE(store.Dispatch(store.Issue({Kind::SelectScreen, Route{Page::Display, L"smart:NOPE"}}), sink) == Result::Unavailable);
        REQUIRE(store.Dispatch(store.Issue({Kind::SelectScreen, Route{Page::Display, L""}}), sink) == Result::Unavailable);
    }

    // =========================================================================
    // 4. Shell-01..Shell-07 & EscPriorityResolver
    // =========================================================================
    void TestShell01To07AndEsc()
    {
        using namespace UIP3Shell;

        // --- Shell-01: StatusIcon priority (active transfer > paused transfer > active KVM > displays) ---
        {
            StatusIconInput in{};
            REQUIRE(ResolveStatusIcon(in) == StatusIconKind::Offline);

            in.onlineDisplayCount = 1;
            REQUIRE(ResolveStatusIcon(in) == StatusIconKind::Online);

            in.kvmActive = true;
            in.kvmLocked = false;
            REQUIRE(ResolveStatusIcon(in) == StatusIconKind::KvmActive);

            in.kvmLocked = true;
            REQUIRE(ResolveStatusIcon(in) == StatusIconKind::KvmLocked);

            in.pausedTransferCount = 1;
            REQUIRE(ResolveStatusIcon(in) == StatusIconKind::TransferPaused);

            in.activeTransferCount = 1;
            REQUIRE(ResolveStatusIcon(in) == StatusIconKind::TransferActive);

            // Snapshot overload check
            auto snap = std::make_unique<TrayProtocol::Snapshot>();
            snap->transferCount = 2;
            snap->transfers[0].phase = 5; // Paused
            snap->transfers[1].phase = 1; // Running
            snap->kvmEnabled = true;
            snap->kvmCrossingActive = true;
            REQUIRE(ResolveStatusIcon(*snap) == StatusIconKind::TransferActive);
            snap->transfers[1].phase = 2; // Completed -> only paused remains
            REQUIRE(ResolveStatusIcon(*snap) == StatusIconKind::TransferPaused);
            snap->transfers[0].phase = 2; // Completed -> KVM wins
            REQUIRE(ResolveStatusIcon(*snap) == StatusIconKind::KvmActive);
            snap->kvmCursorLockedOnPeer = true;
            REQUIRE(ResolveStatusIcon(*snap) == StatusIconKind::KvmLocked);
        }

        // --- Shell-02 / Shell-03: QuickPanelSession (first open Screen, tab memory, idempotent Open, E06 guidance) ---
        {
            QuickPanelSession session;
            REQUIRE(!session.IsOpen());
            REQUIRE(session.Open());
            REQUIRE(session.IsOpen());
            REQUIRE(session.ActiveTab() == QuickTab::Screen);
            REQUIRE(session.OpenTransitions() == 1);

            // Idempotent Open() emits ZERO duplicate transitions/commands
            REQUIRE(!session.Open());
            REQUIRE(session.OpenTransitions() == 1);

            // Switch tab to Audio, close, reopen -> remembers Audio
            REQUIRE(session.SelectTab(QuickTab::Audio));
            REQUIRE(!session.SelectTab(QuickTab::Audio)); // idempotent
            REQUIRE(session.Close());
            REQUIRE(!session.Close()); // idempotent
            REQUIRE(session.Open());
            REQUIRE(session.ActiveTab() == QuickTab::Audio);
            REQUIRE(session.OpenTransitions() == 2);

            // Toggle closes, Toggle reopens to Audio
            REQUIRE(session.Toggle());
            REQUIRE(!session.IsOpen());
            REQUIRE(session.Toggle());
            REQUIRE(session.IsOpen() && session.ActiveTab() == QuickTab::Audio);

            // E06 EmptyDisplayGuidance & OfflineReason
            UITransition::Summary emptySum;
            auto gEmpty = session.EvaluateGuidance(emptySum);
            REQUIRE(gEmpty.kind == EmptyDisplayGuidanceKind::NoDisplaysConfigured);
            REQUIRE(!gEmpty.canAdjustBuiltin && gEmpty.canOpenDisplaySettings && gEmpty.canRefresh);

            UITransition::Summary builtinOnlySum;
            builtinOnlySum.screens.push_back(UITransition::Screen{L"builtin:LCD", L"LCD", true, 50, false});
            auto gBuiltin = session.EvaluateGuidance(builtinOnlySum);
            REQUIRE(gBuiltin.kind == EmptyDisplayGuidanceKind::BuiltinOnly);
            REQUIRE(gBuiltin.canAdjustBuiltin);

            auto gSoft = session.EvaluateGuidance(emptySum, OfflineReason::None, true, false);
            REQUIRE(gSoft.kind == EmptyDisplayGuidanceKind::AllOfflineRecoverable);
            REQUIRE(gSoft.primaryReason == OfflineReason::SoftDisconnected);
            REQUIRE(gSoft.canRestoreSoftDisconnected);

            auto gPeer = session.EvaluateGuidance(emptySum, OfflineReason::PeerOccupiedAutoYield, false, true);
            REQUIRE(gPeer.kind == EmptyDisplayGuidanceKind::AllOfflineRecoverable);
            REQUIRE(gPeer.primaryReason == OfflineReason::PeerOccupiedAutoYield);
            REQUIRE(gPeer.canRelayPullBack);
        }

        // --- Shell-04: Context menu exact section & action ordering ---
        {
            ContextMenuContext ctx{};
            ctx.visibility = {true, false, true};
            ctx.peerConnected = true;
            ctx.kvmEnabled = true;
            ctx.kvmCrossingActive = false;
            ctx.totalActiveDisplays = 2;

            auto sections = BuildContextMenuSections(ctx);
            REQUIRE(sections.size() == 3);
            REQUIRE(sections[0].kind == ContextMenuSectionKind::ModuleVisibility);
            REQUIRE(sections[1].kind == ContextMenuSectionKind::KvmAndCalibration);
            REQUIRE(sections[2].kind == ContextMenuSectionKind::AppActions);

            // Module visibility checks
            REQUIRE(sections[0].items.size() == 3);
            REQUIRE(sections[0].items[0].action == ContextMenuActionId::TogglePictureControls && sections[0].items[0].checked);
            REQUIRE(sections[0].items[1].action == ContextMenuActionId::ToggleDisplayCard && !sections[0].items[1].checked);
            REQUIRE(sections[0].items[2].action == ContextMenuActionId::ToggleAudioMixer && sections[0].items[2].checked);

            // G03: Cursor lock disabled when KVM crossing is not active
            REQUIRE(sections[1].items[0].action == ContextMenuActionId::ToggleKvmCrossing && sections[1].items[0].enabled);
            REQUIRE(sections[1].items[1].action == ContextMenuActionId::ToggleKvmCursorLock && !sections[1].items[1].enabled);
            REQUIRE(sections[1].items[2].action == ContextMenuActionId::StartOrFinishCalibration && sections[1].items[2].enabled);

            // App actions exact order: Refresh -> OpenControlCenter -> Quit
            REQUIRE(sections[2].items.size() == 3);
            REQUIRE(sections[2].items[0].action == ContextMenuActionId::Refresh);
            REQUIRE(sections[2].items[1].action == ContextMenuActionId::OpenControlCenter);
            REQUIRE(sections[2].items[2].action == ContextMenuActionId::Quit);

            // Quitting disables all actions
            ctx.isQuitting = true;
            auto quittingSections = BuildContextMenuSections(ctx);
            for (auto const& sec : quittingSections)
                for (auto const& item : sec.items)
                    REQUIRE(!item.enabled);
        }

        // --- Shell-05: ControlCenterNavState (15 targets across 7 groups, memory, explicit priority, source return, missing target) ---
        {
            REQUIRE(kControlCenterCatalog.size() == 15);
            std::set<UITransition::Page> seenPages;
            std::set<NavGroup> seenGroups;
            for (auto const& item : kControlCenterCatalog)
            {
                seenPages.insert(item.page);
                seenGroups.insert(item.group);
                REQUIRE(!item.id.empty() && !item.title.empty());
                REQUIRE(GroupForPage(item.page) == item.group);
            }
            REQUIRE(seenPages.size() == 15);
            REQUIRE(seenGroups.size() == 7);
            REQUIRE(PagesInGroup(NavGroup::Overview).size() == 1);
            REQUIRE(PagesInGroup(NavGroup::Displays).size() == 2);
            REQUIRE(PagesInGroup(NavGroup::Synergy).size() == 4);
            REQUIRE(PagesInGroup(NavGroup::Audio).size() == 2);
            REQUIRE(PagesInGroup(NavGroup::Appearance).size() == 1);
            REQUIRE(PagesInGroup(NavGroup::General).size() == 3);
            REQUIRE(PagesInGroup(NavGroup::About).size() == 2);

            UITransition::Summary sum;
            sum.screens.push_back(UITransition::Screen{L"smart:A", L"Desk A", true, 70, false});
            sum.selected = L"smart:A";

            ControlCenterNavState nav;
            // First normal open -> Home
            auto r0 = nav.OpenNormal(sum);
            REQUIRE(r0 == UITransition::Route{UITransition::Page::Home});
            REQUIRE(nav.MissingTargetNotice().empty());

            // User browses to Audio, closes, reopens normally -> remembers Audio
            nav.SelectSidebarPage(UITransition::Page::Audio, sum);
            nav.Close();
            auto r1 = nav.OpenNormal(sum);
            REQUIRE(r1 == UITransition::Route{UITransition::Page::Audio});

            // Explicit route takes priority over remembered page & records return source
            auto r2 = nav.OpenExplicit(
                UITransition::Route{UITransition::Page::Display, L"smart:A", L"brightness"},
                sum,
                ReturnSource{UITransition::Route{UITransition::Page::Audio}, L"audio-card"});
            REQUIRE(r2.page == UITransition::Page::Display && r2.object == L"smart:A");
            REQUIRE(nav.CanReturnToSource());
            REQUIRE(nav.MissingTargetNotice().empty());

            // Target disappears while viewing Display(smart:A) -> degrades to list + notice
            UITransition::Summary emptySum;
            REQUIRE(nav.ReconcileSummary(emptySum));
            REQUIRE(nav.CurrentRoute() == UITransition::Route{UITransition::Page::Display});
            REQUIRE(!nav.MissingTargetNotice().empty());

            // Return to source works
            auto returned = nav.ReturnToSource(emptySum);
            REQUIRE(returned.has_value() && *returned == UITransition::Route{UITransition::Page::Audio});
            REQUIRE(!nav.CanReturnToSource());

            // Explicit open of missing Display target immediately degrades + sets notice
            auto rMissing = nav.OpenExplicit(UITransition::Route{UITransition::Page::Display, L"smart:GONE"}, emptySum);
            REQUIRE(rMissing == UITransition::Route{UITransition::Page::Display});
            REQUIRE(!nav.MissingTargetNotice().empty());
        }

        // --- Shell-06: DesktopOverviewProjection (strictly read-only, navigation intents only) ---
        {
            UITransition::Summary sum;
            sum.screens.push_back(UITransition::Screen{L"smart:A", L"Desk A", true, 65, false});
            sum.screens.push_back(UITransition::Screen{L"external:K", L"Side", false, std::nullopt, false});
            sum.selected = L"smart:A";
            sum.connected = true;
            sum.transfers = 2;
            sum.outputs = 3;

            auto proj = DesktopOverviewProjection::FromSummary(sum, 1, 1);
            REQUIRE(proj.screens.size() == 2);
            REQUIRE(proj.screens[0].isSelected && !proj.screens[1].isSelected);
            REQUIRE(proj.hasOfflineDisplays);
            REQUIRE(!proj.isSingleMachine && !proj.isUnconfigured);
            REQUIRE(proj.activeTransferCount == 1 && proj.pausedTransferCount == 1 && proj.audioOutputCount == 3);

            REQUIRE(proj.OpenDisplayIntent(L"smart:A").route == (UITransition::Route{UITransition::Page::Display, L"smart:A"}));
            REQUIRE(proj.OpenDisplayIntent(L"smart:MISSING").route == (UITransition::Route{UITransition::Page::Display}));
            REQUIRE(proj.OpenSeamIntent().route == (UITransition::Route{UITransition::Page::Layout}));
            REQUIRE(proj.OpenHostIntent(L"host-1").route == (UITransition::Route{UITransition::Page::Peer, L"host-1"}));
            REQUIRE(proj.OpenAudioIntent().route == (UITransition::Route{UITransition::Page::Audio}));
            REQUIRE(proj.OpenTransferIntent(L"slot-1").route == (UITransition::Route{UITransition::Page::Files, L"slot-1"}));
        }

        // --- Shell-07: ThemeCenterSkeletonState & ResolvePreviewOverride (disabled pre-handshake, unlocked post-handshake, UI never writes registry) ---
        {
            auto disabledPolicy = UITransition::StagedPolicy::Parse(L"", L"", L"", L"", L"");
            auto disabledOverride = ResolvePreviewOverride(L"hybrid-neumorphism", L"dark", disabledPolicy);
            REQUIRE(!disabledOverride.isPreviewInjected);
            REQUIRE(disabledOverride.themeId == kThemeLiquidGlass);
            REQUIRE(disabledOverride.appearance == UITheme::AppearanceMode::System);

            auto enabledPolicy = UITransition::StagedPolicy::Parse(L"", L"", L"", L"", L"1");
            auto injected = ResolvePreviewOverride(L"hybrid-neumorphism", L"dark", enabledPolicy);
            REQUIRE(injected.isPreviewInjected);
            REQUIRE(injected.themeId == kThemeHybridNeumorphism);
            REQUIRE(injected.appearance == UITheme::AppearanceMode::Dark);

            // Unknown env values safely fall back
            auto fallback = ResolvePreviewOverride(L"unknown-theme", L"midnight", enabledPolicy);
            REQUIRE(!fallback.isPreviewInjected);
            REQUIRE(fallback.themeId == kThemeLiquidGlass);
            REQUIRE(fallback.appearance == UITheme::AppearanceMode::System);

            // Pre-handshake (default): liveSwitchingEnabled=false, registryWritePermitted=false
            auto skeleton = ThemeCenterSkeletonState::Create(injected, ModuleVisibilityPrefs{true, true, false});
            REQUIRE(!skeleton.liveSwitchingEnabled);
            REQUIRE(!skeleton.registryWritePermitted);
            REQUIRE(!skeleton.RequestApplyTheme()); // Blocked pre-handshake, zero registry writes
            REQUIRE(!skeleton.RequestApplyTheme(kThemeLiquidGlass));
            REQUIRE(skeleton.moduleVisibility.showAudioMixer == false);

            REQUIRE(skeleton.SetPreviewTheme(L"liquid-glass"));
            REQUIRE(!skeleton.SetPreviewTheme(L"invalid"));
            skeleton.SetPreviewAppearance(UITheme::AppearanceMode::Light);
            REQUIRE(skeleton.previewThemeId == kThemeLiquidGlass);
            REQUIRE(skeleton.previewAppearance == UITheme::AppearanceMode::Light);
            skeleton.CancelPreview();
            REQUIRE(skeleton.previewThemeId == kThemeHybridNeumorphism);
            REQUIRE(skeleton.previewAppearance == UITheme::AppearanceMode::Dark);

            // Post-P5 handshake (not read-only locked): liveSwitchingEnabled=true, registryWritePermitted STILL false!
            skeleton.SetLiveSwitchingHandshake(true, false);
            REQUIRE(skeleton.liveSwitchingEnabled);
            REQUIRE(!skeleton.registryWritePermitted);
            REQUIRE(!skeleton.RequestApplyTheme(kThemeHybridNeumorphism, UITheme::AppearanceMode::Dark)); // No-op on active
            REQUIRE(skeleton.RequestApplyTheme(kThemeLiquidGlass));
            REQUIRE(skeleton.isPreparing && skeleton.pendingThemeId == kThemeLiquidGlass);
            REQUIRE(skeleton.StatusForTheme(kThemeLiquidGlass) == ThemeItemStatus::Preparing);
            skeleton.MarkWaitingSafePoint();
            REQUIRE(skeleton.isWaitingSafePoint && skeleton.deferredMessage == kDeferredApplyMessage);
            REQUIRE(skeleton.CancelPendingSwitch());
            REQUIRE(!skeleton.isPreparing && !skeleton.isWaitingSafePoint);

            // Read-only lock disables live switching even if protocol supports it
            skeleton.SetLiveSwitchingHandshake(true, true);
            REQUIRE(!skeleton.liveSwitchingEnabled);
            REQUIRE(!skeleton.registryWritePermitted);
        }

        // --- EscPriorityResolver (INTERACTION.md §3.2 + P5 theme preview / pending switch priority) ---
        {
            EscContext all{};
            all.calibrationActive = true;
            all.systemDialogOrMenuOrImeActive = true;
            all.hotkeyRecordingActive = true;
            all.inAppTransientActive = true;
            all.hasOpenThemePreview = true;
            all.hasPendingThemeSwitch = true;
            all.quickPanelOrContextMenuOpen = true;
            all.controlCenterOpen = true;
            all.platform = EscPlatform::Windows;

            REQUIRE(EscPriorityResolver::Resolve(all) == EscAction::ExitCalibrationKeepCommitted);
            all.calibrationActive = false;
            REQUIRE(EscPriorityResolver::Resolve(all) == EscAction::DeferToNativePopupOrIme);
            all.systemDialogOrMenuOrImeActive = false;
            REQUIRE(EscPriorityResolver::Resolve(all) == EscAction::CancelHotkeyRecording);
            all.hotkeyRecordingActive = false;
            REQUIRE(EscPriorityResolver::Resolve(all) == EscAction::CancelInAppTransientOperation);
            all.inAppTransientActive = false;
            REQUIRE(EscPriorityResolver::Resolve(all) == EscAction::CloseThemePreview);
            all.hasOpenThemePreview = false;
            REQUIRE(EscPriorityResolver::Resolve(all) == EscAction::CancelPendingThemeSwitch);
            all.hasPendingThemeSwitch = false;
            REQUIRE(EscPriorityResolver::Resolve(all) == EscAction::DismissQuickPanelOrContextMenu);
            all.quickPanelOrContextMenuOpen = false;
            REQUIRE(EscPriorityResolver::Resolve(all) == EscAction::HideControlCenter);

            // macOS Control Center does not bind Esc to hide/quit
            all.platform = EscPlatform::MacOS;
            REQUIRE(EscPriorityResolver::Resolve(all) == EscAction::None);
        }
    }

    // =========================================================================
    // 5. T03 Hotplug Identity Lock (BrightnessFlowController)
    // =========================================================================
    void TestT03HotplugIdentityLock()
    {
        using namespace UIP3Shell;

        auto makeSummary = [](std::wstring id, std::wstring name, bool online, std::optional<int> brightness, bool sleeping = false) {
            UITransition::Summary s;
            s.screens.push_back(UITransition::Screen{id, name, online, brightness, sleeping});
            s.selected = id;
            return s;
        };

        // Scenario A: Same-name replacement mid-drag -> immediate cancel, ZERO writes to replacement,
        // and rediscovery of original display reloads fresh snapshot value!
        {
            BrightnessFlowController ctrl;
            auto sumA = makeSummary(L"external:KEY_A_105CHARS", L"Desk Display", true, 62);
            REQUIRE(!ctrl.HandleSummaryUpdate(sumA, 1));
            REQUIRE(ctrl.Availability() == UITheme::RangeAvailability::Available);
            REQUIRE(ctrl.DisplayValue() == 62);

            REQUIRE(ctrl.BeginDrag(L"external:KEY_A_105CHARS", sumA, 1));
            REQUIRE(ctrl.IsDragging());
            REQUIRE(ctrl.ShouldIgnoreReadback(L"external:KEY_A_105CHARS"));
            REQUIRE(!ctrl.ShouldIgnoreReadback(L"external:KEY_B_105CHARS"));

            auto prev = ctrl.Preview(80, sumA);
            REQUIRE(prev.has_value() && prev->targetId == L"external:KEY_A_105CHARS" && prev->value == 80 && prev->isPreview);
            REQUIRE(ctrl.DisplayValue() == 80);

            // Stale readback for A while dragging is ignored for display value (stays at draft 80)
            auto staleReadback = makeSummary(L"external:KEY_A_105CHARS", L"Desk Display", true, 63);
            REQUIRE(!ctrl.HandleSummaryUpdate(staleReadback, 2));
            REQUIRE(ctrl.IsDragging());
            REQUIRE(ctrl.DisplayValue() == 80);
            REQUIRE(ctrl.ConfirmedValue() == 63);

            // Mid-drag: A unplugged, B with IDENTICAL name "Desk Display" takes slot 0 & becomes selected!
            auto sumB = makeSummary(L"external:KEY_B_105CHARS", L"Desk Display", true, 40);
            REQUIRE(ctrl.HandleSummaryUpdate(sumB, 3)); // Returns true -> drag lock interrupted!
            REQUIRE(!ctrl.IsDragging());
            REQUIRE(!ctrl.LockedTargetId().has_value());
            REQUIRE(ctrl.LastEndReason() == DragEndReason::TargetReplaced);
            REQUIRE(ctrl.Availability() == UITheme::RangeAvailability::Unsupported);
            REQUIRE(!ctrl.DisplayValue().has_value());

            // Late Preview and Commit MUST emit ZERO writes to replacement B!
            REQUIRE(!ctrl.Preview(90, sumB).has_value());
            REQUIRE(!ctrl.Commit(90, DragEndReason::PointerReleased, sumB).has_value());

            // Rediscovery of A with fresh reading 77 reloads fresh value (NOT stale 62 or draft 80!)
            auto sumARediscovered = makeSummary(L"external:KEY_A_105CHARS", L"Desk Display", true, 77);
            REQUIRE(!ctrl.HandleSummaryUpdate(sumARediscovered, 4));
            REQUIRE(ctrl.Availability() == UITheme::RangeAvailability::Available);
            REQUIRE(ctrl.ConfirmedValue() == 77);
            REQUIRE(ctrl.DisplayValue() == 77);
        }

        // Scenario B: CaptureLost & Cancelled emit ZERO writes and restore confirmed value
        {
            BrightnessFlowController ctrl;
            auto sumA = makeSummary(L"smart:M1", L"Mi Display", true, 55);
            REQUIRE(ctrl.BeginDrag(L"smart:M1", sumA, 10));
            auto p = ctrl.Preview(25, sumA);
            REQUIRE(p.has_value() && p->value == 25);

            // CaptureLost -> 0 writes, restores confirmed 55
            REQUIRE(!ctrl.Commit(25, DragEndReason::CaptureLost, sumA).has_value());
            REQUIRE(!ctrl.IsDragging());
            REQUIRE(ctrl.LastEndReason() == DragEndReason::CaptureLost);
            REQUIRE(ctrl.DisplayValue() == 55);

            // Cancelled -> 0 writes
            REQUIRE(ctrl.BeginDrag(L"smart:M1", sumA, 10));
            REQUIRE(ctrl.Preview(90, sumA).has_value());
            REQUIRE(!ctrl.Commit(90, DragEndReason::Cancelled, sumA).has_value());
            REQUIRE(!ctrl.IsDragging());
            REQUIRE(ctrl.LastEndReason() == DragEndReason::Cancelled);
            REQUIRE(ctrl.DisplayValue() == 55);
        }

        // Scenario C: Going offline or sleeping mid-drag immediately cancels lock, 0 writes
        {
            BrightnessFlowController ctrl;
            auto sumOnline = makeSummary(L"smart:M1", L"Mi Display", true, 50);
            REQUIRE(ctrl.BeginDrag(L"smart:M1", sumOnline, 1));

            auto sumSleeping = makeSummary(L"smart:M1", L"Mi Display", true, 0, true);
            REQUIRE(ctrl.HandleSummaryUpdate(sumSleeping, 2));
            REQUIRE(!ctrl.IsDragging());
            REQUIRE(ctrl.LastEndReason() == DragEndReason::TargetUnavailable);
            REQUIRE(!ctrl.Commit(60, DragEndReason::PointerReleased, sumSleeping).has_value());

            REQUIRE(ctrl.BeginDrag(L"smart:M1", sumOnline, 3));
            auto sumOffline = makeSummary(L"smart:M1", L"Mi Display", false, std::nullopt, false);
            REQUIRE(ctrl.HandleSummaryUpdate(sumOffline, 4));
            REQUIRE(!ctrl.IsDragging());
            REQUIRE(ctrl.LastEndReason() == DragEndReason::TargetUnavailable);
            REQUIRE(!ctrl.Commit(60, DragEndReason::PointerReleased, sumOffline).has_value());
        }

        // Scenario D: Unknown brightness cannot start drag & never renders as 0; builtin allows 0, non-builtin clamps to 1
        {
            BrightnessFlowController ctrl;
            auto sumUnknown = makeSummary(L"smart:M1", L"Mi Display", true, std::nullopt);
            ctrl.HandleSummaryUpdate(sumUnknown, 1);
            REQUIRE(ctrl.Availability() == UITheme::RangeAvailability::Unknown);
            REQUIRE(!ctrl.DisplayValue().has_value());
            REQUIRE(!ctrl.BeginDrag(L"smart:M1", sumUnknown, 1));

            // Non-builtin clamps 0 to 1
            auto sumExt = makeSummary(L"external:K1", L"Ext", true, 20);
            REQUIRE(ctrl.BeginDrag(L"external:K1", sumExt, 2));
            auto pExt = ctrl.Preview(0, sumExt);
            REQUIRE(pExt.has_value() && pExt->value == 1);
            auto cExt = ctrl.Commit(0, DragEndReason::PointerReleased, sumExt);
            REQUIRE(cExt.has_value() && cExt->value == 1 && !cExt->isPreview);

            // Builtin allows 0
            auto sumBuiltin = makeSummary(L"builtin:LCD", L"Built-in", true, 20);
            REQUIRE(ctrl.BeginDrag(L"builtin:LCD", sumBuiltin, 3));
            auto pBuiltin = ctrl.Preview(0, sumBuiltin);
            REQUIRE(pBuiltin.has_value() && pBuiltin->value == 0);
            auto cBuiltin = ctrl.Commit(0, DragEndReason::PointerReleased, sumBuiltin);
            REQUIRE(cBuiltin.has_value() && cBuiltin->value == 0 && !cBuiltin->isPreview);

            // Wheel steps (COMPONENTS.md §4.3)
            REQUIRE(BrightnessFlowController::WheelStep(false) == 2);
            REQUIRE(BrightnessFlowController::WheelStep(true) == 1);
        }
    }

    // =========================================================================
    // 6. Wave 4 Regressions: P0-1 Target-Identity Brightness Payload & P1-2/3 History Accessors
    // =========================================================================
    void TestWave4TargetBrightnessPayloadAndHistory()
    {
        // P0-1: SetBrightnessByTargetPayload POD invariants & capacity
        static_assert(TrayProtocol::SetBrightnessByTargetId == 5);
        static_assert(std::is_trivially_copyable_v<TrayProtocol::SetBrightnessByTargetPayload>);
        static_assert(std::is_standard_layout_v<TrayProtocol::SetBrightnessByTargetPayload>);

        TrayProtocol::SetBrightnessByTargetPayload payload{};
        REQUIRE(payload.value == 0);
        REQUIRE(!payload.isPreview);
        REQUIRE(payload.targetId[0] == L'\0');

        std::wstring maxExternalId = L"external:" + std::wstring(158, L'K');
        REQUIRE(maxExternalId.size() == 167);
        REQUIRE(maxExternalId.size() + 1 <= std::size(payload.targetId));
        CopyWide(payload.targetId, maxExternalId);
        REQUIRE(UITransition::Text(payload.targetId) == maxExternalId);

        std::wstring maxBuiltinId = L"builtin:" + std::wstring(158, L'B');
        REQUIRE(maxBuiltinId.size() + 1 <= std::size(payload.targetId));
        CopyWide(payload.targetId, maxBuiltinId);
        REQUIRE(UITransition::Text(payload.targetId) == maxBuiltinId);

        // P1-2 / P1-3: Store::CanGoBack(), CanGoForward(), PeekBackRaw(), PeekForwardRaw()
        using namespace UITransition;
        Store store(77);
        Summary sumWithA;
        sumWithA.screens.push_back(Screen{L"smart:A", L"Monitor A", true, 50, false});
        sumWithA.selected = L"smart:A";
        REQUIRE(store.Receive(sumWithA, 77, 1));

        // Empty history
        REQUIRE(!store.CanGoBack());
        REQUIRE(!store.CanGoForward());
        REQUIRE(!store.PeekBackRaw().has_value());
        REQUIRE(!store.PeekForwardRaw().has_value());

        auto acceptAll = [](Action const&) { return true; };

        // Home -> Display(smart:A) -> Theme
        REQUIRE(store.Dispatch(store.Issue({Kind::Open, Route{Page::Display, L"smart:A"}}), acceptAll) == Result::Accepted);
        REQUIRE(store.CanGoBack());
        REQUIRE(!store.CanGoForward());
        REQUIRE(store.PeekBackRaw() == Route{Page::Home});

        REQUIRE(store.Dispatch(store.Issue({Kind::Open, Route{Page::Theme}}), acceptAll) == Result::Accepted);
        REQUIRE(store.CanGoBack());
        REQUIRE(!store.CanGoForward());
        REQUIRE(store.PeekBackRaw() == (Route{Page::Display, L"smart:A"}));

        // Back to Display(smart:A)
        REQUIRE(store.Dispatch(store.Issue({Kind::Back}), acceptAll) == Result::Accepted);
        REQUIRE(store.Current() == (Route{Page::Display, L"smart:A"}));
        REQUIRE(store.CanGoBack());
        REQUIRE(store.CanGoForward());
        REQUIRE(store.PeekBackRaw() == Route{Page::Home});
        REQUIRE(store.PeekForwardRaw() == Route{Page::Theme});

        // Forward back to Theme
        REQUIRE(store.Dispatch(store.Issue({Kind::Forward}), acceptAll) == Result::Accepted);
        REQUIRE(store.Current() == Route{Page::Theme});
        REQUIRE(store.CanGoBack());
        REQUIRE(!store.CanGoForward());

        // D09 skip-duplicate degradation test:
        // Build history: Display(L"") -> Display(smart:A) [current = Display(L"")] after A unplugs!
        Store storeD09(88);
        REQUIRE(storeD09.Receive(sumWithA, 88, 1));
        // Open Display(L"") -> past = [Home], current = Display(L"")
        REQUIRE(storeD09.Dispatch(storeD09.Issue({Kind::Open, Route{Page::Display}}), acceptAll) == Result::Accepted);
        // Open Display(smart:A) -> past = [Home, Display(L"")], current = Display(smart:A)
        REQUIRE(storeD09.Dispatch(storeD09.Issue({Kind::Open, Route{Page::Display, L"smart:A"}}), acceptAll) == Result::Accepted);
        // Open Display(L"") again -> past = [Home, Display(L""), Display(smart:A)], current = Display(L"")
        REQUIRE(storeD09.Dispatch(storeD09.Issue({Kind::Open, Route{Page::Display}}), acceptAll) == Result::Accepted);

        // Now unplug smart:A! Both Display(smart:A) and Display(L"") normalize to Display(L"") == current_!
        // PeekBackRaw() / CanGoBack() must skip both duplicates and find Home!
        Summary emptySum;
        REQUIRE(storeD09.Receive(emptySum, 88, 2));
        REQUIRE(storeD09.CanGoBack());
        REQUIRE(storeD09.PeekBackRaw() == Route{Page::Home});
        REQUIRE(storeD09.Dispatch(storeD09.Issue({Kind::Back}), acceptAll) == Result::Accepted);
        REQUIRE(storeD09.Current() == Route{Page::Home});
        REQUIRE(!storeD09.CanGoBack());
        REQUIRE(storeD09.CanGoForward());
        REQUIRE(storeD09.PeekForwardRaw() == Route{Page::Display});

        // Now test when ALL entries in past_ degrade to current_ (only Display(smart:A) -> Display(L"") with no Home):
        Store storeOnlyDup(99);
        REQUIRE(storeOnlyDup.Receive(sumWithA, 99, 1));
        REQUIRE(storeOnlyDup.Dispatch(storeOnlyDup.Issue({Kind::Open, Route{Page::Display, L"smart:A"}}), acceptAll) == Result::Accepted);
        // Back to Home so future = [Display(smart:A)], then unplug smart:A
        REQUIRE(storeOnlyDup.Dispatch(storeOnlyDup.Issue({Kind::Back}), acceptAll) == Result::Accepted);
        REQUIRE(storeOnlyDup.Receive(emptySum, 99, 2));
        // PeekForwardRaw preserves raw missing object ("smart:A") so caller can emit missing-target notice!
        REQUIRE(storeOnlyDup.CanGoForward());
        REQUIRE(storeOnlyDup.PeekForwardRaw() == (Route{Page::Display, L"smart:A"}));
        REQUIRE(storeOnlyDup.Dispatch(storeOnlyDup.Issue({Kind::Forward}), acceptAll) == Result::Accepted);
        REQUIRE(storeOnlyDup.Current() == Route{Page::Display});
        REQUIRE(!storeOnlyDup.CanGoForward());
    }
} // namespace

int main()
{
    TestN1StableKeyAndProjection();
    TestN3BrightnessNormalization();
    TestP3PolicyAndSelectScreen();
    TestShell01To07AndEsc();
    TestT03HotplugIdentityLock();
    TestWave4TargetBrightnessPayloadAndHistory();
    std::cout << "UIP3Shell C++20 tests passed (" << g_checks << " checks)\n";
    return 0;
}
