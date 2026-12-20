#pragma once

// Pure C++20 header-only theme engine for MiDisplay (Windows & cross-platform test host).
// ZERO <windows.h> and ZERO WinRT header dependencies.
// Compiles cleanly under both:
//   - MSVC:  /std:c++20 /EHsc /permissive- /utf-8 /W4
//   - Clang: -std=c++20 -Wall -Wextra -Werror

#include <algorithm>
#include <array>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace UITheme
{
    // =========================================================================
    // 1. Core Value Types: ColorValue (sRGB RGBA8) & SemVer
    // =========================================================================

    struct ColorValue
    {
        uint8_t r{0};
        uint8_t g{0};
        uint8_t b{0};
        uint8_t a{255};

        constexpr bool operator==(ColorValue const&) const noexcept = default;

        static constexpr ColorValue FromRgba(uint8_t red, uint8_t green, uint8_t blue, uint8_t alpha = 255) noexcept
        {
            return ColorValue{red, green, blue, alpha};
        }

        static constexpr int HexNibble(char ch) noexcept
        {
            if (ch >= '0' && ch <= '9') return ch - '0';
            if (ch >= 'a' && ch <= 'f') return 10 + (ch - 'a');
            if (ch >= 'A' && ch <= 'F') return 10 + (ch - 'A');
            return -1;
        }

        static std::optional<ColorValue> ParseHex(std::string_view text) noexcept
        {
            if (text.size() != 7 && text.size() != 9) return std::nullopt;
            if (text[0] != '#') return std::nullopt;

            auto parseByte = [&](size_t idx) noexcept -> int {
                int hi = HexNibble(text[idx]);
                int lo = HexNibble(text[idx + 1]);
                if (hi < 0 || lo < 0) return -1;
                return (hi << 4) | lo;
            };

            int rv = parseByte(1);
            int gv = parseByte(3);
            int bv = parseByte(5);
            int av = (text.size() == 9) ? parseByte(7) : 255;
            if (rv < 0 || gv < 0 || bv < 0 || av < 0) return std::nullopt;

            return ColorValue{
                static_cast<uint8_t>(rv),
                static_cast<uint8_t>(gv),
                static_cast<uint8_t>(bv),
                static_cast<uint8_t>(av)
            };
        }

        std::string ToHexRGBA() const
        {
            static constexpr char kHex[] = "0123456789ABCDEF";
            std::string out(9, '#');
            auto put = [&](size_t pos, uint8_t v) {
                out[pos] = kHex[(v >> 4) & 0x0Fu];
                out[pos + 1] = kHex[v & 0x0Fu];
            };
            put(1, r);
            put(3, g);
            put(5, b);
            put(7, a);
            return out;
        }

        constexpr uint32_t ToArgb32() const noexcept
        {
            return (static_cast<uint32_t>(a) << 24)
                 | (static_cast<uint32_t>(r) << 16)
                 | (static_cast<uint32_t>(g) << 8)
                 | static_cast<uint32_t>(b);
        }

        constexpr uint32_t Rgb24() const noexcept
        {
            return (static_cast<uint32_t>(r) << 16)
                 | (static_cast<uint32_t>(g) << 8)
                 | static_cast<uint32_t>(b);
        }

        // Retired blue accents forbidden by DESIGN.md and AGENTS.md.
        constexpr bool IsBannedDesignBlue() const noexcept
        {
            uint32_t rgb = Rgb24();
            return rgb == 0x0071E3u || rgb == 0x007AFFu;
        }

        constexpr ColorValue WithAlpha(uint8_t alpha) const noexcept
        {
            return ColorValue{r, g, b, alpha};
        }

        constexpr ColorValue WithMinAlpha(uint8_t minAlpha) const noexcept
        {
            return ColorValue{r, g, b, (std::max)(a, minAlpha)};
        }
    };

    struct SemVer
    {
        uint32_t major{0};
        uint32_t minor{0};
        uint32_t patch{0};

        constexpr auto operator<=>(SemVer const&) const noexcept = default;
        constexpr bool operator==(SemVer const&) const noexcept = default;

        std::string ToString() const
        {
            return std::to_string(major) + "." + std::to_string(minor) + "." + std::to_string(patch);
        }

        static std::optional<SemVer> ParseStrict(std::string_view text) noexcept
        {
            if (text.empty()) return std::nullopt;
            std::array<uint32_t, 3> parts{};
            size_t partIdx = 0;
            size_t start = 0;

            while (start <= text.size())
            {
                if (partIdx >= 3) return std::nullopt;
                size_t dot = text.find('.', start);
                size_t end = (dot == std::string_view::npos) ? text.size() : dot;
                std::string_view seg = text.substr(start, end - start);

                if (seg.empty()) return std::nullopt;
                if (seg.size() > 1 && seg[0] == '0') return std::nullopt;

                uint64_t val = 0;
                for (char ch : seg)
                {
                    if (ch < '0' || ch > '9') return std::nullopt;
                    val = val * 10u + static_cast<uint64_t>(ch - '0');
                    if (val > static_cast<uint64_t>((std::numeric_limits<uint32_t>::max)()))
                        return std::nullopt;
                }
                parts[partIdx++] = static_cast<uint32_t>(val);

                if (dot == std::string_view::npos) break;
                start = dot + 1;
            }

            if (partIdx != 3) return std::nullopt;
            return SemVer{parts[0], parts[1], parts[2]};
        }
    };

    // =========================================================================
    // 2. Domain Enums & Typography Spec
    // =========================================================================

    enum class FontFamily : uint8_t { System, Serif, Mono };

    inline constexpr std::string_view ToString(FontFamily f) noexcept
    {
        switch (f)
        {
        case FontFamily::System: return "system";
        case FontFamily::Serif:  return "serif";
        case FontFamily::Mono:   return "mono";
        }
        return "system";
    }

    inline std::optional<FontFamily> FontFamilyFromString(std::string_view s) noexcept
    {
        if (s == "system") return FontFamily::System;
        if (s == "serif")  return FontFamily::Serif;
        if (s == "mono")   return FontFamily::Mono;
        return std::nullopt;
    }

    struct FontSpec
    {
        FontFamily family{FontFamily::System};
        double size{15.0};
        int weight{400};
        bool tabular{false};

        constexpr bool operator==(FontSpec const&) const noexcept = default;
    };

    enum class MaterialKind : uint8_t { Solid, Glass, InkGlass };

    inline constexpr std::string_view ToString(MaterialKind m) noexcept
    {
        switch (m)
        {
        case MaterialKind::Solid:    return "solid";
        case MaterialKind::Glass:    return "glass";
        case MaterialKind::InkGlass: return "inkGlass";
        }
        return "solid";
    }

    inline std::optional<MaterialKind> MaterialKindFromString(std::string_view s) noexcept
    {
        if (s == "solid")    return MaterialKind::Solid;
        if (s == "glass")    return MaterialKind::Glass;
        if (s == "inkGlass") return MaterialKind::InkGlass;
        return std::nullopt;
    }

    enum class IconFamily : uint8_t { Outline, Filled };

    inline constexpr std::string_view ToString(IconFamily i) noexcept
    {
        switch (i)
        {
        case IconFamily::Outline: return "outline";
        case IconFamily::Filled:  return "filled";
        }
        return "outline";
    }

    inline std::optional<IconFamily> IconFamilyFromString(std::string_view s) noexcept
    {
        if (s == "outline") return IconFamily::Outline;
        if (s == "filled")  return IconFamily::Filled;
        return std::nullopt;
    }

    enum class AppearanceMode : uint8_t { System, Light, Dark };

    inline constexpr std::string_view ToString(AppearanceMode a) noexcept
    {
        switch (a)
        {
        case AppearanceMode::System: return "system";
        case AppearanceMode::Light:  return "light";
        case AppearanceMode::Dark:   return "dark";
        }
        return "system";
    }

    inline std::optional<AppearanceMode> AppearanceModeFromString(std::string_view s) noexcept
    {
        if (s == "system") return AppearanceMode::System;
        if (s == "light")  return AppearanceMode::Light;
        if (s == "dark")   return AppearanceMode::Dark;
        return std::nullopt;
    }

    enum class ResolvedMode : uint8_t { Light, Dark };

    inline constexpr std::string_view ToString(ResolvedMode m) noexcept
    {
        switch (m)
        {
        case ResolvedMode::Light: return "light";
        case ResolvedMode::Dark:  return "dark";
        }
        return "light";
    }

    inline std::optional<ResolvedMode> ResolvedModeFromString(std::string_view s) noexcept
    {
        if (s == "light") return ResolvedMode::Light;
        if (s == "dark")  return ResolvedMode::Dark;
        return std::nullopt;
    }

    enum class StyleGroup : uint8_t
    {
        Surface = 0,
        Action,
        Choice,
        Toggle,
        Range,
        Field,
        Status,
        Progress,
        Native,
        Chrome,
        Form,
        Diagram,
        Overlay
    };

    inline constexpr size_t kStyleGroupCount = 13;

    inline constexpr std::array<StyleGroup, kStyleGroupCount> kAllStyleGroups = {
        StyleGroup::Surface, StyleGroup::Action, StyleGroup::Choice, StyleGroup::Toggle,
        StyleGroup::Range, StyleGroup::Field, StyleGroup::Status, StyleGroup::Progress,
        StyleGroup::Native, StyleGroup::Chrome, StyleGroup::Form, StyleGroup::Diagram,
        StyleGroup::Overlay
    };

    inline constexpr std::string_view ToString(StyleGroup g) noexcept
    {
        switch (g)
        {
        case StyleGroup::Surface:  return "surface";
        case StyleGroup::Action:   return "action";
        case StyleGroup::Choice:   return "choice";
        case StyleGroup::Toggle:   return "toggle";
        case StyleGroup::Range:    return "range";
        case StyleGroup::Field:    return "field";
        case StyleGroup::Status:   return "status";
        case StyleGroup::Progress: return "progress";
        case StyleGroup::Native:   return "native";
        case StyleGroup::Chrome:   return "chrome";
        case StyleGroup::Form:     return "form";
        case StyleGroup::Diagram:  return "diagram";
        case StyleGroup::Overlay:  return "overlay";
        }
        return "surface";
    }

    inline std::optional<StyleGroup> StyleGroupFromString(std::string_view s) noexcept
    {
        for (auto g : kAllStyleGroups)
        {
            if (ToString(g) == s) return g;
        }
        return std::nullopt;
    }

    enum class Slot : uint8_t
    {
        Fill = 0,
        Text,
        Detail,
        Line,
        Track,
        Indicator,
        Mark,
        LabelFont,
        ValueFont,
        Gap,
        Radius,
        Stroke,
        Material,
        Icons,
        Duration
    };

    inline constexpr size_t kSlotCount = 15;

    inline constexpr std::array<Slot, kSlotCount> kAllSlots = {
        Slot::Fill, Slot::Text, Slot::Detail, Slot::Line,
        Slot::Track, Slot::Indicator, Slot::Mark,
        Slot::LabelFont, Slot::ValueFont,
        Slot::Gap, Slot::Radius, Slot::Stroke,
        Slot::Material, Slot::Icons, Slot::Duration
    };

    inline constexpr std::string_view ToString(Slot s) noexcept
    {
        switch (s)
        {
        case Slot::Fill:      return "fill";
        case Slot::Text:      return "text";
        case Slot::Detail:    return "detail";
        case Slot::Line:      return "line";
        case Slot::Track:     return "track";
        case Slot::Indicator: return "indicator";
        case Slot::Mark:      return "mark";
        case Slot::LabelFont: return "labelFont";
        case Slot::ValueFont: return "valueFont";
        case Slot::Gap:       return "gap";
        case Slot::Radius:    return "radius";
        case Slot::Stroke:    return "stroke";
        case Slot::Material:  return "material";
        case Slot::Icons:     return "icons";
        case Slot::Duration:  return "duration";
        }
        return "fill";
    }

    inline std::optional<Slot> SlotFromString(std::string_view s) noexcept
    {
        for (auto slot : kAllSlots)
        {
            if (ToString(slot) == s) return slot;
        }
        return std::nullopt;
    }

    inline constexpr uint32_t SlotBit(Slot s) noexcept
    {
        return 1u << static_cast<uint32_t>(s);
    }

    enum class ControlState : uint8_t
    {
        Hover = 0,
        Pressed = 1,
        Dragging = 2,
        Selected = 3,
        Busy = 4,
        Warning = 5,
        Error = 6,
        Disabled = 7
    };

    inline constexpr size_t kControlStateCount = 8;

    inline constexpr std::array<ControlState, kControlStateCount> kStatePriorityOrder = {
        ControlState::Hover,
        ControlState::Pressed,
        ControlState::Dragging,
        ControlState::Selected,
        ControlState::Busy,
        ControlState::Warning,
        ControlState::Error,
        ControlState::Disabled
    };

    inline constexpr std::string_view ToString(ControlState s) noexcept
    {
        switch (s)
        {
        case ControlState::Hover:    return "hover";
        case ControlState::Pressed:  return "pressed";
        case ControlState::Dragging: return "dragging";
        case ControlState::Selected: return "selected";
        case ControlState::Busy:     return "busy";
        case ControlState::Warning:  return "warning";
        case ControlState::Error:    return "error";
        case ControlState::Disabled: return "disabled";
        }
        return "hover";
    }

    inline std::optional<ControlState> ControlStateFromString(std::string_view s) noexcept
    {
        for (auto st : kStatePriorityOrder)
        {
            if (ToString(st) == s) return st;
        }
        return std::nullopt;
    }

    using StateMask = uint32_t;

    inline constexpr StateMask StateBit(ControlState s) noexcept
    {
        return 1u << static_cast<uint32_t>(s);
    }

    inline constexpr bool HasState(StateMask mask, ControlState s) noexcept
    {
        return (mask & StateBit(s)) != 0u;
    }

    inline constexpr StateMask AddState(StateMask mask, ControlState s) noexcept
    {
        return mask | StateBit(s);
    }

    inline constexpr StateMask RemoveState(StateMask mask, ControlState s) noexcept
    {
        return mask & ~StateBit(s);
    }

    // Disabled masks out interactive pointer/drag states (THEME.md 5.1).
    inline constexpr StateMask EffectiveStateMask(StateMask mask) noexcept
    {
        if (HasState(mask, ControlState::Disabled))
        {
            mask &= ~(StateBit(ControlState::Hover)
                    | StateBit(ControlState::Pressed)
                    | StateBit(ControlState::Dragging));
        }
        return mask;
    }

    // =========================================================================
    // 3. 63-Component Registry, Open Slots & v1 Token Reference Rules
    // =========================================================================

    struct ComponentEntry
    {
        std::string_view id;
        StyleGroup group;
    };

    struct Registry
    {
        static constexpr size_t kComponentCount = 63;

        static constexpr std::array<ComponentEntry, kComponentCount> kComponents = {{
            // surface (10)
            {"Base-01",    StyleGroup::Surface},
            {"Base-03",    StyleGroup::Surface},
            {"Shell-06",   StyleGroup::Surface},
            {"Shell-07",   StyleGroup::Surface},
            {"Display-06", StyleGroup::Surface},
            {"Peer-02",    StyleGroup::Surface},
            {"File-05",    StyleGroup::Surface},
            {"Audio-01",   StyleGroup::Surface},
            {"Audio-07",   StyleGroup::Surface},
            {"System-01",  StyleGroup::Surface},
            // action (3)
            {"Base-02",    StyleGroup::Action},
            {"Layout-04",  StyleGroup::Action},
            {"Peer-04",    StyleGroup::Action},
            // choice (6)
            {"Base-05",    StyleGroup::Choice},
            {"Display-01", StyleGroup::Choice},
            {"Display-03", StyleGroup::Choice},
            {"Display-04", StyleGroup::Choice},
            {"Audio-02",   StyleGroup::Choice},
            {"System-03",  StyleGroup::Choice},
            // toggle (2)
            {"Base-04",    StyleGroup::Toggle},
            {"File-01",    StyleGroup::Toggle},
            // range (4)
            {"Base-06",    StyleGroup::Range},
            {"Display-02", StyleGroup::Range},
            {"Audio-03",   StyleGroup::Range},
            {"Audio-06",   StyleGroup::Range},
            // field (4)
            {"Base-07",    StyleGroup::Field},
            {"Base-08",    StyleGroup::Field},
            {"Display-10", StyleGroup::Field},
            {"Peer-05",    StyleGroup::Field},
            // status (9)
            {"Base-09",    StyleGroup::Status},
            {"Base-10",    StyleGroup::Status},
            {"Display-05", StyleGroup::Status},
            {"Display-09", StyleGroup::Status},
            {"Display-11", StyleGroup::Status},
            {"Peer-03",    StyleGroup::Status},
            {"Peer-06",    StyleGroup::Status},
            {"File-02",    StyleGroup::Status},
            {"Audio-08",   StyleGroup::Status},
            // progress (3)
            {"Base-11",    StyleGroup::Progress},
            {"File-06",    StyleGroup::Progress},
            {"System-04",  StyleGroup::Progress},
            // native (2)
            {"Base-12",    StyleGroup::Native},
            {"Shell-01",   StyleGroup::Native},
            // chrome (4)
            {"Shell-02",   StyleGroup::Chrome},
            {"Shell-03",   StyleGroup::Chrome},
            {"Shell-04",   StyleGroup::Chrome},
            {"Shell-05",   StyleGroup::Chrome},
            // form (7)
            {"Display-07", StyleGroup::Form},
            {"Display-08", StyleGroup::Form},
            {"Layout-02",  StyleGroup::Form},
            {"Peer-01",    StyleGroup::Form},
            {"File-03",    StyleGroup::Form},
            {"System-02",  StyleGroup::Form},
            {"System-05",  StyleGroup::Form},
            // diagram (5)
            {"Layout-01",  StyleGroup::Diagram},
            {"Layout-05",  StyleGroup::Diagram},
            {"File-04",    StyleGroup::Diagram},
            {"Audio-04",   StyleGroup::Diagram},
            {"Audio-05",   StyleGroup::Diagram},
            // overlay (4)
            {"Layout-03",  StyleGroup::Overlay},
            {"Peer-07",    StyleGroup::Overlay},
            {"File-07",    StyleGroup::Overlay},
            {"Audio-09",   StyleGroup::Overlay}
        }};

        static constexpr std::optional<StyleGroup> GroupForComponent(std::string_view componentId) noexcept
        {
            for (auto const& entry : kComponents)
            {
                if (entry.id == componentId) return entry.group;
            }
            return std::nullopt;
        }

        static constexpr uint32_t OpenSlotMask(StyleGroup g) noexcept
        {
            switch (g)
            {
            case StyleGroup::Surface:
                return SlotBit(Slot::Fill) | SlotBit(Slot::Text) | SlotBit(Slot::Detail)
                     | SlotBit(Slot::Line) | SlotBit(Slot::LabelFont) | SlotBit(Slot::Gap)
                     | SlotBit(Slot::Radius);
            case StyleGroup::Action:
                return SlotBit(Slot::Fill) | SlotBit(Slot::Text) | SlotBit(Slot::Line)
                     | SlotBit(Slot::LabelFont) | SlotBit(Slot::Gap) | SlotBit(Slot::Icons)
                     | SlotBit(Slot::Material) | SlotBit(Slot::Duration);
            case StyleGroup::Choice:
                return SlotBit(Slot::Fill) | SlotBit(Slot::Text) | SlotBit(Slot::Line)
                     | SlotBit(Slot::LabelFont) | SlotBit(Slot::Gap) | SlotBit(Slot::Icons)
                     | SlotBit(Slot::Duration);
            case StyleGroup::Toggle:
                return SlotBit(Slot::Track) | SlotBit(Slot::Indicator) | SlotBit(Slot::Line)
                     | SlotBit(Slot::Duration);
            case StyleGroup::Range:
                return SlotBit(Slot::Track) | SlotBit(Slot::Indicator) | SlotBit(Slot::Line)
                     | SlotBit(Slot::Text) | SlotBit(Slot::ValueFont) | SlotBit(Slot::Stroke)
                     | SlotBit(Slot::Duration);
            case StyleGroup::Field:
                return SlotBit(Slot::Fill) | SlotBit(Slot::Text) | SlotBit(Slot::Detail)
                     | SlotBit(Slot::Line) | SlotBit(Slot::LabelFont) | SlotBit(Slot::Gap)
                     | SlotBit(Slot::Stroke);
            case StyleGroup::Status:
                return SlotBit(Slot::Text) | SlotBit(Slot::Detail) | SlotBit(Slot::Mark)
                     | SlotBit(Slot::LabelFont) | SlotBit(Slot::ValueFont) | SlotBit(Slot::Gap)
                     | SlotBit(Slot::Icons);
            case StyleGroup::Progress:
                return SlotBit(Slot::Track) | SlotBit(Slot::Indicator) | SlotBit(Slot::Text)
                     | SlotBit(Slot::Detail) | SlotBit(Slot::ValueFont) | SlotBit(Slot::Gap)
                     | SlotBit(Slot::Duration);
            case StyleGroup::Native:
                return SlotBit(Slot::Text) | SlotBit(Slot::LabelFont) | SlotBit(Slot::Icons);
            case StyleGroup::Chrome:
                return SlotBit(Slot::Fill) | SlotBit(Slot::Text) | SlotBit(Slot::Detail)
                     | SlotBit(Slot::Line) | SlotBit(Slot::LabelFont) | SlotBit(Slot::Gap)
                     | SlotBit(Slot::Icons) | SlotBit(Slot::Material) | SlotBit(Slot::Duration);
            case StyleGroup::Form:
                return SlotBit(Slot::Text) | SlotBit(Slot::Detail) | SlotBit(Slot::LabelFont)
                     | SlotBit(Slot::Line) | SlotBit(Slot::Gap) | SlotBit(Slot::Icons);
            case StyleGroup::Diagram:
                return SlotBit(Slot::Fill) | SlotBit(Slot::Text) | SlotBit(Slot::Line)
                     | SlotBit(Slot::Mark) | SlotBit(Slot::Stroke) | SlotBit(Slot::LabelFont);
            case StyleGroup::Overlay:
                return SlotBit(Slot::Fill) | SlotBit(Slot::Text) | SlotBit(Slot::Detail)
                     | SlotBit(Slot::Mark) | SlotBit(Slot::LabelFont) | SlotBit(Slot::ValueFont)
                     | SlotBit(Slot::Material) | SlotBit(Slot::Duration);
            }
            return 0u;
        }

        static constexpr bool IsSlotOpen(StyleGroup g, Slot s) noexcept
        {
            return (OpenSlotMask(g) & SlotBit(s)) != 0u;
        }

        static constexpr bool IsStateMutableSlot(Slot s) noexcept
        {
            switch (s)
            {
            case Slot::Fill:
            case Slot::Text:
            case Slot::Detail:
            case Slot::Line:
            case Slot::Track:
            case Slot::Indicator:
            case Slot::Mark:
                return true;
            case Slot::LabelFont:
            case Slot::ValueFont:
            case Slot::Gap:
            case Slot::Radius:
            case Slot::Stroke:
            case Slot::Material:
            case Slot::Icons:
            case Slot::Duration:
                return false;
            }
            return false;
        }

        static bool IsAllowedTokenRef(
            std::string_view ref,
            Slot slot,
            std::optional<ControlState> state = std::nullopt) noexcept
        {
            if (ref.size() < 2 || ref[0] != '$') return false;
            std::string_view key = ref.substr(1);

            switch (slot)
            {
            case Slot::Fill:
                return key == "color.canvas"
                    || key == "color.surface"
                    || key == "color.tile"
                    || key == "color.hover"
                    || key == "color.selected";
            case Slot::Track:
                return key == "color.tile"
                    || key == "color.hover"
                    || key == "color.line";
            case Slot::Line:
                return key == "color.line"
                    || key == "color.rim";
            case Slot::Text:
            case Slot::Detail:
                if (key == "color.ink" || key == "color.secondary" || key == "color.onSelected")
                    return true;
                if (state == ControlState::Warning && key == "color.warningText")
                    return true;
                if (state == ControlState::Error && key == "color.errorText")
                    return true;
                return false;
            case Slot::Indicator:
            case Slot::Mark:
                if (key == "color.ink" || key == "color.secondary")
                    return true;
                if (state == ControlState::Warning && key == "color.warning")
                    return true;
                if (state == ControlState::Error && key == "color.error")
                    return true;
                return false;
            case Slot::LabelFont:
                return key == "type.title"
                    || key == "type.section"
                    || key == "type.body"
                    || key == "type.caption";
            case Slot::ValueFont:
                return key == "type.number";
            case Slot::Gap:
                return key == "space.inline"
                    || key == "space.row"
                    || key == "space.card"
                    || key == "space.page"
                    || key == "space.section";
            case Slot::Radius:
                return key == "radius.card"
                    || key == "radius.hero"
                    || key == "radius.well";
            case Slot::Stroke:
                return key == "stroke.thin"
                    || key == "stroke.focus";
            case Slot::Material:
                return key == "material.content"
                    || key == "material.floating"
                    || key == "material.primary";
            case Slot::Icons:
                return key == "icon.family";
            case Slot::Duration:
                return key == "motion.feedback"
                    || key == "motion.transition";
            }
            return false;
        }
    };

    inline constexpr std::array<std::string_view, 23> kModeColorKeys = {
        "color.canvas",
        "color.ice", "color.silver", "color.mint",
        "color.surface", "color.tile", "color.hover",
        "color.ink", "color.secondary", "color.muted",
        "color.selected", "color.onSelected", "color.focus",
        "color.line", "color.rim", "color.shadow",
        "color.positive", "color.warning", "color.error",
        "color.positiveText", "color.warningText", "color.errorText",
        "color.glassFallback"
    };

    inline constexpr std::array<std::string_view, 21> kCommonTokenKeys = {
        "type.title", "type.section", "type.body", "type.caption", "type.number",
        "space.inline", "space.row", "space.card", "space.page", "space.section",
        "radius.card", "radius.hero", "radius.well",
        "stroke.thin", "stroke.focus",
        "material.content", "material.floating", "material.primary",
        "motion.feedback", "motion.transition",
        "icon.family"
    };

    inline bool IsKnownModeColorKey(std::string_view k) noexcept
    {
        return std::find(kModeColorKeys.begin(), kModeColorKeys.end(), k) != kModeColorKeys.end();
    }

    inline bool IsKnownCommonTokenKey(std::string_view k) noexcept
    {
        return std::find(kCommonTokenKeys.begin(), kCommonTokenKeys.end(), k) != kCommonTokenKeys.end();
    }

    // =========================================================================
    // 4. Strict RFC-8259 JSON Parser (<= 256 KiB, <= 12 depth, duplicate keys rejected)
    // =========================================================================

    struct ValidationError
    {
        std::string path;
        std::string category;
        std::string message;

        bool operator==(ValidationError const&) const = default;
    };

    struct JsonValue;
    using JsonObject = std::map<std::string, JsonValue, std::less<>>;
    using JsonArray = std::vector<JsonValue>;

    struct JsonNumber
    {
        double value{0.0};
        int64_t intValue{0};
        bool isIntegerToken{false};
    };

    struct JsonValue
    {
        using Storage = std::variant<std::monostate, bool, JsonNumber, std::string, JsonArray, JsonObject>;
        Storage data;

        bool IsNull() const noexcept { return std::holds_alternative<std::monostate>(data); }
        bool IsBool() const noexcept { return std::holds_alternative<bool>(data); }
        bool IsNumber() const noexcept { return std::holds_alternative<JsonNumber>(data); }
        bool IsString() const noexcept { return std::holds_alternative<std::string>(data); }
        bool IsArray() const noexcept { return std::holds_alternative<JsonArray>(data); }
        bool IsObject() const noexcept { return std::holds_alternative<JsonObject>(data); }

        bool AsBool() const { return std::get<bool>(data); }
        JsonNumber const& AsNumber() const { return std::get<JsonNumber>(data); }
        std::string const& AsString() const { return std::get<std::string>(data); }
        JsonArray const& AsArray() const { return std::get<JsonArray>(data); }
        JsonObject const& AsObject() const { return std::get<JsonObject>(data); }
    };

    class StrictJsonParser
    {
    public:
        static constexpr size_t kMaxBytes = 256u * 1024u;
        static constexpr size_t kMaxDepth = 12u;

        struct Result
        {
            bool ok{false};
            JsonValue value{};
            std::optional<ValidationError> error;
        };

        static Result Parse(std::string_view input)
        {
            if (input.size() > kMaxBytes)
            {
                return Result{
                    false, {},
                    ValidationError{"$", "size_limit", "JSON payload exceeds 256 KiB limit"}
                };
            }
            StrictJsonParser parser(input);
            parser.SkipWhitespace();
            if (parser.AtEnd())
            {
                return Result{
                    false, {},
                    ValidationError{"$", "syntax_error", "Empty JSON document"}
                };
            }
            JsonValue root{};
            if (!parser.ParseValue(root, "", 0))
            {
                return Result{false, {}, parser.error_};
            }
            parser.SkipWhitespace();
            if (!parser.AtEnd())
            {
                return Result{
                    false, {},
                    ValidationError{"$", "syntax_error", "Unexpected trailing characters after JSON root"}
                };
            }
            return Result{true, std::move(root), std::nullopt};
        }

    private:
        std::string_view src_;
        size_t pos_{0};
        ValidationError error_{};

        explicit StrictJsonParser(std::string_view s) noexcept : src_(s) {}

        bool AtEnd() const noexcept { return pos_ >= src_.size(); }
        char Peek() const noexcept { return AtEnd() ? '\0' : src_[pos_]; }

        void SkipWhitespace() noexcept
        {
            while (!AtEnd())
            {
                char c = src_[pos_];
                if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
                {
                    ++pos_;
                }
                else
                {
                    break;
                }
            }
        }

        static std::string JoinPath(std::string const& parent, std::string_view segment)
        {
            if (parent.empty()) return std::string(segment);
            std::string out;
            out.reserve(parent.size() + 1 + segment.size());
            out.append(parent);
            out.push_back('.');
            out.append(segment);
            return out;
        }

        bool Fail(std::string const& path, std::string category, std::string message)
        {
            error_ = ValidationError{path.empty() ? "$" : path, std::move(category), std::move(message)};
            return false;
        }

        bool ParseValue(JsonValue& out, std::string const& path, size_t depth)
        {
            SkipWhitespace();
            if (AtEnd()) return Fail(path, "syntax_error", "Unexpected end of input");

            char c = Peek();
            if (c == '{') return ParseObject(out, path, depth);
            if (c == '[') return ParseArray(out, path, depth);
            if (c == '"')
            {
                std::string str;
                if (!ParseString(str, path)) return false;
                out.data = std::move(str);
                return true;
            }
            if (c == 't')
            {
                if (src_.substr(pos_, 4) == "true")
                {
                    pos_ += 4;
                    out.data = true;
                    return true;
                }
                return Fail(path, "syntax_error", "Invalid literal");
            }
            if (c == 'f')
            {
                if (src_.substr(pos_, 5) == "false")
                {
                    pos_ += 5;
                    out.data = false;
                    return true;
                }
                return Fail(path, "syntax_error", "Invalid literal");
            }
            if (c == 'n')
            {
                if (src_.substr(pos_, 4) == "null")
                {
                    pos_ += 4;
                    out.data = std::monostate{};
                    return true;
                }
                return Fail(path, "syntax_error", "Invalid literal");
            }
            if (c == '-' || (c >= '0' && c <= '9'))
            {
                return ParseNumber(out, path);
            }
            return Fail(path, "syntax_error", "Unexpected token");
        }

        bool ParseObject(JsonValue& out, std::string const& path, size_t depth)
        {
            if (depth + 1 > kMaxDepth)
            {
                return Fail(path, "depth_limit", "JSON nesting depth exceeds 12 levels");
            }
            ++pos_; // '{'
            SkipWhitespace();
            JsonObject obj;
            if (!AtEnd() && Peek() == '}')
            {
                ++pos_;
                out.data = std::move(obj);
                return true;
            }
            while (true)
            {
                SkipWhitespace();
                if (AtEnd() || Peek() != '"')
                {
                    return Fail(path, "syntax_error", "Expected string key in object");
                }
                std::string key;
                if (!ParseString(key, path)) return false;
                std::string childPath = JoinPath(path, key);

                if (obj.find(key) != obj.end())
                {
                    return Fail(childPath, "duplicate_key", "Duplicate JSON object key");
                }

                SkipWhitespace();
                if (AtEnd() || Peek() != ':')
                {
                    return Fail(childPath, "syntax_error", "Expected ':' after object key");
                }
                ++pos_;

                JsonValue val;
                if (!ParseValue(val, childPath, depth + 1)) return false;
                obj.emplace(std::move(key), std::move(val));

                SkipWhitespace();
                if (AtEnd()) return Fail(path, "syntax_error", "Unterminated JSON object");
                char sep = Peek();
                if (sep == '}')
                {
                    ++pos_;
                    out.data = std::move(obj);
                    return true;
                }
                if (sep != ',')
                {
                    return Fail(path, "syntax_error", "Expected ',' or '}' in object");
                }
                ++pos_;
            }
        }

        bool ParseArray(JsonValue& out, std::string const& path, size_t depth)
        {
            if (depth + 1 > kMaxDepth)
            {
                return Fail(path, "depth_limit", "JSON nesting depth exceeds 12 levels");
            }
            ++pos_; // '['
            SkipWhitespace();
            JsonArray arr;
            if (!AtEnd() && Peek() == ']')
            {
                ++pos_;
                out.data = std::move(arr);
                return true;
            }
            size_t idx = 0;
            while (true)
            {
                std::string childPath = path + "[" + std::to_string(idx++) + "]";
                JsonValue val;
                if (!ParseValue(val, childPath, depth + 1)) return false;
                arr.push_back(std::move(val));

                SkipWhitespace();
                if (AtEnd()) return Fail(path, "syntax_error", "Unterminated JSON array");
                char sep = Peek();
                if (sep == ']')
                {
                    ++pos_;
                    out.data = std::move(arr);
                    return true;
                }
                if (sep != ',')
                {
                    return Fail(path, "syntax_error", "Expected ',' or ']' in array");
                }
                ++pos_;
            }
        }

        static void AppendUtf8(std::string& out, uint32_t cp)
        {
            if (cp <= 0x7Fu)
            {
                out.push_back(static_cast<char>(cp));
            }
            else if (cp <= 0x7FFu)
            {
                out.push_back(static_cast<char>(0xC0u | ((cp >> 6) & 0x1Fu)));
                out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
            }
            else if (cp <= 0xFFFFu)
            {
                out.push_back(static_cast<char>(0xE0u | ((cp >> 12) & 0x0Fu)));
                out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
                out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
            }
            else
            {
                out.push_back(static_cast<char>(0xF0u | ((cp >> 18) & 0x07u)));
                out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
                out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
                out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
            }
        }

        bool ParseHex4(uint32_t& out) noexcept
        {
            if (pos_ + 4 > src_.size()) return false;
            uint32_t v = 0;
            for (size_t i = 0; i < 4; ++i)
            {
                int n = ColorValue::HexNibble(src_[pos_ + i]);
                if (n < 0) return false;
                v = (v << 4) | static_cast<uint32_t>(n);
            }
            pos_ += 4;
            out = v;
            return true;
        }

        bool ParseString(std::string& out, std::string const& path)
        {
            ++pos_; // '"'
            out.clear();
            while (!AtEnd())
            {
                unsigned char uch = static_cast<unsigned char>(src_[pos_++]);
                if (uch == '"') return true;
                if (uch < 0x20u)
                {
                    return Fail(path, "syntax_error", "Unescaped control character in JSON string");
                }
                if (uch != '\\')
                {
                    out.push_back(static_cast<char>(uch));
                    continue;
                }
                if (AtEnd()) return Fail(path, "syntax_error", "Unterminated escape sequence");
                char esc = src_[pos_++];
                switch (esc)
                {
                case '"':  out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/':  out.push_back('/'); break;
                case 'b':  out.push_back('\b'); break;
                case 'f':  out.push_back('\f'); break;
                case 'n':  out.push_back('\n'); break;
                case 'r':  out.push_back('\r'); break;
                case 't':  out.push_back('\t'); break;
                case 'u':
                {
                    uint32_t code = 0;
                    if (!ParseHex4(code))
                        return Fail(path, "syntax_error", "Invalid \\uXXXX escape");
                    if (code >= 0xD800u && code <= 0xDBFFu)
                    {
                        if (pos_ + 2 > src_.size() || src_[pos_] != '\\' || src_[pos_ + 1] != 'u')
                            return Fail(path, "syntax_error", "Unpaired high surrogate");
                        pos_ += 2;
                        uint32_t low = 0;
                        if (!ParseHex4(low) || low < 0xDC00u || low > 0xDFFFu)
                            return Fail(path, "syntax_error", "Invalid low surrogate");
                        uint32_t cp = 0x10000u + (((code - 0xD800u) << 10) | (low - 0xDC00u));
                        AppendUtf8(out, cp);
                    }
                    else if (code >= 0xDC00u && code <= 0xDFFFu)
                    {
                        return Fail(path, "syntax_error", "Unexpected low surrogate");
                    }
                    else
                    {
                        AppendUtf8(out, code);
                    }
                    break;
                }
                default:
                    return Fail(path, "syntax_error", "Invalid escape sequence");
                }
            }
            return Fail(path, "syntax_error", "Unterminated JSON string");
        }

        bool ParseNumber(JsonValue& out, std::string const& path)
        {
            size_t start = pos_;
            bool negative = false;
            if (!AtEnd() && Peek() == '-')
            {
                negative = true;
                ++pos_;
            }
            if (AtEnd()) return Fail(path, "syntax_error", "Invalid number");

            if (Peek() == '0')
            {
                ++pos_;
                if (!AtEnd() && Peek() >= '0' && Peek() <= '9')
                {
                    return Fail(path, "syntax_error", "Leading zeros are not allowed in JSON numbers");
                }
            }
            else if (Peek() >= '1' && Peek() <= '9')
            {
                while (!AtEnd() && Peek() >= '0' && Peek() <= '9') ++pos_;
            }
            else
            {
                return Fail(path, "syntax_error", "Invalid number");
            }

            bool hasFraction = false;
            if (!AtEnd() && Peek() == '.')
            {
                hasFraction = true;
                ++pos_;
                if (AtEnd() || Peek() < '0' || Peek() > '9')
                {
                    return Fail(path, "syntax_error", "Expected digit after decimal point");
                }
                while (!AtEnd() && Peek() >= '0' && Peek() <= '9') ++pos_;
            }

            bool hasExponent = false;
            if (!AtEnd() && (Peek() == 'e' || Peek() == 'E'))
            {
                hasExponent = true;
                ++pos_;
                if (!AtEnd() && (Peek() == '+' || Peek() == '-')) ++pos_;
                if (AtEnd() || Peek() < '0' || Peek() > '9')
                {
                    return Fail(path, "syntax_error", "Expected digit in exponent");
                }
                while (!AtEnd() && Peek() >= '0' && Peek() <= '9') ++pos_;
            }

            std::string numStr(src_.substr(start, pos_ - start));
            char* endPtr = nullptr;
            double dval = std::strtod(numStr.c_str(), &endPtr);
            if (endPtr != numStr.c_str() + numStr.size() || !std::isfinite(dval))
            {
                return Fail(path, "invalid_number", "Non-finite or malformed JSON number");
            }

            JsonNumber num{};
            num.value = dval;
            if (!hasFraction && !hasExponent)
            {
                // Parse exact signed 64-bit integer without overflow.
                uint64_t mag = 0;
                bool overflow = false;
                size_t i = negative ? 1u : 0u;
                uint64_t limit = negative
                    ? (static_cast<uint64_t>((std::numeric_limits<int64_t>::max)()) + 1u)
                    : static_cast<uint64_t>((std::numeric_limits<int64_t>::max)());
                for (; i < numStr.size(); ++i)
                {
                    uint64_t digit = static_cast<uint64_t>(numStr[i] - '0');
                    if (mag > (limit - digit) / 10u)
                    {
                        overflow = true;
                        break;
                    }
                    mag = mag * 10u + digit;
                }
                if (!overflow)
                {
                    num.isIntegerToken = true;
                    if (negative)
                    {
                        if (mag == static_cast<uint64_t>((std::numeric_limits<int64_t>::max)()) + 1u)
                            num.intValue = (std::numeric_limits<int64_t>::min)();
                        else
                            num.intValue = -static_cast<int64_t>(mag);
                    }
                    else
                    {
                        num.intValue = static_cast<int64_t>(mag);
                    }
                }
            }

            out.data = num;
            return true;
        }
    };

    // =========================================================================
    // 5. Theme Definition, Validation & Built-in Packs
    // =========================================================================

    struct CommonTokenOverrides
    {
        std::optional<FontSpec> typeTitle;
        std::optional<FontSpec> typeSection;
        std::optional<FontSpec> typeBody;
        std::optional<FontSpec> typeCaption;
        std::optional<FontSpec> typeNumber;

        std::optional<double> spaceInline;
        std::optional<double> spaceRow;
        std::optional<double> spaceCard;
        std::optional<double> spacePage;
        std::optional<double> spaceSection;

        std::optional<double> radiusCard;
        std::optional<double> radiusHero;
        std::optional<double> radiusWell;

        std::optional<double> strokeThin;
        std::optional<double> strokeFocus;

        std::optional<MaterialKind> materialContent;
        std::optional<MaterialKind> materialFloating;
        std::optional<MaterialKind> materialPrimary;

        std::optional<int> motionFeedback;
        std::optional<int> motionTransition;

        std::optional<IconFamily> iconFamily;

        bool operator==(CommonTokenOverrides const&) const = default;
    };

    struct StyleOverride
    {
        std::map<Slot, std::string> slots;
        std::map<ControlState, std::map<Slot, std::string>> states;

        bool Empty() const noexcept { return slots.empty() && states.empty(); }
        bool operator==(StyleOverride const&) const = default;
    };

    struct PreviewPaths
    {
        std::optional<std::string> light;
        std::optional<std::string> dark;

        bool operator==(PreviewPaths const&) const = default;
    };

    struct ThemeDefinition
    {
        int schemaVersion{1};
        std::string id;
        SemVer version{1, 0, 0};
        SemVer minAppVersion{2, 8, 0};
        std::map<std::string, std::string, std::less<>> name;
        std::string base{"liquid-glass"};

        CommonTokenOverrides commonTokens{};
        std::map<std::string, ColorValue, std::less<>> lightColors;
        std::map<std::string, ColorValue, std::less<>> darkColors;
        std::map<StyleGroup, StyleOverride> recipes;
        std::map<std::string, StyleOverride, std::less<>> components;
        PreviewPaths previews{};

        bool operator==(ThemeDefinition const&) const = default;

        std::string LocalizedName(std::string_view localeTag) const
        {
            if (!localeTag.empty())
            {
                std::string normalized(localeTag);
                for (char& ch : normalized)
                {
                    if (ch == '_') ch = '-';
                }
                if (auto it = name.find(normalized); it != name.end()) return it->second;

                size_t dash = normalized.find('-');
                std::string_view baseLang = (dash == std::string::npos)
                    ? std::string_view(normalized)
                    : std::string_view(normalized).substr(0, dash);
                if (auto it = name.find(baseLang); it != name.end()) return it->second;
                for (auto const& [k, v] : name)
                {
                    size_t kdash = k.find('-');
                    std::string_view kbase = (kdash == std::string::npos)
                        ? std::string_view(k)
                        : std::string_view(k).substr(0, kdash);
                    if (kbase == baseLang) return v;
                }
            }
            if (auto it = name.find("en"); it != name.end()) return it->second;
            return id;
        }
    };

    struct ValidateOptions
    {
        bool allowBuiltinId{false};
        std::optional<SemVer> appVersion{};
    };

    struct ValidationResult
    {
        bool ok{false};
        std::optional<ThemeDefinition> definition;
        std::optional<ValidationError> error;
    };

    namespace detail
    {
        inline bool IsValidThemeId(std::string_view id) noexcept
        {
            if (id.empty() || id.size() > 48) return false;
            auto isLower = [](char c) noexcept { return c >= 'a' && c <= 'z'; };
            auto isAlnum = [](char c) noexcept { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); };
            if (!isLower(id[0])) return false;

            size_t i = 1;
            while (i < id.size() && isAlnum(id[i])) ++i;
            while (i < id.size())
            {
                if (id[i] != '-') return false;
                ++i;
                if (i >= id.size() || !isAlnum(id[i])) return false;
                while (i < id.size() && isAlnum(id[i])) ++i;
            }
            return true;
        }

        inline bool ContainsMarkup(std::string_view text) noexcept
        {
            return text.find('<') != std::string_view::npos
                || text.find('>') != std::string_view::npos;
        }

        inline bool IsBlankText(std::string_view text) noexcept
        {
            for (char c : text)
            {
                if (c != ' ' && c != '\t' && c != '\r' && c != '\n') return false;
            }
            return true;
        }

        inline bool ValidateFontSpec(
            JsonValue const& val,
            std::string const& basePath,
            FontSpec& out,
            ValidationError& err)
        {
            if (val.IsNull())
            {
                err = {basePath, "null_value", "Font specification must not be null"};
                return false;
            }
            if (!val.IsObject())
            {
                err = {basePath, "invalid_type", "Font specification must be an object"};
                return false;
            }
            auto const& obj = val.AsObject();
            for (auto const& [k, _] : obj)
            {
                if (k != "family" && k != "size" && k != "weight" && k != "tabular")
                {
                    err = {basePath + "." + k, "unknown_field", "Unknown font specification field"};
                    return false;
                }
            }

            // family
            auto itFamily = obj.find("family");
            if (itFamily == obj.end())
            {
                err = {basePath + ".family", "missing_field", "Missing font family"};
                return false;
            }
            if (itFamily->second.IsNull())
            {
                err = {basePath + ".family", "null_value", "Font family must not be null"};
                return false;
            }
            if (!itFamily->second.IsString())
            {
                err = {basePath + ".family", "invalid_type", "Font family must be a string"};
                return false;
            }
            auto fam = FontFamilyFromString(itFamily->second.AsString());
            if (!fam)
            {
                err = {basePath + ".family", "invalid_enum", "Font family must be system, serif, or mono"};
                return false;
            }

            // size
            auto itSize = obj.find("size");
            if (itSize == obj.end())
            {
                err = {basePath + ".size", "missing_field", "Missing font size"};
                return false;
            }
            if (itSize->second.IsNull())
            {
                err = {basePath + ".size", "null_value", "Font size must not be null"};
                return false;
            }
            if (!itSize->second.IsNumber())
            {
                err = {basePath + ".size", "invalid_type", "Font size must be a number"};
                return false;
            }
            double sz = itSize->second.AsNumber().value;
            if (!std::isfinite(sz) || sz < 12.0 || sz > 64.0)
            {
                err = {basePath + ".size", "out_of_range", "Font size must be within [12, 64]"};
                return false;
            }

            // weight
            auto itWeight = obj.find("weight");
            if (itWeight == obj.end())
            {
                err = {basePath + ".weight", "missing_field", "Missing font weight"};
                return false;
            }
            if (itWeight->second.IsNull())
            {
                err = {basePath + ".weight", "null_value", "Font weight must not be null"};
                return false;
            }
            if (!itWeight->second.IsNumber() || !itWeight->second.AsNumber().isIntegerToken)
            {
                err = {basePath + ".weight", "invalid_type", "Font weight must be an integer"};
                return false;
            }
            int64_t wt = itWeight->second.AsNumber().intValue;
            if (wt != 400 && wt != 500 && wt != 600 && wt != 700)
            {
                err = {basePath + ".weight", "out_of_range", "Font weight must be 400, 500, 600, or 700"};
                return false;
            }

            // tabular
            auto itTab = obj.find("tabular");
            if (itTab == obj.end())
            {
                err = {basePath + ".tabular", "missing_field", "Missing tabular flag"};
                return false;
            }
            if (itTab->second.IsNull())
            {
                err = {basePath + ".tabular", "null_value", "Font tabular flag must not be null"};
                return false;
            }
            if (!itTab->second.IsBool())
            {
                err = {basePath + ".tabular", "invalid_type", "Font tabular flag must be a boolean"};
                return false;
            }

            out = FontSpec{*fam, sz, static_cast<int>(wt), itTab->second.AsBool()};
            return true;
        }

        inline bool ValidateStyleOverride(
            JsonValue const& val,
            StyleGroup group,
            std::string const& basePath,
            StyleOverride& out,
            ValidationError& err)
        {
            if (val.IsNull())
            {
                err = {basePath, "null_value", "Style override must not be null"};
                return false;
            }
            if (!val.IsObject())
            {
                err = {basePath, "invalid_type", "Style override must be an object"};
                return false;
            }
            auto const& obj = val.AsObject();
            for (auto const& [k, _] : obj)
            {
                if (k != "slots" && k != "states")
                {
                    err = {basePath + "." + k, "unknown_field", "Only 'slots' and 'states' are allowed"};
                    return false;
                }
            }

            if (auto itSlots = obj.find("slots"); itSlots != obj.end())
            {
                std::string slotsPath = basePath + ".slots";
                if (itSlots->second.IsNull())
                {
                    err = {slotsPath, "null_value", "slots must not be null"};
                    return false;
                }
                if (!itSlots->second.IsObject())
                {
                    err = {slotsPath, "invalid_type", "slots must be an object"};
                    return false;
                }
                for (auto const& [slotName, refVal] : itSlots->second.AsObject())
                {
                    std::string p = slotsPath + "." + slotName;
                    auto slotOpt = SlotFromString(slotName);
                    if (!slotOpt)
                    {
                        err = {p, "unknown_slot", "Unknown slot name"};
                        return false;
                    }
                    if (!Registry::IsSlotOpen(group, *slotOpt))
                    {
                        err = {p, "disallowed_slot", "Slot is not open for this style group"};
                        return false;
                    }
                    if (refVal.IsNull())
                    {
                        err = {p, "null_value", "Slot value must not be null"};
                        return false;
                    }
                    if (!refVal.IsString())
                    {
                        err = {p, "invalid_type", "Slot value must be a token reference string"};
                        return false;
                    }
                    if (!Registry::IsAllowedTokenRef(refVal.AsString(), *slotOpt, std::nullopt))
                    {
                        err = {p, "invalid_token_ref", "Token reference is not allowed for this slot"};
                        return false;
                    }
                    out.slots.emplace(*slotOpt, refVal.AsString());
                }
            }

            if (auto itStates = obj.find("states"); itStates != obj.end())
            {
                std::string statesPath = basePath + ".states";
                if (itStates->second.IsNull())
                {
                    err = {statesPath, "null_value", "states must not be null"};
                    return false;
                }
                if (!itStates->second.IsObject())
                {
                    err = {statesPath, "invalid_type", "states must be an object"};
                    return false;
                }
                for (auto const& [stateName, stateVal] : itStates->second.AsObject())
                {
                    std::string sp = statesPath + "." + stateName;
                    auto stateOpt = ControlStateFromString(stateName);
                    if (!stateOpt)
                    {
                        err = {sp, "unknown_state", "Unknown control state"};
                        return false;
                    }
                    if (stateVal.IsNull())
                    {
                        err = {sp, "null_value", "State override must not be null"};
                        return false;
                    }
                    if (!stateVal.IsObject())
                    {
                        err = {sp, "invalid_type", "State override must be an object"};
                        return false;
                    }
                    auto const& stObj = stateVal.AsObject();
                    if (stObj.empty())
                    {
                        err = {sp, "empty_override", "State override must not be empty"};
                        return false;
                    }
                    std::map<Slot, std::string> slotMap;
                    for (auto const& [slotName, refVal] : stObj)
                    {
                        std::string p = sp + "." + slotName;
                        auto slotOpt = SlotFromString(slotName);
                        if (!slotOpt)
                        {
                            err = {p, "unknown_slot", "Unknown slot name"};
                            return false;
                        }
                        if (!Registry::IsStateMutableSlot(*slotOpt))
                        {
                            err = {p, "immutable_state_slot", "Slot cannot be modified by control state"};
                            return false;
                        }
                        if (!Registry::IsSlotOpen(group, *slotOpt))
                        {
                            err = {p, "disallowed_slot", "Slot is not open for this style group"};
                            return false;
                        }
                        if (refVal.IsNull())
                        {
                            err = {p, "null_value", "State slot value must not be null"};
                            return false;
                        }
                        if (!refVal.IsString())
                        {
                            err = {p, "invalid_type", "State slot value must be a token reference string"};
                            return false;
                        }
                        if (!Registry::IsAllowedTokenRef(refVal.AsString(), *slotOpt, *stateOpt))
                        {
                            err = {p, "invalid_token_ref", "Token reference is not allowed for this slot and state"};
                            return false;
                        }
                        slotMap.emplace(*slotOpt, refVal.AsString());
                    }
                    out.states.emplace(*stateOpt, std::move(slotMap));
                }
            }

            if (out.Empty())
            {
                err = {basePath, "empty_override", "Style override must declare non-empty slots or states"};
                return false;
            }
            return true;
        }

        inline bool ValidateColorMap(
            JsonValue const& val,
            std::string const& basePath,
            std::map<std::string, ColorValue, std::less<>>& out,
            ValidationError& err)
        {
            if (val.IsNull())
            {
                err = {basePath, "null_value", "Color token table must not be null"};
                return false;
            }
            if (!val.IsObject())
            {
                err = {basePath, "invalid_type", "Color token table must be an object"};
                return false;
            }
            for (auto const& [k, v] : val.AsObject())
            {
                std::string p = basePath + "." + k;
                if (!IsKnownModeColorKey(k))
                {
                    err = {p, "unknown_field", "Unknown color token key"};
                    return false;
                }
                if (v.IsNull())
                {
                    err = {p, "null_value", "Color value must not be null"};
                    return false;
                }
                if (!v.IsString())
                {
                    err = {p, "invalid_type", "Color value must be a hex string"};
                    return false;
                }
                auto parsed = ColorValue::ParseHex(v.AsString());
                if (!parsed)
                {
                    err = {p, "invalid_color", "Color must be #RRGGBB or #RRGGBBAA"};
                    return false;
                }
                if (parsed->IsBannedDesignBlue())
                {
                    err = {p, "banned_color", "Banned blue color is prohibited by design system"};
                    return false;
                }
                out.emplace(k, *parsed);
            }
            return true;
        }
    } // namespace detail

    inline ValidationResult ValidateThemeJson(std::string_view jsonText, ValidateOptions opts = {})
    {
        auto parsed = StrictJsonParser::Parse(jsonText);
        if (!parsed.ok)
        {
            return ValidationResult{false, std::nullopt, parsed.error};
        }
        if (!parsed.value.IsObject())
        {
            return ValidationResult{
                false, std::nullopt,
                ValidationError{"$", "invalid_type", "Theme manifest root must be a JSON object"}
            };
        }

        auto const& root = parsed.value.AsObject();
        for (auto const& [k, _] : root)
        {
            if (k != "schemaVersion" && k != "id" && k != "version" && k != "minAppVersion"
                && k != "name" && k != "base" && k != "tokens"
                && k != "recipes" && k != "components" && k != "previews")
            {
                return ValidationResult{
                    false, std::nullopt,
                    ValidationError{k, "unknown_field", "Unknown top-level manifest field"}
                };
            }
        }

        ThemeDefinition def{};

        // 1. schemaVersion
        {
            auto it = root.find("schemaVersion");
            if (it == root.end())
                return {false, std::nullopt, ValidationError{"schemaVersion", "missing_field", "Missing schemaVersion"}};
            if (it->second.IsNull())
                return {false, std::nullopt, ValidationError{"schemaVersion", "null_value", "schemaVersion must not be null"}};
            if (!it->second.IsNumber() || !it->second.AsNumber().isIntegerToken)
                return {false, std::nullopt, ValidationError{"schemaVersion", "invalid_type", "schemaVersion must be an integer"}};
            if (it->second.AsNumber().intValue != 1)
                return {false, std::nullopt, ValidationError{"schemaVersion", "unsupported_schema", "Only schemaVersion 1 is supported"}};
            def.schemaVersion = 1;
        }

        // 2. id
        {
            auto it = root.find("id");
            if (it == root.end())
                return {false, std::nullopt, ValidationError{"id", "missing_field", "Missing theme id"}};
            if (it->second.IsNull())
                return {false, std::nullopt, ValidationError{"id", "null_value", "Theme id must not be null"}};
            if (!it->second.IsString())
                return {false, std::nullopt, ValidationError{"id", "invalid_type", "Theme id must be a string"}};
            std::string const& idStr = it->second.AsString();
            if (!detail::IsValidThemeId(idStr))
                return {false, std::nullopt, ValidationError{"id", "invalid_id", "Theme id must match ^[a-z][a-z0-9]*(?:-[a-z0-9]+)*$ (1..48 chars)"}};
            if (idStr == "liquid-glass" && !opts.allowBuiltinId)
                return {false, std::nullopt, ValidationError{"id", "reserved_id", "liquid-glass is reserved for the built-in baseline"}};
            def.id = idStr;
        }

        // 3. version
        {
            auto it = root.find("version");
            if (it == root.end())
                return {false, std::nullopt, ValidationError{"version", "missing_field", "Missing version"}};
            if (it->second.IsNull())
                return {false, std::nullopt, ValidationError{"version", "null_value", "version must not be null"}};
            if (!it->second.IsString())
                return {false, std::nullopt, ValidationError{"version", "invalid_type", "version must be a string"}};
            auto v = SemVer::ParseStrict(it->second.AsString());
            if (!v)
                return {false, std::nullopt, ValidationError{"version", "invalid_version", "version must be strict major.minor.patch"}};
            def.version = *v;
        }

        // 4. minAppVersion
        {
            auto it = root.find("minAppVersion");
            if (it == root.end())
                return {false, std::nullopt, ValidationError{"minAppVersion", "missing_field", "Missing minAppVersion"}};
            if (it->second.IsNull())
                return {false, std::nullopt, ValidationError{"minAppVersion", "null_value", "minAppVersion must not be null"}};
            if (!it->second.IsString())
                return {false, std::nullopt, ValidationError{"minAppVersion", "invalid_type", "minAppVersion must be a string"}};
            auto mv = SemVer::ParseStrict(it->second.AsString());
            if (!mv)
                return {false, std::nullopt, ValidationError{"minAppVersion", "invalid_version", "minAppVersion must be strict major.minor.patch"}};
            if (opts.appVersion && (*mv > *opts.appVersion))
                return {false, std::nullopt, ValidationError{"minAppVersion", "incompatible_app_version", "Theme requires a newer app version"}};
            def.minAppVersion = *mv;
        }

        // 5. name
        {
            auto it = root.find("name");
            if (it == root.end())
                return {false, std::nullopt, ValidationError{"name", "missing_field", "Missing localized name object"}};
            if (it->second.IsNull())
                return {false, std::nullopt, ValidationError{"name", "null_value", "name must not be null"}};
            if (!it->second.IsObject())
                return {false, std::nullopt, ValidationError{"name", "invalid_type", "name must be a localized string map"}};
            auto const& nameObj = it->second.AsObject();
            if (nameObj.empty())
                return {false, std::nullopt, ValidationError{"name", "empty_object", "name must not be empty"}};

            for (auto const& [loc, val] : nameObj)
            {
                std::string p = "name." + loc;
                if (loc.empty() || detail::ContainsMarkup(loc))
                    return {false, std::nullopt, ValidationError{p, "invalid_locale", "Invalid locale key"}};
                if (val.IsNull())
                    return {false, std::nullopt, ValidationError{p, "null_value", "Localized name must not be null"}};
                if (!val.IsString())
                    return {false, std::nullopt, ValidationError{p, "invalid_type", "Localized name must be a string"}};
                std::string const& text = val.AsString();
                if (text.empty() || detail::IsBlankText(text))
                    return {false, std::nullopt, ValidationError{p, "empty_string", "Localized name must not be blank"}};
                if (detail::ContainsMarkup(text))
                    return {false, std::nullopt, ValidationError{p, "markup_not_allowed", "Localized name must not contain '<' or '>'"}};
                def.name.emplace(loc, text);
            }
            if (def.name.find("zh-CN") == def.name.end())
                return {false, std::nullopt, ValidationError{"name.zh-CN", "missing_locale", "name must include zh-CN"}};
            if (def.name.find("en") == def.name.end())
                return {false, std::nullopt, ValidationError{"name.en", "missing_locale", "name must include en"}};
        }

        // 6. base
        {
            auto it = root.find("base");
            bool isBuiltinBaseline = opts.allowBuiltinId && def.id == "liquid-glass";
            if (it == root.end())
            {
                if (!isBuiltinBaseline)
                    return {false, std::nullopt, ValidationError{"base", "missing_field", "Incremental theme must specify base"}};
                def.base = "liquid-glass";
            }
            else
            {
                if (it->second.IsNull())
                    return {false, std::nullopt, ValidationError{"base", "null_value", "base must not be null"}};
                if (!it->second.IsString())
                    return {false, std::nullopt, ValidationError{"base", "invalid_type", "base must be a string"}};
                if (it->second.AsString() != "liquid-glass")
                    return {false, std::nullopt, ValidationError{"base", "invalid_base", "v1 incremental themes must inherit from liquid-glass"}};
                def.base = it->second.AsString();
            }
        }

        // 7. tokens
        {
            auto it = root.find("tokens");
            if (it == root.end())
                return {false, std::nullopt, ValidationError{"tokens", "missing_field", "Missing tokens object"}};
            if (it->second.IsNull())
                return {false, std::nullopt, ValidationError{"tokens", "null_value", "tokens must not be null"}};
            if (!it->second.IsObject())
                return {false, std::nullopt, ValidationError{"tokens", "invalid_type", "tokens must be an object"}};

            auto const& tokObj = it->second.AsObject();
            for (auto const& [k, _] : tokObj)
            {
                if (k != "common" && k != "light" && k != "dark")
                    return {false, std::nullopt, ValidationError{"tokens." + k, "unknown_field", "Unknown tokens section"}};
            }

            // tokens.common
            auto itCommon = tokObj.find("common");
            if (itCommon == tokObj.end())
                return {false, std::nullopt, ValidationError{"tokens.common", "missing_field", "Missing tokens.common"}};
            if (itCommon->second.IsNull())
                return {false, std::nullopt, ValidationError{"tokens.common", "null_value", "tokens.common must not be null"}};
            if (!itCommon->second.IsObject())
                return {false, std::nullopt, ValidationError{"tokens.common", "invalid_type", "tokens.common must be an object"}};

            for (auto const& [k, v] : itCommon->second.AsObject())
            {
                std::string p = "tokens.common." + k;
                if (!IsKnownCommonTokenKey(k))
                    return {false, std::nullopt, ValidationError{p, "unknown_field", "Unknown common token key"}};
                if (v.IsNull())
                    return {false, std::nullopt, ValidationError{p, "null_value", "Token value must not be null"}};

                ValidationError subErr{};
                if (k == "type.title" || k == "type.section" || k == "type.body" || k == "type.caption" || k == "type.number")
                {
                    FontSpec spec{};
                    if (!detail::ValidateFontSpec(v, p, spec, subErr))
                        return {false, std::nullopt, subErr};
                    if (k == "type.title") def.commonTokens.typeTitle = spec;
                    else if (k == "type.section") def.commonTokens.typeSection = spec;
                    else if (k == "type.body") def.commonTokens.typeBody = spec;
                    else if (k == "type.caption") def.commonTokens.typeCaption = spec;
                    else def.commonTokens.typeNumber = spec;
                }
                else if (k == "space.inline" || k == "space.row" || k == "space.card" || k == "space.page" || k == "space.section")
                {
                    if (!v.IsNumber())
                        return {false, std::nullopt, ValidationError{p, "invalid_type", "Space token must be a number"}};
                    double dv = v.AsNumber().value;
                    if (!std::isfinite(dv) || dv < 0.0 || dv > 48.0)
                        return {false, std::nullopt, ValidationError{p, "out_of_range", "Space token must be within [0, 48]"}};
                    if (k == "space.inline") def.commonTokens.spaceInline = dv;
                    else if (k == "space.row") def.commonTokens.spaceRow = dv;
                    else if (k == "space.card") def.commonTokens.spaceCard = dv;
                    else if (k == "space.page") def.commonTokens.spacePage = dv;
                    else def.commonTokens.spaceSection = dv;
                }
                else if (k == "radius.card" || k == "radius.hero" || k == "radius.well")
                {
                    if (!v.IsNumber())
                        return {false, std::nullopt, ValidationError{p, "invalid_type", "Radius token must be a number"}};
                    double dv = v.AsNumber().value;
                    if (!std::isfinite(dv) || dv < 0.0 || dv > 40.0)
                        return {false, std::nullopt, ValidationError{p, "out_of_range", "Radius token must be within [0, 40]"}};
                    if (k == "radius.card") def.commonTokens.radiusCard = dv;
                    else if (k == "radius.hero") def.commonTokens.radiusHero = dv;
                    else def.commonTokens.radiusWell = dv;
                }
                else if (k == "stroke.thin")
                {
                    if (!v.IsNumber())
                        return {false, std::nullopt, ValidationError{p, "invalid_type", "stroke.thin must be a number"}};
                    double dv = v.AsNumber().value;
                    if (!std::isfinite(dv) || dv < 0.5 || dv > 2.0)
                        return {false, std::nullopt, ValidationError{p, "out_of_range", "stroke.thin must be within [0.5, 2]"}};
                    def.commonTokens.strokeThin = dv;
                }
                else if (k == "stroke.focus")
                {
                    if (!v.IsNumber())
                        return {false, std::nullopt, ValidationError{p, "invalid_type", "stroke.focus must be a number"}};
                    double dv = v.AsNumber().value;
                    if (!std::isfinite(dv) || dv < 1.0 || dv > 4.0)
                        return {false, std::nullopt, ValidationError{p, "out_of_range", "stroke.focus must be within [1, 4]"}};
                    def.commonTokens.strokeFocus = dv;
                }
                else if (k == "material.content")
                {
                    if (!v.IsString())
                        return {false, std::nullopt, ValidationError{p, "invalid_type", "material.content must be a string"}};
                    if (v.AsString() != "solid")
                        return {false, std::nullopt, ValidationError{p, "invalid_enum", "material.content must be 'solid'"}};
                    def.commonTokens.materialContent = MaterialKind::Solid;
                }
                else if (k == "material.floating")
                {
                    if (!v.IsString())
                        return {false, std::nullopt, ValidationError{p, "invalid_type", "material.floating must be a string"}};
                    if (v.AsString() == "glass") def.commonTokens.materialFloating = MaterialKind::Glass;
                    else if (v.AsString() == "solid") def.commonTokens.materialFloating = MaterialKind::Solid;
                    else return {false, std::nullopt, ValidationError{p, "invalid_enum", "material.floating must be 'glass' or 'solid'"}};
                }
                else if (k == "material.primary")
                {
                    if (!v.IsString())
                        return {false, std::nullopt, ValidationError{p, "invalid_type", "material.primary must be a string"}};
                    if (v.AsString() == "inkGlass") def.commonTokens.materialPrimary = MaterialKind::InkGlass;
                    else if (v.AsString() == "solid") def.commonTokens.materialPrimary = MaterialKind::Solid;
                    else return {false, std::nullopt, ValidationError{p, "invalid_enum", "material.primary must be 'inkGlass' or 'solid'"}};
                }
                else if (k == "motion.feedback" || k == "motion.transition")
                {
                    if (!v.IsNumber() || !v.AsNumber().isIntegerToken)
                        return {false, std::nullopt, ValidationError{p, "invalid_type", "Motion token must be an integer"}};
                    int64_t iv = v.AsNumber().intValue;
                    if (iv < 0 || iv > 400)
                        return {false, std::nullopt, ValidationError{p, "out_of_range", "Motion token must be within [0, 400]"}};
                    if (k == "motion.feedback") def.commonTokens.motionFeedback = static_cast<int>(iv);
                    else def.commonTokens.motionTransition = static_cast<int>(iv);
                }
                else if (k == "icon.family")
                {
                    if (!v.IsString())
                        return {false, std::nullopt, ValidationError{p, "invalid_type", "icon.family must be a string"}};
                    auto ic = IconFamilyFromString(v.AsString());
                    if (!ic)
                        return {false, std::nullopt, ValidationError{p, "invalid_enum", "icon.family must be 'outline' or 'filled'"}};
                    def.commonTokens.iconFamily = *ic;
                }
            }

            // tokens.light (validated unconditionally)
            auto itLight = tokObj.find("light");
            if (itLight == tokObj.end())
                return {false, std::nullopt, ValidationError{"tokens.light", "missing_field", "Missing tokens.light"}};
            {
                ValidationError err{};
                if (!detail::ValidateColorMap(itLight->second, "tokens.light", def.lightColors, err))
                    return {false, std::nullopt, err};
            }

            // tokens.dark (validated unconditionally)
            auto itDark = tokObj.find("dark");
            if (itDark == tokObj.end())
                return {false, std::nullopt, ValidationError{"tokens.dark", "missing_field", "Missing tokens.dark"}};
            {
                ValidationError err{};
                if (!detail::ValidateColorMap(itDark->second, "tokens.dark", def.darkColors, err))
                    return {false, std::nullopt, err};
            }
        }

        // 8. recipes (optional)
        if (auto it = root.find("recipes"); it != root.end())
        {
            if (it->second.IsNull())
                return {false, std::nullopt, ValidationError{"recipes", "null_value", "recipes must not be null"}};
            if (!it->second.IsObject())
                return {false, std::nullopt, ValidationError{"recipes", "invalid_type", "recipes must be an object"}};

            for (auto const& [groupName, ovVal] : it->second.AsObject())
            {
                std::string p = "recipes." + groupName;
                auto gOpt = StyleGroupFromString(groupName);
                if (!gOpt)
                    return {false, std::nullopt, ValidationError{p, "unknown_group", "Unknown style group"}};
                StyleOverride ov{};
                ValidationError err{};
                if (!detail::ValidateStyleOverride(ovVal, *gOpt, p, ov, err))
                    return {false, std::nullopt, err};
                def.recipes.emplace(*gOpt, std::move(ov));
            }
        }

        // 9. components (optional)
        if (auto it = root.find("components"); it != root.end())
        {
            if (it->second.IsNull())
                return {false, std::nullopt, ValidationError{"components", "null_value", "components must not be null"}};
            if (!it->second.IsObject())
                return {false, std::nullopt, ValidationError{"components", "invalid_type", "components must be an object"}};

            for (auto const& [compId, ovVal] : it->second.AsObject())
            {
                std::string p = "components." + compId;
                auto gOpt = Registry::GroupForComponent(compId);
                if (!gOpt)
                    return {false, std::nullopt, ValidationError{p, "unknown_component", "Unknown component ID"}};
                StyleOverride ov{};
                ValidationError err{};
                if (!detail::ValidateStyleOverride(ovVal, *gOpt, p, ov, err))
                    return {false, std::nullopt, err};
                def.components.emplace(compId, std::move(ov));
            }
        }

        // 10. previews (optional)
        if (auto it = root.find("previews"); it != root.end())
        {
            if (it->second.IsNull())
                return {false, std::nullopt, ValidationError{"previews", "null_value", "previews must not be null"}};
            if (!it->second.IsObject())
                return {false, std::nullopt, ValidationError{"previews", "invalid_type", "previews must be an object"}};

            for (auto const& [k, v] : it->second.AsObject())
            {
                std::string p = "previews." + k;
                if (k != "light" && k != "dark")
                    return {false, std::nullopt, ValidationError{p, "unknown_field", "Only 'light' and 'dark' preview entries are allowed"}};
                if (v.IsNull())
                    return {false, std::nullopt, ValidationError{p, "null_value", "Preview path must not be null"}};
                if (!v.IsString())
                    return {false, std::nullopt, ValidationError{p, "invalid_type", "Preview path must be a string"}};
                std::string const& rel = v.AsString();
                std::string_view expected = (k == "light") ? "assets/preview-light.png" : "assets/preview-dark.png";
                if (rel != expected)
                {
                    return {false, std::nullopt, ValidationError{
                        p, "invalid_preview_path",
                        "Preview path must be exact relative package path assets/preview-light.png or assets/preview-dark.png"
                    }};
                }
                if (k == "light") def.previews.light = rel;
                else def.previews.dark = rel;
            }
        }

        return ValidationResult{true, std::move(def), std::nullopt};
    }

    // =========================================================================
    // 6. Built-in Theme Definitions (liquid-glass & hybrid-neumorphism)
    // =========================================================================

    inline std::map<std::string, ColorValue, std::less<>> BuiltinLiquidGlassLightColors()
    {
        return {
            {"color.canvas",        ColorValue::FromRgba(0xF3, 0xF4, 0xF6, 0xFF)},
            {"color.ice",           ColorValue::FromRgba(0xE4, 0xEC, 0xF4, 0xFF)},
            {"color.silver",        ColorValue::FromRgba(0xF1, 0xEE, 0xEA, 0xFF)},
            {"color.mint",          ColorValue::FromRgba(0xE3, 0xF0, 0xEA, 0xFF)},
            {"color.surface",       ColorValue::FromRgba(0xFF, 0xFF, 0xFF, 0xE6)},
            {"color.tile",          ColorValue::FromRgba(0xF4, 0xF4, 0xF6, 0xFF)},
            {"color.hover",         ColorValue::FromRgba(0xEC, 0xEE, 0xF2, 0xFF)},
            {"color.ink",           ColorValue::FromRgba(0x11, 0x11, 0x14, 0xFF)},
            {"color.secondary",     ColorValue::FromRgba(0x63, 0x63, 0x6A, 0xFF)},
            {"color.muted",         ColorValue::FromRgba(0x9C, 0x9C, 0xA3, 0xFF)},
            {"color.selected",      ColorValue::FromRgba(0x11, 0x11, 0x14, 0xEB)},
            {"color.onSelected",    ColorValue::FromRgba(0xFF, 0xFF, 0xFF, 0xFF)},
            {"color.focus",         ColorValue::FromRgba(0x11, 0x11, 0x14, 0xFF)},
            {"color.line",          ColorValue::FromRgba(0x11, 0x11, 0x14, 0x12)},
            {"color.rim",           ColorValue::FromRgba(0xFF, 0xFF, 0xFF, 0xE6)},
            {"color.shadow",        ColorValue::FromRgba(0x00, 0x00, 0x00, 0x0D)},
            {"color.positive",      ColorValue::FromRgba(0x1A, 0x9E, 0x6F, 0xFF)},
            {"color.warning",       ColorValue::FromRgba(0xD9, 0x77, 0x06, 0xFF)},
            {"color.error",         ColorValue::FromRgba(0xD9, 0x48, 0x0F, 0xFF)},
            {"color.positiveText",  ColorValue::FromRgba(0x0E, 0x6F, 0x4E, 0xFF)},
            {"color.warningText",   ColorValue::FromRgba(0x9A, 0x52, 0x00, 0xFF)},
            {"color.errorText",     ColorValue::FromRgba(0xB3, 0x36, 0x06, 0xFF)},
            {"color.glassFallback", ColorValue::FromRgba(0xFF, 0xFF, 0xFF, 0xC2)}
        };
    }

    inline std::map<std::string, ColorValue, std::less<>> BuiltinLiquidGlassDarkColors()
    {
        return {
            {"color.canvas",        ColorValue::FromRgba(0x11, 0x12, 0x15, 0xFF)},
            {"color.ice",           ColorValue::FromRgba(0x17, 0x20, 0x2B, 0xFF)},
            {"color.silver",        ColorValue::FromRgba(0x1B, 0x19, 0x17, 0xFF)},
            {"color.mint",          ColorValue::FromRgba(0x12, 0x1F, 0x1B, 0xFF)},
            {"color.surface",       ColorValue::FromRgba(0x1C, 0x1D, 0x22, 0xEB)},
            {"color.tile",          ColorValue::FromRgba(0x26, 0x28, 0x2F, 0xFF)},
            {"color.hover",         ColorValue::FromRgba(0x2E, 0x30, 0x39, 0xFF)},
            {"color.ink",           ColorValue::FromRgba(0xF4, 0xF4, 0xF7, 0xFF)},
            {"color.secondary",     ColorValue::FromRgba(0x9C, 0x9C, 0xA5, 0xFF)},
            {"color.muted",         ColorValue::FromRgba(0x6E, 0x6E, 0x76, 0xFF)},
            {"color.selected",      ColorValue::FromRgba(0xF4, 0xF4, 0xF7, 0xF2)},
            {"color.onSelected",    ColorValue::FromRgba(0x11, 0x11, 0x14, 0xFF)},
            {"color.focus",         ColorValue::FromRgba(0xF4, 0xF4, 0xF7, 0xFF)},
            {"color.line",          ColorValue::FromRgba(0xFF, 0xFF, 0xFF, 0x14)},
            {"color.rim",           ColorValue::FromRgba(0xFF, 0xFF, 0xFF, 0x29)},
            {"color.shadow",        ColorValue::FromRgba(0x00, 0x00, 0x00, 0x5C)},
            {"color.positive",      ColorValue::FromRgba(0x2C, 0xC2, 0x8B, 0xFF)},
            {"color.warning",       ColorValue::FromRgba(0xF5, 0x9E, 0x0B, 0xFF)},
            {"color.error",         ColorValue::FromRgba(0xF2, 0x65, 0x38, 0xFF)},
            {"color.positiveText",  ColorValue::FromRgba(0x2C, 0xC2, 0x8B, 0xFF)},
            {"color.warningText",   ColorValue::FromRgba(0xFB, 0xBF, 0x24, 0xFF)},
            {"color.errorText",     ColorValue::FromRgba(0xFF, 0x7A, 0x52, 0xFF)},
            {"color.glassFallback", ColorValue::FromRgba(0x23, 0x25, 0x2C, 0xD6)}
        };
    }

    inline ThemeDefinition BuiltinLiquidGlassDefinition()
    {
        ThemeDefinition def{};
        def.schemaVersion = 1;
        def.id = "liquid-glass";
        def.version = SemVer{1, 0, 0};
        def.minAppVersion = SemVer{2, 8, 0};
        def.name = {{"zh-CN", "液态玻璃"}, {"en", "Liquid Glass"}};
        def.base = "liquid-glass";

        def.commonTokens.typeTitle   = FontSpec{FontFamily::System, 32.0, 700, false};
        def.commonTokens.typeSection = FontSpec{FontFamily::System, 20.0, 600, false};
        def.commonTokens.typeBody    = FontSpec{FontFamily::System, 15.0, 400, false};
        def.commonTokens.typeCaption = FontSpec{FontFamily::System, 12.0, 500, false};
        def.commonTokens.typeNumber  = FontSpec{FontFamily::System, 26.0, 600, true};

        def.commonTokens.spaceInline  = 8.0;
        def.commonTokens.spaceRow     = 12.0;
        def.commonTokens.spaceCard    = 14.0;
        def.commonTokens.spacePage    = 16.0;
        def.commonTokens.spaceSection = 28.0;

        def.commonTokens.radiusCard = 26.0;
        def.commonTokens.radiusHero = 28.0;
        def.commonTokens.radiusWell = 9.0;

        def.commonTokens.strokeThin  = 0.5;
        def.commonTokens.strokeFocus = 2.0;

        def.commonTokens.materialContent  = MaterialKind::Solid;
        def.commonTokens.materialFloating = MaterialKind::Glass;
        def.commonTokens.materialPrimary  = MaterialKind::InkGlass;

        def.commonTokens.motionFeedback   = 100;
        def.commonTokens.motionTransition = 200;

        def.commonTokens.iconFamily = IconFamily::Outline;

        def.lightColors = BuiltinLiquidGlassLightColors();
        def.darkColors = BuiltinLiquidGlassDarkColors();
        return def;
    }

    inline ThemeDefinition BuiltinHybridNeumorphismDefinition()
    {
        ThemeDefinition def{};
        def.schemaVersion = 1;
        def.id = "hybrid-neumorphism";
        def.version = SemVer{1, 0, 0};
        def.minAppVersion = SemVer{2, 8, 0};
        def.name = {{"zh-CN", "混合新拟态"}, {"en", "Hybrid Neumorphism"}};
        def.base = "liquid-glass";

        def.commonTokens.spaceCard        = 18.0;
        def.commonTokens.radiusCard       = 18.0;
        def.commonTokens.radiusHero       = 22.0;
        def.commonTokens.radiusWell       = 10.0;
        def.commonTokens.strokeThin       = 1.0;
        def.commonTokens.strokeFocus      = 2.0;
        def.commonTokens.materialContent  = MaterialKind::Solid;
        def.commonTokens.materialFloating = MaterialKind::Solid;
        def.commonTokens.materialPrimary  = MaterialKind::Solid;
        def.commonTokens.motionFeedback   = 120;
        def.commonTokens.motionTransition = 180;

        // Opaque monochrome content surfaces aligned 100% with themes/hybrid-neumorphism/theme.json.
        def.lightColors = {
            {"color.canvas",        ColorValue::FromRgba(0xED, 0xF1, 0xF6, 0xFF)},
            {"color.ice",           ColorValue::FromRgba(0xE9, 0xEE, 0xF4, 0xFF)},
            {"color.silver",        ColorValue::FromRgba(0xF0, 0xEF, 0xEA, 0xFF)},
            {"color.mint",          ColorValue::FromRgba(0xE5, 0xEF, 0xEA, 0xFF)},
            {"color.surface",       ColorValue::FromRgba(0xF7, 0xF9, 0xFC, 0xFF)},
            {"color.tile",          ColorValue::FromRgba(0xE1, 0xE6, 0xED, 0xFF)},
            {"color.hover",         ColorValue::FromRgba(0xE6, 0xEC, 0xF3, 0xFF)},
            {"color.ink",           ColorValue::FromRgba(0x27, 0x33, 0x45, 0xFF)},
            {"color.secondary",     ColorValue::FromRgba(0x50, 0x5F, 0x74, 0xFF)},
            {"color.muted",         ColorValue::FromRgba(0x60, 0x70, 0x85, 0xFF)},
            {"color.selected",      ColorValue::FromRgba(0x27, 0x33, 0x45, 0xFF)},
            {"color.onSelected",    ColorValue::FromRgba(0xFF, 0xFF, 0xFF, 0xFF)},
            {"color.focus",         ColorValue::FromRgba(0x27, 0x33, 0x45, 0xFF)},
            {"color.line",          ColorValue::FromRgba(0x3F, 0x52, 0x64, 0x24)},
            {"color.rim",           ColorValue::FromRgba(0xFF, 0xFF, 0xFF, 0xF0)},
            {"color.shadow",        ColorValue::FromRgba(0x6E, 0x7F, 0x99, 0x52)},
            {"color.glassFallback", ColorValue::FromRgba(0xED, 0xF1, 0xF6, 0xFF)}
        };
        def.darkColors = {
            {"color.canvas",        ColorValue::FromRgba(0x25, 0x29, 0x31, 0xFF)},
            {"color.ice",           ColorValue::FromRgba(0x22, 0x27, 0x31, 0xFF)},
            {"color.silver",        ColorValue::FromRgba(0x28, 0x2A, 0x2E, 0xFF)},
            {"color.mint",          ColorValue::FromRgba(0x21, 0x2B, 0x28, 0xFF)},
            {"color.surface",       ColorValue::FromRgba(0x2D, 0x32, 0x3A, 0xFF)},
            {"color.tile",          ColorValue::FromRgba(0x20, 0x24, 0x2B, 0xFF)},
            {"color.hover",         ColorValue::FromRgba(0x34, 0x3A, 0x44, 0xFF)},
            {"color.ink",           ColorValue::FromRgba(0xF1, 0xF4, 0xF7, 0xFF)},
            {"color.secondary",     ColorValue::FromRgba(0xB9, 0xC3, 0xD1, 0xFF)},
            {"color.muted",         ColorValue::FromRgba(0x94, 0xA0, 0xB0, 0xFF)},
            {"color.selected",      ColorValue::FromRgba(0xF1, 0xF4, 0xF7, 0xFF)},
            {"color.onSelected",    ColorValue::FromRgba(0x18, 0x19, 0x1D, 0xFF)},
            {"color.focus",         ColorValue::FromRgba(0xF1, 0xF4, 0xF7, 0xFF)},
            {"color.line",          ColorValue::FromRgba(0xD7, 0xE4, 0xFF, 0x1F)},
            {"color.rim",           ColorValue::FromRgba(0x4A, 0x51, 0x5E, 0xE0)},
            {"color.shadow",        ColorValue::FromRgba(0x0C, 0x0E, 0x12, 0xB8)},
            {"color.glassFallback", ColorValue::FromRgba(0x25, 0x29, 0x31, 0xFF)}
        };

        StyleOverride surfaceOv{};
        surfaceOv.slots.emplace(Slot::Fill, "$color.surface");
        surfaceOv.slots.emplace(Slot::Line, "$color.line");
        surfaceOv.slots.emplace(Slot::Gap, "$space.card");
        surfaceOv.slots.emplace(Slot::Radius, "$radius.card");
        def.recipes.emplace(StyleGroup::Surface, std::move(surfaceOv));

        StyleOverride actionOv{};
        actionOv.slots.emplace(Slot::Fill, "$color.canvas");
        actionOv.slots.emplace(Slot::Line, "$color.rim");
        actionOv.slots.emplace(Slot::Material, "$material.floating");
        actionOv.states[ControlState::Hover].emplace(Slot::Fill, "$color.hover");
        actionOv.states[ControlState::Pressed].emplace(Slot::Fill, "$color.tile");
        def.recipes.emplace(StyleGroup::Action, std::move(actionOv));

        StyleOverride choiceOv{};
        choiceOv.slots.emplace(Slot::Fill, "$color.canvas");
        choiceOv.slots.emplace(Slot::Line, "$color.line");
        choiceOv.slots.emplace(Slot::Gap, "$space.inline");
        choiceOv.states[ControlState::Hover].emplace(Slot::Fill, "$color.hover");
        choiceOv.states[ControlState::Selected].emplace(Slot::Fill, "$color.selected");
        choiceOv.states[ControlState::Selected].emplace(Slot::Text, "$color.onSelected");
        def.recipes.emplace(StyleGroup::Choice, std::move(choiceOv));

        StyleOverride toggleOv{};
        toggleOv.slots.emplace(Slot::Track, "$color.tile");
        toggleOv.slots.emplace(Slot::Indicator, "$color.ink");
        toggleOv.slots.emplace(Slot::Line, "$color.rim");
        toggleOv.states[ControlState::Hover].emplace(Slot::Track, "$color.hover");
        def.recipes.emplace(StyleGroup::Toggle, std::move(toggleOv));

        StyleOverride rangeOv{};
        rangeOv.slots.emplace(Slot::Track, "$color.tile");
        rangeOv.slots.emplace(Slot::Indicator, "$color.ink");
        rangeOv.slots.emplace(Slot::Line, "$color.rim");
        def.recipes.emplace(StyleGroup::Range, std::move(rangeOv));

        StyleOverride progressOv{};
        progressOv.slots.emplace(Slot::Track, "$color.tile");
        progressOv.slots.emplace(Slot::Indicator, "$color.ink");
        def.recipes.emplace(StyleGroup::Progress, std::move(progressOv));

        StyleOverride chromeOv{};
        chromeOv.slots.emplace(Slot::Fill, "$color.canvas");
        chromeOv.slots.emplace(Slot::Line, "$color.line");
        chromeOv.slots.emplace(Slot::Material, "$material.floating");
        def.recipes.emplace(StyleGroup::Chrome, std::move(chromeOv));

        StyleOverride overlayOv{};
        overlayOv.slots.emplace(Slot::Fill, "$color.surface");
        overlayOv.slots.emplace(Slot::Material, "$material.floating");
        def.recipes.emplace(StyleGroup::Overlay, std::move(overlayOv));

        return def;
    }

    // =========================================================================
    // 7. Three-Layer Resolver & ThemeSnapshot
    // =========================================================================

    inline constexpr double ConcentricRadius(double outer, double inset) noexcept
    {
        return (std::max)(0.0, outer - inset);
    }

    struct Environment
    {
        ResolvedMode systemMode{ResolvedMode::Light};
        bool highContrast{false};
        bool reduceTransparency{false};
        bool reduceMotion{false};
        bool supportsGlass{true};
        double fontScale{1.0};

        constexpr bool operator==(Environment const&) const noexcept = default;
    };

    struct ResolvedTokens
    {
        std::map<std::string, ColorValue, std::less<>> colors;

        FontSpec typeTitle{FontFamily::System, 32.0, 700, false};
        FontSpec typeSection{FontFamily::System, 20.0, 600, false};
        FontSpec typeBody{FontFamily::System, 15.0, 400, false};
        FontSpec typeCaption{FontFamily::System, 12.0, 500, false};
        FontSpec typeNumber{FontFamily::System, 26.0, 600, true};

        double spaceInline{8.0};
        double spaceRow{12.0};
        double spaceCard{14.0};
        double spacePage{16.0};
        double spaceSection{28.0};

        double radiusCard{26.0};
        double radiusHero{28.0};
        double radiusWell{9.0};

        double strokeThin{0.5};
        double strokeFocus{2.0};

        MaterialKind materialContent{MaterialKind::Solid};
        MaterialKind materialFloating{MaterialKind::Glass};
        MaterialKind materialPrimary{MaterialKind::InkGlass};

        // Effective motion values (0 under reduceMotion).
        int motionFeedback{100};
        int motionTransition{200};
        // Saved theme values preserved regardless of reduceMotion.
        int savedMotionFeedback{100};
        int savedMotionTransition{200};

        IconFamily iconFamily{IconFamily::Outline};

        bool operator==(ResolvedTokens const&) const = default;

        ColorValue Color(std::string_view key) const noexcept
        {
            if (auto it = colors.find(key); it != colors.end()) return it->second;
            return ColorValue{};
        }

        std::optional<FontSpec> Font(std::string_view key) const noexcept
        {
            if (key == "type.title")   return typeTitle;
            if (key == "type.section") return typeSection;
            if (key == "type.body")    return typeBody;
            if (key == "type.caption") return typeCaption;
            if (key == "type.number")  return typeNumber;
            return std::nullopt;
        }

        std::optional<double> Space(std::string_view key) const noexcept
        {
            if (key == "space.inline")  return spaceInline;
            if (key == "space.row")     return spaceRow;
            if (key == "space.card")    return spaceCard;
            if (key == "space.page")    return spacePage;
            if (key == "space.section") return spaceSection;
            return std::nullopt;
        }

        std::optional<double> Radius(std::string_view key) const noexcept
        {
            if (key == "radius.card") return radiusCard;
            if (key == "radius.hero") return radiusHero;
            if (key == "radius.well") return radiusWell;
            return std::nullopt;
        }

        std::optional<double> Stroke(std::string_view key) const noexcept
        {
            if (key == "stroke.thin")  return strokeThin;
            if (key == "stroke.focus") return strokeFocus;
            return std::nullopt;
        }

        std::optional<MaterialKind> Material(std::string_view key) const noexcept
        {
            if (key == "material.content")  return materialContent;
            if (key == "material.floating") return materialFloating;
            if (key == "material.primary")  return materialPrimary;
            return std::nullopt;
        }

        std::optional<int> Motion(std::string_view key) const noexcept
        {
            if (key == "motion.feedback")   return motionFeedback;
            if (key == "motion.transition") return motionTransition;
            return std::nullopt;
        }
    };

    struct ResolvedComponentSlots
    {
        std::string componentId;
        StyleGroup group{StyleGroup::Surface};
        StateMask effectiveStates{0};
        uint32_t openSlotMask{0};

        ColorValue fill{};
        ColorValue text{};
        ColorValue detail{};
        ColorValue line{};
        ColorValue track{};
        ColorValue indicator{};
        ColorValue mark{};
        FontSpec labelFont{};
        FontSpec valueFont{};
        double gap{8.0};
        double radius{26.0};
        double stroke{0.5};
        MaterialKind material{MaterialKind::Solid};
        IconFamily icons{IconFamily::Outline};
        int duration{100};

        constexpr bool IsSlotOpen(Slot s) const noexcept
        {
            return (openSlotMask & SlotBit(s)) != 0u;
        }

        bool operator==(ResolvedComponentSlots const&) const = default;
    };

    struct ThemeSnapshot
    {
        std::string themeId;
        SemVer version{1, 0, 0};
        AppearanceMode requestedAppearance{AppearanceMode::System};
        ResolvedMode effectiveMode{ResolvedMode::Light};
        Environment environment{};
        uint64_t sequence{0};
        bool isMinimalFallback{false};

        ResolvedTokens tokens{};
        std::map<StyleGroup, StyleOverride> recipes;
        std::map<std::string, StyleOverride, std::less<>> components;

        bool operator==(ThemeSnapshot const&) const = default;

        ResolvedComponentSlots ResolveComponent(std::string_view componentId, StateMask activeStates = 0) const
        {
            StyleGroup group = Registry::GroupForComponent(componentId).value_or(StyleGroup::Surface);
            uint32_t openMask = Registry::OpenSlotMask(group);
            StateMask effStates = EffectiveStateMask(activeStates);

            // Base slot token references (THEME.md 5.1 defaults).
            std::array<std::string_view, kSlotCount> refs = {
                "$color.surface",    // Fill
                "$color.ink",        // Text
                "$color.secondary",  // Detail
                "$color.line",       // Line
                "$color.tile",       // Track
                "$color.ink",        // Indicator
                "$color.ink",        // Mark
                "$type.body",        // LabelFont
                "$type.number",      // ValueFont
                "$space.inline",     // Gap
                "$radius.card",      // Radius
                "$stroke.thin",      // Stroke
                "$material.content", // Material
                "$icon.family",      // Icons
                "$motion.feedback"   // Duration
            };

            // Built-in group static defaults (THEME.md 5.2).
            if (group == StyleGroup::Surface)
            {
                refs[static_cast<size_t>(Slot::Gap)] = "$space.card";
            }
            else if (group == StyleGroup::Chrome || group == StyleGroup::Overlay)
            {
                refs[static_cast<size_t>(Slot::Material)] = "$material.floating";
            }

            auto applySlotMap = [&](std::map<Slot, std::string> const& m) {
                for (auto const& [slot, ref] : m)
                {
                    if ((openMask & SlotBit(slot)) != 0u)
                    {
                        refs[static_cast<size_t>(slot)] = ref;
                    }
                }
            };

            // Merge theme recipe base slots, then theme component base slots.
            StyleOverride const* recipeOv = nullptr;
            if (auto it = recipes.find(group); it != recipes.end())
            {
                recipeOv = &it->second;
                applySlotMap(recipeOv->slots);
            }
            StyleOverride const* compOv = nullptr;
            if (auto it = components.find(componentId); it != components.end())
            {
                compOv = &it->second;
                applySlotMap(compOv->slots);
            }

            // Merge active states in ascending priority order:
            // Hover -> Pressed -> Dragging -> Selected -> Busy -> Warning -> Error -> Disabled.
            // For each active state: built-in state -> theme recipe state -> theme component state.
            auto setIfOpen = [&](Slot slot, std::string_view ref) {
                if ((openMask & SlotBit(slot)) != 0u && Registry::IsStateMutableSlot(slot))
                {
                    refs[static_cast<size_t>(slot)] = ref;
                }
            };

            for (ControlState st : kStatePriorityOrder)
            {
                if (!HasState(effStates, st)) continue;

                // Built-in state defaults (THEME.md 5.1).
                switch (st)
                {
                case ControlState::Hover:
                    if (group == StyleGroup::Action || group == StyleGroup::Choice)
                    {
                        setIfOpen(Slot::Fill, "$color.hover");
                    }
                    break;
                case ControlState::Pressed:
                case ControlState::Dragging:
                case ControlState::Busy:
                    break;
                case ControlState::Selected:
                    if (group == StyleGroup::Action || group == StyleGroup::Choice)
                    {
                        setIfOpen(Slot::Fill, "$color.selected");
                        setIfOpen(Slot::Text, "$color.onSelected");
                    }
                    break;
                case ControlState::Warning:
                    setIfOpen(Slot::Text, "$color.warningText");
                    setIfOpen(Slot::Detail, "$color.warningText");
                    setIfOpen(Slot::Indicator, "$color.warning");
                    setIfOpen(Slot::Mark, "$color.warning");
                    break;
                case ControlState::Error:
                    setIfOpen(Slot::Text, "$color.errorText");
                    setIfOpen(Slot::Detail, "$color.errorText");
                    setIfOpen(Slot::Indicator, "$color.error");
                    setIfOpen(Slot::Mark, "$color.error");
                    break;
                case ControlState::Disabled:
                    // Disabled masks interactive states (Hover/Pressed/Dragging) above and
                    // preserves base static colors unless explicitly overridden by the theme
                    // (100% parity with Swift UIThemeResolver.swift & expected-snapshots.json).
                    break;
                }

                if (recipeOv)
                {
                    if (auto sit = recipeOv->states.find(st); sit != recipeOv->states.end())
                    {
                        applySlotMap(sit->second);
                    }
                }
                if (compOv)
                {
                    if (auto sit = compOv->states.find(st); sit != compOv->states.end())
                    {
                        applySlotMap(sit->second);
                    }
                }
            }

            // Materialize final slot values from resolved tokens.
            auto stripDollar = [](std::string_view ref) noexcept -> std::string_view {
                return (!ref.empty() && ref[0] == '$') ? ref.substr(1) : ref;
            };

            ResolvedComponentSlots out{};
            out.componentId = std::string(componentId);
            out.group = group;
            out.effectiveStates = effStates;
            out.openSlotMask = openMask;

            out.fill      = tokens.Color(stripDollar(refs[static_cast<size_t>(Slot::Fill)]));
            out.text      = tokens.Color(stripDollar(refs[static_cast<size_t>(Slot::Text)]));
            out.detail    = tokens.Color(stripDollar(refs[static_cast<size_t>(Slot::Detail)]));
            out.line      = tokens.Color(stripDollar(refs[static_cast<size_t>(Slot::Line)]));
            out.track     = tokens.Color(stripDollar(refs[static_cast<size_t>(Slot::Track)]));
            out.indicator = tokens.Color(stripDollar(refs[static_cast<size_t>(Slot::Indicator)]));
            out.mark      = tokens.Color(stripDollar(refs[static_cast<size_t>(Slot::Mark)]));
            out.labelFont = tokens.Font(stripDollar(refs[static_cast<size_t>(Slot::LabelFont)])).value_or(tokens.typeBody);
            out.valueFont = tokens.Font(stripDollar(refs[static_cast<size_t>(Slot::ValueFont)])).value_or(tokens.typeNumber);
            out.gap       = tokens.Space(stripDollar(refs[static_cast<size_t>(Slot::Gap)])).value_or(tokens.spaceInline);
            out.radius    = tokens.Radius(stripDollar(refs[static_cast<size_t>(Slot::Radius)])).value_or(tokens.radiusCard);
            out.stroke    = tokens.Stroke(stripDollar(refs[static_cast<size_t>(Slot::Stroke)])).value_or(tokens.strokeThin);
            out.material  = tokens.Material(stripDollar(refs[static_cast<size_t>(Slot::Material)])).value_or(tokens.materialContent);
            out.icons     = tokens.iconFamily;
            out.duration  = tokens.Motion(stripDollar(refs[static_cast<size_t>(Slot::Duration)])).value_or(tokens.motionFeedback);
            return out;
        }
    };

    namespace detail
    {
        inline void ApplyAccessibilityAndPlatformDegradation(ResolvedTokens& tok, Environment const& env) noexcept
        {
            tok.savedMotionFeedback = tok.motionFeedback;
            tok.savedMotionTransition = tok.motionTransition;

            if (env.reduceMotion)
            {
                tok.motionFeedback = 0;
                tok.motionTransition = 0;
            }

            if (env.reduceTransparency || !env.supportsGlass)
            {
                if (tok.materialFloating == MaterialKind::Glass)
                {
                    tok.materialFloating = MaterialKind::Solid;
                }
                if (tok.materialPrimary == MaterialKind::InkGlass)
                {
                    tok.materialPrimary = MaterialKind::Solid;
                }
            }

            if (env.reduceTransparency)
            {
                if (auto it = tok.colors.find("color.glassFallback"); it != tok.colors.end())
                {
                    it->second = it->second.WithAlpha(0xFF);
                }
            }

            if (env.highContrast)
            {
                if (auto it = tok.colors.find("color.line"); it != tok.colors.end())
                {
                    it->second = it->second.WithMinAlpha(0x59);
                }
                if (auto it = tok.colors.find("color.surface"); it != tok.colors.end())
                {
                    it->second = it->second.WithMinAlpha(0xF5);
                }
                tok.strokeThin = (std::max)(tok.strokeThin, 1.0);
                tok.strokeFocus = (std::max)(tok.strokeFocus, 2.5);
                tok.materialFloating = MaterialKind::Solid;
                tok.materialPrimary = MaterialKind::Solid;
            }
        }
    } // namespace detail

    inline ResolvedMode ResolveEffectiveMode(AppearanceMode appearance, Environment const& env) noexcept
    {
        switch (appearance)
        {
        case AppearanceMode::System: return env.systemMode;
        case AppearanceMode::Light:  return ResolvedMode::Light;
        case AppearanceMode::Dark:   return ResolvedMode::Dark;
        }
        return env.systemMode;
    }

    inline ThemeSnapshot Resolve(
        ThemeDefinition const& def,
        AppearanceMode appearance,
        Environment const& env,
        uint64_t sequence = 0)
    {
        ResolvedMode mode = ResolveEffectiveMode(appearance, env);

        ThemeSnapshot snap{};
        snap.themeId = def.id;
        snap.version = def.version;
        snap.requestedAppearance = appearance;
        snap.effectiveMode = mode;
        snap.environment = env;
        snap.sequence = sequence;
        snap.isMinimalFallback = false;

        // Layer 1: Built-in liquid-glass baseline defaults.
        ResolvedTokens tok{};
        tok.colors = (mode == ResolvedMode::Light)
            ? BuiltinLiquidGlassLightColors()
            : BuiltinLiquidGlassDarkColors();

        // Layer 2: Overlay theme common tokens (std::optional preserves valid 0 values).
        auto const& c = def.commonTokens;
        if (c.typeTitle)        tok.typeTitle        = *c.typeTitle;
        if (c.typeSection)      tok.typeSection      = *c.typeSection;
        if (c.typeBody)         tok.typeBody         = *c.typeBody;
        if (c.typeCaption)      tok.typeCaption      = *c.typeCaption;
        if (c.typeNumber)       tok.typeNumber       = *c.typeNumber;
        if (c.spaceInline)      tok.spaceInline      = *c.spaceInline;
        if (c.spaceRow)         tok.spaceRow         = *c.spaceRow;
        if (c.spaceCard)        tok.spaceCard        = *c.spaceCard;
        if (c.spacePage)        tok.spacePage        = *c.spacePage;
        if (c.spaceSection)     tok.spaceSection     = *c.spaceSection;
        if (c.radiusCard)       tok.radiusCard       = *c.radiusCard;
        if (c.radiusHero)       tok.radiusHero       = *c.radiusHero;
        if (c.radiusWell)       tok.radiusWell       = *c.radiusWell;
        if (c.strokeThin)       tok.strokeThin       = *c.strokeThin;
        if (c.strokeFocus)      tok.strokeFocus      = *c.strokeFocus;
        if (c.materialContent)  tok.materialContent  = *c.materialContent;
        if (c.materialFloating) tok.materialFloating = *c.materialFloating;
        if (c.materialPrimary)  tok.materialPrimary  = *c.materialPrimary;
        if (c.motionFeedback)   tok.motionFeedback   = *c.motionFeedback;
        if (c.motionTransition) tok.motionTransition = *c.motionTransition;
        if (c.iconFamily)       tok.iconFamily       = *c.iconFamily;

        // Layer 2b: Overlay active mode color overrides.
        auto const& modeColors = (mode == ResolvedMode::Light) ? def.lightColors : def.darkColors;
        for (auto const& [k, v] : modeColors)
        {
            tok.colors[k] = v;
        }

        // Layer 4: Accessibility & platform capability clamping.
        detail::ApplyAccessibilityAndPlatformDegradation(tok, env);

        snap.tokens = std::move(tok);
        snap.recipes = def.recipes;
        snap.components = def.components;
        return snap;
    }

    // Compiled-in emergency monochrome fallback: zero JSON parsing, zero filesystem I/O.
    inline ThemeSnapshot MinimalMonochromeSnapshot(Environment const& env, uint64_t sequence = 0)
    {
        ThemeSnapshot snap{};
        snap.themeId = "minimal-monochrome";
        snap.version = SemVer{1, 0, 0};
        snap.requestedAppearance = AppearanceMode::System;
        snap.effectiveMode = env.systemMode;
        snap.environment = env;
        snap.sequence = sequence;
        snap.isMinimalFallback = true;

        ResolvedTokens tok{};
        tok.colors = (env.systemMode == ResolvedMode::Light)
            ? BuiltinLiquidGlassLightColors()
            : BuiltinLiquidGlassDarkColors();

        // Force solid opaque materials and crisp monochrome fallback.
        tok.materialContent = MaterialKind::Solid;
        tok.materialFloating = MaterialKind::Solid;
        tok.materialPrimary = MaterialKind::Solid;
        tok.strokeThin = 1.0;
        tok.strokeFocus = 2.0;
        if (auto it = tok.colors.find("color.surface"); it != tok.colors.end())
            it->second = it->second.WithAlpha(0xFF);
        if (auto it = tok.colors.find("color.glassFallback"); it != tok.colors.end())
            it->second = it->second.WithAlpha(0xFF);

        detail::ApplyAccessibilityAndPlatformDegradation(tok, env);
        snap.tokens = std::move(tok);
        return snap;
    }

    // =========================================================================
    // 8. Transactional Theme Switch Coordinator & Isolated Preview
    // =========================================================================

    struct ThemeSelection
    {
        std::string themeId{"liquid-glass"};
        AppearanceMode appearance{AppearanceMode::System};

        bool operator==(ThemeSelection const&) const = default;
    };

    struct CommittedEntry
    {
        std::string themeId{"liquid-glass"};
        SemVer version{1, 0, 0};
        AppearanceMode appearance{AppearanceMode::System};

        bool operator==(CommittedEntry const&) const = default;
    };

    struct PersistedRecord
    {
        int recordVersion{1};
        CommittedEntry active{};
        std::optional<CommittedEntry> previous{};

        bool operator==(PersistedRecord const&) const = default;
    };

    struct PendingSwitch
    {
        uint64_t sequence{0};
        ThemeSelection selection{};
        ThemeSnapshot candidateSnapshot{};
        bool waitingSafePoint{false};
    };

    struct PreviewState
    {
        uint64_t previewSequence{0};
        std::string themeId;
        ResolvedMode previewMode{ResolvedMode::Light};
        ThemeSnapshot snapshot{};
    };

    enum class SwitchStatus : uint8_t
    {
        Committed,
        WaitingSafePoint,
        NoOp,
        Stale,
        Failed,
        RolledBack
    };

    struct SwitchOutcome
    {
        SwitchStatus status{SwitchStatus::Failed};
        uint64_t sequence{0};
        std::optional<ValidationError> error;
    };

    struct PrepareOutcome
    {
        bool ok{false};
        uint64_t sequence{0};
        std::optional<ThemeSnapshot> candidate;
        std::optional<ValidationError> error;
    };

    // Sanitized diagnostic record (THEME.md §9): strictly no file contents,
    // absolute paths, credentials, pairing info, or raw config values.
    struct DiagnosticEvent
    {
        std::string stage;
        std::string themeId;
        int schemaVersion{1};
        std::string themeVersion;
        std::string platform{"windows"};
        std::string fieldPath;
        std::string errorCategory;
        uint64_t sequence{0};
        std::string fallbackLevel{"none"};

        bool operator==(DiagnosticEvent const&) const = default;
    };

    class Coordinator
    {
    public:
        using PersistCallback = std::function<bool(PersistedRecord const&)>;

        explicit Coordinator(
            Environment initialEnv = {},
            PersistCallback persistCb = nullptr,
            std::optional<SemVer> appVersion = std::nullopt)
            : env_(initialEnv)
            , persistCb_(std::move(persistCb))
            , appVersion_(appVersion)
        {
            catalog_.emplace("liquid-glass", BuiltinLiquidGlassDefinition());
            catalog_.emplace("hybrid-neumorphism", BuiltinHybridNeumorphismDefinition());

            selection_ = ThemeSelection{"liquid-glass", AppearanceMode::System};
            active_ = Resolve(catalog_.at("liquid-glass"), selection_.appearance, env_, ++sequence_);
            lastCommitted_ = CommittedSnapshot{
                CommittedEntry{active_.themeId, active_.version, selection_.appearance},
                active_
            };
        }

        // Read-only state accessors (strictly separated).
        ThemeSelection const& Selection() const noexcept { return selection_; }
        ThemeSnapshot const& Active() const noexcept { return active_; }
        std::optional<PendingSwitch> const& Pending() const noexcept { return pending_; }
        std::optional<CommittedEntry> LastCommitted() const noexcept
        {
            if (!lastCommitted_) return std::nullopt;
            return lastCommitted_->entry;
        }
        std::optional<CommittedEntry> const& PreviousCommitted() const noexcept { return previousCommitted_; }
        std::optional<PreviewState> const& Preview() const noexcept { return preview_; }
        Environment const& CurrentEnvironment() const noexcept { return env_; }
        uint64_t CurrentSequence() const noexcept { return sequence_; }
        uint64_t CurrentPreviewSequence() const noexcept { return previewSequence_; }
        std::optional<ValidationError> const& LastError() const noexcept { return lastError_; }
        std::optional<DiagnosticEvent> const& LastDiagnosticEvent() const noexcept { return lastDiagnostic_; }
        bool IsInteractionActive() const noexcept { return ActiveInteractionCount() > 0; }
        size_t ActiveInteractionCount() const noexcept
        {
            return activeInteractionTokens_.size()
                 + static_cast<size_t>(anonymousInteractionCount_ > 0 ? anonymousInteractionCount_ : 0)
                 + (interactionActive_ ? 1u : 0u);
        }

        void SetPersistCallback(PersistCallback cb) { persistCb_ = std::move(cb); }

        // Register validated candidate theme into the catalog.
        ValidationResult RegisterThemeJson(std::string_view jsonText)
        {
            ValidateOptions opts{};
            opts.allowBuiltinId = false;
            opts.appVersion = appVersion_;
            auto res = ValidateThemeJson(jsonText, opts);
            if (!res.ok)
            {
                lastError_ = res.error;
                if (res.error)
                {
                    lastDiagnostic_ = DiagnosticEvent{
                        "validate",
                        "",
                        1,
                        "",
                        "windows",
                        res.error->path,
                        res.error->category,
                        sequence_,
                        "keep_active"
                    };
                }
                return res;
            }
            catalog_[res.definition->id] = *res.definition;
            return res;
        }

        bool RegisterThemeDefinition(ThemeDefinition def)
        {
            if (def.id.empty() || def.id == "liquid-glass") return false;
            catalog_[def.id] = std::move(def);
            return true;
        }

        bool HasTheme(std::string_view themeId) const
        {
            return catalog_.find(themeId) != catalog_.end();
        }

        // Update system environment (appearance, accessibility, glass capability).
        // Never alters user selection or persists preferences.
        // Deferred while any active interaction holds the safe-point gate.
        void UpdateEnvironment(Environment env)
        {
            if (IsInteractionActive())
            {
                if (env == env_)
                {
                    deferredEnvironment_.reset();
                }
                else
                {
                    deferredEnvironment_ = env;
                }
                return;
            }
            ApplyEnvironmentImmediate(env);
        }

        // Reference-counted & named-token safe-point guard (COMPONENTS.md §4.2, TH06).
        void BeginInteraction(std::string_view token = {})
        {
            if (token.empty())
            {
                ++anonymousInteractionCount_;
            }
            else
            {
                activeInteractionTokens_.emplace(token);
            }
        }

        std::optional<SwitchOutcome> EndInteraction(std::string_view token = {})
        {
            if (token.empty())
            {
                if (anonymousInteractionCount_ > 0) --anonymousInteractionCount_;
            }
            else
            {
                if (auto it = activeInteractionTokens_.find(token); it != activeInteractionTokens_.end())
                {
                    activeInteractionTokens_.erase(it);
                }
            }
            if (IsInteractionActive())
            {
                return std::nullopt;
            }
            return FlushSafePoint();
        }

        std::optional<SwitchOutcome> ClearAllInteractions()
        {
            activeInteractionTokens_.clear();
            anonymousInteractionCount_ = 0;
            interactionActive_ = false;
            return FlushSafePoint();
        }

        // Legacy boolean safe-point gate (100% backwards-compatible with P2/UIThemeTests).
        SwitchOutcome SetInteractionActive(bool active)
        {
            interactionActive_ = active;
            if (!IsInteractionActive())
            {
                if (auto outcome = FlushSafePoint())
                {
                    return *outcome;
                }
            }
            return SwitchOutcome{SwitchStatus::NoOp, sequence_, std::nullopt};
        }

        // Stage 1+2: Prepare a switch asynchronously (supports testing out-of-order / late completion).
        PrepareOutcome PrepareSwitch(ThemeSelection target)
        {
            auto it = catalog_.find(target.themeId);
            if (it == catalog_.end())
            {
                ValidationError err{"id", "theme_not_found", "Requested theme is not registered"};
                lastError_ = err;
                lastDiagnostic_ = DiagnosticEvent{
                    "prepare",
                    target.themeId,
                    1,
                    "",
                    "windows",
                    err.path,
                    err.category,
                    sequence_,
                    "keep_active"
                };
                return PrepareOutcome{false, sequence_, std::nullopt, err};
            }
            uint64_t seq = ++sequence_;
            ThemeSnapshot cand = Resolve(it->second, target.appearance, env_, seq);
            pending_ = PendingSwitch{seq, target, cand, IsInteractionActive()};
            lastError_.reset();
            return PrepareOutcome{true, seq, std::move(cand), std::nullopt};
        }

        // Validate + prepare a raw JSON candidate without overwriting active on failure.
        PrepareOutcome PrepareSwitchJson(std::string_view jsonText, AppearanceMode appearance)
        {
            auto reg = RegisterThemeJson(jsonText);
            if (!reg.ok)
            {
                // Corrupt candidate never touches active_ or pending_.
                return PrepareOutcome{false, sequence_, std::nullopt, reg.error};
            }
            return PrepareSwitch(ThemeSelection{reg.definition->id, appearance});
        }

        // Stage 3-5: Commit a previously prepared sequence. Rejects late or out-of-order sequences.
        SwitchOutcome CommitPrepared(uint64_t seq)
        {
            if (!pending_ || pending_->sequence != seq)
            {
                return SwitchOutcome{SwitchStatus::Stale, seq, std::nullopt};
            }
            if (IsInteractionActive())
            {
                pending_->waitingSafePoint = true;
                return SwitchOutcome{SwitchStatus::WaitingSafePoint, seq, std::nullopt};
            }

            PendingSwitch req = std::move(*pending_);
            pending_.reset();

            // Re-resolve candidate against latest environment right before commit.
            auto it = catalog_.find(req.selection.themeId);
            if (it == catalog_.end())
            {
                ValidationError err{"id", "theme_not_found", "Theme disappeared before commit"};
                lastError_ = err;
                lastDiagnostic_ = DiagnosticEvent{
                    "commit",
                    req.selection.themeId,
                    1,
                    "",
                    "windows",
                    err.path,
                    err.category,
                    seq,
                    "keep_active"
                };
                return SwitchOutcome{SwitchStatus::Failed, seq, err};
            }
            ThemeSnapshot finalSnap = Resolve(it->second, req.selection.appearance, env_, seq);

            CommittedEntry nextEntry{finalSnap.themeId, finalSnap.version, req.selection.appearance};
            std::optional<CommittedEntry> prevEntry = lastCommitted_
                ? std::optional<CommittedEntry>(lastCommitted_->entry)
                : previousCommitted_;

            if (persistCb_)
            {
                PersistedRecord record{1, nextEntry, prevEntry};
                bool saved = persistCb_(record);
                if (!saved)
                {
                    // Roll back with a fresh monotonic sequence to lastCommitted or minimal fallback.
                    uint64_t rollbackSeq = ++sequence_;
                    std::string fallbackLvl = "minimal_monochrome";
                    if (lastCommitted_)
                    {
                        fallbackLvl = "last_committed";
                        selection_ = ThemeSelection{
                            lastCommitted_->entry.themeId,
                            lastCommitted_->entry.appearance
                        };
                        if (auto lit = catalog_.find(lastCommitted_->entry.themeId); lit != catalog_.end())
                        {
                            active_ = Resolve(lit->second, selection_.appearance, env_, rollbackSeq);
                        }
                        else
                        {
                            active_ = lastCommitted_->snapshot;
                            active_.sequence = rollbackSeq;
                        }
                    }
                    else
                    {
                        active_ = MinimalMonochromeSnapshot(env_, rollbackSeq);
                    }
                    ValidationError err{"persistence", "persistence_failed", "Theme preference could not be saved"};
                    lastError_ = err;
                    lastDiagnostic_ = DiagnosticEvent{
                        "persist",
                        finalSnap.themeId,
                        1,
                        finalSnap.version.ToString(),
                        "windows",
                        err.path,
                        err.category,
                        rollbackSeq,
                        fallbackLvl
                    };
                    return SwitchOutcome{SwitchStatus::RolledBack, rollbackSeq, err};
                }
            }

            if (lastCommitted_)
            {
                previousCommitted_ = lastCommitted_->entry;
            }
            selection_ = req.selection;
            active_ = finalSnap;
            lastCommitted_ = CommittedSnapshot{nextEntry, finalSnap};
            lastError_.reset();
            return SwitchOutcome{SwitchStatus::Committed, seq, std::nullopt};
        }

        // One-shot apply for registered theme.
        SwitchOutcome Apply(ThemeSelection target)
        {
            if (!pending_ && !active_.isMinimalFallback
                && selection_ == target
                && active_.themeId == target.themeId
                && active_.effectiveMode == ResolveEffectiveMode(target.appearance, env_))
            {
                return SwitchOutcome{SwitchStatus::NoOp, sequence_, std::nullopt};
            }
            auto prep = PrepareSwitch(target);
            if (!prep.ok)
            {
                return SwitchOutcome{SwitchStatus::Failed, prep.sequence, prep.error};
            }
            if (IsInteractionActive())
            {
                return SwitchOutcome{SwitchStatus::WaitingSafePoint, prep.sequence, std::nullopt};
            }
            return CommitPrepared(prep.sequence);
        }

        // One-shot apply from raw candidate JSON (corrupt candidate never overwrites active).
        SwitchOutcome ApplyJson(std::string_view jsonText, AppearanceMode appearance)
        {
            auto prep = PrepareSwitchJson(jsonText, appearance);
            if (!prep.ok)
            {
                return SwitchOutcome{SwitchStatus::Failed, prep.sequence, prep.error};
            }
            if (IsInteractionActive())
            {
                return SwitchOutcome{SwitchStatus::WaitingSafePoint, prep.sequence, std::nullopt};
            }
            return CommitPrepared(prep.sequence);
        }

        // Cancel a waiting/in-flight pending switch.
        bool CancelPending() noexcept
        {
            if (!pending_) return false;
            pending_.reset();
            ++sequence_; // Invalidate any late completions for the cancelled sequence.
            return true;
        }

        // Restore default: ONLY resets to liquid-glass + system; NEVER alters environment/accessibility.
        SwitchOutcome RestoreDefault()
        {
            return Apply(ThemeSelection{"liquid-glass", AppearanceMode::System});
        }

        // Emergency monochrome fallback (does not clear user selection or call persistence).
        void ActivateMinimalFallback()
        {
            pending_.reset();
            uint64_t seq = ++sequence_;
            active_ = MinimalMonochromeSnapshot(env_, seq);
            lastDiagnostic_ = DiagnosticEvent{
                "fallback",
                active_.themeId,
                1,
                active_.version.ToString(),
                "windows",
                "catalog",
                "emergency_fallback",
                seq,
                "minimal_monochrome"
            };
        }

        // Clear lastCommitted (useful for testing rollback-to-minimal-fallback on first-boot save failure).
        void ClearLastCommittedForTesting() noexcept
        {
            lastCommitted_.reset();
            previousCommitted_.reset();
        }

        // Isolated preview: independent previewSequence_, zero persistence calls, zero active_ mutation.
        bool OpenPreview(std::string_view themeId, ResolvedMode previewMode)
        {
            auto it = catalog_.find(themeId);
            if (it == catalog_.end())
            {
                lastError_ = ValidationError{"id", "theme_not_found", "Preview theme is not registered"};
                lastDiagnostic_ = DiagnosticEvent{
                    "preview",
                    std::string(themeId),
                    1,
                    "",
                    "windows",
                    "id",
                    "theme_not_found",
                    sequence_,
                    "keep_active"
                };
                return false;
            }
            AppearanceMode app = (previewMode == ResolvedMode::Light)
                ? AppearanceMode::Light
                : AppearanceMode::Dark;
            uint64_t pseq = ++previewSequence_;
            ThemeSnapshot snap = Resolve(it->second, app, env_, pseq);
            preview_ = PreviewState{pseq, std::string(themeId), previewMode, std::move(snap)};
            return true;
        }

        bool SetPreviewMode(ResolvedMode previewMode)
        {
            if (!preview_) return false;
            return OpenPreview(preview_->themeId, previewMode);
        }

        void ClosePreview() noexcept
        {
            preview_.reset();
        }

        // Apply currently previewed theme while preserving user's current AppearanceMode (THEME.md).
        SwitchOutcome ApplyPreview()
        {
            if (!preview_)
            {
                return SwitchOutcome{
                    SwitchStatus::Failed, sequence_,
                    ValidationError{"preview", "no_active_preview", "No active preview to apply"}
                };
            }
            ThemeSelection target{preview_->themeId, selection_.appearance};
            auto res = Apply(target);
            if (res.status == SwitchStatus::Committed || res.status == SwitchStatus::NoOp)
            {
                preview_.reset();
            }
            return res;
        }

    private:
        void ApplyEnvironmentImmediate(Environment env)
        {
            if (env == env_) return;
            env_ = env;
            if (active_.isMinimalFallback)
            {
                active_ = MinimalMonochromeSnapshot(env_, ++sequence_);
            }
            else if (auto it = catalog_.find(active_.themeId); it != catalog_.end())
            {
                active_ = Resolve(it->second, selection_.appearance, env_, ++sequence_);
            }
            else
            {
                active_ = MinimalMonochromeSnapshot(env_, ++sequence_);
            }

            if (pending_)
            {
                if (auto it = catalog_.find(pending_->selection.themeId); it != catalog_.end())
                {
                    pending_->candidateSnapshot = Resolve(
                        it->second, pending_->selection.appearance, env_, pending_->sequence);
                }
            }

            if (preview_)
            {
                if (auto it = catalog_.find(preview_->themeId); it != catalog_.end())
                {
                    AppearanceMode previewApp = (preview_->previewMode == ResolvedMode::Light)
                        ? AppearanceMode::Light
                        : AppearanceMode::Dark;
                    preview_->snapshot = Resolve(it->second, previewApp, env_, ++previewSequence_);
                    preview_->previewSequence = previewSequence_;
                }
            }
        }

        std::optional<SwitchOutcome> FlushSafePoint()
        {
            if (deferredEnvironment_)
            {
                Environment nextEnv = *deferredEnvironment_;
                deferredEnvironment_.reset();
                ApplyEnvironmentImmediate(nextEnv);
            }
            if (pending_ && pending_->waitingSafePoint)
            {
                return CommitPrepared(pending_->sequence);
            }
            return std::nullopt;
        }

        struct CommittedSnapshot
        {
            CommittedEntry entry{};
            ThemeSnapshot snapshot{};
        };

        Environment env_{};
        std::optional<Environment> deferredEnvironment_{};
        PersistCallback persistCb_{};
        std::optional<SemVer> appVersion_{};
        std::map<std::string, ThemeDefinition, std::less<>> catalog_;

        ThemeSelection selection_{};
        ThemeSnapshot active_{};
        std::optional<PendingSwitch> pending_{};
        std::optional<CommittedSnapshot> lastCommitted_{};
        std::optional<CommittedEntry> previousCommitted_{};
        std::optional<PreviewState> preview_{};
        std::optional<ValidationError> lastError_{};
        std::optional<DiagnosticEvent> lastDiagnostic_{};

        uint64_t sequence_{0};
        uint64_t previewSequence_{0};
        bool interactionActive_{false};
        std::set<std::string, std::less<>> activeInteractionTokens_{};
        int anonymousInteractionCount_{0};
    };

    // =========================================================================
    // 9. D14 Forward-Looking Slots (Aligned with Future core-rs Architecture)
    // =========================================================================

    enum class SemanticTone : uint8_t
    {
        Neutral = 0,
        Positive,
        Warning,
        Error
    };

    struct ToneColors
    {
        ColorValue foreground{};
        ColorValue mark{};
        ColorValue surfaceFill{};

        constexpr bool operator==(ToneColors const&) const noexcept = default;
    };

    inline ToneColors ResolveSemanticTone(ThemeSnapshot const& snapshot, SemanticTone tone) noexcept
    {
        ColorValue tile = snapshot.tokens.Color("color.tile");
        switch (tone)
        {
        case SemanticTone::Neutral:
            return ToneColors{
                snapshot.tokens.Color("color.ink"),
                snapshot.tokens.Color("color.secondary"),
                tile
            };
        case SemanticTone::Positive:
            return ToneColors{
                snapshot.tokens.Color("color.positiveText"),
                snapshot.tokens.Color("color.positive"),
                tile
            };
        case SemanticTone::Warning:
            return ToneColors{
                snapshot.tokens.Color("color.warningText"),
                snapshot.tokens.Color("color.warning"),
                tile
            };
        case SemanticTone::Error:
            return ToneColors{
                snapshot.tokens.Color("color.errorText"),
                snapshot.tokens.Color("color.error"),
                tile
            };
        }
        return ToneColors{
            snapshot.tokens.Color("color.ink"),
            snapshot.tokens.Color("color.secondary"),
            tile
        };
    }

    // D14 slot 1: Multi-node peer badge (N >= 2 peers).
    enum class PeerLinkState : uint8_t
    {
        Offline = 0,
        Connecting,
        Connected,
        Locked,
        Fault
    };

    struct PeerNodeBadge
    {
        std::string peerId;
        std::string displayName;
        PeerLinkState linkState{PeerLinkState::Offline};
        bool isActiveFocusHost{false};
        uint32_t sharedDisplayCount{0};

        constexpr SemanticTone Tone() const noexcept
        {
            switch (linkState)
            {
            case PeerLinkState::Offline:    return SemanticTone::Neutral;
            case PeerLinkState::Connecting: return SemanticTone::Warning;
            case PeerLinkState::Connected:  return SemanticTone::Positive;
            case PeerLinkState::Locked:     return SemanticTone::Warning;
            case PeerLinkState::Fault:      return SemanticTone::Error;
            }
            return SemanticTone::Neutral;
        }

        bool operator==(PeerNodeBadge const&) const = default;
    };

    // D14 slot 2: M7 Zero-echo sync audio badge (Solo / Sync + delayMs + bluetoothCalibrated).
    enum class AudioSyncMode : uint8_t
    {
        Solo = 0,
        Sync
    };

    struct AudioSyncBadge
    {
        std::string outputId;
        AudioSyncMode mode{AudioSyncMode::Solo};
        double delayMs{0.0};
        bool bluetoothCalibrated{false};
        bool driftWarning{false};
        bool linkFault{false};

        static constexpr double kMinDelayMs = -250.0;
        static constexpr double kMaxDelayMs = 250.0;

        static constexpr double ClampDelayMs(double ms) noexcept
        {
            return (std::max)(kMinDelayMs, (std::min)(kMaxDelayMs, ms));
        }

        constexpr SemanticTone Tone() const noexcept
        {
            if (linkFault) return SemanticTone::Error;
            if (driftWarning) return SemanticTone::Warning;
            if (mode == AudioSyncMode::Sync) return SemanticTone::Positive;
            return SemanticTone::Neutral;
        }

        bool operator==(AudioSyncBadge const&) const = default;
    };

    // D14 slot 3: Phase 5 active_agent_session badge.
    enum class AgentSessionPhase : uint8_t
    {
        Idle = 0,
        Running,
        WaitingApproval,
        Blocked,
        Failed
    };

    struct AgentSessionBadge
    {
        std::string sessionId;
        std::string label;
        AgentSessionPhase phase{AgentSessionPhase::Idle};
        uint32_t activeTaskCount{0};

        constexpr bool IsActive() const noexcept
        {
            return phase != AgentSessionPhase::Idle;
        }

        constexpr SemanticTone Tone() const noexcept
        {
            switch (phase)
            {
            case AgentSessionPhase::Idle:            return SemanticTone::Neutral;
            case AgentSessionPhase::Running:         return SemanticTone::Positive;
            case AgentSessionPhase::WaitingApproval: return SemanticTone::Warning;
            case AgentSessionPhase::Blocked:         return SemanticTone::Warning;
            case AgentSessionPhase::Failed:          return SemanticTone::Error;
            }
            return SemanticTone::Neutral;
        }

        bool operator==(AgentSessionBadge const&) const = default;
    };

    // =========================================================================
    // 10. Base Control Pure-Logic State Machines (Base-02, Base-04, Base-06)
    // =========================================================================

    // Base-02: Action Button (triggers only on valid release inside bounds; disabled/busy blocks action).
    class BaseButtonState
    {
    public:
        void SetEnabled(bool enabled) noexcept
        {
            enabled_ = enabled;
            if (!enabled_)
            {
                hovered_ = false;
                pressed_ = false;
            }
        }
        void SetBusy(bool busy) noexcept
        {
            busy_ = busy;
            if (busy_) pressed_ = false;
        }
        void SetSelected(bool selected) noexcept { selected_ = selected; }
        void SetDestructive(bool destructive) noexcept { destructive_ = destructive; }
        void SetHovered(bool hovered) noexcept { hovered_ = enabled_ ? hovered : false; }
        void SetFocused(bool focused) noexcept
        {
            focused_ = focused;
            if (!focused_) pressed_ = false;
        }
        void CancelPress() noexcept { pressed_ = false; }

        bool PointerDown() noexcept
        {
            if (!enabled_ || busy_) return false;
            pressed_ = true;
            return true;
        }

        template <class Callback>
        bool PointerUp(bool insideBounds, Callback&& onAction)
        {
            bool wasPressed = pressed_;
            pressed_ = false;
            if (!wasPressed || !insideBounds || !enabled_ || busy_) return false;
            onAction();
            return true;
        }

        template <class Callback>
        bool ActivateByKeyboard(Callback&& onAction)
        {
            if (!enabled_ || busy_) return false;
            onAction();
            return true;
        }

        constexpr bool IsEnabled() const noexcept { return enabled_; }
        constexpr bool IsBusy() const noexcept { return busy_; }
        constexpr bool IsHovered() const noexcept { return hovered_; }
        constexpr bool IsPressed() const noexcept { return pressed_; }
        constexpr bool IsFocused() const noexcept { return focused_; }
        constexpr bool IsSelected() const noexcept { return selected_; }
        constexpr bool IsDestructive() const noexcept { return destructive_; }

        constexpr StateMask ToStateMask() const noexcept
        {
            StateMask mask = 0;
            if (hovered_)  mask = AddState(mask, ControlState::Hover);
            if (pressed_)  mask = AddState(mask, ControlState::Pressed);
            if (selected_) mask = AddState(mask, ControlState::Selected);
            if (busy_)     mask = AddState(mask, ControlState::Busy);
            if (!enabled_) mask = AddState(mask, ControlState::Disabled);
            return EffectiveStateMask(mask);
        }

    private:
        bool enabled_{true};
        bool busy_{false};
        bool hovered_{false};
        bool pressed_{false};
        bool focused_{false};
        bool selected_{false};
        bool destructive_{false};
    };

    // Base-04: Toggle Switch (programmatic model backfill NEVER fires user callback).
    class BaseToggleState
    {
    public:
        void SyncFromModel(bool confirmedValue, bool enabled = true, bool pending = false, bool failed = false) noexcept
        {
            value_ = confirmedValue;
            enabled_ = enabled;
            pending_ = pending;
            failed_ = failed;
            if (!enabled_)
            {
                hovered_ = false;
                pressed_ = false;
            }
        }

        void SetHovered(bool hovered) noexcept { hovered_ = enabled_ ? hovered : false; }

        template <class Callback>
        bool UserToggle(Callback&& onRequestedValue)
        {
            return UserSet(!value_, std::forward<Callback>(onRequestedValue));
        }

        template <class Callback>
        bool UserSet(bool targetValue, Callback&& onRequestedValue)
        {
            if (!enabled_ || pending_) return false;
            if (targetValue == value_) return false;
            pending_ = true;
            failed_ = false;
            onRequestedValue(targetValue);
            return true;
        }

        constexpr bool Value() const noexcept { return value_; }
        constexpr bool IsEnabled() const noexcept { return enabled_; }
        constexpr bool IsPending() const noexcept { return pending_; }
        constexpr bool IsFailed() const noexcept { return failed_; }

        constexpr StateMask ToStateMask() const noexcept
        {
            StateMask mask = 0;
            if (hovered_)  mask = AddState(mask, ControlState::Hover);
            if (pressed_)  mask = AddState(mask, ControlState::Pressed);
            if (value_)    mask = AddState(mask, ControlState::Selected);
            if (pending_)  mask = AddState(mask, ControlState::Busy);
            if (failed_)   mask = AddState(mask, ControlState::Error);
            if (!enabled_) mask = AddState(mask, ControlState::Disabled);
            return EffectiveStateMask(mask);
        }

    private:
        bool value_{false};
        bool enabled_{true};
        bool pending_{false};
        bool failed_{false};
        bool hovered_{false};
        bool pressed_{false};
    };

    // Base-06: Numeric Range Control (strictly distinguishes Unsupported / Unknown / Value(0.0)).
    enum class RangeAvailability : uint8_t
    {
        Unsupported = 0,
        Unknown,
        Available
    };

    class BaseRangeState
    {
    public:
        void SetBounds(double minVal, double maxVal, double step = 1.0) noexcept
        {
            if (!std::isfinite(minVal) || !std::isfinite(maxVal) || minVal > maxVal) return;
            minValue_ = minVal;
            maxValue_ = maxVal;
            step_ = (std::isfinite(step) && step > 0.0) ? step : 1.0;
        }

        void SetWheelEnabled(bool enabled) noexcept { wheelEnabled_ = enabled; }

        // Programmatic sync: never invokes user callbacks, never turns Unknown into 0.0.
        void SyncUnsupported() noexcept
        {
            availability_ = RangeAvailability::Unsupported;
            confirmedValue_.reset();
            draftValue_.reset();
            dragging_ = false;
            pending_ = false;
            failed_ = false;
            enabled_ = false;
        }

        void SyncUnknown(bool enabled = true) noexcept
        {
            availability_ = RangeAvailability::Unknown;
            confirmedValue_.reset();
            enabled_ = enabled;
            if (!enabled_)
            {
                dragging_ = false;
                draftValue_.reset();
            }
            else if (!dragging_)
            {
                draftValue_.reset();
            }
            pending_ = false;
        }

        void SyncValue(double value, bool enabled = true, bool pending = false, bool failed = false) noexcept
        {
            if (!std::isfinite(value))
            {
                SyncUnknown(enabled);
                return;
            }
            availability_ = RangeAvailability::Available;
            confirmedValue_ = ClampValue(value);
            enabled_ = enabled;
            pending_ = pending;
            failed_ = failed;
            if (!enabled_)
            {
                dragging_ = false;
                draftValue_.reset();
            }
        }

        constexpr RangeAvailability Availability() const noexcept { return availability_; }

        std::optional<double> DisplayValue() const noexcept
        {
            if (availability_ == RangeAvailability::Unsupported) return std::nullopt;
            if (dragging_ && draftValue_) return draftValue_;
            if (availability_ == RangeAvailability::Unknown) return std::nullopt;
            return confirmedValue_;
        }

        std::optional<double> ConfirmedValue() const noexcept { return confirmedValue_; }
        constexpr bool IsDragging() const noexcept { return dragging_; }
        constexpr bool IsEnabled() const noexcept { return enabled_; }
        constexpr bool IsWheelEnabled() const noexcept { return wheelEnabled_; }

        template <class PreviewCb>
        bool BeginDrag(double value, PreviewCb&& onPreview)
        {
            if (availability_ == RangeAvailability::Unsupported || !enabled_ || !std::isfinite(value))
                return false;
            dragging_ = true;
            draftValue_ = ClampValue(value);
            onPreview(*draftValue_);
            return true;
        }

        template <class PreviewCb>
        bool UpdateDrag(double value, PreviewCb&& onPreview)
        {
            if (!dragging_ || !enabled_ || !std::isfinite(value)) return false;
            double clamped = ClampValue(value);
            if (draftValue_ && *draftValue_ == clamped) return false;
            draftValue_ = clamped;
            onPreview(clamped);
            return true;
        }

        template <class CommitCb>
        bool EndDrag(bool commit, CommitCb&& onCommit)
        {
            if (!dragging_) return false;
            dragging_ = false;
            auto val = draftValue_;
            draftValue_.reset();
            if (!commit || !val || !enabled_) return false;
            pending_ = true;
            onCommit(*val);
            return true;
        }

        // Standard slider wheel policy (COMPONENTS.md 4.3): normal step 2, Shift step 1; disabled for mixer sliders.
        template <class CommitCb>
        bool HandleWheel(int detentDelta, bool shiftHeld, CommitCb&& onCommit)
        {
            if (!wheelEnabled_ || !enabled_ || dragging_ || detentDelta == 0) return false;
            if (availability_ != RangeAvailability::Available || !confirmedValue_) return false;
            double delta = static_cast<double>(detentDelta) * (shiftHeld ? 1.0 : 2.0) * step_;
            double next = ClampValue(*confirmedValue_ + delta);
            if (next == *confirmedValue_) return false;
            pending_ = true;
            onCommit(next);
            return true;
        }

        constexpr StateMask ToStateMask() const noexcept
        {
            StateMask mask = 0;
            if (dragging_) mask = AddState(mask, ControlState::Dragging);
            if (pending_)  mask = AddState(mask, ControlState::Busy);
            if (failed_)   mask = AddState(mask, ControlState::Error);
            if (!enabled_ || availability_ == RangeAvailability::Unsupported)
                mask = AddState(mask, ControlState::Disabled);
            return EffectiveStateMask(mask);
        }

    private:
        double ClampValue(double v) const noexcept
        {
            return (std::max)(minValue_, (std::min)(maxValue_, v));
        }

        RangeAvailability availability_{RangeAvailability::Unknown};
        std::optional<double> confirmedValue_{};
        std::optional<double> draftValue_{};
        double minValue_{0.0};
        double maxValue_{100.0};
        double step_{1.0};
        bool enabled_{true};
        bool dragging_{false};
        bool pending_{false};
        bool failed_{false};
        bool wheelEnabled_{true};
    };
} // namespace UITheme
