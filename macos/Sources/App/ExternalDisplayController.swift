import AppKit
import CoreGraphics
import SwiftUI

/// 非智能外接显示器控制器（支持 Tier 0 原生 DisplayServices、Tier 2 DDC/CI 硬件 I2C、Tier 3 SDR 软件 Gamma、Tier 4 点击穿透 Alpha 遮罩）：
/// - 自动异步只读探测 DDC/CI 能力（亮度 0x10、对比度 0x12、音量 0x62、静音 0x8D、输入源 0x60/0xF4 及 Capabilities 串，严禁 75% 盲写探活）；
/// - 硬件不可达、EDR/HDR 活跃、Gamma 写入失败或用户主动切换时，自动降级为 Tier 3 软件 Gamma 或 Tier 4 点击穿透黑色 Alpha 遮罩；
/// - 完整支持亮度键 1% 封顶、3 秒长按软熄屏（Tier 4 软熄屏全黑 1.0，常规滑块严格 <= 0.88）、一键唤醒至 10%、VolumeHUD 浮层与按屏音量键接管开关；
/// - 暴露 `edidDisplayKey`、`anchoredLocalInputCode`、`controlTier` 与 `inputLearningCandidates`，供 UI Portal 与 Peer Link 双向切源消费。
@MainActor
final class ExternalDisplayController: ObservableObject, Identifiable {
    let id: UUID
    let displayKey: String

    @Published var display: SystemDisplayInfo
    @Published private(set) var backendKind: DisplayControlBackendKind
    @Published private(set) var controlTier: DisplayControlTier
    @Published private(set) var alphaOverlayTriggerReasons: [AlphaDimmingTriggerReason] = []
    @Published private(set) var isProbing = false
    @Published private(set) var hasProbedOnce = false
    @Published private(set) var capabilities: DdcCapabilitiesSummary = .none
    @Published var settings: DdcDisplaySettings

    @Published var brightness: Double = 100
    @Published var contrast: Double = 50
    @Published private(set) var isScreenOff = false
    @Published var volume: Double = 50
    @Published var isMuted = false
    @Published private(set) var currentInputCode: UInt16?
    @Published private(set) var currentInputSpec: DdcInputPortSpec?
    @Published private(set) var anchoredLocalInputCode: UInt16?
    @Published private(set) var lastSwitchedInputCode: UInt16?
    @Published private(set) var lastSwitchedInputSpec: DdcInputPortSpec?
    @Published private(set) var lastError: String?

    var onStateChange: (() -> Void)?

    private let settingsStore: DdcSettingsStore
    private var ddcQueue: DdcSyncQueue?
    private var lastProbeResult: DdcProbeResult?
    private var probeGeneration = 0

    private var muteState = DdcAudioMuteState()
    private var brightnessAccelerator = VolumeStepAccelerator()
    private var volumeAccelerator = VolumeStepAccelerator()
    private var brightnessStateMachine = BrightnessScreenOffStateMachine()
    private var holdCountdownTimer: Timer?
    private var holdCountdownStartedAt: TimeInterval?
    private var holdCountdownDuration: TimeInterval = BrightnessScreenOffStateMachine.defaultHoldDuration
    private var holdCountdownDisplayId: CGDirectDisplayID?

    private var isDraggingBrightness = false
    private var isDraggingContrast = false
    private var isDraggingVolume = false
    private var lastKnownBrightness: Int = 100
    private var lastKnownContrast: Int = 50
    private var lastKnownVolume: Int = 50
    private var ddcBlankedForScreenOff = false

    init(display: SystemDisplayInfo, settingsStore: DdcSettingsStore = .shared) {
        self.id = Self.stableUUID(for: display.stableSettingsKey)
        self.displayKey = display.stableSettingsKey
        self.display = display
        self.settingsStore = settingsStore
        let loaded = settingsStore.settings(for: display)
        self.settings = loaded
        self.anchoredLocalInputCode = loaded.lastAnchoredLocalInputCode
        self.currentInputCode = loaded.lastAnchoredLocalInputCode
        self.currentInputSpec = loaded.lastAnchoredLocalInputCode.map { DdcInputPortSpec(value: $0) }
        if let savedContrast = loaded.lastRememberedContrastPercent {
            let clamped = min(max(savedContrast, 0), 100)
            self.lastKnownContrast = clamped
            self.contrast = Double(clamped)
        }
        self.backendKind = .softwareGamma
        self.controlTier = loaded.forceAlphaOverlay ? .alphaOverlay : .softwareGamma
    }

    var displayId: CGDirectDisplayID { display.id }
    var edidDisplayKey: String { display.edidDisplayKey }
    var displayName: String { settings.resolvedDisplayName(systemName: display.name) }
    var online: Bool { display.isActive || display.isOnline }
    var isUsingAlphaOverlay: Bool { controlTier == .alphaOverlay }
    var supportsContrast: Bool { backendKind == .ddc && capabilities.supportsContrast }
    var recommendsSoftwareOverlayFallback: Bool {
        capabilities.recommendsSoftwareOverlayFallback || controlTier.isSoftwareDimming
    }

    var inputOptions: [DdcInputSourceOption] {
        DdcInputPresetCatalog.resolveInputOptions(
            vendorId: display.vendorId,
            capabilityInputCodes: capabilities.detectedInputCodes,
            anchoredLocalCode: anchoredLocalInputCode,
            transportFamily: display.transportFamily,
            customPorts: settings.customInputPorts,
            hiddenPresetCodes: Set(settings.hiddenPresetCodes)
        )
    }

    /// 供端口学习向导直接消费的候选切源列表（自动过滤本机锚定口，含 16-bit 与 LG 0xF4 预设）
    var inputLearningCandidates: [DdcInputLearningCandidate] {
        DdcInputPresetCatalog.learningCandidates(
            vendorId: display.vendorId,
            capabilityInputCodes: capabilities.detectedInputCodes,
            anchoredLocalCode: anchoredLocalInputCode,
            existingCustomPorts: settings.customInputPorts
        )
    }

