import CoreGraphics
import Foundation

// Pure-Foundation / CoreGraphics state machines and projections for UI P4a:
// M1 Display Control (D01-D27) and M2 Layout / Calibration (L01-L09).
// Zero SwiftUI or AppKit imports so ./test.sh compiles cleanly.
enum UIP4DisplayLayout {
    struct ValidationError: Equatable, Error, CustomStringConvertible, Sendable {
        let message: String
        var description: String { message }
    }

    // MARK: - 1. M1 Display Projection & Adjustment (D01-D06, D13-D15, D23-D24)

    enum DisplayChannelKind: String, Equatable, CaseIterable, Sendable {
        case smart
        case externalDdc
        case softwareGamma
        case alphaOverlay
        case builtin
        case virtual
        case offline

        var isReadOnlyBindingTarget: Bool {
            switch self {
            case .builtin, .virtual, .offline:
                return true
            case .smart, .externalDdc, .softwareGamma, .alphaOverlay:
                return false
            }
        }
    }

    struct DisplayIdentityItem: Identifiable, Equatable, Sendable {
        let id: String
        let displayName: String
        let subtitle: String
        let kind: DisplayChannelKind
        let isPrimary: Bool
        let isOnline: Bool
        let isSleeping: Bool
        let isReadOnly: Bool
        let activeTransportLabel: String?
        let latencyText: String?
        let offlineReason: UIP3Shell.OfflineReason?

        static func smartId(_ uuid: UUID) -> String { "smart:\(uuid.uuidString)" }
        static func externalId(_ key: String) -> String { "external:\(key)" }
        static func builtinId(_ id: String) -> String { "builtin:\(id)" }
        static func virtualId(_ id: String) -> String { "virtual:\(id)" }
        static func offlineId(_ uuid: UUID) -> String { "offline:\(uuid.uuidString)" }

        var isSmart: Bool { kind == .smart }

        var canAdjustBrightness: Bool {
            isOnline && !isSleeping && !isReadOnly && kind != .offline && kind != .virtual
        }
    }

    enum BrightnessReading: Equatable, Sendable {
        case value(Int)
        case unknown
        case sleeping
        case offline
    }

    struct DisplayAdjustmentState: Equatable, Sendable {
        struct BrightnessState: Equatable, Sendable {
            let minimumWritableValue: Int
            let maximumValue: Int
            let reading: BrightnessReading
            let canWrite: Bool

            static func make(
                id: String,
                kind: DisplayChannelKind,
                online: Bool,
                sleeping: Bool,
                isReadOnly: Bool,
                rawValue: Int?,
                hasKnownReading: Bool,
                allowBlindWrite: Bool = false
            ) -> BrightnessState {
                let isBuiltin = kind == .builtin || id.hasPrefix("builtin:")
                let minWritable = isBuiltin ? 0 : 1

                guard online, kind != .offline else {
                    return BrightnessState(
                        minimumWritableValue: minWritable,
                        maximumValue: 100,
                        reading: .offline,
                        canWrite: false
                    )
                }
                if sleeping {
                    // D20 contract: sleeping blocks brightness writes.
                    return BrightnessState(
                        minimumWritableValue: minWritable,
                        maximumValue: 100,
                        reading: .sleeping,
                        canWrite: false
                    )
                }

                let reading: BrightnessReading
                if !hasKnownReading || rawValue == nil {
                    reading = .unknown
                } else if let value = rawValue {
                    if !isBuiltin && value == 0 {
                        // D03 contract: unknown 0 reading on non-builtin stays .unknown.
                        reading = .unknown
                    } else if (minWritable...100).contains(value) {
                        reading = .value(value)
                    } else {
                        reading = .unknown
                    }
                } else {
                    reading = .unknown
                }

                let writableKind = !isReadOnly && kind != .virtual
                let writableReading = (reading != .unknown) || allowBlindWrite
                return BrightnessState(
                    minimumWritableValue: minWritable,
                    maximumValue: 100,
                    reading: reading,
                    canWrite: writableKind && writableReading
                )
            }

            /// Strictly validates a write target against `canWrite` and `[minimumWritableValue, maximumValue]`.
            func validatedWriteValue(_ target: Int) -> Int? {
                guard canWrite, (minimumWritableValue...maximumValue).contains(target) else {
                    return nil
                }
                return target
            }

            func clampedWriteValue(_ target: Double) -> Int? {
                guard canWrite, target.isFinite else { return nil }
                let rounded = Int(target.rounded())
                return min(max(rounded, minimumWritableValue), maximumValue)
            }
        }

        struct ContrastState: Equatable, Sendable {
            let ownerDisplayId: String
            let supported: Bool
            let value: Double?
            let minValue: Double
            let maxValue: Double

            static func make(
                ownerDisplayId: String,
                supported: Bool,
                value: Double?,
                minValue: Double = 0,
                maxValue: Double = 100
            ) -> ContrastState {
                let sanitizedValue: Double?
                if supported, let value, value.isFinite {
                    sanitizedValue = min(max(value, minValue), maxValue)
                } else {
                    sanitizedValue = nil
                }
                return ContrastState(
                    ownerDisplayId: ownerDisplayId,
                    supported: supported,
                    value: sanitizedValue,
                    minValue: minValue,
                    maxValue: maxValue
                )
            }

            /// Switching displays never carries over the previous display's contrast value.
            func switched(
                to nextDisplayId: String,
                supported: Bool,
                nextValue: Double?,
                minValue: Double = 0,
                maxValue: Double = 100
            ) -> ContrastState {
                ContrastState.make(
                    ownerDisplayId: nextDisplayId,
                    supported: supported,
                    value: nextValue,
                    minValue: minValue,
                    maxValue: maxValue
                )
            }
        }

        struct MonitorVolumeState: Equatable, Sendable {
            let supported: Bool
            let isAudioMixerVisible: Bool
            let value: Double
            let maxValue: Double
            let isMuted: Bool

            /// D05 mutual exclusion: monitor volume appears in Quick Panel strictly when supported and mixer is hidden.
            var isVisibleInQuickPanel: Bool {
                supported && !isAudioMixerVisible
            }

            init(
                supported: Bool,
                isAudioMixerVisible: Bool,
                value: Double = 0,
                maxValue: Double = 100,
                isMuted: Bool = false
            ) {
                self.supported = supported
                self.isAudioMixerVisible = isAudioMixerVisible
                let safeMax = maxValue.isFinite && maxValue > 0 ? maxValue : 100
                let safeVal = value.isFinite ? min(max(value, 0), safeMax) : 0
                self.value = safeVal
                self.maxValue = safeMax
                self.isMuted = isMuted
            }
        }

        struct PictureAndDimmingState: Equatable, Sendable {
            let supported: Bool
            let isOnline: Bool
            let isHdr: Bool
            let pictureMode: String?
            let localDimming: String?

            var canAdjust: Bool {
                supported && isOnline
            }

            /// D06 contract: picture mode and local dimming are available on smart displays only.
            static func make(
                kind: DisplayChannelKind,
                isOnline: Bool,
                isHdr: Bool,
                pictureMode: String?,
                localDimming: String?
            ) -> PictureAndDimmingState {
                let isSmart = (kind == .smart)
                return PictureAndDimmingState(
                    supported: isSmart,
                    isOnline: isOnline,
                    isHdr: isSmart && isHdr,
                    pictureMode: isSmart ? pictureMode : nil,
                    localDimming: isSmart ? localDimming : nil
                )
            }
        }

        let displayId: String
        let brightness: BrightnessState
        let contrast: ContrastState
        let volume: MonitorVolumeState
        let picture: PictureAndDimmingState

        /// Produces the adjustment state for `next`, guaranteeing contrast never leaks from a different display.
        static func switchingDisplay(from previous: DisplayAdjustmentState, to next: DisplayAdjustmentState) -> DisplayAdjustmentState {
            _ = previous
            let validContrastOwner = (next.contrast.ownerDisplayId == next.displayId)
            let sanitizedContrast = validContrastOwner
                ? DisplayAdjustmentState.ContrastState.make(
                    ownerDisplayId: next.displayId,
                    supported: next.contrast.supported,
                    value: next.contrast.value,
                    minValue: next.contrast.minValue,
                    maxValue: next.contrast.maxValue
                )
                : DisplayAdjustmentState.ContrastState.make(
                    ownerDisplayId: next.displayId,
                    supported: false,
                    value: nil,
                    minValue: next.contrast.minValue,
                    maxValue: next.contrast.maxValue
                )
            return DisplayAdjustmentState(
                displayId: next.displayId,
                brightness: next.brightness,
                contrast: sanitizedContrast,
                volume: next.volume,
                picture: next.picture
            )
        }
    }

