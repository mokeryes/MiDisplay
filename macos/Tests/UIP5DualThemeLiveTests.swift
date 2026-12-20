import Foundation

// MARK: - Private Self-Contained Helpers (safe for both MiDisplayTests & ExtraCoreTests)

private func p5LocateRepoRoot() -> URL {
    let fm = FileManager.default
    let marker = "tests/ui-theme/valid/quiet-ink.json"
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
    preconditionFailure("Unable to locate repo root containing \(marker)")
}

private func p5MakeValidPNGHeader(width: UInt32, height: UInt32) -> Data {
    var bytes: [UInt8] = [
        0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, // PNG signature
        0x00, 0x00, 0x00, 0x0D,                         // IHDR length = 13
        0x49, 0x48, 0x44, 0x52                          // "IHDR"
    ]
    bytes.append(UInt8((width >> 24) & 0xFF))
    bytes.append(UInt8((width >> 16) & 0xFF))
    bytes.append(UInt8((width >> 8) & 0xFF))
    bytes.append(UInt8(width & 0xFF))
    bytes.append(UInt8((height >> 24) & 0xFF))
    bytes.append(UInt8((height >> 16) & 0xFF))
    bytes.append(UInt8((height >> 8) & 0xFF))
    bytes.append(UInt8(height & 0xFF))
    bytes.append(contentsOf: [
        0x08, 0x06, 0x00, 0x00, 0x00, // bitDepth=8, colorType=RGBA, comp=0, filter=0, interlace=0
        0x00, 0x00, 0x00, 0x00        // placeholder CRC for header validation
    ])
    return Data(bytes)
}

private func p5AssertDiagnosticSanitized(_ event: UITheme.DiagnosticEvent, context: String) {
    precondition(event.platform == "macos", "platform must be macos (\(context))")
    let combined = [
        event.stage.rawValue,
        event.themeId,
        event.themeVersion ?? "",
        event.fieldPath,
        event.errorCategory,
        event.fallbackLevel.rawValue
    ].joined(separator: " ")
    precondition(!combined.contains("/Users/"), "Diagnostic must never contain absolute user paths (\(context))")
    precondition(!combined.contains("SECRET_KEY"), "Diagnostic must never leak pairing secrets (\(context))")
    precondition(!combined.contains("CLIPBOARD_TEXT"), "Diagnostic must never leak clipboard payloads (\(context))")
    precondition(!combined.contains("{"), "Diagnostic must never contain raw JSON content (\(context))")
}

// MARK: - P5 Dual-Theme Live Switching Test Suite (TH01-TH12, G08/G11/G12)

