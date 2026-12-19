import Foundation

// Pure Foundation value types, 63-component registry, built-in themes, D14 slots, and preview launch guard.
// Zero SwiftUI/AppKit imports so the core theme engine stays fast and platform-testable under swiftc.
enum UITheme {

    // MARK: - SemVer (Strict X.Y.Z)

    struct SemVer: Equatable, Hashable, Comparable, Codable, CustomStringConvertible {
        let major: Int
        let minor: Int
        let patch: Int

        init(_ major: Int, _ minor: Int, _ patch: Int) {
            self.major = major
            self.minor = minor
            self.patch = patch
        }

        init?(strict string: String) {
            let parts = string.split(separator: ".", omittingEmptySubsequences: false)
            guard parts.count == 3 else { return nil }
            var nums: [Int] = []
            nums.reserveCapacity(3)
            for part in parts {
                guard !part.isEmpty else { return nil }
                guard part.utf8.allSatisfy({ $0 >= 48 && $0 <= 57 }) else { return nil }
                if part.count > 1 && part.utf8.first == 48 { return nil } // reject leading zeros like 01
                guard let value = Int(part), value >= 0 else { return nil }
                nums.append(value)
            }
            self.major = nums[0]
            self.minor = nums[1]
            self.patch = nums[2]
        }

        var description: String { "\(major).\(minor).\(patch)" }

        static func < (lhs: SemVer, rhs: SemVer) -> Bool {
            if lhs.major != rhs.major { return lhs.major < rhs.major }
            if lhs.minor != rhs.minor { return lhs.minor < rhs.minor }
            return lhs.patch < rhs.patch
        }
    }

    // MARK: - ColorValue (sRGB RGBA8)

    struct ColorValue: Equatable, Hashable, Codable, CustomStringConvertible {
        let r: UInt8
        let g: UInt8
        let b: UInt8
        let a: UInt8

        init(r: UInt8, g: UInt8, b: UInt8, a: UInt8 = 0xFF) {
            self.r = r
            self.g = g
            self.b = b
            self.a = a
        }

        init?(hex string: String) {
            let bytes = Array(string.utf8)
            guard bytes.count == 7 || bytes.count == 9, bytes[0] == 35 else { return nil } // '#'
            func hexNibble(_ c: UInt8) -> UInt8? {
                switch c {
                case 48...57: return c - 48       // '0'...'9'
                case 65...70: return c - 55       // 'A'...'F'
                case 97...102: return c - 87      // 'a'...'f'
                default: return nil
                }
            }
            func hexByte(_ hi: UInt8, _ lo: UInt8) -> UInt8? {
                guard let h = hexNibble(hi), let l = hexNibble(lo) else { return nil }
                return (h << 4) | l
            }
            guard let r = hexByte(bytes[1], bytes[2]),
                  let g = hexByte(bytes[3], bytes[4]),
                  let b = hexByte(bytes[5], bytes[6]) else {
                return nil
            }
            let a: UInt8
            if bytes.count == 9 {
                guard let parsedA = hexByte(bytes[7], bytes[8]) else { return nil }
                a = parsedA
            } else {
                a = 0xFF
            }
            self.r = r
            self.g = g
            self.b = b
            self.a = a
        }

        var hexRGBA: String {
            String(format: "#%02X%02X%02X%02X", r, g, b, a)
        }

        var hexRGB: String {
            String(format: "#%02X%02X%02X", r, g, b)
        }

        var argb32: UInt32 {
            (UInt32(a) << 24) | (UInt32(r) << 16) | (UInt32(g) << 8) | UInt32(b)
        }

        var rgb24: UInt32 {
            (UInt32(r) << 16) | (UInt32(g) << 8) | UInt32(b)
        }

        var isBannedDesignBlue: Bool {
            rgb24 == 0x0071E3 || rgb24 == 0x007AFF
        }

        var red: Double { Double(r) / 255.0 }
        var green: Double { Double(g) / 255.0 }
        var blue: Double { Double(b) / 255.0 }
        var alpha: Double { Double(a) / 255.0 }

        func withAlpha(_ alpha: UInt8) -> ColorValue {
            ColorValue(r: r, g: g, b: b, a: alpha)
        }

        func withMinAlpha(_ minAlpha: UInt8) -> ColorValue {
            ColorValue(r: r, g: g, b: b, a: max(a, minAlpha))
        }

        var description: String { hexRGBA }
    }

    // MARK: - Core Enums & Value Types

    enum FontFamily: String, CaseIterable, Equatable, Hashable, Codable {
        case system
        case serif
        case mono
    }

    struct FontSpec: Equatable, Hashable, Codable {
        let family: FontFamily
        let size: Double
        let weight: Int
        let tabular: Bool
    }

    enum MaterialKind: String, CaseIterable, Equatable, Hashable, Codable {
        case solid
        case glass
        case inkGlass
    }

    enum IconFamily: String, CaseIterable, Equatable, Hashable, Codable {
        case outline
        case filled
    }