    var anchoredInputLabel: String? {
        guard let code = anchoredLocalInputCode else { return nil }
        if let option = inputOptions.first(where: { $0.code == code && $0.vcpOpcode == DdcVcpCode.inputSource }) {
            return option.label
        }
        return DdcInputPresetCatalog.defaultLabel(for: code, vendorId: display.vendorId)
    }

    var statusSummary: String {
        if isProbing && !hasProbedOnce {
            return "正在探测 DDC/CI…"
        }
        switch controlTier {
        case .builtinDisplayServices:
            return "Apple 原生亮度控制"
        case .smartMonitor:
            return "智能显示器"
        case .hardwareDdc:
            if capabilities.isBlindWriteBrightness {
                return "DDC/CI 硬件控制（盲写）"
            }
            return "DDC/CI 硬件控制"
        case .softwareGamma:
            return settings.forceSoftwareGamma ? "软件调光模式（手动）" : "软件调光模式"
        case .alphaOverlay:
            if settings.forceAlphaOverlay {
                return "软件遮罩模式（手动）"
            }
            if alphaOverlayTriggerReasons.contains(.edrOrHdrActive) {
                return "软件遮罩模式（HDR/EDR）"
            }
            return "软件遮罩模式"
        }
    }

    var shortBadgeText: String {
        if isProbing && !hasProbedOnce {
            return "探测中"
        }
        switch controlTier {
        case .builtinDisplayServices:
            return "原生控光"
        case .smartMonitor:
            return "智能屏"
        case .hardwareDdc:
            return capabilities.isBlindWriteBrightness ? "DDC 盲写" : "DDC/CI"
        case .softwareGamma:
            return "软件调光"
        case .alphaOverlay:
            return "软件遮罩"
        }
    }

    var canHandleBrightnessKey: Bool {
        display.isActive && DisplayBackendClassifier.shouldInterceptBrightnessKeys(tier: controlTier, display: display)
    }

    var canHandleVolumeKey: Bool {
        display.isActive && DisplayBackendClassifier.shouldInterceptVolumeKeys(
            tier: controlTier,
            capabilities: capabilities,
            settings: settings
        )
    }

    // MARK: - 生命周期与异步 DDC 探测

    func updateDisplay(_ newDisplay: SystemDisplayInfo) {
        let becameActive = !display.isActive && newDisplay.isActive
        display = newDisplay
        if controlTier == .alphaOverlay {
            AlphaDimmingOverlayManager.shared.syncOverlayFrames()
        }
        if becameActive && !isProbing {
            startProbe(force: false)
        }
        onStateChange?()
    }

    func startProbe(force: Bool = false) {
        guard display.isPhysicalExternal else { return }
        if isProbing && !force { return }

        probeGeneration &+= 1
        let gen = probeGeneration
        let snapshot = display
        let prevAnchored = settings.lastAnchoredLocalInputCode
        let rememberedBrightness = settings.lastRememberedBrightnessPercent
        let rememberedContrast = settings.lastRememberedContrastPercent

        isProbing = true
        lastError = nil
        onStateChange?()

        DispatchQueue.global(qos: .utility).async { [weak self] in
            let transport = DdcDriverMac.openTransport(for: snapshot)
            let probeQueue: DdcSyncQueue?
            let probeResult: DdcProbeResult

            if let transport {
                let queue = DdcSyncQueue(
                    transport: transport,
                    timing: .default,
                    label: "midisplay.ddc.\(snapshot.id)"
                )
                probeQueue = queue
                probeResult = DdcDriverMac.probe(
                    display: snapshot,
                    queue: queue,
                    previouslyAnchoredCode: prevAnchored,
                    rememberedBrightnessPercent: rememberedBrightness,
                    rememberedContrastPercent: rememberedContrast
                )
            } else {
                probeQueue = nil
                let anchor = DdcLocalPortAnchor.build(
                    vendorId: snapshot.vendorId,
                    modelId: snapshot.modelId,
                    serialNumber: snapshot.serialNumber,
                    observedVcp60: nil,
                    previouslyAnchoredCode: prevAnchored,
                    transportFamily: snapshot.transportFamily
                )
                probeResult = DdcProbeResult(
                    displayId: snapshot.id,
                    hasI2CTransport: false,
                    capabilities: .none,
                    initialBrightnessPercent: nil,
                    initialVolumePercent: nil,
                    initialMuted: nil,
                    localPortAnchor: anchor
                )
            }

            Task { @MainActor [weak self] in
                guard let self, self.probeGeneration == gen else {
                    probeQueue?.cancel()
                    return
                }
                self.ddcQueue?.cancel()
                self.ddcQueue = nil
                self.applyProbeResult(probeResult, queue: probeQueue)
            }
        }
    }