    enum CapabilitySupport: String, Equatable, Sendable {
        case supported
        case unsupported
        case unknown

        /// Strictly true only for `.supported`. `.unknown` is never rendered as `.supported`.
        var isDefinitelySupported: Bool {
            self == .supported
        }
    }

    enum DimmingBackend: String, Equatable, Sendable {
        case hardware
        case softwareGamma
        case alphaOverlay
    }

    struct CapabilitySnapshot: Equatable, Sendable {
        let brightness: CapabilitySupport
        let contrast: CapabilitySupport
        let volume: CapabilitySupport
        let inputSwitch: CapabilitySupport
        let pictureAndLocalDimming: CapabilitySupport
        let dimmingBackend: DimmingBackend
        let alphaTriggerReasons: [AlphaDimmingTriggerReason]
        let forceSoftwareGamma: Bool
        let forceAlphaOverlay: Bool

        static let allUnknown = CapabilitySnapshot(
            brightness: .unknown,
            contrast: .unknown,
            volume: .unknown,
            inputSwitch: .unknown,
            pictureAndLocalDimming: .unknown,
            dimmingBackend: .hardware,
            alphaTriggerReasons: [],
            forceSoftwareGamma: false,
            forceAlphaOverlay: false
        )

        var activeDimmingBackend: DimmingBackend {
            if forceAlphaOverlay || !alphaTriggerReasons.isEmpty {
                return .alphaOverlay
            }
            if forceSoftwareGamma {
                return .softwareGamma
            }
            return dimmingBackend
        }
    }

    struct CapabilityProbeState: Equatable, Sendable {
        let displayId: String
        private(set) var isProbing: Bool
        private(set) var lastKnown: CapabilitySnapshot?

        init(
            displayId: String,
            isProbing: Bool = false,
            lastKnown: CapabilitySnapshot? = nil
        ) {
            self.displayId = displayId
            self.isProbing = isProbing
            self.lastKnown = lastKnown
        }

        /// Retains `lastKnown` while `isProbing == true`; defaults to `.allUnknown` when unprobed.
        var effective: CapabilitySnapshot {
            lastKnown ?? .allUnknown
        }

        mutating func beginProbe() {
            isProbing = true
        }

        mutating func finishProbe(_ snapshot: CapabilitySnapshot) {
            isProbing = false
            lastKnown = snapshot
        }

        mutating func failProbe() {
            isProbing = false
        }

        mutating func setForceSoftwareGamma(_ enabled: Bool) {
            let base = effective
            let nextForceAlpha = enabled ? false : base.forceAlphaOverlay
            let nextReasons = enabled
                ? base.alphaTriggerReasons.filter { $0 != .userForced }
                : base.alphaTriggerReasons
            let nextBackend: DimmingBackend
            if nextForceAlpha || !nextReasons.isEmpty {
                nextBackend = .alphaOverlay
            } else if enabled {
                nextBackend = .softwareGamma
            } else {
                nextBackend = .hardware
            }
            lastKnown = CapabilitySnapshot(
                brightness: base.brightness,
                contrast: base.contrast,
                volume: base.volume,
                inputSwitch: base.inputSwitch,
                pictureAndLocalDimming: base.pictureAndLocalDimming,
                dimmingBackend: nextBackend,
                alphaTriggerReasons: nextReasons,
                forceSoftwareGamma: enabled,
                forceAlphaOverlay: nextForceAlpha
            )
        }

        mutating func setForceAlphaOverlay(_ enabled: Bool) {
            let base = effective
            var nextReasons = base.alphaTriggerReasons.filter { $0 != .userForced }
            if enabled {
                nextReasons.append(.userForced)
            }
            let nextForceGamma = enabled ? false : base.forceSoftwareGamma
            let nextBackend: DimmingBackend
            if enabled || !nextReasons.isEmpty {
                nextBackend = .alphaOverlay
            } else if nextForceGamma {
                nextBackend = .softwareGamma
            } else {
                nextBackend = .hardware
            }
            lastKnown = CapabilitySnapshot(
                brightness: base.brightness,
                contrast: base.contrast,
                volume: base.volume,
                inputSwitch: base.inputSwitch,
                pictureAndLocalDimming: base.pictureAndLocalDimming,
                dimmingBackend: nextBackend,
                alphaTriggerReasons: nextReasons,
                forceSoftwareGamma: nextForceGamma,
                forceAlphaOverlay: enabled
            )
        }

        static func isSynced(quickPanel: CapabilityProbeState, detail: CapabilityProbeState) -> Bool {
            quickPanel.displayId == detail.displayId
                && quickPanel.isProbing == detail.isProbing
                && quickPanel.effective == detail.effective
        }

        @discardableResult
        static func sync(from source: CapabilityProbeState, into target: inout CapabilityProbeState) -> Bool {
            guard source.displayId == target.displayId else { return false }
            target.isProbing = source.isProbing
            target.lastKnown = source.lastKnown
            return true
        }
    }

    // MARK: - 2. M1 Wireless Discovery, Binding, ADB/BLE, External URL & Compat Report (D13-D22, D27)

    struct BindingTargetDescriptor: Equatable, Identifiable, Sendable {
        let id: String
        let name: String
        let kind: DisplayChannelKind
        var boundSmartProfileId: String?

        var isReadOnly: Bool {
            kind.isReadOnlyBindingTarget
        }
    }

    enum BindingOperation: Equatable, Sendable {
        case bind(profileId: String, targetId: String)
        case transfer(profileId: String, fromTargetId: String, toTargetId: String)
        case swap(firstTargetId: String, secondTargetId: String)
        case unbind(targetId: String)
    }

    struct KeyboardBindingOption: Equatable, Identifiable, Sendable {
        let id: String
        let label: String
        let isEnabled: Bool
        let disabledReason: String?
        let operation: BindingOperation?
    }

    enum BindingValidationResult: Equatable, Sendable {
        case allowed(BindingOperation)
        case rejected(reason: String)

        var isAllowed: Bool {
            if case .allowed = self { return true }
            return false
        }

        var rejectionReason: String? {
            if case .rejected(let reason) = self { return reason }
            return nil
        }
    }

    struct BindingApplyOutcome: Equatable, Sendable {
        let targets: [BindingTargetDescriptor]
        let placements: [UnifiedDisplayPlacement]
        let didChangeLayoutCoordinates: Bool
    }

    enum BindingTransferValidator {
        private static func readOnlyReason(for kind: DisplayChannelKind) -> String? {
            switch kind {
            case .builtin:
                return "内置显示器不可绑定智能屏配置"
            case .virtual:
                return "虚拟显示器不可绑定智能屏配置"
            case .offline:
                return "离线显示器暂不可修改绑定"
            case .smart, .externalDdc, .softwareGamma, .alphaOverlay:
                return nil
            }
        }

        static func validate(
            _ operation: BindingOperation,
            targets: [BindingTargetDescriptor]
        ) -> BindingValidationResult {
            switch operation {
            case .bind(let profileId, let targetId):
                guard !profileId.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty else {
                    return .rejected(reason: "配置标识无效")
                }
                guard let target = targets.first(where: { $0.id == targetId }) else {
                    return .rejected(reason: "目标显示器不存在")
                }
                if let roReason = readOnlyReason(for: target.kind) {
                    return .rejected(reason: roReason)
                }
                if target.boundSmartProfileId == profileId {
                    return .rejected(reason: "目标显示器已绑定当前配置")
                }
                return .allowed(operation)

            case .transfer(let profileId, let fromTargetId, let toTargetId):
                guard fromTargetId != toTargetId else {
                    return .rejected(reason: "源与目标显示器相同，无需转移")
                }
                guard let fromTarget = targets.first(where: { $0.id == fromTargetId }) else {
                    return .rejected(reason: "源显示器不存在")
                }
                guard let toTarget = targets.first(where: { $0.id == toTargetId }) else {
                    return .rejected(reason: "目标显示器不存在")
                }
                if let roReason = readOnlyReason(for: fromTarget.kind) {
                    return .rejected(reason: roReason)
                }
                if let roReason = readOnlyReason(for: toTarget.kind) {
                    return .rejected(reason: roReason)
                }
                guard fromTarget.boundSmartProfileId == profileId else {
                    return .rejected(reason: "源显示器未绑定指定配置")
                }
                return .allowed(operation)

            case .swap(let firstTargetId, let secondTargetId):
                guard firstTargetId != secondTargetId else {
                    return .rejected(reason: "不能与同一台显示器互换绑定")
                }
                guard let first = targets.first(where: { $0.id == firstTargetId }),
                      let second = targets.first(where: { $0.id == secondTargetId }) else {
                    return .rejected(reason: "目标显示器不存在")
                }
                if let roReason = readOnlyReason(for: first.kind) {
                    return .rejected(reason: roReason)
                }
                if let roReason = readOnlyReason(for: second.kind) {
                    return .rejected(reason: roReason)
                }
                guard first.boundSmartProfileId != nil || second.boundSmartProfileId != nil else {
                    return .rejected(reason: "两台显示器均未绑定可互换的配置")
                }
                return .allowed(operation)

            case .unbind(let targetId):
                guard let target = targets.first(where: { $0.id == targetId }) else {
                    return .rejected(reason: "目标显示器不存在")
                }
                if let roReason = readOnlyReason(for: target.kind) {
                    return .rejected(reason: roReason)
                }
                guard target.boundSmartProfileId != nil else {
                    return .rejected(reason: "当前显示器未绑定智能屏配置")
                }
                return .allowed(operation)
            }
        }