    enum AppearanceMode: String, CaseIterable, Equatable, Hashable, Codable {
        case system
        case light
        case dark

        init(transitionAppearance: UITransition.Selection.Appearance) {
            switch transitionAppearance {
            case .system: self = .system
            case .light: self = .light
            case .dark: self = .dark
            }
        }

        var transitionAppearance: UITransition.Selection.Appearance {
            switch self {
            case .system: return .system
            case .light: return .light
            case .dark: return .dark
            }
        }
    }

    enum ResolvedMode: String, CaseIterable, Equatable, Hashable, Codable {
        case light
        case dark
    }

    enum StyleGroup: String, CaseIterable, Equatable, Hashable, Codable {
        case surface
        case action
        case choice
        case toggle
        case range
        case field
        case status
        case progress
        case native
        case chrome
        case form
        case diagram
        case overlay
    }

    enum ComponentID: String, CaseIterable, Equatable, Hashable, Codable {
        // Base (12)
        case base01 = "Base-01"
        case base02 = "Base-02"
        case base03 = "Base-03"
        case base04 = "Base-04"
        case base05 = "Base-05"
        case base06 = "Base-06"
        case base07 = "Base-07"
        case base08 = "Base-08"
        case base09 = "Base-09"
        case base10 = "Base-10"
        case base11 = "Base-11"
        case base12 = "Base-12"

        // Shell (7)
        case shell01 = "Shell-01"
        case shell02 = "Shell-02"
        case shell03 = "Shell-03"
        case shell04 = "Shell-04"
        case shell05 = "Shell-05"
        case shell06 = "Shell-06"
        case shell07 = "Shell-07"

        // Display (11)
        case display01 = "Display-01"
        case display02 = "Display-02"
        case display03 = "Display-03"
        case display04 = "Display-04"
        case display05 = "Display-05"
        case display06 = "Display-06"
        case display07 = "Display-07"
        case display08 = "Display-08"
        case display09 = "Display-09"
        case display10 = "Display-10"
        case display11 = "Display-11"

        // Layout (5)
        case layout01 = "Layout-01"
        case layout02 = "Layout-02"
        case layout03 = "Layout-03"
        case layout04 = "Layout-04"
        case layout05 = "Layout-05"

        // Peer (7)
        case peer01 = "Peer-01"
        case peer02 = "Peer-02"
        case peer03 = "Peer-03"
        case peer04 = "Peer-04"
        case peer05 = "Peer-05"
        case peer06 = "Peer-06"
        case peer07 = "Peer-07"

        // File (7)
        case file01 = "File-01"
        case file02 = "File-02"
        case file03 = "File-03"
        case file04 = "File-04"
        case file05 = "File-05"
        case file06 = "File-06"
        case file07 = "File-07"

        // Audio (9)
        case audio01 = "Audio-01"
        case audio02 = "Audio-02"
        case audio03 = "Audio-03"
        case audio04 = "Audio-04"
        case audio05 = "Audio-05"
        case audio06 = "Audio-06"
        case audio07 = "Audio-07"
        case audio08 = "Audio-08"
        case audio09 = "Audio-09"

        // System (5)
        case system01 = "System-01"
        case system02 = "System-02"
        case system03 = "System-03"
        case system04 = "System-04"
        case system05 = "System-05"
    }

    enum Slot: String, CaseIterable, Equatable, Hashable, Codable {
        case fill
        case text
        case detail
        case line
        case track
        case indicator
        case mark
        case labelFont
        case valueFont
        case gap
        case radius
        case stroke
        case material
        case icons
        case duration
    }

    enum ControlState: String, CaseIterable, Equatable, Hashable, Codable {
        case hover
        case pressed
        case dragging
        case selected
        case busy
        case warning
        case error
        case disabled

        static let orderedByPriority: [ControlState] = [
            .hover, .pressed, .dragging, .selected, .busy, .warning, .error, .disabled
        ]

        var priority: Int {
            switch self {
            case .hover: return 0
            case .pressed: return 1
            case .dragging: return 2
            case .selected: return 3
            case .busy: return 4
            case .warning: return 5
            case .error: return 6
            case .disabled: return 7
            }
        }
    }

    // MARK: - Token Keys (23 Color + 21 Common)

    enum ColorTokenKey: String, CaseIterable, Equatable, Hashable, Codable {
        case canvas = "color.canvas"
        case ice = "color.ice"
        case silver = "color.silver"
        case mint = "color.mint"
        case surface = "color.surface"
        case tile = "color.tile"
        case hover = "color.hover"
        case ink = "color.ink"
        case secondary = "color.secondary"
        case muted = "color.muted"
        case selected = "color.selected"
        case onSelected = "color.onSelected"
        case focus = "color.focus"
        case line = "color.line"
        case rim = "color.rim"
        case shadow = "color.shadow"
        case positive = "color.positive"
        case warning = "color.warning"
        case error = "color.error"
        case positiveText = "color.positiveText"
        case warningText = "color.warningText"
        case errorText = "color.errorText"
        case glassFallback = "color.glassFallback"
    }

