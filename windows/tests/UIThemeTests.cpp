#include "UIThemeEngine.h"

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace UITheme;

namespace
{
    int gChecks = 0;

    void Require(bool cond, int line, char const* expr, std::string const& detail = {})
    {
        ++gChecks;
        if (!cond)
        {
            std::cerr << "REQUIRE FAILED at line " << line << ": " << expr;
            if (!detail.empty()) std::cerr << " [" << detail << "]";
            std::cerr << "\n";
            std::abort();
        }
    }

#define REQUIRE(expr) Require(static_cast<bool>(expr), __LINE__, #expr)
#define REQUIRE_MSG(expr, msg) Require(static_cast<bool>(expr), __LINE__, #expr, (msg))

    constexpr bool Near(double a, double b, double eps = 1e-9) noexcept
    {
        return (a > b ? a - b : b - a) <= eps;
    }

    // THEME.md 4.2 canonical quiet-ink example.
    constexpr std::string_view kQuietInkJson = R"json({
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
  },
  "previews": {
    "light": "assets/preview-light.png",
    "dark": "assets/preview-dark.png"
  }
})json";

    // source-space fixture: distinct spacing/typography & selective Display-04 vs Base-05 overrides.
    constexpr std::string_view kSourceSpaceJson = R"json({
  "schemaVersion": 1,
  "id": "source-space",
  "version": "1.2.0",
  "minAppVersion": "2.8.0",
  "name": { "zh-CN": "信源空间", "en": "Source Space" },
  "base": "liquid-glass",
  "tokens": {
    "common": {
      "type.body": { "family": "serif", "size": 16, "weight": 500, "tabular": false },
      "type.number": { "family": "mono", "size": 24, "weight": 700, "tabular": true },
      "space.inline": 6,
      "space.row": 18,
      "space.card": 20,
      "radius.card": 16,
      "stroke.thin": 1.25,
      "icon.family": "filled",
      "motion.feedback": 80,
      "motion.transition": 240
    },
    "light": {
      "color.canvas": "#EFF1F4",
      "color.hover": "#E2E6EC",
      "color.selected": "#18181DF0",
      "color.onSelected": "#FFFFFF"
    },
    "dark": {
      "color.canvas": "#0E1014",
      "color.hover": "#343742",
      "color.selected": "#F0F0F5F2",
      "color.onSelected": "#111114"
    }
  },
  "recipes": {
    "choice": {
      "slots": { "gap": "$space.inline", "icons": "$icon.family" },
      "states": {
        "hover": { "fill": "$color.hover" },
        "selected": { "fill": "$color.selected", "text": "$color.onSelected" }
      }
    },
    "status": {
      "states": {
        "warning": { "mark": "$color.warning", "text": "$color.warningText" },
        "error": { "mark": "$color.error", "text": "$color.errorText" }
      }
    }
  },
  "components": {
    "Display-04": {
      "slots": { "gap": "$space.row", "duration": "$motion.transition" }
    }
  }
})json";

    // zero-values fixture: verifies numeric 0 is preserved and never falls back to built-in defaults.
    constexpr std::string_view kZeroValuesJson = R"json({
  "schemaVersion": 1,
  "id": "zero-values",
  "version": "1.0.0",
  "minAppVersion": "2.8.0",
  "name": { "zh-CN": "零值测试", "en": "Zero Values" },
  "base": "liquid-glass",
  "tokens": {
    "common": {
      "space.inline": 0,
      "space.row": 0,
      "space.card": 0,
      "space.page": 0,
      "space.section": 0,
      "radius.card": 0,
      "radius.hero": 0,
      "radius.well": 0,
      "motion.feedback": 0,
      "motion.transition": 0
    },
    "light": {},
    "dark": {}
  }
})json";

    void TestColorAndSemVer()
    {
        auto c1 = ColorValue::ParseHex("#111114");
        REQUIRE(c1.has_value());
        REQUIRE(c1->r == 0x11 && c1->g == 0x11 && c1->b == 0x14 && c1->a == 0xFF);
        REQUIRE(c1->ToHexRGBA() == "#111114FF");
        REQUIRE(c1->ToArgb32() == 0xFF111114u);
        REQUIRE(c1->Rgb24() == 0x111114u);
        REQUIRE(!c1->IsBannedDesignBlue());

        auto c2 = ColorValue::ParseHex("#1a9e6f80");
        REQUIRE(c2.has_value());
        REQUIRE(c2->ToHexRGBA() == "#1A9E6F80");
        REQUIRE(c2->ToArgb32() == 0x801A9E6Fu);
        REQUIRE(c2->WithAlpha(0xFF).ToArgb32() == 0xFF1A9E6Fu);
        REQUIRE(c2->WithMinAlpha(0x59).a == 0x80);
        REQUIRE(c2->WithMinAlpha(0xC0).a == 0xC0);

        // Invalid hex formats
        REQUIRE(!ColorValue::ParseHex("").has_value());
        REQUIRE(!ColorValue::ParseHex("#FFF").has_value());
        REQUIRE(!ColorValue::ParseHex("111114").has_value());
        REQUIRE(!ColorValue::ParseHex("#11111G").has_value());
        REQUIRE(!ColorValue::ParseHex("#111114FFF").has_value());

        // Banned design blues (both #RRGGBB and #RRGGBBAA forms)
        auto banned1 = ColorValue::ParseHex("#0071E3");
        auto banned2 = ColorValue::ParseHex("#007AFF80");
        REQUIRE(banned1.has_value() && banned1->IsBannedDesignBlue());
        REQUIRE(banned2.has_value() && banned2->IsBannedDesignBlue());

        // SemVer strict parsing and ordering
        auto v0 = SemVer::ParseStrict("0.0.0");
        auto v1 = SemVer::ParseStrict("2.8.0");
        auto v2 = SemVer::ParseStrict("2.10.1");
        auto v3 = SemVer::ParseStrict("3.0.0");
        REQUIRE(v0 && v1 && v2 && v3);
        REQUIRE(*v0 < *v1 && *v1 < *v2 && *v2 < *v3);
        REQUIRE(v2->ToString() == "2.10.1");

        REQUIRE(!SemVer::ParseStrict("").has_value());
        REQUIRE(!SemVer::ParseStrict("v1.0.0").has_value());
        REQUIRE(!SemVer::ParseStrict("1.0").has_value());
        REQUIRE(!SemVer::ParseStrict("1.0.0.0").has_value());
        REQUIRE(!SemVer::ParseStrict("01.0.0").has_value());
        REQUIRE(!SemVer::ParseStrict("1.00.0").has_value());
        REQUIRE(!SemVer::ParseStrict("1.0.01").has_value());
        REQUIRE(!SemVer::ParseStrict("1.0.0-alpha").has_value());
        REQUIRE(!SemVer::ParseStrict("1.0.0+build1").has_value());
        REQUIRE(!SemVer::ParseStrict("1.a.0").has_value());
    }

    void TestRegistryAndOpenSlots()
    {
        REQUIRE(Registry::kComponents.size() == 63);
        REQUIRE(kAllStyleGroups.size() == 13);
        REQUIRE(kAllSlots.size() == 15);
        REQUIRE(kStatePriorityOrder.size() == 8);

        // Verify all 63 component IDs are unique and counts per group match THEME.md 5.2 exactly.
        std::set<std::string_view> seenIds;
        std::array<int, kStyleGroupCount> groupCounts{};
        for (auto const& entry : Registry::kComponents)
        {
            REQUIRE(seenIds.insert(entry.id).second);
            auto found = Registry::GroupForComponent(entry.id);
            REQUIRE(found.has_value() && *found == entry.group);
            ++groupCounts[static_cast<size_t>(entry.group)];
        }
        REQUIRE(seenIds.size() == 63);

        // Expected counts: 10+3+6+2+4+4+9+3+2+4+7+5+4 = 63
        REQUIRE(groupCounts[static_cast<size_t>(StyleGroup::Surface)]  == 10);
        REQUIRE(groupCounts[static_cast<size_t>(StyleGroup::Action)]   == 3);
        REQUIRE(groupCounts[static_cast<size_t>(StyleGroup::Choice)]   == 6);
        REQUIRE(groupCounts[static_cast<size_t>(StyleGroup::Toggle)]   == 2);
        REQUIRE(groupCounts[static_cast<size_t>(StyleGroup::Range)]    == 4);
        REQUIRE(groupCounts[static_cast<size_t>(StyleGroup::Field)]    == 4);
        REQUIRE(groupCounts[static_cast<size_t>(StyleGroup::Status)]   == 9);
        REQUIRE(groupCounts[static_cast<size_t>(StyleGroup::Progress)] == 3);
        REQUIRE(groupCounts[static_cast<size_t>(StyleGroup::Native)]   == 2);
        REQUIRE(groupCounts[static_cast<size_t>(StyleGroup::Chrome)]   == 4);
        REQUIRE(groupCounts[static_cast<size_t>(StyleGroup::Form)]     == 7);
        REQUIRE(groupCounts[static_cast<size_t>(StyleGroup::Diagram)]  == 5);
        REQUIRE(groupCounts[static_cast<size_t>(StyleGroup::Overlay)]  == 4);

        // Verify every prefix range exists cleanly:
        auto checkRange = [](std::string const& prefix, int count) {
            for (int i = 1; i <= count; ++i)
            {
                std::string id = prefix + (i < 10 ? "-0" : "-") + std::to_string(i);
                REQUIRE_MSG(Registry::GroupForComponent(id).has_value(), id);
            }
        };
        checkRange("Base", 12);
        checkRange("Shell", 7);
        checkRange("Display", 11);
        checkRange("Layout", 5);
        checkRange("Peer", 7);
        checkRange("File", 7);
        checkRange("Audio", 9);
        checkRange("System", 5);

        // Spot-check open_slots whitelist per group
        REQUIRE(Registry::IsSlotOpen(StyleGroup::Surface, Slot::Radius));
        REQUIRE(!Registry::IsSlotOpen(StyleGroup::Surface, Slot::Material));
        REQUIRE(Registry::IsSlotOpen(StyleGroup::Action, Slot::Material));
        REQUIRE(!Registry::IsSlotOpen(StyleGroup::Action, Slot::Radius));
        REQUIRE(Registry::IsSlotOpen(StyleGroup::Choice, Slot::Fill));
        REQUIRE(!Registry::IsSlotOpen(StyleGroup::Choice, Slot::Material));
        REQUIRE(Registry::IsSlotOpen(StyleGroup::Toggle, Slot::Track));
        REQUIRE(!Registry::IsSlotOpen(StyleGroup::Toggle, Slot::Fill));
        REQUIRE(Registry::IsSlotOpen(StyleGroup::Range, Slot::ValueFont));
        REQUIRE(!Registry::IsSlotOpen(StyleGroup::Range, Slot::LabelFont));
        REQUIRE(Registry::IsSlotOpen(StyleGroup::Field, Slot::Stroke));
        REQUIRE(!Registry::IsSlotOpen(StyleGroup::Field, Slot::Duration));
        REQUIRE(Registry::IsSlotOpen(StyleGroup::Status, Slot::Mark));
        REQUIRE(!Registry::IsSlotOpen(StyleGroup::Status, Slot::Fill));
        REQUIRE(Registry::IsSlotOpen(StyleGroup::Progress, Slot::Track));
        REQUIRE(!Registry::IsSlotOpen(StyleGroup::Progress, Slot::Fill));
        REQUIRE(Registry::IsSlotOpen(StyleGroup::Native, Slot::Text));
        REQUIRE(!Registry::IsSlotOpen(StyleGroup::Native, Slot::Fill));
        REQUIRE(Registry::IsSlotOpen(StyleGroup::Chrome, Slot::Material));
        REQUIRE(!Registry::IsSlotOpen(StyleGroup::Chrome, Slot::Radius));
        REQUIRE(Registry::IsSlotOpen(StyleGroup::Form, Slot::Line));
        REQUIRE(!Registry::IsSlotOpen(StyleGroup::Form, Slot::Fill));
        REQUIRE(Registry::IsSlotOpen(StyleGroup::Diagram, Slot::Mark));
        REQUIRE(!Registry::IsSlotOpen(StyleGroup::Diagram, Slot::Duration));
        REQUIRE(Registry::IsSlotOpen(StyleGroup::Overlay, Slot::Material));
        REQUIRE(!Registry::IsSlotOpen(StyleGroup::Overlay, Slot::Line));

        // State-mutable slots check
        REQUIRE(Registry::IsStateMutableSlot(Slot::Fill));
        REQUIRE(Registry::IsStateMutableSlot(Slot::Text));
        REQUIRE(Registry::IsStateMutableSlot(Slot::Detail));
        REQUIRE(Registry::IsStateMutableSlot(Slot::Line));
        REQUIRE(Registry::IsStateMutableSlot(Slot::Track));
        REQUIRE(Registry::IsStateMutableSlot(Slot::Indicator));
        REQUIRE(Registry::IsStateMutableSlot(Slot::Mark));
        REQUIRE(!Registry::IsStateMutableSlot(Slot::LabelFont));
        REQUIRE(!Registry::IsStateMutableSlot(Slot::ValueFont));
        REQUIRE(!Registry::IsStateMutableSlot(Slot::Gap));
        REQUIRE(!Registry::IsStateMutableSlot(Slot::Radius));
        REQUIRE(!Registry::IsStateMutableSlot(Slot::Stroke));
        REQUIRE(!Registry::IsStateMutableSlot(Slot::Material));
        REQUIRE(!Registry::IsStateMutableSlot(Slot::Icons));
        REQUIRE(!Registry::IsStateMutableSlot(Slot::Duration));

        // Token ref rules check
        REQUIRE(Registry::IsAllowedTokenRef("$color.surface", Slot::Fill));
        REQUIRE(!Registry::IsAllowedTokenRef("$color.ink", Slot::Fill));
        REQUIRE(!Registry::IsAllowedTokenRef("$color.positive", Slot::Fill));
        REQUIRE(Registry::IsAllowedTokenRef("$color.warningText", Slot::Text, ControlState::Warning));
        REQUIRE(!Registry::IsAllowedTokenRef("$color.warningText", Slot::Text, std::nullopt));
        REQUIRE(!Registry::IsAllowedTokenRef("$color.warning", Slot::Text, ControlState::Warning));
        REQUIRE(Registry::IsAllowedTokenRef("$color.warning", Slot::Mark, ControlState::Warning));
        REQUIRE(Registry::IsAllowedTokenRef("$color.error", Slot::Indicator, ControlState::Error));
        REQUIRE(!Registry::IsAllowedTokenRef("$color.error", Slot::Indicator, ControlState::Warning));
        REQUIRE(Registry::IsAllowedTokenRef("$color.errorText", Slot::Detail, ControlState::Error));
        REQUIRE(!Registry::IsAllowedTokenRef("$color.positive", Slot::Mark, ControlState::Selected));
        REQUIRE(Registry::IsAllowedTokenRef("$type.body", Slot::LabelFont));
        REQUIRE(!Registry::IsAllowedTokenRef("$type.number", Slot::LabelFont));
        REQUIRE(Registry::IsAllowedTokenRef("$type.number", Slot::ValueFont));
        REQUIRE(!Registry::IsAllowedTokenRef("$type.body", Slot::ValueFont));
    }

    void TestResolutionAndDegradation()
    {
        auto lgDef = BuiltinLiquidGlassDefinition();
        auto hnDef = BuiltinHybridNeumorphismDefinition();
        auto qiRes = ValidateThemeJson(kQuietInkJson);
        REQUIRE(qiRes.ok && qiRes.definition.has_value());
        auto ssRes = ValidateThemeJson(kSourceSpaceJson);
        REQUIRE(ssRes.ok && ssRes.definition.has_value());
        auto zvRes = ValidateThemeJson(kZeroValuesJson);
        REQUIRE(zvRes.ok && zvRes.definition.has_value());

        // 1. Liquid Glass Light & Dark baseline tokens (THEME.md 3.2 exact values)
        Environment lightEnv{ResolvedMode::Light, false, false, false, true, 1.0};
        Environment darkEnv{ResolvedMode::Dark, false, false, false, true, 1.0};

        auto lgLight = Resolve(lgDef, AppearanceMode::System, lightEnv, 1);
        REQUIRE(lgLight.effectiveMode == ResolvedMode::Light);
        REQUIRE(lgLight.tokens.Color("color.canvas").ToHexRGBA() == "#F3F4F6FF");
        REQUIRE(lgLight.tokens.Color("color.surface").ToHexRGBA() == "#FFFFFFE6");
        REQUIRE(lgLight.tokens.Color("color.ink").ToHexRGBA() == "#111114FF");
        REQUIRE(lgLight.tokens.Color("color.secondary").ToHexRGBA() == "#63636AFF");
        REQUIRE(lgLight.tokens.Color("color.selected").ToHexRGBA() == "#111114EB");
        REQUIRE(lgLight.tokens.Color("color.line").ToHexRGBA() == "#11111412");
        REQUIRE(lgLight.tokens.Color("color.positive").ToHexRGBA() == "#1A9E6FFF");
        REQUIRE(lgLight.tokens.Color("color.glassFallback").ToHexRGBA() == "#FFFFFFC2");
        REQUIRE(lgLight.tokens.Color("color.glassFallback").ToArgb32() == 0xC2FFFFFFu);
        REQUIRE(lgLight.tokens.materialContent == MaterialKind::Solid);
        REQUIRE(lgLight.tokens.materialFloating == MaterialKind::Glass);
        REQUIRE(lgLight.tokens.materialPrimary == MaterialKind::InkGlass);
        REQUIRE(lgLight.tokens.motionFeedback == 100);
        REQUIRE(lgLight.tokens.motionTransition == 200);
        REQUIRE(Near(lgLight.tokens.radiusCard, 26.0));
        REQUIRE(Near(lgLight.tokens.strokeThin, 0.5));
        REQUIRE(Near(lgLight.tokens.strokeFocus, 2.0));

        auto lgDark = Resolve(lgDef, AppearanceMode::System, darkEnv, 2);
        REQUIRE(lgDark.effectiveMode == ResolvedMode::Dark);
        REQUIRE(lgDark.tokens.Color("color.canvas").ToHexRGBA() == "#111215FF");
        REQUIRE(lgDark.tokens.Color("color.surface").ToHexRGBA() == "#1C1D22EB");
        REQUIRE(lgDark.tokens.Color("color.ink").ToHexRGBA() == "#F4F4F7FF");
        REQUIRE(lgDark.tokens.Color("color.secondary").ToHexRGBA() == "#9C9CA5FF");
        REQUIRE(lgDark.tokens.Color("color.selected").ToHexRGBA() == "#F4F4F7F2");
        REQUIRE(lgDark.tokens.Color("color.onSelected").ToHexRGBA() == "#111114FF");
        REQUIRE(lgDark.tokens.Color("color.line").ToHexRGBA() == "#FFFFFF14");
        REQUIRE(lgDark.tokens.Color("color.glassFallback").ToHexRGBA() == "#23252CD6");
        REQUIRE(lgDark.tokens.Color("color.glassFallback").ToArgb32() == 0xD623252Cu);

        // Verify no banned blues in built-in light/dark palettes
        for (auto const& [k, c] : lgLight.tokens.colors) REQUIRE_MSG(!c.IsBannedDesignBlue(), k);
        for (auto const& [k, c] : lgDark.tokens.colors)  REQUIRE_MSG(!c.IsBannedDesignBlue(), k);

        // 2. Hybrid Neumorphism (monochrome opaque surfaces, solid materials)
        auto hnLight = Resolve(hnDef, AppearanceMode::Light, lightEnv, 3);
        REQUIRE(hnLight.tokens.Color("color.surface").a == 0xFF);
        REQUIRE(hnLight.tokens.materialContent == MaterialKind::Solid);
        REQUIRE(hnLight.tokens.materialFloating == MaterialKind::Solid);
        REQUIRE(hnLight.tokens.materialPrimary == MaterialKind::Solid);
        REQUIRE(Near(hnLight.tokens.radiusCard, 18.0));
        REQUIRE(hnLight.tokens.Color("color.surface").ToHexRGBA() == "#F7F9FCFF");
        auto hnDark = Resolve(hnDef, AppearanceMode::Dark, lightEnv, 4);
        REQUIRE(hnDark.effectiveMode == ResolvedMode::Dark);
        REQUIRE(hnDark.tokens.Color("color.surface").a == 0xFF);
        for (auto const& [k, c] : hnLight.tokens.colors) REQUIRE_MSG(!c.IsBannedDesignBlue(), k);
        for (auto const& [k, c] : hnDark.tokens.colors)  REQUIRE_MSG(!c.IsBannedDesignBlue(), k);

        // 3. quiet-ink exact THEME.md 4.2 assertions
        auto qiLight = Resolve(*qiRes.definition, AppearanceMode::Light, lightEnv, 5);
        REQUIRE(qiLight.tokens.Color("color.secondary").ToHexRGBA() == "#595960FF");
        REQUIRE(Near(qiLight.tokens.typeNumber.size, 28.0));
        REQUIRE(qiLight.tokens.typeNumber.weight == 600);
        REQUIRE(qiLight.tokens.typeNumber.tabular == true);
        REQUIRE(qiLight.tokens.motionTransition == 160);
        REQUIRE(qiLight.tokens.savedMotionTransition == 160);

        auto qiDisplay04Idle = qiLight.ResolveComponent("Display-04");
        auto qiBase05Idle = qiLight.ResolveComponent("Base-05");
        auto qiBase06 = qiLight.ResolveComponent("Base-06");
        REQUIRE(Near(qiDisplay04Idle.gap, 12.0));
        REQUIRE(Near(qiBase05Idle.gap, 8.0));
        REQUIRE(Near(qiBase06.valueFont.size, 28.0));

        // Hover vs Selected+Hover vs Disabled+Hover on Display-04
        auto qiDisplay04Hover = qiLight.ResolveComponent("Display-04", StateBit(ControlState::Hover));
        REQUIRE(qiDisplay04Hover.fill.ToHexRGBA() == "#ECEEF2FF");

        auto qiDisplay04SelHover = qiLight.ResolveComponent(
            "Display-04", StateBit(ControlState::Selected) | StateBit(ControlState::Hover));
        REQUIRE(qiDisplay04SelHover.fill.ToHexRGBA() == "#111114EB");
        REQUIRE(qiDisplay04SelHover.text.ToHexRGBA() == "#FFFFFFFF");

        auto qiDisplay04DisHover = qiLight.ResolveComponent(
            "Display-04", StateBit(ControlState::Disabled) | StateBit(ControlState::Hover) | StateBit(ControlState::Pressed));
        REQUIRE(!HasState(qiDisplay04DisHover.effectiveStates, ControlState::Hover));
        REQUIRE(!HasState(qiDisplay04DisHover.effectiveStates, ControlState::Pressed));
        REQUIRE(HasState(qiDisplay04DisHover.effectiveStates, ControlState::Disabled));
        REQUIRE(qiDisplay04DisHover.fill.ToHexRGBA() == "#FFFFFFE6");
        REQUIRE(qiDisplay04DisHover.text.ToHexRGBA() == "#595960FF");

        // quiet-ink dark & reduceMotion
        Environment reduceMotionDark{ResolvedMode::Dark, false, false, true, true, 1.0};
        auto qiDarkRM = Resolve(*qiRes.definition, AppearanceMode::System, reduceMotionDark, 6);
        REQUIRE(qiDarkRM.tokens.Color("color.secondary").ToHexRGBA() == "#B5B5BCFF");
        REQUIRE(qiDarkRM.tokens.motionFeedback == 0);
        REQUIRE(qiDarkRM.tokens.motionTransition == 0);
        REQUIRE(qiDarkRM.tokens.savedMotionFeedback == 100);
        REQUIRE(qiDarkRM.tokens.savedMotionTransition == 160);

        // 4. source-space assertions (Display-04 vs Base-05 + Warning/Error states)
        auto ssLight = Resolve(*ssRes.definition, AppearanceMode::Light, lightEnv, 7);
        auto ssDisplay04 = ssLight.ResolveComponent("Display-04");
        auto ssBase05 = ssLight.ResolveComponent("Base-05");
        REQUIRE(Near(ssDisplay04.gap, 18.0));
        REQUIRE(ssDisplay04.duration == 240);
        REQUIRE(Near(ssBase05.gap, 6.0));
        REQUIRE(ssBase05.duration == 80);
        REQUIRE(ssBase05.icons == IconFamily::Filled);

        auto ssStatusWarn = ssLight.ResolveComponent("Base-09", StateBit(ControlState::Warning));
        REQUIRE(ssStatusWarn.mark.ToHexRGBA() == "#D97706FF");
        REQUIRE(ssStatusWarn.text.ToHexRGBA() == "#9A5200FF");
        auto ssStatusErr = ssLight.ResolveComponent("Base-09", StateBit(ControlState::Warning) | StateBit(ControlState::Error));
        // Error outranks Warning in state priority
        REQUIRE(ssStatusErr.mark.ToHexRGBA() == "#D9480FFF");
        REQUIRE(ssStatusErr.text.ToHexRGBA() == "#B33606FF");

        // 5. zero-values assertions: numeric 0 must NEVER fall back to built-in non-zero defaults
        auto zvSnap = Resolve(*zvRes.definition, AppearanceMode::Light, lightEnv, 8);
        REQUIRE(Near(zvSnap.tokens.spaceInline, 0.0));
        REQUIRE(Near(zvSnap.tokens.spaceRow, 0.0));
        REQUIRE(Near(zvSnap.tokens.spaceCard, 0.0));
        REQUIRE(Near(zvSnap.tokens.spacePage, 0.0));
        REQUIRE(Near(zvSnap.tokens.spaceSection, 0.0));
        REQUIRE(Near(zvSnap.tokens.radiusCard, 0.0));
        REQUIRE(Near(zvSnap.tokens.radiusHero, 0.0));
        REQUIRE(Near(zvSnap.tokens.radiusWell, 0.0));
        REQUIRE(zvSnap.tokens.motionFeedback == 0);
        REQUIRE(zvSnap.tokens.motionTransition == 0);
        REQUIRE(zvSnap.tokens.savedMotionFeedback == 0);
        REQUIRE(zvSnap.tokens.savedMotionTransition == 0);
        auto zvCard = zvSnap.ResolveComponent("Base-01");
        REQUIRE(Near(zvCard.gap, 0.0));
        REQUIRE(Near(zvCard.radius, 0.0));

        // 6. Concentric radius floor 0
        REQUIRE(Near(ConcentricRadius(26.0, 14.0), 12.0));
        REQUIRE(Near(ConcentricRadius(26.0, 26.0), 0.0));
        REQUIRE(Near(ConcentricRadius(9.0, 20.0), 0.0));
        REQUIRE(Near(ConcentricRadius(0.0, 10.0), 0.0));

        // 7. Degradation: supportsGlass = false
        Environment noGlassEnv{ResolvedMode::Light, false, false, false, false, 1.0};
        auto lgNoGlass = Resolve(lgDef, AppearanceMode::Light, noGlassEnv, 9);
        REQUIRE(lgNoGlass.tokens.materialFloating == MaterialKind::Solid);
        REQUIRE(lgNoGlass.tokens.materialPrimary == MaterialKind::Solid);
        // Without reduceTransparency, glassFallback keeps its configured alpha
        REQUIRE(lgNoGlass.tokens.Color("color.glassFallback").a == 0xC2);

        // 8. Degradation: reduceTransparency = true
        Environment redTransEnv{ResolvedMode::Light, false, true, false, true, 1.0};
        auto lgRedTrans = Resolve(lgDef, AppearanceMode::Light, redTransEnv, 10);
        REQUIRE(lgRedTrans.tokens.materialFloating == MaterialKind::Solid);
        REQUIRE(lgRedTrans.tokens.materialPrimary == MaterialKind::Solid);
        REQUIRE(lgRedTrans.tokens.Color("color.glassFallback").a == 0xFF);
        auto chromeRedTrans = lgRedTrans.ResolveComponent("Shell-02");
        REQUIRE(chromeRedTrans.material == MaterialKind::Solid);

        // 9. Degradation: highContrast = true
        Environment hcEnv{ResolvedMode::Dark, true, false, false, true, 1.0};
        auto lgHC = Resolve(lgDef, AppearanceMode::Dark, hcEnv, 11);
        REQUIRE(lgHC.tokens.Color("color.line").a >= 0x59);
        REQUIRE(lgHC.tokens.Color("color.surface").a >= 0xF5);
        REQUIRE(lgHC.tokens.strokeThin >= 1.0);
        REQUIRE(lgHC.tokens.strokeFocus >= 2.5);
        REQUIRE(lgHC.tokens.materialFloating == MaterialKind::Solid);
        REQUIRE(lgHC.tokens.materialPrimary == MaterialKind::Solid);

        // 10. Localization fallback order
        REQUIRE(qiRes.definition->LocalizedName("zh-CN") == "静墨");
        REQUIRE(qiRes.definition->LocalizedName("zh_TW") == "静墨");
        REQUIRE(qiRes.definition->LocalizedName("en-US") == "Quiet Ink");
        REQUIRE(qiRes.definition->LocalizedName("fr-FR") == "Quiet Ink");
    }

    void ExpectInvalid(std::string_view json, std::string_view expectedPath, std::string_view label, ValidateOptions opts = {})
    {
        auto res = ValidateThemeJson(json, opts);
        REQUIRE_MSG(!res.ok && res.error.has_value(), std::string("Expected failure for: ") + std::string(label));
        REQUIRE_MSG(
            res.error->path == expectedPath,
            std::string(label) + ": expected path '" + std::string(expectedPath)
                + "', got '" + res.error->path + "' (" + res.error->category + ": " + res.error->message + ")");
    }

    void TestNegativeValidationCases()
    {
        // 1. schemaVersion = 0
        ExpectInvalid(R"({"schemaVersion":0,"id":"a","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"甲","en":"A"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}}})",
            "schemaVersion", "schemaVersion 0");

        // 2. schemaVersion = 2
        ExpectInvalid(R"({"schemaVersion":2,"id":"a","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"甲","en":"A"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}}})",
            "schemaVersion", "schemaVersion 2");

        // 3. Invalid id (uppercase / underscore / leading digit / trailing dash)
        ExpectInvalid(R"({"schemaVersion":1,"id":"Bad_Id","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"甲","en":"A"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}}})",
            "id", "invalid id uppercase/underscore");
        ExpectInvalid(R"({"schemaVersion":1,"id":"9theme","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"甲","en":"A"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}}})",
            "id", "invalid id leading digit");
        ExpectInvalid(R"({"schemaVersion":1,"id":"bad--id","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"甲","en":"A"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}}})",
            "id", "invalid id double hyphen");

        // 4. Reserved builtin id rejected when allowBuiltinId == false
        ExpectInvalid(R"({"schemaVersion":1,"id":"liquid-glass","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"甲","en":"A"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}}})",
            "id", "reserved liquid-glass id");

        // Verify allowBuiltinId == true accepts liquid-glass
        {
            ValidateOptions allowOpts{};
            allowOpts.allowBuiltinId = true;
            auto okBuiltin = ValidateThemeJson(
                R"({"schemaVersion":1,"id":"liquid-glass","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"液态玻璃","en":"Liquid Glass"},"tokens":{"common":{},"light":{},"dark":{}}})",
                allowOpts);
            REQUIRE(okBuiltin.ok);
        }

        // 5. Invalid semver (v prefix, leading zero, prerelease)
        ExpectInvalid(R"({"schemaVersion":1,"id":"a","version":"v1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"甲","en":"A"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}}})",
            "version", "semver v-prefix");
        ExpectInvalid(R"({"schemaVersion":1,"id":"a","version":"01.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"甲","en":"A"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}}})",
            "version", "semver leading zero");
        ExpectInvalid(R"({"schemaVersion":1,"id":"a","version":"1.0.0","minAppVersion":"2.8.0-rc1","name":{"zh-CN":"甲","en":"A"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}}})",
            "minAppVersion", "minAppVersion prerelease");

        // 6. Incompatible minAppVersion when appVersion is provided
        {
            ValidateOptions appOpts{};
            appOpts.appVersion = SemVer{2, 8, 0};
            ExpectInvalid(R"({"schemaVersion":1,"id":"a","version":"1.0.0","minAppVersion":"2.9.0","name":{"zh-CN":"甲","en":"A"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}}})",
                "minAppVersion", "minAppVersion exceeds appVersion", appOpts);
        }

        // 7. Missing required locale zh-CN / en
        ExpectInvalid(R"({"schemaVersion":1,"id":"a","version":"1.0.0","minAppVersion":"2.8.0","name":{"en":"A"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}}})",
            "name.zh-CN", "missing zh-CN locale");
        ExpectInvalid(R"({"schemaVersion":1,"id":"a","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"甲"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}}})",
            "name.en", "missing en locale");

        // 8. Markup injection in name
        ExpectInvalid(R"({"schemaVersion":1,"id":"a","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"<b>甲</b>","en":"A"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}}})",
            "name.zh-CN", "markup injection in name");

        // 9. Unknown top-level field
        ExpectInvalid(R"({"schemaVersion":1,"id":"a","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"甲","en":"A"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}},"extraField":true})",
            "extraField", "unknown top-level field");

        // 10. Duplicate JSON key (top-level and nested)
        ExpectInvalid(R"({"schemaVersion":1,"id":"a","id":"b","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"甲","en":"A"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}}})",
            "id", "duplicate top-level key");
        ExpectInvalid(R"({"schemaVersion":1,"id":"a","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"甲","en":"A"},"base":"liquid-glass","tokens":{"common":{},"light":{"color.ink":"#111114","color.ink":"#222226"},"dark":{}}})",
            "tokens.light.color.ink", "duplicate nested color key");

        // 11. Null values rejected
        ExpectInvalid(R"({"schemaVersion":1,"id":"a","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"甲","en":"A"},"base":"liquid-glass","tokens":{"common":{"space.inline":null},"light":{},"dark":{}}})",
            "tokens.common.space.inline", "null token value");
        ExpectInvalid(R"({"schemaVersion":1,"id":"a","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"甲","en":"A"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}},"recipes":null})",
            "recipes", "null recipes");

        // 12. Out-of-range font size / weight / space / radius / stroke / motion
        ExpectInvalid(R"({"schemaVersion":1,"id":"a","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"甲","en":"A"},"base":"liquid-glass","tokens":{"common":{"type.body":{"family":"system","size":11,"weight":400,"tabular":false}},"light":{},"dark":{}}})",
            "tokens.common.type.body.size", "font size below 12");
        ExpectInvalid(R"({"schemaVersion":1,"id":"a","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"甲","en":"A"},"base":"liquid-glass","tokens":{"common":{"type.body":{"family":"system","size":65,"weight":400,"tabular":false}},"light":{},"dark":{}}})",
            "tokens.common.type.body.size", "font size above 64");
        ExpectInvalid(R"({"schemaVersion":1,"id":"a","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"甲","en":"A"},"base":"liquid-glass","tokens":{"common":{"type.body":{"family":"system","size":15,"weight":450,"tabular":false}},"light":{},"dark":{}}})",
            "tokens.common.type.body.weight", "invalid font weight");
        ExpectInvalid(R"({"schemaVersion":1,"id":"a","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"甲","en":"A"},"base":"liquid-glass","tokens":{"common":{"space.card":49},"light":{},"dark":{}}})",
            "tokens.common.space.card", "space above 48");
        ExpectInvalid(R"({"schemaVersion":1,"id":"a","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"甲","en":"A"},"base":"liquid-glass","tokens":{"common":{"radius.card":41},"light":{},"dark":{}}})",
            "tokens.common.radius.card", "radius above 40");
        ExpectInvalid(R"({"schemaVersion":1,"id":"a","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"甲","en":"A"},"base":"liquid-glass","tokens":{"common":{"motion.transition":401},"light":{},"dark":{}}})",
            "tokens.common.motion.transition", "motion above 400");
        ExpectInvalid(R"({"schemaVersion":1,"id":"a","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"甲","en":"A"},"base":"liquid-glass","tokens":{"common":{"motion.feedback":12.5},"light":{},"dark":{}}})",
            "tokens.common.motion.feedback", "non-integer motion");
        ExpectInvalid(R"({"schemaVersion":1,"id":"a","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"甲","en":"A"},"base":"liquid-glass","tokens":{"common":{"material.content":"glass"},"light":{},"dark":{}}})",
            "tokens.common.material.content", "material.content must be solid");

        // 13. Banned blue colors (#0071E3 / #007AFF) in light and dark
        ExpectInvalid(R"({"schemaVersion":1,"id":"a","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"甲","en":"A"},"base":"liquid-glass","tokens":{"common":{},"light":{"color.selected":"#0071E3"},"dark":{}}})",
            "tokens.light.color.selected", "banned blue #0071E3 in light");
        ExpectInvalid(R"({"schemaVersion":1,"id":"a","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"甲","en":"A"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{"color.ink":"#007AFFCC"}}})",
            "tokens.dark.color.ink", "banned blue #007AFF in dark");

        // 14. Dark-only invalid color caught even without dark mode active
        ExpectInvalid(R"({"schemaVersion":1,"id":"a","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"甲","en":"A"},"base":"liquid-glass","tokens":{"common":{},"light":{"color.ink":"#111114"},"dark":{"color.ink":"not-a-color"}}})",
            "tokens.dark.color.ink", "dark-only malformed color");

        // 15. Cross-type token reference
        ExpectInvalid(R"({"schemaVersion":1,"id":"a","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"甲","en":"A"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}},"recipes":{"choice":{"slots":{"gap":"$color.ink"}}}})",
            "recipes.choice.slots.gap", "cross-type token reference");
        ExpectInvalid(R"({"schemaVersion":1,"id":"a","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"甲","en":"A"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}},"components":{"Base-06":{"slots":{"valueFont":"$type.body"}}}})",
            "components.Base-06.slots.valueFont", "valueFont must only reference $type.number");

        // 16. Unauthorized signal color in base slot or wrong state
        ExpectInvalid(R"({"schemaVersion":1,"id":"a","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"甲","en":"A"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}},"components":{"Base-09":{"slots":{"mark":"$color.positive"}}}})",
            "components.Base-09.slots.mark", "unauthorized positive signal color");
        ExpectInvalid(R"({"schemaVersion":1,"id":"a","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"甲","en":"A"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}},"components":{"Base-09":{"states":{"hover":{"mark":"$color.error"}}}}})",
            "components.Base-09.states.hover.mark", "error signal color in hover state");

        // 17. Slot outside style group whitelist
        ExpectInvalid(R"({"schemaVersion":1,"id":"a","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"甲","en":"A"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}},"recipes":{"surface":{"slots":{"material":"$material.floating"}}}})",
            "recipes.surface.slots.material", "surface group cannot open material");
        ExpectInvalid(R"({"schemaVersion":1,"id":"a","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"甲","en":"A"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}},"components":{"Shell-01":{"slots":{"fill":"$color.surface"}}}})",
            "components.Shell-01.slots.fill", "native group cannot open fill");

        // 18. State modifying geometry / typography / duration
        ExpectInvalid(R"({"schemaVersion":1,"id":"a","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"甲","en":"A"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}},"components":{"Display-04":{"states":{"hover":{"gap":"$space.row"}}}}})",
            "components.Display-04.states.hover.gap", "state modifying gap geometry");
        ExpectInvalid(R"({"schemaVersion":1,"id":"a","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"甲","en":"A"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}},"components":{"Base-01":{"states":{"hover":{"radius":"$radius.well"}}}}})",
            "components.Base-01.states.hover.radius", "state modifying radius geometry");

        // 19. Preview path traversal, absolute path, URL, backslash, wrong slot filename
        ExpectInvalid(R"({"schemaVersion":1,"id":"a","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"甲","en":"A"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}},"previews":{"light":"../secret.png"}})",
            "previews.light", "preview path traversal");
        ExpectInvalid(R"({"schemaVersion":1,"id":"a","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"甲","en":"A"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}},"previews":{"dark":"/etc/passwd"}})",
            "previews.dark", "preview absolute path");
        ExpectInvalid(R"({"schemaVersion":1,"id":"a","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"甲","en":"A"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}},"previews":{"light":"https://example.com/p.png"}})",
            "previews.light", "preview remote URL");
        ExpectInvalid(R"({"schemaVersion":1,"id":"a","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"甲","en":"A"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}},"previews":{"light":"assets\\preview-light.png"}})",
            "previews.light", "preview backslash path");
        ExpectInvalid(R"({"schemaVersion":1,"id":"a","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"甲","en":"A"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}},"previews":{"light":"assets/preview-dark.png"}})",
            "previews.light", "preview wrong mode asset");

        // 20. Strict JSON syntax checks: comment, trailing comma, trailing junk, size limit, depth limit
        REQUIRE(!StrictJsonParser::Parse("/* comment */ {}").ok);
        REQUIRE(!StrictJsonParser::Parse("{\"a\":1,}").ok);
        REQUIRE(!StrictJsonParser::Parse("{}{}").ok);
        {
            std::string huge(StrictJsonParser::kMaxBytes + 1, ' ');
            auto r = StrictJsonParser::Parse(huge);
            REQUIRE(!r.ok && r.error && r.error->category == "size_limit");
        }
        {
            std::string deep = "{\"a\":{\"b\":{\"c\":{\"d\":{\"e\":{\"f\":{\"g\":{\"h\":{\"i\":{\"j\":{\"k\":{\"l\":{\"m\":1}}}}}}}}}}}}}";
            auto r = StrictJsonParser::Parse(deep);
            REQUIRE(!r.ok && r.error && r.error->category == "depth_limit");
        }
    }

    void TestCoordinatorTransactions()
    {
        bool allowPersist = true;
        int persistCalls = 0;
        std::optional<PersistedRecord> savedRecord;

        Environment env{ResolvedMode::Light, false, false, false, true, 1.0};
        Coordinator coord(env, [&](PersistedRecord const& rec) {
            ++persistCalls;
            if (!allowPersist) return false;
            savedRecord = rec;
            return true;
        }, SemVer{2, 8, 0});

        REQUIRE(coord.Selection() == (ThemeSelection{"liquid-glass", AppearanceMode::System}));
        REQUIRE(coord.Active().themeId == "liquid-glass");
        REQUIRE(coord.Active().effectiveMode == ResolvedMode::Light);
        REQUIRE(!coord.Pending().has_value());
        REQUIRE(!coord.Preview().has_value());
        REQUIRE(coord.LastCommitted().has_value());
        REQUIRE(coord.LastCommitted()->themeId == "liquid-glass");
        REQUIRE(persistCalls == 0);

        // Register quiet-ink
        auto regQi = coord.RegisterThemeJson(kQuietInkJson);
        REQUIRE(regQi.ok);

        // 1. Out-of-order / late sequence rejection
        auto prep1 = coord.PrepareSwitch(ThemeSelection{"hybrid-neumorphism", AppearanceMode::Dark});
        REQUIRE(prep1.ok);
        auto prep2 = coord.PrepareSwitch(ThemeSelection{"quiet-ink", AppearanceMode::Light});
        REQUIRE(prep2.ok && prep2.sequence > prep1.sequence);

        // Late commit of prep1 must be rejected as Stale; active remains liquid-glass
        auto lateOutcome = coord.CommitPrepared(prep1.sequence);
        REQUIRE(lateOutcome.status == SwitchStatus::Stale);
        REQUIRE(coord.Active().themeId == "liquid-glass");
        REQUIRE(persistCalls == 0);

        // Latest sequence prep2 commits cleanly
        auto latestOutcome = coord.CommitPrepared(prep2.sequence);
        REQUIRE(latestOutcome.status == SwitchStatus::Committed);
        REQUIRE(coord.Active().themeId == "quiet-ink");
        REQUIRE(coord.Active().effectiveMode == ResolvedMode::Light);
        REQUIRE(coord.Selection() == (ThemeSelection{"quiet-ink", AppearanceMode::Light}));
        REQUIRE(persistCalls == 1);
        REQUIRE(savedRecord.has_value());
        REQUIRE(savedRecord->active.themeId == "quiet-ink");
        REQUIRE(savedRecord->previous.has_value() && savedRecord->previous->themeId == "liquid-glass");

        // 2. Waiting safe point during active interaction + CancelPending
        coord.SetInteractionActive(true);
        auto deferred = coord.Apply(ThemeSelection{"hybrid-neumorphism", AppearanceMode::Dark});
        REQUIRE(deferred.status == SwitchStatus::WaitingSafePoint);
        REQUIRE(coord.Pending().has_value() && coord.Pending()->waitingSafePoint);
        REQUIRE(coord.Active().themeId == "quiet-ink"); // Untouched while interacting
        REQUIRE(persistCalls == 1);

        REQUIRE(coord.CancelPending());
        REQUIRE(!coord.Pending().has_value());
        auto afterCancel = coord.SetInteractionActive(false);
        REQUIRE(afterCancel.status == SwitchStatus::NoOp);
        REQUIRE(coord.Active().themeId == "quiet-ink");
        REQUIRE(persistCalls == 1);

        // Now defer again and commit on interaction end
        coord.SetInteractionActive(true);
        auto deferred2 = coord.Apply(ThemeSelection{"hybrid-neumorphism", AppearanceMode::System});
        REQUIRE(deferred2.status == SwitchStatus::WaitingSafePoint);
        REQUIRE(coord.Active().themeId == "quiet-ink");
        auto flushed = coord.SetInteractionActive(false);
        REQUIRE(flushed.status == SwitchStatus::Committed);
        REQUIRE(coord.Active().themeId == "hybrid-neumorphism");
        REQUIRE(coord.Selection() == (ThemeSelection{"hybrid-neumorphism", AppearanceMode::System}));
        REQUIRE(persistCalls == 2);

        // 3. Corrupt candidate JSON never overwrites active or triggers persistence
        uint64_t seqBeforeBad = coord.CurrentSequence();
        auto badOutcome = coord.ApplyJson(R"({"schemaVersion":1,"id":"broken","tokens":null})", AppearanceMode::Dark);
        REQUIRE(badOutcome.status == SwitchStatus::Failed);
        REQUIRE(badOutcome.error.has_value());
        REQUIRE(coord.Active().themeId == "hybrid-neumorphism");
        REQUIRE(coord.CurrentSequence() == seqBeforeBad);
        REQUIRE(persistCalls == 2);

        // 4. Isolated preview: independent previewSequence, zero persistence, keeps user appearance on ApplyPreview
        uint64_t mainSeqBeforePreview = coord.CurrentSequence();
        REQUIRE(coord.OpenPreview("quiet-ink", ResolvedMode::Dark));
        REQUIRE(coord.Preview().has_value());
        REQUIRE(coord.Preview()->themeId == "quiet-ink");
        REQUIRE(coord.Preview()->previewMode == ResolvedMode::Dark);
        REQUIRE(coord.Preview()->snapshot.effectiveMode == ResolvedMode::Dark);
        REQUIRE(coord.CurrentPreviewSequence() == 1);
        REQUIRE(coord.CurrentSequence() == mainSeqBeforePreview);
        REQUIRE(coord.Active().themeId == "hybrid-neumorphism");
        REQUIRE(persistCalls == 2);

        REQUIRE(coord.SetPreviewMode(ResolvedMode::Light));
        REQUIRE(coord.CurrentPreviewSequence() == 2);
        REQUIRE(coord.Preview()->snapshot.effectiveMode == ResolvedMode::Light);
        REQUIRE(persistCalls == 2);

        coord.ClosePreview();
        REQUIRE(!coord.Preview().has_value());
        REQUIRE(coord.Active().themeId == "hybrid-neumorphism");
        REQUIRE(persistCalls == 2);

        // Open dark preview and ApplyPreview -> applies quiet-ink but preserves user's AppearanceMode::System!
        REQUIRE(coord.OpenPreview("quiet-ink", ResolvedMode::Dark));
        auto appliedPrev = coord.ApplyPreview();
        REQUIRE(appliedPrev.status == SwitchStatus::Committed);
        REQUIRE(!coord.Preview().has_value());
        REQUIRE(coord.Selection() == (ThemeSelection{"quiet-ink", AppearanceMode::System}));
        REQUIRE(coord.Active().themeId == "quiet-ink");
        REQUIRE(coord.Active().effectiveMode == ResolvedMode::Light);
        REQUIRE(persistCalls == 3);

        // 5. Environment update changes effectiveMode without changing Selection::appearance or persisting
        Environment darkAccEnv{ResolvedMode::Dark, true, true, true, false, 1.25};
        coord.UpdateEnvironment(darkAccEnv);
        REQUIRE(coord.Selection() == (ThemeSelection{"quiet-ink", AppearanceMode::System}));
        REQUIRE(coord.Active().effectiveMode == ResolvedMode::Dark);
        REQUIRE(coord.Active().tokens.motionTransition == 0);
        REQUIRE(coord.Active().tokens.savedMotionTransition == 160);
        REQUIRE(persistCalls == 3);

        // 6. Persistence failure rolls back to lastCommitted with fresh monotonic sequence
        allowPersist = false;
        uint64_t seqBeforeRollback = coord.CurrentSequence();
        auto rb = coord.Apply(ThemeSelection{"hybrid-neumorphism", AppearanceMode::Light});
        REQUIRE(rb.status == SwitchStatus::RolledBack);
        REQUIRE(rb.sequence > seqBeforeRollback);
        REQUIRE(coord.Active().themeId == "quiet-ink");
        REQUIRE(coord.Active().sequence == rb.sequence);
        REQUIRE(coord.Selection() == (ThemeSelection{"quiet-ink", AppearanceMode::System}));
        REQUIRE(persistCalls == 4);

        // Persistence failure with NO lastCommitted falls back to MinimalMonochromeSnapshot
        coord.ClearLastCommittedForTesting();
        auto rbMin = coord.Apply(ThemeSelection{"hybrid-neumorphism", AppearanceMode::Light});
        REQUIRE(rbMin.status == SwitchStatus::RolledBack);
        REQUIRE(coord.Active().isMinimalFallback);
        REQUIRE(coord.Active().themeId == "minimal-monochrome");
        REQUIRE(coord.Active().tokens.materialFloating == MaterialKind::Solid);
        REQUIRE(coord.Active().tokens.motionFeedback == 0); // Still honors reduceMotion in env

        // 7. RestoreDefault resets ONLY liquid-glass + system and preserves accessibility env flags
        allowPersist = true;
        auto restored = coord.RestoreDefault();
        REQUIRE(restored.status == SwitchStatus::Committed);
        REQUIRE(coord.Selection() == (ThemeSelection{"liquid-glass", AppearanceMode::System}));
        REQUIRE(coord.Active().themeId == "liquid-glass");
        REQUIRE(!coord.Active().isMinimalFallback);
        REQUIRE(coord.CurrentEnvironment() == darkAccEnv);
        REQUIRE(coord.Active().environment.highContrast);
        REQUIRE(coord.Active().environment.reduceTransparency);
        REQUIRE(coord.Active().environment.reduceMotion);
        REQUIRE(coord.Active().tokens.motionFeedback == 0);
        REQUIRE(coord.Active().tokens.materialFloating == MaterialKind::Solid);

        // 8. Emergency MinimalMonochromeFallback without JSON or persistence
        int callsBeforeEmergency = persistCalls;
        coord.ActivateMinimalFallback();
        REQUIRE(coord.Active().isMinimalFallback);
        REQUIRE(persistCalls == callsBeforeEmergency);
    }

    void TestD14SlotsAndBaseControlStateMachines()
    {
        Environment lightEnv{ResolvedMode::Light, false, false, false, true, 1.0};
        auto snap = Resolve(BuiltinLiquidGlassDefinition(), AppearanceMode::Light, lightEnv, 1);

        // D14 SemanticTone mapping
        auto tNeutral = ResolveSemanticTone(snap, SemanticTone::Neutral);
        auto tPos     = ResolveSemanticTone(snap, SemanticTone::Positive);
        auto tWarn    = ResolveSemanticTone(snap, SemanticTone::Warning);
        auto tErr     = ResolveSemanticTone(snap, SemanticTone::Error);
        REQUIRE(tNeutral.foreground.ToHexRGBA() == "#111114FF");
        REQUIRE(tPos.mark.ToHexRGBA() == "#1A9E6FFF");
        REQUIRE(tPos.foreground.ToHexRGBA() == "#0E6F4EFF");
        REQUIRE(tWarn.mark.ToHexRGBA() == "#D97706FF");
        REQUIRE(tWarn.foreground.ToHexRGBA() == "#9A5200FF");
        REQUIRE(tErr.mark.ToHexRGBA() == "#D9480FFF");
        REQUIRE(tErr.foreground.ToHexRGBA() == "#B33606FF");

        // D14 PeerNodeBadge (multi-node N >= 2)
        PeerNodeBadge peerA{"peer-mac-1", "MacBook Pro", PeerLinkState::Connected, true, 2};
        PeerNodeBadge peerB{"peer-win-2", "Workstation", PeerLinkState::Locked, false, 1};
        PeerNodeBadge peerC{"peer-win-3", "Studio", PeerLinkState::Fault, false, 0};
        REQUIRE(peerA.Tone() == SemanticTone::Positive);
        REQUIRE(peerB.Tone() == SemanticTone::Warning);
        REQUIRE(peerC.Tone() == SemanticTone::Error);

        // D14 AudioSyncBadge (Solo/Sync + delayMs + bluetoothCalibrated)
        AudioSyncBadge soloOut{"out-1", AudioSyncMode::Solo, 0.0, false, false, false};
        AudioSyncBadge syncOut{"out-2", AudioSyncMode::Sync, 14.5, true, false, false};
        AudioSyncBadge driftOut{"out-3", AudioSyncMode::Sync, 42.0, false, true, false};
        AudioSyncBadge faultOut{"out-4", AudioSyncMode::Sync, 0.0, false, false, true};
        REQUIRE(soloOut.Tone() == SemanticTone::Neutral);
        REQUIRE(syncOut.Tone() == SemanticTone::Positive);
        REQUIRE(syncOut.bluetoothCalibrated);
        REQUIRE(Near(AudioSyncBadge::ClampDelayMs(999.0), 250.0));
        REQUIRE(Near(AudioSyncBadge::ClampDelayMs(-999.0), -250.0));
        REQUIRE(driftOut.Tone() == SemanticTone::Warning);
        REQUIRE(faultOut.Tone() == SemanticTone::Error);

        // D14 AgentSessionBadge (Phase 5 active_agent_session)
        AgentSessionBadge agentIdle{"s0", "Idle", AgentSessionPhase::Idle, 0};
        AgentSessionBadge agentRun{"s1", "Refining layout", AgentSessionPhase::Running, 2};
        AgentSessionBadge agentWait{"s2", "Awaiting approval", AgentSessionPhase::WaitingApproval, 1};
        AgentSessionBadge agentFail{"s3", "Failed", AgentSessionPhase::Failed, 0};
        REQUIRE(!agentIdle.IsActive() && agentIdle.Tone() == SemanticTone::Neutral);
        REQUIRE(agentRun.IsActive() && agentRun.Tone() == SemanticTone::Positive);
        REQUIRE(agentWait.IsActive() && agentWait.Tone() == SemanticTone::Warning);
        REQUIRE(agentFail.IsActive() && agentFail.Tone() == SemanticTone::Error);

        // Base-02 BaseButtonState
        BaseButtonState btn;
        int clicks = 0;
        REQUIRE(btn.PointerDown());
        REQUIRE(btn.IsPressed());
        // Release outside bounds does NOT trigger
        REQUIRE(!btn.PointerUp(false, [&]() { ++clicks; }));
        REQUIRE(clicks == 0);
        // Release inside bounds triggers once
        REQUIRE(btn.PointerDown());
        REQUIRE(btn.PointerUp(true, [&]() { ++clicks; }));
        REQUIRE(clicks == 1);
        // Focus loss cancels press
        REQUIRE(btn.PointerDown());
        btn.SetFocused(false);
        REQUIRE(!btn.PointerUp(true, [&]() { ++clicks; }));
        REQUIRE(clicks == 1);
        // Disabled blocks interaction and masks hover
        btn.SetHovered(true);
        btn.SetEnabled(false);
        REQUIRE(!btn.PointerDown());
        REQUIRE(!btn.ActivateByKeyboard([&]() { ++clicks; }));
        REQUIRE(!HasState(btn.ToStateMask(), ControlState::Hover));
        REQUIRE(HasState(btn.ToStateMask(), ControlState::Disabled));
        REQUIRE(clicks == 1);

        // Base-04 BaseToggleState: programmatic backfill NEVER fires user callback
        BaseToggleState toggle;
        int userToggleCalls = 0;
        bool lastRequested = false;
        toggle.SyncFromModel(true, true, false, false);
        REQUIRE(toggle.Value() == true);
        toggle.SyncFromModel(false, true, false, false);
        REQUIRE(toggle.Value() == false);
        REQUIRE(userToggleCalls == 0);

        // User toggle requests new value and enters pending
        REQUIRE(toggle.UserToggle([&](bool v) { ++userToggleCalls; lastRequested = v; }));
        REQUIRE(userToggleCalls == 1 && lastRequested == true && toggle.IsPending());
        // Duplicate click while pending is ignored
        REQUIRE(!toggle.UserToggle([&](bool v) { ++userToggleCalls; lastRequested = v; }));
        REQUIRE(userToggleCalls == 1);
        // Backend confirmation updates value without firing callback
        toggle.SyncFromModel(true, true, false, false);
        REQUIRE(toggle.Value() == true && !toggle.IsPending() && userToggleCalls == 1);

        // Base-06 BaseRangeState: strictly distinguishes Unsupported / Unknown / Value(0.0)
        BaseRangeState range;
        range.SetBounds(0.0, 100.0, 1.0);
        int previews = 0;
        int commits = 0;
        double lastVal = -1.0;

        // Unsupported
        range.SyncUnsupported();
        REQUIRE(range.Availability() == RangeAvailability::Unsupported);
        REQUIRE(!range.DisplayValue().has_value());
        REQUIRE(!range.BeginDrag(50.0, [&](double v) { ++previews; lastVal = v; }));
        REQUIRE(previews == 0);

        // Unknown: DisplayValue is nullopt (NEVER 0.0!)
        range.SyncUnknown(true);
        REQUIRE(range.Availability() == RangeAvailability::Unknown);
        REQUIRE(!range.DisplayValue().has_value());
        REQUIRE(!range.HandleWheel(1, false, [&](double v) { ++commits; lastVal = v; }));
        REQUIRE(commits == 0);

        // Value(0.0): DisplayValue IS 0.0 (distinguished from Unknown)
        range.SyncValue(0.0, true, false, false);
        REQUIRE(range.Availability() == RangeAvailability::Available);
        REQUIRE(range.DisplayValue().has_value() && Near(*range.DisplayValue(), 0.0));
        REQUIRE(previews == 0 && commits == 0);

        // Wheel policy: normal step = 2, Shift step = 1; disabled when wheelEnabled = false
        REQUIRE(range.HandleWheel(1, false, [&](double v) { ++commits; lastVal = v; }));
        REQUIRE(commits == 1 && Near(lastVal, 2.0));
        range.SyncValue(10.0);
        REQUIRE(range.HandleWheel(-1, true, [&](double v) { ++commits; lastVal = v; }));
        REQUIRE(commits == 2 && Near(lastVal, 9.0));
        range.SetWheelEnabled(false);
        REQUIRE(!range.HandleWheel(1, false, [&](double v) { ++commits; lastVal = v; }));
        REQUIRE(commits == 2);

        // Drag preview & commit
        REQUIRE(range.BeginDrag(20.0, [&](double v) { ++previews; lastVal = v; }));
        REQUIRE(previews == 1 && Near(lastVal, 20.0));
        REQUIRE(range.UpdateDrag(45.0, [&](double v) { ++previews; lastVal = v; }));
        REQUIRE(previews == 2 && Near(*range.DisplayValue(), 45.0));
        REQUIRE(range.EndDrag(true, [&](double v) { ++commits; lastVal = v; }));
        REQUIRE(commits == 3 && Near(lastVal, 45.0) && !range.IsDragging());
    }

    std::string ReadAllText(std::filesystem::path const& path)
    {
        std::ifstream in(path, std::ios::binary);
        REQUIRE_MSG(in.is_open(), path.string());
        std::ostringstream ss;
        ss << in.rdbuf();
        return ss.str();
    }

    void TestOptionalOnDiskFixturesIfPresent()
    {
        namespace fs = std::filesystem;

        auto findRepoDir = [](char const* rel) -> std::optional<fs::path> {
            fs::path direct(rel);
            if (fs::exists(direct) && fs::is_directory(direct)) return direct;
            fs::path fromSrc = fs::path(__FILE__).parent_path().parent_path().parent_path() / rel;
            if (fs::exists(fromSrc) && fs::is_directory(fromSrc)) return fromSrc;
            return std::nullopt;
        };

        if (auto themesDir = findRepoDir("themes"))
        {
            for (auto const& entry : fs::directory_iterator(*themesDir))
            {
                if (!entry.is_directory()) continue;
                fs::path manifest = entry.path() / "theme.json";
                if (!fs::exists(manifest)) continue;
                std::string dirName = entry.path().filename().string();
                ValidateOptions opts{};
                opts.allowBuiltinId = (dirName == "liquid-glass");
                auto res = ValidateThemeJson(ReadAllText(manifest), opts);
                REQUIRE_MSG(res.ok, manifest.string() + (res.error ? (": " + res.error->path + " " + res.error->message) : ""));
                REQUIRE_MSG(res.definition->id == dirName, manifest.string());
            }
        }

        if (auto fixturesDir = findRepoDir("tests/ui-theme"))
        {
            fs::path validDir = *fixturesDir / "valid";
            if (fs::exists(validDir) && fs::is_directory(validDir))
            {
                for (auto const& entry : fs::directory_iterator(validDir))
                {
                    if (!entry.is_regular_file() || entry.path().extension() != ".json") continue;
                    std::string fname = entry.path().filename().string();
                    if (fname == "expected-snapshots.json") continue;
                    ValidateOptions opts{};
                    opts.allowBuiltinId = (fname == "liquid-glass.json");
                    auto res = ValidateThemeJson(ReadAllText(entry.path()), opts);
                    REQUIRE_MSG(res.ok, entry.path().string() + (res.error ? (": " + res.error->path + " " + res.error->message) : ""));
                }
            }
            fs::path invalidDir = *fixturesDir / "invalid";
            if (fs::exists(invalidDir) && fs::is_directory(invalidDir))
            {
                for (auto const& entry : fs::directory_iterator(invalidDir))
                {
                    if (!entry.is_regular_file() || entry.path().extension() != ".json") continue;
                    auto res = ValidateThemeJson(ReadAllText(entry.path()));
                    REQUIRE_MSG(!res.ok && res.error.has_value(), entry.path().string());
                }
            }
        }
    }
} // namespace

int main()
{
    TestColorAndSemVer();
    TestRegistryAndOpenSlots();
    TestResolutionAndDegradation();
    TestNegativeValidationCases();
    TestCoordinatorTransactions();
    TestD14SlotsAndBaseControlStateMachines();
    TestOptionalOnDiskFixturesIfPresent();

    std::cout << "UITheme Windows C++20 engine tests passed (" << gChecks << " assertions)\n";
    return 0;
}