    private func applyProbeResult(_ result: DdcProbeResult, queue: DdcSyncQueue?) {
        isProbing = false
        hasProbedOnce = true
        lastProbeResult = result
        capabilities = result.capabilities

        if let anchored = result.localPortAnchor.anchoredLocalInputCode {
            anchoredLocalInputCode = anchored
            currentInputCode = anchored
            currentInputSpec = DdcInputPortSpec(value: anchored)
            if settings.lastAnchoredLocalInputCode != anchored {
                settings.lastAnchoredLocalInputCode = anchored
                settingsStore.save(settings)
            }
        }

        let edrHeadroom = AlphaDimmingOverlayManager.maximumEdrComponentValue(for: display.id)
        let displayServicesAvailable = BuiltinDisplayServicesDriver.isBuiltinOrAppleNativeBrightnessDisplay(display)
            && BuiltinDisplayServicesDriver.shared.probeBrightnessControl(for: display.id) != nil

        let resolvedTier = DisplayBackendClassifier.classifyTier(
            display: display,
            probeResult: result,
            userForceSoftwareGamma: settings.forceSoftwareGamma,
            userForceAlphaOverlay: settings.forceAlphaOverlay,
            maximumEdrComponentValue: edrHeadroom,
            gammaWriteFailed: false,
            displayServicesAvailable: displayServicesAvailable,
            allowSmartFallback: true
        )
        controlTier = resolvedTier
        backendKind = resolvedTier.legacyBackendKind ?? .softwareGamma

        switch resolvedTier {
        case .builtinDisplayServices:
            queue?.cancel()
            ddcQueue = nil
            alphaOverlayTriggerReasons = []
            SoftwareGammaDimmer.shared.restore(displayId: display.id)
            AlphaDimmingOverlayManager.shared.restore(displayId: display.id)
            if let nativePct = BuiltinDisplayServicesDriver.shared.readBrightnessPercent(for: display.id) {
                lastKnownBrightness = nativePct
                brightness = Double(nativePct)
                isScreenOff = (nativePct == 0)
            }
            AppLogger.shared.info(
                "[\(displayName)] 启用 Tier 0 DisplayServices 原生控光 (brightness=\(lastKnownBrightness), edid=\(edidDisplayKey))",
                category: .ddc
            )

        case .hardwareDdc:
            if let queue {
                ddcQueue = queue
                queue.onPersistentWriteFailure = { [weak self] failures in
                    Task { @MainActor [weak self] in
                        self?.handlePersistentDdcWriteFailure(count: failures)
                    }
                }
            }
            alphaOverlayTriggerReasons = []
            // 若此前使用软件 Gamma 或遮罩调暗过，切回硬件 DDC 前先还原
            SoftwareGammaDimmer.shared.restore(displayId: display.id)
            AlphaDimmingOverlayManager.shared.restore(displayId: display.id)

            var settingsChanged = false
            if let b = result.initialBrightnessPercent {
                let clamped = min(max(b, 0), 100)
                lastKnownBrightness = clamped
                brightness = Double(clamped)
                isScreenOff = (clamped == 0)
                if settings.lastRememberedBrightnessPercent != clamped {
                    settings.lastRememberedBrightnessPercent = clamped
                    settingsChanged = true
                }
            }
            if let c = result.initialContrastPercent {
                let clamped = min(max(c, 0), 100)
                lastKnownContrast = clamped
                contrast = Double(clamped)
                if settings.lastRememberedContrastPercent != clamped {
                    settings.lastRememberedContrastPercent = clamped
                    settingsChanged = true
                }
            }
            if settingsChanged {
                settingsStore.save(settings)
            }
            if let v = result.initialVolumePercent {
                let clamped = min(max(v, 0), 100)
                lastKnownVolume = clamped
                volume = Double(clamped)
            }
            let muted = result.initialMuted ?? false
            isMuted = muted
            muteState = DdcAudioMuteState(
                supportsMuteVcp: result.capabilities.supportsMuteVcp,
                isMuted: muted,
                lastVolumePercent: lastKnownVolume,
                preMuteVolumePercent: max(1, lastKnownVolume)
            )
            AppLogger.shared.info(
                "[\(displayName)] DDC/CI 探测成功: brightness=\(result.initialBrightnessPercent.map(String.init) ?? "-") (max=\(result.capabilities.brightnessMax), readable=\(result.capabilities.isBrightnessReadable), blind=\(result.capabilities.isBlindWriteBrightness)), contrast=\(result.capabilities.supportsContrast ? (result.initialContrastPercent.map(String.init) ?? "-") : "no"), volume=\(result.capabilities.supportsVolume), muteVcp=\(result.capabilities.supportsMuteVcp), input=\(result.capabilities.supportsInputSwitch), anchor=\(anchoredLocalInputCode.map { String(format: "0x%02X", $0) } ?? "nil"), edid=\(edidDisplayKey)",
                category: .ddc
            )

        case .softwareGamma:
            queue?.cancel()
            ddcQueue = nil
            alphaOverlayTriggerReasons = []
            AlphaDimmingOverlayManager.shared.restore(displayId: display.id)
            if let existingGamma = SoftwareGammaDimmer.shared.currentBrightness(for: display.id) {
                lastKnownBrightness = existingGamma
                brightness = Double(existingGamma)
                isScreenOff = (existingGamma == 0)
            } else {
                lastKnownBrightness = 100
                brightness = 100
                isScreenOff = false
            }
            AppLogger.shared.info(
                "[\(displayName)] 启用 Tier 3 软件调光模式 (hasI2C=\(result.hasI2CTransport), forceGamma=\(settings.forceSoftwareGamma), edid=\(edidDisplayKey))",
                category: .ddc
            )

        case .alphaOverlay:
            queue?.cancel()
            ddcQueue = nil
            SoftwareGammaDimmer.shared.restore(displayId: display.id)
            alphaOverlayTriggerReasons = AlphaDimmingPolicy.triggerReasons(
                maximumExtendedDynamicRangeColorComponentValue: edrHeadroom,
                gammaWriteFailed: false,
                isVirtualOrDisplayLink: AlphaDimmingPolicy.isVirtualOrDisplayLink(display),
                userForced: settings.forceAlphaOverlay
            )
            if let existingOverlay = AlphaDimmingOverlayManager.shared.currentBrightness(for: display.id) {
                lastKnownBrightness = existingOverlay
                brightness = Double(existingOverlay)
                isScreenOff = (AlphaDimmingOverlayManager.shared.currentAlpha(for: display.id) >= AlphaDimmingPolicy.softOffAlpha - 0.001)
            } else {
                lastKnownBrightness = 100
                brightness = 100
                isScreenOff = false
            }
            AppLogger.shared.info(
                "[\(displayName)] 启用 Tier 4 软件遮罩模式 (edr=\(String(format: "%.2f", edrHeadroom)), reasons=\(alphaOverlayTriggerReasons.map(\.rawValue).joined(separator: ",")), edid=\(edidDisplayKey))",
                category: .ddc
            )

        case .smartMonitor:
            queue?.cancel()
            ddcQueue = nil
            alphaOverlayTriggerReasons = []
        }

        onStateChange?()
    }