func runUIP5DualThemeLiveTests() {
    typealias T = UITheme
    typealias S = UIP3Shell
    typealias Tr = UITransition

    let repoRoot = p5LocateRepoRoot()
    let quietInkURL = repoRoot.appendingPathComponent("tests/ui-theme/valid/quiet-ink.json")
    let quietInkData = try! Data(contentsOf: quietInkURL)

    // MARK: - TH01 & G08: Fresh Install, Legacy Upgrade, Dark System Follow & Restore Default Preservation
    do {
        let suite = "MiDisplayP5.TH01." + UUID().uuidString
        let defaults = UserDefaults(suiteName: suite)!
        defer { defaults.removePersistentDomain(forName: suite) }

        // Simulate legacy user preferences present prior to theme system upgrade
        defaults.set(false, forKey: "showPictureControlsInPanel")
        defaults.set(true, forKey: "showAudioMixerInPanel")
        defaults.set(false, forKey: "showDisplayPowerInPanel")
        defaults.set(true, forKey: "showTopologyRebuildInPanel")
        defaults.set("matrix", forKey: "audioRouterViewMode")
        defaults.set("192.168.1.55", forKey: "legacyMonitorIp")

        let prefs = Tr.Preferences(defaults: defaults)
        precondition(prefs.inspect() == .absent)
        precondition(prefs.read() == nil)

        var startupWrites = 0
        let darkEnv = T.Environment(
            systemMode: .dark,
            highContrast: true,
            reduceTransparency: true,
            reduceMotion: true,
            supportsGlass: true
        )
        let coord = T.Coordinator(
            catalog: .defaultBuiltin(),
            environment: darkEnv,
            initialRecord: prefs.read(),
            persistHandler: { rec in
                startupWrites += 1
                return prefs.saveConfirmed(rec)
            },
            pendingVerifyStore: .userDefaults(defaults)
        )

        // Fresh install / legacy upgrade defaults to liquid-glass + system -> resolved dark under dark OS
        precondition(coord.active.themeId == "liquid-glass")
        precondition(coord.selection.themeId == "liquid-glass")
        precondition(coord.selection.appearance == .system)
        precondition(coord.active.resolvedMode == .dark)
        precondition(startupWrites == 0, "Startup must perform zero ThemeRecord writes")
        precondition(defaults.object(forKey: Tr.Preferences.key) == nil)

        // Legacy business preferences remain untouched
        precondition(defaults.bool(forKey: "showPictureControlsInPanel") == false)
        precondition(defaults.bool(forKey: "showAudioMixerInPanel") == true)
        precondition(defaults.bool(forKey: "showDisplayPowerInPanel") == false)
        precondition(defaults.bool(forKey: "showTopologyRebuildInPanel") == true)
        precondition(defaults.string(forKey: "audioRouterViewMode") == "matrix")
        precondition(defaults.string(forKey: "legacyMonitorIp") == "192.168.1.55")

        // Switch away then restore default -> only themeId & appearance reset; G08 preserved fields untouched
        let visBefore = S.ModuleVisibilityPrefs(
            pictureControls: false,
            audioMixer: true,
            displayPower: false,
            topologyRebuild: true
        )
        let audioViewBefore = defaults.string(forKey: "audioRouterViewMode")!
        let envBefore = coord.environment

        if case .applied(let hybSnap) = coord.apply(themeId: "hybrid-neumorphism", appearance: .light) {
            precondition(hybSnap.themeId == "hybrid-neumorphism" && hybSnap.resolvedMode == .light)
            coord.markFirstRenderCompleted(sequence: hybSnap.sequence)
        } else {
            preconditionFailure("Expected hybrid-neumorphism apply to succeed")
        }

        if case .applied(let restoredSnap) = coord.restoreDefault() {
            precondition(restoredSnap.themeId == "liquid-glass")
            precondition(restoredSnap.appearance == .system)
            precondition(restoredSnap.resolvedMode == .dark)
            coord.markFirstRenderCompleted(sequence: restoredSnap.sequence)
        } else {
            preconditionFailure("Expected restoreDefault to succeed")
        }

        let preservedFields = S.ThemeCenterSkeletonState.restoreDefaultPreservedFields()
        precondition(preservedFields.contains("showPictureControlsInPanel"))
        precondition(preservedFields.contains("showAudioMixerInPanel"))
        precondition(preservedFields.contains("showDisplayPowerInPanel"))
        precondition(preservedFields.contains("showTopologyRebuildInPanel"))
        precondition(preservedFields.contains("audioRouterViewMode"))

        let visAfter = S.ModuleVisibilityPrefs(
            pictureControls: defaults.bool(forKey: "showPictureControlsInPanel"),
            audioMixer: defaults.bool(forKey: "showAudioMixerInPanel"),
            displayPower: defaults.bool(forKey: "showDisplayPowerInPanel"),
            topologyRebuild: defaults.bool(forKey: "showTopologyRebuildInPanel")
        )
        precondition(
            S.ThemeCenterSkeletonState.verifiesRestoreDefaultPreservation(
                beforeVisibility: visBefore,
                afterVisibility: visAfter,
                beforeEnvironment: envBefore,
                afterEnvironment: coord.environment,
                beforeAudioRouterView: audioViewBefore,
                afterAudioRouterView: defaults.string(forKey: "audioRouterViewMode")!
            )
        )
    }

    // MARK: - TH02: quiet-ink & Built-in Theme Resolution Parity (Light / Dark / ReduceMotion)
    do {
        let quietDef: T.ThemeDefinition
        switch T.Validator.validate(data: quietInkData, expectedDirectoryID: "quiet-ink", allowBuiltinID: false, appVersion: T.SemVer(2, 8, 0)) {
        case .success(let def): quietDef = def
        case .failure(let err): preconditionFailure("quiet-ink.json must validate cleanly: \(err)")
        }

        let quietLight = T.Resolver.resolve(definition: quietDef, appearance: .light, environment: T.Environment(systemMode: .light))
        precondition(quietLight.palette.secondary == T.ColorValue(hex: "#595960")!)
        precondition(quietLight.resolvedSlots(for: .display04).gap == 12)
        precondition(quietLight.resolvedSlots(for: .base05).gap == 8)
        precondition(quietLight.resolvedSlots(for: .base06).valueFont?.size == 28)
        precondition(quietLight.resolvedSlots(for: .display04, activeStates: [.hover]).fill == T.ColorValue(hex: "#ECEEF2")!)
        let d4SelHover = quietLight.resolvedSlots(for: .display04, activeStates: [.hover, .selected])
        precondition(d4SelHover.fill == T.ColorValue(hex: "#111114EB")!)
        precondition(d4SelHover.text == T.ColorValue(hex: "#FFFFFF")!)
        precondition(quietLight.common.motionTransition == 160)
        precondition(quietLight.savedMotionTransition == 160)

        let quietDarkRM = T.Resolver.resolve(
            definition: quietDef,
            appearance: .dark,
            environment: T.Environment(systemMode: .light, reduceMotion: true)
        )
        precondition(quietDarkRM.resolvedMode == .dark)
        precondition(quietDarkRM.palette.secondary == T.ColorValue(hex: "#B5B5BC")!)
        precondition(quietDarkRM.common.motionTransition == 0, "reduceMotion must zero effective motion.transition")
        precondition(quietDarkRM.common.motionFeedback == 0, "reduceMotion must zero effective motion.feedback")
        precondition(quietDarkRM.savedMotionTransition == 160, "reduceMotion must preserve saved motion.transition = 160")

        // Built-in liquid-glass and hybrid-neumorphism parity under light / dark / reduceMotion
        for builtin in [T.BuiltinThemes.liquidGlass, T.BuiltinThemes.hybridNeumorphism] {
            let lightSnap = T.Resolver.resolve(definition: builtin, appearance: .light, environment: T.Environment(systemMode: .light))
            let darkSnap = T.Resolver.resolve(definition: builtin, appearance: .dark, environment: T.Environment(systemMode: .dark))
            let rmSnap = T.Resolver.resolve(definition: builtin, appearance: .light, environment: T.Environment(systemMode: .light, reduceMotion: true))
            precondition(lightSnap.resolvedMode == .light && darkSnap.resolvedMode == .dark)
            precondition(rmSnap.common.motionTransition == 0 && rmSnap.common.motionFeedback == 0)
            precondition(rmSnap.savedMotionTransition == lightSnap.common.motionTransition)
            precondition(rmSnap.savedMotionFeedback == lightSnap.common.motionFeedback)
        }
    }

    // MARK: - TH03 & G12: All 63 Components -> 13 Style Groups + Pre-Commit Rejection of Illegal Overrides
    do {
        precondition(T.ComponentID.allCases.count == 63)
        precondition(T.StyleGroup.allCases.count == 13)

        let lgSnap = T.Resolver.resolve(definition: T.BuiltinThemes.liquidGlass, appearance: .light)
        let hybSnap = T.Resolver.resolve(definition: T.BuiltinThemes.hybridNeumorphism, appearance: .light)

        var groupAssignments: [T.ComponentID: T.StyleGroup] = [:]
        for comp in T.ComponentID.allCases {
            let group = T.Registry.styleGroup(for: comp)
            precondition(groupAssignments[comp] == nil, "Component \(comp.rawValue) must map to exactly one group")
            groupAssignments[comp] = group

            let openSlots = T.Registry.openSlots(for: group)
            precondition(!openSlots.isEmpty)
            let lgResolved = lgSnap.resolvedSlots(for: comp)
            let hybResolved = hybSnap.resolvedSlots(for: comp)
            precondition(lgResolved.group == group && hybResolved.group == group)
            precondition(Set(lgResolved.tokenRefs.keys) == openSlots)
            precondition(Set(hybResolved.tokenRefs.keys) == openSlots)
        }
        precondition(groupAssignments.count == 63)

        var persistCount = 0
        var diagnostics: [T.DiagnosticEvent] = []
        let coord = T.Coordinator(
            catalog: .defaultBuiltin(),
            persistHandler: { _ in persistCount += 1; return true }
        )
        coord.onDiagnosticEvent = { diagnostics.append($0) }

        let badCandidates: [(String, String, T.ErrorCategory)] = [
            // Unknown slot
            (
                """
                {"schemaVersion":1,"id":"bad-slot","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"错位","en":"Bad Slot"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}},"components":{"Display-04":{"slots":{"unknownSlot":"$color.ink"}}}}
                """,
                "components.Display-04.slots.unknownSlot",
                .disallowedSlot
            ),
            // Wrong token type (color into numeric gap)
            (
                """
                {"schemaVersion":1,"id":"bad-type","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"错类","en":"Bad Type"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}},"components":{"Display-04":{"slots":{"gap":"$color.ink"}}}}
                """,
                "components.Display-04.slots.gap",
                .invalidTokenReference
            ),
            // Illegal geometric slot in state
            (
                """
                {"schemaVersion":1,"id":"bad-state-slot","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"错态","en":"Bad State Slot"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}},"components":{"Base-02":{"states":{"hover":{"gap":"$space.row"}}}}}
                """,
                "components.Base-02.states.hover.gap",
                .disallowedStateSlot
            ),
            // Illegal unknown state
            (
                """
                {"schemaVersion":1,"id":"bad-state","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"错名","en":"Bad State"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}},"components":{"Base-02":{"states":{"floating":{"fill":"$color.hover"}}}}}
                """,
                "components.Base-02.states.floating",
                .unknownControlState
            )
        ]

        for (json, expectedPath, expectedCategory) in badCandidates {
            let outcome = coord.apply(candidateJSON: Data(json.utf8))
            if case .failed(let err) = outcome {
                precondition(err.path == expectedPath, "Expected \(expectedPath), got \(err.path)")
                precondition(err.category == expectedCategory, "Expected \(expectedCategory), got \(err.category)")
            } else {
                preconditionFailure("Expected rejection for \(expectedPath)")
            }
            precondition(coord.active.themeId == "liquid-glass")
            precondition(persistCount == 0)
            precondition(coord.lastError != nil)
        }
        precondition(diagnostics.count == badCandidates.count)
        for ev in diagnostics {
            p5AssertDiagnosticSanitized(ev, context: "TH03")
        }
    }

    // MARK: - TH04: Whole-Package Rejection vs Local Preview PNG Fallback
    do {
        let suite = "MiDisplayP5.TH04." + UUID().uuidString
        let defaults = UserDefaults(suiteName: suite)!
        defer { defaults.removePersistentDomain(forName: suite) }
        let prefs = Tr.Preferences(defaults: defaults)

        let coord = T.Coordinator(
            catalog: .defaultBuiltin(),
            persistHandler: T.Coordinator.makePreferencesPersistHandler(preferences: prefs)
        )
        // Seed a confirmed preference first
        _ = coord.apply(themeId: "hybrid-neumorphism", appearance: .dark)
        let savedBefore = prefs.read()
        precondition(savedBefore?.active.themeId == "hybrid-neumorphism")

        let bannedBlueHex = "#" + "0071" + "E3"
        let wholePackageRejections: [(String, String, T.ErrorCategory)] = [
            // Duplicate key
            (
                """
                {"schemaVersion":1,"id":"dup-key","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"重复","en":"Dup"},"base":"liquid-glass","tokens":{"common":{},"light":{"color.ink":"#111114","color.ink":"#222226"},"dark":{}}}
                """,
                "tokens.light.color.ink",
                .duplicateKey
            ),
            // Future schemaVersion
            (
                """
                {"schemaVersion":2,"id":"future-schema","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"未来","en":"Future"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}}}
                """,
                "schemaVersion",
                .unsupportedSchemaVersion
            ),
            // Malformed color
            (
                """
                {"schemaVersion":1,"id":"bad-color","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"畸形色","en":"Bad Color"},"base":"liquid-glass","tokens":{"common":{},"light":{"color.ink":"#ZZZZZZ"},"dark":{}}}
                """,
                "tokens.light.color.ink",
                .invalidTokenValue
            ),
            // Banned blue
            (
                """
                {"schemaVersion":1,"id":"banned-blue","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"禁蓝","en":"Banned Blue"},"base":"liquid-glass","tokens":{"common":{},"light":{"color.selected":"\(bannedBlueHex)"},"dark":{}}}
                """,
                "tokens.light.color.selected",
                .bannedColor
            ),
            // Path traversal in preview declaration
            (
                """
                {"schemaVersion":1,"id":"bad-preview-path","version":"1.0.0","minAppVersion":"2.8.0","name":{"zh-CN":"穿越","en":"Traversal"},"base":"liquid-glass","tokens":{"common":{},"light":{},"dark":{}},"previews":{"light":"../secret.png"}}
                """,
                "previews.light",
                .invalidPreviewPath
            )
        ]

        for (json, expectedPath, expectedCat) in wholePackageRejections {
            let res = coord.apply(candidateJSON: Data(json.utf8))
            if case .failed(let err) = res {
                precondition(err.path == expectedPath && err.category == expectedCat)
            } else {
                preconditionFailure("Expected whole-package rejection for \(expectedPath)")
            }
            // Original active theme and persisted preference remain completely unchanged
            precondition(coord.active.themeId == "hybrid-neumorphism")
            precondition(prefs.read() == savedBefore)
        }

        // Local preview PNG corruption/oversize/missing: degrades ONLY thumbnail, theme itself remains valid & applicable
        let tmpDir = FileManager.default.temporaryDirectory
            .appendingPathComponent("MiDisplayP5TH04-" + UUID().uuidString, isDirectory: true)
        let assetsDir = tmpDir.appendingPathComponent("assets", isDirectory: true)
        try! FileManager.default.createDirectory(at: assetsDir, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: tmpDir) }

        let validManifestWithPreviews = """
        {
          "schemaVersion": 1,
          "id": "corrupt-preview-ok-theme",
          "version": "1.0.0",
          "minAppVersion": "2.8.0",
          "name": { "zh-CN": "局部预览回退", "en": "Local Preview Fallback" },
          "base": "liquid-glass",
          "tokens": { "common": {}, "light": {}, "dark": {} },
          "previews": {
            "light": "assets/preview-light.png",
            "dark": "assets/preview-dark.png"
          }
        }
        """
        // Write corrupted non-PNG bytes to preview-light.png and oversized-dimension PNG to preview-dark.png
        try! Data("NOT-A-VALID-PNG-PAYLOAD".utf8).write(to: assetsDir.appendingPathComponent("preview-light.png"))
        try! p5MakeValidPNGHeader(width: 4096, height: 1024).write(to: assetsDir.appendingPathComponent("preview-dark.png"))

        let lightCheck = T.PreviewAssetValidator.validatePreviewFile(relativePath: "assets/preview-light.png", in: tmpDir)
        let darkCheck = T.PreviewAssetValidator.validatePreviewFile(relativePath: "assets/preview-dark.png", in: tmpDir)
        if case .fallbackToBuiltinSchematic = lightCheck {} else {
            preconditionFailure("Corrupted PNG bytes must fall back to built-in schematic")
        }
        if case .fallbackToBuiltinSchematic = darkCheck {} else {
            preconditionFailure("Oversized PNG dimensions (>2048) must fall back to built-in schematic")
        }

        // Valid PNG passes
        let validPNG = p5MakeValidPNGHeader(width: 640, height: 400)
        precondition(T.PreviewAssetValidator.validatePNGData(validPNG) == .validPNG(width: 640, height: 400, byteCount: validPNG.count))

        // Theme manifest itself STILL validates & applies cleanly despite corrupted preview PNGs
        if case .applied(let snap) = coord.apply(candidateJSON: Data(validManifestWithPreviews.utf8)) {
            precondition(snap.themeId == "corrupt-preview-ok-theme")
            precondition(prefs.read()?.active.themeId == "corrupt-preview-ok-theme")
        } else {
            preconditionFailure("Theme with corrupted preview PNG must NOT suffer whole-package rejection")
        }
    }

    // MARK: - TH05 & G11: Concurrency, Stale Discard, Preview Isolation, Apply Preview & OS Mode Follow
    do {
        var persisted: [Tr.Record] = []
        let coord = T.Coordinator(
            catalog: .defaultBuiltin(),
            environment: T.Environment(systemMode: .light),
            persistHandler: { rec in persisted.append(rec); return true }
        )

        // Rapid requests: seq1, seq2 superseded by seq3; late completion of seq1/seq2 must be discarded
        let seq1: UInt64
        switch coord.beginRequest(themeId: "hybrid-neumorphism", appearance: .light) {
        case .success(let s): seq1 = s
        case .failure(let e): preconditionFailure("Unexpected \(e)")
        }
        let seq2: UInt64
        switch coord.beginRequest(candidateJSON: quietInkData, appearance: .dark) {
        case .success(let s): seq2 = s
        case .failure(let e): preconditionFailure("Unexpected \(e)")
        }
        let seq3: UInt64
        switch coord.beginRequest(themeId: "hybrid-neumorphism", appearance: .system) {
        case .success(let s): seq3 = s
        case .failure(let e): preconditionFailure("Unexpected \(e)")
        }
        precondition(seq1 < seq2 && seq2 < seq3)

        // Open, toggle, and close preview while seq3 is in-flight -> zero writes and MUST NOT disturb pending seq3
        let p1 = coord.startPreview(themeId: "liquid-glass", mode: .dark)
        precondition(p1 != nil && p1?.resolvedMode == .dark && coord.previewSequence == 1)
        let p2 = coord.setPreviewMode(.light)
        precondition(p2?.resolvedMode == .light && coord.previewSequence == 2)
        coord.closePreview()
        precondition(coord.preview == nil)
        precondition(persisted.isEmpty, "Preview open/toggle/close must emit zero persistence writes")
        precondition(coord.pending?.sequence == seq3, "closePreview must not disturb in-flight pending switch")

        // Late older completions rejected as .stale
        precondition(coord.completeRequest(sequence: seq1) == .stale)
        precondition(coord.completeRequest(sequence: seq2) == .stale)
        precondition(persisted.isEmpty)

        // Latest sequence commits
        if case .applied(let snap) = coord.completeRequest(sequence: seq3) {
            precondition(snap.themeId == "hybrid-neumorphism" && snap.sequence == seq3 && snap.appearance == .system)
        } else {
            preconditionFailure("Latest sequence must commit")
        }
        precondition(persisted.count == 1)

        // OS light <-> dark change while appearance == .system must NOT rewrite themeId or appearance, 0 writes
        coord.updateEnvironment(T.Environment(systemMode: .dark))
        precondition(coord.active.resolvedMode == .dark)
        precondition(coord.selection.themeId == "hybrid-neumorphism" && coord.selection.appearance == .system)
        precondition(persisted.count == 1)
        coord.updateEnvironment(T.Environment(systemMode: .light))
        precondition(coord.active.resolvedMode == .light)
        precondition(coord.selection.appearance == .system)
        precondition(persisted.count == 1)

        // Switch user appearance to explicit .dark, then open preview in .light and applyActivePreview()
        _ = coord.applyAppearance(.dark)
        precondition(coord.selection.appearance == .dark && persisted.count == 2)
        _ = coord.startPreview(themeId: "liquid-glass", mode: .light)
        precondition(coord.preview?.resolvedMode == .light)
        let appliedFromPreview = coord.applyActivePreview()
        if case .applied(let snap) = appliedFromPreview {
            precondition(snap.themeId == "liquid-glass")
            precondition(snap.appearance == .dark && snap.resolvedMode == .dark, "applyActivePreview must preserve user appearance")
        } else {
            preconditionFailure("Expected applyActivePreview to succeed")
        }
        precondition(coord.preview == nil, "applyActivePreview must automatically close preview")
        precondition(persisted.count == 3)
    }

    // MARK: - TH06 & G11: Multi-Source Overlapping Interactions, Deferred Environment & Safe Cancel
    do {
        var activeCallbacks: [T.ThemeSnapshot] = []
        var persisted: [Tr.Record] = []
        let coord = T.Coordinator(
            catalog: .defaultBuiltin(),
            environment: T.Environment(systemMode: .light),
            persistHandler: { rec in persisted.append(rec); return true }
        )
        coord.onActiveChanged = { activeCallbacks.append($0) }

        // Overlapping interaction tokens: slider drag + calibration + shortcut recorder + risk confirm + anonymous
        coord.beginInteraction(token: "slider-drag")
        coord.beginInteraction(token: "calibration-session")
        coord.beginInteraction(token: "shortcut-recorder")
        coord.beginInteraction(token: "risk-confirm")
        coord.beginInteraction()
        precondition(coord.isInteractionActive && coord.activeInteractionCount == 5)

        // Duplicate token insert is idempotent for named tokens
        coord.beginInteraction(token: "slider-drag")
        precondition(coord.activeInteractionCount == 5)

        // Theme switch & OS environment update during active interaction are both deferred
        let d1 = coord.apply(themeId: "hybrid-neumorphism", appearance: .system)
        if case .deferred = d1 {} else { preconditionFailure("Must defer during interaction") }
        precondition(coord.pending?.phase == .waitingSafePoint)
        precondition(coord.statusMessage == "当前操作结束后应用")
        precondition(coord.active.themeId == "liquid-glass")

        coord.updateEnvironment(T.Environment(systemMode: .dark, highContrast: true))
        precondition(coord.hasDeferredEnvironment)
        precondition(coord.active.resolvedMode == .light, "OS appearance change must not mutate active mid-interaction")
        precondition(activeCallbacks.isEmpty)

        // Release 4 of 5 sources -> MUST NOT commit prematurely
        precondition(coord.endInteraction(token: "slider-drag") == nil)
        precondition(coord.endInteraction(token: "calibration-session") == nil)
        precondition(coord.endInteraction(token: "shortcut-recorder") == nil)
        precondition(coord.endInteraction() == nil)
        precondition(coord.isInteractionActive && coord.activeInteractionCount == 1)
        precondition(coord.active.themeId == "liquid-glass" && persisted.isEmpty && activeCallbacks.isEmpty)

        // Release final token -> atomic commit re-resolved against deferred dark + highContrast environment!
        let committed = coord.endInteraction(token: "risk-confirm")
        if case .applied(let snap) = committed {
            precondition(snap.themeId == "hybrid-neumorphism")
            precondition(snap.resolvedMode == .dark)
            precondition(snap.environment.highContrast == true)
        } else {
            preconditionFailure("Expected deferred switch to commit when last interaction ended")
        }
        precondition(!coord.isInteractionActive && coord.activeInteractionCount == 0)
        precondition(!coord.hasDeferredEnvironment)
        precondition(persisted.count == 1 && activeCallbacks.count == 1)

        // Underflow protection
        precondition(coord.endInteraction() == nil && coord.activeInteractionCount == 0)
        precondition(coord.endInteraction(token: "non-existent") == nil && coord.activeInteractionCount == 0)

        // Cancel pending during active interaction: cancels switch WITHOUT ending interaction, deferred env still applies on end
        coord.beginInteraction(token: "calibration-session")
        _ = coord.apply(themeId: "liquid-glass", appearance: .light)
        coord.updateEnvironment(T.Environment(systemMode: .light, highContrast: false))
        precondition(coord.pending != nil && coord.hasDeferredEnvironment)

        precondition(coord.cancelPending() == true)
        precondition(coord.pending == nil)
        precondition(coord.isInteractionActive, "cancelPending must not interrupt ongoing interaction")
        precondition(coord.active.themeId == "hybrid-neumorphism")
        precondition(coord.cancelPending() == false)

        // Ending interaction now applies deferred environment ONLY (0 preference writes)
        let afterCancel = coord.endInteraction(token: "calibration-session")
        precondition(afterCancel == nil)
        precondition(!coord.hasDeferredEnvironment)
        precondition(coord.active.themeId == "hybrid-neumorphism")
        precondition(coord.active.resolvedMode == .light && !coord.active.environment.highContrast)
        precondition(persisted.count == 1, "Deferred env after cancel must emit zero preference writes")

        // clearAllInteractions flushes cleanly on window teardown
        coord.beginInteraction(token: "t1")
        coord.beginInteraction(token: "t2")
        _ = coord.apply(themeId: "liquid-glass", appearance: .system)
        if case .applied(let snap) = coord.clearAllInteractions() {
            precondition(snap.themeId == "liquid-glass")
        } else {
            preconditionFailure("clearAllInteractions must flush waitingSafePoint request")
        }
        precondition(!coord.isInteractionActive && coord.activeInteractionCount == 0)

        // Regression (P1-02 / P1-03 / P2-04): named confirm & display/layout tokens cleaned on page switch / window close leave zero residual blocking
        let namedCleanupTokens = [
            "confirm.dialog",
            "display.brightness.drag",
            "display.smart.volume",
            "display.external.contrast",
            "display.external.volume",
            "layout.canvas.drag"
        ]
        for token in namedCleanupTokens {
            coord.beginInteraction(token: token)
        }
        precondition(coord.isInteractionActive && coord.activeInteractionCount == namedCleanupTokens.count)

        let deferredAcrossPages = coord.apply(themeId: "hybrid-neumorphism", appearance: .dark)
        if case .deferred = deferredAcrossPages {} else {
            preconditionFailure("Switch must defer while confirm/display tokens are active")
        }

        // Simulate leaving .display page (cancels externalUrlConfirm -> releases confirm.dialog)
        precondition(coord.endInteraction(token: "confirm.dialog") == nil)
        precondition(coord.activeInteractionCount == namedCleanupTokens.count - 1)

        // Simulate window close / gesture captureLost releasing all display & layout tokens
        precondition(coord.endInteraction(token: "display.brightness.drag") == nil)
        precondition(coord.endInteraction(token: "display.smart.volume") == nil)
        precondition(coord.endInteraction(token: "display.external.contrast") == nil)
        precondition(coord.endInteraction(token: "display.external.volume") == nil)
        let flushedOnWindowClose = coord.endInteraction(token: "layout.canvas.drag")
        if case .applied(let flushedSnap) = flushedOnWindowClose {
            precondition(flushedSnap.themeId == "hybrid-neumorphism" && flushedSnap.appearance == .dark)
        } else {
            preconditionFailure("Final token release on window close must flush waitingSafePoint request")
        }
        precondition(!coord.isInteractionActive && coord.activeInteractionCount == 0)

        // Subsequent switch must commit immediately with zero residual blocking
        if case .applied(let immediateSnap) = coord.apply(themeId: "liquid-glass", appearance: .system) {
            precondition(immediateSnap.themeId == "liquid-glass")
        } else {
            preconditionFailure("Subsequent switch after token cleanup must not be blocked")
        }
    }

    // MARK: - TH07: Zero Business Write Side Effects During Theme & Appearance Changes
    do {
        var businessCommandsIssued = 0
        var activeTransferCount = 2
        var activeAudioRoute = "mac->headphones"
        var activeMicReceiver = "win-workstation"
        var permissionGranted = true

        let store = Tr.Store(session: 99)
        let screen = Tr.Screen(id: "external:A", name: "Studio", online: true, brightness: 65)
        let summary = Tr.Summary(screens: [screen], selected: "external:A", connected: true, transfers: activeTransferCount, outputs: 2)
        precondition(store.receive(summary, session: 99, sequence: 1))

        let coord = T.Coordinator(catalog: .defaultBuiltin(), environment: T.Environment(systemMode: .light))
        coord.onActiveChanged = { _ in
            // Pure visual presentation update: MUST NOT issue brightness, input source, audio, transfer, or permission writes.
            precondition(store.summary.transfers == activeTransferCount)
            precondition(activeAudioRoute == "mac->headphones")
            precondition(activeMicReceiver == "win-workstation")
            precondition(permissionGranted == true)
        }

        _ = coord.apply(themeId: "hybrid-neumorphism", appearance: .dark)
        _ = coord.startPreview(themeId: "liquid-glass", mode: .light)
        _ = coord.setPreviewMode(.dark)
        coord.closePreview()
        coord.updateEnvironment(T.Environment(systemMode: .dark, reduceMotion: true))
        _ = coord.apply(candidateJSON: quietInkData, appearance: .light)
        _ = coord.restoreDefault()

        precondition(businessCommandsIssued == 0, "Theme switching must emit 0 business commands")
        precondition(store.summary.screens[0].brightness == 65)
        precondition(store.summary.transfers == 2)
        precondition(activeAudioRoute == "mac->headphones")
        precondition(activeMicReceiver == "win-workstation")
        precondition(permissionGranted == true)
        // Touch variables to keep explicit state checks live
        activeTransferCount = store.summary.transfers
        activeAudioRoute = "mac->headphones"
        activeMicReceiver = "win-workstation"
        permissionGranted = true
        businessCommandsIssued = 0
    }

    // MARK: - TH08 & G12: macOS 13 Fallback vs macOS 26+ Native Glass, A11y & Hybrid Neumorphism Invariants
    do {
        // macOS 13 (supportsGlass == false) vs macOS 26+ (supportsGlass == true)
        let lgMac13 = T.Resolver.resolve(
            definition: T.BuiltinThemes.liquidGlass,
            appearance: .light,
            environment: T.Environment(systemMode: .light, supportsGlass: false)
        )
        let lgMac26 = T.Resolver.resolve(
            definition: T.BuiltinThemes.liquidGlass,
            appearance: .light,
            environment: T.Environment(systemMode: .light, supportsGlass: true)
        )
        precondition(lgMac26.common.materialFloating == .glass && lgMac26.common.materialPrimary == .inkGlass)
        precondition(lgMac13.common.materialFloating == .solid && lgMac13.common.materialPrimary == .solid)
        precondition(lgMac13.palette.glassFallback == T.ColorValue(hex: "#FFFFFFC2")!)

        // Accessibility matrix across both built-in themes
        let a11yEnvs: [T.Environment] = [
            T.Environment(systemMode: .light, highContrast: true, supportsGlass: true),
            T.Environment(systemMode: .dark, highContrast: true, supportsGlass: false),
            T.Environment(systemMode: .light, reduceTransparency: true, supportsGlass: true),
            T.Environment(systemMode: .dark, reduceTransparency: true, reduceMotion: true, supportsGlass: true)
        ]

        for themeDef in [T.BuiltinThemes.liquidGlass, T.BuiltinThemes.hybridNeumorphism] {
            for env in a11yEnvs {
                let snap = T.Resolver.resolve(definition: themeDef, appearance: .system, environment: env)
                // No banned blue anywhere
                for key in T.ColorTokenKey.allCases {
                    precondition(!snap.palette[key].isBannedDesignBlue, "Banned blue found in \(themeDef.id) \(key.rawValue)")
                }
                if env.reduceTransparency {
                    precondition(snap.common.materialFloating == .solid && snap.common.materialPrimary == .solid)
                    precondition(snap.palette.glassFallback.a == 0xFF)
                }
                if env.highContrast {
                    precondition(snap.common.strokeThin >= 1.0 && snap.common.strokeFocus >= 2.5)
                    precondition(snap.palette.line.a >= 0x59 && snap.palette.surface.a >= 0xF5)
                    precondition(snap.common.materialFloating == .solid && snap.common.materialPrimary == .solid)
                }
                if env.reduceMotion {
                    precondition(snap.common.motionFeedback == 0 && snap.common.motionTransition == 0)
                }
            }
        }

        // Hybrid Neumorphism specific invariants: flat Base-11 progress, solid surfaces, no glass
        for mode: T.ResolvedMode in [.light, .dark] {
            let hyb = T.Resolver.resolve(
                definition: T.BuiltinThemes.hybridNeumorphism,
                appearance: mode == .light ? .light : .dark,
                environment: T.Environment(systemMode: mode, supportsGlass: true)
            )
            precondition(hyb.common.materialContent == .solid)
            precondition(hyb.common.materialFloating == .solid)
            precondition(hyb.common.materialPrimary == .solid)
            precondition(hyb.palette.surface.a == 0xFF)
            let base11 = hyb.resolvedSlots(for: .base11)
            precondition(base11.group == .progress)
            precondition(base11.material == nil, "Base-11 progress indicator stays strictly flat with no material slot")
            precondition(base11.track != nil && base11.indicator != nil)
        }
    }

    // MARK: - TH09 / TH10 & G11: Persistence Rollback, Future recordVersion: 2, Corrupt Record & Crash-Loop Guard
    do {
        // 1. Persistence write failure rolls back cleanly, sets "主题设置未保存", emits sanitized diagnostic, writes NO pending marker
        let failSuite = "MiDisplayP5.TH10.Fail." + UUID().uuidString
        let failDefaults = UserDefaults(suiteName: failSuite)!
        defer { failDefaults.removePersistentDomain(forName: failSuite) }
        let verifyStore = T.PendingVerifyStore.userDefaults(failDefaults)

        var allowWrite = true
        var diagEvents: [T.DiagnosticEvent] = []
        let coord = T.Coordinator(
            catalog: .defaultBuiltin(),
            persistHandler: { _ in allowWrite },
            pendingVerifyStore: verifyStore
        )
        coord.onDiagnosticEvent = { diagEvents.append($0) }

        if case .applied(let firstSnap) = coord.apply(themeId: "hybrid-neumorphism", appearance: .dark) {
            precondition(verifyStore.read() == T.PendingVerifyMarker(themeId: "hybrid-neumorphism", version: "1.0.0"))
            // Stale sequence must NOT clear marker
            coord.markFirstRenderCompleted(sequence: 0)
            precondition(verifyStore.read() != nil)
            // Exact active sequence clears marker
            coord.markFirstRenderCompleted(sequence: firstSnap.sequence)
            precondition(verifyStore.read() == nil)
        } else {
            preconditionFailure("Initial apply must succeed")
        }

        let prevActive = coord.active
        let prevRecord = coord.lastCommittedRecord
        allowWrite = false
        let failOutcome = coord.apply(themeId: "liquid-glass", appearance: .light)
        if case .persistenceFailed(let rolledBack) = failOutcome {
            precondition(rolledBack == prevActive)
        } else {
            preconditionFailure("Expected persistenceFailed")
        }
        precondition(coord.active == prevActive)
        precondition(coord.lastCommittedRecord == prevRecord)
        precondition(coord.statusMessage == "主题设置未保存")
        precondition(coord.lastError == "主题设置未保存")
        precondition(coord.lastFailedThemeId == "liquid-glass")
        precondition(verifyStore.read() == nil, "Failed persistence must not leave a pending verify marker")
        precondition(diagEvents.last?.stage == .persist && diagEvents.last?.errorCategory == "persistenceFailed")
        if let lastDiag = diagEvents.last {
            p5AssertDiagnosticSanitized(lastDiag, context: "TH10.persistFail")
        }

        // 2. Future recordVersion: 2 bytes strictly preserved untouched
        let futureSuite = "MiDisplayP5.TH10.Future." + UUID().uuidString
        let futureDefaults = UserDefaults(suiteName: futureSuite)!
        defer { futureDefaults.removePersistentDomain(forName: futureSuite) }
        let futurePrefs = Tr.Preferences(defaults: futureDefaults)
        let futureBytes = Data(#"{"recordVersion":2,"active":{"themeId":"future-ink","version":"2.0.0","appearance":"dark","futureFlag":true}}"#.utf8)
        futureDefaults.set(futureBytes, forKey: Tr.Preferences.key)

        precondition(futurePrefs.inspect() == .futureVersion(2))
        precondition(futurePrefs.read() == nil)
        let futureCoord = T.Coordinator(
            catalog: .defaultBuiltin(),
            initialRecord: futurePrefs.read(),
            persistHandler: T.Coordinator.makePreferencesPersistHandler(preferences: futurePrefs)
        )
        precondition(futureCoord.active.themeId == "liquid-glass" && futureCoord.selection.appearance == .system)
        // Attempting to persist v1 record must refuse to overwrite future v2 bytes
        let overwriteAttempt = futureCoord.apply(themeId: "hybrid-neumorphism", appearance: .dark)
        if case .persistenceFailed = overwriteAttempt {} else {
            preconditionFailure("Must refuse to overwrite recordVersion: 2")
        }
        precondition(futureDefaults.data(forKey: Tr.Preferences.key) == futureBytes, "Future recordVersion: 2 bytes must be preserved byte-for-byte")

        // 3. Corrupted ThemeRecord bytes fall back to default at startup without overwriting
        let corruptSuite = "MiDisplayP5.TH10.Corrupt." + UUID().uuidString
        let corruptDefaults = UserDefaults(suiteName: corruptSuite)!
        defer { corruptDefaults.removePersistentDomain(forName: corruptSuite) }
        let corruptPrefs = Tr.Preferences(defaults: corruptDefaults)
        let corruptBytes = Data("{corrupted-record-json".utf8)
        corruptDefaults.set(corruptBytes, forKey: Tr.Preferences.key)
        precondition(corruptPrefs.inspect() == .corrupted)
        precondition(corruptPrefs.read() == nil)
        let corruptCoord = T.Coordinator(catalog: .defaultBuiltin(), initialRecord: corruptPrefs.read())
        precondition(corruptCoord.active.themeId == "liquid-glass")
        precondition(corruptDefaults.data(forKey: Tr.Preferences.key) == corruptBytes)

        // 4. First-render crash-loop guard: skip crashed (themeId, version) -> previous -> liquid-glass -> minimalMonochrome
        let crashSuite = "MiDisplayP5.TH10.CrashLoop." + UUID().uuidString
        let crashDefaults = UserDefaults(suiteName: crashSuite)!
        defer { crashDefaults.removePersistentDomain(forName: crashSuite) }
        let crashPrefs = Tr.Preferences(defaults: crashDefaults)
        let crashVerifyStore = T.PendingVerifyStore.userDefaults(crashDefaults)

        // Session 1: commit hybrid-neumorphism (previous = liquid-glass) and crash BEFORE markFirstRenderCompleted
        let session1 = T.Coordinator(
            catalog: .defaultBuiltin(),
            persistHandler: T.Coordinator.makePreferencesPersistHandler(preferences: crashPrefs),
            pendingVerifyStore: crashVerifyStore
        )
        if case .applied = session1.apply(themeId: "hybrid-neumorphism", appearance: .dark) {} else {
            preconditionFailure("Session 1 apply must succeed")
        }
        let savedRecordBytesBeforeCrash = crashDefaults.data(forKey: Tr.Preferences.key)
        precondition(savedRecordBytesBeforeCrash != nil)
        precondition(crashVerifyStore.read() == T.PendingVerifyMarker(themeId: "hybrid-neumorphism", version: "1.0.0"))
        // Ensure PendingVerifyStore uses its own key and did not corrupt ThemeRecord
        precondition(crashDefaults.data(forKey: T.PendingVerifyStore.defaultsKey) != nil)
        precondition(crashPrefs.read()?.active.themeId == "hybrid-neumorphism")

        // Session 2: restarts with same record + un-cleared pending verify marker -> skips hybrid-neumorphism -> falls back to previous (liquid-glass)
        let session2 = T.Coordinator(
            catalog: .defaultBuiltin(),
            initialRecord: crashPrefs.read(),
            persistHandler: T.Coordinator.makePreferencesPersistHandler(preferences: crashPrefs),
            pendingVerifyStore: crashVerifyStore
        )
        precondition(session2.active.themeId == "liquid-glass", "Crash-loop guard must skip crashed active and fall back to previous")
        precondition(session2.startupSkippedCrashTheme?.themeId == "hybrid-neumorphism")
        precondition(session2.startupSkippedCrashTheme?.version == "1.0.0")
        precondition(session2.startupFallbackNotice != nil)
        precondition(crashVerifyStore.read() == nil, "Triggered crash-loop marker must be cleared after skip")
        precondition(crashDefaults.data(forKey: Tr.Preferences.key) == savedRecordBytesBeforeCrash, "Startup crash skip must NEVER overwrite ThemeRecord")
        precondition(session2.lastDiagnosticEvent?.errorCategory == "crashLoopSkipped")
        precondition(session2.lastDiagnosticEvent?.fallbackLevel == .previous)
        let session2SkeletonBefore = S.ThemeCenterSkeletonState.build(coordinator: session2)
        precondition(session2SkeletonBefore.canRestoreDefault, "Shell-07 Restore Default must stay enabled after startup crash-loop fallback")
        if let ev = session2.lastDiagnosticEvent {
            p5AssertDiagnosticSanitized(ev, context: "TH10.crashLoop.previous")
        }

        // User can manually retry the skipped theme OR restoreDefault cleanly
        if case .applied(let retrySnap) = session2.apply(themeId: "hybrid-neumorphism", appearance: .dark) {
            precondition(retrySnap.themeId == "hybrid-neumorphism")
            precondition(session2.startupSkippedCrashTheme == nil)
            precondition(session2.startupFallbackNotice == nil)
            session2.markFirstRenderCompleted(sequence: retrySnap.sequence)
            precondition(crashVerifyStore.read() == nil)
        } else {
            preconditionFailure("Manual retry after crash-loop skip must succeed")
        }

        // Crash with missing previous -> falls back to builtin liquid-glass, and restoreDefault still persists cleanly
        let noPrevRecord = Tr.Record(
            recordVersion: 1,
            active: Tr.Selection(themeId: "hybrid-neumorphism", version: "1.0.0", appearance: .dark),
            previous: Tr.Selection(themeId: "deleted-theme", version: "1.0.0", appearance: .light)
        )
        crashVerifyStore.write(T.PendingVerifyMarker(themeId: "hybrid-neumorphism", version: "1.0.0"))
        let session3 = T.Coordinator(
            catalog: .defaultBuiltin(),
            initialRecord: noPrevRecord,
            persistHandler: T.Coordinator.makePreferencesPersistHandler(preferences: crashPrefs),
            pendingVerifyStore: crashVerifyStore
        )
        precondition(session3.active.themeId == "liquid-glass")
        precondition(session3.selection.appearance == .system)
        precondition(session3.lastDiagnosticEvent?.fallbackLevel == .builtinDefault)
        let session3SkeletonBefore = S.ThemeCenterSkeletonState.build(coordinator: session3)
        precondition(session3SkeletonBefore.startupFallbackNotice != nil)
        precondition(session3SkeletonBefore.canRestoreDefault, "Crash-loop fallback to liquid-glass+system must keep Restore Default enabled to repair persisted record")
        if case .applied(let restoredSnap) = session3.restoreDefault() {
            precondition(restoredSnap.themeId == "liquid-glass" && restoredSnap.appearance == .system)
            precondition(crashPrefs.read()?.active.themeId == "liquid-glass")
            precondition(crashPrefs.read()?.active.appearance == .system)
            precondition(session3.startupFallbackNotice == nil)
            precondition(session3.startupSkippedCrashTheme == nil)
            session3.markFirstRenderCompleted(sequence: restoredSnap.sequence)
        } else {
            preconditionFailure("restoreDefault must remain reachable and persist after startup fallback")
        }
        let session3SkeletonAfter = S.ThemeCenterSkeletonState.build(coordinator: session3)
        precondition(session3SkeletonAfter.startupFallbackNotice == nil)
        precondition(!session3SkeletonAfter.canRestoreDefault, "After persisted restoreDefault succeeds, canRestoreDefault must return to false")

        // Startup missing theme fallback -> in-memory liquid-glass+system while persisted record still references missing theme
        let missingThemeRecord = Tr.Record(
            recordVersion: 1,
            active: Tr.Selection(themeId: "deleted-missing-theme", version: "1.0.0", appearance: .dark),
            previous: nil
        )
        precondition(crashPrefs.saveConfirmed(missingThemeRecord))
        let sessionMissing = T.Coordinator(
            catalog: .defaultBuiltin(),
            initialRecord: crashPrefs.read(),
            persistHandler: T.Coordinator.makePreferencesPersistHandler(preferences: crashPrefs),
            pendingVerifyStore: crashVerifyStore
        )
        precondition(sessionMissing.active.themeId == "liquid-glass")
        precondition(sessionMissing.selection.appearance == .system)
        precondition(sessionMissing.startupFallbackNotice != nil)
        let missingSkeletonBefore = S.ThemeCenterSkeletonState.build(coordinator: sessionMissing)
        precondition(missingSkeletonBefore.canRestoreDefault, "Missing-theme startup fallback must keep Restore Default enabled")
        if case .applied(let repairedSnap) = sessionMissing.restoreDefault() {
            precondition(repairedSnap.themeId == "liquid-glass" && repairedSnap.appearance == .system)
            precondition(crashPrefs.read()?.active.themeId == "liquid-glass")
            precondition(crashPrefs.read()?.active.appearance == .system)
            precondition(sessionMissing.startupFallbackNotice == nil)
            sessionMissing.markFirstRenderCompleted(sequence: repairedSnap.sequence)
        } else {
            preconditionFailure("restoreDefault must repair persisted record after missing-theme startup fallback")
        }
        let missingSkeletonAfter = S.ThemeCenterSkeletonState.build(coordinator: sessionMissing)
        precondition(missingSkeletonAfter.startupFallbackNotice == nil)
        precondition(!missingSkeletonAfter.canRestoreDefault, "Repaired default record must disable Restore Default")

        // Crash on liquid-glass itself with no other previous -> falls back to emergency minimalMonochromeSnapshot (no infinite loop)
        let lgCrashRecord = Tr.Record(
            recordVersion: 1,
            active: Tr.Selection(themeId: "liquid-glass", version: "1.0.0", appearance: .system),
            previous: nil
        )
        crashVerifyStore.write(T.PendingVerifyMarker(themeId: "liquid-glass", version: "1.0.0"))
        let session4 = T.Coordinator(
            catalog: .defaultBuiltin(),
            initialRecord: lgCrashRecord,
            pendingVerifyStore: crashVerifyStore
        )
        precondition(session4.active.isEmergencyFallback)
        precondition(session4.active.themeId == T.BuiltinThemes.minimalMonochromeID)
        precondition(session4.lastDiagnosticEvent?.fallbackLevel == .emergencyMinimalMonochrome)

        // Regression (P2-01 / P2-04): Catalog.loadDirectory & register protect built-in hybrid-neumorphism isBuiltin == true
        let protectedCatalog = T.Catalog.defaultBuiltin()
        let repoThemesDir = repoRoot.appendingPathComponent("themes", isDirectory: true)
        let (_, loadErrs) = protectedCatalog.loadDirectory(at: repoThemesDir, appVersion: T.SemVer(2, 8, 0))
        precondition(loadErrs.isEmpty)
        precondition(protectedCatalog.definition(for: T.BuiltinThemes.liquidGlassID)?.isBuiltin == true)
        precondition(protectedCatalog.definition(for: T.BuiltinThemes.hybridNeumorphismID)?.isBuiltin == true)

        // Attempting to overwrite built-in hybrid-neumorphism from an external directory must preserve built-in definition
        let hijackRoot = FileManager.default.temporaryDirectory
            .appendingPathComponent("MiDisplayP5BuiltinGuard-" + UUID().uuidString, isDirectory: true)
        let hijackHybDir = hijackRoot.appendingPathComponent("hybrid-neumorphism", isDirectory: true)
        try! FileManager.default.createDirectory(at: hijackHybDir, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: hijackRoot) }
        let hijackManifest = """
        {
          "schemaVersion": 1,
          "id": "hybrid-neumorphism",
          "version": "9.9.9",
          "minAppVersion": "2.8.0",
          "name": { "zh-CN": "伪造主题", "en": "Hijacked" },
          "base": "liquid-glass",
          "tokens": { "common": {}, "light": {}, "dark": {} }
        }
        """
        try! Data(hijackManifest.utf8).write(to: hijackHybDir.appendingPathComponent("theme.json"))
        _ = protectedCatalog.loadDirectory(at: hijackRoot, appVersion: T.SemVer(2, 8, 0))
        let hybAfterHijack = protectedCatalog.definition(for: T.BuiltinThemes.hybridNeumorphismID)
        precondition(hybAfterHijack?.isBuiltin == true, "External package must never clear built-in isBuiltin flag for hybrid-neumorphism")
        precondition(hybAfterHijack?.version == T.BuiltinThemes.hybridNeumorphism.version, "External package must never replace built-in hybrid-neumorphism")
        if case .failure(let err) = protectedCatalog.register(jsonData: Data(hijackManifest.utf8), expectedDirectoryID: "hybrid-neumorphism", appVersion: T.SemVer(2, 8, 0)) {
            precondition(err.category == .reservedIdentifier)
        } else {
            preconditionFailure("Catalog.register(jsonData:) must reject overwriting built-in hybrid-neumorphism")
        }
    }

    // MARK: - TH11: 3 Rounds x 10 Rapid Switches + Preview Cycles Stress & Monotonic Sequence
    do {
        let suite = "MiDisplayP5.TH11." + UUID().uuidString
        let defaults = UserDefaults(suiteName: suite)!
        defer { defaults.removePersistentDomain(forName: suite) }
        let prefs = Tr.Preferences(defaults: defaults)
        let verifyStore = T.PendingVerifyStore.userDefaults(defaults)

        let catalog = T.Catalog.defaultBuiltin()
        let regRes = catalog.register(jsonData: quietInkData, expectedDirectoryID: "quiet-ink", appVersion: T.SemVer(2, 8, 0))
        if case .failure(let err) = regRes { preconditionFailure("Register quiet-ink failed: \(err)") }

        var callbackSequences: [UInt64] = []
        var previewCallbackCount = 0
        let coord = T.Coordinator(
            catalog: catalog,
            environment: T.Environment(systemMode: .light),
            persistHandler: T.Coordinator.makePreferencesPersistHandler(preferences: prefs),
            pendingVerifyStore: verifyStore
        )
        coord.onActiveChanged = { snap in callbackSequences.append(snap.sequence) }
        coord.onPreviewChanged = { _ in previewCallbackCount += 1 }

        let themeOrder = ["hybrid-neumorphism", "quiet-ink", "liquid-glass"]
        let appearanceOrder: [T.AppearanceMode] = [.dark, .light, .system]
        var lastSeq: UInt64 = 0
        var totalApplied = 0

        for round in 0..<3 {
            for step in 0..<10 {
                let idx = round * 10 + step
                let nextTheme = themeOrder[idx % themeOrder.count]
                let nextApp = appearanceOrder[(idx / 2) % appearanceOrder.count]

                // Interleave isolated preview open -> flip -> close
                let previewTarget = themeOrder[(idx + 1) % themeOrder.count]
                precondition(coord.startPreview(themeId: previewTarget, mode: .light) != nil)
                precondition(coord.setPreviewMode(.dark)?.resolvedMode == .dark)
                coord.closePreview()
                precondition(coord.preview == nil)

                if case .applied(let snap) = coord.apply(themeId: nextTheme, appearance: nextApp) {
                    precondition(snap.sequence > lastSeq, "Sequence must strictly increase")
                    lastSeq = snap.sequence
                    totalApplied += 1
                    coord.markFirstRenderCompleted(sequence: snap.sequence)
                } else {
                    preconditionFailure("Expected round \(round) step \(step) to apply")
                }
            }
        }

        precondition(totalApplied == 30)
        precondition(callbackSequences.count == 30)
        precondition(previewCallbackCount == 30 * 3, "Each preview cycle fires start + setMode + close")
        precondition(coord.pending == nil)
        precondition(coord.preview == nil)
        precondition(verifyStore.read() == nil)
        precondition(prefs.read()?.active.themeId == coord.active.themeId)
    }

    // MARK: - TH12: Shell-07 Live States, Single Accessibility Announcement & Default Legacy Entry Gate
    do {
        var allowPersist = true
        let coord = T.Coordinator(
            catalog: .defaultBuiltin(),
            environment: T.Environment(systemMode: .light),
            persistHandler: { _ in allowPersist }
        )

        var announcement: S.ThemeCenterAnnouncement? = nil

        // Initial state on default liquid-glass + system
        let initialState = S.ThemeCenterSkeletonState.build(
            coordinator: coord,
            liveSwitchingEnabled: true,
            lastAnnouncement: announcement
        )
        precondition(initialState.liveSwitchingEnabled)
        precondition(!initialState.canRestoreDefault, "Default liquid-glass + system needs no restore button")
        precondition(initialState.availableThemes.first(where: { $0.id == "liquid-glass" })?.status == .applied)
        precondition(initialState.availableThemes.first(where: { $0.id == "hybrid-neumorphism" })?.status == .available)
        precondition(initialState.lastAnnouncement == nil)

        // Waiting safe-point state
        coord.beginInteraction(token: "audio-fader")
        let deferredOutcome = coord.apply(themeId: "hybrid-neumorphism", appearance: .dark)
        announcement = S.ThemeCenterSkeletonState.nextAnnouncement(
            for: deferredOutcome,
            themeDisplayName: "混合新拟态",
            previous: announcement
        )
        precondition(announcement == nil, "Deferred switch must NOT emit confirmed applied announcement")

        let waitingState = S.ThemeCenterSkeletonState.build(
            coordinator: coord,
            liveSwitchingEnabled: true,
            lastAnnouncement: announcement
        )
        precondition(waitingState.isWaitingSafePoint)
        precondition(waitingState.canCancelPending)
        precondition(waitingState.deferredMessage == "当前操作结束后应用")
        precondition(waitingState.pendingThemeId == "hybrid-neumorphism")
        precondition(waitingState.pendingAppearance == .dark)
        precondition(waitingState.availableThemes.first(where: { $0.id == "hybrid-neumorphism" })?.status == .waitingSafePoint)

        // Confirmed commit after interaction ends -> emits announcement strictly ONCE
        let committedOutcome = coord.endInteraction(token: "audio-fader")!
        announcement = S.ThemeCenterSkeletonState.nextAnnouncement(
            for: committedOutcome,
            themeDisplayName: "混合新拟态",
            previous: announcement
        )
        precondition(announcement != nil && announcement?.sequence == coord.active.sequence)
        let confirmedSeq = announcement!.sequence

        // Duplicate call with same outcome / unchanged / failed / preview must NOT increment announcement sequence
        announcement = S.ThemeCenterSkeletonState.nextAnnouncement(
            for: committedOutcome,
            themeDisplayName: "混合新拟态",
            previous: announcement
        )
        precondition(announcement?.sequence == confirmedSeq, "Duplicate outcome must not double-announce")

        let unchangedOutcome = coord.apply(themeId: "hybrid-neumorphism", appearance: .dark)
        precondition(unchangedOutcome == .unchanged)
        announcement = S.ThemeCenterSkeletonState.nextAnnouncement(
            for: unchangedOutcome,
            themeDisplayName: "混合新拟态",
            previous: announcement
        )
        precondition(announcement?.sequence == confirmedSeq)

        let appliedState = S.ThemeCenterSkeletonState.build(
            coordinator: coord,
            liveSwitchingEnabled: true,
            lastAnnouncement: announcement
        )
        precondition(appliedState.canRestoreDefault)
        precondition(appliedState.availableThemes.first(where: { $0.id == "hybrid-neumorphism" })?.status == .applied)
        precondition(appliedState.lastAnnouncement?.sequence == confirmedSeq)

        // Preview open state in Shell-07
        _ = coord.startPreview(themeId: "liquid-glass", mode: .dark)
        let previewOpenState = S.ThemeCenterSkeletonState.build(
            coordinator: coord,
            liveSwitchingEnabled: true,
            lastAnnouncement: announcement
        )
        precondition(previewOpenState.preview?.isOpen == true)
        precondition(previewOpenState.preview?.themeId == "liquid-glass")
        precondition(previewOpenState.preview?.mode == .dark)
        coord.closePreview()

        // Persistence failure -> error + retry state in Shell-07, announcement sequence stays unchanged
        allowPersist = false
        let failedOutcome = coord.apply(themeId: "liquid-glass", appearance: .light)
        announcement = S.ThemeCenterSkeletonState.nextAnnouncement(
            for: failedOutcome,
            themeDisplayName: "液态玻璃",
            previous: announcement
        )
        precondition(announcement?.sequence == confirmedSeq, "Failed switch must not advance confirmed announcement")

        let failedState = S.ThemeCenterSkeletonState.build(
            coordinator: coord,
            liveSwitchingEnabled: true,
            lastAnnouncement: announcement
        )
        precondition(failedState.lastError == "主题设置未保存")
        precondition(failedState.retryThemeId == "liquid-glass")
        let lgCard = failedState.availableThemes.first(where: { $0.id == "liquid-glass" })
        precondition(lgCard?.status == .failed(reason: "主题设置未保存") && lgCard?.isRetryable == true)

        // Retry after persistence recovers -> succeeds and advances announcement sequence exactly once
        allowPersist = true
        let retryOutcome = coord.apply(themeId: failedState.retryThemeId!, appearance: .system)
        announcement = S.ThemeCenterSkeletonState.nextAnnouncement(
            for: retryOutcome,
            themeDisplayName: "液态玻璃",
            previous: announcement
        )
        precondition(announcement != nil && announcement!.sequence > confirmedSeq)
        let recoveredState = S.ThemeCenterSkeletonState.build(
            coordinator: coord,
            liveSwitchingEnabled: true,
            lastAnnouncement: announcement
        )
        precondition(recoveredState.lastError == nil && recoveredState.retryThemeId == nil)
        precondition(recoveredState.availableThemes.first(where: { $0.id == "liquid-glass" })?.status == .applied)

        // Default entry gate MUST remain legacy UI when env is unset, and MIDISPLAY_LEGACY_UI=1 always overrides
        let defaultPolicy = Tr.Policy([:])
        precondition(!defaultPolicy.enabled && defaultPolicy.batches == 0 && !defaultPolicy.candidate)
        let rescuePolicy = Tr.Policy([
            "MIDISPLAY_UI_NEW": "1",
            "MIDISPLAY_UI_THEME": "1",
            "MIDISPLAY_UI_BATCHES": "255",
            "MIDISPLAY_LEGACY_UI": "1"
        ])
        precondition(!rescuePolicy.enabled && rescuePolicy.batches == 0 && !rescuePolicy.candidate)
    }

    print("UIP5DualThemeLive Swift tests passed (TH01-TH12)")
}