        /// Keyboard-accessible equivalent sharing the exact same validation rules as drag-drop (D17).
        static func keyboardOptions(
            forProfileId profileId: String,
            currentTargetId: String?,
            targets: [BindingTargetDescriptor]
        ) -> [KeyboardBindingOption] {
            var options: [KeyboardBindingOption] = targets.map { target in
                let candidateOp: BindingOperation
                let label: String
                if let currentTargetId {
                    if target.id == currentTargetId {
                        candidateOp = .transfer(profileId: profileId, fromTargetId: currentTargetId, toTargetId: target.id)
                        label = "保持在 \(target.name)"
                    } else if target.boundSmartProfileId != nil {
                        candidateOp = .swap(firstTargetId: currentTargetId, secondTargetId: target.id)
                        label = "与 \(target.name) 互换绑定"
                    } else {
                        candidateOp = .transfer(profileId: profileId, fromTargetId: currentTargetId, toTargetId: target.id)
                        label = "转移至 \(target.name)"
                    }
                } else {
                    candidateOp = .bind(profileId: profileId, targetId: target.id)
                    label = "绑定至 \(target.name)"
                }

                let check = validate(candidateOp, targets: targets)
                switch check {
                case .allowed(let op):
                    return KeyboardBindingOption(
                        id: target.id,
                        label: label,
                        isEnabled: true,
                        disabledReason: nil,
                        operation: op
                    )
                case .rejected(let reason):
                    return KeyboardBindingOption(
                        id: target.id,
                        label: label,
                        isEnabled: false,
                        disabledReason: reason,
                        operation: nil
                    )
                }
            }

            if let currentTargetId {
                let unbindOp = BindingOperation.unbind(targetId: currentTargetId)
                let check = validate(unbindOp, targets: targets)
                options.append(
                    KeyboardBindingOption(
                        id: "unbind:\(currentTargetId)",
                        label: "解除绑定",
                        isEnabled: check.isAllowed,
                        disabledReason: check.rejectionReason,
                        operation: check.isAllowed ? unbindOp : nil
                    )
                )
            }

            return options
        }

        /// Applies validated binding/transfer/swap/unbind without modifying any layout coordinates.
        static func apply(
            _ operation: BindingOperation,
            targets: [BindingTargetDescriptor],
            placements: [UnifiedDisplayPlacement]
        ) -> Result<BindingApplyOutcome, ValidationError> {
            switch validate(operation, targets: targets) {
            case .rejected(let reason):
                return .failure(ValidationError(message: reason))
            case .allowed(let op):
                var nextTargets = targets
                switch op {
                case .bind(let profileId, let targetId):
                    if let idx = nextTargets.firstIndex(where: { $0.id == targetId }) {
                        nextTargets[idx].boundSmartProfileId = profileId
                    }
                case .transfer(let profileId, let fromTargetId, let toTargetId):
                    let displacedProfile = nextTargets.first(where: { $0.id == toTargetId })?.boundSmartProfileId
                    if let fromIdx = nextTargets.firstIndex(where: { $0.id == fromTargetId }) {
                        nextTargets[fromIdx].boundSmartProfileId = displacedProfile
                    }
                    if let toIdx = nextTargets.firstIndex(where: { $0.id == toTargetId }) {
                        nextTargets[toIdx].boundSmartProfileId = profileId
                    }
                case .swap(let firstTargetId, let secondTargetId):
                    if let firstIdx = nextTargets.firstIndex(where: { $0.id == firstTargetId }),
                       let secondIdx = nextTargets.firstIndex(where: { $0.id == secondTargetId }) {
                        let tmp = nextTargets[firstIdx].boundSmartProfileId
                        nextTargets[firstIdx].boundSmartProfileId = nextTargets[secondIdx].boundSmartProfileId
                        nextTargets[secondIdx].boundSmartProfileId = tmp
                    }
                case .unbind(let targetId):
                    if let idx = nextTargets.firstIndex(where: { $0.id == targetId }) {
                        nextTargets[idx].boundSmartProfileId = nil
                    }
                }
                return .success(
                    BindingApplyOutcome(
                        targets: nextTargets,
                        placements: placements,
                        didChangeLayoutCoordinates: false
                    )
                )
            }
        }
    }

    enum AdbDraftValidationError: String, Equatable, Error, Sendable {
        case empty = "请输入无线 ADB IP 地址"
        case invalidHost = "IP 地址或主机名格式无效"
        case invalidPort = "端口需在 1 至 65535 之间"
    }

    struct AdbDraftValidator: Equatable, Sendable {
        enum CommitAction: Equatable, Sendable {
            case connect
            case test
            case save
        }

        private(set) var savedAddress: String?
        private(set) var ipDraft: String
        private(set) var validationError: AdbDraftValidationError?

        init(savedAddress: String? = nil) {
            self.savedAddress = savedAddress
            self.ipDraft = savedAddress ?? ""
            self.validationError = nil
        }

        mutating func updateDraft(_ text: String) {
            ipDraft = text
            validationError = nil
        }

        mutating func revertDraft() {
            ipDraft = savedAddress ?? ""
            validationError = nil
        }

        @discardableResult
        mutating func commit(_ action: CommitAction) -> Result<String, AdbDraftValidationError> {
            _ = action
            switch Self.validateAddress(ipDraft) {
            case .success(let normalized):
                savedAddress = normalized
                ipDraft = normalized
                validationError = nil
                return .success(normalized)
            case .failure(let error):
                validationError = error
                return .failure(error)
            }
        }

        static func validateAddress(_ raw: String) -> Result<String, AdbDraftValidationError> {
            let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
            guard !trimmed.isEmpty else {
                return .failure(.empty)
            }
            guard trimmed.rangeOfCharacter(from: .whitespacesAndNewlines) == nil else {
                return .failure(.invalidHost)
            }

            let parts = trimmed.split(separator: ":", omittingEmptySubsequences: false)
            guard parts.count <= 2 else {
                return .failure(.invalidHost)
            }

            let host = String(parts[0])
            guard !host.isEmpty else {
                return .failure(.invalidHost)
            }

            let port: Int
            if parts.count == 2 {
                let portStr = String(parts[1])
                guard !portStr.isEmpty,
                      portStr.utf8.allSatisfy({ (48...57).contains($0) }),
                      let parsed = Int(portStr),
                      (1...65535).contains(parsed) else {
                    return .failure(.invalidPort)
                }
                port = parsed
            } else {
                port = 5555
            }

            guard isValidHostOrIPv4(host) else {
                return .failure(.invalidHost)
            }
            return .success("\(host):\(port)")
        }

        private static func isValidHostOrIPv4(_ host: String) -> Bool {
            guard host.contains(".") else { return false }
            let labels = host.split(separator: ".", omittingEmptySubsequences: false)
            guard labels.allSatisfy({ !$0.isEmpty }) else { return false }

            let onlyDigitsAndDots = host.utf8.allSatisfy { (48...57).contains($0) || $0 == 46 }
            if onlyDigitsAndDots {
                guard labels.count == 4 else { return false }
                return labels.allSatisfy { label in
                    label.count <= 3 && Int(label).map { (0...255).contains($0) } == true
                }
            }

            return labels.allSatisfy { label in
                guard let first = label.utf8.first, let last = label.utf8.last,
                      first != 45, last != 45 else {
                    return false
                }
                return label.utf8.allSatisfy { byte in
                    (48...57).contains(byte)
                        || (65...90).contains(byte)
                        || (97...122).contains(byte)
                        || byte == 45
                }
            }
        }
    }