    private func handlePersistentDdcWriteFailure(count: Int) {
        guard backendKind == .ddc else { return }
        AppLogger.shared.warning(
            "[\(displayName)] DDC/CI 连续写入失败 \(count) 次，自动降级至软件调光模式",
            category: .ddc
        )
        backendKind = .softwareGamma
        let current = min(max(lastKnownBrightness, 0), 100)
        let edrHeadroom = AlphaDimmingOverlayManager.maximumEdrComponentValue(for: display.id)
        let gammaRes = SoftwareGammaDimmer.shared.setBrightnessWithResult(current, for: display.id, edrHeadroom: edrHeadroom)
        if gammaRes.shouldFallbackToAlphaOverlay {
            degradeSoftwareGammaToAlphaOverlay(
                targetBrightness: current,
                isSoftScreenOff: isScreenOff,
                edrHeadroom: edrHeadroom,
                gammaResult: gammaRes
            )
            lastError = "DDC/CI 硬件写入无响应，已自动切换为软件遮罩模式"
        } else {
            controlTier = .softwareGamma
            alphaOverlayTriggerReasons = []
            lastError = "DDC/CI 硬件写入无响应，已自动切换为软件调光模式"
        }
        onStateChange?()
    }

    private func degradeSoftwareGammaToAlphaOverlay(
        targetBrightness: Int,
        isSoftScreenOff: Bool,
        edrHeadroom: Double,
        gammaResult: SoftwareGammaApplyResult
    ) {
        SoftwareGammaDimmer.shared.restore(displayId: display.id)
        controlTier = .alphaOverlay
        backendKind = .softwareGamma
        let gammaFailed: Bool
        switch gammaResult {
        case .captureFailed, .writeFailed:
            gammaFailed = true
        case .applied, .rejectedBuiltin, .blockedByEdrOrHdr:
            gammaFailed = false
        }
        alphaOverlayTriggerReasons = AlphaDimmingPolicy.triggerReasons(
            maximumExtendedDynamicRangeColorComponentValue: edrHeadroom,
            gammaWriteFailed: gammaFailed,
            isVirtualOrDisplayLink: AlphaDimmingPolicy.isVirtualOrDisplayLink(display),
            userForced: settings.forceAlphaOverlay
        )
        _ = AlphaDimmingOverlayManager.shared.setBrightness(
            targetBrightness,
            for: display.id,
            isSoftScreenOff: isSoftScreenOff
        )
        AppLogger.shared.info(
            "[\(displayName)] Tier 3 软件 Gamma 不可用（\(gammaResult)），已无缝降级至 Tier 4 点击穿透黑色遮罩模式",
            category: .ddc
        )
        onStateChange?()
    }

    func refresh() {
        startProbe(force: true)
    }

    func stop() {
        probeGeneration &+= 1
        stopHoldCountdownTimer()
        brightnessStateMachine.reset()
        brightnessAccelerator.reset()
        volumeAccelerator.reset()
        ddcQueue?.cancel()
        ddcQueue = nil
        if ddcBlankedForScreenOff {
            DisplayBlankingTransfer.restore(displayId: display.id)
            ddcBlankedForScreenOff = false
        }
        SoftwareGammaDimmer.shared.restore(displayId: display.id)
        AlphaDimmingOverlayManager.shared.restore(displayId: display.id)
    }

    func cancelActiveDrags() {
        isDraggingBrightness = false
        isDraggingContrast = false
        isDraggingVolume = false
    }

    // MARK: - 设置项更新（持久化）

    func setCustomName(_ name: String) {
        settings.customName = name
        settingsStore.save(settings)
        onStateChange?()
    }

    func setForceSoftwareGamma(_ forced: Bool) {
        guard settings.forceSoftwareGamma != forced else { return }
        settings.forceSoftwareGamma = forced
        if forced {
            settings.forceAlphaOverlay = false
        }
        settingsStore.save(settings)

        if forced {
            backendKind = .softwareGamma
            AlphaDimmingOverlayManager.shared.restore(displayId: display.id)
            if ddcBlankedForScreenOff {
                DisplayBlankingTransfer.restore(displayId: display.id)
                ddcBlankedForScreenOff = false
            }
            let current = min(max(lastKnownBrightness, 0), 100)
            let edr = AlphaDimmingOverlayManager.maximumEdrComponentValue(for: display.id)
            let res = SoftwareGammaDimmer.shared.setBrightnessWithResult(current, for: display.id, edrHeadroom: edr)
            if res.shouldFallbackToAlphaOverlay {
                degradeSoftwareGammaToAlphaOverlay(
                    targetBrightness: current,
                    isSoftScreenOff: isScreenOff,
                    edrHeadroom: edr,
                    gammaResult: res
                )
            } else {
                controlTier = .softwareGamma
                alphaOverlayTriggerReasons = []
                onStateChange?()
            }
        } else {
            SoftwareGammaDimmer.shared.restore(displayId: display.id)
            if !settings.forceAlphaOverlay {
                AlphaDimmingOverlayManager.shared.restore(displayId: display.id)
            }
            if !settings.forceAlphaOverlay, let probe = lastProbeResult, probe.ddcBrightnessAvailable, ddcQueue != nil {
                backendKind = .ddc
                controlTier = .hardwareDdc
                alphaOverlayTriggerReasons = []
                commitBrightness(lastKnownBrightness)
                onStateChange?()
            } else {
                startProbe(force: true)
            }
        }
    }

