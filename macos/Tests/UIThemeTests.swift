import Foundation

private func requireUIThemeRepoRoot() -> URL {
    let fm = FileManager.default
    let marker = "tests/ui-theme/components-registry.tsv"
    let cwd = URL(fileURLWithPath: fm.currentDirectoryPath)
    if fm.fileExists(atPath: cwd.appendingPathComponent(marker).path) {
        return cwd
    }
    let filePath = #filePath
    if filePath.hasPrefix("/") {
        let root = URL(fileURLWithPath: filePath)
            .deletingLastPathComponent() // macos/Tests
            .deletingLastPathComponent() // macos
            .deletingLastPathComponent() // repo root
        if fm.fileExists(atPath: root.appendingPathComponent(marker).path) {
            return root
        }
    }
    preconditionFailure("Unable to locate repo root containing \(marker) (cwd=\(cwd.path), file=\(filePath))")
}

private func parseStrictJSON(_ data: Data, context: String) -> UITheme.StrictJSONValue {
    switch UITheme.StrictJSONParser.parse(data) {
    case .success(let value):
        return value
    case .failure(let err):
        preconditionFailure("Failed to parse JSON (\(context)): \(err)")
    }
}

private func jsonObjectMap(_ value: UITheme.StrictJSONValue, context: String) -> [String: UITheme.StrictJSONValue] {
    guard case .object(let pairs) = value else {
        preconditionFailure("Expected JSON object at \(context)")
    }
    var map: [String: UITheme.StrictJSONValue] = [:]
    map.reserveCapacity(pairs.count)
    for (k, v) in pairs {
        map[k] = v
    }
    return map
}

private func jsonStringValue(_ value: UITheme.StrictJSONValue, context: String) -> String {
    guard case .string(let s) = value else {
        preconditionFailure("Expected JSON string at \(context)")
    }
    return s
}

private func jsonBoolValue(_ value: UITheme.StrictJSONValue, context: String) -> Bool {
    guard case .bool(let b) = value else {
        preconditionFailure("Expected JSON bool at \(context)")
    }
    return b
}

private func jsonDoubleValue(_ value: UITheme.StrictJSONValue, context: String) -> Double {
    guard case .number(_, let d, _, _) = value else {
        preconditionFailure("Expected JSON number at \(context)")
    }
    return d
}

private func jsonIntValue(_ value: UITheme.StrictJSONValue, context: String) -> Int {
    guard case .number(_, _, let isInt, let iv) = value, isInt, let i = iv else {
        preconditionFailure("Expected JSON integer at \(context)")
    }
    return i
}

private func jsonStringArray(_ value: UITheme.StrictJSONValue, context: String) -> [String] {
    guard case .array(let items) = value else {
        preconditionFailure("Expected JSON array at \(context)")
    }
    return items.enumerated().map { idx, item in
        jsonStringValue(item, context: "\(context)[\(idx)]")
    }
}

private func assertNear(_ lhs: Double, _ rhs: Double, _ context: String, eps: Double = 1e-9) {
    precondition(abs(lhs - rhs) <= eps, "Numeric mismatch (\(context)): expected \(rhs), got \(lhs)")
}

