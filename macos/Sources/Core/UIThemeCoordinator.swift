import Foundation

extension UITheme {

    typealias Mode = ResolvedMode
    typealias Appearance = AppearanceMode

    // MARK: - First-Render Crash-Loop Guard (THEME.md §9 / TH10)

    struct PendingVerifyMarker: Codable, Equatable {
        let themeId: String
        let version: String
    }

    /// Dedicated storage for the first-render verification marker (`MiDisplay.UI.ThemePendingVerify`).
    /// Strictly isolated from `MiDisplay.UI.ThemeRecord`.
    struct PendingVerifyStore {
        static let defaultsKey = "MiDisplay.UI.ThemePendingVerify"

        private let reader: () -> PendingVerifyMarker?
        private let writer: (PendingVerifyMarker) -> Void
        private let clearer: () -> Void

        init(
            read: @escaping () -> PendingVerifyMarker?,
            write: @escaping (PendingVerifyMarker) -> Void,
            clear: @escaping () -> Void
        ) {
            self.reader = read
            self.writer = write
            self.clearer = clear
        }

        func read() -> PendingVerifyMarker? { reader() }
        func write(_ marker: PendingVerifyMarker) { writer(marker) }
        func clear() { clearer() }

        static func userDefaults(_ defaults: UserDefaults = .standard) -> PendingVerifyStore {
            PendingVerifyStore(
                read: {
                    guard let data = defaults.data(forKey: defaultsKey),
                          data.count <= 1024,
                          let marker = try? JSONDecoder().decode(PendingVerifyMarker.self, from: data),
                          !marker.themeId.isEmpty,
                          !marker.version.isEmpty else {
                        return nil
                    }
                    return marker
                },
                write: { marker in
                    guard !marker.themeId.isEmpty,
                          !marker.version.isEmpty,
                          let data = try? JSONEncoder().encode(marker),
                          data.count <= 1024 else {
                        return
                    }
                    defaults.set(data, forKey: defaultsKey)
                },
                clear: {
                    defaults.removeObject(forKey: defaultsKey)
                }
            )
        }
    }

    // MARK: - Sanitized Diagnostic Event (THEME.md §9)

    enum DiagnosticStage: String, Equatable, Codable {
        case startup
        case validate
        case prepare
        case safePoint
        case commit
        case persist
        case rollback
        case fallback
        case environment
    }

    enum FallbackLevel: String, Equatable, Codable {
        case none
        case previous
        case builtinDefault
        case emergencyMinimalMonochrome
    }

    /// Sanitized theme diagnostic payload.
    /// Never contains file contents, absolute user paths, pairing keys, clipboard content, or raw config text.
    struct DiagnosticEvent: Equatable, Codable {
        let stage: DiagnosticStage
        let themeId: String
        let schemaVersion: Int?
        let themeVersion: String?
        let platform: String
        let fieldPath: String
        let errorCategory: String
        let sequence: UInt64
        let fallbackLevel: FallbackLevel

        init(
            stage: DiagnosticStage,
            themeId: String,
            schemaVersion: Int? = nil,
            themeVersion: String? = nil,
            platform: String = "macos",
            fieldPath: String = "",
            errorCategory: String,
            sequence: UInt64 = 0,
            fallbackLevel: FallbackLevel = .none
        ) {
            self.stage = stage
            self.themeId = themeId
            self.schemaVersion = schemaVersion
            self.themeVersion = themeVersion
            self.platform = platform
            self.fieldPath = fieldPath
            self.errorCategory = errorCategory
            self.sequence = sequence
            self.fallbackLevel = fallbackLevel
        }
    }

    // MARK: - Preview PNG Asset Validation (Local Preview Fallback Only — TH04)

    enum PreviewAssetStatus: Equatable {
        case validPNG(width: Int, height: Int, byteCount: Int)
        case fallbackToBuiltinSchematic(reason: String)
    }

