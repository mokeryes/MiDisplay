import AppKit
import Foundation
import QuartzCore
import SwiftUI

/// P5 Live Theme Runtime — single coordinator owner for the new shell.
///
/// Design invariants:
/// - Reads persisted `MiDisplay.UI.ThemeRecord` strictly read-only at startup (ZERO UserDefaults writes).
/// - Uses `MiDisplay.UI.ThemePendingVerify` for crash-loop guard, clearing it after the first painted frame.
/// - Applies `MIDISPLAY_UI_THEME_ID` / `MIDISPLAY_UI_APPEARANCE` / `MIDISPLAY_UI_THEME=1` strictly in-memory at startup;
///   explicit user actions in Shell-07 take over with full transaction + persistence via `UITransition.Preferences`.
/// - Observes system Light/Dark (`NSApp.effectiveAppearance`) and Accessibility Display options
///   (Reduce Transparency / Increase Contrast / Reduce Motion) and forwards them cleanly to `UITheme.Coordinator`.
@MainActor
final class UIP3ThemeRuntime: ObservableObject {
    private enum FailedAction: Equatable {
        case theme(String)
        case appearance(UITheme.AppearanceMode)
        case restoreDefault
    }

    private final class VerifyWriteGate {
        var allowWrites: Bool = false
    }

    let coordinator: UITheme.Coordinator
    let policy: UITransition.Policy
    let startupRecord: UITransition.Record?

    @Published private(set) var isPreviewOverrideActive: Bool
    @Published private(set) var activeSnapshot: UITheme.ThemeSnapshot
    @Published private(set) var previewSnapshot: UITheme.ThemeSnapshot?
    @Published private(set) var pendingRequest: UITheme.Coordinator.PendingRequest?
    @Published private(set) var lastError: String?
    @Published private(set) var startupFallbackNotice: String?
    @Published private(set) var announcementSequence: UInt64 = 0
    @Published private(set) var announcementText: String?

    private var appearanceObservation: NSKeyValueObservation?
    private var accessibilityObserver: NSObjectProtocol?
    private var lastAnnouncement: UIP3Shell.ThemeCenterAnnouncement?
    private var lastAnnouncedCommitSequence: UInt64 = 0
    private var lastFailedAction: FailedAction?
    private var startupInspectionNotice: String?