private func assertSnapshotToken(
    _ snap: UITheme.ThemeSnapshot,
    key: String,
    expected: UITheme.StrictJSONValue,
    context: String
) {
    let ctx = "\(context).tokens.\(key)"
    if key.hasPrefix("color.") {
        guard let colorKey = UITheme.ColorTokenKey(rawValue: key) else {
            preconditionFailure("Unknown color token key in snapshot fixture: \(ctx)")
        }
        let expectedHex = jsonStringValue(expected, context: ctx)
        precondition(snap.palette[colorKey].hexRGBA == expectedHex,
                     "Color mismatch (\(ctx)): expected \(expectedHex), got \(snap.palette[colorKey].hexRGBA)")
        return
    }
    if key == "motion.feedback" {
        let exp = jsonIntValue(expected, context: ctx)
        precondition(snap.common.motionFeedback == exp, "Mismatch (\(ctx)): expected \(exp), got \(snap.common.motionFeedback)")
        return
    }
    if key == "motion.transition" {
        let exp = jsonIntValue(expected, context: ctx)
        precondition(snap.common.motionTransition == exp, "Mismatch (\(ctx)): expected \(exp), got \(snap.common.motionTransition)")
        return
    }
    if key == "motion.feedback.saved" {
        let exp = jsonIntValue(expected, context: ctx)
        precondition(snap.savedMotionFeedback == exp, "Mismatch (\(ctx)): expected \(exp), got \(snap.savedMotionFeedback)")
        return
    }
    if key == "motion.transition.saved" {
        let exp = jsonIntValue(expected, context: ctx)
        precondition(snap.savedMotionTransition == exp, "Mismatch (\(ctx)): expected \(exp), got \(snap.savedMotionTransition)")
        return
    }
    if key.hasPrefix("type.") {
        let parts = key.split(separator: ".").map(String.init)
        guard parts.count == 3 else {
            preconditionFailure("Malformed type token assertion key: \(ctx)")
        }
        let fontKey = "$\(parts[0]).\(parts[1])"
        guard let spec = snap.font(for: fontKey) else {
            preconditionFailure("Unknown font token \(fontKey) at \(ctx)")
        }
        switch parts[2] {
        case "family":
            let exp = jsonStringValue(expected, context: ctx)
            precondition(spec.family.rawValue == exp, "Mismatch (\(ctx)): expected \(exp), got \(spec.family.rawValue)")
        case "size":
            assertNear(spec.size, jsonDoubleValue(expected, context: ctx), ctx)
        case "weight":
            let exp = jsonIntValue(expected, context: ctx)
            precondition(spec.weight == exp, "Mismatch (\(ctx)): expected \(exp), got \(spec.weight)")
        case "tabular":
            let exp = jsonBoolValue(expected, context: ctx)
            precondition(spec.tabular == exp, "Mismatch (\(ctx)): expected \(exp), got \(spec.tabular)")
        default:
            preconditionFailure("Unknown type field '\(parts[2])' at \(ctx)")
        }
        return
    }
    if key.hasPrefix("material.") {
        guard let actual = snap.material(for: "$\(key)") else {
            preconditionFailure("Unknown material token at \(ctx)")
        }
        let exp = jsonStringValue(expected, context: ctx)
        precondition(actual.rawValue == exp, "Mismatch (\(ctx)): expected \(exp), got \(actual.rawValue)")
        return
    }
    if key.hasPrefix("radius.") || key.hasPrefix("space.") || key.hasPrefix("stroke.") {
        guard let actual = snap.metric(for: "$\(key)") else {
            preconditionFailure("Unknown metric token at \(ctx)")
        }
        assertNear(actual, jsonDoubleValue(expected, context: ctx), ctx)
        return
    }
    if key == "icon.family" {
        let exp = jsonStringValue(expected, context: ctx)
        precondition(snap.common.iconFamily.rawValue == exp, "Mismatch (\(ctx)): expected \(exp), got \(snap.common.iconFamily.rawValue)")
        return
    }
    preconditionFailure("Unhandled snapshot token assertion key: \(ctx)")
}