    enum PreviewAssetValidator {
        static let maxBytes = 2 * 1024 * 1024 // 2 MiB
        static let maxDimension = 2048
        private static let pngSignature: [UInt8] = [0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A]

        /// Validates decoded preview PNG bytes without rejecting the parent theme package.
        static func validatePNGData(_ data: Data) -> PreviewAssetStatus {
            guard !data.isEmpty else {
                return .fallbackToBuiltinSchematic(reason: "预览图像为空")
            }
            guard data.count <= maxBytes else {
                return .fallbackToBuiltinSchematic(reason: "预览图像超过 2 MiB 限制")
            }
            let bytes = [UInt8](data)
            guard bytes.count >= 33, Array(bytes[0..<8]) == pngSignature else {
                return .fallbackToBuiltinSchematic(reason: "预览图像不是有效的 PNG 文件")
            }
            let ihdrLen = (UInt32(bytes[8]) << 24)
                | (UInt32(bytes[9]) << 16)
                | (UInt32(bytes[10]) << 8)
                | UInt32(bytes[11])
            let ihdrType = Array(bytes[12..<16])
            guard ihdrLen == 13, ihdrType == [0x49, 0x48, 0x44, 0x52] else { // "IHDR"
                return .fallbackToBuiltinSchematic(reason: "预览 PNG 头部损坏")
            }
            let width = Int((UInt32(bytes[16]) << 24)
                | (UInt32(bytes[17]) << 16)
                | (UInt32(bytes[18]) << 8)
                | UInt32(bytes[19]))
            let height = Int((UInt32(bytes[20]) << 24)
                | (UInt32(bytes[21]) << 16)
                | (UInt32(bytes[22]) << 8)
                | UInt32(bytes[23]))
            guard width >= 1, width <= maxDimension, height >= 1, height <= maxDimension else {
                return .fallbackToBuiltinSchematic(reason: "预览 PNG 尺寸超出 2048x2048 限制")
            }
            return .validPNG(width: width, height: height, byteCount: data.count)
        }