    enum BlePairingGuard {
        struct DeployCheck: Equatable, Sendable {
            let canDeploy: Bool
            let normalizedAdbAddress: String?
            let reason: String?
            let supportsUndo: Bool
        }

        static func canStartAdbDeploy(adbDraftOrSaved: String?, isDeploying: Bool) -> DeployCheck {
            if isDeploying {
                return DeployCheck(
                    canDeploy: false,
                    normalizedAdbAddress: nil,
                    reason: "正在部署中，请等待当前操作完成",
                    supportsUndo: false
                )
            }
            guard let raw = adbDraftOrSaved else {
                return DeployCheck(
                    canDeploy: false,
                    normalizedAdbAddress: nil,
                    reason: "请先填写有效的无线 ADB IP 地址",
                    supportsUndo: false
                )
            }
            switch AdbDraftValidator.validateAddress(raw) {
            case .success(let normalized):
                return DeployCheck(
                    canDeploy: true,
                    normalizedAdbAddress: normalized,
                    reason: nil,
                    supportsUndo: false
                )
            case .failure(let error):
                return DeployCheck(
                    canDeploy: false,
                    normalizedAdbAddress: nil,
                    reason: error.rawValue,
                    supportsUndo: false
                )
            }
        }

        /// Redacts manual pairing tokens so they never appear in previews, status banners, or error text (D20).
        static func redactSensitiveToken(_ text: String, token: String) -> String {
            let trimmed = token.trimmingCharacters(in: .whitespacesAndNewlines)
            var result = text
            if !token.isEmpty && token != trimmed {
                result = result.replacingOccurrences(of: token, with: "<已隐藏>")
            }
            if !trimmed.isEmpty {
                result = result.replacingOccurrences(of: trimmed, with: "<已隐藏>")
            }
            return result
        }

        struct AuthFailureBanner: Equatable, Sendable {
            let displayId: String
            let displayName: String
            let message: String
            let repairRoute: UITransition.Route
        }

        struct AuthFailureTracker: Equatable, Sendable {
            private(set) var activeBanners: [String: AuthFailureBanner] = [:]

            mutating func recordFailure(
                displayId: String,
                displayName: String,
                rawMessage: String,
                secretToken: String
            ) {
                let sanitized = BlePairingGuard.redactSensitiveToken(rawMessage, token: secretToken)
                activeBanners[displayId] = AuthFailureBanner(
                    displayId: displayId,
                    displayName: displayName,
                    message: sanitized,
                    repairRoute: UITransition.Route(
                        page: .display,
                        object: displayId,
                        anchor: "ble-pairing"
                    )
                )
            }

            mutating func clearOnRepairSuccess(displayId: String) {
                activeBanners.removeValue(forKey: displayId)
            }

            func banner(for displayId: String) -> AuthFailureBanner? {
                activeBanners[displayId]
            }
        }
    }

    struct ExternalUrlConfirmState: Equatable, Sendable {
        struct Descriptor: Equatable, Sendable {
            let requestId: UUID
            let scheme: String
            let targetName: String
            let adbAddress: String
            let bleDeviceId: String?
            let isLegacyScheme: Bool
        }

        private(set) var pending: Descriptor? = nil
        private(set) var isConfirmed: Bool = false
        private(set) var shouldDeploy: Bool = false

        var isBusy: Bool {
            pending != nil
        }

        @discardableResult
        mutating func receive(urlString: String, requestId: UUID = UUID()) -> Bool {
            guard let url = URL(string: urlString) else { return false }
            return receive(url: url, requestId: requestId)
        }

        @discardableResult
        mutating func receive(url: URL, requestId: UUID = UUID()) -> Bool {
            // Never overwrite or clear an active pending/deploying request.
            guard pending == nil else {
                return false
            }
            guard let parsed = BleProvisioner.parseProvisionURL(url),
                  let rawScheme = url.scheme?.lowercased(),
                  rawScheme == "midisplay" || rawScheme == "monitorswitch" else {
                return false
            }

            let rawName = parsed.name?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
            let cleanedName = String(rawName.filter { !$0.isNewline }.prefix(40))
            let targetName = cleanedName.isEmpty ? parsed.address : cleanedName

            var values: [String: String] = [:]
            if let components = URLComponents(url: url, resolvingAgainstBaseURL: false) {
                for item in components.queryItems ?? [] {
                    if let value = item.value {
                        values[item.name.lowercased()] = value
                    }
                }
            }
            let deviceId = Config.normalizeDeviceId(values["deviceid"] ?? values["device_id"])

            pending = Descriptor(
                requestId: requestId,
                scheme: rawScheme,
                targetName: targetName,
                adbAddress: parsed.address,
                bleDeviceId: deviceId,
                isLegacyScheme: rawScheme == "monitorswitch"
            )
            isConfirmed = false
            shouldDeploy = false
            return true
        }

        @discardableResult
        mutating func confirm() -> Descriptor? {
            guard let pending else { return nil }
            return confirm(expected: pending.requestId)
        }

        @discardableResult
        mutating func confirm(expected requestId: UUID) -> Descriptor? {
            guard let pending, pending.requestId == requestId, !isConfirmed else {
                return nil
            }
            isConfirmed = true
            shouldDeploy = true
            return pending
        }

        @discardableResult
        mutating func cancel(expected requestId: UUID? = nil) -> Bool {
            if let expectedId = requestId {
                guard pending?.requestId == expectedId else { return false }
            }
            pending = nil
            isConfirmed = false
            shouldDeploy = false
            return true
        }
    }

    struct CompatReportState: Equatable, Sendable {
        static let sectionTitle = "兼容报告"

        enum Status: Equatable, Sendable {
            case idle
            case generating
            case copied
            case failed(String)
        }

        private(set) var status: Status = .idle
        private(set) var reportText: String? = nil

        var title: String { Self.sectionTitle }

        @discardableResult
        mutating func beginGenerate() -> Bool {
            guard status != .generating else { return false }
            status = .generating
            return true
        }

        mutating func markCopied(reportText: String) {
            self.reportText = reportText
            self.status = .copied
        }

        mutating func markFailed(_ reason: String) {
            self.status = .failed(reason)
        }

        mutating func reset() {
            self.status = .idle
            self.reportText = nil
        }
    }

    // MARK: - 3. M1 Input Switching, Sync, Safe Port Learning (G01) & Power/Topology (D07-D12, D25-D27)

    enum InputSwitchPlan {
        enum HostTag: String, Equatable, Sendable {
            case macOS = "macOS"
            case windows = "Windows"
        }

        struct SmartInputState: Equatable, Sendable {
            let displayId: String
            let currentSource: Int?
            let pendingTargetSource: Int?
            let actualConfirmedSource: Int?
            let hostTag: HostTag?

            var isSwitching: Bool {
                guard let pendingTargetSource else { return false }
                return pendingTargetSource != actualConfirmedSource
            }
        }

        enum SyncScreenOutcome: Equatable, Sendable {
            case succeeded(targetSource: Int)
            case failed(reason: String)
            case skippedOffline
        }

        struct SyncTargetItem: Equatable, Identifiable, Sendable {
            let id: String
            let name: String
            let isOnline: Bool
            let supportsInputSwitch: Bool
            let targetSource: Int?
        }

        struct SyncPlan: Equatable, Sendable {
            let targets: [SyncTargetItem]
            private(set) var outcomes: [String: SyncScreenOutcome]

            init(targets: [SyncTargetItem], outcomes: [String: SyncScreenOutcome] = [:]) {
                self.targets = targets
                self.outcomes = outcomes
            }

            var onlineSwitchableCount: Int {
                targets.filter { $0.isOnline && $0.supportsInputSwitch }.count
            }

            var canSync: Bool {
                onlineSwitchableCount >= 2
            }

            var confirmedTargets: [SyncTargetItem] {
                targets.filter { $0.isOnline && $0.supportsInputSwitch && $0.targetSource != nil }
            }

            mutating func recordOutcome(_ outcome: SyncScreenOutcome, for displayId: String) {
                outcomes[displayId] = outcome
            }
        }

