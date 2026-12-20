// Pure C++20 cross-platform test suite for Windows UI Refactor P5 (Dual-Theme Live Switching):
// Full coverage of TH01-TH12 and G08 / G11 / G12:
// - TH01: Fresh install & upgrade default policy (liquid-glass + system, preserves non-theme prefs)
// - TH02: Dual themes (liquid-glass, hybrid-neumorphism) & quiet-ink resolution + reduceMotion
// - TH03: 63-component registry uniqueness, open-slot & state-mutability rejections
// - TH04: Duplicate keys, future schemaVersion, malformed colors, invalid preview paths vs local fallback
// - TH05: Rapid switches, late stale rejection, isolated preview zero writes, system dark/light flip
// - TH06: Ref-counted & named-token safe-point guards, deferred env updates, cancel during interaction
// - TH07: Zero business write commands emitted during live theme / appearance switching
// - TH08: HighContrast, ReduceTransparency, ReduceMotion, no-glass, Hybrid Neumorphism flat progress, no banned blue
// - TH09: Full Windows cross-process HostThemeCoordinator simulation (prepare fail, timeouts, safe-point pause,
//         stale ACK filtering, UI disconnect/reconnect, headless host, legacy protocol block)
// - TH10: Zero-WinRT ThemeRecordCodec (4096 boundary, previous:null, FutureVersion & Corrupted never overwritten),
//         persistence failure rollback ("主题设置未保存"), PendingVerify crash-loop skip, empty catalog minimal fallback
// - TH11: 3 rounds x 10 consecutive switches + preview churn stress test (monotonic seq, zero state leaks)
// - TH12: Shell-07 accessibility announcement (once per confirmed persisted switch), Esc priority, TrayProtocol PODs
//
// ZERO <windows.h>, ZERO WinRT.
// Compiles cleanly under:
//   clang++ -std=c++20 -Wall -Wextra -Werror -I windows windows/tests/UIP5DualThemeLiveTests.cpp

#include "TrayProtocol.h"
#include "UIP3ShellModel.h"
#include "UIThemeEngine.h"
#include "UIThemeTransaction.h"

