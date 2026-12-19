import Foundation

extension UITheme {

    // MARK: - Resolved Component Slots

    struct ResolvedComponentSlots: Equatable {
        let component: ComponentID
        let group: StyleGroup
        let effectiveStates: [ControlState]
        let tokenRefs: [Slot: String]

        let fill: ColorValue?
        let text: ColorValue?
        let detail: ColorValue?
        let line: ColorValue?
        let track: ColorValue?
        let indicator: ColorValue?
        let mark: ColorValue?
        let labelFont: FontSpec?
        let valueFont: FontSpec?
        let gap: Double?
        let radius: Double?
        let stroke: Double?
        let material: MaterialKind?
        let icons: IconFamily?
        let duration: Int?
    }

    // MARK: - Immutable Theme Snapshot

    struct ThemeSnapshot: Equatable {
        let themeId: String
        let version: SemVer
        let name: [String: String]
        let appearance: AppearanceMode
        let resolvedMode: ResolvedMode
        let environment: Environment
        let sequence: UInt64
        let isEmergencyFallback: Bool

        let palette: TokenPalette
        let common: CommonTokens
        let savedMotionFeedback: Int
        let savedMotionTransition: Int

        let recipes: [StyleGroup: StyleOverride]
        let components: [ComponentID: StyleOverride]
        let previews: PreviewPaths

        func localizedName(preferredLanguages: [String] = []) -> String {
            ThemeDefinition.resolveLocalizedName(
                from: name,
                fallbackID: themeId,
                preferredLanguages: preferredLanguages
            )
        }

        func concentricRadius(outer: Double, inset: Double) -> Double {
            UITheme.concentricRadius(outer: outer, inset: inset)
        }

        func color(for tokenRef: String) -> ColorValue? {
            guard tokenRef.hasPrefix("$") else { return nil }
            let raw = String(tokenRef.dropFirst())
            guard let key = ColorTokenKey(rawValue: raw) else { return nil }
            return palette[key]
        }

        func font(for tokenRef: String) -> FontSpec? {
            switch tokenRef {
            case "$type.title": return common.typeTitle
            case "$type.section": return common.typeSection
            case "$type.body": return common.typeBody
            case "$type.caption": return common.typeCaption
            case "$type.number": return common.typeNumber
            default: return nil
            }
        }

        func metric(for tokenRef: String) -> Double? {
            switch tokenRef {
            case "$space.inline": return common.spaceInline
            case "$space.row": return common.spaceRow
            case "$space.card": return common.spaceCard
            case "$space.page": return common.spacePage
            case "$space.section": return common.spaceSection
            case "$radius.card": return common.radiusCard
            case "$radius.hero": return common.radiusHero
            case "$radius.well": return common.radiusWell
            case "$stroke.thin": return common.strokeThin
            case "$stroke.focus": return common.strokeFocus
            default: return nil
            }
        }

        func material(for tokenRef: String) -> MaterialKind? {
            switch tokenRef {
            case "$material.content": return common.materialContent
            case "$material.floating": return common.materialFloating
            case "$material.primary": return common.materialPrimary
            default: return nil
            }
        }

        func iconFamily(for tokenRef: String) -> IconFamily? {
            tokenRef == "$icon.family" ? common.iconFamily : nil
        }

        func duration(for tokenRef: String) -> Int? {
            switch tokenRef {
            case "$motion.feedback": return common.motionFeedback
            case "$motion.transition": return common.motionTransition
            default: return nil
            }
        }

        func resolvedSlots(
            for component: ComponentID,
            activeStates: Set<ControlState> = []
        ) -> ResolvedComponentSlots {
            let group = Registry.styleGroup(for: component)
            let open = Registry.openSlots(for: group)

            // 1. Static built-in defaults (group + slot defaults)
            var refs = Resolver.staticDefaultSlotRefs(for: group, openSlots: open)

            // 2. Theme recipe static slots
            if let recipeSlots = recipes[group]?.slots {
                for (slot, ref) in recipeSlots where open.contains(slot) {
                    refs[slot] = ref
                }
            }

            // 3. Theme component static slots
            if let compSlots = components[component]?.slots {
                for (slot, ref) in compSlots where open.contains(slot) {
                    refs[slot] = ref
                }
            }

            // 4. Filter active states (disabled suppresses hover, pressed, dragging) & order by priority
            let isDisabled = activeStates.contains(.disabled)
            let effectiveStates = ControlState.orderedByPriority.filter { state in
                guard activeStates.contains(state) else { return false }
                if isDisabled && (state == .hover || state == .pressed || state == .dragging) {
                    return false
                }
                return true
            }

            // 5. Layer state overrides in ascending priority: built-in -> recipe -> component
            for state in effectiveStates {
                let builtinState = Resolver.builtinStateSlotRefs(for: group, state: state, openSlots: open)
                for (slot, ref) in builtinState where open.contains(slot) && Registry.stateMutableSlots.contains(slot) {
                    refs[slot] = ref
                }
                if let recipeState = recipes[group]?.states[state] {
                    for (slot, ref) in recipeState where open.contains(slot) && Registry.stateMutableSlots.contains(slot) {
                        refs[slot] = ref
                    }
                }
                if let compState = components[component]?.states[state] {
                    for (slot, ref) in compState where open.contains(slot) && Registry.stateMutableSlots.contains(slot) {
                        refs[slot] = ref
                    }
                }
            }

            return ResolvedComponentSlots(
                component: component,
                group: group,
                effectiveStates: effectiveStates,
                tokenRefs: refs,
                fill: refs[.fill].flatMap { color(for: $0) },
                text: refs[.text].flatMap { color(for: $0) },
                detail: refs[.detail].flatMap { color(for: $0) },
                line: refs[.line].flatMap { color(for: $0) },
                track: refs[.track].flatMap { color(for: $0) },
                indicator: refs[.indicator].flatMap { color(for: $0) },
                mark: refs[.mark].flatMap { color(for: $0) },
                labelFont: refs[.labelFont].flatMap { font(for: $0) },
                valueFont: refs[.valueFont].flatMap { font(for: $0) },
                gap: refs[.gap].flatMap { metric(for: $0) },
                radius: refs[.radius].flatMap { metric(for: $0) },
                stroke: refs[.stroke].flatMap { metric(for: $0) },
                material: refs[.material].flatMap { material(for: $0) },
                icons: refs[.icons].flatMap { iconFamily(for: $0) },
                duration: refs[.duration].flatMap { duration(for: $0) }
            )
        }
    }