    enum CommonTokenKey: String, CaseIterable, Equatable, Hashable, Codable {
        case typeTitle = "type.title"
        case typeSection = "type.section"
        case typeBody = "type.body"
        case typeCaption = "type.caption"
        case typeNumber = "type.number"
        case spaceInline = "space.inline"
        case spaceRow = "space.row"
        case spaceCard = "space.card"
        case spacePage = "space.page"
        case spaceSection = "space.section"
        case radiusCard = "radius.card"
        case radiusHero = "radius.hero"
        case radiusWell = "radius.well"
        case strokeThin = "stroke.thin"
        case strokeFocus = "stroke.focus"
        case materialContent = "material.content"
        case materialFloating = "material.floating"
        case materialPrimary = "material.primary"
        case motionFeedback = "motion.feedback"
        case motionTransition = "motion.transition"
        case iconFamily = "icon.family"
    }

    // MARK: - Registry (63 Components x 13 Style Groups x Slot Whitelist)

    enum Registry {
        static let stateMutableSlots: Set<Slot> = [
            .fill, .text, .detail, .line, .track, .indicator, .mark
        ]

        static let componentToGroup: [ComponentID: StyleGroup] = [
            // surface (10)
            .base01: .surface, .base03: .surface, .shell06: .surface, .shell07: .surface,
            .display06: .surface, .peer02: .surface, .file05: .surface, .audio01: .surface,
            .audio07: .surface, .system01: .surface,
            // action (3)
            .base02: .action, .layout04: .action, .peer04: .action,
            // choice (6)
            .base05: .choice, .display01: .choice, .display03: .choice, .display04: .choice,
            .audio02: .choice, .system03: .choice,
            // toggle (2)
            .base04: .toggle, .file01: .toggle,
            // range (4)
            .base06: .range, .display02: .range, .audio03: .range, .audio06: .range,
            // field (4)
            .base07: .field, .base08: .field, .display10: .field, .peer05: .field,
            // status (9)
            .base09: .status, .base10: .status, .display05: .status, .display09: .status,
            .display11: .status, .peer03: .status, .peer06: .status, .file02: .status,
            .audio08: .status,
            // progress (3)
            .base11: .progress, .file06: .progress, .system04: .progress,
            // native (2)
            .base12: .native, .shell01: .native,
            // chrome (4)
            .shell02: .chrome, .shell03: .chrome, .shell04: .chrome, .shell05: .chrome,
            // form (7)
            .display07: .form, .display08: .form, .layout02: .form, .peer01: .form,
            .file03: .form, .system02: .form, .system05: .form,
            // diagram (5)
            .layout01: .diagram, .layout05: .diagram, .file04: .diagram, .audio04: .diagram,
            .audio05: .diagram,
            // overlay (4)
            .layout03: .overlay, .peer07: .overlay, .file07: .overlay, .audio09: .overlay,
        ]

        static func styleGroup(for component: ComponentID) -> StyleGroup {
            guard let group = componentToGroup[component] else {
                preconditionFailure("Unregistered ComponentID: \(component.rawValue)")
            }
            return group
        }

        static func components(in group: StyleGroup) -> [ComponentID] {
            ComponentID.allCases.filter { componentToGroup[$0] == group }
        }

        static func openSlots(for group: StyleGroup) -> Set<Slot> {
            switch group {
            case .surface:
                return [.fill, .text, .detail, .line, .labelFont, .gap, .radius]
            case .action:
                return [.fill, .text, .line, .labelFont, .gap, .icons, .material, .duration]
            case .choice:
                return [.fill, .text, .line, .labelFont, .gap, .icons, .duration]
            case .toggle:
                return [.track, .indicator, .line, .duration]
            case .range:
                return [.track, .indicator, .line, .text, .valueFont, .stroke, .duration]
            case .field:
                return [.fill, .text, .detail, .line, .labelFont, .gap, .stroke]
            case .status:
                return [.text, .detail, .mark, .labelFont, .valueFont, .gap, .icons]
            case .progress:
                return [.track, .indicator, .text, .detail, .valueFont, .gap, .duration]
            case .native:
                return [.text, .labelFont, .icons]
            case .chrome:
                return [.fill, .text, .detail, .line, .labelFont, .gap, .icons, .material, .duration]
            case .form:
                return [.text, .detail, .labelFont, .line, .gap, .icons]
            case .diagram:
                return [.fill, .text, .line, .mark, .stroke, .labelFont]
            case .overlay:
                return [.fill, .text, .detail, .mark, .labelFont, .valueFont, .material, .duration]
            }
        }

        static func openSlots(for component: ComponentID) -> Set<Slot> {
            openSlots(for: styleGroup(for: component))
        }

