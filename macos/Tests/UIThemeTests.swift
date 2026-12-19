import Foundation

private func uiThemeRepoRoot() -> URL? {
    let fm = FileManager.default
    let cwd = URL(fileURLWithPath: fm.currentDirectoryPath)
    if fm.fileExists(atPath: cwd.appendingPathComponent("DESIGN.md").path) {
        return cwd
    }
    let filePath = #filePath
    if filePath.hasPrefix("/") {
        let root = URL(fileURLWithPath: filePath)
            .deletingLastPathComponent() // macos/Tests
            .deletingLastPathComponent() // macos
            .deletingLastPathComponent() // repo root
        if fm.fileExists(atPath: root.appendingPathComponent("DESIGN.md").path) {
            return root
        }
    }
    return nil
}

private func expectThemeError(
    _ json: String,
    expectedDirectoryID: String? = nil,
    allowBuiltinID: Bool = false,
    appVersion: UITheme.SemVer? = nil,
    path expectedPath: String,
    category expectedCategory: UITheme.ErrorCategory,
    context: String = ""
) {
    let res = UITheme.Validator.validate(
        data: Data(json.utf8),
        expectedDirectoryID: expectedDirectoryID,
        allowBuiltinID: allowBuiltinID,
        appVersion: appVersion
    )
    switch res {
    case .success(let def):
        preconditionFailure("Expected validation failure (\(context)) at '\(expectedPath)' [\(expectedCategory.rawValue)], but succeeded for \(def.id)")
    case .failure(let err):
        precondition(
            err.path == expectedPath && err.category == expectedCategory,
            "Mismatch (\(context)): expected path='\(expectedPath)' cat=\(expectedCategory.rawValue), got path='\(err.path)' cat=\(err.category.rawValue) msg='\(err.message)'"
        )
    }
}

private func expectThemeValid(
    _ json: String,
    expectedDirectoryID: String? = nil,
    allowBuiltinID: Bool = false,
    appVersion: UITheme.SemVer? = UITheme.SemVer(2, 8, 0)
) -> UITheme.ThemeDefinition {
    let res = UITheme.Validator.validate(
        data: Data(json.utf8),
        expectedDirectoryID: expectedDirectoryID,
        allowBuiltinID: allowBuiltinID,
        appVersion: appVersion
    )
    switch res {
    case .success(let def):
        return def
    case .failure(let err):
        preconditionFailure("Expected valid theme JSON, got error: \(err)")
    }
}

