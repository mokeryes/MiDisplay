import AppKit
import Foundation
import SwiftUI

/// P3 Theme Runtime — single read-only coordinator owner for the new shell.
///
/// Design invariants:
/// - Reads persisted `MiDisplay.UI.ThemeRecord` strictly read-only at startup (ZERO UserDefaults writes).
/// - Applies `MIDISPLAY_UI_THEME_ID` / `MIDISPLAY_UI_APPEARANCE` strictly in-memory (`persistHandler: nil`).
/// - Observes system Light/Dark (`NSApp.effectiveAppearance`) and Accessibility Display options
///   (Reduce Transparency / Increase Contrast / Reduce Motion) and forwards them cleanly to `UITheme.Coordinator`.
@MainActor
final class UIP3ThemeRuntime: ObservableObject {
    let coordinator: UITheme.Coordinator
    let policy: UITransition.Policy
    let startupRecord: UITransition.Record?
    let isPreviewOverrideActive: Bool

    @Published private(set) var activeSnapshot: UITheme.ThemeSnapshot

    private var appearanceObservation: NSKeyValueObservation?
    private var accessibilityObserver: NSObjectProtocol?

    init(
        policy: UITransition.Policy,
        startupRecord: UITransition.Record?,
        initialEnvironment: UITheme.Environment? = nil
    ) {
        self.policy = policy
        self.startupRecord = startupRecord
        self.isPreviewOverrideActive = (policy.previewOverride != nil)

        let env = initialEnvironment ?? Self.detectSystemEnvironment()
        let catalog = Self.makeCatalog(appVersion: env.appVersion)

        // Persist handler stays nil in P3: startup is strictly read-only and preview overrides are in-memory only.
        let coord = UITheme.Coordinator(
            catalog: catalog,
            environment: env,
            initialRecord: startupRecord,
            persistHandler: nil
        )

        if let preview = policy.previewOverride {
            let targetAppearance = preview.appearance.map { UITheme.AppearanceMode(transitionAppearance: $0) }
            if let themeId = preview.themeId {
                _ = coord.apply(themeId: themeId, appearance: targetAppearance)
            } else if let targetAppearance {
                _ = coord.applyAppearance(targetAppearance)
            }
        }

        self.coordinator = coord
        self.activeSnapshot = coord.active

        coord.onActiveChanged = { [weak self] snapshot in
            guard let self else { return }
            self.activeSnapshot = snapshot
        }

        installSystemObservers()
    }

    deinit {
        appearanceObservation?.invalidate()
        appearanceObservation = nil
        if let accessibilityObserver {
            NSWorkspace.shared.notificationCenter.removeObserver(accessibilityObserver)
        }
    }

    // MARK: - Public Accessors

    var renderContext: UIThemeRenderContext {
        UIThemeRenderContext(
            snapshot: activeSnapshot,
            suppressShadows: false,
            reduceMotion: activeSnapshot.environment.reduceMotion
        )
    }

    var activeThemeId: String {
        activeSnapshot.themeId
    }

    var activeAppearance: UITheme.AppearanceMode {
        UITheme.AppearanceMode(transitionAppearance: coordinator.selection.appearance)
    }

    var resolvedMode: UITheme.ResolvedMode {
        activeSnapshot.resolvedMode
    }

    var activeThemeDisplayName: String {
        if let meta = availableThemes.first(where: { $0.id == activeThemeId }) {
            return meta.displayName
        }
        if let def = coordinator.catalog.definition(for: activeThemeId) {
            return def.localizedName(preferredLanguages: Locale.preferredLanguages)
        }
        return activeThemeId
    }