        static func isAllowedTokenRef(_ tokenRef: String, for slot: Slot, in state: ControlState?) -> Bool {
            switch slot {
            case .fill:
                return tokenRef == "$color.canvas"
                    || tokenRef == "$color.surface"
                    || tokenRef == "$color.tile"
                    || tokenRef == "$color.hover"
                    || tokenRef == "$color.selected"
            case .track:
                return tokenRef == "$color.tile"
                    || tokenRef == "$color.hover"
                    || tokenRef == "$color.line"
            case .line:
                return tokenRef == "$color.line"
                    || tokenRef == "$color.rim"
            case .text, .detail:
                if tokenRef == "$color.ink" || tokenRef == "$color.secondary" || tokenRef == "$color.onSelected" {
                    return true
                }
                if state == .warning && tokenRef == "$color.warningText" { return true }
                if state == .error && tokenRef == "$color.errorText" { return true }
                return false
            case .indicator, .mark:
                if tokenRef == "$color.ink" || tokenRef == "$color.secondary" {
                    return true
                }
                if state == .warning && tokenRef == "$color.warning" { return true }
                if state == .error && tokenRef == "$color.error" { return true }
                return false
            case .labelFont:
                return tokenRef == "$type.title"
                    || tokenRef == "$type.section"
                    || tokenRef == "$type.body"
                    || tokenRef == "$type.caption"
            case .valueFont:
                return tokenRef == "$type.number"
            case .gap:
                return tokenRef == "$space.inline"
                    || tokenRef == "$space.row"
                    || tokenRef == "$space.card"
                    || tokenRef == "$space.page"
                    || tokenRef == "$space.section"
            case .radius:
                return tokenRef == "$radius.card"
                    || tokenRef == "$radius.hero"
                    || tokenRef == "$radius.well"
            case .stroke:
                return tokenRef == "$stroke.thin"
                    || tokenRef == "$stroke.focus"
            case .material:
                return tokenRef == "$material.content"
                    || tokenRef == "$material.floating"
                    || tokenRef == "$material.primary"
            case .icons:
                return tokenRef == "$icon.family"
            case .duration:
                return tokenRef == "$motion.feedback"
                    || tokenRef == "$motion.transition"
            }
        }
    }

    // MARK: - TokenPalette (23 Colors) & CommonTokens (21 Items)

    struct TokenPalette: Equatable, Hashable {
        var canvas: ColorValue
        var ice: ColorValue
        var silver: ColorValue
        var mint: ColorValue
        var surface: ColorValue
        var tile: ColorValue
        var hover: ColorValue
        var ink: ColorValue
        var secondary: ColorValue
        var muted: ColorValue
        var selected: ColorValue
        var onSelected: ColorValue
        var focus: ColorValue
        var line: ColorValue
        var rim: ColorValue
        var shadow: ColorValue
        var positive: ColorValue
        var warning: ColorValue
        var error: ColorValue
        var positiveText: ColorValue
        var warningText: ColorValue
        var errorText: ColorValue
        var glassFallback: ColorValue

        subscript(_ key: ColorTokenKey) -> ColorValue {
            get {
                switch key {
                case .canvas: return canvas
                case .ice: return ice
                case .silver: return silver
                case .mint: return mint
                case .surface: return surface
                case .tile: return tile
                case .hover: return hover
                case .ink: return ink
                case .secondary: return secondary
                case .muted: return muted
                case .selected: return selected
                case .onSelected: return onSelected
                case .focus: return focus
                case .line: return line
                case .rim: return rim
                case .shadow: return shadow
                case .positive: return positive
                case .warning: return warning
                case .error: return error
                case .positiveText: return positiveText
                case .warningText: return warningText
                case .errorText: return errorText
                case .glassFallback: return glassFallback
                }
            }
            set {
                switch key {
                case .canvas: canvas = newValue
                case .ice: ice = newValue
                case .silver: silver = newValue
                case .mint: mint = newValue
                case .surface: surface = newValue
                case .tile: tile = newValue
                case .hover: hover = newValue
                case .ink: ink = newValue
                case .secondary: secondary = newValue
                case .muted: muted = newValue
                case .selected: selected = newValue
                case .onSelected: onSelected = newValue
                case .focus: focus = newValue
                case .line: line = newValue
                case .rim: rim = newValue
                case .shadow: shadow = newValue
                case .positive: positive = newValue
                case .warning: warning = newValue
                case .error: error = newValue
                case .positiveText: positiveText = newValue
                case .warningText: warningText = newValue
                case .errorText: errorText = newValue
                case .glassFallback: glassFallback = newValue
                }
            }
        }

        mutating func apply(_ overrides: [ColorTokenKey: ColorValue]) {
            for (key, value) in overrides {
                self[key] = value
            }
        }