func runUIThemeTests() {
    typealias T = UITheme

    // MARK: - 1. Registry: 63 Components & 13 Style Groups

    do {
        precondition(T.ComponentID.allCases.count == 63, "Expected exactly 63 components")
        precondition(T.StyleGroup.allCases.count == 13, "Expected exactly 13 style groups")
        precondition(T.Slot.allCases.count == 15, "Expected exactly 15 slots")
        precondition(T.ControlState.allCases.count == 8, "Expected exactly 8 control states")
        precondition(T.ColorTokenKey.allCases.count == 23, "Expected exactly 23 color tokens")
        precondition(T.CommonTokenKey.allCases.count == 21, "Expected exactly 21 common tokens")
        precondition(T.Registry.componentToGroup.count == 63)

        let expectedCounts: [T.StyleGroup: Int] = [
            .surface: 10, .action: 3, .choice: 6, .toggle: 2, .range: 4,
            .field: 4, .status: 9, .progress: 3, .native: 2, .chrome: 4,
            .form: 7, .diagram: 5, .overlay: 4,
        ]
        var seen = Set<T.ComponentID>()
        for group in T.StyleGroup.allCases {
            let members = T.Registry.components(in: group)
            precondition(members.count == expectedCounts[group], "Group \(group.rawValue) count mismatch: \(members.count)")
            for c in members {
                precondition(!seen.contains(c), "Duplicate component mapping: \(c.rawValue)")
                seen.insert(c)
                precondition(T.Registry.styleGroup(for: c) == group)
            }
            precondition(!T.Registry.openSlots(for: group).isEmpty)
        }
        precondition(seen.count == 63)

        // Spot-check group slot whitelists
        precondition(T.Registry.openSlots(for: .surface) == [.fill, .text, .detail, .line, .labelFont, .gap, .radius])
        precondition(T.Registry.openSlots(for: .action) == [.fill, .text, .line, .labelFont, .gap, .icons, .material, .duration])
        precondition(T.Registry.openSlots(for: .choice) == [.fill, .text, .line, .labelFont, .gap, .icons, .duration])
        precondition(T.Registry.openSlots(for: .toggle) == [.track, .indicator, .line, .duration])
        precondition(T.Registry.openSlots(for: .range) == [.track, .indicator, .line, .text, .valueFont, .stroke, .duration])
        precondition(T.Registry.openSlots(for: .field) == [.fill, .text, .detail, .line, .labelFont, .gap, .stroke])
        precondition(T.Registry.openSlots(for: .status) == [.text, .detail, .mark, .labelFont, .valueFont, .gap, .icons])
        precondition(T.Registry.openSlots(for: .progress) == [.track, .indicator, .text, .detail, .valueFont, .gap, .duration])
        precondition(T.Registry.openSlots(for: .native) == [.text, .labelFont, .icons])
        precondition(T.Registry.openSlots(for: .chrome) == [.fill, .text, .detail, .line, .labelFont, .gap, .icons, .material, .duration])
        precondition(T.Registry.openSlots(for: .form) == [.text, .detail, .labelFont, .line, .gap, .icons])
        precondition(T.Registry.openSlots(for: .diagram) == [.fill, .text, .line, .mark, .stroke, .labelFont])
        precondition(T.Registry.openSlots(for: .overlay) == [.fill, .text, .detail, .mark, .labelFont, .valueFont, .material, .duration])

        // Verify stateMutableSlots & priority order
        precondition(T.Registry.stateMutableSlots == [.fill, .text, .detail, .line, .track, .indicator, .mark])
        precondition(T.ControlState.orderedByPriority == [.hover, .pressed, .dragging, .selected, .busy, .warning, .error, .disabled])
    }

    // MARK: - 2. ColorValue, SemVer, Concentric Radius

    do {
        let c6 = T.ColorValue(hex: "#1a9e6f")!
        precondition(c6.r == 0x1A && c6.g == 0x9E && c6.b == 0x6F && c6.a == 0xFF)
        precondition(c6.hexRGBA == "#1A9E6FFF")
        precondition(c6.argb32 == 0xFF1A9E6F)
        precondition(c6.rgb24 == 0x1A9E6F)
        precondition(!c6.isBannedDesignBlue)

        let c8 = T.ColorValue(hex: "#111114eb")!
        precondition(c8.a == 0xEB && c8.hexRGBA == "#111114EB" && c8.argb32 == 0xEB111114)
        precondition(c8.withAlpha(0xFF).a == 0xFF)
        precondition(c8.withMinAlpha(0xF5).a == 0xF5)
        precondition(c8.withMinAlpha(0x59).a == 0xEB)

        precondition(T.ColorValue(hex: "#0071E3")!.isBannedDesignBlue)
        precondition(T.ColorValue(hex: "#007AFF80")!.isBannedDesignBlue)
        precondition(T.ColorValue(hex: "111114") == nil)
        precondition(T.ColorValue(hex: "#111") == nil)
        precondition(T.ColorValue(hex: "#11111") == nil)
        precondition(T.ColorValue(hex: "#111114GGG") == nil)

        precondition(T.SemVer(strict: "2.8.0") == T.SemVer(2, 8, 0))
        precondition(T.SemVer(strict: "0.0.0") == T.SemVer(0, 0, 0))
        precondition(T.SemVer(strict: "v1.0.0") == nil)
        precondition(T.SemVer(strict: "1.0") == nil)
        precondition(T.SemVer(strict: "1.0.0-beta") == nil)
        precondition(T.SemVer(strict: "01.0.0") == nil)
        precondition(T.SemVer(2, 8, 0) < T.SemVer(2, 9, 0))

        // Concentric radius lower bound is strictly 0
        precondition(T.concentricRadius(outer: 26, inset: 14) == 12)
        precondition(T.concentricRadius(outer: 10, inset: 14) == 0)
        precondition(T.concentricRadius(outer: 0, inset: 5) == 0)
    }

    // MARK: - 3. Resolution: liquid-glass, hybrid-neumorphism, quiet-ink, source-space, zero-values

    let quietInkJSON = """
    {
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
    }
    """

    let sourceSpaceJSON = """
    {
      "schemaVersion": 1,
      "id": "source-space",
      "version": "1.0.0",
      "minAppVersion": "2.8.0",
      "name": { "zh-CN": "疏朗切源", "en": "Source Spacing" },
      "base": "liquid-glass",
      "tokens": { "common": {}, "light": {}, "dark": {} },
      "components": {
        "Display-04": { "slots": { "gap": "$space.row" } }
      }
    }
    """

    let zeroValuesJSON = """
    {
      "schemaVersion": 1,
      "id": "zero-values",
      "version": "1.0.0",
      "minAppVersion": "2.8.0",
      "name": { "zh-CN": "零值验证", "en": "Zero Values" },
      "base": "liquid-glass",
      "tokens": {
        "common": {
          "space.inline": 0,
          "space.row": 0,
          "space.card": 0,
          "radius.card": 0,
          "radius.hero": 0,
          "radius.well": 0,
          "motion.feedback": 0,
          "motion.transition": 0
        },
        "light": {},
        "dark": {}
      }
    }
    """

    do {
        // Built-in liquid-glass light & dark
        let lgLight = T.Resolver.resolve(
            definition: T.BuiltinThemes.liquidGlass,
            appearance: .system,
            environment: T.Environment(systemMode: .light)
        )
        precondition(lgLight.resolvedMode == .light)
        precondition(lgLight.palette.canvas == T.ColorValue(hex: "#F3F4F6")!)
        precondition(lgLight.palette.surface == T.ColorValue(hex: "#FFFFFFE6")!)
        precondition(lgLight.palette.ink == T.ColorValue(hex: "#111114")!)
        precondition(lgLight.palette.glassFallback == T.ColorValue(hex: "#FFFFFFC2")!)
        precondition(lgLight.common.materialFloating == .glass)
        precondition(lgLight.common.materialPrimary == .inkGlass)
        precondition(lgLight.common.motionFeedback == 100 && lgLight.common.motionTransition == 200)
        precondition(lgLight.resolvedSlots(for: .shell03).material == .glass)
        precondition(lgLight.resolvedSlots(for: .base01).gap == 14)

        let lgDark = T.Resolver.resolve(
            definition: T.BuiltinThemes.liquidGlass,
            appearance: .dark,
            environment: T.Environment(systemMode: .light)
        )
        precondition(lgDark.resolvedMode == .dark)
        precondition(lgDark.palette.canvas == T.ColorValue(hex: "#111215")!)
        precondition(lgDark.palette.surface == T.ColorValue(hex: "#1C1D22EB")!)
        precondition(lgDark.palette.glassFallback == T.ColorValue(hex: "#23252CD6")!)

        // Built-in hybrid-neumorphism: solid materials, zero banned blue
        let hybLight = T.Resolver.resolve(
            definition: T.BuiltinThemes.hybridNeumorphism,
            appearance: .light,
            environment: T.Environment(systemMode: .light, supportsGlass: true)
        )
        precondition(hybLight.common.materialContent == .solid)
        precondition(hybLight.common.materialFloating == .solid)
        precondition(hybLight.common.materialPrimary == .solid)
        precondition(hybLight.palette.surface.a == 0xFF)
        for key in T.ColorTokenKey.allCases {
            precondition(!hybLight.palette[key].isBannedDesignBlue)
        }
        let hybDark = T.Resolver.resolve(
            definition: T.BuiltinThemes.hybridNeumorphism,
            appearance: .dark,
            environment: T.Environment(systemMode: .dark, supportsGlass: true)
        )
        for key in T.ColorTokenKey.allCases {
            precondition(!hybDark.palette[key].isBannedDesignBlue)
        }

        // quiet-ink THEME.md §4.2 exact expectations
        let quietDef = expectThemeValid(quietInkJSON, expectedDirectoryID: "quiet-ink")
        precondition(quietDef.localizedName(preferredLanguages: ["zh-CN"]) == "静墨")
        precondition(quietDef.localizedName(preferredLanguages: ["zh-Hans-CN"]) == "静墨")
        precondition(quietDef.localizedName(preferredLanguages: ["en-US"]) == "Quiet Ink")
        precondition(quietDef.localizedName(preferredLanguages: ["ja-JP"]) == "Quiet Ink")

        let quietLight = T.Resolver.resolve(
            definition: quietDef,
            appearance: .light,
            environment: T.Environment(systemMode: .light)
        )
        precondition(quietLight.palette.secondary == T.ColorValue(hex: "#595960")!)
        precondition(quietLight.resolvedSlots(for: .display04).gap == 12)
        precondition(quietLight.resolvedSlots(for: .base05).gap == 8)
        precondition(quietLight.resolvedSlots(for: .base06).valueFont?.size == 28)

        // Hover on unselected Display-04 -> #ECEEF2
        let d4Hover = quietLight.resolvedSlots(for: .display04, activeStates: [.hover])
        precondition(d4Hover.fill == T.ColorValue(hex: "#ECEEF2")!)
        precondition(d4Hover.text == T.ColorValue(hex: "#111114")!)

        // Hover + Selected -> Selected wins (#111114EB + #FFFFFF)
        let d4SelHover = quietLight.resolvedSlots(for: .display04, activeStates: [.hover, .selected])
        precondition(d4SelHover.fill == T.ColorValue(hex: "#111114EB")!)
        precondition(d4SelHover.text == T.ColorValue(hex: "#FFFFFF")!)

        // Disabled suppresses hover, pressed, dragging (while keeping selected)
        let d4DisHover = quietLight.resolvedSlots(for: .display04, activeStates: [.disabled, .hover, .pressed, .dragging])
        precondition(d4DisHover.effectiveStates == [.disabled])
        precondition(d4DisHover.fill == T.ColorValue(hex: "#FFFFFFE6")!, "hover must be suppressed when disabled")

        let d4DisSelHover = quietLight.resolvedSlots(for: .display04, activeStates: [.disabled, .selected, .hover])
        precondition(d4DisSelHover.effectiveStates == [.selected, .disabled])
        precondition(d4DisSelHover.fill == T.ColorValue(hex: "#111114EB")!)

        // Dark mode & reduceMotion preserving savedMotionTransition = 160
        let quietDarkReduced = T.Resolver.resolve(
            definition: quietDef,
            appearance: .dark,
            environment: T.Environment(systemMode: .light, reduceMotion: true)
        )
        precondition(quietDarkReduced.palette.secondary == T.ColorValue(hex: "#B5B5BC")!)
        precondition(quietDarkReduced.common.motionFeedback == 0)
        precondition(quietDarkReduced.common.motionTransition == 0)
        precondition(quietDarkReduced.savedMotionFeedback == 100)
        precondition(quietDarkReduced.savedMotionTransition == 160)

        // source-space: Display-04 gap 12, Base-05 unchanged 8
        let srcDef = expectThemeValid(sourceSpaceJSON, expectedDirectoryID: "source-space")
        let srcSnap = T.Resolver.resolve(definition: srcDef, appearance: .light)
        precondition(srcSnap.resolvedSlots(for: .display04).gap == 12)
        precondition(srcSnap.resolvedSlots(for: .base05).gap == 8)

        // zero-values: explicit 0 must never fall back to liquid-glass defaults
        let zeroDef = expectThemeValid(zeroValuesJSON, expectedDirectoryID: "zero-values")
        let zeroSnap = T.Resolver.resolve(definition: zeroDef, appearance: .light)
        precondition(zeroSnap.common.spaceInline == 0)
        precondition(zeroSnap.common.spaceRow == 0)
        precondition(zeroSnap.common.spaceCard == 0)
        precondition(zeroSnap.common.radiusCard == 0)
        precondition(zeroSnap.common.radiusHero == 0)
        precondition(zeroSnap.common.radiusWell == 0)
        precondition(zeroSnap.common.motionFeedback == 0)
        precondition(zeroSnap.common.motionTransition == 0)
        precondition(zeroSnap.savedMotionFeedback == 0)
        precondition(zeroSnap.savedMotionTransition == 0)
        precondition(zeroSnap.resolvedSlots(for: .base01).radius == 0)
        precondition(zeroSnap.resolvedSlots(for: .base01).gap == 0)

        // Accessibility degradations: reduceTransparency, supportsGlass=false, highContrast
        let noGlassSnap = T.Resolver.resolve(
            definition: T.BuiltinThemes.liquidGlass,
            appearance: .light,
            environment: T.Environment(systemMode: .light, supportsGlass: false)
        )
        precondition(noGlassSnap.common.materialFloating == .solid)
        precondition(noGlassSnap.common.materialPrimary == .solid)
        precondition(noGlassSnap.palette.glassFallback.a == 0xC2, "supportsGlass=false alone keeps glassFallback alpha")

        let reduceTransSnap = T.Resolver.resolve(
            definition: T.BuiltinThemes.liquidGlass,
            appearance: .light,
            environment: T.Environment(systemMode: .light, reduceTransparency: true, supportsGlass: true)
        )
        precondition(reduceTransSnap.common.materialFloating == .solid)
        precondition(reduceTransSnap.common.materialPrimary == .solid)
        precondition(reduceTransSnap.palette.glassFallback.a == 0xFF, "reduceTransparency forces opaque glassFallback")

        let highContrastSnap = T.Resolver.resolve(
            definition: T.BuiltinThemes.liquidGlass,
            appearance: .light,
            environment: T.Environment(systemMode: .light, highContrast: true, supportsGlass: true)
        )
        precondition(highContrastSnap.palette.line.a >= 0x59)
        precondition(highContrastSnap.palette.surface.a >= 0xF5)
        precondition(highContrastSnap.common.strokeThin >= 1.0)
        precondition(highContrastSnap.common.strokeFocus >= 2.5)
        precondition(highContrastSnap.common.materialFloating == .solid)
        precondition(highContrastSnap.common.materialPrimary == .solid)
    }

    // MARK: - 4. Negative Validation Cases & Exact Field Paths

    do {
        let baseValid = """
        {
          "schemaVersion": 1,
          "id": "sample-theme",
          "version": "1.0.0",
          "minAppVersion": "2.8.0",
          "name": { "zh-CN": "示例", "en": "Sample" },
          "base": "liquid-glass",
          "tokens": { "common": {}, "light": {}, "dark": {} }
        }
        """
        _ = expectThemeValid(baseValid, expectedDirectoryID: "sample-theme")

        // schemaVersion 0, 2, float, string
        expectThemeError(baseValid.replacingOccurrences(of: "\"schemaVersion\": 1", with: "\"schemaVersion\": 0"), path: "schemaVersion", category: .unsupportedSchemaVersion, context: "schema 0")
        expectThemeError(baseValid.replacingOccurrences(of: "\"schemaVersion\": 1", with: "\"schemaVersion\": 2"), path: "schemaVersion", category: .unsupportedSchemaVersion, context: "schema 2")
        expectThemeError(baseValid.replacingOccurrences(of: "\"schemaVersion\": 1", with: "\"schemaVersion\": 1.0"), path: "schemaVersion", category: .unsupportedSchemaVersion, context: "schema 1.0")
        expectThemeError(baseValid.replacingOccurrences(of: "\"schemaVersion\": 1", with: "\"schemaVersion\": \"1\""), path: "schemaVersion", category: .unsupportedSchemaVersion, context: "schema string")

        // id: invalid format, reserved liquid-glass, directory mismatch, >48 chars
        for badID in ["BadCase", "1start", "a--b", "trailing-", "", String(repeating: "a", count: 49)] {
            expectThemeError(
                baseValid.replacingOccurrences(of: "\"sample-theme\"", with: "\"\(badID)\""),
                path: "id",
                category: .invalidIdentifier,
                context: "bad id \(badID)"
            )
        }
        expectThemeError(
            baseValid.replacingOccurrences(of: "\"sample-theme\"", with: "\"liquid-glass\""),
            allowBuiltinID: false,
            path: "id",
            category: .reservedIdentifier,
            context: "reserved liquid-glass"
        )
        expectThemeError(
            baseValid,
            expectedDirectoryID: "other-dir",
            path: "id",
            category: .directoryMismatch,
            context: "directory mismatch"
        )

        // version / minAppVersion strict semver + incompatible appVersion
        for badVer in ["v1.0.0", "1.0", "1.0.0-alpha", "01.0.0", "1.02.0"] {
            expectThemeError(
                baseValid.replacingOccurrences(of: "\"1.0.0\"", with: "\"\(badVer)\""),
                path: "version",
                category: .invalidVersion,
                context: "bad version \(badVer)"
            )
        }
        expectThemeError(
            baseValid.replacingOccurrences(of: "\"2.8.0\"", with: "\"3.0.0\""),
            appVersion: T.SemVer(2, 8, 0),
            path: "minAppVersion",
            category: .incompatibleAppVersion,
            context: "incompatible app version"
        )

        // name: missing locale, empty, markup injection
        expectThemeError(
            baseValid.replacingOccurrences(of: "\"zh-CN\": \"示例\", ", with: ""),
            path: "name.zh-CN",
            category: .missingField,
            context: "missing zh-CN"
        )
        expectThemeError(
            baseValid.replacingOccurrences(of: ", \"en\": \"Sample\"", with: ""),
            path: "name.en",
            category: .missingField,
            context: "missing en"
        )
        expectThemeError(
            baseValid.replacingOccurrences(of: "\"Sample\"", with: "\"   \""),
            path: "name.en",
            category: .invalidLocale,
            context: "empty en"
        )
        expectThemeError(
            baseValid.replacingOccurrences(of: "\"Sample\"", with: "\"<b>Bad</b>\""),
            path: "name.en",
            category: .disallowedMarkup,
            context: "html injection en"
        )
        expectThemeError(
            baseValid.replacingOccurrences(of: "\"示例\"", with: "\"<script>x</script>\""),
            path: "name.zh-CN",
            category: .disallowedMarkup,
            context: "html injection zh-CN"
        )

        // base must be liquid-glass
        expectThemeError(
            baseValid.replacingOccurrences(of: "\"base\": \"liquid-glass\"", with: "\"base\": \"hybrid-neumorphism\""),
            path: "base",
            category: .invalidBase,
            context: "multi-level base"
        )

        // Unknown top-level key & null value
        expectThemeError(
            baseValid.replacingOccurrences(of: "\"base\": \"liquid-glass\",", with: "\"base\": \"liquid-glass\", \"extra\": 1,"),
            path: "extra",
            category: .unknownKey,
            context: "unknown top key"
        )
        expectThemeError(
            baseValid.replacingOccurrences(of: "\"base\": \"liquid-glass\",", with: "\"base\": \"liquid-glass\", \"previews\": null,"),
            path: "previews",
            category: .nullValue,
            context: "null previews"
        )

        // Duplicate JSON keys (top-level & nested)
        expectThemeError(
            baseValid.replacingOccurrences(of: "\"id\": \"sample-theme\",", with: "\"id\": \"sample-theme\", \"id\": \"sample-theme\","),
            path: "id",
            category: .duplicateKey,
            context: "duplicate top-level id"
        )
        expectThemeError(
            baseValid.replacingOccurrences(of: "\"light\": {}", with: "\"light\": { \"color.ink\": \"#111114\", \"color.ink\": \"#222226\" }"),
            path: "tokens.light.color.ink",
            category: .duplicateKey,
            context: "duplicate nested color key"
        )

        // Strict JSON syntax rejections
        expectThemeError("// comment\n" + baseValid, path: "", category: .syntaxError, context: "line comment")
        expectThemeError("/* block */ " + baseValid, path: "", category: .syntaxError, context: "block comment")
        expectThemeError(baseValid.replacingOccurrences(of: "\"dark\": {}", with: "\"dark\": {},"), path: "tokens", category: .syntaxError, context: "trailing comma")
        expectThemeError(baseValid.replacingOccurrences(of: "\"schemaVersion\": 1", with: "\"schemaVersion\": +1"), path: "schemaVersion", category: .syntaxError, context: "leading plus")
        expectThemeError(baseValid.replacingOccurrences(of: "\"schemaVersion\": 1", with: "\"schemaVersion\": NaN"), path: "schemaVersion", category: .syntaxError, context: "NaN")
        expectThemeError(baseValid.replacingOccurrences(of: "\"schemaVersion\": 1", with: "\"schemaVersion\": Infinity"), path: "schemaVersion", category: .syntaxError, context: "Infinity")
        expectThemeError(baseValid + " {}", path: "", category: .syntaxError, context: "trailing garbage")
        expectThemeError("{'id':'a'}", path: "", category: .syntaxError, context: "single quotes")

        // Size limit (> 256 KiB) and nesting limit (> 12)
        let huge = "{\"pad\":\"" + String(repeating: "x", count: 256 * 1024 + 16) + "\"}"
        expectThemeError(huge, path: "", category: .sizeLimitExceeded, context: "size > 256 KiB")
        let deep = String(repeating: "{\"a\":", count: 13) + "1" + String(repeating: "}", count: 13)
        expectThemeError(deep, path: Array(repeating: "a", count: 12).joined(separator: "."), category: .nestingLimitExceeded, context: "depth > 12")

        // Common tokens out-of-range & schema violations
        expectThemeError(
            baseValid.replacingOccurrences(of: "\"common\": {}", with: "\"common\": { \"type.body\": { \"family\": \"system\", \"size\": 11, \"weight\": 400, \"tabular\": false } }"),
            path: "tokens.common.type.body.size",
            category: .outOfRange,
            context: "font size < 12"
        )
        expectThemeError(
            baseValid.replacingOccurrences(of: "\"common\": {}", with: "\"common\": { \"type.body\": { \"family\": \"system\", \"size\": 65, \"weight\": 400, \"tabular\": false } }"),
            path: "tokens.common.type.body.size",
            category: .outOfRange,
            context: "font size > 64"
        )
        expectThemeError(
            baseValid.replacingOccurrences(of: "\"common\": {}", with: "\"common\": { \"type.body\": { \"family\": \"system\", \"size\": 15, \"weight\": 450, \"tabular\": false } }"),
            path: "tokens.common.type.body.weight",
            category: .invalidTokenValue,
            context: "invalid weight 450"
        )
        expectThemeError(
            baseValid.replacingOccurrences(of: "\"common\": {}", with: "\"common\": { \"type.body\": { \"family\": \"system\", \"size\": 15, \"weight\": 400 } }"),
            path: "tokens.common.type.body.tabular",
            category: .missingField,
            context: "missing tabular"
        )
        expectThemeError(
            baseValid.replacingOccurrences(of: "\"common\": {}", with: "\"common\": { \"space.inline\": 49 }"),
            path: "tokens.common.space.inline",
            category: .outOfRange,
            context: "space > 48"
        )
        expectThemeError(
            baseValid.replacingOccurrences(of: "\"common\": {}", with: "\"common\": { \"radius.card\": 41 }"),
            path: "tokens.common.radius.card",
            category: .outOfRange,
            context: "radius > 40"
        )
        expectThemeError(
            baseValid.replacingOccurrences(of: "\"common\": {}", with: "\"common\": { \"stroke.thin\": 0.4 }"),
            path: "tokens.common.stroke.thin",
            category: .outOfRange,
            context: "stroke.thin < 0.5"
        )
        expectThemeError(
            baseValid.replacingOccurrences(of: "\"common\": {}", with: "\"common\": { \"stroke.focus\": 4.5 }"),
            path: "tokens.common.stroke.focus",
            category: .outOfRange,
            context: "stroke.focus > 4.0"
        )
        expectThemeError(
            baseValid.replacingOccurrences(of: "\"common\": {}", with: "\"common\": { \"material.content\": \"glass\" }"),
            path: "tokens.common.material.content",
            category: .invalidTokenValue,
            context: "material.content glass"
        )
        expectThemeError(
            baseValid.replacingOccurrences(of: "\"common\": {}", with: "\"common\": { \"motion.transition\": 401 }"),
            path: "tokens.common.motion.transition",
            category: .outOfRange,
            context: "motion > 400"
        )
        expectThemeError(
            baseValid.replacingOccurrences(of: "\"common\": {}", with: "\"common\": { \"motion.transition\": 100.5 }"),
            path: "tokens.common.motion.transition",
            category: .invalidType,
            context: "motion float"
        )

        // Banned design blue in light and dark, plus dark-only invalid color
        expectThemeError(
            baseValid.replacingOccurrences(of: "\"light\": {}", with: "\"light\": { \"color.ink\": \"#0071E3\" }"),
            path: "tokens.light.color.ink",
            category: .bannedColor,
            context: "banned #0071E3 light"
        )
        expectThemeError(
            baseValid.replacingOccurrences(of: "\"dark\": {}", with: "\"dark\": { \"color.selected\": \"#007AFFCC\" }"),
            path: "tokens.dark.color.selected",
            category: .bannedColor,
            context: "banned #007AFF dark"
        )
        expectThemeError(
            baseValid.replacingOccurrences(of: "\"dark\": {}", with: "\"dark\": { \"color.ink\": \"not-a-hex\" }"),
            path: "tokens.dark.color.ink",
            category: .invalidTokenValue,
            context: "dark-only invalid hex"
        )

        // Cross-type refs, unauthorized signal colors, disallowed slots, state mutating geometry
        expectThemeError(
            baseValid.replacingOccurrences(of: "\"tokens\": { \"common\": {}, \"light\": {}, \"dark\": {} }", with: "\"tokens\": { \"common\": {}, \"light\": {}, \"dark\": {} }, \"components\": { \"Display-04\": { \"slots\": { \"gap\": \"$color.ink\" } } }"),
            path: "components.Display-04.slots.gap",
            category: .invalidTokenReference,
            context: "cross-type gap -> color"
        )
        expectThemeError(
            baseValid.replacingOccurrences(of: "\"tokens\": { \"common\": {}, \"light\": {}, \"dark\": {} }", with: "\"tokens\": { \"common\": {}, \"light\": {}, \"dark\": {} }, \"components\": { \"Base-01\": { \"slots\": { \"labelFont\": \"$type.number\" } } }"),
            path: "components.Base-01.slots.labelFont",
            category: .invalidTokenReference,
            context: "labelFont rejects type.number"
        )
        expectThemeError(
            baseValid.replacingOccurrences(of: "\"tokens\": { \"common\": {}, \"light\": {}, \"dark\": {} }", with: "\"tokens\": { \"common\": {}, \"light\": {}, \"dark\": {} }, \"components\": { \"Base-06\": { \"slots\": { \"valueFont\": \"$type.body\" } } }"),
            path: "components.Base-06.slots.valueFont",
            category: .invalidTokenReference,
            context: "valueFont requires type.number"
        )
        expectThemeError(
            baseValid.replacingOccurrences(of: "\"tokens\": { \"common\": {}, \"light\": {}, \"dark\": {} }", with: "\"tokens\": { \"common\": {}, \"light\": {}, \"dark\": {} }, \"recipes\": { \"choice\": { \"slots\": { \"track\": \"$color.tile\" } } }"),
            path: "recipes.choice.slots.track",
            category: .disallowedSlot,
            context: "choice rejects track"
        )
        expectThemeError(
            baseValid.replacingOccurrences(of: "\"tokens\": { \"common\": {}, \"light\": {}, \"dark\": {} }", with: "\"tokens\": { \"common\": {}, \"light\": {}, \"dark\": {} }, \"recipes\": { \"choice\": { \"states\": { \"hover\": { \"gap\": \"$space.row\" } } } }"),
            path: "recipes.choice.states.hover.gap",
            category: .disallowedStateSlot,
            context: "state mutating geometry"
        )
        expectThemeError(
            baseValid.replacingOccurrences(of: "\"tokens\": { \"common\": {}, \"light\": {}, \"dark\": {} }", with: "\"tokens\": { \"common\": {}, \"light\": {}, \"dark\": {} }, \"recipes\": { \"surface\": { \"slots\": { \"fill\": \"$color.positive\" } } }"),
            path: "recipes.surface.slots.fill",
            category: .invalidTokenReference,
            context: "unauthorized signal color on fill"
        )
        expectThemeError(
            baseValid.replacingOccurrences(of: "\"tokens\": { \"common\": {}, \"light\": {}, \"dark\": {} }", with: "\"tokens\": { \"common\": {}, \"light\": {}, \"dark\": {} }, \"recipes\": { \"status\": { \"states\": { \"hover\": { \"text\": \"$color.warningText\" } } } }"),
            path: "recipes.status.states.hover.text",
            category: .invalidTokenReference,
            context: "warningText only allowed in warning state"
        )
        // Authorized warning/error state signal refs must succeed
        _ = expectThemeValid(
            baseValid.replacingOccurrences(
                of: "\"tokens\": { \"common\": {}, \"light\": {}, \"dark\": {} }",
                with: "\"tokens\": { \"common\": {}, \"light\": {}, \"dark\": {} }, \"recipes\": { \"status\": { \"states\": { \"warning\": { \"mark\": \"$color.warning\", \"text\": \"$color.warningText\" }, \"error\": { \"mark\": \"$color.error\", \"detail\": \"$color.errorText\" } } } }"
            )
        )

        // Previews path traversal / URL / wrong path
        for badPreview in ["../secret.png", "/etc/passwd", "https://example.com/a.png", "assets\\\\preview-light.png", "assets/other.png"] {
            expectThemeError(
                baseValid.replacingOccurrences(
                    of: "\"tokens\": { \"common\": {}, \"light\": {}, \"dark\": {} }",
                    with: "\"tokens\": { \"common\": {}, \"light\": {}, \"dark\": {} }, \"previews\": { \"light\": \"\(badPreview)\" }"
                ),
                path: "previews.light",
                category: .invalidPreviewPath,
                context: "bad preview \(badPreview)"
            )
        }
        // Valid preview paths succeed
        let withPreviews = expectThemeValid(
            baseValid.replacingOccurrences(
                of: "\"tokens\": { \"common\": {}, \"light\": {}, \"dark\": {} }",
                with: "\"tokens\": { \"common\": {}, \"light\": {}, \"dark\": {} }, \"previews\": { \"light\": \"assets/preview-light.png\", \"dark\": \"assets/preview-dark.png\" }"
            )
        )
        precondition(withPreviews.previews.light == "assets/preview-light.png")
        precondition(withPreviews.previews.dark == "assets/preview-dark.png")
    }

    // MARK: - 5. Coordinator State Separation, Preview, Stale, Safe-Point, Rollback, Emergency Fallback

    do {
        var persistWrites: [UITransition.Record] = []
        var allowPersist = true
        let env = T.Environment(systemMode: .light, highContrast: false, reduceTransparency: true, reduceMotion: true, supportsGlass: true)
        let coord = T.Coordinator(
            catalog: .defaultBuiltin(),
            environment: env,
            persistHandler: { record in
                if allowPersist {
                    persistWrites.append(record)
                    return true
                }
                return false
            }
        )
        precondition(coord.active.themeId == "liquid-glass")
        precondition(coord.selection.themeId == "liquid-glass" && coord.selection.appearance == .system)
        precondition(coord.lastCommitted == nil && persistWrites.isEmpty)

        // Corrupt JSON never overwrites active or lastCommitted
        let badOutcome = coord.apply(candidateJSON: Data("{invalid".utf8))
        if case .failed = badOutcome {} else { preconditionFailure("Expected failure for corrupt JSON") }
        precondition(coord.active.themeId == "liquid-glass")
        precondition(coord.lastCommitted == nil && persistWrites.isEmpty)

        // Apply hybrid-neumorphism with dark appearance
        let hybOutcome = coord.apply(themeId: "hybrid-neumorphism", appearance: .dark)
        if case .applied(let snap) = hybOutcome {
            precondition(snap.themeId == "hybrid-neumorphism" && snap.resolvedMode == .dark)
        } else {
            preconditionFailure("Expected applied hybrid-neumorphism")
        }
        precondition(coord.selection.themeId == "hybrid-neumorphism" && coord.selection.appearance == .dark)
        precondition(coord.lastCommitted?.active.themeId == "hybrid-neumorphism")
        precondition(coord.lastCommitted?.previous?.themeId == "liquid-glass")
        precondition(persistWrites.count == 1)

        // Isolated preview: separate sequence, toggles mode freely, zero persistence, never touches active/selection
        let prev1 = coord.startPreview(themeId: "liquid-glass", mode: .light)
        precondition(prev1 != nil && prev1?.resolvedMode == .light && coord.previewSequence == 1)
        let prev2 = coord.setPreviewMode(.dark)
        precondition(prev2?.resolvedMode == .dark && coord.previewSequence == 2)
        precondition(coord.active.themeId == "hybrid-neumorphism")
        precondition(coord.selection.themeId == "hybrid-neumorphism" && coord.selection.appearance == .dark)
        precondition(persistWrites.count == 1)

        // Apply active preview preserves user's current appearance (.dark), even if preview was switched to .light
        _ = coord.setPreviewMode(.light)
        let fromPreview = coord.applyActivePreview()
        if case .applied(let snap) = fromPreview {
            precondition(snap.themeId == "liquid-glass")
            precondition(snap.appearance == .dark && snap.resolvedMode == .dark, "applyActivePreview must preserve user appearance")
        } else {
            preconditionFailure("Expected applyActivePreview to succeed")
        }
        coord.closePreview()
        precondition(coord.preview == nil)
        precondition(persistWrites.count == 2)

        // Out-of-order stale completion ignored
        let seq1: UInt64
        switch coord.beginRequest(themeId: "hybrid-neumorphism", appearance: .light) {
        case .success(let s): seq1 = s
        case .failure(let e): preconditionFailure("Unexpected error \(e)")
        }
        let seq2: UInt64
        switch coord.beginRequest(candidateJSON: Data(quietInkJSON.utf8), appearance: .dark) {
        case .success(let s): seq2 = s
        case .failure(let e): preconditionFailure("Unexpected error \(e)")
        }
        precondition(seq2 > seq1)
        precondition(coord.completeRequest(sequence: seq1) == .stale, "Stale older sequence must be discarded")
        precondition(coord.active.themeId == "liquid-glass")
        if case .applied(let snap) = coord.completeRequest(sequence: seq2) {
            precondition(snap.themeId == "quiet-ink" && snap.sequence == seq2)
        } else {
            preconditionFailure("Expected latest sequence to commit")
        }
        precondition(persistWrites.count == 3)

        // Interaction safe-point deferral + cancel + deferred commit
        coord.beginInteraction()
        let def1 = coord.apply(themeId: "hybrid-neumorphism", appearance: .light)
        if case .deferred = def1 {} else { preconditionFailure("Expected deferred while interaction active") }
        precondition(coord.pending?.phase == .waitingSafePoint)
        precondition(coord.active.themeId == "quiet-ink")
        precondition(coord.cancelPending() == true)
        precondition(coord.pending == nil)
        precondition(coord.endInteraction() == nil)

        coord.beginInteraction()
        _ = coord.apply(themeId: "hybrid-neumorphism", appearance: .light)
        _ = coord.apply(candidateJSON: Data(sourceSpaceJSON.utf8), appearance: .system)
        precondition(coord.pending?.selection.themeId == "source-space")
        let resumed = coord.endInteraction()
        if case .applied(let snap) = resumed {
            precondition(snap.themeId == "source-space")
        } else {
            preconditionFailure("Expected latest deferred request to commit on endInteraction")
        }
        precondition(persistWrites.count == 4)

        // Persistence failure rolls back active & selection, preserves lastCommitted
        let committedBeforeFail = coord.lastCommitted
        let activeBeforeFail = coord.active
        allowPersist = false
        let failOutcome = coord.apply(themeId: "hybrid-neumorphism", appearance: .dark)
        if case .persistenceFailed(let rolledBack) = failOutcome {
            precondition(rolledBack == activeBeforeFail)
        } else {
            preconditionFailure("Expected persistenceFailed rollback")
        }
        precondition(coord.active == activeBeforeFail)
        precondition(coord.lastCommitted == committedBeforeFail)
        precondition(coord.statusMessage == "主题设置未保存")
        allowPersist = true

        // updateEnvironment re-resolves active without writing preferences
        let writesBeforeEnv = persistWrites.count
        coord.updateEnvironment(T.Environment(systemMode: .dark, highContrast: true, reduceTransparency: true, reduceMotion: true, supportsGlass: true))
        precondition(coord.active.resolvedMode == .dark && coord.active.environment.highContrast == true)
        precondition(persistWrites.count == writesBeforeEnv, "updateEnvironment must never write preferences")

        // restoreDefault resets to liquid-glass + system without altering reduceMotion / reduceTransparency / highContrast
        let restoreOutcome = coord.restoreDefault()
        if case .applied(let snap) = restoreOutcome {
            precondition(snap.themeId == "liquid-glass" && snap.appearance == .system)
        } else {
            preconditionFailure("Expected restoreDefault to succeed")
        }
        precondition(coord.environment.reduceMotion == true)
        precondition(coord.environment.reduceTransparency == true)
        precondition(coord.environment.highContrast == true)

        // Emergency minimal monochrome fallback when catalog is completely empty
        let emptyCoord = T.Coordinator(catalog: .empty(), environment: T.Environment(systemMode: .dark))
        precondition(emptyCoord.active.themeId == "minimal-monochrome")
        precondition(emptyCoord.active.version == T.SemVer(1, 0, 0))
        precondition(emptyCoord.active.isEmergencyFallback == true)
        precondition(emptyCoord.active.common.materialContent == .solid)
        precondition(emptyCoord.active.common.materialFloating == .solid)
        precondition(emptyCoord.active.common.materialPrimary == .solid)
        precondition(emptyCoord.active.common.motionFeedback == 0 && emptyCoord.active.common.motionTransition == 0)

        // Bridge to UITransition.Preferences
        let suiteName = "MiDisplayUIThemeTests." + UUID().uuidString
        let defaults = UserDefaults(suiteName: suiteName)!
        defer { defaults.removePersistentDomain(forName: suiteName) }
        let prefs = UITransition.Preferences(defaults: defaults)
        let prefCoord = T.Coordinator(
            catalog: .defaultBuiltin(),
            persistHandler: T.Coordinator.makePreferencesPersistHandler(preferences: prefs)
        )
        _ = prefCoord.apply(themeId: "hybrid-neumorphism", appearance: .dark)
        let savedRecord = prefs.read()
        precondition(savedRecord?.active.themeId == "hybrid-neumorphism" && savedRecord?.active.appearance == .dark)
    }

    // MARK: - 6. D14 Forward-Looking Slots & PreviewLaunchMode

    do {
        precondition(T.PreviewLaunchMode.from(environment: ["MIDISPLAY_PREVIEW_UI_P2": "1"]) == true)
        precondition(T.PreviewLaunchMode.from(environment: ["MIDISPLAY_PREVIEW_UI_P2": "0"]) == false)
        precondition(T.PreviewLaunchMode.from(environment: [:]) == false)

        let peerOnline = T.PeerNodeBadge(peerId: "mac-studio", displayName: "Mac Studio", status: .online, rttMs: 4)
        let peerReconn = T.PeerNodeBadge(peerId: "win-rig", displayName: "Workstation", status: .reconnecting, rttMs: nil)
        let peerOffline = T.PeerNodeBadge(peerId: "laptop", displayName: "Laptop", status: .offline, rttMs: nil)
        precondition(T.semanticTone(for: peerOnline) == .positive)
        precondition(T.semanticTone(for: peerReconn) == .warning)
        precondition(T.semanticTone(for: peerOffline) == .neutral)

        let audioSolo = T.AudioSyncBadge(mode: .solo, delayMs: 0, bluetoothCalibrated: false)
        let audioSyncCal = T.AudioSyncBadge(mode: .sync, delayMs: 12, bluetoothCalibrated: true)
        let audioSyncUncal = T.AudioSyncBadge(mode: .sync, delayMs: 45, bluetoothCalibrated: false)
        precondition(T.semanticTone(for: audioSolo) == .neutral)
        precondition(T.semanticTone(for: audioSyncCal) == .positive)
        precondition(T.semanticTone(for: audioSyncUncal) == .warning)

        let agentIdle = T.AgentSessionBadge(sessionId: nil, state: .idle, summary: "Idle")
        let agentRun = T.AgentSessionBadge(sessionId: "s1", state: .running, summary: "Running")
        let agentRev = T.AgentSessionBadge(sessionId: "s1", state: .awaitingReview, summary: "Review")
        let agentBlk = T.AgentSessionBadge(sessionId: "s1", state: .blocked, summary: "Blocked")
        precondition(T.semanticTone(for: agentIdle) == .neutral)
        precondition(T.semanticTone(for: agentRun) == .positive)
        precondition(T.semanticTone(for: agentRev) == .warning)
        precondition(T.semanticTone(for: agentBlk) == .error)

        for tone in T.SemanticTone.allCases {
            let lightPair = T.semanticColors(for: tone, in: .liquidGlassLight)
            let darkPair = T.semanticColors(for: tone, in: .liquidGlassDark)
            precondition(!lightPair.signal.isBannedDesignBlue && !lightPair.text.isBannedDesignBlue)
            precondition(!darkPair.signal.isBannedDesignBlue && !darkPair.text.isBannedDesignBlue)
        }
    }

    // MARK: - 7. Base-02 / Base-04 / Base-06 Pure State Machines

    do {
        // BaseToggleController
        let toggle = T.BaseToggleController(confirmedValue: false)
        var toggleRequests: [Bool] = []
        toggle.onUserRequest = { toggleRequests.append($0) }

        toggle.syncConfirmedValue(true)
        precondition(toggle.confirmedValue == true && toggleRequests.isEmpty, "syncConfirmedValue must never trigger onUserRequest")

        precondition(toggle.handleUserToggle() == true)
        precondition(toggleRequests == [false] && toggle.confirmedValue == true, "user toggle requests desired state without faking confirmation")

        toggle.isPending = true
        precondition(toggle.handleUserToggle() == false && toggleRequests == [false], "pending toggle ignores input")
        toggle.syncConfirmedValue(false)
        precondition(!toggle.isPending && toggle.confirmedValue == false)

        toggle.isEnabled = false
        precondition(toggle.handleUserToggle() == false && toggleRequests == [false], "disabled toggle ignores input")

        // BaseRangeController: .unsupported vs .unknown vs .value(0.0)
        let range = T.BaseRangeController(minValue: 0, maxValue: 100, step: 2, reading: .unsupported)
        var begins: [Double] = []
        var previews: [Double] = []
        var commits: [(Double, T.BaseRangeController.CommitReason)] = []
        var cancels = 0
        range.onBegin = { begins.append($0) }
        range.onPreview = { previews.append($0) }
        range.onCommit = { commits.append(($0, $1)) }
        range.onCancel = { cancels += 1 }

        precondition(!range.isInteractive && range.displayValue == nil)
        precondition(range.begin() == false && range.keyboardStep(deltaSteps: 1) == false)

        range.syncReading(.unknown)
        precondition(!range.isInteractive && range.displayValue == nil)
        precondition(range.begin() == false)

        range.syncReading(.value(0.0))
        precondition(range.isInteractive && range.displayValue == 0.0, ".value(0.0) must be distinct from unknown/unsupported")
        precondition(range.begin() == true && begins == [0.0])
        precondition(range.preview(43.2) == true && previews == [44.0] && range.displayValue == 44.0)
        precondition(range.commit(reason: .pointerUp) == true)
        precondition(commits.count == 1 && commits[0].0 == 44.0 && commits[0].1 == .pointerUp)
        precondition(!range.isDragging)

        precondition(range.keyboardStep(deltaSteps: 3) == true)
        precondition(commits.count == 2 && commits[1].0 == 6.0 && commits[1].1 == .keyboard)

        // Mid-drag disconnect cancels cleanly without committing
        precondition(range.begin(at: 20.0) == true)
        range.syncReading(.unknown)
        precondition(!range.isDragging && cancels == 1 && commits.count == 2)

        // BaseButtonController: valid release inside only; disabled/busy/outside/cancel ignored
        let button = T.BaseButtonController()
        var clicks = 0
        button.onAction = { clicks += 1 }

        button.pointerDown()
        precondition(button.isPressed)
        precondition(button.pointerUp(inside: false) == false && clicks == 0 && !button.isPressed)

        button.pointerDown()
        precondition(button.pointerUp(inside: true) == true && clicks == 1)

        button.pointerDown()
        button.cancelPress()
        precondition(button.pointerUp(inside: true) == false && clicks == 1)

        button.isBusy = true
        button.pointerDown()
        precondition(!button.isPressed && button.activateViaKeyboard() == false && clicks == 1)
        button.isBusy = false

        button.isEnabled = false
        button.pointerDown()
        precondition(!button.isPressed && button.activateViaKeyboard() == false && clicks == 1)
        button.isEnabled = true
        precondition(button.activateViaKeyboard() == true && clicks == 2)
    }

    // MARK: - 8. Optional Workspace Theme & Fixture Verification (When Present)

    if let root = uiThemeRepoRoot() {
        let fm = FileManager.default
        let themesDir = root.appendingPathComponent("themes")
        if fm.fileExists(atPath: themesDir.path) {
            let catalog = T.Catalog.defaultBuiltin()
            let (loaded, errors) = catalog.loadDirectory(at: themesDir, appVersion: T.SemVer(2, 8, 0))
            precondition(errors.isEmpty, "Workspace themes/ validation errors: \(errors)")
            for def in loaded {
                let snapLight = T.Resolver.resolve(definition: def, appearance: .light)
                let snapDark = T.Resolver.resolve(definition: def, appearance: .dark)
                for key in T.ColorTokenKey.allCases {
                    precondition(!snapLight.palette[key].isBannedDesignBlue)
                    precondition(!snapDark.palette[key].isBannedDesignBlue)
                }
            }
        }
        let uiThemeFixturesDir = root.appendingPathComponent("tests/ui-theme")
        if fm.fileExists(atPath: uiThemeFixturesDir.path) {
            let validDir = uiThemeFixturesDir.appendingPathComponent("valid")
            if let files = try? fm.contentsOfDirectory(at: validDir, includingPropertiesForKeys: nil) {
                for url in files where url.pathExtension == "json" && url.lastPathComponent != "expected-snapshots.json" {
                    let data = try! Data(contentsOf: url)
                    let isBuiltinRef = (url.lastPathComponent == "liquid-glass.json")
                    let res = T.Validator.validate(data: data, allowBuiltinID: isBuiltinRef, appVersion: T.SemVer(2, 8, 0))
                    if case .failure(let err) = res {
                        preconditionFailure("Valid fixture \(url.lastPathComponent) failed: \(err)")
                    }
                }
            }
            let invalidDir = uiThemeFixturesDir.appendingPathComponent("invalid")
            if let files = try? fm.contentsOfDirectory(at: invalidDir, includingPropertiesForKeys: nil) {
                for url in files where url.pathExtension == "json" {
                    let data = try! Data(contentsOf: url)
                    let res = T.Validator.validate(data: data, allowBuiltinID: false, appVersion: T.SemVer(2, 8, 0))
                    if case .success(let def) = res {
                        preconditionFailure("Invalid fixture \(url.lastPathComponent) unexpectedly succeeded as \(def.id)")
                    }
                }
            }
        }
    }

    print("UITheme Swift tests passed")
}