    /// 一键降级/退出 Tier 4 点击穿透黑色 Alpha 遮罩调光模式
    func setForceAlphaOverlay(_ forced: Bool) {
        guard settings.forceAlphaOverlay != forced else { return }
        settings.forceAlphaOverlay = forced
        settingsStore.save(settings)

        if forced {
            if ddcBlankedForScreenOff {
                DisplayBlankingTransfer.restore(displayId: display.id)
                ddcBlankedForScreenOff = false
            }
            SoftwareGammaDimmer.shared.restore(displayId: display.id)
            backendKind = .softwareGamma
            controlTier = .alphaOverlay
            let edr = AlphaDimmingOverlayManager.maximumEdrComponentValue(for: display.id)
            alphaOverlayTriggerReasons = AlphaDimmingPolicy.triggerReasons(
                maximumExtendedDynamicRangeColorComponentValue: edr,
                gammaWriteFailed: false,
                isVirtualOrDisplayLink: AlphaDimmingPolicy.isVirtualOrDisplayLink(display),
                userForced: true
            )
            let current = min(max(lastKnownBrightness, 0), 100)
            _ = AlphaDimmingOverlayManager.shared.setBrightness(
                current,
                for: display.id,
                isSoftScreenOff: isScreenOff
            )
            onStateChange?()
        } else {
            AlphaDimmingOverlayManager.shared.restore(displayId: display.id)
            alphaOverlayTriggerReasons = []
            if !settings.forceSoftwareGamma, let probe = lastProbeResult, probe.ddcBrightnessAvailable, ddcQueue != nil {
                backendKind = .ddc
                controlTier = .hardwareDdc
                commitBrightness(lastKnownBrightness)
                onStateChange?()
            } else {
                startProbe(force: true)
            }
        }
    }

    func setCaptureVolumeKeys(_ enabled: Bool) {
        guard settings.captureVolumeKeys != enabled else { return }
        settings.captureVolumeKeys = enabled
        settingsStore.save(settings)
        onStateChange?()
    }

    func addOrUpdateCustomInputPort(code: UInt16, label: String) {
        addOrUpdateCustomInputPort(spec: DdcInputPortSpec(value: code), label: label)
    }

    func addOrUpdateCustomInputPort(spec: DdcInputPortSpec, label: String) {
        let trimmed = label.trimmingCharacters(in: .whitespacesAndNewlines)
        let finalLabel = trimmed.isEmpty
            ? DdcInputPresetCatalog.defaultLabel(for: spec, vendorId: display.vendorId)
            : trimmed
        if spec.isStandardInputVcp {
            settings.hiddenPresetCodes.removeAll { $0 == spec.value }
        }
        if let idx = settings.customInputPorts.firstIndex(where: { $0.spec == spec }) {
            settings.customInputPorts[idx].label = finalLabel
        } else {
            settings.customInputPorts.append(DdcCustomInputPort(spec: spec, label: finalLabel))
        }
        settingsStore.save(settings)
        onStateChange?()
    }

    func removeInputPort(code: UInt16) {
        removeInputPort(spec: DdcInputPortSpec(value: code))
    }

    func removeInputPort(spec: DdcInputPortSpec) {
        settings.customInputPorts.removeAll { $0.spec == spec }
        if spec.isStandardInputVcp && !settings.hiddenPresetCodes.contains(spec.value) {
            settings.hiddenPresetCodes.append(spec.value)
        }
        settingsStore.save(settings)
        onStateChange?()
    }

    func resetInputPortsToDefault() {
        settings.customInputPorts.removeAll()
        settings.hiddenPresetCodes.removeAll()
        settingsStore.save(settings)
        onStateChange?()
    }

    // MARK: - 亮度调节（面板滑块 + 键盘 F1/F2 + 3 秒长按软熄屏）

    func beginBrightnessDrag() {
        isDraggingBrightness = true
    }

    func previewBrightness(_ value: Int) {
        let target = min(max(value, 1), 100)
        exitScreenOffIfNeeded(newBrightness: target)
        lastKnownBrightness = target
        brightness = Double(target)
        isScreenOff = false
        commitBrightness(target)
    }

    func setBrightness(_ value: Int) {
        isDraggingBrightness = false
        let target = min(max(value, 1), 100)
        exitScreenOffIfNeeded(newBrightness: target)
        lastKnownBrightness = target
        brightness = Double(target)
        isScreenOff = false
        persistRememberedBrightness(target)
        commitBrightness(target)
    }

    private func persistRememberedBrightness(_ percent: Int) {
        let clamped = min(max(percent, 1), 100)
        if settings.lastRememberedBrightnessPercent != clamped {
            settings.lastRememberedBrightnessPercent = clamped
            settingsStore.save(settings)
        }
    }

    // MARK: - 硬件对比度调节（VCP 0x12）

    func beginContrastDrag() {
        isDraggingContrast = true
    }

    func previewContrast(_ value: Int) {
        guard supportsContrast else { return }
        let target = min(max(value, 0), 100)
        lastKnownContrast = target
        contrast = Double(target)
        ddcQueue?.enqueueSetContrast(percent: target)
    }

    func setContrast(_ value: Int) {
        isDraggingContrast = false
        guard supportsContrast else { return }
        let target = min(max(value, 0), 100)
        lastKnownContrast = target
        contrast = Double(target)
        if settings.lastRememberedContrastPercent != target {
            settings.lastRememberedContrastPercent = target
            settingsStore.save(settings)
        }
        ddcQueue?.enqueueSetContrast(percent: target)
    }

    private func exitScreenOffIfNeeded(newBrightness: Int) {
        let action = brightnessStateMachine.handle(
            .externalBacklightChanged(newBrightness),
            currentBacklight: lastKnownBrightness
        )
        if case .cancelHoldCountdown = action {
            stopHoldCountdownTimer()
            VolumeHUDController.shared.hideImmediately()
        }
        if ddcBlankedForScreenOff {
            DisplayBlankingTransfer.restore(displayId: display.id)
            ddcBlankedForScreenOff = false
        }
    }