        static let liquidGlassLight = TokenPalette(
            canvas: ColorValue(hex: "#F3F4F6")!,
            ice: ColorValue(hex: "#E4ECF4")!,
            silver: ColorValue(hex: "#F1EEEA")!,
            mint: ColorValue(hex: "#E3F0EA")!,
            surface: ColorValue(hex: "#FFFFFFE6")!,
            tile: ColorValue(hex: "#F4F4F6")!,
            hover: ColorValue(hex: "#ECEEF2")!,
            ink: ColorValue(hex: "#111114")!,
            secondary: ColorValue(hex: "#63636A")!,
            muted: ColorValue(hex: "#9C9CA3")!,
            selected: ColorValue(hex: "#111114EB")!,
            onSelected: ColorValue(hex: "#FFFFFF")!,
            focus: ColorValue(hex: "#111114")!,
            line: ColorValue(hex: "#11111412")!,
            rim: ColorValue(hex: "#FFFFFFE6")!,
            shadow: ColorValue(hex: "#0000000D")!,
            positive: ColorValue(hex: "#1A9E6F")!,
            warning: ColorValue(hex: "#D97706")!,
            error: ColorValue(hex: "#D9480F")!,
            positiveText: ColorValue(hex: "#0E6F4E")!,
            warningText: ColorValue(hex: "#9A5200")!,
            errorText: ColorValue(hex: "#B33606")!,
            glassFallback: ColorValue(hex: "#FFFFFFC2")!
        )

        static let liquidGlassDark = TokenPalette(
            canvas: ColorValue(hex: "#111215")!,
            ice: ColorValue(hex: "#17202B")!,
            silver: ColorValue(hex: "#1B1917")!,
            mint: ColorValue(hex: "#121F1B")!,
            surface: ColorValue(hex: "#1C1D22EB")!,
            tile: ColorValue(hex: "#26282F")!,
            hover: ColorValue(hex: "#2E3039")!,
            ink: ColorValue(hex: "#F4F4F7")!,
            secondary: ColorValue(hex: "#9C9CA5")!,
            muted: ColorValue(hex: "#6E6E76")!,
            selected: ColorValue(hex: "#F4F4F7F2")!,
            onSelected: ColorValue(hex: "#111114")!,
            focus: ColorValue(hex: "#F4F4F7")!,
            line: ColorValue(hex: "#FFFFFF14")!,
            rim: ColorValue(hex: "#FFFFFF29")!,
            shadow: ColorValue(hex: "#0000005C")!,
            positive: ColorValue(hex: "#2CC28B")!,
            warning: ColorValue(hex: "#F59E0B")!,
            error: ColorValue(hex: "#F26538")!,
            positiveText: ColorValue(hex: "#2CC28B")!,
            warningText: ColorValue(hex: "#FBBF24")!,
            errorText: ColorValue(hex: "#FF7A52")!,
            glassFallback: ColorValue(hex: "#23252CD6")!
        )

        static func liquidGlass(for mode: ResolvedMode) -> TokenPalette {
            mode == .light ? liquidGlassLight : liquidGlassDark
        }
    }

    struct CommonTokens: Equatable, Hashable {
        var typeTitle: FontSpec
        var typeSection: FontSpec
        var typeBody: FontSpec
        var typeCaption: FontSpec
        var typeNumber: FontSpec
        var spaceInline: Double
        var spaceRow: Double
        var spaceCard: Double
        var spacePage: Double
        var spaceSection: Double
        var radiusCard: Double
        var radiusHero: Double
        var radiusWell: Double
        var strokeThin: Double
        var strokeFocus: Double
        var materialContent: MaterialKind
        var materialFloating: MaterialKind
        var materialPrimary: MaterialKind
        var motionFeedback: Int
        var motionTransition: Int
        var iconFamily: IconFamily

        static let liquidGlassDefault = CommonTokens(
            typeTitle: FontSpec(family: .system, size: 32, weight: 700, tabular: false),
            typeSection: FontSpec(family: .system, size: 20, weight: 600, tabular: false),
            typeBody: FontSpec(family: .system, size: 15, weight: 400, tabular: false),
            typeCaption: FontSpec(family: .system, size: 12, weight: 500, tabular: false),
            typeNumber: FontSpec(family: .system, size: 26, weight: 600, tabular: true),
            spaceInline: 8,
            spaceRow: 12,
            spaceCard: 14,
            spacePage: 16,
            spaceSection: 28,
            radiusCard: 26,
            radiusHero: 28,
            radiusWell: 9,
            strokeThin: 0.5,
            strokeFocus: 2.0,
            materialContent: .solid,
            materialFloating: .glass,
            materialPrimary: .inkGlass,
            motionFeedback: 100,
            motionTransition: 200,
            iconFamily: .outline
        )

