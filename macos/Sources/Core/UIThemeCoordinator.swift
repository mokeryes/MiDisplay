import Foundation

extension UITheme {

    // MARK: - Theme Catalog

    final class Catalog {
        private var entries: [String: ThemeDefinition] = [:]

        init(definitions: [ThemeDefinition] = []) {
            for def in definitions {
                entries[def.id] = def
            }
        }

        static func defaultBuiltin() -> Catalog {
            Catalog(definitions: [
                BuiltinThemes.liquidGlass,
                BuiltinThemes.hybridNeumorphism,
            ])
        }

        static func empty() -> Catalog {
            Catalog(definitions: [])
        }

        func definition(for id: String) -> ThemeDefinition? {
            entries[id]
        }

        var allDefinitions: [ThemeDefinition] {
            entries.values.sorted { lhs, rhs in
                if lhs.id == BuiltinThemes.liquidGlassID { return true }
                if rhs.id == BuiltinThemes.liquidGlassID { return false }
                return lhs.id < rhs.id
            }
        }

        @discardableResult
        func register(definition: ThemeDefinition) -> Bool {
            if definition.id == BuiltinThemes.liquidGlassID && !definition.isBuiltin {
                return false
            }
            entries[definition.id] = definition
            return true
        }

        @discardableResult
        func register(
            jsonData: Data,
            expectedDirectoryID: String? = nil,
            appVersion: SemVer? = nil
        ) -> Result<ThemeDefinition, ValidationError> {
            let result = Validator.validate(
                data: jsonData,
                expectedDirectoryID: expectedDirectoryID,
                allowBuiltinID: false,
                appVersion: appVersion
            )
            if case .success(let def) = result {
                entries[def.id] = def
            }
            return result
        }

        /// Loads all valid theme subdirectories `<root>/<id>/theme.json` without overwriting built-in `liquid-glass`.
        /// Duplicate or malformed theme directories are isolated and returned as errors.
        @discardableResult
        func loadDirectory(
            at directoryURL: URL,
            appVersion: SemVer? = nil
        ) -> (loaded: [ThemeDefinition], errors: [(String, ValidationError)]) {
            let fm = FileManager.default
            guard let children = try? fm.contentsOfDirectory(
                at: directoryURL,
                includingPropertiesForKeys: [.isDirectoryKey],
                options: [.skipsHiddenFiles]
            ) else {
                return ([], [])
            }

            var loaded: [ThemeDefinition] = []
            var errors: [(String, ValidationError)] = []

            for child in children.sorted(by: { $0.lastPathComponent < $1.lastPathComponent }) {
                var isDir: ObjCBool = false
                guard fm.fileExists(atPath: child.path, isDirectory: &isDir), isDir.boolValue else {
                    continue
                }
                let dirID = child.lastPathComponent
                let manifestURL = child.appendingPathComponent("theme.json")
                guard fm.fileExists(atPath: manifestURL.path) else { continue }
                guard let data = try? Data(contentsOf: manifestURL) else {
                    errors.append((dirID, ValidationError(
                        path: "",
                        category: .invalidEncoding,
                        message: "Unable to read theme.json for '\(dirID)'"
                    )))
                    continue
                }
                let isBundledReference = (dirID == BuiltinThemes.liquidGlassID)
                switch Validator.validate(
                    data: data,
                    expectedDirectoryID: dirID,
                    allowBuiltinID: isBundledReference,
                    appVersion: appVersion
                ) {
                case .success(let def):
                    if !isBundledReference {
                        entries[def.id] = def
                    }
                    loaded.append(def)
                case .failure(let err):
                    errors.append((dirID, err))
                }
            }
            return (loaded, errors)
        }
    }

    // MARK: - Single-Committer Theme Coordinator

    final class Coordinator {
        enum PendingPhase: String, Equatable {
            case preparing
            case waitingSafePoint
            case committing
        }

        struct PendingRequest: Equatable {
            let sequence: UInt64
            let selection: UITransition.Selection
            let candidateSnapshot: ThemeSnapshot
            var phase: PendingPhase
        }

        enum ApplyOutcome: Equatable {
            case applied(ThemeSnapshot)
            case deferred(sequence: UInt64)
            case unchanged
            case stale
            case failed(ValidationError)
            case persistenceFailed(rolledBackTo: ThemeSnapshot)
        }