    private func nextKeyboardBrightnessStep(direction: Int, isRepeat: Bool) -> Int? {
        guard let rawStep = brightnessAccelerator.nextStep(direction: direction, isRepeat: isRepeat) else {
            return nil
        }
        switch rawStep {
        case 1: return 5
        case 2: return 8
        default: return 12
        }
    }

    func handleBrightnessKeyPressed(direction: Int, isRepeat: Bool, displayId hudDisplayId: CGDirectDisplayID?) {
        guard canHandleBrightnessKey else { return }
        let previous = lastKnownBrightness
        let event: BrightnessScreenOffStateMachine.Event = direction > 0
            ? .upPressed(isRepeat: isRepeat)
            : .downPressed(isRepeat: isRepeat)
        let action = brightnessStateMachine.handle(
            event,
            currentBacklight: previous,
            nextStep: { [self] dir, rep in
                self.nextKeyboardBrightnessStep(direction: dir, isRepeat: rep)
            }
        )
        applyBrightnessStateMachineAction(
            action,
            previousBrightness: previous,
            displayId: hudDisplayId ?? display.id
        )
    }

    func handleBrightnessKeyReleased(direction: Int) {
        let previous = lastKnownBrightness
        let event: BrightnessScreenOffStateMachine.Event = direction > 0
            ? .upReleased
            : .downReleased
        let action = brightnessStateMachine.handle(event, currentBacklight: previous)
        applyBrightnessStateMachineAction(
            action,
            previousBrightness: previous,
            displayId: holdCountdownDisplayId ?? display.id
        )
    }

    func cancelBrightnessHoldCountdownIfNeeded() {
        guard brightnessStateMachine.isHoldingForScreenOff else { return }
        let hudId = holdCountdownDisplayId ?? display.id
        stopHoldCountdownTimer()
        brightnessStateMachine.reset()
        VolumeHUDController.shared.showBrightness(
            monitorName: displayName,
            brightness: max(1, lastKnownBrightness),
            targetDisplayId: hudId
        )
    }

    private func applyBrightnessStateMachineAction(
        _ action: BrightnessScreenOffStateMachine.Action,
        previousBrightness: Int,
        displayId targetDisplayId: CGDirectDisplayID
    ) {
        switch action {
        case .none:
            break

        case .setBacklight(let target, let showHUD):
            stopHoldCountdownTimer()
            let isWake = (previousBrightness == 0 && target >= 1)
            if isWake {
                brightnessAccelerator.reset()
                if ddcBlankedForScreenOff {
                    DisplayBlankingTransfer.restore(displayId: display.id)
                    ddcBlankedForScreenOff = false
                }
            }
            lastKnownBrightness = target
            isScreenOff = (target == 0)
            brightness = Double(target)
            if showHUD {
                VolumeHUDController.shared.showBrightness(
                    monitorName: displayName,
                    brightness: max(1, target),
                    targetDisplayId: targetDisplayId
                )
            }
            if isWake || target != previousBrightness {
                commitBrightness(target)
            }

        case .startHoldCountdown(let duration):
            brightnessAccelerator.reset()
            startHoldCountdownTimer(duration: duration, displayId: targetDisplayId)

        case .cancelHoldCountdown(let restoreHUDAtOne):
            let hudId = holdCountdownDisplayId ?? targetDisplayId
            stopHoldCountdownTimer()
            if restoreHUDAtOne {
                VolumeHUDController.shared.showBrightness(
                    monitorName: displayName,
                    brightness: 1,
                    targetDisplayId: hudId
                )
            }

        case .enterScreenOff:
            stopHoldCountdownTimer()
            brightnessAccelerator.reset()
            enterSoftScreenOff()
        }
    }

    private func enterSoftScreenOff() {
        VolumeHUDController.shared.hideImmediately()
        lastKnownBrightness = 0
        isScreenOff = true
        brightness = 0
        switch controlTier {
        case .builtinDisplayServices:
            BuiltinDisplayServicesDriver.shared.writeBrightnessPercent(0, for: display.id)
        case .hardwareDdc:
            if DisplayBlankingTransfer.blank(displayId: display.id) {
                ddcBlankedForScreenOff = true
            }
            ddcQueue?.enqueueSetNormalized(code: DdcVcpCode.luminance, percent: 0)
        case .softwareGamma:
            let edr = AlphaDimmingOverlayManager.maximumEdrComponentValue(for: display.id)
            let res = SoftwareGammaDimmer.shared.setBrightnessWithResult(0, for: display.id, edrHeadroom: edr)
            if res.shouldFallbackToAlphaOverlay {
                degradeSoftwareGammaToAlphaOverlay(
                    targetBrightness: 0,
                    isSoftScreenOff: true,
                    edrHeadroom: edr,
                    gammaResult: res
                )
            }
        case .alphaOverlay:
            _ = AlphaDimmingOverlayManager.shared.setSoftScreenOff(for: display.id)
        case .smartMonitor:
            break
        }
    }

    private func commitBrightness(_ percent: Int) {
        let clamped = min(max(percent, 0), 100)
        switch controlTier {
        case .builtinDisplayServices:
            BuiltinDisplayServicesDriver.shared.writeBrightnessPercent(clamped, for: display.id)
        case .hardwareDdc:
            ddcQueue?.enqueueSetNormalized(code: DdcVcpCode.luminance, percent: clamped)
        case .softwareGamma:
            let edr = AlphaDimmingOverlayManager.maximumEdrComponentValue(for: display.id)
            let res = SoftwareGammaDimmer.shared.setBrightnessWithResult(clamped, for: display.id, edrHeadroom: edr)
            if res.shouldFallbackToAlphaOverlay {
                degradeSoftwareGammaToAlphaOverlay(
                    targetBrightness: clamped,
                    isSoftScreenOff: false,
                    edrHeadroom: edr,
                    gammaResult: res
                )
            }
        case .alphaOverlay:
            _ = AlphaDimmingOverlayManager.shared.setBrightness(
                clamped,
                for: display.id,
                isSoftScreenOff: false
            )
        case .smartMonitor:
            break
        }
    }