        mutating func apply(_ overrides: PartialCommonTokens) {
            if let v = overrides.typeTitle { typeTitle = v }
            if let v = overrides.typeSection { typeSection = v }
            if let v = overrides.typeBody { typeBody = v }
            if let v = overrides.typeCaption { typeCaption = v }
            if let v = overrides.typeNumber { typeNumber = v }
            if let v = overrides.spaceInline { spaceInline = v }
            if let v = overrides.spaceRow { spaceRow = v }
            if let v = overrides.spaceCard { spaceCard = v }
            if let v = overrides.spacePage { spacePage = v }
            if let v = overrides.spaceSection { spaceSection = v }
            if let v = overrides.radiusCard { radiusCard = v }
            if let v = overrides.radiusHero { radiusHero = v }
            if let v = overrides.radiusWell { radiusWell = v }
            if let v = overrides.strokeThin { strokeThin = v }
            if let v = overrides.strokeFocus { strokeFocus = v }
            if let v = overrides.materialContent { materialContent = v }
            if let v = overrides.materialFloating { materialFloating = v }
            if let v = overrides.materialPrimary { materialPrimary = v }
            if let v = overrides.motionFeedback { motionFeedback = v }
            if let v = overrides.motionTransition { motionTransition = v }
            if let v = overrides.iconFamily { iconFamily = v }
        }
    }

    struct PartialCommonTokens: Equatable, Hashable {
        var typeTitle: FontSpec? = nil
        var typeSection: FontSpec? = nil
        var typeBody: FontSpec? = nil
        var typeCaption: FontSpec? = nil
        var typeNumber: FontSpec? = nil
        var spaceInline: Double? = nil
        var spaceRow: Double? = nil
        var spaceCard: Double? = nil
        var spacePage: Double? = nil
        var spaceSection: Double? = nil
        var radiusCard: Double? = nil
        var radiusHero: Double? = nil
        var radiusWell: Double? = nil
        var strokeThin: Double? = nil
        var strokeFocus: Double? = nil
        var materialContent: MaterialKind? = nil
        var materialFloating: MaterialKind? = nil
        var materialPrimary: MaterialKind? = nil
        var motionFeedback: Int? = nil
        var motionTransition: Int? = nil
        var iconFamily: IconFamily? = nil
    }

    struct StyleOverride: Equatable, Hashable {
        var slots: [Slot: String] = [:]
        var states: [ControlState: [Slot: String]] = [:]
    }

    struct PreviewPaths: Equatable, Hashable {
        var light: String? = nil
        var dark: String? = nil
    }

    struct ThemeDefinition: Equatable {
        let schemaVersion: Int
        let id: String
        let version: SemVer
        let minAppVersion: SemVer
        let name: [String: String]
        let base: String
        let commonTokens: PartialCommonTokens
        let lightTokens: [ColorTokenKey: ColorValue]
        let darkTokens: [ColorTokenKey: ColorValue]
        let recipes: [StyleGroup: StyleOverride]
        let components: [ComponentID: StyleOverride]
        let previews: PreviewPaths
        let isBuiltin: Bool

        func localizedName(preferredLanguages: [String] = []) -> String {
            Self.resolveLocalizedName(from: name, fallbackID: id, preferredLanguages: preferredLanguages)
        }

        static func resolveLocalizedName(
            from map: [String: String],
            fallbackID: String,
            preferredLanguages: [String]
        ) -> String {
            func normalize(_ tag: String) -> String {
                tag.replacingOccurrences(of: "_", with: "-").lowercased()
            }
            let normalizedEntries: [(raw: String, normalized: String, value: String)] = map.keys
                .sorted()
                .compactMap { k in
                    guard let v = map[k], !v.isEmpty else { return nil }
                    return (k, normalize(k), v)
                }

            for lang in preferredLanguages {
                let norm = normalize(lang)
                if let exact = normalizedEntries.first(where: { $0.normalized == norm }) {
                    return exact.value
                }
                let baseLang = norm.split(separator: "-").first.map(String.init) ?? norm
                if !baseLang.isEmpty {
                    if let exactBase = normalizedEntries.first(where: { $0.normalized == baseLang }) {
                        return exactBase.value
                    }
                    if let prefixMatch = normalizedEntries.first(where: { $0.normalized.hasPrefix(baseLang + "-") }) {
                        return prefixMatch.value
                    }
                }
            }
            if let en = map["en"], !en.isEmpty {
                return en
            }
            return fallbackID
        }
    }

    // MARK: - Environment & Concentric Radius

    struct Environment: Equatable {
        var systemMode: ResolvedMode
        var highContrast: Bool
        var reduceTransparency: Bool
        var reduceMotion: Bool
        var supportsGlass: Bool
        var fontScale: Double
        var appVersion: SemVer

        init(
            systemMode: ResolvedMode = .light,
            highContrast: Bool = false,
            reduceTransparency: Bool = false,
            reduceMotion: Bool = false,
            supportsGlass: Bool = true,
            fontScale: Double = 1.0,
            appVersion: SemVer = SemVer(2, 8, 0)
        ) {
            self.systemMode = systemMode
            self.highContrast = highContrast
            self.reduceTransparency = reduceTransparency
            self.reduceMotion = reduceMotion
            self.supportsGlass = supportsGlass
            self.fontScale = fontScale
            self.appVersion = appVersion
        }
    }

    /// Concentric inner radius per THEME.md §3.2: outer - inset, lower-bounded at 0.
    static func concentricRadius(outer: Double, inset: Double) -> Double {
        max(0.0, outer - inset)
    }