        let catalog: Catalog
        private(set) var environment: Environment
        private(set) var selection: UITransition.Selection
        private(set) var active: ThemeSnapshot
        private(set) var pending: PendingRequest?
        private(set) var lastCommitted: UITransition.Record?
        private(set) var preview: ThemeSnapshot?
        private(set) var previewSequence: UInt64 = 0
        private(set) var lastError: ValidationError?
        private(set) var statusMessage: String?
        private(set) var isInteractionActive: Bool = false

        var persistHandler: ((UITransition.Record) -> Bool)?
        var onActiveChanged: ((ThemeSnapshot) -> Void)?
        var onPreviewChanged: ((ThemeSnapshot?) -> Void)?

        private var nextSequence: UInt64 = 0
        private var activeDefinition: ThemeDefinition?
        private var pendingDefinition: ThemeDefinition?
        private var previewDefinition: ThemeDefinition?
        private var previewMode: ResolvedMode?

        static func makePreferencesPersistHandler(
            preferences: UITransition.Preferences
        ) -> (UITransition.Record) -> Bool {
            { record in preferences.saveConfirmed(record) }
        }

        init(
            catalog: Catalog = .defaultBuiltin(),
            environment: Environment = Environment(),
            initialRecord: UITransition.Record? = nil,
            persistHandler: ((UITransition.Record) -> Bool)? = nil
        ) {
            self.catalog = catalog
            self.environment = environment
            self.persistHandler = persistHandler

            // Startup resolution never writes preferences.
            if let record = initialRecord {
                self.lastCommitted = record
                if let activeDef = catalog.definition(for: record.active.themeId),
                   activeDef.minAppVersion <= environment.appVersion {
                    let appearance = AppearanceMode(transitionAppearance: record.active.appearance)
                    self.selection = record.active
                    self.activeDefinition = activeDef
                    self.active = Resolver.resolve(
                        definition: activeDef,
                        appearance: appearance,
                        environment: environment,
                        sequence: 0
                    )
                    return
                }
                if let prev = record.previous,
                   let prevDef = catalog.definition(for: prev.themeId),
                   prevDef.minAppVersion <= environment.appVersion {
                    let appearance = AppearanceMode(transitionAppearance: prev.appearance)
                    self.selection = prev
                    self.activeDefinition = prevDef
                    self.active = Resolver.resolve(
                        definition: prevDef,
                        appearance: appearance,
                        environment: environment,
                        sequence: 0
                    )
                    self.statusMessage = "已回退至上次可用主题"
                    return
                }
                self.statusMessage = "原主题不可用，已回退至默认主题"
            }

            let defaultSelection = UITransition.Selection(
                themeId: BuiltinThemes.liquidGlassID,
                version: BuiltinThemes.liquidGlass.version.description,
                appearance: .system
            )
            self.selection = defaultSelection
            if let defaultDef = catalog.definition(for: BuiltinThemes.liquidGlassID) {
                self.activeDefinition = defaultDef
                self.active = Resolver.resolve(
                    definition: defaultDef,
                    appearance: .system,
                    environment: environment,
                    sequence: 0
                )
            } else {
                self.activeDefinition = nil
                self.active = BuiltinThemes.minimalMonochromeSnapshot(
                    environment: environment,
                    sequence: 0
                )
            }
        }

        // MARK: - Apply / Two-Phase Request

        @discardableResult
        func apply(themeId: String, appearance: AppearanceMode? = nil) -> ApplyOutcome {
            switch lookupDefinition(themeId: themeId) {
            case .failure(let err):
                recordFailure(err)
                return .failed(err)
            case .success(let def):
                let targetAppearance = appearance ?? AppearanceMode(transitionAppearance: selection.appearance)
                return submitDefinition(def, appearance: targetAppearance, autoCommit: true)
            }
        }

        @discardableResult
        func apply(
            candidateJSON data: Data,
            expectedDirectoryID: String? = nil,
            appearance: AppearanceMode? = nil
        ) -> ApplyOutcome {
            switch Validator.validate(
                data: data,
                expectedDirectoryID: expectedDirectoryID,
                allowBuiltinID: false,
                appVersion: environment.appVersion
            ) {
            case .failure(let err):
                recordFailure(err)
                return .failed(err)
            case .success(let def):
                let targetAppearance = appearance ?? AppearanceMode(transitionAppearance: selection.appearance)
                return submitDefinition(def, appearance: targetAppearance, autoCommit: true)
            }
        }