    var availableThemes: [UIP3Shell.ThemeCardMeta] {
        var metas: [UIP3Shell.ThemeCardMeta] = []
        let knownSubtitles: [String: String] = Dictionary(
            uniqueKeysWithValues: UIP3Shell.ThemeCenterSkeletonState.builtinCatalog.map { ($0.id, $0.subtitle) }
        )
        let knownNames: [String: String] = Dictionary(
            uniqueKeysWithValues: UIP3Shell.ThemeCenterSkeletonState.builtinCatalog.map { ($0.id, $0.displayName) }
        )
        for def in coordinator.catalog.allDefinitions {
            let name = knownNames[def.id] ?? def.localizedName(preferredLanguages: Locale.preferredLanguages)
            let subtitle = knownSubtitles[def.id] ?? "版本 \(def.version.description)"
            metas.append(
                UIP3Shell.ThemeCardMeta(
                    id: def.id,
                    displayName: name,
                    subtitle: subtitle,
                    isBuiltin: def.isBuiltin
                )
            )
        }
        return metas.isEmpty ? UIP3Shell.ThemeCenterSkeletonState.builtinCatalog : metas
    }

    func beginInteraction() {
        coordinator.beginInteraction()
    }

    func endInteraction() {
        _ = coordinator.endInteraction()
    }

    func skeletonState(moduleVisibility: UIP3Shell.ModuleVisibilityPrefs) -> UIP3Shell.ThemeCenterSkeletonState {
        UIP3Shell.ThemeCenterSkeletonState(
            activeThemeId: activeThemeId,
            activeAppearance: activeAppearance,
            resolvedMode: resolvedMode,
            isPreviewOverrideActive: isPreviewOverrideActive,
            liveSwitchingEnabled: false,
            availableThemes: availableThemes,
            moduleVisibility: moduleVisibility
        )
    }

    // MARK: - System Environment Observation

    private func installSystemObservers() {
        if let app = NSApp {
            appearanceObservation = app.observe(\.effectiveAppearance, options: [.new]) { [weak self] _, _ in
                Task { @MainActor [weak self] in
                    self?.syncSystemEnvironment()
                }
            }
        }

        accessibilityObserver = NSWorkspace.shared.notificationCenter.addObserver(
            forName: NSWorkspace.accessibilityDisplayOptionsDidChangeNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            Task { @MainActor [weak self] in
                self?.syncSystemEnvironment()
            }
        }
    }

    func syncSystemEnvironment() {
        let next = Self.detectSystemEnvironment()
        guard next != coordinator.environment else { return }
        coordinator.updateEnvironment(next)
    }

    static func detectSystemEnvironment() -> UITheme.Environment {
        let isDark: Bool
        if let best = NSApp?.effectiveAppearance.bestMatch(from: [.darkAqua, .aqua]) {
            isDark = (best == .darkAqua)
        } else {
            isDark = false
        }
        let ws = NSWorkspace.shared
        return UITheme.Environment(
            systemMode: isDark ? .dark : .light,
            highContrast: ws.accessibilityDisplayShouldIncreaseContrast,
            reduceTransparency: ws.accessibilityDisplayShouldReduceTransparency,
            reduceMotion: ws.accessibilityDisplayShouldReduceMotion,
            supportsGlass: true,
            fontScale: 1.0,
            appVersion: UITheme.SemVer(2, 8, 0)
        )
    }

    private static func makeCatalog(appVersion: UITheme.SemVer) -> UITheme.Catalog {
        let catalog = UITheme.Catalog.defaultBuiltin()
        var candidateDirs: [URL] = []
        if let bundleThemes = Bundle.main.resourceURL?.appendingPathComponent("themes", isDirectory: true) {
            candidateDirs.append(bundleThemes)
        }
        let cwdThemes = URL(fileURLWithPath: FileManager.default.currentDirectoryPath, isDirectory: true)
            .appendingPathComponent("themes", isDirectory: true)
        candidateDirs.append(cwdThemes)

        for dir in candidateDirs where FileManager.default.fileExists(atPath: dir.path) {
            _ = catalog.loadDirectory(at: dir, appVersion: appVersion)
            break
        }
        return catalog
    }
}