    // MARK: - Built-in Themes & Zero-IO Emergency Monochrome Fallback

    enum BuiltinThemes {
        static let liquidGlassID = "liquid-glass"
        static let hybridNeumorphismID = "hybrid-neumorphism"
        static let minimalMonochromeID = "minimal-monochrome"

        static let liquidGlass = ThemeDefinition(
            schemaVersion: 1,
            id: liquidGlassID,
            version: SemVer(1, 0, 0),
            minAppVersion: SemVer(2, 8, 0),
            name: [
                "zh-CN": "液态玻璃",
                "en": "Liquid Glass"
            ],
            base: liquidGlassID,
            commonTokens: PartialCommonTokens(),
            lightTokens: [:],
            darkTokens: [:],
            recipes: [:],
            components: [:],
            previews: PreviewPaths(),
            isBuiltin: true
        )

        /// Compile-time Hybrid Neumorphism theme (offline zero-IO baseline aligned with themes/hybrid-neumorphism/theme.json).
        /// Monochrome solid surfaces for information layers; tactile native relief reserved for controls.
        static let hybridNeumorphism = ThemeDefinition(
            schemaVersion: 1,
            id: hybridNeumorphismID,
            version: SemVer(1, 0, 0),
            minAppVersion: SemVer(2, 8, 0),
            name: [
                "zh-CN": "混合新拟态",
                "en": "Hybrid Neumorphism"
            ],
            base: liquidGlassID,
            commonTokens: PartialCommonTokens(
                spaceCard: 18,
                radiusCard: 18,
                radiusHero: 22,
                radiusWell: 10,
                strokeThin: 1.0,
                strokeFocus: 2.0,
                materialContent: .solid,
                materialFloating: .solid,
                materialPrimary: .solid,
                motionFeedback: 120,
                motionTransition: 180
            ),
            lightTokens: [
                .canvas: ColorValue(hex: "#EDF1F6")!,
                .ice: ColorValue(hex: "#E9EEF4")!,
                .silver: ColorValue(hex: "#F0EFEA")!,
                .mint: ColorValue(hex: "#E5EFEA")!,
                .surface: ColorValue(hex: "#F7F9FC")!,
                .tile: ColorValue(hex: "#E1E6ED")!,
                .hover: ColorValue(hex: "#E6ECF3")!,
                .ink: ColorValue(hex: "#273345")!,
                .secondary: ColorValue(hex: "#505F74")!,
                .muted: ColorValue(hex: "#607085")!,
                .selected: ColorValue(hex: "#273345")!,
                .onSelected: ColorValue(hex: "#FFFFFF")!,
                .focus: ColorValue(hex: "#273345")!,
                .line: ColorValue(hex: "#3F526424")!,
                .rim: ColorValue(hex: "#FFFFFFF0")!,
                .shadow: ColorValue(hex: "#6E7F9952")!,
                .glassFallback: ColorValue(hex: "#EDF1F6")!,
            ],
            darkTokens: [
                .canvas: ColorValue(hex: "#252931")!,
                .ice: ColorValue(hex: "#222731")!,
                .silver: ColorValue(hex: "#282A2E")!,
                .mint: ColorValue(hex: "#212B28")!,
                .surface: ColorValue(hex: "#2D323A")!,
                .tile: ColorValue(hex: "#20242B")!,
                .hover: ColorValue(hex: "#343A44")!,
                .ink: ColorValue(hex: "#F1F4F7")!,
                .secondary: ColorValue(hex: "#B9C3D1")!,
                .muted: ColorValue(hex: "#94A0B0")!,
                .selected: ColorValue(hex: "#F1F4F7")!,
                .onSelected: ColorValue(hex: "#18191D")!,
                .focus: ColorValue(hex: "#F1F4F7")!,
                .line: ColorValue(hex: "#D7E4FF1F")!,
                .rim: ColorValue(hex: "#4A515EE0")!,
                .shadow: ColorValue(hex: "#0C0E12B8")!,
                .glassFallback: ColorValue(hex: "#252931")!,
            ],
            recipes: [
                .surface: StyleOverride(slots: [
                    .fill: "$color.surface",
                    .line: "$color.line",
                    .gap: "$space.card",
                    .radius: "$radius.card",
                ]),
                .action: StyleOverride(
                    slots: [
                        .fill: "$color.canvas",
                        .line: "$color.rim",
                        .material: "$material.floating",
                    ],
                    states: [
                        .hover: [.fill: "$color.hover"],
                        .pressed: [.fill: "$color.tile"],
                    ]
                ),
                .choice: StyleOverride(
                    slots: [
                        .fill: "$color.canvas",
                        .line: "$color.line",
                        .gap: "$space.inline",
                    ],
                    states: [
                        .hover: [.fill: "$color.hover"],
                        .selected: [.fill: "$color.selected", .text: "$color.onSelected"],
                    ]
                ),
                .toggle: StyleOverride(
                    slots: [
                        .track: "$color.tile",
                        .indicator: "$color.ink",
                        .line: "$color.rim",
                    ],
                    states: [
                        .hover: [.track: "$color.hover"],
                    ]
                ),
                .range: StyleOverride(slots: [
                    .track: "$color.tile",
                    .indicator: "$color.ink",
                    .line: "$color.rim",
                ]),
                .progress: StyleOverride(slots: [
                    .track: "$color.tile",
                    .indicator: "$color.ink",
                ]),
                .chrome: StyleOverride(slots: [
                    .fill: "$color.canvas",
                    .line: "$color.line",
                    .material: "$material.floating",
                ]),
                .overlay: StyleOverride(slots: [
                    .fill: "$color.surface",
                    .material: "$material.floating",
                ]),
            ],
            components: [:],
            previews: PreviewPaths(),
            isBuiltin: true
        )