    // MARK: - Deterministic 3-Layer Resolver

    enum Resolver {
        static func effectiveMode(for appearance: AppearanceMode, systemMode: ResolvedMode) -> ResolvedMode {
            switch appearance {
            case .system: return systemMode
            case .light: return .light
            case .dark: return .dark
            }
        }

        static func resolve(
            definition: ThemeDefinition,
            appearance: AppearanceMode,
            environment: Environment = Environment(),
            sequence: UInt64 = 0
        ) -> ThemeSnapshot {
            let mode = effectiveMode(for: appearance, systemMode: environment.systemMode)

            // Layer 1 -> Layer 2 -> Layer 3: liquid-glass defaults -> common -> light/dark
            var common = CommonTokens.liquidGlassDefault
            common.apply(definition.commonTokens)

            var palette = TokenPalette.liquidGlass(for: mode)
            palette.apply(mode == .light ? definition.lightTokens : definition.darkTokens)

            // Capture configured motion durations before reduceMotion degradation
            let savedFeedback = common.motionFeedback
            let savedTransition = common.motionTransition

            // Accessibility & capability degradation
            if environment.reduceMotion {
                common.motionFeedback = 0
                common.motionTransition = 0
            }

            if environment.reduceTransparency || !environment.supportsGlass {
                if common.materialFloating == .glass {
                    common.materialFloating = .solid
                }
                if common.materialPrimary == .inkGlass {
                    common.materialPrimary = .solid
                }
                if environment.reduceTransparency {
                    palette.glassFallback = palette.glassFallback.withAlpha(0xFF)
                }
            }

            if environment.highContrast {
                palette.line = palette.line.withMinAlpha(0x59)
                palette.surface = palette.surface.withMinAlpha(0xF5)
                common.strokeThin = max(common.strokeThin, 1.0)
                common.strokeFocus = max(common.strokeFocus, 2.5)
                common.materialFloating = .solid
                common.materialPrimary = .solid
            }

            return ThemeSnapshot(
                themeId: definition.id,
                version: definition.version,
                name: definition.name,
                appearance: appearance,
                resolvedMode: mode,
                environment: environment,
                sequence: sequence,
                isEmergencyFallback: false,
                palette: palette,
                common: common,
                savedMotionFeedback: savedFeedback,
                savedMotionTransition: savedTransition,
                recipes: definition.recipes,
                components: definition.components,
                previews: definition.previews
            )
        }

        static func baseDefaultTokenRef(for slot: Slot) -> String {
            switch slot {
            case .fill: return "$color.surface"
            case .text: return "$color.ink"
            case .detail: return "$color.secondary"
            case .line: return "$color.line"
            case .track: return "$color.tile"
            case .indicator: return "$color.ink"
            case .mark: return "$color.ink"
            case .labelFont: return "$type.body"
            case .valueFont: return "$type.number"
            case .gap: return "$space.inline"
            case .radius: return "$radius.card"
            case .stroke: return "$stroke.thin"
            case .material: return "$material.content"
            case .icons: return "$icon.family"
            case .duration: return "$motion.feedback"
            }
        }

        static func staticDefaultSlotRefs(for group: StyleGroup, openSlots: Set<Slot>) -> [Slot: String] {
            var refs: [Slot: String] = [:]
            for slot in openSlots {
                refs[slot] = baseDefaultTokenRef(for: slot)
            }
            switch group {
            case .surface:
                if openSlots.contains(.gap) { refs[.gap] = "$space.card" }
            case .chrome:
                if openSlots.contains(.material) { refs[.material] = "$material.floating" }
            case .overlay:
                if openSlots.contains(.material) { refs[.material] = "$material.floating" }
            default:
                break
            }
            return refs
        }

        static func builtinStateSlotRefs(
            for group: StyleGroup,
            state: ControlState,
            openSlots: Set<Slot>
        ) -> [Slot: String] {
            var refs: [Slot: String] = [:]
            switch state {
            case .selected:
                if group == .action || group == .choice {
                    if openSlots.contains(.fill) { refs[.fill] = "$color.selected" }
                    if openSlots.contains(.text) { refs[.text] = "$color.onSelected" }
                }
            case .warning:
                if openSlots.contains(.mark) { refs[.mark] = "$color.warning" }
                if openSlots.contains(.indicator) { refs[.indicator] = "$color.warning" }
                if openSlots.contains(.text) { refs[.text] = "$color.warningText" }
                if openSlots.contains(.detail) { refs[.detail] = "$color.warningText" }
            case .error:
                if openSlots.contains(.mark) { refs[.mark] = "$color.error" }
                if openSlots.contains(.indicator) { refs[.indicator] = "$color.error" }
                if openSlots.contains(.text) { refs[.text] = "$color.errorText" }
                if openSlots.contains(.detail) { refs[.detail] = "$color.errorText" }
            default:
                break
            }
            return refs
        }
    }
}