    init(
        policy: UITransition.Policy,
        startupRecord: UITransition.Record?,
        initialEnvironment: UITheme.Environment? = nil,
        preferences: UITransition.Preferences = UITransition.Preferences(defaults: .standard),
        pendingVerifyStore: UITheme.PendingVerifyStore = UITheme.PendingVerifyStore.userDefaults(.standard)
    ) {
        self.policy = policy
        self.startupRecord = startupRecord
        let resolvedPreview = UIP3Shell.ThemeCenterSkeletonState.resolvePreviewOverride(policy: policy)
        let hasEnvPreview = (resolvedPreview.themeId != nil || resolvedPreview.appearance != nil)
        self.isPreviewOverrideActive = hasEnvPreview

        // Read-only startup inspection for future-version / corrupted records (ZERO writes on startup).
        switch preferences.inspect() {
        case .futureVersion(let version):
            self.startupInspectionNotice = "检测到更高版本的本地主题记录（v\(version)），已保留原记录并暂用默认主题。"
        case .corrupted:
            self.startupInspectionNotice = "本地主题记录格式无法解析，已保留原记录并暂用默认主题。"
        case .absent, .valid:
            self.startupInspectionNotice = nil
        }

        let env = initialEnvironment ?? Self.detectSystemEnvironment()
        let catalog = Self.makeCatalog(appVersion: env.appVersion)

        // Gate writes to ThemePendingVerify so startup env preview overrides perform ZERO UserDefaults writes.
        let verifyWriteGate = VerifyWriteGate()
        let guardedVerifyStore = UITheme.PendingVerifyStore(
            read: { pendingVerifyStore.read() },
            write: { marker in
                guard verifyWriteGate.allowWrites else { return }
                pendingVerifyStore.write(marker)
            },
            clear: { pendingVerifyStore.clear() }
        )

        // Persist handler starts nil so startup and env preview overrides never write MiDisplay.UI.ThemeRecord.
        let coord = UITheme.Coordinator(
            catalog: catalog,
            environment: env,
            initialRecord: startupRecord,
            persistHandler: nil,
            pendingVerifyStore: guardedVerifyStore
        )

        if let themeId = resolvedPreview.themeId {
            _ = coord.apply(themeId: themeId, appearance: resolvedPreview.appearance)
        } else if let targetAppearance = resolvedPreview.appearance {
            _ = coord.applyAppearance(targetAppearance)
        }

        // Enable real persistence & first-render verification writes only AFTER zero-write startup finishes.
        verifyWriteGate.allowWrites = true
        coord.persistHandler = UITheme.Coordinator.makePreferencesPersistHandler(preferences: preferences)

        self.coordinator = coord
        self.activeSnapshot = coord.active
        self.previewSnapshot = coord.preview
        self.pendingRequest = coord.pending
        self.lastError = coord.lastError
        self.startupFallbackNotice = coord.startupFallbackNotice ?? self.startupInspectionNotice

        coord.onActiveChanged = { [weak self] snapshot in
            guard let self else { return }
            self.syncPublishedStateFromCoordinator()
            self.scheduleFirstRenderVerificationIfNeeded(for: snapshot)
        }
        coord.onPreviewChanged = { [weak self] preview in
            guard let self else { return }
            if self.previewSnapshot != preview {
                self.previewSnapshot = preview
            }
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

    var previewRenderContext: UIThemeRenderContext? {
        guard let previewSnapshot else { return nil }
        return UIThemeRenderContext(
            snapshot: previewSnapshot,
            suppressShadows: false,
            reduceMotion: previewSnapshot.environment.reduceMotion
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
        themeDisplayName(for: activeThemeId)
    }

    func themeDisplayName(for themeId: String) -> String {
        if let meta = UIP3Shell.ThemeCenterSkeletonState.builtinCatalog.first(where: { $0.id == themeId }) {
            return meta.displayName
        }
        if let def = coordinator.catalog.definition(for: themeId) {
            return def.localizedName(preferredLanguages: Locale.preferredLanguages)
        }
        return themeId
    }

    var availableThemes: [UIP3Shell.ThemeCardMeta] {
        skeletonState(moduleVisibility: UIP3Shell.ModuleVisibilityPrefs()).availableThemes
    }

    // MARK: - Live Theme Switching & Persistence

    @discardableResult
    func applyTheme(id: String) -> UITheme.Coordinator.ApplyOutcome {
        clearPreviewOverrideForUserAction()
        let outcome = coordinator.apply(themeId: id)
        handleOutcome(outcome, action: .theme(id))
        return outcome
    }

    @discardableResult
    func applyAppearance(_ appearance: UITheme.AppearanceMode) -> UITheme.Coordinator.ApplyOutcome {
        clearPreviewOverrideForUserAction()
        let outcome = coordinator.applyAppearance(appearance)
        handleOutcome(outcome, action: .appearance(appearance))
        return outcome
    }

    @discardableResult
    func restoreDefault() -> UITheme.Coordinator.ApplyOutcome {
        clearPreviewOverrideForUserAction()
        let outcome = coordinator.restoreDefault()
        handleOutcome(outcome, action: .restoreDefault)
        return outcome
    }

    @discardableResult
    func cancelPending() -> Bool {
        let cancelled = coordinator.cancelPending()
        syncPublishedStateFromCoordinator()
        return cancelled
    }

    @discardableResult
    func retryLastFailed() -> UITheme.Coordinator.ApplyOutcome? {
        if let action = lastFailedAction {
            switch action {
            case .theme(let themeId):
                return applyTheme(id: themeId)
            case .appearance(let appearance):
                return applyAppearance(appearance)
            case .restoreDefault:
                return restoreDefault()
            }
        }
        if let retryThemeId = coordinator.lastFailedThemeId ?? coordinator.startupSkippedCrashTheme?.themeId {
            return applyTheme(id: retryThemeId)
        }
        return nil
    }

    func dismissStartupFallbackNotice() {
        startupInspectionNotice = nil
        coordinator.dismissStartupFallbackNotice()
        syncPublishedStateFromCoordinator()
    }

    // MARK: - Isolated Preview (Zero Persistence)

    @discardableResult
    func startPreview(themeId: String, mode: UITheme.ResolvedMode? = nil) -> UITheme.ThemeSnapshot? {
        let snap = coordinator.startPreview(themeId: themeId, mode: mode)
        syncPublishedStateFromCoordinator()
        return snap
    }

    @discardableResult
    func setPreviewMode(_ mode: UITheme.ResolvedMode) -> UITheme.ThemeSnapshot? {
        let snap = coordinator.setPreviewMode(mode)
        syncPublishedStateFromCoordinator()
        return snap
    }

    func closePreview() {
        coordinator.closePreview()
        syncPublishedStateFromCoordinator()
    }

    @discardableResult
    func applyActivePreview() -> UITheme.Coordinator.ApplyOutcome? {
        guard let previewId = coordinator.preview?.themeId else {
            closePreview()
            return nil
        }
        clearPreviewOverrideForUserAction()
        let outcome = coordinator.applyActivePreview()
        if let outcome {
            handleOutcome(outcome, action: .theme(previewId))
        } else {
            syncPublishedStateFromCoordinator()
        }
        return outcome
    }

    // MARK: - Interaction Safe Points (Reference-Counted + Named Tokens)

    func beginInteraction() {
        coordinator.beginInteraction()
    }

    func beginInteraction(token: String) {
        coordinator.beginInteraction(token: token)
    }

    func endInteraction() {
        let outcome = coordinator.endInteraction()
        if let outcome {
            handleOutcome(outcome, action: nil)
        } else {
            syncPublishedStateFromCoordinator()
        }
    }

    func endInteraction(token: String) {
        let outcome = coordinator.endInteraction(token: token)
        if let outcome {
            handleOutcome(outcome, action: nil)
        } else {
            syncPublishedStateFromCoordinator()
        }
    }

    func clearAllInteractions() {
        let outcome = coordinator.clearAllInteractions()
        if let outcome {
            handleOutcome(outcome, action: nil)
        } else {
            syncPublishedStateFromCoordinator()
        }
    }

    // MARK: - Shell-07 State Projection

    func skeletonState(moduleVisibility: UIP3Shell.ModuleVisibilityPrefs) -> UIP3Shell.ThemeCenterSkeletonState {
        UIP3Shell.ThemeCenterSkeletonState.build(
            coordinator: coordinator,
            isPreviewOverrideActive: isPreviewOverrideActive,
            liveSwitchingEnabled: true,
            moduleVisibility: moduleVisibility,
            lastAnnouncement: lastAnnouncement,
            preferredLanguages: Locale.preferredLanguages
        )
    }

    // MARK: - Outcome Handling, First-Render Guard & TH12 Single Announcement

    private func clearPreviewOverrideForUserAction() {
        if isPreviewOverrideActive {
            isPreviewOverrideActive = false
        }
    }

    private func handleOutcome(
        _ outcome: UITheme.Coordinator.ApplyOutcome,
        action: FailedAction?
    ) {
        syncPublishedStateFromCoordinator()

        switch outcome {
        case .applied(let snapshot):
            lastFailedAction = nil
            startupInspectionNotice = nil
            if startupFallbackNotice != nil {
                startupFallbackNotice = nil
            }
            announceCommittedSnapshotOnce(outcome: outcome, snapshot: snapshot)

        case .persistenceFailed:
            if let action {
                lastFailedAction = action
            }
            let message = coordinator.lastError ?? "主题设置未保存，已恢复原主题"
            postAccessibilityAnnouncement(message)

        case .failed(let error):
            if let action {
                lastFailedAction = action
            }
            let message = coordinator.lastError ?? UITheme.Coordinator.localizedErrorMessage(for: error)
            postAccessibilityAnnouncement(message)

        case .deferred, .unchanged, .stale:
            break
        }
    }

    private func announceCommittedSnapshotOnce(
        outcome: UITheme.Coordinator.ApplyOutcome,
        snapshot: UITheme.ThemeSnapshot
    ) {
        let displayName = themeDisplayName(for: snapshot.themeId)
        guard let next = UIP3Shell.ThemeCenterSkeletonState.nextAnnouncement(
            for: outcome,
            themeDisplayName: displayName,
            previous: lastAnnouncement
        ) else {
            return
        }
        guard next.sequence > lastAnnouncedCommitSequence else {
            return
        }
        lastAnnouncement = next
        lastAnnouncedCommitSequence = next.sequence
        announcementSequence = next.sequence
        postAccessibilityAnnouncement(next.message)
    }

    private func postAccessibilityAnnouncement(_ message: String) {
        announcementText = message
        guard let app = NSApp else { return }
        NSAccessibility.post(
            element: app,
            notification: .announcementRequested,
            userInfo: [
                .announcement: message,
                .priority: NSAccessibilityPriorityLevel.high.rawValue
            ]
        )
    }

    private func scheduleFirstRenderVerificationIfNeeded(for snapshot: UITheme.ThemeSnapshot) {
        guard !snapshot.isEmergencyFallback, snapshot.sequence > 0 else { return }
        let committedSequence = snapshot.sequence
        DispatchQueue.main.async { [weak self] in
            CATransaction.begin()
            CATransaction.setCompletionBlock { [weak self] in
                DispatchQueue.main.async { [weak self] in
                    self?.coordinator.markFirstRenderCompleted(sequence: committedSequence)
                }
            }
            CATransaction.commit()
        }
    }

    private func syncPublishedStateFromCoordinator() {
        if activeSnapshot != coordinator.active {
            activeSnapshot = coordinator.active
        }
        if previewSnapshot != coordinator.preview {
            previewSnapshot = coordinator.preview
        }
        if pendingRequest != coordinator.pending {
            pendingRequest = coordinator.pending
        }
        if lastError != coordinator.lastError {
            lastError = coordinator.lastError
        }
        let nextNotice = coordinator.startupFallbackNotice ?? startupInspectionNotice
        if startupFallbackNotice != nextNotice {
            startupFallbackNotice = nextNotice
        }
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
        syncPublishedStateFromCoordinator()
    }

    static func resolvedAppVersion() -> UITheme.SemVer {
        let fallback = UITheme.SemVer(2, 8, 0)
        guard let raw = Bundle.main.infoDictionary?["CFBundleShortVersionString"] as? String else {
            return fallback
        }
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else { return fallback }
        if let strict = UITheme.SemVer(strict: trimmed) {
            return strict
        }
        let parts = trimmed.split(separator: ".", omittingEmptySubsequences: false)
        if parts.count == 2, let padded = UITheme.SemVer(strict: "\(parts[0]).\(parts[1]).0") {
            return padded
        }
        return fallback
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
            appVersion: resolvedAppVersion()
        )
    }

    private static func makeCatalog(
        appVersion: UITheme.SemVer,
        env: [String: String] = ProcessInfo.processInfo.environment
    ) -> UITheme.Catalog {
        let catalog = UITheme.Catalog.defaultBuiltin()
        var candidateDirs: [URL] = []
        if let bundleThemes = Bundle.main.resourceURL?.appendingPathComponent("themes", isDirectory: true) {
            candidateDirs.append(bundleThemes)
        }

        let devDirRaw = env["MIDISPLAY_THEME_DEV_DIR"]?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
        let previewP2Raw = env["MIDISPLAY_PREVIEW_UI_P2"]?.trimmingCharacters(in: .whitespacesAndNewlines).lowercased() ?? ""
        let allowCwdFallback = (previewP2Raw == "1" || previewP2Raw == "true") || !devDirRaw.isEmpty

        if !devDirRaw.isEmpty && devDirRaw != "1" && devDirRaw.lowercased() != "true" {
            candidateDirs.append(URL(fileURLWithPath: devDirRaw, isDirectory: true))
        }
        if allowCwdFallback {
            let cwdThemes = URL(fileURLWithPath: FileManager.default.currentDirectoryPath, isDirectory: true)
                .appendingPathComponent("themes", isDirectory: true)
            candidateDirs.append(cwdThemes)
        }

        for dir in candidateDirs where FileManager.default.fileExists(atPath: dir.path) {
            _ = catalog.loadDirectory(at: dir, appVersion: appVersion)
            break
        }
        return catalog
    }
}