private func assertComponentSlotValue(
    _ resolved: UITheme.ResolvedComponentSlots,
    key: String,
    expected: UITheme.StrictJSONValue,
    context: String
) {
    let ctx = "\(context).\(key)"
    switch key {
    case "fill":
        let exp = jsonStringValue(expected, context: ctx)
        precondition(resolved.fill?.hexRGBA == exp, "Mismatch (\(ctx)): expected \(exp), got \(resolved.fill?.hexRGBA ?? "<nil>")")
    case "text":
        let exp = jsonStringValue(expected, context: ctx)
        precondition(resolved.text?.hexRGBA == exp, "Mismatch (\(ctx)): expected \(exp), got \(resolved.text?.hexRGBA ?? "<nil>")")
    case "detail":
        let exp = jsonStringValue(expected, context: ctx)
        precondition(resolved.detail?.hexRGBA == exp, "Mismatch (\(ctx)): expected \(exp), got \(resolved.detail?.hexRGBA ?? "<nil>")")
    case "line":
        let exp = jsonStringValue(expected, context: ctx)
        precondition(resolved.line?.hexRGBA == exp, "Mismatch (\(ctx)): expected \(exp), got \(resolved.line?.hexRGBA ?? "<nil>")")
    case "track":
        let exp = jsonStringValue(expected, context: ctx)
        precondition(resolved.track?.hexRGBA == exp, "Mismatch (\(ctx)): expected \(exp), got \(resolved.track?.hexRGBA ?? "<nil>")")
    case "indicator":
        let exp = jsonStringValue(expected, context: ctx)
        precondition(resolved.indicator?.hexRGBA == exp, "Mismatch (\(ctx)): expected \(exp), got \(resolved.indicator?.hexRGBA ?? "<nil>")")
    case "mark":
        let exp = jsonStringValue(expected, context: ctx)
        precondition(resolved.mark?.hexRGBA == exp, "Mismatch (\(ctx)): expected \(exp), got \(resolved.mark?.hexRGBA ?? "<nil>")")
    case "gap":
        guard let actual = resolved.gap else { preconditionFailure("Nil gap at \(ctx)") }
        assertNear(actual, jsonDoubleValue(expected, context: ctx), ctx)
    case "radius":
        guard let actual = resolved.radius else { preconditionFailure("Nil radius at \(ctx)") }
        assertNear(actual, jsonDoubleValue(expected, context: ctx), ctx)
    case "stroke":
        guard let actual = resolved.stroke else { preconditionFailure("Nil stroke at \(ctx)") }
        assertNear(actual, jsonDoubleValue(expected, context: ctx), ctx)
    case "material":
        let exp = jsonStringValue(expected, context: ctx)
        precondition(resolved.material?.rawValue == exp, "Mismatch (\(ctx)): expected \(exp), got \(resolved.material?.rawValue ?? "<nil>")")
    case "icons":
        let exp = jsonStringValue(expected, context: ctx)
        precondition(resolved.icons?.rawValue == exp, "Mismatch (\(ctx)): expected \(exp), got \(resolved.icons?.rawValue ?? "<nil>")")
    case "duration":
        let exp = jsonIntValue(expected, context: ctx)
        precondition(resolved.duration == exp, "Mismatch (\(ctx)): expected \(exp), got \(String(describing: resolved.duration))")
    default:
        if key.hasPrefix("valueFont.") || key.hasPrefix("labelFont.") {
            let parts = key.split(separator: ".").map(String.init)
            guard parts.count == 2 else { preconditionFailure("Malformed font slot key \(ctx)") }
            let specOpt = parts[0] == "valueFont" ? resolved.valueFont : resolved.labelFont
            guard let spec = specOpt else { preconditionFailure("Nil \(parts[0]) at \(ctx)") }
            switch parts[1] {
            case "family":
                let exp = jsonStringValue(expected, context: ctx)
                precondition(spec.family.rawValue == exp, "Mismatch (\(ctx)): expected \(exp), got \(spec.family.rawValue)")
            case "size":
                assertNear(spec.size, jsonDoubleValue(expected, context: ctx), ctx)
            case "weight":
                let exp = jsonIntValue(expected, context: ctx)
                precondition(spec.weight == exp, "Mismatch (\(ctx)): expected \(exp), got \(spec.weight)")
            case "tabular":
                let exp = jsonBoolValue(expected, context: ctx)
                precondition(spec.tabular == exp, "Mismatch (\(ctx)): expected \(exp), got \(spec.tabular)")
            default:
                preconditionFailure("Unknown font slot field '\(parts[1])' at \(ctx)")
            }
        } else {
            preconditionFailure("Unhandled component slot assertion key: \(ctx)")
        }
    }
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

        // Cross-platform RGBA hex <-> ARGB32 exact conversion parity
        let argbVectors: [(String, String, UInt32, UInt32)] = [
            ("#FFFFFFE6", "#FFFFFFE6", 0xE6FFFFFF, 0xFFFFFF),
            ("#111114EB", "#111114EB", 0xEB111114, 0x111114),
            ("#1A9E6FFF", "#1A9E6FFF", 0xFF1A9E6F, 0x1A9E6F),
            ("#D9480FFF", "#D9480FFF", 0xFFD9480F, 0xD9480F),
            ("#0000005C", "#0000005C", 0x5C000000, 0x000000),
            ("#1a9e6fff", "#1A9E6FFF", 0xFF1A9E6F, 0x1A9E6F),
            ("#0000005c", "#0000005C", 0x5C000000, 0x000000),
        ]
        for (input, expectedHex, expectedARGB, expectedRGB24) in argbVectors {
            guard let col = T.ColorValue(hex: input) else {
                preconditionFailure("Failed to parse hex color \(input)")
            }
            precondition(col.hexRGBA == expectedHex, "hexRGBA mismatch for \(input): got \(col.hexRGBA)")
            precondition(col.argb32 == expectedARGB, "argb32 mismatch for \(input): expected \(String(format: "0x%08X", expectedARGB)), got \(String(format: "0x%08X", col.argb32))")
            precondition(col.rgb24 == expectedRGB24, "rgb24 mismatch for \(input)")
        }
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

        // Isolated UserDefaults zero-write guarantee: preview switching, appearance toggles, corrupt candidate rejection
        let zeroSuite = "MiDisplayUIThemeZeroWrite." + UUID().uuidString
        let zeroDefaults = UserDefaults(suiteName: zeroSuite)!
        defer { zeroDefaults.removePersistentDomain(forName: zeroSuite) }
        let zeroPrefs = UITransition.Preferences(defaults: zeroDefaults)
        var zeroPersistWrites = 0
        let basePersist = T.Coordinator.makePreferencesPersistHandler(preferences: zeroPrefs)
        let zeroCoord = T.Coordinator(
            catalog: .defaultBuiltin(),
            environment: T.Environment(systemMode: .light),
            persistHandler: { rec in
                zeroPersistWrites += 1
                return basePersist(rec)
            }
        )
        precondition(zeroCoord.startPreview(themeId: "hybrid-neumorphism", mode: .light) != nil)
        precondition(zeroCoord.setPreviewMode(.dark)?.resolvedMode == .dark)
        precondition(zeroCoord.setPreviewMode(.light)?.resolvedMode == .light)
        zeroCoord.updateEnvironment(T.Environment(systemMode: .dark))
        precondition(zeroCoord.active.resolvedMode == .dark)
        zeroCoord.updateEnvironment(T.Environment(systemMode: .light))
        precondition(zeroCoord.active.resolvedMode == .light)
        if case .failed = zeroCoord.apply(candidateJSON: Data("{not-json".utf8)) {} else {
            preconditionFailure("Expected corrupt JSON failure in zero-write test")
        }
        if case .failed = zeroCoord.apply(candidateJSON: Data("{\"schemaVersion\":99}".utf8)) {} else {
            preconditionFailure("Expected bad schema failure in zero-write test")
        }
        if case .failure = zeroCoord.beginRequest(candidateJSON: Data("{\"id\":\"Bad\"}".utf8)) {} else {
            preconditionFailure("Expected bad beginRequest failure in zero-write test")
        }
        zeroCoord.closePreview()
        precondition(zeroPersistWrites == 0, "Expected 0 persistence writes, got \(zeroPersistWrites)")
        precondition(zeroPrefs.read() == nil, "UserDefaults must contain no theme record after preview/env/corrupt ops")
        precondition(zeroDefaults.object(forKey: UITransition.Preferences.key) == nil)
        precondition((zeroDefaults.persistentDomain(forName: zeroSuite) ?? [:]).isEmpty)
        precondition(zeroCoord.active.themeId == "liquid-glass")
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

    // MARK: - 8. Mandatory Shared Cross-Platform Fixture Parity Gates

    do {
        let root = requireUIThemeRepoRoot()
        let fm = FileManager.default
        let uiThemeFixturesDir = root.appendingPathComponent("tests/ui-theme")
        let validDir = uiThemeFixturesDir.appendingPathComponent("valid")
        let invalidDir = uiThemeFixturesDir.appendingPathComponent("invalid")

        // 8a. 63-component registry TSV full row-by-row parity
        let regURL = uiThemeFixturesDir.appendingPathComponent("components-registry.tsv")
        precondition(fm.fileExists(atPath: regURL.path), "Missing \(regURL.path)")
        let regContent = try! String(contentsOf: regURL, encoding: .utf8)
        let regLines = regContent
            .split(whereSeparator: { $0 == "\n" || $0 == "\r" })
            .map(String.init)
        precondition(regLines.count == 64, "Expected header + 63 rows in components-registry.tsv, got \(regLines.count)")
        precondition(regLines[0] == "component_id\tgroup\topen_slots", "Unexpected TSV header: \(regLines[0])")

        var seenComponents = Set<T.ComponentID>()
        for (idx, line) in regLines.dropFirst().enumerated() {
            let cols = line.split(separator: "\t", omittingEmptySubsequences: false).map(String.init)
            precondition(cols.count == 3, "Row \(idx + 2) expected 3 columns, got \(cols.count)")
            guard let compID = T.ComponentID(rawValue: cols[0]) else {
                preconditionFailure("Row \(idx + 2) unknown component_id '\(cols[0])'")
            }
            precondition(seenComponents.insert(compID).inserted, "Duplicate component_id '\(cols[0])' in registry TSV")
            guard let group = T.StyleGroup(rawValue: cols[1]) else {
                preconditionFailure("Row \(idx + 2) unknown group '\(cols[1])'")
            }
            precondition(
                T.Registry.styleGroup(for: compID) == group,
                "Group mismatch for \(compID.rawValue): tsv=\(group.rawValue), engine=\(T.Registry.styleGroup(for: compID).rawValue)"
            )
            let slotTokens = cols[2].split(separator: ",", omittingEmptySubsequences: false).map(String.init)
            var tsvSlots = Set<T.Slot>()
            for tok in slotTokens {
                guard let slot = T.Slot(rawValue: tok) else {
                    preconditionFailure("Row \(idx + 2) unknown slot '\(tok)' for \(compID.rawValue)")
                }
                precondition(tsvSlots.insert(slot).inserted, "Duplicate slot '\(tok)' for \(compID.rawValue)")
            }
            let engineSlots = T.Registry.openSlots(for: compID)
            precondition(
                tsvSlots == engineSlots,
                "open_slots mismatch for \(compID.rawValue): tsv=\(tsvSlots.map(\.rawValue).sorted()), engine=\(engineSlots.map(\.rawValue).sorted())"
            )
        }
        precondition(seenComponents.count == 63, "Registry TSV must cover all 63 components")

        // 8b. Built-in compile-time themes vs themes/*.json 100% numeric equivalence across 5 environments
        let themesDir = root.appendingPathComponent("themes")
        precondition(fm.fileExists(atPath: themesDir.path), "Missing \(themesDir.path)")
        let catalog = T.Catalog.defaultBuiltin()
        let (loadedThemes, themeErrors) = catalog.loadDirectory(at: themesDir, appVersion: T.SemVer(2, 8, 0))
        precondition(themeErrors.isEmpty, "Workspace themes/ validation errors: \(themeErrors)")
        for def in loadedThemes {
            let snapLight = T.Resolver.resolve(definition: def, appearance: .light)
            let snapDark = T.Resolver.resolve(definition: def, appearance: .dark)
            for key in T.ColorTokenKey.allCases {
                precondition(!snapLight.palette[key].isBannedDesignBlue)
                precondition(!snapDark.palette[key].isBannedDesignBlue)
            }
        }

        let parityEnvs: [(String, T.Environment)] = [
            ("light", T.Environment(systemMode: .light)),
            ("dark", T.Environment(systemMode: .dark)),
            ("highContrast", T.Environment(systemMode: .light, highContrast: true)),
            ("reduceTransparency", T.Environment(systemMode: .light, reduceTransparency: true)),
            ("reduceMotion", T.Environment(systemMode: .light, reduceMotion: true)),
        ]
        let keyComponents: [T.ComponentID] = [
            .base01, .base02, .base04, .base05, .base06, .base11, .display04, .shell02, .audio09
        ]
        let builtinParityPairs: [(String, Bool, T.ThemeDefinition)] = [
            ("liquid-glass", true, T.BuiltinThemes.liquidGlass),
            ("hybrid-neumorphism", false, T.BuiltinThemes.hybridNeumorphism),
        ]
        for (themeID, allowBuiltin, builtinDef) in builtinParityPairs {
            let manifestURL = themesDir.appendingPathComponent(themeID).appendingPathComponent("theme.json")
            precondition(fm.fileExists(atPath: manifestURL.path), "Missing \(manifestURL.path)")
            let data = try! Data(contentsOf: manifestURL)
            let diskDef: T.ThemeDefinition
            switch T.Validator.validate(data: data, expectedDirectoryID: themeID, allowBuiltinID: allowBuiltin, appVersion: T.SemVer(2, 8, 0)) {
            case .success(let def): diskDef = def
            case .failure(let err): preconditionFailure("Failed to validate \(manifestURL.path): \(err)")
            }
            for (envName, env) in parityEnvs {
                let diskSnap = T.Resolver.resolve(definition: diskDef, appearance: .system, environment: env)
                let builtinSnap = T.Resolver.resolve(definition: builtinDef, appearance: .system, environment: env)
                for key in T.ColorTokenKey.allCases {
                    precondition(
                        diskSnap.palette[key] == builtinSnap.palette[key],
                        "Color parity mismatch \(themeID) [\(envName)] \(key.rawValue): disk=\(diskSnap.palette[key].hexRGBA), builtin=\(builtinSnap.palette[key].hexRGBA)"
                    )
                }
                precondition(diskSnap.common == builtinSnap.common, "Common tokens mismatch \(themeID) [\(envName)]")
                precondition(diskSnap.savedMotionFeedback == builtinSnap.savedMotionFeedback)
                precondition(diskSnap.savedMotionTransition == builtinSnap.savedMotionTransition)
                for comp in keyComponents {
                    precondition(
                        diskSnap.resolvedSlots(for: comp) == builtinSnap.resolvedSlots(for: comp),
                        "Component slot parity mismatch \(themeID) [\(envName)] \(comp.rawValue)"
                    )
                }
            }
        }

        // 8c. All 5 valid fixtures explicitly present and valid
        let requiredValidFixtures = ["liquid-glass", "hybrid-neumorphism", "quiet-ink", "source-space", "zero-values"]
        var validDefs: [String: T.ThemeDefinition] = [:]
        for name in requiredValidFixtures {
            let url = validDir.appendingPathComponent("\(name).json")
            precondition(fm.fileExists(atPath: url.path), "Missing valid fixture \(url.path)")
            let data = try! Data(contentsOf: url)
            let isBuiltinRef = (name == "liquid-glass")
            switch T.Validator.validate(data: data, allowBuiltinID: isBuiltinRef, appVersion: T.SemVer(2, 8, 0)) {
            case .success(let def): validDefs[name] = def
            case .failure(let err): preconditionFailure("Valid fixture \(name).json failed: \(err)")
            }
        }

        // 8d. Data-driven expected-snapshots.json verification
        let expectedURL = validDir.appendingPathComponent("expected-snapshots.json")
        precondition(fm.fileExists(atPath: expectedURL.path), "Missing \(expectedURL.path)")
        let expectedRoot = jsonObjectMap(parseStrictJSON(try! Data(contentsOf: expectedURL), context: "expected-snapshots.json"), context: "expected-snapshots")
        precondition(jsonIntValue(expectedRoot["schemaVersion"]!, context: "expected-snapshots.schemaVersion") == 1)
        precondition(jsonStringValue(expectedRoot["colorFormat"]!, context: "expected-snapshots.colorFormat") == "uppercase-srgb-rrggbbaa")
        let scenarioGroups = jsonObjectMap(expectedRoot["scenarios"]!, context: "expected-snapshots.scenarios")
        precondition(!scenarioGroups.isEmpty)

        var scenarioCount = 0
        for groupName in scenarioGroups.keys.sorted() {
            let scenarios = jsonObjectMap(scenarioGroups[groupName]!, context: "scenarios.\(groupName)")
            for scenarioName in scenarios.keys.sorted() {
                scenarioCount += 1
                let ctx = "scenarios.\(groupName).\(scenarioName)"
                let sc = jsonObjectMap(scenarios[scenarioName]!, context: ctx)
                let allowedScenarioKeys: Set<String> = [
                    "theme", "mode", "environment", "tokens", "components",
                    "component", "inputStates", "excludedStates", "expected",
                    "constraints", "darkFallback"
                ]
                for k in sc.keys {
                    precondition(allowedScenarioKeys.contains(k), "Unhandled scenario key '\(k)' at \(ctx)")
                }

                let themeName = jsonStringValue(sc["theme"]!, context: "\(ctx).theme")
                guard let def = validDefs[themeName] else {
                    preconditionFailure("Scenario \(ctx) references missing valid fixture '\(themeName)'")
                }
                let modeStr = jsonStringValue(sc["mode"]!, context: "\(ctx).mode")
                guard let resolvedMode = T.ResolvedMode(rawValue: modeStr) else {
                    preconditionFailure("Invalid mode '\(modeStr)' at \(ctx)")
                }
                let appearance: T.AppearanceMode = (resolvedMode == .light) ? .light : .dark
                let envMap = jsonObjectMap(sc["environment"]!, context: "\(ctx).environment")
                let env = T.Environment(
                    systemMode: resolvedMode,
                    highContrast: jsonBoolValue(envMap["highContrast"]!, context: "\(ctx).environment.highContrast"),
                    reduceTransparency: jsonBoolValue(envMap["reduceTransparency"]!, context: "\(ctx).environment.reduceTransparency"),
                    reduceMotion: jsonBoolValue(envMap["reduceMotion"]!, context: "\(ctx).environment.reduceMotion"),
                    supportsGlass: jsonBoolValue(envMap["supportsGlass"]!, context: "\(ctx).environment.supportsGlass")
                )
                let snap = T.Resolver.resolve(definition: def, appearance: appearance, environment: env)
                precondition(snap.resolvedMode == resolvedMode)

                if let tokensVal = sc["tokens"] {
                    let tokens = jsonObjectMap(tokensVal, context: "\(ctx).tokens")
                    for key in tokens.keys.sorted() {
                        assertSnapshotToken(snap, key: key, expected: tokens[key]!, context: ctx)
                    }
                }

                if let compsVal = sc["components"] {
                    let comps = jsonObjectMap(compsVal, context: "\(ctx).components")
                    for compName in comps.keys.sorted() {
                        guard let compID = T.ComponentID(rawValue: compName) else {
                            preconditionFailure("Unknown component '\(compName)' at \(ctx).components")
                        }
                        let stateCases = jsonObjectMap(comps[compName]!, context: "\(ctx).components.\(compName)")
                        for caseName in stateCases.keys.sorted() {
                            let caseCtx = "\(ctx).components.\(compName).\(caseName)"
                            let caseMap = jsonObjectMap(stateCases[caseName]!, context: caseCtx)
                            var stateSet = Set<T.ControlState>()
                            if let statesVal = caseMap["states"] {
                                for s in jsonStringArray(statesVal, context: "\(caseCtx).states") {
                                    guard let st = T.ControlState(rawValue: s) else {
                                        preconditionFailure("Unknown control state '\(s)' at \(caseCtx)")
                                    }
                                    stateSet.insert(st)
                                }
                            } else if caseName != "normal" {
                                for s in caseName.split(separator: "+").map(String.init) {
                                    guard let st = T.ControlState(rawValue: s) else {
                                        preconditionFailure("Unknown control state '\(s)' in key '\(caseName)' at \(caseCtx)")
                                    }
                                    stateSet.insert(st)
                                }
                            }
                            let resolved = snap.resolvedSlots(for: compID, activeStates: stateSet)
                            for key in caseMap.keys.sorted() where key != "states" {
                                assertComponentSlotValue(resolved, key: key, expected: caseMap[key]!, context: caseCtx)
                            }
                        }
                    }
                }

                if let singleCompVal = sc["component"] {
                    let compName = jsonStringValue(singleCompVal, context: "\(ctx).component")
                    guard let compID = T.ComponentID(rawValue: compName) else {
                        preconditionFailure("Unknown component '\(compName)' at \(ctx)")
                    }
                    let inputStateNames = jsonStringArray(sc["inputStates"]!, context: "\(ctx).inputStates")
                    let excludedStateNames = jsonStringArray(sc["excludedStates"]!, context: "\(ctx).excludedStates")
                    var inputStates = Set<T.ControlState>()
                    for s in inputStateNames {
                        guard let st = T.ControlState(rawValue: s) else {
                            preconditionFailure("Unknown inputState '\(s)' at \(ctx)")
                        }
                        inputStates.insert(st)
                    }
                    let resolved = snap.resolvedSlots(for: compID, activeStates: inputStates)
                    for ex in excludedStateNames {
                        guard let st = T.ControlState(rawValue: ex) else {
                            preconditionFailure("Unknown excludedState '\(ex)' at \(ctx)")
                        }
                        precondition(!resolved.effectiveStates.contains(st), "State '\(ex)' must be masked out at \(ctx)")
                    }
                    if inputStates.contains(.disabled) {
                        precondition(resolved.effectiveStates.contains(.disabled), "disabled must remain active at \(ctx)")
                    }
                    let expectedSlots = jsonObjectMap(sc["expected"]!, context: "\(ctx).expected")
                    for key in expectedSlots.keys.sorted() {
                        assertComponentSlotValue(resolved, key: key, expected: expectedSlots[key]!, context: "\(ctx).expected")
                    }
                }

                if let constraintsVal = sc["constraints"] {
                    let constraints = jsonObjectMap(constraintsVal, context: "\(ctx).constraints")
                    for key in constraints.keys.sorted() {
                        let cCtx = "\(ctx).constraints.\(key)"
                        switch key {
                        case "stroke.thin.min":
                            let minVal = jsonDoubleValue(constraints[key]!, context: cCtx)
                            precondition(snap.common.strokeThin >= minVal, "Expected stroke.thin >= \(minVal), got \(snap.common.strokeThin)")
                        case "stroke.focus.min":
                            let minVal = jsonDoubleValue(constraints[key]!, context: cCtx)
                            precondition(snap.common.strokeFocus >= minVal, "Expected stroke.focus >= \(minVal), got \(snap.common.strokeFocus)")
                        case "color.glassFallback.opaque":
                            let requireOpaque = jsonBoolValue(constraints[key]!, context: cCtx)
                            if requireOpaque {
                                precondition(snap.palette.glassFallback.a == 0xFF, "Expected opaque glassFallback at \(cCtx), got \(snap.palette.glassFallback.hexRGBA)")
                            }
                        default:
                            preconditionFailure("Unhandled constraint key '\(key)' at \(ctx)")
                        }
                    }
                }

                if let darkFallbackVal = sc["darkFallback"] {
                    var darkEnv = env
                    darkEnv.systemMode = .dark
                    let darkSnap = T.Resolver.resolve(definition: def, appearance: .dark, environment: darkEnv)
                    let dfTokens = jsonObjectMap(darkFallbackVal, context: "\(ctx).darkFallback")
                    for key in dfTokens.keys.sorted() {
                        assertSnapshotToken(darkSnap, key: key, expected: dfTokens[key]!, context: "\(ctx).darkFallback")
                    }
                }
            }
        }
        precondition(scenarioCount == 14, "Expected 14 snapshot scenarios across 4 themes, got \(scenarioCount)")

        // 8e. invalid/manifest.tsv full 27-row exact field path assertions (+ zero orphan fixtures)
        let manifestURL = invalidDir.appendingPathComponent("manifest.tsv")
        precondition(fm.fileExists(atPath: manifestURL.path), "Missing \(manifestURL.path)")
        let manifestContent = try! String(contentsOf: manifestURL, encoding: .utf8)
        let manifestLines = manifestContent
            .split(whereSeparator: { $0 == "\n" || $0 == "\r" })
            .map(String.init)
        precondition(manifestLines.count == 28, "Expected header + 27 rows in invalid/manifest.tsv, got \(manifestLines.count)")
        precondition(manifestLines[0] == "file\texpected_path\texpected_category", "Unexpected invalid manifest header: \(manifestLines[0])")

        var listedInvalidFiles = Set<String>()
        for (idx, line) in manifestLines.dropFirst().enumerated() {
            let cols = line.split(separator: "\t", omittingEmptySubsequences: false).map(String.init)
            precondition(cols.count == 3, "invalid/manifest.tsv row \(idx + 2) expected 3 columns")
            let filename = cols[0]
            let expectedPath = cols[1]
            precondition(listedInvalidFiles.insert(filename).inserted, "Duplicate manifest entry '\(filename)'")
            let fileURL = invalidDir.appendingPathComponent(filename)
            precondition(fm.fileExists(atPath: fileURL.path), "Missing invalid fixture \(fileURL.path)")
            let data = try! Data(contentsOf: fileURL)
            switch T.Validator.validate(data: data, allowBuiltinID: false, appVersion: T.SemVer(2, 8, 0)) {
            case .success(let def):
                preconditionFailure("Invalid fixture \(filename) unexpectedly succeeded as \(def.id)")
            case .failure(let err):
                precondition(
                    err.path == expectedPath,
                    "Path mismatch for invalid/\(filename): expected '\(expectedPath)', got '\(err.path)' (cat=\(err.category.rawValue), msg=\(err.message))"
                )
            }
        }
        precondition(listedInvalidFiles.count == 27)
        let diskInvalidJSONs = Set(
            (try! fm.contentsOfDirectory(at: invalidDir, includingPropertiesForKeys: nil))
                .filter { $0.pathExtension == "json" }
                .map(\.lastPathComponent)
        )
        precondition(
            diskInvalidJSONs == listedInvalidFiles,
            "Mismatch between invalid/*.json on disk and manifest.tsv: diskOnly=\(diskInvalidJSONs.subtracting(listedInvalidFiles)), manifestOnly=\(listedInvalidFiles.subtracting(diskInvalidJSONs))"
        )
    }

    print("UITheme Swift tests passed")
}