        @discardableResult
        func applyAppearance(_ appearance: AppearanceMode) -> ApplyOutcome {
            if let def = activeDefinition {
                return submitDefinition(def, appearance: appearance, autoCommit: true)
            }
            return apply(themeId: selection.themeId, appearance: appearance)
        }

        /// Begins an asynchronous preparation request, returning its monotonic sequence number.
        /// A newer request supersedes older pending requests; older sequences are ignored by `completeRequest`.
        func beginRequest(
            themeId: String,
            appearance: AppearanceMode? = nil
        ) -> Result<UInt64, ValidationError> {
            switch lookupDefinition(themeId: themeId) {
            case .failure(let err):
                recordFailure(err)
                return .failure(err)
            case .success(let def):
                let targetAppearance = appearance ?? AppearanceMode(transitionAppearance: selection.appearance)
                let seq = enqueuePending(def, appearance: targetAppearance, phase: .preparing)
                return .success(seq)
            }
        }

        func beginRequest(
            candidateJSON data: Data,
            expectedDirectoryID: String? = nil,
            appearance: AppearanceMode? = nil
        ) -> Result<UInt64, ValidationError> {
            switch Validator.validate(
                data: data,
                expectedDirectoryID: expectedDirectoryID,
                allowBuiltinID: false,
                appVersion: environment.appVersion
            ) {
            case .failure(let err):
                recordFailure(err)
                return .failure(err)
            case .success(let def):
                let targetAppearance = appearance ?? AppearanceMode(transitionAppearance: selection.appearance)
                let seq = enqueuePending(def, appearance: targetAppearance, phase: .preparing)
                return .success(seq)
            }
        }

        @discardableResult
        func completeRequest(sequence: UInt64) -> ApplyOutcome {
            guard var req = pending, req.sequence == sequence else {
                return .stale
            }
            if isInteractionActive {
                req.phase = .waitingSafePoint
                pending = req
                statusMessage = "当前操作结束后应用"
                return .deferred(sequence: sequence)
            }
            return commitPending(expectedSequence: sequence)
        }

        // MARK: - Interaction Safe Point

        func beginInteraction() {
            isInteractionActive = true
        }

        @discardableResult
        func endInteraction() -> ApplyOutcome? {
            isInteractionActive = false
            guard let req = pending, req.phase == .waitingSafePoint else {
                return nil
            }
            return commitPending(expectedSequence: req.sequence)
        }

        @discardableResult
        func cancelPending() -> Bool {
            guard pending != nil else { return false }
            pending = nil
            pendingDefinition = nil
            statusMessage = nil
            return true
        }

        // MARK: - Restore Default & Environment Sync

        /// Resets only themeId -> liquid-glass and appearance -> system.
        /// Never mutates environment accessibility flags or unrelated preferences.
        @discardableResult
        func restoreDefault() -> ApplyOutcome {
            if let def = catalog.definition(for: BuiltinThemes.liquidGlassID) {
                return submitDefinition(def, appearance: .system, autoCommit: true)
            }
            nextSequence += 1
            let emergency = BuiltinThemes.minimalMonochromeSnapshot(
                environment: environment,
                sequence: nextSequence
            )
            let defaultSel = UITransition.Selection(
                themeId: BuiltinThemes.liquidGlassID,
                version: BuiltinThemes.liquidGlass.version.description,
                appearance: .system
            )
            let previousRecord = lastCommitted
            let previousActive = active
            let previousDef = activeDefinition
            let previousSelection = selection
            let record = UITransition.Record(
                recordVersion: 1,
                active: defaultSel,
                previous: previousRecord?.active ?? (previousSelection.valid ? previousSelection : nil)
            )
            if let persist = persistHandler, !persist(record) {
                active = previousActive
                activeDefinition = previousDef
                selection = previousSelection
                lastCommitted = previousRecord
                statusMessage = "主题设置未保存"
                return .persistenceFailed(rolledBackTo: active)
            }
            active = emergency
            activeDefinition = nil
            selection = defaultSel
            lastCommitted = record
            pending = nil
            pendingDefinition = nil
            lastError = nil
            statusMessage = nil
            onActiveChanged?(active)
            return .applied(active)
        }