        struct GenericDdcInputState: Equatable, Sendable {
            let anchoredPort: DdcInputPortSpec?
            let isLocalAnchored: Bool
            let peerRelayAvailable: Bool

            init(anchoredPort: DdcInputPortSpec?, peerRelayAvailable: Bool = false) {
                self.anchoredPort = anchoredPort
                self.isLocalAnchored = (anchoredPort != nil)
                self.peerRelayAvailable = peerRelayAvailable
            }

            var oneWayWarningRequired: Bool {
                !isLocalAnchored && !peerRelayAvailable
            }
        }
    }

    /// G01 hard invariant controller for custom port definitions and safe single-screen trial switching (D25, D26).
    struct SafePortLearningController: Equatable, Sendable {
        static let defaultTrialDurationSeconds = 10

        struct CustomPortEntry: Equatable, Identifiable, Sendable {
            let name: String
            let spec: DdcInputPortSpec
            let isAnchored: Bool

            var id: String { "\(spec.vcpOpcode):\(spec.value)" }
        }

        enum CustomPortValidationError: String, Equatable, Error, Sendable {
            case emptyName = "请输入端口名称"
            case invalidCode = "端口码格式无效"
            case duplicateSpec = "该端口码已存在"
            case anchorProtected = "当前本机锚定端口受保护，不可删除或试切"
            case trialInProgress = "当前有试切正在进行或等待确认，请先完成或取消"
        }

        enum AbortReason: String, Equatable, Error, Sendable {
            case cancelledBeforeConfirm
            case cancelledDuringTrial
            case timedOut
            case targetDisconnected
            case anchorProtected
            case invalidRequest
        }

        struct TrialBinding: Equatable, Sendable {
            let requestId: UUID
            let screenId: String
            let portSpec: DdcInputPortSpec
            let remainingSeconds: Int
            let trialIgnoresSync: Bool
        }

        enum State: Equatable, Sendable {
            case idle
            case awaitingSingleScreenRiskConfirm(
                requestId: UUID,
                screenId: String,
                portSpec: DdcInputPortSpec,
                hasOtherActiveScreens: Bool,
                trialIgnoresSync: Bool
            )
            case trialActive(TrialBinding)
            case awaitingExplicitSave(
                requestId: UUID,
                screenId: String,
                portSpec: DdcInputPortSpec
            )
            case aborted(AbortReason)
            case saved(screenId: String, portSpec: DdcInputPortSpec)
        }

        struct TrialActionOutcome: Equatable, Sendable {
            let emitsHardwareCommand: Bool
            let boundScreenId: String?
            let boundPortSpec: DdcInputPortSpec?
            let trialIgnoresSync: Bool
            let state: State
        }

        let anchoredPort: DdcInputPortSpec?
        private(set) var customPorts: [CustomPortEntry]
        private(set) var state: State = .idle

        var isTrialLocked: Bool {
            switch state {
            case .awaitingSingleScreenRiskConfirm, .trialActive:
                return true
            case .idle, .awaitingExplicitSave, .aborted, .saved:
                return false
            }
        }

        init(
            anchoredPort: DdcInputPortSpec? = nil,
            customPorts: [CustomPortEntry] = []
        ) {
            self.anchoredPort = anchoredPort
            self.customPorts = customPorts.map { entry in
                CustomPortEntry(
                    name: entry.name,
                    spec: entry.spec,
                    isAnchored: entry.isAnchored || (anchoredPort != nil && entry.spec == anchoredPort)
                )
            }
        }

        func validateCustomPort(
            name: String,
            rawCode: String
        ) -> Result<DdcInputPortSpec, CustomPortValidationError> {
            let trimmedName = name.trimmingCharacters(in: .whitespacesAndNewlines)
            guard !trimmedName.isEmpty else {
                return .failure(.emptyName)
            }
            guard let spec = DdcInputPortSpec.parse(rawCode) else {
                return .failure(.invalidCode)
            }
            if customPorts.contains(where: { $0.spec == spec }) {
                return .failure(.duplicateSpec)
            }
            return .success(spec)
        }

        mutating func refreshCustomPorts(_ entries: [CustomPortEntry]) {
            customPorts = entries.map { entry in
                CustomPortEntry(
                    name: entry.name,
                    spec: entry.spec,
                    isAnchored: entry.isAnchored || (anchoredPort != nil && entry.spec == anchoredPort)
                )
            }
        }

        mutating func addCustomPort(
            name: String,
            rawCode: String
        ) -> Result<CustomPortEntry, CustomPortValidationError> {
            guard !isTrialLocked else {
                return .failure(.trialInProgress)
            }
            switch validateCustomPort(name: name, rawCode: rawCode) {
            case .failure(let error):
                return .failure(error)
            case .success(let spec):
                let entry = CustomPortEntry(
                    name: name.trimmingCharacters(in: .whitespacesAndNewlines),
                    spec: spec,
                    isAnchored: anchoredPort == spec
                )
                customPorts.append(entry)
                return .success(entry)
            }
        }

        mutating func removeCustomPort(spec: DdcInputPortSpec) -> Result<Void, CustomPortValidationError> {
            guard !isTrialLocked else {
                return .failure(.trialInProgress)
            }
            if let anchoredPort, spec == anchoredPort {
                return .failure(.anchorProtected)
            }
            guard let idx = customPorts.firstIndex(where: { $0.spec == spec }) else {
                return .failure(.invalidCode)
            }
            if customPorts[idx].isAnchored {
                return .failure(.anchorProtected)
            }
            customPorts.remove(at: idx)
            return .success(())
        }

        /// Excludes the local anchored port from candidate trial/learning targets.
        func candidatePorts(from ports: [DdcInputPortSpec]) -> [DdcInputPortSpec] {
            guard let anchoredPort else { return ports }
            return ports.filter { $0 != anchoredPort }
        }

        /// Always binds strictly to `(screenId, portSpec, requestId)` and ignores `syncInputSwitch` (G01).
        @discardableResult
        mutating func requestTrialSwitch(
            screenId: String,
            portSpec: DdcInputPortSpec,
            hasOtherActiveScreens: Bool,
            syncInputSwitch: Bool = false,
            requestId: UUID = UUID()
        ) -> TrialActionOutcome {
            _ = syncInputSwitch
            guard !isTrialLocked else {
                return TrialActionOutcome(
                    emitsHardwareCommand: false,
                    boundScreenId: nil,
                    boundPortSpec: nil,
                    trialIgnoresSync: true,
                    state: state
                )
            }
            guard !screenId.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty else {
                state = .aborted(.invalidRequest)
                return TrialActionOutcome(
                    emitsHardwareCommand: false,
                    boundScreenId: nil,
                    boundPortSpec: nil,
                    trialIgnoresSync: true,
                    state: state
                )
            }
            if let anchoredPort, portSpec == anchoredPort {
                state = .aborted(.anchorProtected)
                return TrialActionOutcome(
                    emitsHardwareCommand: false,
                    boundScreenId: nil,
                    boundPortSpec: nil,
                    trialIgnoresSync: true,
                    state: state
                )
            }
            state = .awaitingSingleScreenRiskConfirm(
                requestId: requestId,
                screenId: screenId,
                portSpec: portSpec,
                hasOtherActiveScreens: hasOtherActiveScreens,
                trialIgnoresSync: true
            )
            return TrialActionOutcome(
                emitsHardwareCommand: false,
                boundScreenId: screenId,
                boundPortSpec: portSpec,
                trialIgnoresSync: true,
                state: state
            )
        }

        @discardableResult
        mutating func confirmStartTrial(
            requestId: UUID,
            durationSeconds: Int = SafePortLearningController.defaultTrialDurationSeconds
        ) -> TrialActionOutcome {
            guard case .awaitingSingleScreenRiskConfirm(let pendingId, let screenId, let portSpec, _, _) = state,
                  pendingId == requestId else {
                return TrialActionOutcome(
                    emitsHardwareCommand: false,
                    boundScreenId: nil,
                    boundPortSpec: nil,
                    trialIgnoresSync: true,
                    state: state
                )
            }
            let binding = TrialBinding(
                requestId: pendingId,
                screenId: screenId,
                portSpec: portSpec,
                remainingSeconds: max(1, durationSeconds),
                trialIgnoresSync: true
            )
            state = .trialActive(binding)
            return TrialActionOutcome(
                emitsHardwareCommand: true,
                boundScreenId: screenId,
                boundPortSpec: portSpec,
                trialIgnoresSync: true,
                state: state
            )
        }