    private func startHoldCountdownTimer(duration: TimeInterval, displayId targetDisplayId: CGDirectDisplayID) {
        stopHoldCountdownTimer()
        let effective = max(duration, 0.1)
        holdCountdownDuration = effective
        holdCountdownStartedAt = ProcessInfo.processInfo.systemUptime
        holdCountdownDisplayId = targetDisplayId

        VolumeHUDController.shared.showHoldToScreenOff(
            monitorName: displayName,
            remainingSeconds: max(1, Int(ceil(effective))),
            progress: 1.0,
            targetDisplayId: targetDisplayId
        )

        let timer = Timer(timeInterval: 0.05, repeats: true) { [weak self] _ in
            Task { @MainActor [weak self] in
                self?.tickHoldCountdown()
            }
        }
        RunLoop.main.add(timer, forMode: .common)
        holdCountdownTimer = timer
    }

    private func tickHoldCountdown() {
        guard brightnessStateMachine.isHoldingForScreenOff,
              let startedAt = holdCountdownStartedAt else {
            stopHoldCountdownTimer()
            return
        }
        let elapsed = ProcessInfo.processInfo.systemUptime - startedAt
        let remaining = max(0, holdCountdownDuration - elapsed)
        if remaining <= 0.001 {
            let previous = lastKnownBrightness
            let targetId = holdCountdownDisplayId ?? display.id
            let action = brightnessStateMachine.handle(.holdTimerCompleted, currentBacklight: previous)
            applyBrightnessStateMachineAction(action, previousBrightness: previous, displayId: targetId)
            return
        }
        VolumeHUDController.shared.showHoldToScreenOff(
            monitorName: displayName,
            remainingSeconds: max(1, Int(ceil(remaining))),
            progress: CGFloat(remaining / max(holdCountdownDuration, 0.01)),
            targetDisplayId: holdCountdownDisplayId ?? display.id
        )
    }

    private func stopHoldCountdownTimer() {
        holdCountdownTimer?.invalidate()
        holdCountdownTimer = nil
        holdCountdownStartedAt = nil
        holdCountdownDisplayId = nil
    }

    // MARK: - 音频音量与静音控制（DDC VCP 0x62 / 0x8D + 音量归零软静音回退）

    func beginVolumeDrag() {
        isDraggingVolume = true
    }

    func previewVolume(_ value: Int) {
        guard backendKind == .ddc, capabilities.supportsVolume else { return }
        applyVolumePercent(value, unmuteIfNeeded: true)
    }

    func setVolume(_ value: Int) {
        isDraggingVolume = false
        guard backendKind == .ddc, capabilities.supportsVolume else { return }
        applyVolumePercent(value, unmuteIfNeeded: true)
    }

    func toggleMute() {
        guard backendKind == .ddc, capabilities.supportsVolume else { return }
        let cmd = muteState.toggleMute()
        switch cmd {
        case .writeMuteVcp(let raw, let nextMuted):
            isMuted = nextMuted
            ddcQueue?.enqueueSetVcp(code: DdcVcpCode.audioMute, rawValue: raw)
        case .writeVolumePercent(let targetPct, let nextMuted):
            isMuted = nextMuted
            lastKnownVolume = targetPct
            volume = Double(targetPct)
            ddcQueue?.enqueueSetNormalized(code: DdcVcpCode.audioVolume, percent: targetPct)
        }
    }

    func handleVolumeKeyAction(_ action: VolumeKeyAction, displayId hudDisplayId: CGDirectDisplayID?) {
        guard canHandleVolumeKey else { return }
        let targetHud = hudDisplayId ?? display.id
        switch action {
        case .volumeUp(let isRepeat):
            guard let step = volumeAccelerator.nextStep(direction: 1, isRepeat: isRepeat) else { return }
            let base = (isMuted && !capabilities.supportsMuteVcp) ? muteState.preMuteVolumePercent : lastKnownVolume
            let target = min(100, base + max(step * 2, 2))
            applyVolumePercent(target, unmuteIfNeeded: true)
            VolumeHUDController.shared.show(
                monitorName: displayName,
                volume: target,
                maxVolume: 100,
                isMuted: false,
                targetDisplayId: targetHud
            )

        case .volumeDown(let isRepeat):
            guard let step = volumeAccelerator.nextStep(direction: -1, isRepeat: isRepeat) else { return }
            let base = (isMuted && !capabilities.supportsMuteVcp) ? muteState.preMuteVolumePercent : lastKnownVolume
            let target = max(0, base - max(step * 2, 2))
            applyVolumePercent(target, unmuteIfNeeded: target > 0)
            VolumeHUDController.shared.show(
                monitorName: displayName,
                volume: target,
                maxVolume: 100,
                isMuted: isMuted || target == 0,
                targetDisplayId: targetHud
            )

        case .mute:
            volumeAccelerator.reset()
            toggleMute()
            VolumeHUDController.shared.show(
                monitorName: displayName,
                volume: lastKnownVolume,
                maxVolume: 100,
                isMuted: isMuted,
                targetDisplayId: targetHud
            )

        case .brightnessUp, .brightnessDown, .brightnessUpReleased, .brightnessDownReleased:
            break
        }
    }

    func resetVolumeAccelerator() {
        volumeAccelerator.reset()
    }