        /// Re-resolves active (and active preview, if open) for a new environment without persisting preferences.
        func updateEnvironment(_ newEnvironment: Environment) {
            self.environment = newEnvironment
            let currentAppearance = AppearanceMode(transitionAppearance: selection.appearance)
            if let def = activeDefinition {
                active = Resolver.resolve(
                    definition: def,
                    appearance: currentAppearance,
                    environment: newEnvironment,
                    sequence: active.sequence
                )
            } else {
                active = BuiltinThemes.minimalMonochromeSnapshot(
                    environment: newEnvironment,
                    sequence: active.sequence
                )
            }
            onActiveChanged?(active)

            if let prevDef = previewDefinition {
                let mode = previewMode ?? active.resolvedMode
                let previewAppearance: AppearanceMode = (mode == .light) ? .light : .dark
                preview = Resolver.resolve(
                    definition: prevDef,
                    appearance: previewAppearance,
                    environment: newEnvironment,
                    sequence: previewSequence
                )
                onPreviewChanged?(preview)
            }
        }

        // MARK: - Isolated Preview (Zero Persistence)

        @discardableResult
        func startPreview(themeId: String, mode: ResolvedMode? = nil) -> ThemeSnapshot? {
            guard let def = catalog.definition(for: themeId),
                  def.minAppVersion <= environment.appVersion else {
                return nil
            }
            return startPreview(definition: def, mode: mode)
        }

        @discardableResult
        func startPreview(definition: ThemeDefinition, mode: ResolvedMode? = nil) -> ThemeSnapshot {
            previewSequence += 1
            let targetMode = mode ?? active.resolvedMode
            let previewAppearance: AppearanceMode = (targetMode == .light) ? .light : .dark
            let snapshot = Resolver.resolve(
                definition: definition,
                appearance: previewAppearance,
                environment: environment,
                sequence: previewSequence
            )
            previewDefinition = definition
            previewMode = targetMode
            preview = snapshot
            onPreviewChanged?(snapshot)
            return snapshot
        }

        @discardableResult
        func setPreviewMode(_ mode: ResolvedMode) -> ThemeSnapshot? {
            guard let def = previewDefinition else { return nil }
            previewSequence += 1
            previewMode = mode
            let previewAppearance: AppearanceMode = (mode == .light) ? .light : .dark
            let snapshot = Resolver.resolve(
                definition: def,
                appearance: previewAppearance,
                environment: environment,
                sequence: previewSequence
            )
            preview = snapshot
            onPreviewChanged?(snapshot)
            return snapshot
        }

        func closePreview() {
            guard preview != nil || previewDefinition != nil else { return }
            preview = nil
            previewDefinition = nil
            previewMode = nil
            onPreviewChanged?(nil)
        }

        /// Applies the currently previewed theme while preserving the user's current appearance mode.
        @discardableResult
        func applyActivePreview() -> ApplyOutcome? {
            guard let def = previewDefinition else { return nil }
            let preservedAppearance = AppearanceMode(transitionAppearance: selection.appearance)
            return submitDefinition(def, appearance: preservedAppearance, autoCommit: true)
        }

        // MARK: - Internal Helpers

        private func lookupDefinition(themeId: String) -> Result<ThemeDefinition, ValidationError> {
            guard let def = catalog.definition(for: themeId) else {
                return .failure(ValidationError(
                    path: "id",
                    category: .invalidIdentifier,
                    message: "Theme '\(themeId)' is not registered in catalog"
                ))
            }
            if def.minAppVersion > environment.appVersion {
                return .failure(ValidationError(
                    path: "minAppVersion",
                    category: .incompatibleAppVersion,
                    message: "Theme '\(themeId)' requires app version \(def.minAppVersion), current is \(environment.appVersion)"
                ))
            }
            return .success(def)
        }

        private func recordFailure(_ error: ValidationError) {
            lastError = error
            statusMessage = error.message
        }

        private func enqueuePending(
            _ def: ThemeDefinition,
            appearance: AppearanceMode,
            phase: PendingPhase
        ) -> UInt64 {
            nextSequence += 1
            let seq = nextSequence
            let candidate = Resolver.resolve(
                definition: def,
                appearance: appearance,
                environment: environment,
                sequence: seq
            )
            let targetSelection = UITransition.Selection(
                themeId: def.id,
                version: def.version.description,
                appearance: appearance.transitionAppearance
            )
            pendingDefinition = def
            pending = PendingRequest(
                sequence: seq,
                selection: targetSelection,
                candidateSnapshot: candidate,
                phase: phase
            )
            return seq
        }