        /// Cancelling before confirmation emits strictly zero hardware commands (G01).
        @discardableResult
        mutating func cancelBeforeConfirm() -> TrialActionOutcome {
            guard case .awaitingSingleScreenRiskConfirm = state else {
                return TrialActionOutcome(
                    emitsHardwareCommand: false,
                    boundScreenId: nil,
                    boundPortSpec: nil,
                    trialIgnoresSync: true,
                    state: state
                )
            }
            state = .aborted(.cancelledBeforeConfirm)
            return TrialActionOutcome(
                emitsHardwareCommand: false,
                boundScreenId: nil,
                boundPortSpec: nil,
                trialIgnoresSync: true,
                state: state
            )
        }

        /// Cancelling an active trial emits strictly zero hardware commands (G01).
        @discardableResult
        mutating func cancelTrial() -> TrialActionOutcome {
            switch state {
            case .awaitingSingleScreenRiskConfirm:
                return cancelBeforeConfirm()
            case .trialActive, .awaitingExplicitSave:
                state = .aborted(.cancelledDuringTrial)
                return TrialActionOutcome(
                    emitsHardwareCommand: false,
                    boundScreenId: nil,
                    boundPortSpec: nil,
                    trialIgnoresSync: true,
                    state: state
                )
            case .idle, .aborted, .saved:
                return TrialActionOutcome(
                    emitsHardwareCommand: false,
                    boundScreenId: nil,
                    boundPortSpec: nil,
                    trialIgnoresSync: true,
                    state: state
                )
            }
        }

        @discardableResult
        mutating func tick(elapsedSeconds: Int) -> TrialActionOutcome {
            guard case .trialActive(let binding) = state else {
                return TrialActionOutcome(
                    emitsHardwareCommand: false,
                    boundScreenId: nil,
                    boundPortSpec: nil,
                    trialIgnoresSync: true,
                    state: state
                )
            }
            let nextRemaining = binding.remainingSeconds - max(0, elapsedSeconds)
            if nextRemaining <= 0 {
                state = .aborted(.timedOut)
                return TrialActionOutcome(
                    emitsHardwareCommand: false,
                    boundScreenId: nil,
                    boundPortSpec: nil,
                    trialIgnoresSync: true,
                    state: state
                )
            }
            let updated = TrialBinding(
                requestId: binding.requestId,
                screenId: binding.screenId,
                portSpec: binding.portSpec,
                remainingSeconds: nextRemaining,
                trialIgnoresSync: true
            )
            state = .trialActive(updated)
            return TrialActionOutcome(
                emitsHardwareCommand: false,
                boundScreenId: updated.screenId,
                boundPortSpec: updated.portSpec,
                trialIgnoresSync: true,
                state: state
            )
        }

        @discardableResult
        mutating func markTrialSucceeded(requestId: UUID) -> TrialActionOutcome {
            guard case .trialActive(let binding) = state, binding.requestId == requestId else {
                return TrialActionOutcome(
                    emitsHardwareCommand: false,
                    boundScreenId: nil,
                    boundPortSpec: nil,
                    trialIgnoresSync: true,
                    state: state
                )
            }
            state = .awaitingExplicitSave(
                requestId: binding.requestId,
                screenId: binding.screenId,
                portSpec: binding.portSpec
            )
            return TrialActionOutcome(
                emitsHardwareCommand: false,
                boundScreenId: binding.screenId,
                boundPortSpec: binding.portSpec,
                trialIgnoresSync: true,
                state: state
            )
        }

        /// Hotplug / unplug abort: if the bound screen disappears, abort immediately and never reassign.
        @discardableResult
        mutating func handleTopologyChange(activeScreenIds: Set<String>) -> TrialActionOutcome {
            let boundId: String?
            let boundSpec: DdcInputPortSpec?
            switch state {
            case .awaitingSingleScreenRiskConfirm(_, let screenId, let portSpec, _, _):
                boundId = screenId
                boundSpec = portSpec
            case .trialActive(let binding):
                boundId = binding.screenId
                boundSpec = binding.portSpec
            case .awaitingExplicitSave(_, let screenId, let portSpec):
                boundId = screenId
                boundSpec = portSpec
            case .idle, .aborted, .saved:
                boundId = nil
                boundSpec = nil
            }

            if let boundId, !activeScreenIds.contains(boundId) {
                state = .aborted(.targetDisconnected)
                return TrialActionOutcome(
                    emitsHardwareCommand: false,
                    boundScreenId: nil,
                    boundPortSpec: nil,
                    trialIgnoresSync: true,
                    state: state
                )
            }

            return TrialActionOutcome(
                emitsHardwareCommand: false,
                boundScreenId: boundId,
                boundPortSpec: boundSpec,
                trialIgnoresSync: true,
                state: state
            )
        }

        /// Explicit separate Save step, permitted only for the exact matching `(requestId, screenId, portSpec)`.
        mutating func confirmAndSave(
            requestId: UUID,
            screenId: String,
            portSpec: DdcInputPortSpec,
            name: String? = nil
        ) -> Result<State, AbortReason> {
            let matched: Bool
            switch state {
            case .trialActive(let binding):
                matched = (binding.requestId == requestId
                    && binding.screenId == screenId
                    && binding.portSpec == portSpec)
            case .awaitingExplicitSave(let pendingId, let pendingScreen, let pendingSpec):
                matched = (pendingId == requestId
                    && pendingScreen == screenId
                    && pendingSpec == portSpec)
            case .idle, .awaitingSingleScreenRiskConfirm, .aborted, .saved:
                matched = false
            }

            guard matched else {
                return .failure(.invalidRequest)
            }
            if let anchoredPort, portSpec == anchoredPort {
                return .failure(.anchorProtected)
            }

            let trimmedName = name?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
            let finalName = trimmedName.isEmpty ? portSpec.displayCodeString : trimmedName
            if !customPorts.contains(where: { $0.spec == portSpec }) {
                customPorts.append(CustomPortEntry(name: finalName, spec: portSpec, isAnchored: false))
            }
            state = .saved(screenId: screenId, portSpec: portSpec)
            return .success(state)
        }

        mutating func reset() {
            state = .idle
        }
    }

    enum DisplayPowerRecoveryState {
        enum DisplayOffReason: String, Equatable, Sendable {
            case none
            case softDisconnected
            case zeroBrightness
            case inputSwitched
        }

        static func recoveryActionTitle(for reason: DisplayOffReason) -> String {
            switch reason {
            case .none:
                return ""
            case .softDisconnected:
                return "恢复显示"
            case .zeroBrightness:
                return "唤醒亮度"
            case .inputSwitched:
                return "切回本机信号源"
            }
        }

        /// D10 last-active-screen protection: blocks soft-disconnect when `activeDisplayIds.count <= 1`.
        static func canSoftDisconnect(displayId: String, activeDisplayIds: [String]) -> Bool {
            let uniqueActive = Set(activeDisplayIds)
            guard uniqueActive.contains(displayId) else { return false }
            return uniqueActive.count > 1
        }

        /// D11 macOS-only rebuild deduplication guard.
        struct TopologyRebuildGuard: Equatable, Sendable {
            enum Phase: Equatable, Sendable {
                case idle
                case preparing
                case rebuilding
                case succeeded
                case failed(String)
            }

            private(set) var phase: Phase = .idle

            var isBusy: Bool {
                phase == .preparing || phase == .rebuilding
            }

            @discardableResult
            mutating func beginPrepare() -> Bool {
                guard !isBusy else { return false }
                phase = .preparing
                return true
            }

            @discardableResult
            mutating func beginRebuild() -> Bool {
                guard phase != .rebuilding else { return false }
                phase = .rebuilding
                return true
            }

            mutating func complete() {
                phase = .succeeded
            }

            mutating func fail(_ reason: String) {
                phase = .failed(reason)
            }

            mutating func reset() {
                phase = .idle
            }
        }
    }

    // MARK: - 4. M2 Layout Canvas, Physical Size, Identify & Calibration (L01-L09)

    struct LayoutCanvasState: Equatable, Sendable {
        struct PointMm: Equatable, Sendable {
            var x: Double
            var y: Double
        }

        struct CanvasRect: Equatable, Sendable {
            let x: Double
            let y: Double
            let width: Double
            let height: Double
        }

        struct ViewportSize: Equatable, Sendable {
            let width: Double
            let height: Double
            let padding: Double

            init(width: Double, height: Double, padding: Double = 24) {
                self.width = max(width, 1)
                self.height = max(height, 1)
                self.padding = max(padding, 0)
            }
        }