    private func applyVolumePercent(_ value: Int, unmuteIfNeeded: Bool) {
        let clamped = min(max(value, 0), 100)
        let wasMuted = isMuted
        lastKnownVolume = clamped
        volume = Double(clamped)
        muteState.updateObservedVolume(clamped)

        if unmuteIfNeeded && wasMuted && clamped > 0 {
            isMuted = false
            muteState.isMuted = false
            if capabilities.supportsMuteVcp {
                ddcQueue?.enqueueSetVcp(code: DdcVcpCode.audioMute, rawValue: DdcMuteCommandValue.unmute)
            }
        } else if clamped == 0 && !capabilities.supportsMuteVcp {
            isMuted = true
            muteState.isMuted = true
        }

        ddcQueue?.enqueueSetNormalized(code: DdcVcpCode.audioVolume, percent: clamped)
    }

    // MARK: - 信号源切换（VCP 0x60 / 16-bit / LG 0xF4 专有二元组，支持本机直写与对端接力）

    private static func isDdcWriteSucceeded(_ outcome: DdcWriteOutcome) -> Bool {
        switch outcome {
        case .succeeded:
            return true
        case .superseded, .failed:
            return false
        }
    }

    @discardableResult
    func switchInputSource(to code: UInt16, completion: ((Bool) -> Void)? = nil) -> Bool {
        let resolvedSpec: DdcInputPortSpec
        if let standardCustom = settings.customInputPorts.first(where: { $0.vcpOpcode == DdcVcpCode.inputSource && $0.code == code }) {
            resolvedSpec = standardCustom.spec
        } else if let custom = settings.customInputPorts.first(where: { $0.code == code }) {
            resolvedSpec = custom.spec
        } else {
            resolvedSpec = DdcInputPortSpec(value: code)
        }
        return switchInputSource(to: resolvedSpec, completion: completion)
    }

    @discardableResult
    func switchInputSource(to spec: DdcInputPortSpec, completion: ((Bool) -> Void)? = nil) -> Bool {
        guard backendKind == .ddc, let ddcQueue else { return false }
        lastSwitchedInputCode = spec.value
        lastSwitchedInputSpec = spec
        currentInputCode = spec.value
        currentInputSpec = spec
        AppLogger.shared.info(
            "[\(displayName)] DDC/CI 切源 \(spec.displayCodeString) (anchor=\(anchoredLocalInputCode.map { String(format: "0x%02X", $0) } ?? "nil"))",
            category: .ddc
        )
        ddcQueue.enqueueSetInputPort(spec) { outcome in
            guard let completion else { return }
            let ok = Self.isDdcWriteSucceeded(outcome)
            DispatchQueue.main.async {
                completion(ok)
            }
        }
        onStateChange?()
        return true
    }

    /// 只要持有活跃 I2C DDC 队列即可接力切源（兼容只写 VCP 0x60 与 Alpha 遮罩模式显示器）
    var canExecuteRelayInputSwitch: Bool { ddcQueue != nil }

    /// 供 Peer Link `DdcRelayRequest` 调用：只要本机持有活跃 I2C 队列即可执行切源（兼容 0x60 与自定义 16-bit/0xF4 规格）。
    @discardableResult
    func executeRelayInputSwitch(to code: UInt16, completion: ((Bool) -> Void)? = nil) -> Bool {
        executeRelayInputSwitch(to: DdcInputPortSpec(value: code), completion: completion)
    }

    @discardableResult
    func executeRelayInputSwitch(to spec: DdcInputPortSpec, completion: ((Bool) -> Void)? = nil) -> Bool {
        guard display.isActive, let ddcQueue else { return false }
        lastSwitchedInputCode = spec.value
        lastSwitchedInputSpec = spec
        currentInputCode = spec.value
        currentInputSpec = spec
        AppLogger.shared.info(
            "[\(displayName)] 执行对端 DDC 切源接力 \(spec.displayCodeString)",
            category: .peer
        )
        ddcQueue.enqueueSetInputPort(spec) { outcome in
            guard let completion else { return }
            let ok = Self.isDdcWriteSucceeded(outcome)
            DispatchQueue.main.async {
                completion(ok)
            }
        }
        onStateChange?()
        return true
    }

    // MARK: - 确定性 UUID（按稳定 displayKey 派生）

    private static func stableUUID(for key: String) -> UUID {
        // 使用 FNV-1a 128-bit 变体将稳定键映射到 RFC 4122 UUID v4/v5 形式
        var h1: UInt64 = 0xcbf29ce484222325
        var h2: UInt64 = 0x84222325cbf29ce4
        for byte in key.utf8 {
            h1 ^= UInt64(byte)
            h1 = h1 &* 0x100000001b3
            h2 ^= UInt64(byte) &+ 0x9e3779b97f4a7c15
            h2 = h2 &* 0x100000001b3
        }
        var bytes = [UInt8](repeating: 0, count: 16)
        for i in 0..<8 {
            bytes[i] = UInt8((h1 >> (i * 8)) & 0xFF)
            bytes[8 + i] = UInt8((h2 >> (i * 8)) & 0xFF)
        }
        bytes[6] = (bytes[6] & 0x0F) | 0x50
        bytes[8] = (bytes[8] & 0x3F) | 0x80
        return UUID(uuid: (
            bytes[0], bytes[1], bytes[2], bytes[3],
            bytes[4], bytes[5], bytes[6], bytes[7],
            bytes[8], bytes[9], bytes[10], bytes[11],
            bytes[12], bytes[13], bytes[14], bytes[15]
        ))
    }
}

extension ExternalDisplayController {
    // Serialized behind existing writes. Never issue a second independent I²C transaction.
    func gpuiRead(_ opcode: UInt8) async -> (raw: UInt16, percent: Int)? {
        guard let queue = ddcQueue else { return nil }
        return await Task.detached(priority: .utility) {
            guard case .reading(let reading) = queue.readVcpSync(code: opcode) else { return nil }
            return (reading.currentValue, reading.normalizedPercent)
        }.value
    }
}