        private func submitDefinition(
            _ def: ThemeDefinition,
            appearance: AppearanceMode,
            autoCommit: Bool
        ) -> ApplyOutcome {
            if pending == nil,
               !active.isEmergencyFallback,
               active.themeId == def.id,
               active.version == def.version,
               active.appearance == appearance {
                lastError = nil
                return .unchanged
            }

            let initialPhase: PendingPhase = isInteractionActive ? .waitingSafePoint : .preparing
            let seq = enqueuePending(def, appearance: appearance, phase: initialPhase)

            if isInteractionActive {
                statusMessage = "当前操作结束后应用"
                return .deferred(sequence: seq)
            }
            if autoCommit {
                return commitPending(expectedSequence: seq)
            }
            return .deferred(sequence: seq)
        }

        private func commitPending(expectedSequence: UInt64) -> ApplyOutcome {
            guard var req = pending,
                  req.sequence == expectedSequence,
                  let def = pendingDefinition else {
                return .stale
            }

            req.phase = .committing
            pending = req

            // Re-resolve against latest environment in case system/a11y flags changed while waiting.
            let targetAppearance = AppearanceMode(transitionAppearance: req.selection.appearance)
            let freshSnapshot = Resolver.resolve(
                definition: def,
                appearance: targetAppearance,
                environment: environment,
                sequence: req.sequence
            )

            let previousActive = active
            let previousDef = activeDefinition
            let previousSelection = selection
            let previousRecord = lastCommitted

            let prevForRecord: UITransition.Selection?
            if let existingActive = previousRecord?.active, existingActive.valid {
                prevForRecord = existingActive
            } else if previousSelection.valid {
                prevForRecord = previousSelection
            } else {
                prevForRecord = nil
            }

            let newRecord = UITransition.Record(
                recordVersion: 1,
                active: req.selection,
                previous: prevForRecord
            )

            if let persist = persistHandler {
                let saved = persist(newRecord)
                if !saved {
                    // Roll back cleanly to previously active snapshot and preserve lastCommitted.
                    if previousActive.themeId.isEmpty {
                        nextSequence += 1
                        active = BuiltinThemes.minimalMonochromeSnapshot(
                            environment: environment,
                            sequence: nextSequence
                        )
                        activeDefinition = nil
                    } else {
                        active = previousActive
                        activeDefinition = previousDef
                    }
                    selection = previousSelection
                    lastCommitted = previousRecord
                    pending = nil
                    pendingDefinition = nil
                    statusMessage = "主题设置未保存"
                    return .persistenceFailed(rolledBackTo: active)
                }
            }

            active = freshSnapshot
            activeDefinition = def
            selection = req.selection
            lastCommitted = newRecord
            pending = nil
            pendingDefinition = nil
            lastError = nil
            statusMessage = nil
            onActiveChanged?(active)
            return .applied(active)
        }
    }

    // MARK: - Pure Logic Base Control State Machines (Base-02 / Base-04 / Base-06)

    /// Pure state machine for Base-04 Toggle.
    /// Programmatic sync (`syncConfirmedValue`) never fires `onUserRequest`.
    final class BaseToggleController {
        private(set) var confirmedValue: Bool
        var isEnabled: Bool
        var isPending: Bool
        var onUserRequest: ((Bool) -> Void)?

        init(confirmedValue: Bool = false, isEnabled: Bool = true, isPending: Bool = false) {
            self.confirmedValue = confirmedValue
            self.isEnabled = isEnabled
            self.isPending = isPending
        }

        func syncConfirmedValue(_ newValue: Bool, clearPending: Bool = true) {
            confirmedValue = newValue
            if clearPending {
                isPending = false
            }
        }

        @discardableResult
        func handleUserToggle() -> Bool {
            guard isEnabled && !isPending else { return false }
            let desired = !confirmedValue
            onUserRequest?(desired)
            return true
        }

        @discardableResult
        func handleUserRequest(targetValue: Bool) -> Bool {
            guard isEnabled && !isPending else { return false }
            onUserRequest?(targetValue)
            return true
        }
    }