        struct CanvasNode: Equatable, Identifiable, Sendable {
            let id: String
            let hostId: String
            let hostOs: String
            let hostName: String
            let displayKey: String
            let name: String
            let isBuiltin: Bool
            let isPrimary: Bool
            let rotationDegrees: Int
            let backingScaleFactor: Double
            let physicalRectMm: CanvasRect
            let viewportRect: CanvasRect
        }

        struct DragSession: Equatable, Sendable {
            let displayId: String
            let originalOriginsMm: [String: PointMm]
            var currentDeltaMm: PointMm
            var isSnappedX: Bool
            var isSnappedY: Bool
        }

        private(set) var placements: [UnifiedDisplayPlacement]
        let isReadOnly: Bool
        let snapThresholdMm: Double
        let scaleFactorsById: [String: Double]
        private(set) var dragSession: DragSession? = nil

        init(
            placements: [UnifiedDisplayPlacement],
            isReadOnly: Bool = false,
            snapThresholdMm: Double = 12.0,
            scaleFactorsById: [String: Double] = [:]
        ) {
            self.placements = placements
            self.isReadOnly = isReadOnly
            self.snapThresholdMm = max(0, snapThresholdMm)
            self.scaleFactorsById = scaleFactorsById
        }

        var isEmpty: Bool { placements.isEmpty }

        var hostIds: [String] {
            Array(Set(placements.map(\.hostId))).sorted()
        }

        var isCrossPc: Bool {
            hostIds.count >= 2
        }

        /// Projects physical-mm rects (including negative coords, cross-PC, rotated displays) into viewport points.
        func project(viewport: ViewportSize) -> [CanvasNode] {
            guard !placements.isEmpty else { return [] }

            let minX = placements.map(\.xMm).min() ?? 0
            let minY = placements.map(\.yMm).min() ?? 0
            let maxX = placements.map(\.maxXMm).max() ?? 1
            let maxY = placements.map(\.maxYMm).max() ?? 1

            let totalW = max(maxX - minX, 1.0)
            let totalH = max(maxY - minY, 1.0)
            let availW = max(viewport.width - viewport.padding * 2, 1.0)
            let availH = max(viewport.height - viewport.padding * 2, 1.0)
            let scale = min(availW / totalW, availH / totalH)

            let offsetX = (viewport.width - totalW * scale) * 0.5
            let offsetY = (viewport.height - totalH * scale) * 0.5

            return placements.map { p in
                let physW = max(p.widthMm, 1.0)
                let physH = max(p.heightMm, 1.0)
                let physRect = CanvasRect(x: p.xMm, y: p.yMm, width: physW, height: physH)
                let viewRect = CanvasRect(
                    x: offsetX + (p.xMm - minX) * scale,
                    y: offsetY + (p.yMm - minY) * scale,
                    width: physW * scale,
                    height: physH * scale
                )
                return CanvasNode(
                    id: p.id,
                    hostId: p.hostId,
                    hostOs: p.hostOs,
                    hostName: p.hostName,
                    displayKey: p.displayKey,
                    name: p.name,
                    isBuiltin: p.isBuiltin,
                    isPrimary: p.isPrimary,
                    rotationDegrees: p.rotationDegrees,
                    backingScaleFactor: scaleFactorsById[p.id] ?? 1.0,
                    physicalRectMm: physRect,
                    viewportRect: viewRect
                )
            }
        }

        private func resolveIndex(forKey key: String) -> Int? {
            if let exact = placements.firstIndex(where: { $0.id == key }) {
                return exact
            }
            let byDisplayKey = placements.indices.filter { placements[$0].displayKey == key }
            return byDisplayKey.count == 1 ? byDisplayKey[0] : nil
        }

        @discardableResult
        mutating func beginDrag(displayKey: String) -> Bool {
            guard !isReadOnly, dragSession == nil, let idx = resolveIndex(forKey: displayKey) else {
                return false
            }
            var origins: [String: PointMm] = [:]
            for p in placements {
                origins[p.id] = PointMm(x: p.xMm, y: p.yMm)
            }
            dragSession = DragSession(
                displayId: placements[idx].id,
                originalOriginsMm: origins,
                currentDeltaMm: PointMm(x: 0, y: 0),
                isSnappedX: false,
                isSnappedY: false
            )
            return true
        }

        @discardableResult
        mutating func previewDrag(deltaMm: PointMm, snap: Bool = true) -> Bool {
            guard !isReadOnly,
                  deltaMm.x.isFinite,
                  deltaMm.y.isFinite,
                  var session = dragSession,
                  let idx = resolveIndex(forKey: session.displayId),
                  let origin = session.originalOriginsMm[placements[idx].id] else {
                return false
            }

            let rawX = origin.x + deltaMm.x
            let rawY = origin.y + deltaMm.y
            let width = placements[idx].widthMm
            let height = placements[idx].heightMm
            let others = placements.enumerated().compactMap { $0.offset == idx ? nil : $0.element }

            let snappedX = snap
                ? Self.snapAxis(
                    movingStart: rawX,
                    movingSize: width,
                    neighborStarts: others.map(\.xMm),
                    neighborSizes: others.map(\.widthMm),
                    threshold: snapThresholdMm
                )
                : (value: rawX, snapped: false)
            let snappedY = snap
                ? Self.snapAxis(
                    movingStart: rawY,
                    movingSize: height,
                    neighborStarts: others.map(\.yMm),
                    neighborSizes: others.map(\.heightMm),
                    threshold: snapThresholdMm
                )
                : (value: rawY, snapped: false)

            placements[idx].xMm = snappedX.value
            placements[idx].yMm = snappedY.value
            session.currentDeltaMm = deltaMm
            session.isSnappedX = snappedX.snapped
            session.isSnappedY = snappedY.snapped
            dragSession = session
            return true
        }

        /// Keyboard fine adjustment for the active drag session (applies `dxMm * stepMm`, `dyMm * stepMm`).
        @discardableResult
        mutating func keyboardNudge(
            dxMm: Double,
            dyMm: Double,
            stepMm: Double = 1.0
        ) -> Bool {
            guard !isReadOnly,
                  dxMm.isFinite,
                  dyMm.isFinite,
                  stepMm.isFinite,
                  stepMm > 0,
                  let session = dragSession else {
                return false
            }
            let nextDelta = PointMm(
                x: session.currentDeltaMm.x + dxMm * stepMm,
                y: session.currentDeltaMm.y + dyMm * stepMm
            )
            return previewDrag(deltaMm: nextDelta, snap: false)
        }

        /// Keyboard fine adjustment targeting a specific display without requiring an active mouse drag.
        @discardableResult
        mutating func keyboardNudge(
            displayKey: String,
            dxMm: Double,
            dyMm: Double,
            stepMm: Double = 1.0
        ) -> Bool {
            guard !isReadOnly,
                  dxMm.isFinite,
                  dyMm.isFinite,
                  stepMm.isFinite,
                  stepMm > 0,
                  let idx = resolveIndex(forKey: displayKey) else {
                return false
            }
            placements[idx].xMm += dxMm * stepMm
            placements[idx].yMm += dyMm * stepMm
            placements = Self.resolveOverlaps(movingId: placements[idx].id, in: placements)
            return true
        }

        @discardableResult
        mutating func commitDrag() -> [UnifiedDisplayPlacement]? {
            guard !isReadOnly, let session = dragSession else { return nil }
            placements = Self.resolveOverlaps(movingId: session.displayId, in: placements)
            dragSession = nil
            return placements
        }

        mutating func cancelDrag() {
            guard let session = dragSession else { return }
            for idx in placements.indices {
                if let origin = session.originalOriginsMm[placements[idx].id] {
                    placements[idx].xMm = origin.x
                    placements[idx].yMm = origin.y
                }
            }
            dragSession = nil
        }

        static func snapAxis(
            movingStart: Double,
            movingSize: Double,
            neighborStarts: [Double],
            neighborSizes: [Double],
            threshold: Double
        ) -> (value: Double, snapped: Bool) {
            guard threshold > 0 else { return (movingStart, false) }
            let movingEdges = [movingStart, movingStart + movingSize * 0.5, movingStart + movingSize]
            var bestValue = movingStart
            var bestDistance = threshold + 0.0001
            var snapped = false

            for (nStart, nSize) in zip(neighborStarts, neighborSizes) {
                let targetEdges = [nStart, nStart + nSize * 0.5, nStart + nSize]
                for (mIdx, mEdge) in movingEdges.enumerated() {
                    let offset = mEdge - movingStart
                    for (tIdx, tEdge) in targetEdges.enumerated() {
                        // Snap start/end edges to start/end edges, and center to center.
                        if (mIdx == 1) != (tIdx == 1) { continue }
                        let distance = abs(tEdge - mEdge)
                        if distance <= threshold && distance < bestDistance {
                            bestDistance = distance
                            bestValue = tEdge - offset
                            snapped = true
                        }
                    }
                }
            }
            return (bestValue, snapped)
        }