        /// Compile-time minimal monochrome emergency fallback snapshot.
        /// Bypasses JSON parser completely and never fails.
        static func minimalMonochromeSnapshot(
            environment: Environment = Environment(),
            sequence: UInt64 = 0
        ) -> ThemeSnapshot {
            let mode = environment.systemMode
            var palette = TokenPalette.liquidGlass(for: mode)
            palette.surface = palette.surface.withAlpha(0xFF)
            palette.glassFallback = palette.canvas.withAlpha(0xFF)
            if environment.highContrast {
                palette.line = palette.line.withMinAlpha(0x59)
                palette.surface = palette.surface.withMinAlpha(0xF5)
            }
            var common = CommonTokens.liquidGlassDefault
            common.materialContent = .solid
            common.materialFloating = .solid
            common.materialPrimary = .solid
            common.motionFeedback = 0
            common.motionTransition = 0
            if environment.highContrast {
                common.strokeThin = max(common.strokeThin, 1.0)
                common.strokeFocus = max(common.strokeFocus, 2.5)
            }
            return ThemeSnapshot(
                themeId: minimalMonochromeID,
                version: SemVer(1, 0, 0),
                name: [
                    "zh-CN": "最小单色保底",
                    "en": "Minimal Monochrome"
                ],
                appearance: .system,
                resolvedMode: mode,
                environment: environment,
                sequence: sequence,
                isEmergencyFallback: true,
                palette: palette,
                common: common,
                savedMotionFeedback: 0,
                savedMotionTransition: 0,
                recipes: [:],
                components: [:],
                previews: PreviewPaths()
            )
        }
    }

    // MARK: - D14 Forward-Looking Slots (core-rs alignment)

    enum SemanticTone: String, CaseIterable, Equatable, Hashable, Codable {
        case neutral
        case positive
        case warning
        case error
    }

    enum PeerConnectionState: String, CaseIterable, Equatable, Hashable, Codable {
        case online
        case reconnecting
        case offline
    }

    struct PeerNodeBadge: Equatable, Hashable, Codable {
        let peerId: String
        let displayName: String
        let status: PeerConnectionState
        let rttMs: Int?
    }

    enum AudioSyncMode: String, CaseIterable, Equatable, Hashable, Codable {
        case solo
        case sync
    }

    struct AudioSyncBadge: Equatable, Hashable, Codable {
        let mode: AudioSyncMode
        let delayMs: Int
        let bluetoothCalibrated: Bool
    }

    enum AgentSessionState: String, CaseIterable, Equatable, Hashable, Codable {
        case idle
        case running
        case awaitingReview
        case blocked
    }

    struct AgentSessionBadge: Equatable, Hashable, Codable {
        let sessionId: String?
        let state: AgentSessionState
        let summary: String
    }

    static func semanticTone(for peer: PeerNodeBadge) -> SemanticTone {
        switch peer.status {
        case .online: return .positive
        case .reconnecting: return .warning
        case .offline: return .neutral
        }
    }

    static func semanticTone(for audio: AudioSyncBadge) -> SemanticTone {
        switch audio.mode {
        case .solo:
            return .neutral
        case .sync:
            return audio.bluetoothCalibrated ? .positive : .warning
        }
    }

    static func semanticTone(for agent: AgentSessionBadge) -> SemanticTone {
        switch agent.state {
        case .idle: return .neutral
        case .running: return .positive
        case .awaitingReview: return .warning
        case .blocked: return .error
        }
    }

    /// Maps D14 semantic tone strictly to authorized monochrome + signal colors (never blue/purple).
    static func semanticColors(for tone: SemanticTone, in palette: TokenPalette) -> (signal: ColorValue, text: ColorValue) {
        switch tone {
        case .neutral: return (palette.ink, palette.secondary)
        case .positive: return (palette.positive, palette.positiveText)
        case .warning: return (palette.warning, palette.warningText)
        case .error: return (palette.error, palette.errorText)
        }
    }

    // MARK: - Isolated Preview Launch Guard

    enum PreviewLaunchMode {
        static let environmentKey = "MIDISPLAY_PREVIEW_UI_P2"

        static func from(environment: [String: String]) -> Bool {
            environment[environmentKey] == "1"
        }
    }
}