    /// Pure state machine for Base-06 Numeric Range Control.
    /// Strictly distinguishes `.unsupported`, `.unknown`, and `.value(0.0)`.
    final class BaseRangeController {
        enum Reading: Equatable {
            case unsupported
            case unknown
            case value(Double)
        }

        enum CommitReason: String, Equatable {
            case pointerUp
            case keyboard
            case captureLost
            case cancelled
        }

        let minValue: Double
        let maxValue: Double
        let step: Double
        private(set) var reading: Reading
        var isEnabled: Bool
        private(set) var isDragging: Bool = false
        private(set) var draftValue: Double? = nil

        var onBegin: ((Double) -> Void)?
        var onPreview: ((Double) -> Void)?
        var onCommit: ((Double, CommitReason) -> Void)?
        var onCancel: (() -> Void)?

        init(
            minValue: Double = 0.0,
            maxValue: Double = 100.0,
            step: Double = 1.0,
            reading: Reading = .unknown,
            isEnabled: Bool = true
        ) {
            self.minValue = minValue
            self.maxValue = max(minValue, maxValue)
            self.step = max(0.0, step)
            self.reading = reading
            self.isEnabled = isEnabled
        }

        var isInteractive: Bool {
            guard isEnabled else { return false }
            if case .value = reading { return true }
            return false
        }

        var displayValue: Double? {
            if isDragging, let draft = draftValue { return draft }
            if case .value(let v) = reading { return v }
            return nil
        }

        func syncReading(_ newReading: Reading) {
            reading = newReading
            if case .value = newReading {
                return
            }
            if isDragging {
                isDragging = false
                draftValue = nil
                onCancel?()
            }
        }

        @discardableResult
        func begin(at initialValue: Double? = nil) -> Bool {
            guard isInteractive, !isDragging else { return false }
            guard case .value(let current) = reading else { return false }
            let start = clampAndSnap(initialValue ?? current)
            isDragging = true
            draftValue = start
            onBegin?(start)
            return true
        }

        @discardableResult
        func preview(_ rawValue: Double) -> Bool {
            guard isDragging && isInteractive else { return false }
            let next = clampAndSnap(rawValue)
            draftValue = next
            onPreview?(next)
            return true
        }

        @discardableResult
        func commit(reason: CommitReason) -> Bool {
            guard isDragging, let finalVal = draftValue else { return false }
            isDragging = false
            draftValue = nil
            if reason == .cancelled {
                onCancel?()
            } else {
                onCommit?(finalVal, reason)
            }
            return true
        }

        @discardableResult
        func keyboardStep(deltaSteps: Int) -> Bool {
            guard isInteractive, deltaSteps != 0 else { return false }
            guard case .value(let current) = reading else { return false }
            let base = isDragging ? (draftValue ?? current) : current
            let effectiveStep = step > 0 ? step : 1.0
            let next = clampAndSnap(base + Double(deltaSteps) * effectiveStep)
            if isDragging {
                draftValue = next
            }
            onCommit?(next, .keyboard)
            return true
        }

        private func clampAndSnap(_ raw: Double) -> Double {
            let clamped = min(max(raw, minValue), maxValue)
            guard step > 0 else { return clamped }
            let steps = ((clamped - minValue) / step).rounded()
            let snapped = minValue + steps * step
            return min(max(snapped, minValue), maxValue)
        }
    }

    /// Pure state machine for Base-02 Action Button.
    /// Fires action once only on valid release inside bounds while enabled and not busy.
    final class BaseButtonController {
        var isEnabled: Bool
        var isBusy: Bool
        private(set) var isPressed: Bool = false
        var onAction: (() -> Void)?

        init(isEnabled: Bool = true, isBusy: Bool = false) {
            self.isEnabled = isEnabled
            self.isBusy = isBusy
        }

        func pointerDown() {
            guard isEnabled && !isBusy else { return }
            isPressed = true
        }

        @discardableResult
        func pointerUp(inside: Bool) -> Bool {
            guard isPressed else { return false }
            isPressed = false
            guard inside && isEnabled && !isBusy else { return false }
            onAction?()
            return true
        }

        func cancelPress() {
            isPressed = false
        }

        @discardableResult
        func activateViaKeyboard() -> Bool {
            guard isEnabled && !isBusy else { return false }
            onAction?()
            return true
        }
    }
}