        /// Deterministic push-outward de-overlap guaranteeing zero intersecting pairs on release.
        static func resolveOverlaps(
            movingId: String,
            in initial: [UnifiedDisplayPlacement]
        ) -> [UnifiedDisplayPlacement] {
            guard initial.count >= 2,
                  let movingIndex = initial.firstIndex(where: { $0.id == movingId }) else {
                return initial
            }

            let eps = 0.01
            var result = initial
            let maxPasses = max(8, initial.count * 4)

            for _ in 0..<maxPasses {
                var moved = false
                let moving = result[movingIndex]
                for idx in result.indices where idx != movingIndex {
                    let other = result[idx]
                    let overlapX = min(moving.maxXMm, other.maxXMm) - max(moving.xMm, other.xMm)
                    let overlapY = min(moving.maxYMm, other.maxYMm) - max(moving.yMm, other.yMm)
                    guard overlapX > eps && overlapY > eps else { continue }

                    if overlapX <= overlapY {
                        let pushRight = moving.midXMm >= other.midXMm
                        result[movingIndex].xMm += pushRight ? overlapX : -overlapX
                    } else {
                        let pushDown = moving.midYMm >= other.midYMm
                        result[movingIndex].yMm += pushDown ? overlapY : -overlapY
                    }
                    moved = true
                    break
                }
                if !moved {
                    return result
                }
            }

            // Guaranteed termination fallback: place moving rect flush to the right of all other rects.
            let othersMaxX = result.enumerated()
                .filter { $0.offset != movingIndex }
                .map { $0.element.maxXMm }
                .max() ?? result[movingIndex].xMm
            result[movingIndex].xMm = othersMaxX
            return result
        }
    }

    enum PhysicalSizeValidator {
        static let minDiagonalInches: Double = 5.0
        static let maxDiagonalInches: Double = 200.0

        static func validate(diagonalInches: Double) -> Result<Double, ValidationError> {
            guard diagonalInches.isFinite,
                  (minDiagonalInches...maxDiagonalInches).contains(diagonalInches) else {
                return .failure(ValidationError(message: "屏幕对角线尺寸需在 5.0 至 200.0 英寸之间"))
            }
            return .success(diagonalInches)
        }

        struct State: Equatable, Sendable {
            let estimatedInches: Double
            private(set) var lockedInches: Double?

            init(estimatedInches: Double, lockedInches: Double? = nil) {
                self.estimatedInches = estimatedInches
                self.lockedInches = lockedInches
            }

            var effectiveInches: Double {
                lockedInches ?? estimatedInches
            }

            var isLocked: Bool {
                lockedInches != nil
            }

            @discardableResult
            mutating func apply(diagonalInches: Double) -> Result<Double, ValidationError> {
                switch PhysicalSizeValidator.validate(diagonalInches: diagonalInches) {
                case .success(let valid):
                    lockedInches = valid
                    return .success(valid)
                case .failure(let error):
                    return .failure(error)
                }
            }

            mutating func restoreEdid() {
                lockedInches = nil
            }
        }

        /// L04 local seam warp preference, strictly independent of remote KVM state.
        struct LocalSeamWarpState: Equatable, Sendable {
            var enabled: Bool
            let isRecommended: Bool
            let ppiDeltaPercent: Double

            init(enabled: Bool = false, isRecommended: Bool = false, ppiDeltaPercent: Double = 0) {
                self.enabled = enabled
                self.isRecommended = isRecommended
                self.ppiDeltaPercent = ppiDeltaPercent
            }
        }
    }

    enum ScreenIdentifyState {
        struct Descriptor: Equatable, Identifiable, Sendable {
            let id: String
            let index: Int
            let title: String
            let isClickThrough: Bool
        }

        /// Builds click-through identify descriptors matching selector titles/indices without altering selection (L05).
        static func buildDescriptors(
            from items: [(id: String, title: String)],
            selectedDisplayId: String?
        ) -> (descriptors: [Descriptor], selectedDisplayId: String?) {
            let descriptors = items.enumerated().map { offset, item in
                Descriptor(
                    id: item.id,
                    index: offset + 1,
                    title: item.title,
                    isClickThrough: true
                )
            }
            return (descriptors: descriptors, selectedDisplayId: selectedDisplayId)
        }
    }

    struct CalibrationEntryState: Equatable, Sendable {
        enum Status: Equatable, Sendable {
            case insufficientScreens(activeCount: Int)
            case ready(activeCount: Int)
            case localSessionActive
            case peerSessionOccupied(peerName: String)
        }

        let localActiveCount: Int
        let connectedPeerActiveCount: Int
        let status: Status

        var totalActiveScreenCount: Int {
            max(0, localActiveCount) + max(0, connectedPeerActiveCount)
        }

        var canStart: Bool {
            if case .ready = status { return true }
            return false
        }

        static func resolve(
            localActiveCount: Int,
            connectedPeerActiveCount: Int,
            isLocalSessionActive: Bool,
            occupyingPeerName: String? = nil
        ) -> CalibrationEntryState {
            let safeLocal = max(0, localActiveCount)
            let safePeer = max(0, connectedPeerActiveCount)
            let total = safeLocal + safePeer

            let status: Status
            if isLocalSessionActive {
                status = .localSessionActive
            } else if let peer = occupyingPeerName?.trimmingCharacters(in: .whitespacesAndNewlines),
                      !peer.isEmpty {
                status = .peerSessionOccupied(peerName: peer)
            } else if total < 2 {
                status = .insufficientScreens(activeCount: total)
            } else {
                status = .ready(activeCount: total)
            }

            return CalibrationEntryState(
                localActiveCount: safeLocal,
                connectedPeerActiveCount: safePeer,
                status: status
            )
        }
    }

    /// L08 / T05 invariant: single Esc discards ONLY `activeDragDraft` and preserves committed placements.
    struct CalibrationSessionModel: Equatable, Sendable {
        enum InterruptReason: String, Equatable, Sendable {
            case hotplug
            case peerDisconnect
            case tripleEscape
            case appSleep
        }

        struct ExitOutcome: Equatable, Sendable {
            let preservedCommitted: Bool
            let discardedDraftOnly: Bool
            let reason: String
        }

        private(set) var committedPlacements: [UnifiedDisplayPlacement]
        private(set) var activeDragDraft: [UnifiedDisplayPlacement]? = nil
        private(set) var isCapturingPointer: Bool = false
        private(set) var isActive: Bool = false
        private(set) var lastInterruptReason: InterruptReason? = nil

        init(initialPlacements: [UnifiedDisplayPlacement] = []) {
            self.committedPlacements = initialPlacements
        }

        @discardableResult
        mutating func start() -> Bool {
            guard !isActive else { return false }
            isActive = true
            isCapturingPointer = true
            activeDragDraft = nil
            lastInterruptReason = nil
            return true
        }

        mutating func updateDragDraft(_ draft: [UnifiedDisplayPlacement]) {
            guard isActive else { return }
            activeDragDraft = draft
        }

        mutating func commitSeamRelease(_ newPlacements: [UnifiedDisplayPlacement]) {
            guard isActive else { return }
            committedPlacements = newPlacements
            activeDragDraft = nil
        }

        @discardableResult
        mutating func handleSingleEscape() -> ExitOutcome {
            let hadDraft = (activeDragDraft != nil)
            activeDragDraft = nil
            isCapturingPointer = false
            isActive = false
            return ExitOutcome(
                preservedCommitted: true,
                discardedDraftOnly: hadDraft,
                reason: "singleEscape"
            )
        }

        @discardableResult
        mutating func handleInterrupt(reason: InterruptReason) -> ExitOutcome {
            let hadDraft = (activeDragDraft != nil)
            activeDragDraft = nil
            isCapturingPointer = false
            isActive = false
            lastInterruptReason = reason
            return ExitOutcome(
                preservedCommitted: true,
                discardedDraftOnly: hadDraft,
                reason: reason.rawValue
            )
        }
    }
}