        /// Validates a preview file inside a theme package directory; missing/corrupted/escaping files degrade only the preview.
        static func validatePreviewFile(relativePath: String?, in packageDirectory: URL) -> PreviewAssetStatus {
            guard let relativePath, !relativePath.isEmpty else {
                return .fallbackToBuiltinSchematic(reason: "未声明预览图，使用内置示意图")
            }
            guard relativePath == Validator.previewLightRelativePath
                    || relativePath == Validator.previewDarkRelativePath else {
                return .fallbackToBuiltinSchematic(reason: "预览路径不在允许白名单内")
            }
            let resolvedRoot = packageDirectory.resolvingSymlinksInPath().standardizedFileURL
            let candidateURL = packageDirectory
                .appendingPathComponent(relativePath)
                .resolvingSymlinksInPath()
                .standardizedFileURL
            let rootPrefix = resolvedRoot.path.hasSuffix("/") ? resolvedRoot.path : resolvedRoot.path + "/"
            guard candidateURL.path.hasPrefix(rootPrefix) else {
                return .fallbackToBuiltinSchematic(reason: "预览路径越界，使用内置示意图")
            }
            guard let data = try? Data(contentsOf: candidateURL) else {
                return .fallbackToBuiltinSchematic(reason: "预览文件不可读，使用内置示意图")
            }
            return validatePNGData(data)
        }
    }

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
            if (definition.id == BuiltinThemes.liquidGlassID
                || definition.id == BuiltinThemes.hybridNeumorphismID)
                && !definition.isBuiltin {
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
                if def.id == BuiltinThemes.hybridNeumorphismID && entries[def.id]?.isBuiltin == true {
                    return .failure(ValidationError(
                        path: "id",
                        category: .reservedIdentifier,
                        message: "Theme cannot override built-in '\(def.id)'"
                    ))
                }
                entries[def.id] = def
            }
            return result
        }

        /// Loads all valid theme subdirectories `<root>/<id>/theme.json` without overwriting built-in
        /// `liquid-glass` or `hybrid-neumorphism` definitions.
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
                let isLiquidGlassReference = (dirID == BuiltinThemes.liquidGlassID)
                let isProtectedBuiltin = (dirID == BuiltinThemes.liquidGlassID
                    || dirID == BuiltinThemes.hybridNeumorphismID)
                switch Validator.validate(
                    data: data,
                    expectedDirectoryID: dirID,
                    allowBuiltinID: isLiquidGlassReference,
                    appVersion: appVersion
                ) {
                case .success(let def):
                    if !isProtectedBuiltin {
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
        var lastCommittedRecord: UITransition.Record? { lastCommitted }
        private(set) var preview: ThemeSnapshot?
        private(set) var previewSequence: UInt64 = 0
        private(set) var lastValidationError: ValidationError?
        private(set) var lastError: String?
        private(set) var lastFailedThemeId: String?
        private(set) var statusMessage: String?
        private(set) var startupSkippedCrashTheme: (themeId: String, version: String)?
        private(set) var startupFallbackNotice: String?
        private(set) var lastDiagnosticEvent: DiagnosticEvent?

        private var activeInteractionTokens: Set<String> = []
        private var anonymousInteractionCount: Int = 0
        private var deferredEnvironment: Environment?

        var isInteractionActive: Bool { !activeInteractionTokens.isEmpty || anonymousInteractionCount > 0 }
        var activeInteractionCount: Int { activeInteractionTokens.count + anonymousInteractionCount }
        var hasDeferredEnvironment: Bool { deferredEnvironment != nil }

        var persistHandler: ((UITransition.Record) -> Bool)?
        var onActiveChanged: ((ThemeSnapshot) -> Void)?
        var onPreviewChanged: ((ThemeSnapshot?) -> Void)?
        var onDiagnosticEvent: ((DiagnosticEvent) -> Void)?

        private let pendingVerifyStore: PendingVerifyStore?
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

        static func localizedErrorMessage(for error: ValidationError) -> String {
            let suffix = error.path.isEmpty ? "" : "（\(error.path)）"
            switch error.category {
            case .sizeLimitExceeded:
                return "主题配置文件超过大小限制"
            case .nestingLimitExceeded:
                return "主题配置嵌套层数超过限制"
            case .invalidEncoding:
                return "主题配置编码无效"
            case .syntaxError:
                return "主题配置语法无效\(suffix)"
            case .duplicateKey:
                return "主题配置存在重复字段\(suffix)"
            case .unknownKey:
                return "主题配置包含未识别字段\(suffix)"
            case .nullValue:
                return "主题配置不允许空值\(suffix)"
            case .missingField:
                return "主题配置缺少必填字段\(suffix)"
            case .invalidType:
                return "主题配置字段类型错误\(suffix)"
            case .unsupportedSchemaVersion:
                return "主题格式版本不受支持"
            case .invalidIdentifier:
                return "主题标识无效或未注册"
            case .reservedIdentifier:
                return "主题不能覆盖内置默认标识"
            case .directoryMismatch:
                return "主题标识与目录名不一致"
            case .invalidVersion:
                return "主题版本号格式无效\(suffix)"
            case .incompatibleAppVersion:
                return "当前 MiDisplay 版本不满足该主题最低版本要求"
            case .invalidLocale:
                return "主题本地化名称无效\(suffix)"
            case .disallowedMarkup:
                return "主题名称禁止包含标记语言\(suffix)"
            case .invalidBase:
                return "仅支持基于默认主题的增量包"
            case .invalidTokenValue:
                return "主题变量取值无效\(suffix)"
            case .outOfRange:
                return "主题变量超出允许范围\(suffix)"
            case .bannedColor:
                return "主题包含规范禁用的颜色\(suffix)"
            case .unknownStyleGroup:
                return "主题引用了未知样式组\(suffix)"
            case .unknownComponent:
                return "主题引用了未知组件\(suffix)"
            case .emptyOverride:
                return "主题覆盖对象不能为空\(suffix)"
            case .disallowedSlot:
                return "主题越权覆盖了未开放的组件部位\(suffix)"
            case .unknownControlState:
                return "主题引用了未知控件状态\(suffix)"
            case .disallowedStateSlot:
                return "状态覆盖禁止修改几何或非颜色部位\(suffix)"
            case .invalidTokenReference:
                return "主题部位引用了不兼容的变量类型\(suffix)"
            case .invalidPreviewPath:
                return "主题预览路径不合法\(suffix)"
            }
        }

        init(
            catalog: Catalog = .defaultBuiltin(),
            environment: Environment = Environment(),
            initialRecord: UITransition.Record? = nil,
            persistHandler: ((UITransition.Record) -> Bool)? = nil,
            pendingVerifyStore: PendingVerifyStore? = nil
        ) {
            self.catalog = catalog
            self.environment = environment
            self.persistHandler = persistHandler
            self.pendingVerifyStore = pendingVerifyStore

            let pendingMarker = pendingVerifyStore?.read()

            // Startup resolution never writes MiDisplay.UI.ThemeRecord.
            if let record = initialRecord {
                self.lastCommitted = record

                let matchesCrashMarker = (pendingMarker != nil
                    && pendingMarker?.themeId == record.active.themeId
                    && pendingMarker?.version == record.active.version)

                if matchesCrashMarker {
                    pendingVerifyStore?.clear()
                    self.startupSkippedCrashTheme = (themeId: record.active.themeId, version: record.active.version)

                    // Fallback ladder: previous (distinct from crashed active) -> builtin liquid-glass (unless crashed) -> minimalMonochromeSnapshot
                    if let prev = record.previous,
                       !(prev.themeId == record.active.themeId && prev.version == record.active.version),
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
                        let notice = "上次主题首次绘制异常中断，已自动回退至上次可用主题，可手动重试"
                        self.startupFallbackNotice = notice
                        self.statusMessage = notice
                        self.lastDiagnosticEvent = DiagnosticEvent(
                            stage: .startup,
                            themeId: record.active.themeId,
                            schemaVersion: 1,
                            themeVersion: record.active.version,
                            fieldPath: "",
                            errorCategory: "crashLoopSkipped",
                            sequence: 0,
                            fallbackLevel: .previous
                        )
                        return
                    }

                    let defaultSelection = UITransition.Selection(
                        themeId: BuiltinThemes.liquidGlassID,
                        version: BuiltinThemes.liquidGlass.version.description,
                        appearance: .system
                    )
                    let defaultCrashed = (record.active.themeId == BuiltinThemes.liquidGlassID
                        && record.active.version == BuiltinThemes.liquidGlass.version.description)

                    if !defaultCrashed, let defaultDef = catalog.definition(for: BuiltinThemes.liquidGlassID) {
                        self.selection = defaultSelection
                        self.activeDefinition = defaultDef
                        self.active = Resolver.resolve(
                            definition: defaultDef,
                            appearance: .system,
                            environment: environment,
                            sequence: 0
                        )
                        let notice = "上次主题首次绘制异常中断，已自动回退至默认主题，可手动重试"
                        self.startupFallbackNotice = notice
                        self.statusMessage = notice
                        self.lastDiagnosticEvent = DiagnosticEvent(
                            stage: .startup,
                            themeId: record.active.themeId,
                            schemaVersion: 1,
                            themeVersion: record.active.version,
                            fieldPath: "",
                            errorCategory: "crashLoopSkipped",
                            sequence: 0,
                            fallbackLevel: .builtinDefault
                        )
                        return
                    } else {
                        self.selection = defaultSelection
                        self.activeDefinition = nil
                        self.active = BuiltinThemes.minimalMonochromeSnapshot(
                            environment: environment,
                            sequence: 0
                        )
                        let notice = "上次主题首次绘制异常中断，已切换至安全保底样式，可手动重试"
                        self.startupFallbackNotice = notice
                        self.statusMessage = notice
                        self.lastDiagnosticEvent = DiagnosticEvent(
                            stage: .startup,
                            themeId: record.active.themeId,
                            schemaVersion: 1,
                            themeVersion: record.active.version,
                            fieldPath: "",
                            errorCategory: "crashLoopSkipped",
                            sequence: 0,
                            fallbackLevel: .emergencyMinimalMonochrome
                        )
                        return
                    }
                }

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
                    let notice = "已回退至上次可用主题"
                    self.startupFallbackNotice = notice
                    self.statusMessage = notice
                    self.lastDiagnosticEvent = DiagnosticEvent(
                        stage: .startup,
                        themeId: record.active.themeId,
                        schemaVersion: 1,
                        themeVersion: record.active.version,
                        fieldPath: "id",
                        errorCategory: "startupThemeUnavailable",
                        sequence: 0,
                        fallbackLevel: .previous
                    )
                    return
                }
                let notice = "原主题不可用，已回退至默认主题"
                self.startupFallbackNotice = notice
                self.statusMessage = notice
                let fallbackLevel: FallbackLevel = catalog.definition(for: BuiltinThemes.liquidGlassID) != nil
                    ? .builtinDefault
                    : .emergencyMinimalMonochrome
                self.lastDiagnosticEvent = DiagnosticEvent(
                    stage: .startup,
                    themeId: record.active.themeId,
                    schemaVersion: 1,
                    themeVersion: record.active.version,
                    fieldPath: "id",
                    errorCategory: "startupThemeUnavailable",
                    sequence: 0,
                    fallbackLevel: fallbackLevel
                )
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
                if self.lastDiagnosticEvent == nil {
                    self.lastDiagnosticEvent = DiagnosticEvent(
                        stage: .startup,
                        themeId: BuiltinThemes.liquidGlassID,
                        schemaVersion: 1,
                        themeVersion: BuiltinThemes.liquidGlass.version.description,
                        fieldPath: "",
                        errorCategory: "defaultResourceUnavailable",
                        sequence: 0,
                        fallbackLevel: .emergencyMinimalMonochrome
                    )
                }
            }
        }

        // MARK: - First-Render Verification & Notice Lifecycle

        /// Clears the first-render crash-loop guard once the committed sequence has painted successfully.
        /// Ignores stale sequences to prevent an older render from clearing a newer theme's guard.
        func markFirstRenderCompleted(sequence: UInt64) {
            guard sequence == active.sequence else { return }
            pendingVerifyStore?.clear()
        }

        func dismissStartupFallbackNotice() {
            startupFallbackNotice = nil
        }

        // MARK: - Apply / Two-Phase Request

        @discardableResult
        func apply(themeId: String, appearance: AppearanceMode? = nil) -> ApplyOutcome {
            switch lookupDefinition(themeId: themeId) {
            case .failure(let err):
                recordFailure(err, themeId: themeId, stage: .validate)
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
                recordFailure(err, themeId: expectedDirectoryID ?? "", stage: .validate)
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
                recordFailure(err, themeId: themeId, stage: .prepare)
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
                recordFailure(err, themeId: expectedDirectoryID ?? "", stage: .prepare)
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

        // MARK: - Interaction Safe Point (Reference-Counted + Named Tokens)

        func beginInteraction() {
            anonymousInteractionCount += 1
        }

        func beginInteraction(token: String) {
            if token.isEmpty {
                anonymousInteractionCount += 1
            } else {
                activeInteractionTokens.insert(token)
            }
        }

        @discardableResult
        func endInteraction() -> ApplyOutcome? {
            anonymousInteractionCount = max(0, anonymousInteractionCount - 1)
            guard !isInteractionActive else { return nil }
            return flushAfterSafePoint()
        }

        @discardableResult
        func endInteraction(token: String) -> ApplyOutcome? {
            if token.isEmpty {
                anonymousInteractionCount = max(0, anonymousInteractionCount - 1)
            } else {
                activeInteractionTokens.remove(token)
            }
            guard !isInteractionActive else { return nil }
            return flushAfterSafePoint()
        }

        @discardableResult
        func clearAllInteractions() -> ApplyOutcome? {
            activeInteractionTokens.removeAll()
            anonymousInteractionCount = 0
            return flushAfterSafePoint()
        }

        @discardableResult
        func cancelPending() -> Bool {
            guard pending != nil else { return false }
            pending = nil
            pendingDefinition = nil
            if statusMessage == "当前操作结束后应用" {
                statusMessage = nil
            }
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
                lastError = "主题设置未保存"
                lastFailedThemeId = defaultSel.themeId
                statusMessage = "主题设置未保存"
                emitDiagnostic(DiagnosticEvent(
                    stage: .persist,
                    themeId: defaultSel.themeId,
                    schemaVersion: 1,
                    themeVersion: defaultSel.version,
                    fieldPath: "",
                    errorCategory: "persistenceFailed",
                    sequence: nextSequence,
                    fallbackLevel: .previous
                ))
                return .persistenceFailed(rolledBackTo: active)
            }
            pendingVerifyStore?.clear()
            active = emergency
            activeDefinition = nil
            selection = defaultSel
            lastCommitted = record
            pending = nil
            pendingDefinition = nil
            lastValidationError = nil
            lastError = nil
            lastFailedThemeId = nil
            statusMessage = nil
            startupFallbackNotice = nil
            startupSkippedCrashTheme = nil
            onActiveChanged?(active)
            return .applied(active)
        }

        /// Re-resolves active (and active preview, if open) for a new environment without persisting preferences.
        /// Defers re-resolution until the last active interaction completes when `isInteractionActive == true`.
        func updateEnvironment(_ newEnvironment: Environment) {
            if isInteractionActive {
                deferredEnvironment = newEnvironment
                return
            }
            deferredEnvironment = nil
            applyEnvironmentNow(newEnvironment)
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

        /// Closes the isolated preview with zero persistence and without disturbing any in-flight pending switch.
        func closePreview() {
            guard preview != nil || previewDefinition != nil else { return }
            preview = nil
            previewDefinition = nil
            previewMode = nil
            onPreviewChanged?(nil)
        }

        /// Applies the currently previewed theme while preserving the user's current appearance mode, then closes preview.
        @discardableResult
        func applyActivePreview() -> ApplyOutcome? {
            guard let def = previewDefinition else { return nil }
            let preservedAppearance = AppearanceMode(transitionAppearance: selection.appearance)
            let outcome = submitDefinition(def, appearance: preservedAppearance, autoCommit: true)
            closePreview()
            return outcome
        }

        // MARK: - Internal Helpers

        private func flushAfterSafePoint() -> ApplyOutcome? {
            guard !isInteractionActive else { return nil }
            let pendingDeferredEnv = deferredEnvironment
            deferredEnvironment = nil

            if let req = pending, req.phase == .waitingSafePoint {
                if let deferredEnv = pendingDeferredEnv {
                    self.environment = deferredEnv
                    refreshPreviewForCurrentEnvironment()
                }
                let outcome = commitPending(expectedSequence: req.sequence)
                if case .persistenceFailed = outcome, pendingDeferredEnv != nil {
                    reResolveActiveForCurrentEnvironment(notify: true)
                    return .persistenceFailed(rolledBackTo: active)
                }
                return outcome
            }

            if let deferredEnv = pendingDeferredEnv {
                applyEnvironmentNow(deferredEnv)
            }
            return nil
        }

        private func applyEnvironmentNow(_ newEnvironment: Environment) {
            self.environment = newEnvironment
            reResolveActiveForCurrentEnvironment(notify: true)
            refreshPreviewForCurrentEnvironment()
        }

        private func reResolveActiveForCurrentEnvironment(notify: Bool) {
            let currentAppearance = AppearanceMode(transitionAppearance: selection.appearance)
            if let def = activeDefinition {
                active = Resolver.resolve(
                    definition: def,
                    appearance: currentAppearance,
                    environment: environment,
                    sequence: active.sequence
                )
            } else {
                active = BuiltinThemes.minimalMonochromeSnapshot(
                    environment: environment,
                    sequence: active.sequence
                )
            }
            if notify {
                onActiveChanged?(active)
            }
        }

        private func refreshPreviewForCurrentEnvironment() {
            guard let prevDef = previewDefinition else { return }
            let mode = previewMode ?? active.resolvedMode
            let previewAppearance: AppearanceMode = (mode == .light) ? .light : .dark
            preview = Resolver.resolve(
                definition: prevDef,
                appearance: previewAppearance,
                environment: environment,
                sequence: previewSequence
            )
            onPreviewChanged?(preview)
        }

        private func emitDiagnostic(_ event: DiagnosticEvent) {
            lastDiagnosticEvent = event
            onDiagnosticEvent?(event)
        }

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

        private func recordFailure(
            _ error: ValidationError,
            themeId: String,
            stage: DiagnosticStage
        ) {
            let localized = Self.localizedErrorMessage(for: error)
            lastValidationError = error
            lastError = localized
            lastFailedThemeId = themeId.isEmpty ? nil : themeId
            statusMessage = localized
            emitDiagnostic(DiagnosticEvent(
                stage: stage,
                themeId: themeId,
                schemaVersion: nil,
                themeVersion: nil,
                fieldPath: error.path,
                errorCategory: error.category.rawValue,
                sequence: active.sequence,
                fallbackLevel: .none
            ))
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
            let persistedMatches: Bool
            if persistHandler == nil {
                persistedMatches = true
            } else if let committed = lastCommitted {
                persistedMatches = (committed.active.themeId == def.id
                    && committed.active.version == def.version.description
                    && committed.active.appearance == appearance.transitionAppearance)
            } else {
                persistedMatches = true
            }

            if pending == nil,
               !active.isEmergencyFallback,
               persistedMatches,
               startupFallbackNotice == nil,
               startupSkippedCrashTheme == nil,
               active.themeId == def.id,
               active.version == def.version,
               active.appearance == appearance {
                lastValidationError = nil
                lastError = nil
                lastFailedThemeId = nil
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
                    let rolledBackToEmergency: Bool
                    if previousActive.themeId.isEmpty {
                        nextSequence += 1
                        active = BuiltinThemes.minimalMonochromeSnapshot(
                            environment: environment,
                            sequence: nextSequence
                        )
                        activeDefinition = nil
                        rolledBackToEmergency = true
                    } else {
                        active = previousActive
                        activeDefinition = previousDef
                        rolledBackToEmergency = false
                    }
                    selection = previousSelection
                    lastCommitted = previousRecord
                    pending = nil
                    pendingDefinition = nil
                    lastError = "主题设置未保存"
                    lastFailedThemeId = req.selection.themeId
                    statusMessage = "主题设置未保存"
                    emitDiagnostic(DiagnosticEvent(
                        stage: .persist,
                        themeId: req.selection.themeId,
                        schemaVersion: 1,
                        themeVersion: req.selection.version,
                        fieldPath: "",
                        errorCategory: "persistenceFailed",
                        sequence: req.sequence,
                        fallbackLevel: rolledBackToEmergency ? .emergencyMinimalMonochrome : .previous
                    ))
                    return .persistenceFailed(rolledBackTo: active)
                }
            }

            // Write first-render crash-loop verification marker before publishing non-emergency snapshot.
            if !freshSnapshot.isEmergencyFallback {
                pendingVerifyStore?.write(PendingVerifyMarker(
                    themeId: freshSnapshot.themeId,
                    version: freshSnapshot.version.description
                ))
            }

            active = freshSnapshot
            activeDefinition = def
            selection = req.selection
            lastCommitted = newRecord
            pending = nil
            pendingDefinition = nil
            lastValidationError = nil
            lastError = nil
            lastFailedThemeId = nil
            statusMessage = nil
            startupFallbackNotice = nil
            startupSkippedCrashTheme = nil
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