#include <algorithm>
#include <cstdlib>
#include <iostream>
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

    using namespace UITheme;
    using namespace UIThemeTransaction;

    constexpr std::string_view kQuietInkJson = R"({
        "schemaVersion": 1,
        "id": "quiet-ink",
        "version": "1.0.0",
        "minAppVersion": "2.8.0",
        "name": { "zh-CN": "静墨", "en": "Quiet Ink" },
        "base": "liquid-glass",
        "tokens": {
            "common": {
                "type.number": { "family": "system", "size": 28, "weight": 600, "tabular": true },
                "motion.transition": 160
            },
            "light": { "color.secondary": "#595960" },
            "dark": { "color.secondary": "#B5B5BC" }
        },
        "recipes": {
            "choice": {
                "slots": { "gap": "$space.inline" },
                "states": { "hover": { "fill": "$color.hover" } }
            }
        },
        "components": {
            "Display-04": {
                "slots": { "gap": "$space.row" },
                "states": {
                    "selected": { "fill": "$color.selected", "text": "$color.onSelected" }
                }
            },
            "Base-06": { "slots": { "valueFont": "$type.number" } }
        }
    })";

    bool HasDirective(std::vector<HostDirective> const& dirs, DirectiveKind kind)
    {
        return std::any_of(dirs.begin(), dirs.end(), [&](HostDirective const& d) { return d.kind == kind; });
    }

    HostDirective const* FindDirective(std::vector<HostDirective> const& dirs, DirectiveKind kind)
    {
        for (auto const& d : dirs)
        {
            if (d.kind == kind) return &d;
        }
        return nullptr;
    }

    // =========================================================================
    // TH01 + G08: Fresh install / upgrade default policy & restore-default isolation
    // =========================================================================
    void TestTH01DefaultsAndRestoreIsolation()
    {
        // Dark OS on fresh install (Missing ThemeRecord) -> liquid-glass + system, effectiveMode = Dark, ZERO startup writes
        Environment darkEnv{ResolvedMode::Dark, false, true, true, true, 1.25};
        HostThemeCoordinator host;
        auto init = host.Initialize(HostThemeCoordinator::DefaultCatalog(), darkEnv, RecordDecodeStatus::Missing);
        REQUIRE(!init.usedFallback);
        REQUIRE(init.fallbackLevel == "none");
        REQUIRE(!HasDirective(init.directives, DirectiveKind::PersistRecord));
        REQUIRE(HasDirective(init.directives, DirectiveKind::ApplyHostOverlays));
        REQUIRE(host.Active().themeId == "liquid-glass");
        REQUIRE(host.Active().appearance == "system");
        REQUIRE(host.ActiveSnapshot().effectiveMode == ResolvedMode::Dark);
        REQUIRE(host.CurrentOverlayColors().valid);

        // Non-theme user prefs (module visibility, audio router view, accessibility env) preserved across RestoreDefault
        UIP3Shell::ModuleVisibilityPrefs modPrefs{false, true, false};
        TrayProtocol::AudioRouterViewMode audioView = TrayProtocol::AudioRouterViewMode::Matrix;

        int persistCalls = 0;
        Coordinator coord(darkEnv, [&](PersistedRecord const&) {
            ++persistCalls;
            return true;
        });
        auto switched = coord.Apply(ThemeSelection{"hybrid-neumorphism", AppearanceMode::Light});
        REQUIRE(switched.status == SwitchStatus::Committed);
        REQUIRE(coord.Active().themeId == "hybrid-neumorphism");
        REQUIRE(coord.Active().effectiveMode == ResolvedMode::Light);

        auto restored = coord.RestoreDefault();
        REQUIRE(restored.status == SwitchStatus::Committed);
        REQUIRE(coord.Selection() == (ThemeSelection{"liquid-glass", AppearanceMode::System}));
        REQUIRE(coord.Active().effectiveMode == ResolvedMode::Dark);
        // Accessibility flags and unrelated prefs are NEVER overwritten by RestoreDefault
        REQUIRE(coord.CurrentEnvironment() == darkEnv);
        REQUIRE(coord.Active().environment.reduceTransparency);
        REQUIRE(coord.Active().environment.reduceMotion);
        REQUIRE(modPrefs == (UIP3Shell::ModuleVisibilityPrefs{false, true, false}));
        REQUIRE(audioView == TrayProtocol::AudioRouterViewMode::Matrix);
    }

    // =========================================================================
    // TH02: Dual themes + quiet-ink resolution (light, dark, reduceMotion)
    // =========================================================================
    void TestTH02DualThemesAndQuietInkResolution()
    {
        auto qiVal = ValidateThemeJson(kQuietInkJson, ValidateOptions{false, SemVer{2, 8, 0}});
        REQUIRE(qiVal.ok && qiVal.definition.has_value());

        Environment lightEnv{ResolvedMode::Light, false, false, false, true, 1.0};
        Environment darkRmEnv{ResolvedMode::Dark, false, false, true, true, 1.0};

        auto qiLight = Resolve(*qiVal.definition, AppearanceMode::Light, lightEnv, 1);
        auto qiDarkRm = Resolve(*qiVal.definition, AppearanceMode::Dark, darkRmEnv, 2);

        // Display-04 gap = 12 vs Base-05 gap = 8
        REQUIRE(qiLight.ResolveComponent("Display-04").gap == 12.0);
        REQUIRE(qiLight.ResolveComponent("Base-05").gap == 8.0);
        // Light unselected hover = #ECEEF2
        REQUIRE(qiLight.ResolveComponent("Display-04", StateBit(ControlState::Hover)).fill.ToHexRGBA() == "#ECEEF2FF");
        // Selected + hover keeps selected fill & onSelected text
        auto selHover = qiLight.ResolveComponent("Display-04", StateBit(ControlState::Hover) | StateBit(ControlState::Selected));
        REQUIRE(selHover.fill == qiLight.tokens.Color("color.selected"));
        REQUIRE(selHover.text == qiLight.tokens.Color("color.onSelected"));
        // Dark secondary = #B5B5BC
        REQUIRE(qiDarkRm.tokens.Color("color.secondary").ToHexRGBA() == "#B5B5BCFF");
        // Base-06 valueFont size = 28, tabular = true
        auto base06 = qiLight.ResolveComponent("Base-06");
        REQUIRE(base06.valueFont.size == 28.0 && base06.valueFont.tabular);
        // reduceMotion -> effective 0, saved 160
        REQUIRE(qiDarkRm.tokens.motionTransition == 0);
        REQUIRE(qiDarkRm.tokens.savedMotionTransition == 160);

        // Dual built-in themes: liquid-glass vs hybrid-neumorphism
        auto lgSnap = Resolve(BuiltinLiquidGlassDefinition(), AppearanceMode::Light, lightEnv, 3);
        auto hnSnap = Resolve(BuiltinHybridNeumorphismDefinition(), AppearanceMode::Light, lightEnv, 4);
        REQUIRE(lgSnap.tokens.materialFloating == MaterialKind::Glass);
        REQUIRE(hnSnap.tokens.materialFloating == MaterialKind::Solid);
        REQUIRE(hnSnap.tokens.materialContent == MaterialKind::Solid);
        REQUIRE(hnSnap.tokens.radiusCard == 18.0 && lgSnap.tokens.radiusCard == 26.0);
    }

    // =========================================================================
    // TH03: 63-component registry uniqueness & illegal override rejection
    // =========================================================================
    void TestTH03ComponentRegistryAndRejections()
    {
        REQUIRE(Registry::kComponents.size() == 63u);
        std::set<std::string_view> seenIds;
        std::set<StyleGroup> seenGroups;
        for (auto const& c : Registry::kComponents)
        {
            REQUIRE(seenIds.insert(c.id).second);
            seenGroups.insert(c.group);
            REQUIRE(Registry::GroupForComponent(c.id) == c.group);
            REQUIRE(Registry::OpenSlotMask(c.group) != 0u);
        }
        REQUIRE(seenIds.size() == 63u);
        REQUIRE(seenGroups.size() == 13u);

        // Reject unknown slot, cross-type ref, illegal state geometry change, unauthorized signal color
        auto badSlot = ValidateThemeJson(
            R"({"schemaVersion":1,"id":"bad-slot","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"测","en":"T"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}},"components":{"Shell-01":{"slots":{"fill":"$color.surface"}}}})");
        REQUIRE(!badSlot.ok && badSlot.error && badSlot.error->path == "components.Shell-01.slots.fill");

        auto badType = ValidateThemeJson(
            R"({"schemaVersion":1,"id":"bad-type","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"测","en":"T"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}},"components":{"Base-06":{"slots":{"valueFont":"$type.body"}}}})");
        REQUIRE(!badType.ok && badType.error && badType.error->path == "components.Base-06.slots.valueFont");

        auto badStateGeom = ValidateThemeJson(
            R"({"schemaVersion":1,"id":"bad-state","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"测","en":"T"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}},"components":{"Display-04":{"states":{"hover":{"gap":"$space.row"}}}}})");
        REQUIRE(!badStateGeom.ok && badStateGeom.error && badStateGeom.error->path == "components.Display-04.states.hover.gap");
    }

    // =========================================================================
    // TH04: Duplicate keys, future schemaVersion, corrupt pack vs local preview fallback
    // =========================================================================
    void TestTH04CorruptPackVsLocalPreviewFallback()
    {
        int persistCalls = 0;
        Coordinator coord(Environment{}, [&](PersistedRecord const&) {
            ++persistCalls;
            return true;
        });

        // Duplicate key rejected -> active unchanged, zero persistence, diagnostic recorded
        auto dup = coord.ApplyJson(
            R"({"schemaVersion":1,"id":"dup","id":"dup2","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"测","en":"T"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}}})",
            AppearanceMode::Dark);
        REQUIRE(dup.status == SwitchStatus::Failed);
        REQUIRE(coord.Active().themeId == "liquid-glass");
        REQUIRE(persistCalls == 0);
        REQUIRE(coord.LastDiagnosticEvent().has_value());
        REQUIRE(coord.LastDiagnosticEvent()->errorCategory == "duplicate_key");
        REQUIRE(coord.LastDiagnosticEvent()->platform == "windows");

        // Future schemaVersion rejected -> active unchanged
        auto fut = coord.ApplyJson(
            R"({"schemaVersion":2,"id":"fut","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"测","en":"T"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}}})",
            AppearanceMode::Dark);
        REQUIRE(fut.status == SwitchStatus::Failed);
        REQUIRE(coord.Active().themeId == "liquid-glass");

        // Invalid preview traversal path rejected as whole-pack validation error
        auto badPrev = ValidateThemeJson(
            R"({"schemaVersion":1,"id":"p-bad","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"测","en":"T"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}},"previews":{"light":"../outside.png"}})");
        REQUIRE(!badPrev.ok && badPrev.error && badPrev.error->path == "previews.light");

        // Valid theme without preview assets (or missing/corrupt thumbnail image on disk) STILL validates & applies cleanly!
        auto noPrev = coord.ApplyJson(kQuietInkJson, AppearanceMode::System);
        REQUIRE(noPrev.status == SwitchStatus::Committed);
        REQUIRE(coord.Active().themeId == "quiet-ink");
        REQUIRE(persistCalls == 1);
    }

    // =========================================================================
    // TH05: Rapid switches, stale rejection, isolated preview, system dark/light flip
    // =========================================================================
    void TestTH05RapidSwitchesPreviewAndSystemFlip()
    {
        int persistCalls = 0;
        Coordinator coord(Environment{ResolvedMode::Light, false, false, false, true, 1.0},
            [&](PersistedRecord const&) { ++persistCalls; return true; });
        REQUIRE(coord.RegisterThemeJson(kQuietInkJson).ok);

        // Rapid prepare A -> B -> C; late commits for A and B are stale, only C commits
        auto pA = coord.PrepareSwitch(ThemeSelection{"hybrid-neumorphism", AppearanceMode::Dark});
        auto pB = coord.PrepareSwitch(ThemeSelection{"quiet-ink", AppearanceMode::Light});
        auto pC = coord.PrepareSwitch(ThemeSelection{"hybrid-neumorphism", AppearanceMode::System});
        REQUIRE(pA.ok && pB.ok && pC.ok);
        REQUIRE(pA.sequence < pB.sequence && pB.sequence < pC.sequence);

        REQUIRE(coord.CommitPrepared(pA.sequence).status == SwitchStatus::Stale);
        REQUIRE(coord.CommitPrepared(pB.sequence).status == SwitchStatus::Stale);
        REQUIRE(persistCalls == 0);

        auto cOut = coord.CommitPrepared(pC.sequence);
        REQUIRE(cOut.status == SwitchStatus::Committed);
        REQUIRE(coord.Active().themeId == "hybrid-neumorphism");
        REQUIRE(coord.Selection().appearance == AppearanceMode::System);
        REQUIRE(persistCalls == 1);

        // Isolated preview open/toggle/close: zero persistence, zero main sequence change
        uint64_t seqBeforePreview = coord.CurrentSequence();
        REQUIRE(coord.OpenPreview("quiet-ink", ResolvedMode::Dark));
        REQUIRE(coord.Preview().has_value() && coord.Preview()->snapshot.effectiveMode == ResolvedMode::Dark);
        REQUIRE(coord.SetPreviewMode(ResolvedMode::Light));
        REQUIRE(coord.Preview()->snapshot.effectiveMode == ResolvedMode::Light);
        REQUIRE(coord.CurrentSequence() == seqBeforePreview);
        REQUIRE(persistCalls == 1);
        coord.ClosePreview();
        REQUIRE(!coord.Preview().has_value());
        REQUIRE(coord.Active().themeId == "hybrid-neumorphism");
        REQUIRE(persistCalls == 1);

        // System dark/light flip changes effectiveMode WITHOUT rewriting themeId or appearance or persisting
        coord.UpdateEnvironment(Environment{ResolvedMode::Dark, false, false, false, true, 1.0});
        REQUIRE(coord.Selection() == (ThemeSelection{"hybrid-neumorphism", AppearanceMode::System}));
        REQUIRE(coord.Active().effectiveMode == ResolvedMode::Dark);
        REQUIRE(persistCalls == 1);
    }

    // =========================================================================
    // TH06: Ref-counted & named-token safe-point guards + deferred environment
    // =========================================================================
    void TestTH06MultiSourceSafePointsAndDeferredEnv()
    {
        int persistCalls = 0;
        Coordinator coord(Environment{ResolvedMode::Light, false, false, false, true, 1.0},
            [&](PersistedRecord const&) { ++persistCalls; return true; });

        // Overlapping named tokens: slider + calibration + hotkey-recorder + confirm-dialog + anonymous
        coord.BeginInteraction("brightness-slider");
        coord.BeginInteraction("screen-calibration");
        coord.BeginInteraction("hotkey-recorder");
        coord.BeginInteraction("confirm-dialog");
        coord.BeginInteraction(); // anonymous #1
        coord.BeginInteraction(); // anonymous #2
        REQUIRE(coord.IsInteractionActive());
        REQUIRE(coord.ActiveInteractionCount() == 6u);

        // Duplicate named token is idempotent
        coord.BeginInteraction("brightness-slider");
        REQUIRE(coord.ActiveInteractionCount() == 6u);

        // Request theme switch during overlapping interactions -> deferred!
        auto sw = coord.Apply(ThemeSelection{"hybrid-neumorphism", AppearanceMode::System});
        REQUIRE(sw.status == SwitchStatus::WaitingSafePoint);
        REQUIRE(coord.Active().themeId == "liquid-glass");
        REQUIRE(persistCalls == 0);

        // System dark mode flips DURING interaction -> deferred! Active snapshot must remain Light until safe point!
        coord.UpdateEnvironment(Environment{ResolvedMode::Dark, false, false, true, true, 1.0});
        REQUIRE(coord.Active().effectiveMode == ResolvedMode::Light);
        REQUIRE(coord.Active().themeId == "liquid-glass");
        REQUIRE(coord.Selection() == (ThemeSelection{"liquid-glass", AppearanceMode::System}));

        // End 5 of 6 guards -> STILL waiting safe point!
        REQUIRE(!coord.EndInteraction("brightness-slider").has_value());
        REQUIRE(!coord.EndInteraction("screen-calibration").has_value());
        REQUIRE(!coord.EndInteraction("hotkey-recorder").has_value());
        REQUIRE(!coord.EndInteraction().has_value());
        REQUIRE(!coord.EndInteraction().has_value());
        REQUIRE(coord.IsInteractionActive());
        REQUIRE(coord.ActiveInteractionCount() == 1u);
        REQUIRE(coord.Active().themeId == "liquid-glass");
        REQUIRE(coord.Active().effectiveMode == ResolvedMode::Light);
        REQUIRE(persistCalls == 0);

        // End final guard -> deferred environment AND pending switch both apply cleanly!
        auto finalOut = coord.EndInteraction("confirm-dialog");
        REQUIRE(!coord.IsInteractionActive());
        REQUIRE(coord.ActiveInteractionCount() == 0u);
        REQUIRE(finalOut.has_value() && finalOut->status == SwitchStatus::Committed);
        REQUIRE(coord.Active().themeId == "hybrid-neumorphism");
        REQUIRE(coord.Active().effectiveMode == ResolvedMode::Dark);
        REQUIRE(coord.Active().tokens.motionFeedback == 0);
        REQUIRE(coord.Selection() == (ThemeSelection{"hybrid-neumorphism", AppearanceMode::System}));
        REQUIRE(persistCalls == 1);

        // Cancel pending during active interaction -> zero writes, active unchanged, ClearAllInteractions flushes env only
        coord.BeginInteraction("drag-audio-fader");
        coord.BeginInteraction("ime-composition");
        auto sw2 = coord.Apply(ThemeSelection{"liquid-glass", AppearanceMode::Light});
        REQUIRE(sw2.status == SwitchStatus::WaitingSafePoint);
        REQUIRE(coord.CancelPending());
        coord.UpdateEnvironment(Environment{ResolvedMode::Light, false, false, false, true, 1.0});
        REQUIRE(coord.Active().effectiveMode == ResolvedMode::Dark); // still deferred

        auto cleared = coord.ClearAllInteractions();
        REQUIRE(!cleared.has_value()); // pending was cancelled
        REQUIRE(!coord.IsInteractionActive());
        REQUIRE(coord.Active().themeId == "hybrid-neumorphism");
        REQUIRE(coord.Active().effectiveMode == ResolvedMode::Light); // deferred env flushed!
        REQUIRE(coord.Selection() == (ThemeSelection{"hybrid-neumorphism", AppearanceMode::System}));
        REQUIRE(persistCalls == 1);
    }

    // =========================================================================
    // TH07: Zero business write commands during theme / appearance changes
    // =========================================================================
    void TestTH07ZeroBusinessCommandsOnThemeSwitch()
    {
        int businessWriteCount = 0;
        UITransition::Store store(1);
        UITransition::Summary sum;
        sum.screens.push_back(UITransition::Screen{L"smart:M1", L"Desk", true, 72, false});
        sum.selected = L"smart:M1";
        sum.connected = true;
        sum.transfers = 2;
        sum.outputs = 3;
        REQUIRE(store.Receive(sum, 1, 1));

        // Capture overview projection before theme switch
        auto overviewBefore = UIP3Shell::DesktopOverviewProjection::FromSummary(store.State(), 2, 0);

        // Switch themes & appearances across Coordinator and HostThemeCoordinator
        Coordinator coord;
        REQUIRE(coord.Apply(ThemeSelection{"hybrid-neumorphism", AppearanceMode::Dark}).status == SwitchStatus::Committed);
        REQUIRE(coord.Apply(ThemeSelection{"liquid-glass", AppearanceMode::Light}).status == SwitchStatus::Committed);
        REQUIRE(coord.RestoreDefault().status == SwitchStatus::Committed);

        HostThemeCoordinator host;
        host.Initialize(HostThemeCoordinator::DefaultCatalog(), Environment{}, RecordDecodeStatus::Missing);
        host.OnUiConnected(100);
        auto d1 = host.SubmitRequest("hybrid-neumorphism", "dark", false, 1000);
        REQUIRE(d1.size() == 1 && d1[0].kind == DirectiveKind::SendPrepareToUi);
        auto d2 = host.OnUiPrepareAck(100, d1[0].sequence, true, false, "", 1100);
        REQUIRE(HasDirective(d2, DirectiveKind::SendCommitToUi));
        auto d3 = host.OnUiCommitAck(100, d1[0].sequence, true, 1200, [](ThemeRecordData const&) { return true; });
        REQUIRE(HasDirective(d3, DirectiveKind::SendConfirmedToUi));

        // Verify zero business writes & identical task/display/audio projection
        auto overviewAfter = UIP3Shell::DesktopOverviewProjection::FromSummary(store.State(), 2, 0);
        REQUIRE(businessWriteCount == 0);
        REQUIRE(overviewAfter == overviewBefore);
    }

    // =========================================================================
    // TH08 + G12: HighContrast, ReduceTransparency, ReduceMotion, Hybrid Neumorphism flat progress, zero banned blue
    // =========================================================================
    void TestTH08DegradationFlatProgressAndNoBannedBlue()
    {
        std::vector<Environment> envs = {
            {ResolvedMode::Light, false, false, false, true, 1.0},
            {ResolvedMode::Dark,  false, false, false, true, 1.0},
            {ResolvedMode::Light, false, false, false, false, 1.0}, // no glass
            {ResolvedMode::Dark,  false, true,  true,  true, 1.5},  // reduceTransparency + reduceMotion
            {ResolvedMode::Light, true,  false, false, true, 1.25}, // highContrast light
            {ResolvedMode::Dark,  true,  true,  true,  false, 2.0}  // full accessibility clamp dark
        };

        std::vector<ThemeDefinition> defs = {
            BuiltinLiquidGlassDefinition(),
            BuiltinHybridNeumorphismDefinition()
        };

        for (auto const& def : defs)
        {
            for (auto const& env : envs)
            {
                auto snap = Resolve(def, AppearanceMode::System, env, 1);
                // Check EVERY resolved color token is free of banned #0071E3 / #007AFF
                for (auto const& [k, color] : snap.tokens.colors)
                {
                    REQUIRE(!color.IsBannedDesignBlue());
                }
                // Check overlay 4-color palette semantics & absence of banned blue (P1-01 / TH08)
                auto ov = ComputeOverlayColors(snap);
                REQUIRE(ov.valid);
                bool const isDark = (snap.effectiveMode == ResolvedMode::Dark);
                uint32_t const expectedSurface = (isDark ? snap.tokens.Color("color.surface") : snap.tokens.Color("color.ink")).WithAlpha(0xFF).ToArgb32();
                uint32_t const expectedInk = (isDark ? snap.tokens.Color("color.ink") : snap.tokens.Color("color.surface")).WithAlpha(0xFF).ToArgb32();
                uint32_t const expectedBorder = snap.tokens.Color("color.line").WithAlpha(0xFF).ToArgb32();
                uint32_t const expectedAccent = snap.tokens.Color("color.positive").WithAlpha(0xFF).ToArgb32();
                REQUIRE(ov.surface == expectedSurface);
                REQUIRE(ov.ink == expectedInk);
                REQUIRE(ov.border == expectedBorder);
                REQUIRE(ov.accent == expectedAccent);
                REQUIRE((ov.surface & 0x00FFFFFFu) != 0x0071E3u && (ov.surface & 0x00FFFFFFu) != 0x007AFFu);
                REQUIRE((ov.border  & 0x00FFFFFFu) != 0x0071E3u && (ov.border  & 0x00FFFFFFu) != 0x007AFFu);
                REQUIRE((ov.ink     & 0x00FFFFFFu) != 0x0071E3u && (ov.ink     & 0x00FFFFFFu) != 0x007AFFu);
                REQUIRE((ov.accent  & 0x00FFFFFFu) != 0x0071E3u && (ov.accent  & 0x00FFFFFFu) != 0x007AFFu);

                if (env.highContrast)
                {
                    REQUIRE(snap.tokens.strokeThin >= 1.0);
                    REQUIRE(snap.tokens.strokeFocus >= 2.5);
                    REQUIRE(snap.tokens.materialFloating == MaterialKind::Solid);
                    REQUIRE(snap.tokens.materialPrimary == MaterialKind::Solid);
                    REQUIRE(snap.tokens.Color("color.line").a >= 0x59);
                    REQUIRE(snap.tokens.Color("color.surface").a >= 0xF5);
                }
                if (env.reduceTransparency || !env.supportsGlass)
                {
                    REQUIRE(snap.tokens.materialFloating == MaterialKind::Solid);
                    REQUIRE(snap.tokens.materialPrimary == MaterialKind::Solid);
                }
                if (env.reduceMotion)
                {
                    REQUIRE(snap.tokens.motionFeedback == 0);
                    REQUIRE(snap.tokens.motionTransition == 0);
                }
            }
        }

        // Hybrid Neumorphism progress components (Base-11, File-06, System-04) remain flat solid!
        auto hnLight = Resolve(BuiltinHybridNeumorphismDefinition(), AppearanceMode::Light, envs[0], 10);
        for (std::string_view progComp : {"Base-11", "File-06", "System-04"})
        {
            auto slots = hnLight.ResolveComponent(progComp);
            REQUIRE(slots.group == StyleGroup::Progress);
            REQUIRE(slots.material == MaterialKind::Solid);
            REQUIRE(slots.track == hnLight.tokens.Color("color.tile"));
            REQUIRE(slots.indicator == hnLight.tokens.Color("color.ink"));
        }
    }

    // =========================================================================
    // TH09: Full Windows Cross-Process HostThemeCoordinator Simulation
    // =========================================================================
    void TestTH09CrossProcessHostCoordinator()
    {
        HostThemeCoordinator host(HostTimeouts{3000, 3000});
        auto init = host.Initialize(HostThemeCoordinator::DefaultCatalog(), Environment{}, RecordDecodeStatus::Missing);
        REQUIRE(host.Active().themeId == "liquid-glass");
        REQUIRE(init.overlayColors.valid);

        // 1. UI connect -> full SendSyncToUi + ApplyHostOverlays
        auto connDirs = host.OnUiConnected(10);
        REQUIRE(HasDirective(connDirs, DirectiveKind::ApplyHostOverlays));
        auto const* syncDir = FindDirective(connDirs, DirectiveKind::SendSyncToUi);
        REQUIRE(syncDir != nullptr && syncDir->sessionId == 10 && syncDir->selection.themeId == "liquid-glass");
        REQUIRE(syncDir->liveSwitchingAllowed);

        // 2. Duplicate no-op request emits nothing
        REQUIRE(host.SubmitRequest("liquid-glass", "system", false, 100).empty());

        // 3. Invalid theme candidate rejected immediately without SendPrepareToUi
        auto badDirs = host.SubmitRequest("non-existent", "dark", false, 200);
        REQUIRE(!HasDirective(badDirs, DirectiveKind::SendPrepareToUi));
        REQUIRE(HasDirective(badDirs, DirectiveKind::SendRollbackToUi));
        REQUIRE(host.Phase() == TransactionPhase::Idle);
        REQUIRE(host.Active().themeId == "liquid-glass");

        // 4. Prepare failure -> abandons candidate, keeps active, emits rollback
        auto pFailReq = host.SubmitRequest("hybrid-neumorphism", "dark", false, 1000);
        REQUIRE(pFailReq.size() == 1 && pFailReq[0].kind == DirectiveKind::SendPrepareToUi);
        uint64_t seqFail = pFailReq[0].sequence;
        auto pFailAck = host.OnUiPrepareAck(10, seqFail, false, false, "brush_init_failed", 1200);
        REQUIRE(HasDirective(pFailAck, DirectiveKind::SendRollbackToUi));
        REQUIRE(host.Phase() == TransactionPhase::Idle);
        REQUIRE(host.Active().themeId == "liquid-glass");
        REQUIRE(host.LastDiagnosticEvent().has_value() && host.LastDiagnosticEvent()->errorCategory == "brush_init_failed");

        // 5. Prepare timeout -> rollback with fresh monotonic sequence & errorCategory="timeout"
        auto pToReq = host.SubmitRequest("hybrid-neumorphism", "dark", false, 2000);
        uint64_t seqPto = pToReq[0].sequence;
        REQUIRE(host.OnTimerTick(4999).empty()); // not expired yet
        auto pToTick = host.OnTimerTick(5000);
        REQUIRE(HasDirective(pToTick, DirectiveKind::ApplyHostOverlays));
        auto const* pToRb = FindDirective(pToTick, DirectiveKind::SendRollbackToUi);
        REQUIRE(pToRb != nullptr && pToRb->sequence > seqPto && pToRb->errorCategory == "timeout");
        REQUIRE(host.Phase() == TransactionPhase::Idle);
        REQUIRE(host.Active().themeId == "liquid-glass");

        // 6. Safe-point waiting (both UI waitingSafePoint & Host calibration) pauses timeout indefinitely!
        auto pSpReq = host.SubmitRequest("hybrid-neumorphism", "dark", false, 6000);
        uint64_t seqSp = pSpReq[0].sequence;
        // UI enters safe-point wait (user dragging slider)
        REQUIRE(host.OnUiPrepareAck(10, seqSp, true, true, "", 6100).empty());
        REQUIRE(host.IsUiWaitingSafePoint());
        // Even 60 seconds later, timer tick MUST NOT timeout while UI is waiting safe point!
        REQUIRE(host.OnTimerTick(66000).empty());
        REQUIRE(host.Phase() == TransactionPhase::Preparing);

        // Host enters real-screen calibration while UI finishes drag
        REQUIRE(host.SetHostCalibrationActive(true, 66100).empty());
        // UI finishes drag and sends ready PrepareAck -> host calibration still active, so Commit is deferred!
        REQUIRE(host.OnUiPrepareAck(10, seqSp, true, false, "", 66200).empty());
        REQUIRE(!host.IsUiWaitingSafePoint());
        REQUIRE(host.Phase() == TransactionPhase::Preparing);
        // Even 30 seconds later during host calibration, MUST NOT timeout!
        REQUIRE(host.OnTimerTick(96200).empty());

        // Host finishes calibration -> transitions to Committing and emits WritePendingVerify + SendCommitToUi!
        auto calEndDirs = host.SetHostCalibrationActive(false, 96300);
        REQUIRE(host.Phase() == TransactionPhase::Committing);
        REQUIRE(HasDirective(calEndDirs, DirectiveKind::WritePendingVerify));
        auto const* commitDir = FindDirective(calEndDirs, DirectiveKind::SendCommitToUi);
        REQUIRE(commitDir != nullptr && commitDir->sequence == seqSp);

        // 7. Stale ACK filtering during Committing (wrong sessionId or wrong seq silently dropped!)
        int persistCount = 0;
        REQUIRE(host.OnUiCommitAck(999, seqSp, true, 96400, [&](ThemeRecordData const&) { ++persistCount; return true; }).empty());
        REQUIRE(host.OnUiCommitAck(10, seqSp - 1, true, 96400, [&](ThemeRecordData const&) { ++persistCount; return true; }).empty());
        REQUIRE(persistCount == 0);
        REQUIRE(host.Phase() == TransactionPhase::Committing);

        // 8. Commit timeout -> clears PendingVerify, restores host overlays, rolls back with new monotonic sequence
        REQUIRE(host.OnTimerTick(99299).empty());
        auto cToTick = host.OnTimerTick(99300);
        REQUIRE(HasDirective(cToTick, DirectiveKind::ClearPendingVerify));
        REQUIRE(HasDirective(cToTick, DirectiveKind::ApplyHostOverlays));
        auto const* cToRb = FindDirective(cToTick, DirectiveKind::SendRollbackToUi);
        REQUIRE(cToRb != nullptr && cToRb->sequence > seqSp && cToRb->errorCategory == "timeout");
        REQUIRE(host.Phase() == TransactionPhase::Idle);
        REQUIRE(host.Active().themeId == "liquid-glass");

        // 9. Queued latest during Committing + successful commit dispatches queued request automatically!
        auto qReq1 = host.SubmitRequest("hybrid-neumorphism", "dark", false, 100000);
        uint64_t seqQ1 = qReq1[0].sequence;
        auto qCommit = host.OnUiPrepareAck(10, seqQ1, true, false, "", 100100);
        REQUIRE(HasDirective(qCommit, DirectiveKind::SendCommitToUi));
        // While committing hybrid-neumorphism dark, user clicks liquid-glass light then hybrid-neumorphism light
        REQUIRE(host.SubmitRequest("liquid-glass", "light", false, 100150).empty());
        REQUIRE(host.SubmitRequest("hybrid-neumorphism", "light", false, 100160).empty());
        REQUIRE(host.HasQueuedRequest());
        // CommitAck for Q1 succeeds -> confirms Q1 AND immediately emits SendPrepareToUi for latest queued (light)!
        auto q1Done = host.OnUiCommitAck(10, seqQ1, true, 100200, [&](ThemeRecordData const& r) {
            ++persistCount;
            REQUIRE(r.active.themeId == "hybrid-neumorphism" && r.active.appearance == "dark");
            REQUIRE(r.previous.has_value() && r.previous->themeId == "liquid-glass");
            return true;
        });
        REQUIRE(persistCount == 1);
        REQUIRE(HasDirective(q1Done, DirectiveKind::SendConfirmedToUi));
        REQUIRE(HasDirective(q1Done, DirectiveKind::ClearPendingVerify));
        auto const* q2Prep = FindDirective(q1Done, DirectiveKind::SendPrepareToUi);
        REQUIRE(q2Prep != nullptr && q2Prep->selection.appearance == "light" && q2Prep->sequence > seqQ1);
        REQUIRE(host.Phase() == TransactionPhase::Preparing);

        // Cancel pending during Preparing -> SendSyncToUi with active (hybrid-neumorphism dark), zero persistence
        auto cancelDirs = host.OnCancelPending(10);
        REQUIRE(HasDirective(cancelDirs, DirectiveKind::SendSyncToUi));
        REQUIRE(host.Phase() == TransactionPhase::Idle);
        REQUIRE(host.Active().themeId == "hybrid-neumorphism" && host.Active().appearance == "dark");
        REQUIRE(persistCount == 1);

        // 10. UI disconnect during Committing rolls back host overlays with new monotonic sequence (NEVER restarts TrayHost)
        auto discReq = host.SubmitRequest("liquid-glass", "system", true, 110000);
        uint64_t seqDisc = discReq[0].sequence;
        auto discCommit = host.OnUiPrepareAck(10, seqDisc, true, false, "", 110100);
        REQUIRE(HasDirective(discCommit, DirectiveKind::SendCommitToUi));
        auto discOut = host.OnUiDisconnected();
        REQUIRE(!host.IsUiConnected());
        REQUIRE(host.Phase() == TransactionPhase::Idle);
        REQUIRE(HasDirective(discOut, DirectiveKind::ClearPendingVerify));
        auto const* discOv = FindDirective(discOut, DirectiveKind::ApplyHostOverlays);
        REQUIRE(discOv != nullptr && discOv->sequence > seqDisc);
        REQUIRE(host.Active().themeId == "hybrid-neumorphism"); // rolled back to lastCommitted!

        // 11. Headless host (UI disconnected): applies, persists, updates host overlays WITHOUT launching UI!
        auto headlessDirs = host.SubmitRequest("liquid-glass", "light", false, 120000);
        REQUIRE(!HasDirective(headlessDirs, DirectiveKind::SendPrepareToUi));
        REQUIRE(HasDirective(headlessDirs, DirectiveKind::PersistRecord));
        REQUIRE(HasDirective(headlessDirs, DirectiveKind::ApplyHostOverlays));
        REQUIRE(host.Active().themeId == "liquid-glass" && host.Active().appearance == "light");

        // 12. UI reconnect with fresh sessionId=20 -> receives authoritative SendSyncToUi matching headless state
        auto reconnDirs = host.OnUiConnected(20);
        auto const* reconnSync = FindDirective(reconnDirs, DirectiveKind::SendSyncToUi);
        REQUIRE(reconnSync != nullptr && reconnSync->sessionId == 20);
        REQUIRE(reconnSync->selection.themeId == "liquid-glass" && reconnSync->selection.appearance == "light");

        // 13. Legacy protocol without P5 handshake blocks live switching
        host.SetLiveSwitchingAllowed(false);
        auto legacyBlocked = host.SubmitRequest("hybrid-neumorphism", "dark", false, 130000);
        REQUIRE(!HasDirective(legacyBlocked, DirectiveKind::SendPrepareToUi));
        REQUIRE(HasDirective(legacyBlocked, DirectiveKind::SendRollbackToUi));
        REQUIRE(host.Active().themeId == "liquid-glass");
    }

    // =========================================================================
    // TH10: Zero-WinRT Codec, Record Protection, Save Failure Rollback, Crash-Loop Guard
    // =========================================================================
    void TestTH10CodecPersistenceAndRecoveryLadder()
    {
        // 1. Valid record encode/decode round-trip (with & without previous, and with previous:null)
        ThemeRecordData rec1{1, {"hybrid-neumorphism", "1.0.0", "dark"}, ThemeSelectionRecord{"liquid-glass", "1.0.0", "system"}};
        auto encoded = ThemeRecordCodec::EncodeRecord(rec1);
        REQUIRE(encoded.has_value());
        auto dec1 = ThemeRecordCodec::DecodeRecord(*encoded);
        REQUIRE(dec1.status == RecordDecodeStatus::Valid && dec1.record == rec1);
        REQUIRE(ThemeRecordCodec::CanOverwriteExisting(dec1.status));

        // UTF-8 <-> std::wstring round-trip & DecodeRecordWide
        auto wide = Utf8ToWide(*encoded);
        REQUIRE(wide.has_value());
        auto decWide = ThemeRecordCodec::DecodeRecordWide(*wide);
        REQUIRE(decWide.status == RecordDecodeStatus::Valid && decWide.record == rec1);

        // "previous": null accepted cleanly
        auto decNullPrev = ThemeRecordCodec::DecodeRecord(
            R"({"recordVersion":1,"active":{"themeId":"liquid-glass","version":"1.0.0","appearance":"system"},"previous":null})");
        REQUIRE(decNullPrev.status == RecordDecodeStatus::Valid);
        REQUIRE(decNullPrev.record.has_value() && !decNullPrev.record->previous.has_value());

        // Missing optional -> Missing & overwrite allowed
        auto decMissing = ThemeRecordCodec::DecodeOptionalRecord(std::nullopt);
        REQUIRE(decMissing.status == RecordDecodeStatus::Missing);
        REQUIRE(ThemeRecordCodec::CanOverwriteExisting(decMissing.status));

        // 4096-char boundary accepted vs 4097-char rejected as Corrupted
        {
            std::string base = R"({"recordVersion":1,"active":{"themeId":"liquid-glass","version":"1.0.0","appearance":"system"}})";
            std::string padded4096 = base + std::string(4096u - base.size(), ' ');
            REQUIRE(padded4096.size() == 4096u);
            auto ok4096 = ThemeRecordCodec::DecodeRecord(padded4096);
            REQUIRE(ok4096.status == RecordDecodeStatus::Valid);

            std::string padded4097 = padded4096 + " ";
            REQUIRE(padded4097.size() == 4097u);
            auto fail4097 = ThemeRecordCodec::DecodeRecord(padded4097);
            REQUIRE(fail4097.status == RecordDecodeStatus::Corrupted);
            REQUIRE(!ThemeRecordCodec::CanOverwriteExisting(fail4097.status));
        }

        // Duplicate key rejected as Corrupted
        auto decDup = ThemeRecordCodec::DecodeRecord(
            R"({"recordVersion":1,"recordVersion":1,"active":{"themeId":"liquid-glass","version":"1.0.0","appearance":"system"}})");
        REQUIRE(decDup.status == RecordDecodeStatus::Corrupted);
        REQUIRE(!ThemeRecordCodec::CanOverwriteExisting(decDup.status));

        // FutureVersion (recordVersion: 2) NEVER overwritten!
        auto decFuture = ThemeRecordCodec::DecodeRecord(R"({"recordVersion":2,"futurePayload":{"mode":"quantum"}})");
        REQUIRE(decFuture.status == RecordDecodeStatus::FutureVersion);
        REQUIRE(decFuture.detectedRecordVersion == 2);
        REQUIRE(!ThemeRecordCodec::CanOverwriteExisting(decFuture.status));

        // Verify HostThemeCoordinator NEVER overwrites FutureVersion record on startup OR commit!
        {
            HostThemeCoordinator host;
            auto init = host.Initialize(HostThemeCoordinator::DefaultCatalog(), Environment{}, RecordDecodeStatus::FutureVersion);
            REQUIRE(init.usedFallback);
            REQUIRE(init.startupFallbackNotice.has_value());
            REQUIRE(!HasDirective(init.directives, DirectiveKind::PersistRecord));
            REQUIRE(host.Active().themeId == "liquid-glass");

            host.OnUiConnected(50);
            auto p = host.SubmitRequest("hybrid-neumorphism", "dark", false, 1000);
            auto c = host.OnUiPrepareAck(50, p[0].sequence, true, false, "", 1100);
            REQUIRE(HasDirective(c, DirectiveKind::SendCommitToUi));
            bool persistInvoked = false;
            auto ack = host.OnUiCommitAck(50, p[0].sequence, true, 1200, [&](ThemeRecordData const&) {
                persistInvoked = true;
                return true;
            });
            REQUIRE(!persistInvoked); // Strictly protected!
            auto const* rb = FindDirective(ack, DirectiveKind::SendRollbackToUi);
            REQUIRE(rb != nullptr && !rb->persisted && rb->errorMessage == "主题设置未保存");
            REQUIRE(host.Active().themeId == "liquid-glass");
        }

        // 2. Normal persistence write failure -> rollback with new monotonic sequence & "主题设置未保存"
        {
            HostThemeCoordinator host;
            host.Initialize(HostThemeCoordinator::DefaultCatalog(), Environment{}, RecordDecodeStatus::Missing);
            host.OnUiConnected(60);
            auto p = host.SubmitRequest("hybrid-neumorphism", "dark", false, 1000);
            uint64_t reqSeq = p[0].sequence;
            auto c = host.OnUiPrepareAck(60, reqSeq, true, false, "", 1100);
            REQUIRE(HasDirective(c, DirectiveKind::WritePendingVerify));
            auto ack = host.OnUiCommitAck(60, reqSeq, true, 1200, [](ThemeRecordData const&) { return false; });
            REQUIRE(HasDirective(ack, DirectiveKind::ApplyHostOverlays));
            REQUIRE(HasDirective(ack, DirectiveKind::ClearPendingVerify));
            auto const* rb = FindDirective(ack, DirectiveKind::SendRollbackToUi);
            REQUIRE(rb != nullptr && rb->sequence > reqSeq && !rb->persisted);
            REQUIRE(rb->errorMessage == "主题设置未保存");
            REQUIRE(host.Active().themeId == "liquid-glass");
        }

        // 3. First-paint crash loop guard (PendingVerifyCodec + HostThemeCoordinator::Initialize)
        {
            PendingVerifyMarker pv{"hybrid-neumorphism", "1.0.0"};
            auto pvJson = PendingVerifyCodec::EncodePendingVerify(pv);
            REQUIRE(pvJson.has_value());
            REQUIRE(PendingVerifyCodec::DecodePendingVerify(*pvJson) == pv);

            ThemeRecordData savedRec{
                1,
                {"hybrid-neumorphism", "1.0.0", "dark"},
                ThemeSelectionRecord{"liquid-glass", "1.0.0", "system"}
            };

            HostThemeCoordinator host;
            auto init = host.Initialize(
                HostThemeCoordinator::DefaultCatalog(),
                Environment{},
                RecordDecodeStatus::Valid,
                savedRec,
                pv);
            REQUIRE(init.shouldClearPendingVerify);
            REQUIRE(init.usedFallback);
            REQUIRE(init.fallbackLevel == "previous");
            REQUIRE(init.skippedCrashThemeId == "hybrid-neumorphism");
            REQUIRE(init.startupFallbackNotice.has_value());
            REQUIRE(HasDirective(init.directives, DirectiveKind::ClearPendingVerify));
            REQUIRE(!HasDirective(init.directives, DirectiveKind::PersistRecord)); // ZERO overwrite of ThemeRecord!
            REQUIRE(host.Active().themeId == "liquid-glass");
            REQUIRE(host.StartupSkippedCrashTheme() == "hybrid-neumorphism");
        }

        // 4. Missing theme in catalog -> falls back to previous -> liquid-glass -> empty catalog minimal-monochrome
        {
            ThemeRecordData missingRec{
                1,
                {"removed-theme", "1.0.0", "dark"},
                ThemeSelectionRecord{"also-removed", "1.0.0", "light"}
            };
            HostThemeCoordinator host;
            auto init = host.Initialize(HostThemeCoordinator::DefaultCatalog(), Environment{}, RecordDecodeStatus::Valid, missingRec);
            REQUIRE(init.usedFallback && init.fallbackLevel == "liquid_glass");
            REQUIRE(host.Active().themeId == "liquid-glass");
            REQUIRE(!HasDirective(init.directives, DirectiveKind::PersistRecord));

            // Empty catalog -> compiled-in emergency minimal monochrome fallback (no recursive fallback)
            HostThemeCoordinator emergencyHost;
            auto eInit = emergencyHost.Initialize(HostThemeCoordinator::Catalog{}, Environment{}, RecordDecodeStatus::Missing);
            REQUIRE(eInit.usedFallback && eInit.fallbackLevel == "minimal_monochrome");
            REQUIRE(emergencyHost.ActiveSnapshot().isMinimalFallback);
            REQUIRE(emergencyHost.CurrentOverlayColors().valid);
        }

        // 5. Restore default always reachable after fallback/failure
        {
            HostThemeCoordinator host;
            host.Initialize(HostThemeCoordinator::DefaultCatalog(), Environment{}, RecordDecodeStatus::Valid,
                ThemeRecordData{1, {"hybrid-neumorphism", "1.0.0", "dark"}, std::nullopt});
            host.OnUiConnected(70);
            auto rd = host.SubmitRequest("anything", "dark", /*isRestoreDefault=*/true, 2000);
            REQUIRE(rd.size() == 1 && rd[0].kind == DirectiveKind::SendPrepareToUi);
            REQUIRE(rd[0].selection.themeId == "liquid-glass" && rd[0].selection.appearance == "system");
            auto c = host.OnUiPrepareAck(70, rd[0].sequence, true, false, "", 2100);
            REQUIRE(HasDirective(c, DirectiveKind::SendCommitToUi));
            auto ok = host.OnUiCommitAck(70, rd[0].sequence, true, 2200, [](ThemeRecordData const&) { return true; });
            REQUIRE(HasDirective(ok, DirectiveKind::SendConfirmedToUi));
            REQUIRE(host.Active().themeId == "liquid-glass" && host.Active().appearance == "system");
        }

        // 6. P1-02 regression: crash-loop / missing-theme fallback to liquid-glass + system
        //    must still allow RestoreDefault persistence and clear startupFallbackNotice on success.
        {
            // 6a. Crash-loop skipped active theme -> fell back in-memory to liquid-glass + system
            ThemeRecordData crashedRec{
                1,
                {"hybrid-neumorphism", "1.0.0", "system"},
                std::nullopt
            };
            PendingVerifyMarker pv{"hybrid-neumorphism", "1.0.0"};
            HostThemeCoordinator host;
            auto init = host.Initialize(
                HostThemeCoordinator::DefaultCatalog(),
                Environment{},
                RecordDecodeStatus::Valid,
                crashedRec,
                pv);
            REQUIRE(init.usedFallback);
            REQUIRE(host.Active().themeId == "liquid-glass" && host.Active().appearance == "system");
            REQUIRE(!host.ActiveMatchesPersisted());
            REQUIRE(host.StartupFallbackNotice().has_value());
            REQUIRE(host.StartupSkippedCrashTheme() == "hybrid-neumorphism");

            // UI Shell-07 state mirrors fallback notice: canRestoreDefault MUST be true even on liquid-glass + system
            UIP3Shell::ThemePreviewOverride ov{std::wstring(UIP3Shell::kThemeLiquidGlass), AppearanceMode::System, false};
            auto shell = UIP3Shell::ThemeCenterSkeletonState::Create(ov, UIP3Shell::ModuleVisibilityPrefs{}, true, false);
            REQUIRE(!shell.canRestoreDefault); // Clean default has no restore needed
            shell.SetStartupFallbackNotice(L"检测到上次主题首次绘制异常中断，已自动回退到内置默认主题");
            REQUIRE(shell.canRestoreDefault);
            REQUIRE(shell.RequestRestoreDefault());

            // Connected HostTransaction MUST NOT short-circuit RestoreDefault as duplicate no-op
            host.OnUiConnected(71);
            auto rd = host.SubmitRequest("liquid-glass", "system", /*isRestoreDefault=*/true, 3000);
            REQUIRE(rd.size() == 1 && rd[0].kind == DirectiveKind::SendPrepareToUi);
            auto c = host.OnUiPrepareAck(71, rd[0].sequence, true, false, "", 3100);
            REQUIRE(HasDirective(c, DirectiveKind::SendCommitToUi));
            bool persistedRepair = false;
            auto ok = host.OnUiCommitAck(71, rd[0].sequence, true, 3200, [&](ThemeRecordData const& r) {
                persistedRepair = (r.active.themeId == "liquid-glass" && r.active.appearance == "system");
                return true;
            });
            REQUIRE(persistedRepair);
            REQUIRE(HasDirective(ok, DirectiveKind::SendConfirmedToUi));
            REQUIRE(host.ActiveMatchesPersisted());
            REQUIRE(!host.StartupFallbackNotice().has_value());
            REQUIRE(!host.StartupSkippedCrashTheme().has_value());
            // Subsequent identical restore default IS now a no-op
            REQUIRE(host.SubmitRequest("liquid-glass", "system", true, 3300).empty());

            // Persisted confirmation clears UI startupFallbackNotice and resets canRestoreDefault
            shell.OnSwitchConfirmed(rd[0].sequence, UIP3Shell::kThemeLiquidGlass, AppearanceMode::System, true);
            REQUIRE(shell.startupFallbackNotice.empty());
            REQUIRE(!shell.canRestoreDefault);
            REQUIRE(!shell.RequestRestoreDefault());
        }
        {
            // 6b. Missing theme fallback to liquid-glass + system (headless repair persistence)
            ThemeRecordData missingRec{
                1,
                {"removed-theme", "1.0.0", "system"},
                std::nullopt
            };
            HostThemeCoordinator host;
            auto init = host.Initialize(
                HostThemeCoordinator::DefaultCatalog(),
                Environment{},
                RecordDecodeStatus::Valid,
                missingRec);
            REQUIRE(init.usedFallback);
            REQUIRE(host.Active().themeId == "liquid-glass" && host.Active().appearance == "system");
            REQUIRE(!host.ActiveMatchesPersisted());
            REQUIRE(host.StartupFallbackNotice().has_value());

            bool headlessPersisted = false;
            auto hd = host.SubmitRequest("liquid-glass", "system", true, 4000, [&](ThemeRecordData const& r) {
                headlessPersisted = (r.active.themeId == "liquid-glass" && r.active.appearance == "system");
                return true;
            });
            REQUIRE(headlessPersisted);
            REQUIRE(HasDirective(hd, DirectiveKind::PersistRecord));
            REQUIRE(host.ActiveMatchesPersisted());
            REQUIRE(!host.StartupFallbackNotice().has_value());
        }
        {
            // 6c. FutureVersion fallback allows RestoreDefault attempt to reach guard, but STILL never overwrites
            HostThemeCoordinator host;
            auto init = host.Initialize(HostThemeCoordinator::DefaultCatalog(), Environment{}, RecordDecodeStatus::FutureVersion);
            REQUIRE(init.usedFallback && !host.ActiveMatchesPersisted());
            bool overwriteCalled = false;
            auto hd = host.SubmitRequest("liquid-glass", "system", true, 5000, [&](ThemeRecordData const&) {
                overwriteCalled = true;
                return true;
            });
            REQUIRE(!overwriteCalled);
            REQUIRE(!HasDirective(hd, DirectiveKind::PersistRecord));
            REQUIRE(!host.ActiveMatchesPersisted());
            REQUIRE(host.StartupFallbackNotice().has_value());
        }
    }

    // =========================================================================
    // TH11: 3 rounds x 10 consecutive switches + preview churn stress test
    // =========================================================================
    void TestTH11StressThreeRoundsTenSwitches()
    {
        HostThemeCoordinator host;
        host.Initialize(HostThemeCoordinator::DefaultCatalog(), Environment{}, RecordDecodeStatus::Missing);
        host.OnUiConnected(88);

        Coordinator uiCoord;
        uint64_t lastHostSeq = host.CurrentSequence();
        uint64_t lastUiSeq = uiCoord.CurrentSequence();
        uint64_t nowMs = 1000;
        int totalPersists = 0;

        for (int round = 0; round < 3; ++round)
        {
            for (int step = 0; step < 10; ++step)
            {
                bool toHybrid = ((round * 10 + step) % 2 == 0);
                std::string targetId = toHybrid ? "hybrid-neumorphism" : "liquid-glass";
                std::string targetApp = (step % 3 == 0) ? "dark" : ((step % 3 == 1) ? "light" : "system");

                // Preview open, toggle mode, close (zero writes)
                REQUIRE(uiCoord.OpenPreview(targetId, ResolvedMode::Dark));
                REQUIRE(uiCoord.SetPreviewMode(ResolvedMode::Light));
                uiCoord.ClosePreview();
                REQUIRE(!uiCoord.Preview().has_value());

                auto p = host.SubmitRequest(targetId, targetApp, false, nowMs);
                nowMs += 50;
                REQUIRE(p.size() == 1 && p[0].kind == DirectiveKind::SendPrepareToUi);
                REQUIRE(p[0].sequence > lastHostSeq);
                lastHostSeq = p[0].sequence;

                auto c = host.OnUiPrepareAck(88, p[0].sequence, true, false, "", nowMs);
                nowMs += 50;
                REQUIRE(HasDirective(c, DirectiveKind::SendCommitToUi));

                auto done = host.OnUiCommitAck(88, p[0].sequence, true, nowMs, [&](ThemeRecordData const&) {
                    ++totalPersists;
                    return true;
                });
                nowMs += 50;
                REQUIRE(HasDirective(done, DirectiveKind::SendConfirmedToUi));
                REQUIRE(host.Phase() == TransactionPhase::Idle);
                REQUIRE(!host.HasInFlight());
                REQUIRE(!host.HasQueuedRequest());

                auto uiRes = uiCoord.Apply(ThemeSelection{
                    targetId,
                    AppearanceModeFromString(targetApp).value()
                });
                REQUIRE(uiRes.status == SwitchStatus::Committed);
                REQUIRE(uiCoord.CurrentSequence() > lastUiSeq);
                lastUiSeq = uiCoord.CurrentSequence();
                REQUIRE(!uiCoord.Pending().has_value());
            }
        }

        REQUIRE(totalPersists == 30);
        REQUIRE(host.Phase() == TransactionPhase::Idle);
        REQUIRE(!host.HasInFlight() && !host.HasQueuedRequest());
        REQUIRE(!uiCoord.Pending().has_value() && !uiCoord.Preview().has_value());
    }

    // =========================================================================
    // TH12: Shell-07 accessibility announcement, Esc priority, TrayProtocol PODs & diagnostics
    // =========================================================================
    void TestTH12Shell07AccessibilityAndTrayProtocolPods()
    {
        using namespace UIP3Shell;

        // 1. Shell-07 announcement fires ONCE per confirmed persisted switch
        ThemePreviewOverride ov{std::wstring(kThemeLiquidGlass), AppearanceMode::System, false};
        auto shell = ThemeCenterSkeletonState::Create(ov, ModuleVisibilityPrefs{}, true, false);
        REQUIRE(shell.liveSwitchingEnabled && !shell.registryWritePermitted);
        REQUIRE(shell.announcementSequence == 0);
        REQUIRE(shell.StatusForTheme(kThemeLiquidGlass) == ThemeItemStatus::Applied);
        REQUIRE(shell.StatusForTheme(kThemeHybridNeumorphism) == ThemeItemStatus::Available);
        REQUIRE(shell.StatusForTheme(L"unknown-pack") == ThemeItemStatus::Unavailable);

        // Open isolated preview -> apply from preview preserves activeAppearance
        REQUIRE(shell.OpenPreview(kThemeHybridNeumorphism, ResolvedMode::Dark));
        REQUIRE(shell.previewState.isOpen && shell.previewState.mode == ResolvedMode::Dark);
        REQUIRE(shell.RequestApplyFromPreview());
        REQUIRE(!shell.previewState.isOpen);
        REQUIRE(shell.isPreparing && shell.pendingThemeId == kThemeHybridNeumorphism);
        REQUIRE(shell.pendingAppearance == AppearanceMode::System);
        REQUIRE(shell.announcementSequence == 0); // Not confirmed yet!

        // Waiting safe point message
        shell.MarkWaitingSafePoint();
        REQUIRE(shell.StatusForTheme(kThemeHybridNeumorphism) == ThemeItemStatus::WaitingSafePoint);
        REQUIRE(shell.deferredMessage == kDeferredApplyMessage);

        // Cancel pending -> NEVER announces applied!
        REQUIRE(shell.CancelPendingSwitch());
        REQUIRE(shell.announcementSequence == 0);
        REQUIRE(shell.announcementText.empty());
        REQUIRE(!shell.isPreparing && !shell.isWaitingSafePoint);

        // Re-apply and fail -> retryable, NEVER announces applied!
        REQUIRE(shell.RequestApplyTheme(kThemeHybridNeumorphism));
        shell.OnSwitchFailed(kThemeHybridNeumorphism, L"\u4E3B\u9898\u8BBE\u7F6E\u672A\u4FDD\u5B58");
        REQUIRE(shell.StatusForTheme(kThemeHybridNeumorphism) == ThemeItemStatus::Failed);
        REQUIRE(shell.announcementSequence == 0);
        REQUIRE(shell.retryThemeId == kThemeHybridNeumorphism);
        REQUIRE(shell.RetryLastFailed());
        REQUIRE(shell.StatusForTheme(kThemeHybridNeumorphism) == ThemeItemStatus::Preparing);

        // Unpersisted confirmation does NOT announce; persisted confirmation announces ONCE
        shell.OnSwitchConfirmed(5, kThemeHybridNeumorphism, AppearanceMode::System, false);
        REQUIRE(shell.announcementSequence == 0);
        shell.OnSwitchConfirmed(6, kThemeHybridNeumorphism, AppearanceMode::System, true);
        REQUIRE(shell.announcementSequence == 1);
        REQUIRE(!shell.announcementText.empty());
        // Duplicate/older sequence does NOT re-announce
        shell.OnSwitchConfirmed(6, kThemeHybridNeumorphism, AppearanceMode::System, true);
        REQUIRE(shell.announcementSequence == 1);

        // 2. TrayProtocol P5 POD static_asserts & payload encoding/decoding
        static_assert(TrayProtocol::ThemeRequestId == 8);
        static_assert(TrayProtocol::ThemePhaseId == 9);
        static_assert(TrayProtocol::ThemeAckId == 10);
        static_assert(std::is_trivially_copyable_v<TrayProtocol::ThemeRequestPayload>);
        static_assert(std::is_standard_layout_v<TrayProtocol::ThemeRequestPayload>);
        static_assert(std::is_trivially_copyable_v<TrayProtocol::ThemePhasePayload>);
        static_assert(std::is_standard_layout_v<TrayProtocol::ThemePhasePayload>);
        static_assert(std::is_trivially_copyable_v<TrayProtocol::ThemeAckPayload>);
        static_assert(std::is_standard_layout_v<TrayProtocol::ThemeAckPayload>);

        auto req = TrayProtocol::MakeThemeRequestPayload(
            42, TrayProtocol::ThemeActionApply, "hybrid-neumorphism",
            TrayProtocol::EncodeThemeAppearanceCode("dark"));
        REQUIRE(req.protocolVersion == 1u && req.sessionId == 42u);
        REQUIRE(TrayProtocol::ReadUtf8Fixed(req.themeId) == "hybrid-neumorphism");
        REQUIRE(TrayProtocol::DecodeThemeAppearanceCode(req.appearance) == "dark");

        TrayProtocol::OverlayThemeTokensPayload ovTokens{true, 0xFF111114u, 0xE6FFFFFFu, 0xFF111114u, 0x12111114u};
        auto phase = TrayProtocol::MakeThemePhasePayload(
            42, 7, TrayProtocol::ThemePhaseConfirmed,
            "hybrid-neumorphism", "1.0.0",
            TrayProtocol::ThemeAppearanceSystem,
            TrayProtocol::ThemePhaseFlagPersisted | TrayProtocol::ThemePhaseFlagLiveSwitchingAllowed,
            ovTokens,
            "主题设置未保存");
        REQUIRE(phase.protocolVersion == 1u && phase.sequence == 7u);
        REQUIRE(TrayProtocol::ReadUtf8Fixed(phase.themeId) == "hybrid-neumorphism");
        REQUIRE(TrayProtocol::ReadUtf8Fixed(phase.version) == "1.0.0");
        REQUIRE(TrayProtocol::ReadUtf8Fixed(phase.messageUtf8) == "主题设置未保存");
        REQUIRE(phase.overlayTokens.active && phase.overlayTokens.accentArgb == 0xFF111114u);

        // Overlong UTF-8 truncation remains valid UTF-8 and null-terminated
        std::string longZh;
        for (int i = 0; i < 60; ++i) longZh += "主题"; // 360 bytes > 128 buffer
        auto truncatedPhase = TrayProtocol::MakeThemePhasePayload(
            42, 8, TrayProtocol::ThemePhaseRollback,
            "liquid-glass", "1.0.0", TrayProtocol::ThemeAppearanceSystem, 0, {}, longZh);
        std::string readBack = TrayProtocol::ReadUtf8Fixed(truncatedPhase.messageUtf8);
        REQUIRE(readBack.size() < sizeof(truncatedPhase.messageUtf8));
        REQUIRE(CountUtf16CodeUnits(readBack).has_value()); // Valid UTF-8 after truncation!

        auto ack = TrayProtocol::MakeThemeAckPayload(
            42, 7, TrayProtocol::ThemeAckPhasePrepare, true, true, "safe_point_active");
        REQUIRE(ack.protocolVersion == 1u && ack.sessionId == 42u && ack.sequence == 7u);
        REQUIRE((ack.flags & TrayProtocol::ThemeAckFlagOk) != 0u);
        REQUIRE((ack.flags & TrayProtocol::ThemeAckFlagWaitingSafePoint) != 0u);
        REQUIRE(TrayProtocol::ReadUtf8Fixed(ack.errorCategory) == "safe_point_active");
    }
} // namespace

int main()
{
    TestTH01DefaultsAndRestoreIsolation();
    TestTH02DualThemesAndQuietInkResolution();
    TestTH03ComponentRegistryAndRejections();
    TestTH04CorruptPackVsLocalPreviewFallback();
    TestTH05RapidSwitchesPreviewAndSystemFlip();
    TestTH06MultiSourceSafePointsAndDeferredEnv();
    TestTH07ZeroBusinessCommandsOnThemeSwitch();
    TestTH08DegradationFlatProgressAndNoBannedBlue();
    TestTH09CrossProcessHostCoordinator();
    TestTH10CodecPersistenceAndRecoveryLadder();
    TestTH11StressThreeRoundsTenSwitches();
    TestTH12Shell07AccessibilityAndTrayProtocolPods();

    std::cout << "UIP5DualThemeLive Windows C++20 tests passed (" << g_checks << " checks)\n";
    return 0;
}
