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

        // Cross-platform RGBA hex <-> ARGB32 exact conversion parity
        struct ArgbVector
        {
            char const* input;
            char const* expectedHex;
            uint32_t expectedArgb;
            uint32_t expectedRgb24;
        };
        constexpr ArgbVector kArgbVectors[] = {
            {"#FFFFFFE6", "#FFFFFFE6", 0xE6FFFFFFu, 0xFFFFFFu},
            {"#111114EB", "#111114EB", 0xEB111114u, 0x111114u},
            {"#1A9E6FFF", "#1A9E6FFF", 0xFF1A9E6Fu, 0x1A9E6Fu},
            {"#D9480FFF", "#D9480FFF", 0xFFD9480Fu, 0xD9480Fu},
            {"#0000005C", "#0000005C", 0x5C000000u, 0x000000u},
            {"#1a9e6fff", "#1A9E6FFF", 0xFF1A9E6Fu, 0x1A9E6Fu},
            {"#0000005c", "#0000005C", 0x5C000000u, 0x000000u},
        };
        for (auto const& vec : kArgbVectors)
        {
            auto col = ColorValue::ParseHex(vec.input);
            REQUIRE_MSG(col.has_value(), vec.input);
            REQUIRE_MSG(col->ToHexRGBA() == vec.expectedHex, vec.input);
            REQUIRE_MSG(col->ToArgb32() == vec.expectedArgb, vec.input);
            REQUIRE_MSG(col->Rgb24() == vec.expectedRgb24, vec.input);
        }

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
        REQUIRE(qiDisplay04DisHover.text.ToHexRGBA() == "#111114FF");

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

        // The native toggle requests an explicit state. The owner remains
        // authoritative even on failure, retry and programmatic backfill.
        auto request = [&](bool next) { ++userToggleCalls; lastRequested = next; };
        REQUIRE(!toggle.UserSet(true, request));
        REQUIRE(toggle.UserSet(false, request));
        REQUIRE(toggle.Value() && toggle.IsPending() && !lastRequested && userToggleCalls == 2);
        REQUIRE(!toggle.UserSet(false, request));
        toggle.SyncFromModel(true, true, false, true);
        REQUIRE(toggle.Value() && toggle.IsFailed() && !toggle.IsPending());
        REQUIRE(toggle.UserSet(false, request));
        REQUIRE(toggle.Value() && !toggle.IsFailed() && toggle.IsPending() && userToggleCalls == 3);
        toggle.SyncFromModel(false, false, false, false);
        REQUIRE(!toggle.UserSet(true, request));
        REQUIRE(!toggle.Value() && !toggle.IsPending() && userToggleCalls == 3);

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

        // P1-8 regression: SyncUnknown(false) mid-drag MUST clear dragging_ and draftValue_
        range.SyncValue(50.0, true, false, false);
        REQUIRE(range.BeginDrag(65.0, [&](double v) { ++previews; lastVal = v; }));
        REQUIRE(range.IsDragging() && range.DisplayValue().has_value() && Near(*range.DisplayValue(), 65.0));
        range.SyncUnknown(false);
        REQUIRE(range.Availability() == RangeAvailability::Unknown);
        REQUIRE(!range.IsEnabled());
        REQUIRE(!range.IsDragging());
        REQUIRE(!range.DisplayValue().has_value());
        REQUIRE(!range.UpdateDrag(75.0, [&](double v) { ++previews; lastVal = v; }));
        REQUIRE(!range.EndDrag(true, [&](double v) { ++commits; lastVal = v; }));
        REQUIRE(commits == 3);
    }

    std::string ReadAllText(std::filesystem::path const& path)
    {
        std::ifstream in(path, std::ios::binary);
        REQUIRE_MSG(in.is_open(), path.string());
        std::ostringstream ss;
        ss << in.rdbuf();
        return ss.str();
    }

    std::vector<std::string> SplitLines(std::string const& text)
    {
        std::vector<std::string> lines;
        std::string cur;
        for (char ch : text)
        {
            if (ch == '\r' || ch == '\n')
            {
                if (!cur.empty())
                {
                    lines.push_back(std::move(cur));
                    cur.clear();
                }
            }
            else
            {
                cur.push_back(ch);
            }
        }
        if (!cur.empty()) lines.push_back(std::move(cur));
        return lines;
    }

    std::vector<std::string> SplitChar(std::string const& text, char sep)
    {
        std::vector<std::string> parts;
        size_t start = 0;
        while (start <= text.size())
        {
            size_t pos = text.find(sep, start);
            if (pos == std::string::npos)
            {
                parts.push_back(text.substr(start));
                break;
            }
            parts.push_back(text.substr(start, pos - start));
            start = pos + 1;
        }
        return parts;
    }

    std::filesystem::path RequireRepoRoot()
    {
        namespace fs = std::filesystem;
        fs::path const marker = fs::path("tests") / "ui-theme" / "components-registry.tsv";
        fs::path cwd = fs::current_path();
        if (fs::exists(cwd / marker)) return cwd;

        fs::path fromSrc = fs::path(__FILE__).parent_path().parent_path().parent_path();
        if (fs::exists(fromSrc / marker)) return fromSrc;

        REQUIRE_MSG(false, "Unable to locate repo root containing tests/ui-theme/components-registry.tsv (cwd=" + cwd.string() + ")");
        std::abort();
    }

    JsonValue const& RequireKey(JsonObject const& obj, std::string_view key, std::string const& ctx)
    {
        auto it = obj.find(key);
        REQUIRE_MSG(it != obj.end(), "Missing key '" + std::string(key) + "' at " + ctx);
        return it->second;
    }

    void AssertFontField(FontSpec const& spec, std::string_view field, JsonValue const& expected, std::string const& ctx)
    {
        if (field == "family")
        {
            REQUIRE_MSG(expected.IsString(), ctx);
            REQUIRE_MSG(ToString(spec.family) == expected.AsString(), ctx);
        }
        else if (field == "size")
        {
            REQUIRE_MSG(expected.IsNumber(), ctx);
            REQUIRE_MSG(Near(spec.size, expected.AsNumber().value), ctx);
        }
        else if (field == "weight")
        {
            REQUIRE_MSG(expected.IsNumber() && expected.AsNumber().isIntegerToken, ctx);
            REQUIRE_MSG(spec.weight == static_cast<int>(expected.AsNumber().intValue), ctx);
        }
        else if (field == "tabular")
        {
            REQUIRE_MSG(expected.IsBool(), ctx);
            REQUIRE_MSG(spec.tabular == expected.AsBool(), ctx);
        }
        else
        {
            REQUIRE_MSG(false, "Unknown font field '" + std::string(field) + "' at " + ctx);
        }
    }

    void AssertSnapshotToken(ThemeSnapshot const& snap, std::string const& key, JsonValue const& expected, std::string const& ctx)
    {
        std::string full = ctx + ".tokens." + key;
        if (key.starts_with("color."))
        {
            REQUIRE_MSG(IsKnownModeColorKey(key), "Unknown color token key: " + full);
            REQUIRE_MSG(expected.IsString(), full);
            std::string actual = snap.tokens.Color(key).ToHexRGBA();
            REQUIRE_MSG(actual == expected.AsString(), full + ": expected " + expected.AsString() + ", got " + actual);
            return;
        }
        if (key == "motion.feedback")
        {
            REQUIRE_MSG(expected.IsNumber() && expected.AsNumber().isIntegerToken, full);
            REQUIRE_MSG(snap.tokens.motionFeedback == static_cast<int>(expected.AsNumber().intValue), full);
            return;
        }
        if (key == "motion.transition")
        {
            REQUIRE_MSG(expected.IsNumber() && expected.AsNumber().isIntegerToken, full);
            REQUIRE_MSG(snap.tokens.motionTransition == static_cast<int>(expected.AsNumber().intValue), full);
            return;
        }
        if (key == "motion.feedback.saved")
        {
            REQUIRE_MSG(expected.IsNumber() && expected.AsNumber().isIntegerToken, full);
            REQUIRE_MSG(snap.tokens.savedMotionFeedback == static_cast<int>(expected.AsNumber().intValue), full);
            return;
        }
        if (key == "motion.transition.saved")
        {
            REQUIRE_MSG(expected.IsNumber() && expected.AsNumber().isIntegerToken, full);
            REQUIRE_MSG(snap.tokens.savedMotionTransition == static_cast<int>(expected.AsNumber().intValue), full);
            return;
        }
        if (key.starts_with("type."))
        {
            auto parts = SplitChar(key, '.');
            REQUIRE_MSG(parts.size() == 3, "Malformed type token key: " + full);
            auto font = snap.tokens.Font(parts[0] + "." + parts[1]);
            REQUIRE_MSG(font.has_value(), "Unknown font token: " + full);
            AssertFontField(*font, parts[2], expected, full);
            return;
        }
        if (key.starts_with("material."))
        {
            auto mat = snap.tokens.Material(key);
            REQUIRE_MSG(mat.has_value(), "Unknown material token: " + full);
            REQUIRE_MSG(expected.IsString(), full);
            REQUIRE_MSG(ToString(*mat) == expected.AsString(), full + ": expected " + expected.AsString() + ", got " + std::string(ToString(*mat)));
            return;
        }
        if (key.starts_with("space."))
        {
            auto val = snap.tokens.Space(key);
            REQUIRE_MSG(val.has_value() && expected.IsNumber(), full);
            REQUIRE_MSG(Near(*val, expected.AsNumber().value), full);
            return;
        }
        if (key.starts_with("radius."))
        {
            auto val = snap.tokens.Radius(key);
            REQUIRE_MSG(val.has_value() && expected.IsNumber(), full);
            REQUIRE_MSG(Near(*val, expected.AsNumber().value), full);
            return;
        }
        if (key.starts_with("stroke."))
        {
            auto val = snap.tokens.Stroke(key);
            REQUIRE_MSG(val.has_value() && expected.IsNumber(), full);
            REQUIRE_MSG(Near(*val, expected.AsNumber().value), full);
            return;
        }
        if (key == "icon.family")
        {
            REQUIRE_MSG(expected.IsString(), full);
            REQUIRE_MSG(ToString(snap.tokens.iconFamily) == expected.AsString(), full);
            return;
        }
        REQUIRE_MSG(false, "Unhandled snapshot token assertion key: " + full);
    }

    void AssertComponentSlotValue(
        ResolvedComponentSlots const& resolved,
        std::string const& key,
        JsonValue const& expected,
        std::string const& ctx)
    {
        std::string full = ctx + "." + key;
        if (key == "fill")
        {
            REQUIRE_MSG(resolved.IsSlotOpen(Slot::Fill) && expected.IsString(), full);
            REQUIRE_MSG(resolved.fill.ToHexRGBA() == expected.AsString(), full + ": expected " + expected.AsString() + ", got " + resolved.fill.ToHexRGBA());
        }
        else if (key == "text")
        {
            REQUIRE_MSG(resolved.IsSlotOpen(Slot::Text) && expected.IsString(), full);
            std::string actual = resolved.text.ToHexRGBA();
            REQUIRE_MSG(actual == expected.AsString(), full + ": expected " + expected.AsString() + ", got " + actual);
        }
        else if (key == "detail")
        {
            REQUIRE_MSG(resolved.IsSlotOpen(Slot::Detail) && expected.IsString(), full);
            REQUIRE_MSG(resolved.detail.ToHexRGBA() == expected.AsString(), full);
        }
        else if (key == "line")
        {
            REQUIRE_MSG(resolved.IsSlotOpen(Slot::Line) && expected.IsString(), full);
            REQUIRE_MSG(resolved.line.ToHexRGBA() == expected.AsString(), full);
        }
        else if (key == "track")
        {
            REQUIRE_MSG(resolved.IsSlotOpen(Slot::Track) && expected.IsString(), full);
            REQUIRE_MSG(resolved.track.ToHexRGBA() == expected.AsString(), full);
        }
        else if (key == "indicator")
        {
            REQUIRE_MSG(resolved.IsSlotOpen(Slot::Indicator) && expected.IsString(), full);
            REQUIRE_MSG(resolved.indicator.ToHexRGBA() == expected.AsString(), full);
        }
        else if (key == "mark")
        {
            REQUIRE_MSG(resolved.IsSlotOpen(Slot::Mark) && expected.IsString(), full);
            REQUIRE_MSG(resolved.mark.ToHexRGBA() == expected.AsString(), full);
        }
        else if (key == "gap")
        {
            REQUIRE_MSG(resolved.IsSlotOpen(Slot::Gap) && expected.IsNumber(), full);
            REQUIRE_MSG(Near(resolved.gap, expected.AsNumber().value), full);
        }
        else if (key == "radius")
        {
            REQUIRE_MSG(resolved.IsSlotOpen(Slot::Radius) && expected.IsNumber(), full);
            REQUIRE_MSG(Near(resolved.radius, expected.AsNumber().value), full);
        }
        else if (key == "stroke")
        {
            REQUIRE_MSG(resolved.IsSlotOpen(Slot::Stroke) && expected.IsNumber(), full);
            REQUIRE_MSG(Near(resolved.stroke, expected.AsNumber().value), full);
        }
        else if (key == "material")
        {
            REQUIRE_MSG(resolved.IsSlotOpen(Slot::Material) && expected.IsString(), full);
            REQUIRE_MSG(ToString(resolved.material) == expected.AsString(), full);
        }
        else if (key == "icons")
        {
            REQUIRE_MSG(resolved.IsSlotOpen(Slot::Icons) && expected.IsString(), full);
            REQUIRE_MSG(ToString(resolved.icons) == expected.AsString(), full);
        }
        else if (key == "duration")
        {
            REQUIRE_MSG(resolved.IsSlotOpen(Slot::Duration) && expected.IsNumber() && expected.AsNumber().isIntegerToken, full);
            REQUIRE_MSG(resolved.duration == static_cast<int>(expected.AsNumber().intValue), full);
        }
        else if (key.starts_with("valueFont."))
        {
            REQUIRE_MSG(resolved.IsSlotOpen(Slot::ValueFont), full);
            AssertFontField(resolved.valueFont, key.substr(10), expected, full);
        }
        else if (key.starts_with("labelFont."))
        {
            REQUIRE_MSG(resolved.IsSlotOpen(Slot::LabelFont), full);
            AssertFontField(resolved.labelFont, key.substr(10), expected, full);
        }
        else
        {
            REQUIRE_MSG(false, "Unhandled component slot assertion key: " + full);
        }
    }

    void TestStrictOnDiskFixturesParity()
    {
        namespace fs = std::filesystem;

        fs::path root = RequireRepoRoot();
        fs::path themesDir = root / "themes";
        fs::path fixturesDir = root / "tests" / "ui-theme";
        fs::path validDir = fixturesDir / "valid";
        fs::path invalidDir = fixturesDir / "invalid";

        // 1. 63-component registry TSV full row-by-row parity
        {
            fs::path regPath = fixturesDir / "components-registry.tsv";
            REQUIRE_MSG(fs::exists(regPath), regPath.string());
            auto lines = SplitLines(ReadAllText(regPath));
            REQUIRE_MSG(lines.size() == 64, "Expected header + 63 rows in components-registry.tsv");
            REQUIRE_MSG(lines[0] == "component_id\tgroup\topen_slots", lines[0]);

            std::set<std::string> seenIds;
            for (size_t i = 1; i < lines.size(); ++i)
            {
                auto cols = SplitChar(lines[i], '\t');
                REQUIRE_MSG(cols.size() == 3, "Row " + std::to_string(i + 1) + " must have 3 columns");
                REQUIRE_MSG(seenIds.insert(cols[0]).second, "Duplicate component_id: " + cols[0]);
                auto engGroup = Registry::GroupForComponent(cols[0]);
                REQUIRE_MSG(engGroup.has_value(), "Unknown component_id in TSV: " + cols[0]);
                auto tsvGroup = StyleGroupFromString(cols[1]);
                REQUIRE_MSG(tsvGroup.has_value(), "Unknown group in TSV: " + cols[1]);
                REQUIRE_MSG(*engGroup == *tsvGroup, "Group mismatch for " + cols[0]);

                std::set<std::string> tsvSlots;
                for (auto const& tok : SplitChar(cols[2], ','))
                {
                    auto parsedSlot = SlotFromString(tok);
                    REQUIRE_MSG(parsedSlot.has_value(), "Unknown slot '" + tok + "' for " + cols[0]);
                    REQUIRE_MSG(tsvSlots.insert(tok).second, "Duplicate slot '" + tok + "' for " + cols[0]);
                }
                std::set<std::string> engineSlots;
                for (Slot sl : kAllSlots)
                {
                    if (Registry::IsSlotOpen(*engGroup, sl))
                    {
                        engineSlots.insert(std::string(ToString(sl)));
                    }
                }
                REQUIRE_MSG(tsvSlots == engineSlots, "open_slots mismatch for " + cols[0]);
            }
            REQUIRE(seenIds.size() == 63);
        }

        // 2. Built-in compile-time themes vs themes/*.json 100% numeric equivalence across 5 environments
        {
            REQUIRE_MSG(fs::exists(themesDir) && fs::is_directory(themesDir), themesDir.string());
            for (auto const& entry : fs::directory_iterator(themesDir))
            {
                if (!entry.is_directory()) continue;
                fs::path manifest = entry.path() / "theme.json";
                if (!fs::exists(manifest)) continue;
                std::string dirName = entry.path().filename().string();
                ValidateOptions opts{};
                opts.allowBuiltinId = (dirName == "liquid-glass");
                opts.appVersion = SemVer{2, 8, 0};
                auto res = ValidateThemeJson(ReadAllText(manifest), opts);
                REQUIRE_MSG(res.ok, manifest.string() + (res.error ? (": " + res.error->path + " " + res.error->message) : ""));
                REQUIRE_MSG(res.definition->id == dirName, manifest.string());
            }

            struct BuiltinPair
            {
                char const* themeId;
                bool allowBuiltin;
                ThemeDefinition builtin;
            };
            std::vector<BuiltinPair> pairs = {
                {"liquid-glass", true, BuiltinLiquidGlassDefinition()},
                {"hybrid-neumorphism", false, BuiltinHybridNeumorphismDefinition()},
            };
            std::vector<std::pair<std::string, Environment>> parityEnvs = {
                {"light", Environment{ResolvedMode::Light, false, false, false, true, 1.0}},
                {"dark", Environment{ResolvedMode::Dark, false, false, false, true, 1.0}},
                {"highContrast", Environment{ResolvedMode::Light, true, false, false, true, 1.0}},
                {"reduceTransparency", Environment{ResolvedMode::Light, false, true, false, true, 1.0}},
                {"reduceMotion", Environment{ResolvedMode::Light, false, false, true, true, 1.0}},
            };
            std::vector<std::string_view> keyComponents = {
                "Base-01", "Base-02", "Base-04", "Base-05", "Base-06",
                "Base-11", "Display-04", "Shell-02", "Audio-09"
            };

            for (auto const& pair : pairs)
            {
                fs::path manifest = themesDir / pair.themeId / "theme.json";
                REQUIRE_MSG(fs::exists(manifest), manifest.string());
                ValidateOptions opts{};
                opts.allowBuiltinId = pair.allowBuiltin;
                opts.appVersion = SemVer{2, 8, 0};
                auto diskRes = ValidateThemeJson(ReadAllText(manifest), opts);
                REQUIRE_MSG(diskRes.ok && diskRes.definition.has_value(), manifest.string());
                REQUIRE_MSG(diskRes.definition->id == pair.themeId, manifest.string());

                for (auto const& [envName, env] : parityEnvs)
                {
                    auto diskSnap = Resolve(*diskRes.definition, AppearanceMode::System, env, 0);
                    auto builtinSnap = Resolve(pair.builtin, AppearanceMode::System, env, 0);
                    std::string ctx = std::string(pair.themeId) + " [" + envName + "]";

                    REQUIRE_MSG(diskSnap.tokens.colors.size() == 23, ctx);
                    REQUIRE_MSG(builtinSnap.tokens.colors.size() == 23, ctx);
                    for (auto key : kModeColorKeys)
                    {
                        REQUIRE_MSG(
                            diskSnap.tokens.Color(key) == builtinSnap.tokens.Color(key),
                            ctx + " color mismatch on " + std::string(key));
                        REQUIRE_MSG(!diskSnap.tokens.Color(key).IsBannedDesignBlue(), ctx + " " + std::string(key));
                    }
                    REQUIRE_MSG(diskSnap.tokens == builtinSnap.tokens, ctx + " common/color tokens mismatch");
                    for (auto compId : keyComponents)
                    {
                        auto dComp = diskSnap.ResolveComponent(compId);
                        auto bComp = builtinSnap.ResolveComponent(compId);
                        REQUIRE_MSG(dComp == bComp, ctx + " component mismatch on " + std::string(compId));
                    }
                }
            }
        }

        // 3. All 5 valid fixtures explicitly present & validated
        std::map<std::string, ThemeDefinition> validDefs;
        {
            std::vector<std::string> requiredValid = {
                "liquid-glass", "hybrid-neumorphism", "quiet-ink", "source-space", "zero-values"
            };
            for (auto const& name : requiredValid)
            {
                fs::path p = validDir / (name + ".json");
                REQUIRE_MSG(fs::exists(p), p.string());
                ValidateOptions opts{};
                opts.allowBuiltinId = (name == "liquid-glass");
                opts.appVersion = SemVer{2, 8, 0};
                auto res = ValidateThemeJson(ReadAllText(p), opts);
                REQUIRE_MSG(res.ok && res.definition.has_value(), p.string() + (res.error ? (": " + res.error->path + " " + res.error->message) : ""));
                validDefs.emplace(name, *res.definition);
            }
        }

        // 4. Data-driven expected-snapshots.json verification
        {
            fs::path snapPath = validDir / "expected-snapshots.json";
            REQUIRE_MSG(fs::exists(snapPath), snapPath.string());
            auto parsed = StrictJsonParser::Parse(ReadAllText(snapPath));
            REQUIRE_MSG(parsed.ok && parsed.value.IsObject(), snapPath.string());
            auto const& rootObj = parsed.value.AsObject();
            REQUIRE(RequireKey(rootObj, "schemaVersion", "expected-snapshots").AsNumber().intValue == 1);
            REQUIRE(RequireKey(rootObj, "colorFormat", "expected-snapshots").AsString() == "uppercase-srgb-rrggbbaa");
            auto const& scenarioGroups = RequireKey(rootObj, "scenarios", "expected-snapshots").AsObject();
            REQUIRE(!scenarioGroups.empty());

            std::set<std::string> allowedScenarioKeys = {
                "theme", "mode", "environment", "tokens", "components",
                "component", "inputStates", "excludedStates", "expected",
                "constraints", "darkFallback"
            };
            int scenarioCount = 0;

            for (auto const& [groupName, groupVal] : scenarioGroups)
            {
                REQUIRE_MSG(groupVal.IsObject(), "scenarios." + groupName);
                for (auto const& [scName, scVal] : groupVal.AsObject())
                {
                    ++scenarioCount;
                    std::string ctx = "scenarios." + groupName + "." + scName;
                    REQUIRE_MSG(scVal.IsObject(), ctx);
                    auto const& sc = scVal.AsObject();
                    for (auto const& [k, v] : sc)
                    {
                        (void)v;
                        REQUIRE_MSG(allowedScenarioKeys.contains(k), "Unhandled scenario key '" + k + "' at " + ctx);
                    }

                    std::string const& themeName = RequireKey(sc, "theme", ctx).AsString();
                    auto defIt = validDefs.find(themeName);
                    REQUIRE_MSG(defIt != validDefs.end(), "Missing valid fixture '" + themeName + "' for " + ctx);

                    auto resolvedMode = ResolvedModeFromString(RequireKey(sc, "mode", ctx).AsString());
                    REQUIRE_MSG(resolvedMode.has_value(), ctx);
                    AppearanceMode appearance = (*resolvedMode == ResolvedMode::Light) ? AppearanceMode::Light : AppearanceMode::Dark;

                    auto const& envObj = RequireKey(sc, "environment", ctx).AsObject();
                    Environment env{
                        *resolvedMode,
                        RequireKey(envObj, "highContrast", ctx + ".environment").AsBool(),
                        RequireKey(envObj, "reduceTransparency", ctx + ".environment").AsBool(),
                        RequireKey(envObj, "reduceMotion", ctx + ".environment").AsBool(),
                        RequireKey(envObj, "supportsGlass", ctx + ".environment").AsBool(),
                        1.0
                    };

                    auto snap = Resolve(defIt->second, appearance, env, 0);
                    REQUIRE_MSG(snap.effectiveMode == *resolvedMode, ctx);

                    if (auto it = sc.find("tokens"); it != sc.end())
                    {
                        REQUIRE_MSG(it->second.IsObject(), ctx + ".tokens");
                        for (auto const& [k, v] : it->second.AsObject())
                        {
                            AssertSnapshotToken(snap, k, v, ctx);
                        }
                    }

                    if (auto it = sc.find("components"); it != sc.end())
                    {
                        REQUIRE_MSG(it->second.IsObject(), ctx + ".components");
                        for (auto const& [compId, casesVal] : it->second.AsObject())
                        {
                            REQUIRE_MSG(Registry::GroupForComponent(compId).has_value(), "Unknown component '" + compId + "' at " + ctx);
                            REQUIRE_MSG(casesVal.IsObject(), ctx + ".components." + compId);
                            for (auto const& [caseName, caseVal] : casesVal.AsObject())
                            {
                                std::string caseCtx = ctx + ".components." + compId + "." + caseName;
                                REQUIRE_MSG(caseVal.IsObject(), caseCtx);
                                auto const& caseObj = caseVal.AsObject();
                                StateMask mask = 0;
                                if (auto sit = caseObj.find("states"); sit != caseObj.end())
                                {
                                    REQUIRE_MSG(sit->second.IsArray(), caseCtx + ".states");
                                    for (auto const& sVal : sit->second.AsArray())
                                    {
                                        auto st = ControlStateFromString(sVal.AsString());
                                        REQUIRE_MSG(st.has_value(), "Unknown state '" + sVal.AsString() + "' at " + caseCtx);
                                        mask = AddState(mask, *st);
                                    }
                                }
                                else if (caseName != "normal")
                                {
                                    for (auto const& sName : SplitChar(caseName, '+'))
                                    {
                                        auto st = ControlStateFromString(sName);
                                        REQUIRE_MSG(st.has_value(), "Unknown state '" + sName + "' at " + caseCtx);
                                        mask = AddState(mask, *st);
                                    }
                                }

                                auto resolved = snap.ResolveComponent(compId, mask);
                                for (auto const& [slotKey, slotVal] : caseObj)
                                {
                                    if (slotKey == "states") continue;
                                    AssertComponentSlotValue(resolved, slotKey, slotVal, caseCtx);
                                }
                            }
                        }
                    }

                    if (auto it = sc.find("component"); it != sc.end())
                    {
                        std::string const& compId = it->second.AsString();
                        REQUIRE_MSG(Registry::GroupForComponent(compId).has_value(), compId);
                        StateMask inputMask = 0;
                        for (auto const& sVal : RequireKey(sc, "inputStates", ctx).AsArray())
                        {
                            auto st = ControlStateFromString(sVal.AsString());
                            REQUIRE_MSG(st.has_value(), ctx);
                            inputMask = AddState(inputMask, *st);
                        }
                        auto resolved = snap.ResolveComponent(compId, inputMask);
                        for (auto const& exVal : RequireKey(sc, "excludedStates", ctx).AsArray())
                        {
                            auto st = ControlStateFromString(exVal.AsString());
                            REQUIRE_MSG(st.has_value(), ctx);
                            REQUIRE_MSG(!HasState(resolved.effectiveStates, *st), "Excluded state still active at " + ctx + ": " + exVal.AsString());
                        }
                        if (HasState(inputMask, ControlState::Disabled))
                        {
                            REQUIRE_MSG(HasState(resolved.effectiveStates, ControlState::Disabled), "disabled must remain active at " + ctx);
                        }
                        auto const& expectedSlots = RequireKey(sc, "expected", ctx).AsObject();
                        for (auto const& [slotKey, slotVal] : expectedSlots)
                        {
                            AssertComponentSlotValue(resolved, slotKey, slotVal, ctx + ".expected");
                        }
                    }

                    if (auto it = sc.find("constraints"); it != sc.end())
                    {
                        REQUIRE_MSG(it->second.IsObject(), ctx + ".constraints");
                        for (auto const& [cKey, cVal] : it->second.AsObject())
                        {
                            std::string cCtx = ctx + ".constraints." + cKey;
                            if (cKey == "stroke.thin.min")
                            {
                                REQUIRE_MSG(snap.tokens.strokeThin >= cVal.AsNumber().value, cCtx);
                            }
                            else if (cKey == "stroke.focus.min")
                            {
                                REQUIRE_MSG(snap.tokens.strokeFocus >= cVal.AsNumber().value, cCtx);
                            }
                            else if (cKey == "color.glassFallback.opaque")
                            {
                                if (cVal.AsBool())
                                {
                                    REQUIRE_MSG(snap.tokens.Color("color.glassFallback").a == 0xFF, cCtx);
                                }
                            }
                            else
                            {
                                REQUIRE_MSG(false, "Unhandled constraint key '" + cKey + "' at " + ctx);
                            }
                        }
                    }

                    if (auto it = sc.find("darkFallback"); it != sc.end())
                    {
                        Environment darkEnv = env;
                        darkEnv.systemMode = ResolvedMode::Dark;
                        auto darkSnap = Resolve(defIt->second, AppearanceMode::Dark, darkEnv, 0);
                        for (auto const& [k, v] : it->second.AsObject())
                        {
                            AssertSnapshotToken(darkSnap, k, v, ctx + ".darkFallback");
                        }
                    }
                }
            }
            REQUIRE_MSG(scenarioCount == 14, "Expected 14 snapshot scenarios, got " + std::to_string(scenarioCount));
        }

        // 5. invalid/manifest.tsv full 27-row exact field path assertions (+ zero orphan fixtures)
        {
            fs::path manifestPath = invalidDir / "manifest.tsv";
            REQUIRE_MSG(fs::exists(manifestPath), manifestPath.string());
            auto lines = SplitLines(ReadAllText(manifestPath));
            REQUIRE_MSG(lines.size() == 28, "Expected header + 27 rows in invalid/manifest.tsv");
            REQUIRE_MSG(lines[0] == "file\texpected_path\texpected_category", lines[0]);

            std::set<std::string> listedFiles;
            for (size_t i = 1; i < lines.size(); ++i)
            {
                auto cols = SplitChar(lines[i], '\t');
                REQUIRE_MSG(cols.size() == 3, "invalid/manifest.tsv row " + std::to_string(i + 1) + " must have 3 columns");
                std::string const& filename = cols[0];
                std::string const& expectedPath = cols[1];
                REQUIRE_MSG(listedFiles.insert(filename).second, "Duplicate invalid manifest entry: " + filename);

                fs::path filePath = invalidDir / filename;
                REQUIRE_MSG(fs::exists(filePath), filePath.string());
                ValidateOptions opts{};
                opts.allowBuiltinId = false;
                opts.appVersion = SemVer{2, 8, 0};
                auto res = ValidateThemeJson(ReadAllText(filePath), opts);
                REQUIRE_MSG(!res.ok && res.error.has_value(), "Invalid fixture unexpectedly passed: " + filename);
                REQUIRE_MSG(
                    res.error->path == expectedPath,
                    "Path mismatch for invalid/" + filename + ": expected '" + expectedPath
                        + "', got '" + res.error->path + "' (" + res.error->category + ": " + res.error->message + ")");
            }
            REQUIRE(listedFiles.size() == 27);

            std::set<std::string> diskJsonFiles;
            for (auto const& entry : fs::directory_iterator(invalidDir))
            {
                if (entry.is_regular_file() && entry.path().extension() == ".json")
                {
                    diskJsonFiles.insert(entry.path().filename().string());
                }
            }
            REQUIRE_MSG(diskJsonFiles == listedFiles, "Mismatch between invalid/*.json on disk and manifest.tsv");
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
    TestStrictOnDiskFixturesParity();

    std::cout << "UITheme Windows C++20 engine tests passed (" << gChecks << " assertions)\n";
    return 0;
}
