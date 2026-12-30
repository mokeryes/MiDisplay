import SwiftUI
import AppKit

/// 单台显示器控制器：
/// - 独立管理蓝牙（BLE）与无线 ADB 两条通道，互不互斥
/// - 通过 TransportRouter 依据实测 RTT 自动择优（延迟最低者为主通道），主通道异常时即时切换备用通道
/// - 独立维护该显示器的信号源、背光、音量与防抖写入队列
@MainActor
final class MonitorController: ObservableObject, Identifiable {
    let id: UUID

    @Published var profile: MonitorProfile
    @Published var bluetoothHealth = TransportHealth()
    @Published var adbHealth = TransportHealth()
    @Published var selection = TransportSelection() {
        didSet {
            if selection.isOnline != oldValue.isOnline {
                onOwnershipStateChange?()
            }
        }
    }

    @Published var bluetoothStatus: BleStatus = .stopped
    @Published var bluetoothError: String?
    @Published var adbMissing = false
    @Published var adbError: String?
    @Published var adbNeedsLocalNetwork = false

    @Published var currentSource: Int? {
        didSet {
            if currentSource != oldValue {
                onOwnershipStateChange?()
            }
        }
    }
    @Published private(set) var switchingTargetSource: Int? {
        didSet {
            if switchingTargetSource != oldValue {
                onOwnershipStateChange?()
            }
        }
    }
    @Published private(set) var supportedInputs: [Int]?
    @Published var volume: Double = 0
    @Published var volumeMax: Double = 100
    @Published var isMuted = false
    @Published private(set) var volumeRollbackRevision: Int = 0
    @Published var backlight: Double = 0
    @Published private(set) var isScreenOff = false
    @Published var pictureMode: PictureMode?
    @Published var rawPictureMode: Int?
    @Published var isHdr = false
    @Published var localDimming: LocalDimmingLevel?

    /// 仅当新值与当前值不等时写入 `@Published` 属性，避免稳态/离线轮询触发无意义的 `objectWillChange` 广播
    func setIfChanged<T: Equatable>(
        _ keyPath: ReferenceWritableKeyPath<MonitorController, T>,
        to value: T
    ) {
        if self[keyPath: keyPath] != value {
            self[keyPath: keyPath] = value
        }
    }

    var availableSourceItems: [SourceItem] {
        SourceItem.items(for: supportedInputs)
    }

    var online: Bool { selection.isOnline }
    var activeTransport: TransportKind? { selection.primary }
    var standbyTransport: TransportKind? { selection.standbyOnline }

    var onStateChange: (() -> Void)?
    /// 当影响异机分屏归属判定的核心状态（`currentSource` / `switchingTargetSource` / `portHostLockedPort` / `portHosts` / `selection.isOnline`）变化时触发
    var onOwnershipStateChange: (() -> Void)?
    var resolveLinkedDisplayId: (() -> CGDirectDisplayID?)?
    /// 当前真实映射到本机的白名单智能屏；nil = 此显示器未通过视频线连接到本机（仍可经 Wi-Fi ADB / BLE 无线控制）
    var resolveLinkedSmartDisplay: (() -> SystemDisplayInfo?)?
    /// 从在线 PeerLink 解析对端声明给本智能屏的端口归属（PeerLink 断连或无匹配时返回 nil）
    var resolvePeerSmartPortClaims: (() -> (peerHostId: String, claims: [PeerSmartPortClaim])?)?

    /// 异机自动软断开期间钉住的本机端口与物理链路身份，防止软关闭 DP/HDMI 输出期间误触发 Rule 1 清空端口租约
    struct AutoSoftDisconnectPin: Equatable {
        let localPort: Int
        let transportFamily: DisplayTransportFamily?
        let isConfirmedDpDownstream: Bool
    }
    var autoSoftDisconnectPin: AutoSoftDisconnectPin?
    var isAutoSoftDisconnected: Bool { autoSoftDisconnectPin != nil }

    // MARK: 端口 -> 主机 OS 租约同步状态（逻辑见 MonitorController+PortHost.swift）
    /// 各物理输入口当前连接的主机 OS（含本机已锁定端口，供输入源磁贴展示 Apple / Windows 标识）
    @Published var portHosts: [Int: ConnectedHostOS] = [:] {
        didSet {
            if portHosts != oldValue {
                onOwnershipStateChange?()
            }
        }
    }
    /// 当前由在线 PeerLink 对端声明占用的物理输入口集合（含对端软断开的 DP 口）
    @Published private(set) var peerClaimedPorts: Set<Int> = []

    func isPeerClaimedPort(_ sourceId: Int) -> Bool {
        peerClaimedPorts.contains(sourceId)
    }

    func updatePeerClaimedPorts(_ ports: Set<Int>) {
        if peerClaimedPorts != ports {
            peerClaimedPorts = ports
        }
    }
    var portHostLockedPort: Int? {
        didSet {
            if portHostLockedPort != oldValue {
                onOwnershipStateChange?()
            }
        }
    }
    var portHostBleLeases: [PortHostLease]?
    var portHostBlePlugged: Set<Int>?
    var portHostAdbSnapshot: PortHostAdbSnapshot?
    var portHostBleUnsupported = false
    var portHostNeedsApkUpgrade = false
    var portHostLastClaimAt = Date.distantPast
    var portHostLastClearAt = Date.distantPast
    var portHostTimer: Timer?
    var portHostFollowUpWork: DispatchWorkItem?
    static var portHostApkUpgradeAttempted: Set<UUID> = []

    unowned let bleManager: BleManager
    private var adbVolumeQueue: VolumeSyncQueue?
    private var bleVolumeQueue: VolumeSyncQueue?
    private var volumeAccelerator = VolumeStepAccelerator()
    private var backlightAccelerator = VolumeStepAccelerator()
    private var brightnessStateMachine = BrightnessScreenOffStateMachine()
    private var holdCountdownTimer: Timer?
    private var holdCountdownStartedAt: TimeInterval?
    private var holdCountdownDuration: TimeInterval = BrightnessScreenOffStateMachine.defaultHoldDuration
    private var holdCountdownDisplayId: CGDirectDisplayID?
    private var blankedDisplayId: CGDirectDisplayID?
    private var backlightDebounceItem: DispatchWorkItem?
    private var backlightWriteInFlightCount: Int = 0

    var connectionVersion = 0
    private var jarReady = false
    private static let sliderPreviewThrottleInterval: TimeInterval = 0.08

    private var lastKnownBacklight = -1
    private var backlightHoldUntil = Date.distantPast
    private(set) var isDraggingBacklight = false
    private var lastBacklightPreviewSentAt: TimeInterval = 0
    private var lastSentPreviewBacklight: Int?
    private var pendingPreviewBacklight: Int?
    private var backlightPreviewTimer: DispatchWorkItem?

    private var lastKnownVolume = -1 {
        didSet {
            if (oldValue < 0) != (lastKnownVolume < 0) {
                onStateChange?()
            }
        }
    }
    private var volumeHoldUntil = Date.distantPast
    private(set) var isDraggingVolume = false
    private var lastVolumePreviewSentAt: TimeInterval = 0
    private var lastSentPreviewVolume: Int?
    private var pendingPreviewVolume: Int?
    private var volumePreviewTimer: DispatchWorkItem?

    private var confirmedBleVolume: Int?
    private var confirmedBleMuted = false

    private var sourceHoldUntil = Date.distantPast
    private var sourceSwitchGeneration: Int = 0
    private var pictureHoldUntil = Date.distantPast
    private var dimmingHoldUntil = Date.distantPast

    private var refreshTimer: Timer?
    private var lastAdbProbeAt = Date.distantPast

    private enum HpdLeaseTransport {
        case bluetooth
        case adb(mode: String)
    }
    private var activeHpdLeaseTransport: HpdLeaseTransport?

    init(profile: MonitorProfile, bleManager: BleManager) {
        self.id = profile.id
        self.profile = profile
        self.bleManager = bleManager
    }

    var currentSourceName: String {
        SourceItem.all.first(where: { $0.id == currentSource })?.name ?? "未知"
    }

    var pictureControlsSummary: String {
        DevicePicture.summaryText(mode: pictureMode, isHdr: isHdr, localDimming: localDimming)
    }

    var isVolumeBusy: Bool {
        isDraggingVolume || (adbVolumeQueue?.isBusy == true) || (bleVolumeQueue?.isBusy == true)
    }

    var isBacklightBusy: Bool {
        isDraggingBacklight || backlightDebounceItem != nil || backlightWriteInFlightCount > 0
    }

    var hasKnownVolume: Bool {
        lastKnownVolume >= 0
    }

    var canHandleVolumeKey: Bool {
        guard let active = activeTransport else { return false }
        return active == .adb || lastKnownVolume >= 0
    }

    /// 面板标题下方的精简状态与延迟摘要
    var statusSummary: String {
        if let primary = selection.primary {
            let primaryLatency = latencyText(for: primary)
            let primaryPart = primaryLatency.isEmpty ? primary.displayName : "\(primary.displayName) \(primaryLatency)"
            if let standby = selection.standbyOnline {
                let standbyLatency = latencyText(for: standby)
                let standbyPart = standbyLatency.isEmpty ? "\(standby.displayName) 热备" : "\(standby.displayName) \(standbyLatency) 热备"
                return "\(primaryPart) · \(standbyPart)"
            }
            if let backup = selection.configuredBackup {
                return "\(primaryPart) · \(backup.displayName) 备用离线"
            }
            return primaryPart
        }

        if !profile.hasAnyTransport {
            return "未启用连接通道，请在设置中配置"
        }
        var parts: [String] = []
        if profile.hasBluetooth {
            parts.append(bluetoothError ?? bluetoothStatus.label)
        }
        if profile.hasAdb {
            if adbMissing {
                parts.append("未找到 adb")
            } else if adbNeedsLocalNetwork {
                parts.append("ADB 被本地网络权限拦截")
            } else if let adbError, !adbError.isEmpty {
                parts.append(adbError)
            } else {
                parts.append("ADB 离线（\(profile.adb.normalizedAddress ?? profile.adb.address)）")
            }
        }
        return parts.joined(separator: " · ")
    }

    func latencyText(for kind: TransportKind) -> String {
        let ms: Int?
        switch kind {
        case .bluetooth: ms = bluetoothHealth.latencyMs
        case .adb: ms = adbHealth.latencyMs
        }
        return ms.map { "\($0)ms" } ?? ""
    }

    // MARK: - 生命周期与配置更新

    func start() {
        connectionVersion += 1
        refreshTimer?.invalidate()
        refreshTimer = nil
        adbVolumeQueue?.cancel()
        adbVolumeQueue = nil
        bleVolumeQueue?.cancel()
        bleVolumeQueue = nil
        volumeAccelerator.reset()
        backlightAccelerator.reset()
        stopHoldCountdownTimer()
        brightnessStateMachine.reset()
        restoreBlankingForSelf()
        backlightDebounceItem?.cancel()
        backlightDebounceItem = nil
        backlightPreviewTimer?.cancel()
        backlightPreviewTimer = nil
        volumePreviewTimer?.cancel()
        volumePreviewTimer = nil
        backlightWriteInFlightCount = 0

        jarReady = false
        setIfChanged(\.adbMissing, to: false)
        setIfChanged(\.adbError, to: nil)
        setIfChanged(\.adbNeedsLocalNetwork, to: false)
        setIfChanged(\.bluetoothError, to: nil)
        setIfChanged(\.currentSource, to: nil)
        setIfChanged(\.switchingTargetSource, to: nil)
        setIfChanged(\.supportedInputs, to: nil)
        sourceHoldUntil = .distantPast
        sourceSwitchGeneration &+= 1
        lastKnownBacklight = -1
        setIfChanged(\.isScreenOff, to: false)
        lastKnownVolume = -1
        isDraggingBacklight = false
        isDraggingVolume = false
        lastBacklightPreviewSentAt = 0
        lastSentPreviewBacklight = nil
        pendingPreviewBacklight = nil
        lastVolumePreviewSentAt = 0
        lastSentPreviewVolume = nil
        pendingPreviewVolume = nil
        backlightHoldUntil = .distantPast
        volumeHoldUntil = .distantPast
        setIfChanged(\.volume, to: 0)
        setIfChanged(\.volumeMax, to: 100)
        setIfChanged(\.backlight, to: 0)
        setIfChanged(\.isMuted, to: false)
        setIfChanged(\.pictureMode, to: nil)
        setIfChanged(\.rawPictureMode, to: nil)
        setIfChanged(\.isHdr, to: false)
        setIfChanged(\.localDimming, to: nil)
        pictureHoldUntil = .distantPast
        dimmingHoldUntil = .distantPast
        confirmedBleVolume = nil
        confirmedBleMuted = false
        lastAdbProbeAt = .distantPast
        activeHpdLeaseTransport = nil
        portHostBleLeases = nil
        portHostBlePlugged = nil
        portHostAdbSnapshot = nil

        setIfChanged(\.bluetoothHealth, to: TransportHealth(configured: profile.hasBluetooth, online: false, latencyMs: nil, detail: ""))
        setIfChanged(\.adbHealth, to: TransportHealth(configured: profile.hasAdb, online: false, latencyMs: nil, detail: ""))

        if profile.hasBluetooth {
            let target = BleTarget(
                monitorId: id,
                token: profile.bluetooth.token,
                deviceId: profile.bluetooth.deviceId,
                preferredPeripheralUUID: profile.bluetooth.peripheralUUID
            )
            bleManager.setTarget(target)
        } else {
            bleManager.removeTarget(monitorId: id)
            setIfChanged(\.bluetoothStatus, to: .stopped)
        }

        if let address = profile.adb.normalizedAddress, profile.hasAdb {
            setupAdbVolumeQueue(address: address)
            probeAndSyncAdb(forceFullSync: true)
            refreshTimer = Timer.scheduledTimer(withTimeInterval: 10, repeats: true) { [weak self] _ in
                Task { @MainActor in
                    self?.handlePeriodicTick()
                }
            }
        }

        recomputeRouting()
        startPortHostSync()
    }

    func updateProfile(_ newProfile: MonitorProfile) {
        let transportChanged =
            newProfile.bluetooth != profile.bluetooth ||
            newProfile.adb != profile.adb
        let displayBindingChanged =
            newProfile.linkedDisplayUUID != profile.linkedDisplayUUID ||
            newProfile.linkedDisplayId != profile.linkedDisplayId
        setIfChanged(\.profile, to: newProfile)
        if transportChanged {
            start()
        } else {
            if displayBindingChanged {
                autoSoftDisconnectPin = nil
                portHostLockedPort = nil
                Task { @MainActor [weak self] in
                    self?.reconcilePortHost()
                }
            }
            onStateChange?()
        }
    }

    func stop() {
        connectionVersion += 1
        refreshTimer?.invalidate()
        refreshTimer = nil
        adbVolumeQueue?.cancel()
        adbVolumeQueue = nil
        bleVolumeQueue?.cancel()
        bleVolumeQueue = nil
        backlightDebounceItem?.cancel()
        backlightDebounceItem = nil
        backlightPreviewTimer?.cancel()
        backlightPreviewTimer = nil
        volumePreviewTimer?.cancel()
        volumePreviewTimer = nil
        backlightWriteInFlightCount = 0
        setIfChanged(\.switchingTargetSource, to: nil)
        sourceHoldUntil = .distantPast
        sourceSwitchGeneration &+= 1
        isDraggingBacklight = false
        isDraggingVolume = false
        lastSentPreviewBacklight = nil
        pendingPreviewBacklight = nil
        lastSentPreviewVolume = nil
        pendingPreviewVolume = nil
        backlightHoldUntil = .distantPast
        volumeHoldUntil = .distantPast
        stopHoldCountdownTimer()
        brightnessStateMachine.reset()
        restoreBlankingForSelf()
        setIfChanged(\.isScreenOff, to: false)
        activeHpdLeaseTransport = nil
        autoSoftDisconnectPin = nil
        stopPortHostSync()
        bleManager.removeTarget(monitorId: id)
    }

    private func setupAdbVolumeQueue(address: String) {
        let queue = VolumeSyncQueue(
            backend: .adb(address: address),
            workerQueue: DispatchQueue(label: "midisplay.volume.adb.\(id.uuidString)", qos: .userInitiated)
        )
        queue.onDispatch = { [name = profile.displayName] target in
            AppLogger.shared.debug("[\(name)] ADB 下发目标音量 -> \(target)", category: .adb)
        }
        queue.onFallback = { [name = profile.displayName] target, actual in
            AppLogger.shared.info("[\(name)] ADB 直写未生效（当前 \(actual)），回退 keyevent -> \(target)", category: .adb)
        }
        queue.onSettled = { [weak self] correctedValue in
            MainActor.assumeIsolated {
                guard let self, !self.isDraggingVolume else { return }
                if let correctedValue {
                    self.lastKnownVolume = correctedValue
                    self.setIfChanged(\.volume, to: Double(correctedValue))
                }
                self.volumeHoldUntil = max(self.volumeHoldUntil, Date().addingTimeInterval(1.5))
            }
        }
        adbVolumeQueue = queue
    }

    private func setupBleVolumeQueue() {
        let queue = VolumeSyncQueue(writeVerified: { [weak self] target, done in
            MainActor.assumeIsolated {
                guard let self, self.bluetoothHealth.online else {
                    done(nil)
                    return
                }
                self.sendBleVolume(target, showOsd: Config.showMonitorVolumeOsd) { [weak self] reply in
                    guard let self else { done(nil); return }
                    if let reply {
                        self.recordBleAudio(reply)
                        done(self.confirmedBleVolume)
                    } else {
                        // 蓝牙写入失败时若 ADB 热备在线，自动故障转移到 ADB
                        if self.adbHealth.online, let address = self.profile.adb.normalizedAddress {
                            self.markPrimaryFailed(.bluetooth)
                            self.adbVolumeQueue?.enqueue(target: target, debounce: 0)
                            _ = address
                        }
                        done(nil)
                    }
                }
            }
        })
        queue.onSettled = { [weak self, weak queue] correctedValue in
            MainActor.assumeIsolated {
                guard let self, let queue, self.bleVolumeQueue === queue,
                      !self.isDraggingVolume, let correctedValue else { return }
                self.lastKnownVolume = correctedValue
                self.setIfChanged(\.volume, to: Double(correctedValue))
                self.setIfChanged(\.isMuted, to: self.confirmedBleMuted)
            }
        }
        bleVolumeQueue = queue
    }

    // MARK: - 路由决策与通道回调

    func updateSupportedInputs(_ inputs: [Int]?) {
        guard let inputs, !inputs.isEmpty else { return }
        if supportedInputs != inputs {
            supportedInputs = inputs
            onStateChange?()
        }
    }

    private func recomputeRouting(failedPrimary: TransportKind? = nil) {
        let previous = selection
        let next = TransportRouter.selectSticky(
            bluetooth: bluetoothHealth,
            adb: adbHealth,
            failedPrimary: failedPrimary,
            currentPrimary: previous.primary
        )
        if next != previous {
            selection = next
            if next.primary != previous.primary {
                AppLogger.shared.info(
                    "[\(profile.displayName)] 活跃传输通道变更: \(previous.primary?.displayName ?? "无") -> \(next.primary?.displayName ?? "无")",
                    category: .app
                )
            }
            if next.primary == nil && previous.primary != nil {
                backlightDebounceItem?.cancel()
                backlightDebounceItem = nil
            }
            onStateChange?()
        }
    }

    private func markPrimaryFailed(_ kind: TransportKind) {
        AppLogger.shared.warning("[\(profile.displayName)] 主通道 \(kind.displayName) 指令失败，尝试故障转移", category: kind == .bluetooth ? .ble : .adb)
        switch kind {
        case .bluetooth:
            var next = bluetoothHealth
            next.online = false
            next.latencyMs = nil
            next.smoothedLatencyMs = nil
            setIfChanged(\.bluetoothHealth, to: next)
        case .adb:
            var next = adbHealth
            next.online = false
            next.latencyMs = nil
            next.smoothedLatencyMs = nil
            setIfChanged(\.adbHealth, to: next)
        }
        recomputeRouting(failedPrimary: kind)
    }

    func handleBleStatus(_ status: BleStatus, latencyMs: Int?) {
        let previousStatus = bluetoothStatus
        setIfChanged(\.bluetoothStatus, to: status)
        if status != .ready {
            setIfChanged(\.bluetoothError, to: nil)
        }
        let wasOnline = bluetoothHealth.online
        var nextBleHealth = bluetoothHealth
        nextBleHealth.configured = profile.hasBluetooth
        nextBleHealth.online = (status == .ready)
        if status == .ready {
            if let latencyMs {
                nextBleHealth.recordLatencySample(latencyMs)
            }
        } else {
            nextBleHealth.latencyMs = nil
            nextBleHealth.smoothedLatencyMs = nil
        }
        nextBleHealth.detail = status.label
        setIfChanged(\.bluetoothHealth, to: nextBleHealth)

        if status != previousStatus {
            if status == .authFailed {
                let devId = profile.bluetooth.deviceId.map { Config.formatDeviceId($0) } ?? "未绑定"
                AppLogger.shared.warning("[\(profile.displayName)] 蓝牙鉴权失败（deviceId=\(devId)，凭证已脱敏）", category: .ble)
            } else {
                let latencySuffix = latencyMs.map { " (\($0)ms)" } ?? ""
                AppLogger.shared.info("[\(profile.displayName)] 蓝牙状态变更: \(previousStatus.label) -> \(status.label)\(latencySuffix)", category: .ble)
            }
        }

        if status == .ready {
            if bleVolumeQueue == nil {
                setupBleVolumeQueue()
            }
            if !wasOnline {
                refreshBleState()
            }
        } else {
            bleVolumeQueue?.cancel()
            bleVolumeQueue = nil
            confirmedBleVolume = nil
            confirmedBleMuted = false
            portHostBleLeases = nil
            portHostBlePlugged = nil
            if wasOnline && profile.hasAdb {
                // 蓝牙掉线时立刻触发 ADB 探测接管
                probeAndSyncAdb(forceFullSync: true)
            }
        }

        recomputeRouting()
        onStateChange?()
    }

    func handleBleStatePush(_ response: BleProtocol.Response) {
        applyBleState(response)
    }

    private func handlePeriodicTick() {
        guard profile.hasAdb else { return }
        if isVolumeBusy || isBacklightBusy { return }
        // 若蓝牙当前是主通道且健康在线，降低 ADB 后台探测频次（60s 一次轻量测速即可），避免频繁拉起 adb 子进程
        if selection.primary == .bluetooth {
            if Date().timeIntervalSince(lastAdbProbeAt) >= 60 {
                probeAdbLatencyOnly()
            }
            return
        }
        probeAndSyncAdb(forceFullSync: true)
    }

    // MARK: - 手动刷新

    func refresh() {
        reconcilePortHost()
        if profile.hasBluetooth {
            if bluetoothHealth.online {
                bleManager.ping(monitorId: id)
                refreshBleState()
            } else {
                bleManager.reconnect(monitorId: id)
            }
        }
        if profile.hasAdb {
            probeAndSyncAdb(forceFullSync: selection.primary != .bluetooth)
        }
    }

    /// 面板打开时对离线控制器执行一次非阻塞通道探测（不打断健康连接或正在握手的 BLE 会话）
    func probeIfOffline() {
        guard !online else { return }
        if profile.hasBluetooth {
            bleManager.reconnectIfNeeded(monitorId: id)
        }
        if profile.hasAdb {
            probeAndSyncAdb(forceFullSync: true)
        }
    }

    /// 系统唤醒时的轻量状态刷新：打破 BLE 退避并按需刷新在线状态/离线通道，不打断健康握手
    func refreshAfterSystemWake() {
        reconcilePortHost()
        if profile.hasBluetooth {
            if bluetoothHealth.online {
                bleManager.ping(monitorId: id)
                refreshBleState()
            } else {
                bleManager.reconnectIfNeeded(monitorId: id)
            }
        }
        if profile.hasAdb {
            if !online || selection.primary == .adb {
                probeAndSyncAdb(forceFullSync: selection.primary != .bluetooth)
            } else if Date().timeIntervalSince(lastAdbProbeAt) >= 15 {
                probeAdbLatencyOnly()
            }
        }
    }

    func sendBle(_ command: BleProtocol.Command, completion: @escaping (BleProtocol.Response?) -> Void) {
        bleManager.send(monitorId: id, command: command) { [weak self] response in
            MainActor.assumeIsolated {
                if let self, self.bluetoothHealth.online {
                    self.recordBleCommandError(response: response, commandName: command.name)
                }
                completion(response)
            }
        }
    }

    private func sendBleVolume(
        _ target: Int,
        showOsd: Bool,
        completion: @escaping (BleProtocol.Response?) -> Void
    ) {
        let command = BleProtocol.Command.volume(target, showOsd: showOsd)
        bleManager.send(monitorId: id, command: command) { [weak self] response in
            MainActor.assumeIsolated {
                guard let self else {
                    completion(response)
                    return
                }
                if showOsd, let response, !response.ok, response.err == BleProtocol.invalidArgumentError {
                    // 旧版 APK 不支持带 `1` 的扩展参数（但默认就会弹出显示器 OSD），自动无感回退旧协议格式
                    self.sendBle(.volume(target, showOsd: false), completion: completion)
                    return
                }
                if self.bluetoothHealth.online {
                    self.recordBleCommandError(response: response, commandName: command.name)
                }
                completion(response)
            }
        }
    }

    private func sendBleMute(
        showOsd: Bool,
        completion: @escaping (BleProtocol.Response?) -> Void
    ) {
        let command = BleProtocol.Command.mute(showOsd: showOsd)
        bleManager.send(monitorId: id, command: command) { [weak self] response in
            MainActor.assumeIsolated {
                guard let self else {
                    completion(response)
                    return
                }
                if showOsd, let response, !response.ok, response.err == BleProtocol.invalidArgumentError {
                    // 旧版 APK 不支持 `MUTE 1`（但默认就会弹出显示器 OSD），自动无感回退 `MUTE`
                    self.sendBle(.mute(showOsd: false), completion: completion)
                    return
                }
                if self.bluetoothHealth.online {
                    self.recordBleCommandError(response: response, commandName: command.name)
                }
                completion(response)
            }
        }
    }

    private func recordBleCommandError(response: BleProtocol.Response?, commandName: BleProtocol.CommandName) {
        let nextError: String?
        switch response?.err {
        case "unsupported":
            nextError = "显示器不支持此蓝牙操作"
        case "not_applied":
            nextError = "显示器未应用 \(commandName.rawValue)"
        case let err? where BleProtocol.isUnknownCommandError(err):
            nextError = "显示器蓝牙服务版本较旧，请升级蓝牙服务或启用无线 ADB"
        case nil:
            nextError = response == nil ? "蓝牙指令未完成" : nil
        default:
            nextError = "蓝牙指令失败（\(commandName.rawValue)）"
        }
        setIfChanged(\.bluetoothError, to: nextError)
        if let errText = nextError {
            AppLogger.shared.warning("[\(profile.displayName)] 蓝牙指令 \(commandName.rawValue) 异常: \(response?.err ?? "no_response") (\(errText))", category: .ble)
        }
    }

    func refreshBleState(after commandError: String? = nil) {
        sendBle(.state) { [weak self] response in
            guard let self else { return }
            if let response, response.ok {
                self.applyBleState(response)
                self.setIfChanged(\.bluetoothError, to: commandError)
                // 连接未升级的旧版 BLE APK（STATE 无画面与控光字段）且配置了无线 ADB 时，自动用 ADB 补齐状态
                if (response.pictureMode == nil || response.localDimming == nil),
                   self.profile.hasAdb,
                   (self.rawPictureMode == nil || self.localDimming == nil) {
                    self.probeAndSyncAdb(forceFullSync: true, fillMissingPictureOnly: true)
                }
            }
        }
    }

    private func recordBleAudio(_ response: BleProtocol.Response?) {
        if let actual = response?.volume { confirmedBleVolume = actual }
        if let muted = response?.muted { confirmedBleMuted = muted }
    }

    private func applyPictureModeState(_ state: PictureModeState) {
        setIfChanged(\.rawPictureMode, to: state.rawValue)
        setIfChanged(\.pictureMode, to: state.mode)
        setIfChanged(\.isHdr, to: state.isHdr)
    }

    private func applyBleState(_ response: BleProtocol.Response) {
        if let src = response.source, Date() >= sourceHoldUntil || src == switchingTargetSource {
            setIfChanged(\.currentSource, to: src)
        }
        if let value = response.backlight, !isBacklightBusy, Date() >= backlightHoldUntil {
            // 若已通过旧版 APK 的 ADB 回退进入主动熄屏态，忽略旧版 APK STATE 回传的非零持久值
            if !(lastKnownBacklight == 0 && blankedDisplayId != nil && value > 0) {
                lastKnownBacklight = value
                setIfChanged(\.isScreenOff, to: (value == 0))
                setIfChanged(\.backlight, to: Double(value))
            }
        } else if lastKnownBacklight < 0 && !isBacklightBusy {
            setIfChanged(\.backlight, to: 0)
            setIfChanged(\.isScreenOff, to: false)
        }
        if let rawPic = response.pictureMode, Date() >= pictureHoldUntil {
            applyPictureModeState(PictureModeState(rawValue: rawPic))
        }
        if let rawDim = response.localDimming,
           let level = LocalDimmingLevel(rawValue: rawDim),
           Date() >= dimmingHoldUntil {
            setIfChanged(\.localDimming, to: level)
        }
        recordBlePortHosts(response)
        recordBleAudio(response)
        if let value = response.volumeMax { setIfChanged(\.volumeMax, to: Double(value)) }
        if !isVolumeBusy, Date() >= volumeHoldUntil, let value = confirmedBleVolume {
            lastKnownVolume = value
            setIfChanged(\.volume, to: Double(value))
            setIfChanged(\.isMuted, to: confirmedBleMuted)
        }
    }

    private func probeAdbLatencyOnly() {
        guard let address = profile.adb.normalizedAddress else { return }
        let version = connectionVersion
        lastAdbProbeAt = Date()
        DispatchQueue.global(qos: .utility).async { [weak self] in
            let adbFound = Adb.binary() != nil
            guard adbFound else {
                Task { @MainActor [weak self] in
                    guard let self, self.connectionVersion == version else { return }
                    let wasMissing = self.adbMissing
                    self.setIfChanged(\.adbMissing, to: true)
                    var nextAdbHealth = self.adbHealth
                    nextAdbHealth.online = false
                    nextAdbHealth.latencyMs = nil
                    nextAdbHealth.smoothedLatencyMs = nil
                    self.setIfChanged(\.adbHealth, to: nextAdbHealth)
                    if !wasMissing {
                        AppLogger.shared.error("[\(self.profile.displayName)] 未找到 adb 可执行文件，ADB 通道不可用", category: .adb)
                    }
                    self.recomputeRouting()
                }
                return
            }
            let probe = Adb.probeDetailed(address: address)
            let portSnapshot: PortHostAdbSnapshot? = probe.online ? Self.readPortHostSnapshot(address: address) : nil
            Task { @MainActor [weak self] in
                guard let self, self.connectionVersion == version else { return }
                let wasOnline = self.adbHealth.online
                let wasNeedsLN = self.adbNeedsLocalNetwork
                self.setIfChanged(\.adbMissing, to: false)
                var nextAdbHealth = self.adbHealth
                nextAdbHealth.online = probe.online
                if probe.online {
                    if let ms = probe.latencyMs {
                        nextAdbHealth.recordLatencySample(ms)
                    }
                } else {
                    nextAdbHealth.latencyMs = nil
                    nextAdbHealth.smoothedLatencyMs = nil
                }
                self.setIfChanged(\.adbHealth, to: nextAdbHealth)
                self.setIfChanged(\.adbError, to: probe.errorDetail)
                self.setIfChanged(\.adbNeedsLocalNetwork, to: probe.needsLocalNetworkPermission)
                if wasOnline != probe.online || wasNeedsLN != probe.needsLocalNetworkPermission {
                    let detail = probe.errorDetail.map { ", detail=\($0)" } ?? ""
                    let latency = probe.latencyMs.map { ", \($0)ms" } ?? ""
                    AppLogger.shared.info(
                        "[\(self.profile.displayName)] ADB 探测状态变更: \(wasOnline ? "在线" : "离线") -> \(probe.online ? "在线" : "离线") (\(address)\(latency)\(detail))",
                        category: .adb
                    )
                }
                self.recomputeRouting()
                self.applyPortHostAdbSnapshot(portSnapshot)
            }
        }
    }

    private func probeAndSyncAdb(forceFullSync: Bool, fillMissingPictureOnly: Bool = false) {
        guard let address = profile.adb.normalizedAddress else { return }
        let needDeployJar = !jarReady
        let version = connectionVersion
        lastAdbProbeAt = Date()

        DispatchQueue.global(qos: .utility).async { [weak self] in
            let adbFound = Adb.binary() != nil
            guard adbFound else {
                Task { @MainActor [weak self] in
                    guard let self, self.connectionVersion == version else { return }
                    let wasMissing = self.adbMissing
                    self.setIfChanged(\.adbMissing, to: true)
                    var nextAdbHealth = self.adbHealth
                    nextAdbHealth.online = false
                    nextAdbHealth.latencyMs = nil
                    nextAdbHealth.smoothedLatencyMs = nil
                    self.setIfChanged(\.adbHealth, to: nextAdbHealth)
                    if !wasMissing {
                        AppLogger.shared.error("[\(self.profile.displayName)] 未找到 adb 可执行文件，ADB 同步跳过", category: .adb)
                    }
                    self.recomputeRouting()
                }
                return
            }

            let probe = Adb.probeDetailed(address: address)
            var source: Int?
            var polledVolume: (value: Int, max: Int)?
            var polledBacklight: Int?
            var polledPicture: PictureModeState?
            var polledDimming: LocalDimmingLevel?
            var deployed = false

            if probe.online && forceFullSync {
                if !fillMissingPictureOnly {
                    source = Int(Adb.shell("settings get global mitv.tvplayer.hdmi.last.source", address: address) ?? "")
                    polledVolume = DeviceVolume.query(address: address)
                    polledBacklight = Int(Adb.shell("settings get global picture_backlight", address: address) ?? "")
                }
                if needDeployJar {
                    deployed = true
                    _ = Mtk.deployJar(address: address)
                    _ = VolDirect.deployJar(address: address)
                    _ = HpdAdbRunner.deployJarIfNeeded(address: address)
                    if !fillMissingPictureOnly, let real = Mtk.readBacklight(address: address) {
                        polledBacklight = real
                    }
                }
                polledPicture = DevicePicture.readPictureMode(address: address)
                polledDimming = DevicePicture.readLocalDimming(address: address)
            }
            // 端口租约：与上面的探测合并为单次 ADB 往返（uptime + 租约表 + tv_input 插拔状态）
            let portSnapshot: PortHostAdbSnapshot? = probe.online ? Self.readPortHostSnapshot(address: address) : nil

            Task { @MainActor [weak self] in
                guard let self, self.connectionVersion == version else { return }
                let wasOnline = self.adbHealth.online
                let wasNeedsLN = self.adbNeedsLocalNetwork
                self.setIfChanged(\.adbMissing, to: false)
                var nextAdbHealth = self.adbHealth
                nextAdbHealth.online = probe.online
                if probe.online {
                    if let ms = probe.latencyMs {
                        nextAdbHealth.recordLatencySample(ms)
                    }
                } else {
                    nextAdbHealth.latencyMs = nil
                    nextAdbHealth.smoothedLatencyMs = nil
                }
                self.setIfChanged(\.adbHealth, to: nextAdbHealth)
                self.setIfChanged(\.adbError, to: probe.errorDetail)
                self.setIfChanged(\.adbNeedsLocalNetwork, to: probe.needsLocalNetworkPermission)
                if wasOnline != probe.online || wasNeedsLN != probe.needsLocalNetworkPermission {
                    let detail = probe.errorDetail.map { ", detail=\($0)" } ?? ""
                    let latency = probe.latencyMs.map { ", \($0)ms" } ?? ""
                    AppLogger.shared.info(
                        "[\(self.profile.displayName)] ADB 状态变更: \(wasOnline ? "在线" : "离线") -> \(probe.online ? "在线" : "离线") (\(address)\(latency)\(detail))",
                        category: .adb
                    )
                }
                self.recomputeRouting()
                self.applyPortHostAdbSnapshot(portSnapshot)

                guard probe.online else { return }
                if deployed {
                    self.jarReady = true
                }
                guard forceFullSync else { return }

                // 连接旧版 BLE APK 时允许由 ADB 单独补齐缺失的画面模式与精密控光状态
                if fillMissingPictureOnly || self.rawPictureMode == nil {
                    if let polledPicture, Date() >= self.pictureHoldUntil {
                        self.applyPictureModeState(polledPicture)
                    }
                }
                if fillMissingPictureOnly || self.localDimming == nil {
                    if let polledDimming, Date() >= self.dimmingHoldUntil {
                        self.setIfChanged(\.localDimming, to: polledDimming)
                    }
                }

                // 仅当 ADB 是当前主通道或当前尚无有效状态时回写全部 UI，避免覆盖刚通过低延迟蓝牙写入的值
                let shouldApplyState = !fillMissingPictureOnly && (self.selection.primary == .adb || self.currentSource == nil)
                guard shouldApplyState else { return }

                if let source, Date() >= self.sourceHoldUntil || source == self.switchingTargetSource {
                    self.setIfChanged(\.currentSource, to: source)
                }
                if let polledBacklight,
                   !self.isBacklightBusy,
                   Date() >= self.backlightHoldUntil,
                   !(self.lastKnownBacklight == 0 && polledBacklight > 0) {
                    self.setIfChanged(\.backlight, to: Double(polledBacklight))
                    self.lastKnownBacklight = polledBacklight
                    self.setIfChanged(\.isScreenOff, to: (polledBacklight == 0))
                }
                if let polledPicture, Date() >= self.pictureHoldUntil {
                    self.applyPictureModeState(polledPicture)
                }
                if let polledDimming, Date() >= self.dimmingHoldUntil {
                    self.setIfChanged(\.localDimming, to: polledDimming)
                }
                if let polledVolume {
                    self.setIfChanged(\.volumeMax, to: Double(polledVolume.max))
                    if !self.isVolumeBusy && Date() >= self.volumeHoldUntil {
                        if self.isMuted && polledVolume.value > 0 && polledVolume.value != self.lastKnownVolume {
                            self.setIfChanged(\.isMuted, to: false)
                        }
                        self.setIfChanged(\.volume, to: Double(polledVolume.value))
                        self.lastKnownVolume = polledVolume.value
                    }
                }
            }
        }
    }

    // MARK: - 切源（乐观状态更新 + 主通道优先 + 单屏恢复软熄屏）

    func switchSource(_ sourceId: Int, onCompleted: ((Bool) -> Void)? = nil) {
        var didComplete = false
        let finish: (Bool) -> Void = { ok in
            guard !didComplete else { return }
            didComplete = true
            onCompleted?(ok)
        }

        stopHoldCountdownTimer()
        brightnessStateMachine.reset()
        restoreBlankingForSelf()
        if isScreenOff {
            isScreenOff = false
        }
        let sourceLabel = SourceItem.all.first(where: { $0.id == sourceId })?.name ?? "#\(sourceId)"
        guard let primary = selection.primary else {
            AppLogger.shared.warning("[\(profile.displayName)] 切源失败：当前无在线通道（target=\(sourceLabel)）", category: .input)
            finish(false)
            return
        }

        let previousSource = currentSource
        sourceSwitchGeneration &+= 1
        let switchGen = sourceSwitchGeneration
        setIfChanged(\.switchingTargetSource, to: sourceId)
        setIfChanged(\.currentSource, to: sourceId)
        sourceHoldUntil = Date().addingTimeInterval(2.5)

        AppLogger.shared.info("[\(profile.displayName)] 请求切换信号源 -> \(sourceLabel) (id=\(sourceId), via=\(primary.displayName))", category: .input)
        switch primary {
        case .bluetooth:
            sendBle(.source(sourceId)) { [weak self] response in
                guard let self else {
                    finish(false)
                    return
                }
                let isLatest = (self.sourceSwitchGeneration == switchGen)
                if let response {
                    if response.ok {
                        AppLogger.shared.info("[\(self.profile.displayName)] BLE 切源成功 -> \(sourceLabel) (id=\(response.source ?? sourceId))", category: .input)
                        if isLatest {
                            self.setIfChanged(\.switchingTargetSource, to: nil)
                            if let confirmed = response.source {
                                self.setIfChanged(\.currentSource, to: confirmed)
                            }
                            self.sourceHoldUntil = Date().addingTimeInterval(1.0)
                        }
                        self.handlePortHostSourceSwitched()
                        finish(true)
                    } else {
                        if response.err == "not_applied" {
                            self.portHostNeedsApkUpgrade = true
                            self.maybeUpgradePortHostApk()
                        }
                        if response.err != BleProtocol.invalidArgumentError,
                           self.profile.hasAdb,
                           self.profile.adb.normalizedAddress != nil {
                            guard isLatest else {
                                let sourceError = self.bluetoothError
                                self.refreshBleState(after: sourceError)
                                finish(false)
                                return
                            }
                            AppLogger.shared.warning("[\(self.profile.displayName)] BLE 切源返回失败 -> \(sourceLabel) (err=\(response.err ?? "unknown"))，自动回退无线 ADB", category: .input)
                            // 续期乐观态保持窗口，防止 ADB 切源执行期间（~1.5s）被周期 BLE STATE 轮询提前覆盖回旧源闪烁
                            self.sourceHoldUntil = Date().addingTimeInterval(4.0)
                            self.switchSourceViaAdb(
                                sourceId,
                                allowBleFallback: false,
                                previousSource: previousSource,
                                switchGeneration: switchGen,
                                onCompleted: finish
                            )
                            return
                        }
                        AppLogger.shared.warning("[\(self.profile.displayName)] BLE 切源返回失败 -> \(sourceLabel) (err=\(response.err ?? "unknown"))", category: .input)
                        if isLatest {
                            self.setIfChanged(\.switchingTargetSource, to: nil)
                            self.sourceHoldUntil = .distantPast
                            self.setIfChanged(\.currentSource, to: response.source ?? previousSource)
                        }
                        finish(false)
                    }
                    let sourceError = self.bluetoothError
                    self.refreshBleState(after: sourceError)
                } else if self.adbHealth.online {
                    AppLogger.shared.warning("[\(self.profile.displayName)] BLE 切源无应答，自动回退无线 ADB -> \(sourceLabel)", category: .input)
                    self.markPrimaryFailed(.bluetooth)
                    self.switchSourceViaAdb(
                        sourceId,
                        allowBleFallback: false,
                        previousSource: previousSource,
                        switchGeneration: switchGen,
                        onCompleted: finish
                    )
                } else {
                    AppLogger.shared.error("[\(self.profile.displayName)] BLE 切源无应答且无在线备用通道 -> \(sourceLabel)", category: .input)
                    if isLatest {
                        self.setIfChanged(\.switchingTargetSource, to: nil)
                        self.sourceHoldUntil = .distantPast
                        self.setIfChanged(\.currentSource, to: previousSource)
                    }
                    finish(false)
                }
            }
        case .adb:
            switchSourceViaAdb(
                sourceId,
                allowBleFallback: bluetoothHealth.online,
                previousSource: previousSource,
                switchGeneration: switchGen,
                onCompleted: finish
            )
        }
    }

    private func switchSourceViaAdb(
        _ sourceId: Int,
        allowBleFallback: Bool,
        previousSource: Int?,
        switchGeneration: Int,
        onCompleted: ((Bool) -> Void)? = nil
    ) {
        guard let address = profile.adb.normalizedAddress else {
            if sourceSwitchGeneration == switchGeneration {
                setIfChanged(\.switchingTargetSource, to: nil)
                sourceHoldUntil = .distantPast
                setIfChanged(\.currentSource, to: previousSource)
            }
            onCompleted?(false)
            return
        }
        let version = connectionVersion
        let sourceLabel = SourceItem.all.first(where: { $0.id == sourceId })?.name ?? "#\(sourceId)"
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            let probe = Adb.probe(address: address)
            guard probe.online else {
                Task { @MainActor [weak self] in
                    guard let self, self.connectionVersion == version else {
                        onCompleted?(false)
                        return
                    }
                    let isLatest = (self.sourceSwitchGeneration == switchGeneration)
                    AppLogger.shared.warning("[\(self.profile.displayName)] ADB 切源探测离线 (\(address)) -> \(sourceLabel), allowBleFallback=\(allowBleFallback)", category: .input)
                    self.markPrimaryFailed(.adb)
                    if allowBleFallback && self.bluetoothHealth.online && isLatest {
                        self.setIfChanged(\.currentSource, to: previousSource)
                        self.setIfChanged(\.switchingTargetSource, to: nil)
                        self.sourceHoldUntil = .distantPast
                        self.switchSource(sourceId, onCompleted: onCompleted)
                    } else {
                        if isLatest {
                            self.setIfChanged(\.switchingTargetSource, to: nil)
                            self.sourceHoldUntil = .distantPast
                            self.setIfChanged(\.currentSource, to: previousSource)
                        }
                        onCompleted?(false)
                    }
                }
                return
            }
            _ = Adb.shell("am force-stop com.xiaomi.mitv.tvplayer", address: address)
            let startOutput = Adb.shell(
                "am start -a com.xiaomi.mitv.tvplayer.EXTSRC_PLAY "
                    + "-n com.xiaomi.mitv.tvplayer/.ExternalSourceActivity "
                    + "--ei input \(sourceId) -f 0x10000000",
                address: address
            )
            let succeeded = (startOutput != nil)
            Task { @MainActor [weak self] in
                guard let self, self.connectionVersion == version else {
                    onCompleted?(false)
                    return
                }
                let isLatest = (self.sourceSwitchGeneration == switchGeneration)
                if let ms = probe.latencyMs {
                    var nextAdbHealth = self.adbHealth
                    nextAdbHealth.recordLatencySample(ms)
                    self.setIfChanged(\.adbHealth, to: nextAdbHealth)
                }
                if isLatest {
                    self.setIfChanged(\.switchingTargetSource, to: nil)
                    if succeeded {
                        self.setIfChanged(\.currentSource, to: sourceId)
                        self.sourceHoldUntil = Date().addingTimeInterval(1.5)
                    } else {
                        self.sourceHoldUntil = .distantPast
                        self.setIfChanged(\.currentSource, to: previousSource)
                    }
                }
                self.recomputeRouting()
                guard succeeded else {
                    AppLogger.shared.warning("[\(self.profile.displayName)] ADB 切源指令执行失败 -> \(sourceLabel)", category: .input)
                    onCompleted?(false)
                    return
                }
                AppLogger.shared.info("[\(self.profile.displayName)] ADB 切源已下发 -> \(sourceLabel) (id=\(sourceId))", category: .input)
                self.handlePortHostSourceSwitched()
                onCompleted?(true)

                // 非阻塞延迟回读信号源与画质状态，彻底消除原先阻塞线程的 1.0s Thread.sleep
                DispatchQueue.global(qos: .utility).asyncAfter(deadline: .now() + 0.8) { [weak self] in
                    let raw = Adb.shell("settings get global mitv.tvplayer.hdmi.last.source", address: address) ?? ""
                    let confirmedSource = Int(raw.trimmingCharacters(in: .whitespacesAndNewlines))
                    let updatedPicture = DevicePicture.readPictureMode(address: address, allowMtkFallback: false)
                    let updatedDimming = DevicePicture.readLocalDimming(address: address, preferMtk: false)
                    Task { @MainActor [weak self] in
                        guard let self, self.connectionVersion == version else { return }
                        if self.sourceSwitchGeneration == switchGeneration, let confirmedSource {
                            self.setIfChanged(\.currentSource, to: confirmedSource)
                            self.sourceHoldUntil = .distantPast
                        }
                        if let updatedPicture, Date() >= self.pictureHoldUntil {
                            self.applyPictureModeState(updatedPicture)
                        }
                        if let updatedDimming, Date() >= self.dimmingHoldUntil {
                            self.setIfChanged(\.localDimming, to: updatedDimming)
                        }
                    }
                }
            }
        }
    }

    // MARK: - 音量键与音量滑块

    func handleVolumeKeyAction(_ action: VolumeKeyAction, displayId: CGDirectDisplayID? = nil) {
        switch action {
        case .volumeUp(let isRepeat):
            adjustVolumeByKey(direction: 1, isRepeat: isRepeat, displayId: displayId)
        case .volumeDown(let isRepeat):
            adjustVolumeByKey(direction: -1, isRepeat: isRepeat, displayId: displayId)
        case .mute:
            volumeAccelerator.reset()
            toggleMute(showHUD: true, displayId: displayId)
        case .brightnessUp, .brightnessDown, .brightnessUpReleased, .brightnessDownReleased:
            break
        }
    }

    func resetVolumeAccelerator() {
        volumeAccelerator.reset()
        backlightAccelerator.reset()
    }

    private func adjustVolumeByKey(direction: Int, isRepeat: Bool, displayId: CGDirectDisplayID?) {
        guard let step = volumeAccelerator.nextStep(direction: direction, isRepeat: isRepeat) else {
            return
        }
        guard let active = selection.primary else { return }
        let maxVol = max(Int(volumeMax), 1)

        guard lastKnownVolume >= 0 else {
            guard active == .adb, let address = profile.adb.normalizedAddress else { return }
            let keycode = direction > 0 ? "24" : "25"
            DispatchQueue.global(qos: .userInitiated).async { [weak self] in
                _ = Adb.shell("input keyevent \(keycode)", address: address)
                Task { @MainActor [weak self] in self?.refresh() }
            }
            return
        }

        let current = lastKnownVolume
        let target = min(max(current + direction * step, 0), maxVol)
        let wasMuted = isMuted
        if target > 0 || (wasMuted && direction > 0) {
            setIfChanged(\.isMuted, to: false)
        }
        lastKnownVolume = target
        setIfChanged(\.volume, to: Double(target))
        volumeHoldUntil = Date().addingTimeInterval(2.0)

        VolumeHUDController.shared.show(
            monitorName: profile.displayName,
            volume: target,
            maxVolume: maxVol,
            isMuted: isMuted,
            targetDisplayId: displayId
        )

        guard target != current || (wasMuted && !isMuted) else { return }
        enqueueVolume(target, debounce: 0.35)
    }

    func beginVolumeDrag() {
        isDraggingVolume = true
        volumeHoldUntil = .distantFuture
        volumePreviewTimer?.cancel()
        volumePreviewTimer = nil
        lastSentPreviewVolume = nil
        pendingPreviewVolume = nil
    }

    /// 拖动音量滑块期间实时预览（约 80ms 节流下发硬件音量，未知音量时静默拦截不发硬件指令）
    func previewVolume(_ target: Int) {
        guard lastKnownVolume >= 0 else {
            return
        }
        isDraggingVolume = true
        volumeHoldUntil = .distantFuture
        let predicted = min(max(target, 0), max(Int(volumeMax), 1))
        if predicted > 0 { setIfChanged(\.isMuted, to: false) }
        lastKnownVolume = predicted
        setIfChanged(\.volume, to: Double(predicted))
        pendingPreviewVolume = predicted

        guard selection.isOnline else { return }
        let now = ProcessInfo.processInfo.systemUptime
        let elapsed = now - lastVolumePreviewSentAt
        if elapsed >= Self.sliderPreviewThrottleInterval {
            flushPreviewVolumeIfNeeded(now: now)
        } else if volumePreviewTimer == nil {
            let delay = max(0.01, Self.sliderPreviewThrottleInterval - elapsed)
            let work = DispatchWorkItem { [weak self] in
                Task { @MainActor [weak self] in
                    guard let self else { return }
                    self.volumePreviewTimer = nil
                    guard self.isDraggingVolume else { return }
                    self.flushPreviewVolumeIfNeeded(now: ProcessInfo.processInfo.systemUptime)
                }
            }
            volumePreviewTimer = work
            DispatchQueue.main.asyncAfter(deadline: .now() + delay, execute: work)
        }
    }

    private func flushPreviewVolumeIfNeeded(now: TimeInterval) {
        volumePreviewTimer?.cancel()
        volumePreviewTimer = nil
        guard let target = pendingPreviewVolume,
              lastKnownVolume >= 0,
              selection.isOnline else { return }
        guard lastSentPreviewVolume != target else { return }
        lastVolumePreviewSentAt = now
        lastSentPreviewVolume = target
        enqueueVolume(target, debounce: 0)
    }

    func setVolume(_ target: Int) {
        volumePreviewTimer?.cancel()
        volumePreviewTimer = nil
        let lastSent = lastSentPreviewVolume
        let hadPendingPreview = (pendingPreviewVolume != nil)
        lastSentPreviewVolume = nil
        pendingPreviewVolume = nil

        isDraggingVolume = false
        guard lastKnownVolume >= 0 else {
            volumeHoldUntil = Date()
            volumeRollbackRevision &+= 1
            return
        }
        volumeHoldUntil = Date().addingTimeInterval(2.0)
        let current = lastKnownVolume
        let predicted = min(max(target, 0), max(Int(volumeMax), 1))
        let wasMuted = isMuted
        let hasUnsentPreview = hadPendingPreview && (lastSent != predicted)
        guard predicted != current || wasMuted || hasUnsentPreview else { return }
        if predicted > 0 { setIfChanged(\.isMuted, to: false) }
        lastKnownVolume = predicted
        setIfChanged(\.volume, to: Double(predicted))
        enqueueVolume(predicted, debounce: 0)
    }

    private func enqueueVolume(_ target: Int, debounce: TimeInterval) {
        guard let active = selection.primary else { return }
        switch active {
        case .bluetooth:
            bleVolumeQueue?.enqueue(target: target, debounce: debounce)
        case .adb:
            adbVolumeQueue?.enqueue(target: target, debounce: debounce)
        }
    }

    func toggleMute(showHUD: Bool = false, displayId: CGDirectDisplayID? = nil) {
        guard let primary = selection.primary else { return }
        isMuted.toggle()
        volumeHoldUntil = Date().addingTimeInterval(1.5)
        if showHUD {
            let displayVolume = lastKnownVolume >= 0 ? lastKnownVolume : Int(volume.rounded())
            VolumeHUDController.shared.show(
                monitorName: profile.displayName,
                volume: displayVolume,
                maxVolume: max(Int(volumeMax), 1),
                isMuted: isMuted,
                targetDisplayId: displayId
            )
        }
        switch primary {
        case .bluetooth:
            sendBleMute(showOsd: Config.showMonitorVolumeOsd) { [weak self] reply in
                guard let self else { return }
                if let reply {
                    self.recordBleAudio(reply)
                    self.setIfChanged(\.isMuted, to: self.confirmedBleMuted)
                    if !self.isVolumeBusy, let actual = self.confirmedBleVolume {
                        self.lastKnownVolume = actual
                        self.setIfChanged(\.volume, to: Double(actual))
                    }
                    if showHUD {
                        VolumeHUDController.shared.show(
                            monitorName: self.profile.displayName,
                            volume: Int(self.volume.rounded()),
                            maxVolume: max(Int(self.volumeMax), 1),
                            isMuted: self.isMuted,
                            targetDisplayId: displayId
                        )
                    }
                } else if self.adbHealth.online {
                    self.markPrimaryFailed(.bluetooth)
                    self.toggleMuteViaAdb()
                }
            }
        case .adb:
            toggleMuteViaAdb()
        }
    }

    private func toggleMuteViaAdb() {
        guard let address = profile.adb.normalizedAddress else { return }
        let showOsd = Config.showMonitorVolumeOsd
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            if !VolDirect.toggleMute(showOsd: showOsd, address: address) {
                if Adb.connect(address: address) {
                    _ = VolDirect.toggleMute(showOsd: showOsd, address: address)
                } else {
                    Task { @MainActor [weak self] in
                        self?.markPrimaryFailed(.adb)
                    }
                }
            }
        }
    }

    // MARK: - 背光（松手/停手防抖单次下发 + 主备通道故障转移）

    func beginBacklightDrag() {
        isDraggingBacklight = true
        backlightDebounceItem?.cancel()
        backlightDebounceItem = nil
        backlightPreviewTimer?.cancel()
        backlightPreviewTimer = nil
        lastSentPreviewBacklight = nil
        pendingPreviewBacklight = nil
        backlightHoldUntil = .distantFuture
    }

    /// 拖动亮度滑块期间实时预览（约 80ms 节流下发硬件背光，保持拖动锁并同步更新展示缓存）
    func previewBacklight(_ target: Int) {
        isDraggingBacklight = true
        backlightDebounceItem?.cancel()
        backlightDebounceItem = nil
        backlightHoldUntil = .distantFuture

        let predicted = min(max(target, 1), 100)
        if target > 0 && (isScreenOff || blankedDisplayId != nil) {
            handleExternalBacklightExitFromScreenOff(predicted)
            setIfChanged(\.isScreenOff, to: false)
        }
        lastKnownBacklight = predicted
        setIfChanged(\.backlight, to: Double(predicted))
        pendingPreviewBacklight = predicted

        guard selection.isOnline else { return }
        let now = ProcessInfo.processInfo.systemUptime
        let elapsed = now - lastBacklightPreviewSentAt
        if elapsed >= Self.sliderPreviewThrottleInterval {
            flushPreviewBacklightIfNeeded(now: now)
        } else if backlightPreviewTimer == nil {
            let delay = max(0.01, Self.sliderPreviewThrottleInterval - elapsed)
            let work = DispatchWorkItem { [weak self] in
                Task { @MainActor [weak self] in
                    guard let self else { return }
                    self.backlightPreviewTimer = nil
                    guard self.isDraggingBacklight else { return }
                    self.flushPreviewBacklightIfNeeded(now: ProcessInfo.processInfo.systemUptime)
                }
            }
            backlightPreviewTimer = work
            DispatchQueue.main.asyncAfter(deadline: .now() + delay, execute: work)
        }
    }

    private func flushPreviewBacklightIfNeeded(now: TimeInterval) {
        backlightPreviewTimer?.cancel()
        backlightPreviewTimer = nil
        guard let target = pendingPreviewBacklight, selection.isOnline else { return }
        guard lastSentPreviewBacklight != target else { return }
        // ADB 背光写入较慢，避免拖动期间并发堆积多个 adb 子进程
        if selection.primary == .adb && backlightWriteInFlightCount > 0 {
            return
        }
        lastBacklightPreviewSentAt = now
        lastSentPreviewBacklight = target
        commitBacklight(target)
    }

    func setBacklight(_ target: Int) {
        backlightPreviewTimer?.cancel()
        backlightPreviewTimer = nil
        lastSentPreviewBacklight = nil
        pendingPreviewBacklight = nil

        isDraggingBacklight = false
        backlightDebounceItem?.cancel()
        backlightDebounceItem = nil
        backlightHoldUntil = Date().addingTimeInterval(2.0)
        let predicted = min(max(target, 1), 100)
        guard selection.isOnline else { return }
        handleExternalBacklightExitFromScreenOff(predicted)
        lastKnownBacklight = predicted
        setIfChanged(\.isScreenOff, to: false)
        setIfChanged(\.backlight, to: Double(predicted))
        commitBacklight(predicted)
    }

    /// 幂等复位全部滑块拖动锁（用于 Esc / 面板失焦关闭时，防止 holdUntil 永久卡在 `.distantFuture`）
    func cancelActiveDrags() {
        backlightPreviewTimer?.cancel()
        backlightPreviewTimer = nil
        let unsentBacklight = pendingPreviewBacklight
        let lastSentBacklight = lastSentPreviewBacklight
        pendingPreviewBacklight = nil
        lastSentPreviewBacklight = nil

        if isDraggingBacklight || backlightHoldUntil == .distantFuture {
            isDraggingBacklight = false
            if let unsentBacklight, unsentBacklight != lastSentBacklight, selection.isOnline {
                backlightHoldUntil = Date().addingTimeInterval(1.5)
                commitBacklight(unsentBacklight)
            } else {
                backlightHoldUntil = Date()
            }
        }

        volumePreviewTimer?.cancel()
        volumePreviewTimer = nil
        let unsentVolume = pendingPreviewVolume
        let lastSentVolume = lastSentPreviewVolume
        pendingPreviewVolume = nil
        lastSentPreviewVolume = nil

        if isDraggingVolume || volumeHoldUntil == .distantFuture {
            isDraggingVolume = false
            if lastKnownVolume < 0 {
                volumeHoldUntil = Date()
                volumeRollbackRevision &+= 1
            } else if let unsentVolume, unsentVolume != lastSentVolume, selection.isOnline {
                volumeHoldUntil = Date().addingTimeInterval(1.5)
                enqueueVolume(unsentVolume, debounce: 0)
            } else {
                volumeHoldUntil = Date()
            }
        }
    }

    private func scheduleBacklightCommit(_ target: Int) {
        backlightDebounceItem?.cancel()
        let work = DispatchWorkItem { [weak self] in
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.backlightDebounceItem = nil
                self.commitBacklight(target)
            }
        }
        backlightDebounceItem = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.25, execute: work)
    }

    private var currentKnownBacklight: Int {
        if lastKnownBacklight >= 0 {
            return min(max(lastKnownBacklight, 0), 100)
        }
        return min(max(Int(backlight.rounded()), 1), 100)
    }

    private func nextKeyboardBacklightStep(direction: Int, isRepeat: Bool) -> Int? {
        guard let rawStep = backlightAccelerator.nextStep(direction: direction, isRepeat: isRepeat) else {
            return nil
        }
        // 亮度范围 1–100：慢按 ±5%（接近 macOS 原生 16 格手感），连按/长按平滑升档至 ±8% / ±12%
        switch rawStep {
        case 1: return 5
        case 2: return 8
        default: return 12
        }
    }

    /// 键盘亮度键按下/重复事件（按鼠标所在屏幕路由至此）：交由纯逻辑状态机驱动 1 封顶、3s 倒计时息屏与唤醒至 10
    func handleBrightnessKeyPressed(direction: Int, isRepeat: Bool, displayId: CGDirectDisplayID?) {
        guard selection.isOnline else { return }
        let previousBacklight = currentKnownBacklight
        let event: BrightnessScreenOffStateMachine.Event = direction > 0
            ? .upPressed(isRepeat: isRepeat)
            : .downPressed(isRepeat: isRepeat)
        let action = brightnessStateMachine.handle(
            event,
            currentBacklight: previousBacklight,
            nextStep: { [self] dir, rep in
                self.nextKeyboardBacklightStep(direction: dir, isRepeat: rep)
            }
        )
        applyBrightnessStateMachineAction(
            action,
            previousBacklight: previousBacklight,
            displayId: displayId
        )
    }

    /// 键盘亮度键松手事件：取消未满 3s 的倒计时并解除熄屏/唤醒后的残余 repeat 屏蔽
    func handleBrightnessKeyReleased(direction: Int) {
        let previousBacklight = currentKnownBacklight
        let event: BrightnessScreenOffStateMachine.Event = direction > 0
            ? .upReleased
            : .downReleased
        let action = brightnessStateMachine.handle(event, currentBacklight: previousBacklight)
        applyBrightnessStateMachineAction(
            action,
            previousBacklight: previousBacklight,
            displayId: holdCountdownDisplayId ?? resolveLinkedDisplayId?()
        )
    }

    /// 若当前处于 3s 息屏倒计时中（如切换目标屏或关闭亮度键接管），安全中止倒计时并恢复常规 HUD
    func cancelBrightnessHoldCountdownIfNeeded() {
        guard brightnessStateMachine.isHoldingForScreenOff else { return }
        let hudDisplayId = holdCountdownDisplayId ?? resolveLinkedDisplayId?()
        stopHoldCountdownTimer()
        brightnessStateMachine.reset()
        VolumeHUDController.shared.showBrightness(
            monitorName: profile.displayName,
            brightness: max(1, currentKnownBacklight),
            targetDisplayId: hudDisplayId
        )
    }

    /// 键盘满 3 秒息屏内部入口：先收起 HUD、对该屏幕施加纯黑传输曲线（不断开 DP 拓扑），再下发硬件背光 0
    func setBacklightToZeroForScreenOff(displayId: CGDirectDisplayID?) {
        guard selection.isOnline else { return }
        VolumeHUDController.shared.hideImmediately()

        if let targetDisplayId = displayId ?? resolveLinkedDisplayId?() {
            if DisplayBlankingTransfer.blank(displayId: targetDisplayId) {
                blankedDisplayId = targetDisplayId
            }
        }

        backlightDebounceItem?.cancel()
        backlightDebounceItem = nil
        lastKnownBacklight = 0
        setIfChanged(\.isScreenOff, to: true)
        setIfChanged(\.backlight, to: 0)
        backlightHoldUntil = Date().addingTimeInterval(3.0)
        commitBacklight(0)
    }

    private func applyBrightnessStateMachineAction(
        _ action: BrightnessScreenOffStateMachine.Action,
        previousBacklight: Int,
        displayId: CGDirectDisplayID?
    ) {
        switch action {
        case .none:
            break

        case .setBacklight(let target, let showHUD):
            stopHoldCountdownTimer()
            let isWakeFromScreenOff = (previousBacklight == 0 && target >= 1)
            if isWakeFromScreenOff {
                backlightAccelerator.reset()
                restoreBlankingForSelf(preferredDisplayId: displayId)
            }
            lastKnownBacklight = target
            setIfChanged(\.isScreenOff, to: (target == 0))
            setIfChanged(\.backlight, to: Double(target))
            backlightHoldUntil = Date().addingTimeInterval(2.5)
            if showHUD {
                VolumeHUDController.shared.showBrightness(
                    monitorName: profile.displayName,
                    brightness: target,
                    targetDisplayId: displayId
                )
            }
            if isWakeFromScreenOff || target == 0 {
                backlightDebounceItem?.cancel()
                backlightDebounceItem = nil
                commitBacklight(target)
            } else if target != previousBacklight {
                scheduleBacklightCommit(target)
            }

        case .startHoldCountdown(let duration):
            backlightAccelerator.reset()
            startHoldCountdownTimer(duration: duration, displayId: displayId)

        case .cancelHoldCountdown(let restoreHUDAtOne):
            let hudDisplayId = holdCountdownDisplayId ?? displayId ?? resolveLinkedDisplayId?()
            stopHoldCountdownTimer()
            if restoreHUDAtOne {
                VolumeHUDController.shared.showBrightness(
                    monitorName: profile.displayName,
                    brightness: 1,
                    targetDisplayId: hudDisplayId
                )
            }

        case .enterScreenOff:
            let targetDisplayId = holdCountdownDisplayId ?? displayId ?? resolveLinkedDisplayId?()
            stopHoldCountdownTimer()
            backlightAccelerator.reset()
            setBacklightToZeroForScreenOff(displayId: targetDisplayId)
        }
    }

    private func startHoldCountdownTimer(duration: TimeInterval, displayId: CGDirectDisplayID?) {
        stopHoldCountdownTimer()
        let effectiveDuration = max(duration, 0.1)
        holdCountdownDuration = effectiveDuration
        holdCountdownStartedAt = ProcessInfo.processInfo.systemUptime
        holdCountdownDisplayId = displayId

        VolumeHUDController.shared.showHoldToScreenOff(
            monitorName: profile.displayName,
            remainingSeconds: max(1, Int(ceil(effectiveDuration))),
            progress: 1.0,
            targetDisplayId: displayId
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
            let previousBacklight = currentKnownBacklight
            let targetDisplayId = holdCountdownDisplayId
            let action = brightnessStateMachine.handle(.holdTimerCompleted, currentBacklight: previousBacklight)
            applyBrightnessStateMachineAction(
                action,
                previousBacklight: previousBacklight,
                displayId: targetDisplayId
            )
            return
        }
        let remainingSeconds = max(1, Int(ceil(remaining)))
        let progress = CGFloat(remaining / max(holdCountdownDuration, 0.01))
        VolumeHUDController.shared.showHoldToScreenOff(
            monitorName: profile.displayName,
            remainingSeconds: remainingSeconds,
            progress: progress,
            targetDisplayId: holdCountdownDisplayId
        )
    }

    private func stopHoldCountdownTimer() {
        holdCountdownTimer?.invalidate()
        holdCountdownTimer = nil
        holdCountdownStartedAt = nil
        holdCountdownDisplayId = nil
    }

    private func handleExternalBacklightExitFromScreenOff(_ target: Int) {
        let action = brightnessStateMachine.handle(
            .externalBacklightChanged(target),
            currentBacklight: currentKnownBacklight
        )
        if case .cancelHoldCountdown = action {
            stopHoldCountdownTimer()
            VolumeHUDController.shared.hideImmediately()
        }
        restoreBlankingForSelf()
    }

    private func restoreBlankingForSelf(preferredDisplayId: CGDirectDisplayID? = nil) {
        if let blanked = blankedDisplayId {
            DisplayBlankingTransfer.restore(displayId: blanked)
            blankedDisplayId = nil
        }
        if let preferred = preferredDisplayId, DisplayBlankingTransfer.shared.isBlanked(preferred) {
            DisplayBlankingTransfer.restore(displayId: preferred)
        } else if let linked = resolveLinkedDisplayId?(),
                  DisplayBlankingTransfer.shared.isBlanked(linked) {
            DisplayBlankingTransfer.restore(displayId: linked)
        }
    }

    private func commitBacklight(_ predicted: Int) {
        if !isDraggingBacklight {
            backlightHoldUntil = max(backlightHoldUntil, Date().addingTimeInterval(2.0))
        }
        guard let primary = selection.primary else { return }
        let version = connectionVersion
        backlightWriteInFlightCount += 1

        let finish: (Int?) -> Void = { [weak self] confirmedValue in
            guard let self, self.connectionVersion == version else { return }
            self.backlightWriteInFlightCount = max(0, self.backlightWriteInFlightCount - 1)
            if self.isDraggingBacklight {
                if self.backlightWriteInFlightCount == 0,
                   let pending = self.pendingPreviewBacklight,
                   pending != self.lastSentPreviewBacklight,
                   self.backlightPreviewTimer == nil {
                    let now = ProcessInfo.processInfo.systemUptime
                    if now - self.lastBacklightPreviewSentAt >= Self.sliderPreviewThrottleInterval {
                        self.flushPreviewBacklightIfNeeded(now: now)
                    }
                }
                return
            }
            guard self.backlightDebounceItem == nil,
                  self.backlightWriteInFlightCount == 0 else { return }
            if let confirmedValue, (0...100).contains(confirmedValue) {
                self.lastKnownBacklight = confirmedValue
                self.setIfChanged(\.isScreenOff, to: (confirmedValue == 0))
                self.setIfChanged(\.backlight, to: Double(confirmedValue))
            }
            self.backlightHoldUntil = max(self.backlightHoldUntil, Date().addingTimeInterval(1.5))
        }

        switch primary {
        case .bluetooth:
            bleManager.send(monitorId: id, command: .backlight(predicted)) { [weak self] reply in
                MainActor.assumeIsolated {
                    guard let self else { return }
                    if let reply {
                        if reply.ok {
                            if self.bluetoothHealth.online {
                                self.setIfChanged(\.bluetoothError, to: nil)
                            }
                            finish(reply.backlight ?? predicted)
                            return
                        }
                        if predicted == 0,
                           reply.err == BleProtocol.invalidArgumentError,
                           self.adbHealth.online {
                            // 旧版显示器端 APK 不接受 BACKLIGHT 0 时，静默回退在线 ADB 写 0，不把蓝牙主通道标为故障
                            if self.bluetoothHealth.online {
                                self.setIfChanged(\.bluetoothError, to: nil)
                            }
                            self.writeBacklightViaAdb(0, completion: finish)
                            return
                        }
                        if self.bluetoothHealth.online {
                            self.recordBleCommandError(response: reply, commandName: .backlight)
                        }
                        finish(nil)
                    } else if self.adbHealth.online {
                        self.markPrimaryFailed(.bluetooth)
                        self.writeBacklightViaAdb(predicted, completion: finish)
                    } else {
                        if self.bluetoothHealth.online {
                            self.recordBleCommandError(response: nil, commandName: .backlight)
                        }
                        finish(nil)
                    }
                }
            }
        case .adb:
            writeBacklightViaAdb(predicted, completion: finish)
        }
    }

    private func writeBacklightViaAdb(_ predicted: Int, completion: @escaping (Int?) -> Void) {
        guard let address = profile.adb.normalizedAddress else {
            completion(nil)
            return
        }
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            guard Adb.connect(address: address) else {
                Task { @MainActor [weak self] in
                    self?.markPrimaryFailed(.adb)
                    completion(nil)
                }
                return
            }
            Mtk.setBacklight(predicted, address: address)
            Mtk.refreshPQ(address: address)
            if predicted >= 1 {
                _ = Adb.shell("settings put global picture_backlight \(predicted)", address: address)
                _ = Adb.shell("settings put global xiaomi_picture_backlight \(predicted)", address: address)
            }
            Task { @MainActor in
                completion(predicted)
            }
        }
    }

    // MARK: - 画面模式与 MiniLED 精密控光（双通道 + 旧版 BLE APK 自动回退无线 ADB）

    func setPictureMode(_ mode: PictureMode) {
        guard let primary = selection.primary else { return }
        let targetRaw = mode.targetRawValue(isHdr: isHdr)
        setIfChanged(\.pictureMode, to: mode)
        setIfChanged(\.rawPictureMode, to: targetRaw)
        pictureHoldUntil = Date().addingTimeInterval(2.0)
        // 切换画面模式会联动加载该模式对应的背光与控光参数，释放旧保持窗口以同步最新值
        backlightDebounceItem?.cancel()
        backlightDebounceItem = nil
        if isScreenOff || blankedDisplayId != nil {
            handleExternalBacklightExitFromScreenOff(1)
            setIfChanged(\.isScreenOff, to: false)
        }
        backlightHoldUntil = .distantPast
        dimmingHoldUntil = .distantPast

        switch primary {
        case .bluetooth:
            let command = BleProtocol.Command.picmode(targetRaw)
            bleManager.send(monitorId: id, command: command) { [weak self] response in
                MainActor.assumeIsolated {
                    guard let self else { return }
                    if let response, response.ok {
                        self.setIfChanged(\.bluetoothError, to: nil)
                        self.pictureHoldUntil = .distantPast
                        self.applyBleState(response)
                        // 主动触发一次完整状态刷新，同步新模式下的最新背光与控光档位
                        self.refreshBleState()
                        return
                    }
                    switch TransportRouter.decideBleFallback(response: response, adb: self.adbHealth) {
                    case .fallbackViaAdbKeepingBle:
                        self.setIfChanged(\.bluetoothError, to: nil)
                        self.setPictureModeViaAdb(mode, allowBleFallback: false)
                    case .failoverToAdb:
                        self.markPrimaryFailed(.bluetooth)
                        self.setPictureModeViaAdb(mode, allowBleFallback: false)
                    case .none:
                        if BleProtocol.isUnknownCommandError(response?.err), self.profile.hasAdb {
                            self.setIfChanged(\.bluetoothError, to: nil)
                            self.setPictureModeViaAdb(mode, allowBleFallback: false)
                        } else {
                            self.recordBleCommandError(response: response, commandName: command.name)
                            self.refreshBleState(after: self.bluetoothError)
                        }
                    }
                }
            }
        case .adb:
            setPictureModeViaAdb(mode, allowBleFallback: bluetoothHealth.online)
        }
    }

    private func setPictureModeViaAdb(_ mode: PictureMode, allowBleFallback: Bool) {
        guard let address = profile.adb.normalizedAddress else { return }
        let version = connectionVersion
        let cachedHdr = isHdr
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            let probe = Adb.probe(address: address)
            guard probe.online else {
                Task { @MainActor [weak self] in
                    guard let self, self.connectionVersion == version else { return }
                    self.markPrimaryFailed(.adb)
                    if allowBleFallback && self.bluetoothHealth.online {
                        self.setPictureMode(mode)
                    }
                }
                return
            }
            let liveHdr = DevicePicture.readPictureMode(address: address, allowMtkFallback: false)?.isHdr ?? cachedHdr
            let writtenRaw = DevicePicture.setPictureMode(mode, isHdr: liveHdr, address: address)
            // 等待画质服务加载新模式的背光与精密控光档位后回读同步
            Thread.sleep(forTimeInterval: 0.3)
            let updatedPic = DevicePicture.readPictureMode(address: address)
                ?? PictureModeState(rawValue: writtenRaw)
            let updatedBacklight = Int(Adb.shell("settings get global picture_backlight", address: address) ?? "")
            let updatedDimming = DevicePicture.readLocalDimming(address: address)

            Task { @MainActor [weak self] in
                guard let self, self.connectionVersion == version else { return }
                var nextAdbHealth = self.adbHealth
                nextAdbHealth.online = true
                if let ms = probe.latencyMs {
                    nextAdbHealth.recordLatencySample(ms)
                }
                self.setIfChanged(\.adbHealth, to: nextAdbHealth)
                self.pictureHoldUntil = .distantPast
                self.applyPictureModeState(updatedPic)
                if let updatedBacklight, (1...100).contains(updatedBacklight), !self.isBacklightBusy {
                    self.lastKnownBacklight = updatedBacklight
                    self.setIfChanged(\.isScreenOff, to: false)
                    self.setIfChanged(\.backlight, to: Double(updatedBacklight))
                }
                if let updatedDimming {
                    self.setIfChanged(\.localDimming, to: updatedDimming)
                }
                self.recomputeRouting()
            }
        }
    }

    func setLocalDimming(_ level: LocalDimmingLevel) {
        guard let primary = selection.primary else { return }
        setIfChanged(\.localDimming, to: level)
        dimmingHoldUntil = Date().addingTimeInterval(2.0)

        switch primary {
        case .bluetooth:
            let command = BleProtocol.Command.dimming(level.rawValue)
            bleManager.send(monitorId: id, command: command) { [weak self] response in
                MainActor.assumeIsolated {
                    guard let self else { return }
                    if let response, response.ok {
                        self.setIfChanged(\.bluetoothError, to: nil)
                        if let rawDim = response.localDimming,
                           let confirmed = LocalDimmingLevel(rawValue: rawDim) {
                            self.setIfChanged(\.localDimming, to: confirmed)
                        }
                        return
                    }
                    switch TransportRouter.decideBleFallback(response: response, adb: self.adbHealth) {
                    case .fallbackViaAdbKeepingBle:
                        self.setIfChanged(\.bluetoothError, to: nil)
                        self.setLocalDimmingViaAdb(level, allowBleFallback: false)
                    case .failoverToAdb:
                        self.markPrimaryFailed(.bluetooth)
                        self.setLocalDimmingViaAdb(level, allowBleFallback: false)
                    case .none:
                        if BleProtocol.isUnknownCommandError(response?.err), self.profile.hasAdb {
                            self.setIfChanged(\.bluetoothError, to: nil)
                            self.setLocalDimmingViaAdb(level, allowBleFallback: false)
                        } else {
                            self.recordBleCommandError(response: response, commandName: command.name)
                            self.refreshBleState(after: self.bluetoothError)
                        }
                    }
                }
            }
        case .adb:
            setLocalDimmingViaAdb(level, allowBleFallback: bluetoothHealth.online)
        }
    }

    private func setLocalDimmingViaAdb(_ level: LocalDimmingLevel, allowBleFallback: Bool) {
        guard let address = profile.adb.normalizedAddress else { return }
        let version = connectionVersion
        let needDeployJar = !jarReady
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            let probe = Adb.probe(address: address)
            guard probe.online else {
                Task { @MainActor [weak self] in
                    guard let self, self.connectionVersion == version else { return }
                    self.markPrimaryFailed(.adb)
                    if allowBleFallback && self.bluetoothHealth.online {
                        self.setLocalDimming(level)
                    }
                }
                return
            }
            if needDeployJar {
                _ = Mtk.deployJar(address: address)
            }
            DevicePicture.setLocalDimming(level, address: address)
            let verified = DevicePicture.readLocalDimming(address: address) ?? level

            Task { @MainActor [weak self] in
                guard let self, self.connectionVersion == version else { return }
                if needDeployJar {
                    self.jarReady = true
                }
                var nextAdbHealth = self.adbHealth
                nextAdbHealth.online = true
                if let ms = probe.latencyMs {
                    nextAdbHealth.recordLatencySample(ms)
                }
                self.setIfChanged(\.adbHealth, to: nextAdbHealth)
                self.setIfChanged(\.localDimming, to: verified)
                self.dimmingHoldUntil = Date().addingTimeInterval(1.0)
                self.recomputeRouting()
            }
        }
    }

    // MARK: - 手动显示拓扑重建双通道原语（蓝牙优先，无线 ADB 无损自动回退）

    private final class TopologyAdbProbeBox {
        var polledSource: Int?
        var finished = false
    }

    /// 手动触发显示拓扑重建前的通道催醒与状态刷新（仅用户主动点击时调用，绝不后台自动触发）：
    /// - 立即打破退避定时器催醒蓝牙重连，并发启动无线 ADB 快速探测（顺带刷新 `last.source` 并预部署 `HpdDirectTool.jar`）；
    /// - 若双通道均未在线，最多轮询等待 4.2s（150ms 步进），任一通道就绪即立刻退出等待；
    /// - 通道就绪后强制刷新最新输入源（不沿用旧缓存）。
    func prepareForTopologyRebuild() async {
        let version = connectionVersion

        // 1. 催醒蓝牙重连：打破长达 15s 的 retrying 退避或 8s 旧缓存 UUID 盲连等待，立即发起广播扫描握手
        if profile.hasBluetooth
            && !bluetoothHealth.online
            && bluetoothStatus != .ready
            && bluetoothStatus != .authenticating {
            bleManager.reconnect(monitorId: id)
        }

        // 2. 并发在后台启动一次 ADB 快速探测（在线时刷新最新 last.source 并预部署 HpdDirectTool.jar）
        let adbBox = TopologyAdbProbeBox()
        if profile.hasAdb, let address = profile.adb.normalizedAddress {
            Task { @MainActor [weak self] in
                let outcome = await withCheckedContinuation { (continuation: CheckedContinuation<(adbFound: Bool, probe: AdbProbeResult?, source: Int?), Never>) in
                    DispatchQueue.global(qos: .userInitiated).async {
                        guard Adb.binary() != nil else {
                            continuation.resume(returning: (false, nil, nil))
                            return
                        }
                        let probe = Adb.probeDetailed(address: address)
                        var polledSource: Int?
                        if probe.online {
                            if let raw = Adb.shell("settings get global mitv.tvplayer.hdmi.last.source", address: address) {
                                polledSource = Int(raw.trimmingCharacters(in: .whitespacesAndNewlines))
                            }
                            _ = HpdAdbRunner.deployJarIfNeeded(address: address)
                        }
                        continuation.resume(returning: (true, probe, polledSource))
                    }
                }
                adbBox.polledSource = outcome.source
                adbBox.finished = true
                guard let self, self.connectionVersion == version else { return }
                if !outcome.adbFound {
                    self.setIfChanged(\.adbMissing, to: true)
                    var nextAdbHealth = self.adbHealth
                    nextAdbHealth.online = false
                    nextAdbHealth.latencyMs = nil
                    nextAdbHealth.smoothedLatencyMs = nil
                    self.setIfChanged(\.adbHealth, to: nextAdbHealth)
                    self.recomputeRouting()
                } else if let probe = outcome.probe {
                    self.setIfChanged(\.adbMissing, to: false)
                    var nextAdbHealth = self.adbHealth
                    nextAdbHealth.online = probe.online
                    if probe.online {
                        if let ms = probe.latencyMs {
                            nextAdbHealth.recordLatencySample(ms)
                        }
                    } else {
                        nextAdbHealth.latencyMs = nil
                        nextAdbHealth.smoothedLatencyMs = nil
                    }
                    self.setIfChanged(\.adbHealth, to: nextAdbHealth)
                    self.setIfChanged(\.adbError, to: probe.errorDetail)
                    self.setIfChanged(\.adbNeedsLocalNetwork, to: probe.needsLocalNetworkPermission)
                    self.recomputeRouting()
                }
            }
        } else {
            adbBox.finished = true
        }

        // 双通道均未就绪时最多等待 4.2s（150ms 轮询），一旦任一通道在线立即提前退出
        if !online && bluetoothStatus != .ready && !adbHealth.online {
            let maxWaitNs: UInt64 = 4_200_000_000
            let pollStepNs: UInt64 = 150_000_000
            let deadline = DispatchTime.now().uptimeNanoseconds + maxWaitNs
            while true {
                if Task.isCancelled || connectionVersion != version {
                    return
                }
                if bluetoothHealth.online || bluetoothStatus == .ready || adbHealth.online {
                    break
                }
                let now = DispatchTime.now().uptimeNanoseconds
                if now >= deadline {
                    break
                }
                try? await Task.sleep(nanoseconds: min(pollStepNs, deadline - now))
            }
        }

        guard !Task.isCancelled, connectionVersion == version else { return }

        // 3. 强制刷新实时输入源
        if bluetoothHealth.online || bluetoothStatus == .ready {
            if let response = await sendBleRawAsync(.state), response.ok {
                applyBleState(response)
            }
        } else if adbHealth.online {
            if !adbBox.finished {
                let refreshDeadline = DispatchTime.now().uptimeNanoseconds + 2_000_000_000
                while !adbBox.finished {
                    if Task.isCancelled || connectionVersion != version {
                        return
                    }
                    if bluetoothHealth.online || bluetoothStatus == .ready {
                        if let response = await sendBleRawAsync(.state), response.ok {
                            applyBleState(response)
                        }
                        return
                    }
                    let now = DispatchTime.now().uptimeNanoseconds
                    if now >= refreshDeadline {
                        break
                    }
                    try? await Task.sleep(nanoseconds: min(100_000_000, refreshDeadline - now))
                }
            }
            if adbHealth.online, let polledSource = adbBox.polledSource {
                setIfChanged(\.currentSource, to: polledSource)
            }
        }
    }

    /// 申请 HPD 临时租约（蓝牙优先；失败/超时/旧版 APK `unknown_command` 时无损回退无线 ADB，不踢断已有 BLE 会话）
    func performHpdHold(source: Int, leaseMs: Int) async -> Bool {
        let startedAt = DispatchTime.now().uptimeNanoseconds
        let clampedLease = min(max(leaseMs, 500), 15_000)
        let result = await performHpdHoldChannel(source: source, leaseMs: leaseMs)
        logHpdPrimitive(
            op: "hold",
            channel: result.channel,
            source: source,
            durationMs: Int((DispatchTime.now().uptimeNanoseconds - startedAt) / 1_000_000),
            detail: "lease=\(clampedLease)ms",
            success: result.ok
        )
        return result.ok
    }

    private func performHpdHoldChannel(source: Int, leaseMs: Int) async -> (ok: Bool, channel: String) {
        let effectiveSource = BleProtocol.isValidHpdSource(source) ? source : 0
        let clampedLease = min(max(leaseMs, 500), 15_000)

        if bluetoothHealth.online || bluetoothStatus == .ready {
            let response = await sendBleRawAsync(.hpdHold(source: effectiveSource, leaseMs: clampedLease))
            if response?.ok == true {
                if bluetoothHealth.online {
                    setIfChanged(\.bluetoothError, to: nil)
                }
                activeHpdLeaseTransport = .bluetooth
                return (true, "BLE")
            }
        }

        guard profile.hasAdb, let address = profile.adb.normalizedAddress else {
            return (false, "none")
        }
        let version = connectionVersion
        let outcome = await withCheckedContinuation { (continuation: CheckedContinuation<(ok: Bool, latencyMs: Int?, mode: String?), Never>) in
            DispatchQueue.global(qos: .userInitiated).async {
                guard Adb.binary() != nil else {
                    continuation.resume(returning: (false, nil, nil))
                    return
                }
                let probe = Adb.probeDetailed(address: address)
                guard probe.online else {
                    continuation.resume(returning: (false, nil, nil))
                    return
                }
                let resolvedMode = Self.resolveAdbHpdMode(source: effectiveSource, address: address)
                _ = HpdAdbRunner.deployJarIfNeeded(address: address)
                HpdAdbRunner.hold(mode: resolvedMode, leaseMs: clampedLease, address: address)
                continuation.resume(returning: (true, probe.latencyMs, resolvedMode))
            }
        }
        guard outcome.ok else { return (false, "ADB") }
        if connectionVersion == version {
            setIfChanged(\.adbMissing, to: false)
            var nextAdbHealth = adbHealth
            nextAdbHealth.online = true
            if let ms = outcome.latencyMs {
                nextAdbHealth.recordLatencySample(ms)
            }
            setIfChanged(\.adbHealth, to: nextAdbHealth)
            setIfChanged(\.adbError, to: nil)
            setIfChanged(\.adbNeedsLocalNetwork, to: false)
            recomputeRouting()
            activeHpdLeaseTransport = .adb(mode: outcome.mode ?? HpdAdbRunner.mode(for: effectiveSource))
        }
        return (true, "ADB")
    }

    /// HPD 原语可观测性日志（监视器名 / 通道 / 源 / 耗时 / 成败）
    private func logHpdPrimitive(op: String, channel: String, source: Int, durationMs: Int, detail: String?, success: Bool) {
        let extra = detail.map { ", \($0)" } ?? ""
        let message = "[\(profile.displayName)] HPD \(op) \(success ? "成功" : "失败") (channel=\(channel), source=\(source)\(extra), 耗时=\(durationMs)ms)"
        if success {
            AppLogger.shared.info(message, category: .topology)
        } else {
            AppLogger.shared.warning(message, category: .topology)
        }
    }

    /// 提前释放 HPD 租约并恢复原始寄存器值（按最近一次 hold 通道优先释放，BLE 失败自动回退无线 ADB，确保 100% 归还）
    func performHpdRelease(source: Int) async {
        let startedAt = DispatchTime.now().uptimeNanoseconds
        let result = await performHpdReleaseChannel(source: source)
        logHpdPrimitive(
            op: "release",
            channel: result.channel,
            source: source,
            durationMs: Int((DispatchTime.now().uptimeNanoseconds - startedAt) / 1_000_000),
            detail: nil,
            success: result.ok
        )
    }

    private func performHpdReleaseChannel(source: Int) async -> (ok: Bool, channel: String) {
        let effectiveSource = BleProtocol.isValidHpdSource(source) ? source : 0
        let recorded = activeHpdLeaseTransport
        activeHpdLeaseTransport = nil

        if case .adb(let recordedMode) = recorded,
           profile.hasAdb,
           let address = profile.adb.normalizedAddress {
            await withCheckedContinuation { (continuation: CheckedContinuation<Void, Never>) in
                DispatchQueue.global(qos: .userInitiated).async {
                    HpdAdbRunner.release(mode: recordedMode, address: address)
                    continuation.resume()
                }
            }
            return (true, "ADB")
        }

        if bluetoothHealth.online || bluetoothStatus == .ready {
            let response = await sendBleRawAsync(.hpdRelease(source: effectiveSource))
            if response?.ok == true {
                if bluetoothHealth.online {
                    setIfChanged(\.bluetoothError, to: nil)
                }
                return (true, "BLE")
            }
        }

        guard profile.hasAdb, let address = profile.adb.normalizedAddress else { return (false, "none") }
        let adbAttempted: Bool = await withCheckedContinuation { (continuation: CheckedContinuation<Bool, Never>) in
            DispatchQueue.global(qos: .userInitiated).async {
                guard Adb.binary() != nil else {
                    continuation.resume(returning: false)
                    return
                }
                let resolvedMode = Self.resolveAdbHpdMode(source: effectiveSource, address: address)
                HpdAdbRunner.release(mode: resolvedMode, address: address)
                continuation.resume(returning: true)
            }
        }
        return (adbAttempted, "ADB")
    }

    /// 触发单次 HPD 脉冲催醒链路重握手（蓝牙优先，失败或旧版 APK 未知命令时自动回退无线 ADB）
    func performHpdPulse(source: Int, holdMs: Int) async -> Bool {
        let startedAt = DispatchTime.now().uptimeNanoseconds
        let clampedHold = min(max(holdMs, 300), 5_000)
        let result = await performHpdPulseChannel(source: source, holdMs: holdMs)
        logHpdPrimitive(
            op: "pulse",
            channel: result.channel,
            source: source,
            durationMs: Int((DispatchTime.now().uptimeNanoseconds - startedAt) / 1_000_000),
            detail: "hold=\(clampedHold)ms",
            success: result.ok
        )
        return result.ok
    }

    private func performHpdPulseChannel(source: Int, holdMs: Int) async -> (ok: Bool, channel: String) {
        let effectiveSource = BleProtocol.isValidHpdSource(source) ? source : 0
        let clampedHold = min(max(holdMs, 300), 5_000)

        if bluetoothHealth.online || bluetoothStatus == .ready {
            let response = await sendBleRawAsync(.hpdPulse(source: effectiveSource, holdMs: clampedHold))
            if response?.ok == true {
                if bluetoothHealth.online {
                    setIfChanged(\.bluetoothError, to: nil)
                }
                return (true, "BLE")
            }
        }

        guard profile.hasAdb, let address = profile.adb.normalizedAddress else {
            return (false, "none")
        }
        let version = connectionVersion
        let outcome = await withCheckedContinuation { (continuation: CheckedContinuation<(ok: Bool, latencyMs: Int?), Never>) in
            DispatchQueue.global(qos: .userInitiated).async {
                guard Adb.binary() != nil else {
                    continuation.resume(returning: (false, nil))
                    return
                }
                let probe = Adb.probeDetailed(address: address)
                guard probe.online else {
                    continuation.resume(returning: (false, nil))
                    return
                }
                let resolvedMode = Self.resolveAdbHpdMode(source: effectiveSource, address: address)
                _ = HpdAdbRunner.deployJarIfNeeded(address: address)
                HpdAdbRunner.pulse(mode: resolvedMode, holdMs: clampedHold, address: address)
                continuation.resume(returning: (true, probe.latencyMs))
            }
        }
        guard outcome.ok else { return (false, "ADB") }
        if connectionVersion == version {
            setIfChanged(\.adbMissing, to: false)
            var nextAdbHealth = adbHealth
            nextAdbHealth.online = true
            if let ms = outcome.latencyMs {
                nextAdbHealth.recordLatencySample(ms)
            }
            setIfChanged(\.adbHealth, to: nextAdbHealth)
            setIfChanged(\.adbError, to: nil)
            setIfChanged(\.adbNeedsLocalNetwork, to: false)
            recomputeRouting()
        }
        return (true, "ADB")
    }

    /// 重建失败诊断前的轻量状态刷新：BLE 在线时发一次 `STATE` 以更新 `pluggedPorts`（ADB 在线则靠既有快照，不另起探测）
    func refreshStateForTopologyDiagnostics() async {
        guard bluetoothHealth.online || bluetoothStatus == .ready else { return }
        if let response = await sendBleRawAsync(.state), response.ok {
            applyBleState(response)
        }
    }

    /// 拓扑重建专用切源：蓝牙优先（零断连拉回前台），蓝牙离线或失败时再回退无线 ADB
    func switchSourceForTopology(_ sourceId: Int) async -> Bool {
        guard SourceItem.all.contains(where: { $0.id == sourceId }) else { return false }
        stopHoldCountdownTimer()
        brightnessStateMachine.reset()
        restoreBlankingForSelf()
        if isScreenOff {
            isScreenOff = false
        }

        if bluetoothHealth.online || bluetoothStatus == .ready {
            let response = await sendBleRawAsync(.source(sourceId))
            if response?.ok == true {
                if bluetoothHealth.online {
                    setIfChanged(\.bluetoothError, to: nil)
                }
                setIfChanged(\.currentSource, to: response?.source ?? sourceId)
                AppLogger.shared.info("[\(profile.displayName)] 拓扑重建 BLE 切源成功 (id=\(currentSource ?? sourceId))", category: .input)
                handlePortHostSourceSwitched()
                return true
            }
            AppLogger.shared.warning("[\(profile.displayName)] 拓扑重建 BLE 切源失败 (err=\(response?.err ?? "no_response"))，尝试 ADB 回退", category: .input)
        }

        // 仅当蓝牙未在线或蓝牙返回失败时，回退无线 ADB 切源
        if profile.hasAdb, let address = profile.adb.normalizedAddress {
            if await forceSwitchSourceViaAdb(sourceId, address: address, allowConnect: true) {
                setIfChanged(\.currentSource, to: sourceId)
                AppLogger.shared.info("[\(profile.displayName)] 拓扑重建 ADB 切源成功 (id=\(sourceId))", category: .input)
                handlePortHostSourceSwitched()
                return true
            }
        }

        AppLogger.shared.error("[\(profile.displayName)] 拓扑重建切源失败（双通道均不可用，id=\(sourceId)）", category: .input)
        return false
    }

    func sendBleRawAsync(_ command: BleProtocol.Command) async -> BleProtocol.Response? {
        await withCheckedContinuation { continuation in
            bleManager.send(monitorId: id, command: command) { response in
                continuation.resume(returning: response)
            }
        }
    }

    private func forceSwitchSourceViaAdb(_ sourceId: Int, address: String, allowConnect: Bool) async -> Bool {
        let version = connectionVersion
        let outcome = await withCheckedContinuation { (continuation: CheckedContinuation<(ok: Bool, latencyMs: Int?), Never>) in
            DispatchQueue.global(qos: .userInitiated).async {
                guard Adb.binary() != nil else {
                    continuation.resume(returning: (false, nil))
                    return
                }
                let latencyMs: Int?
                if allowConnect {
                    let probe = Adb.probeDetailed(address: address)
                    guard probe.online else {
                        continuation.resume(returning: (false, nil))
                        return
                    }
                    latencyMs = probe.latencyMs
                } else {
                    let start = DispatchTime.now()
                    guard let state = Adb.exec(["get-state"], address: address, timeout: 0.8),
                          state.code == 0,
                          state.out == "device" else {
                        continuation.resume(returning: (false, nil))
                        return
                    }
                    let elapsed = Int((DispatchTime.now().uptimeNanoseconds - start.uptimeNanoseconds) / 1_000_000)
                    latencyMs = max(1, elapsed)
                }

                let rawLast = Adb.shell("settings get global mitv.tvplayer.hdmi.last.source", address: address)?
                    .trimmingCharacters(in: .whitespacesAndNewlines)
                if Int(rawLast ?? "") != sourceId {
                    _ = Adb.shell("am force-stop com.xiaomi.mitv.tvplayer", address: address)
                }
                _ = Adb.shell(
                    "am start -a com.xiaomi.mitv.tvplayer.EXTSRC_PLAY "
                        + "-n com.xiaomi.mitv.tvplayer/.ExternalSourceActivity "
                        + "--ei input \(sourceId) -f 0x10000000",
                    address: address
                )
                continuation.resume(returning: (true, latencyMs))
            }
        }
        guard outcome.ok else { return false }
        if connectionVersion == version {
            setIfChanged(\.adbMissing, to: false)
            var nextAdbHealth = adbHealth
            nextAdbHealth.online = true
            if let ms = outcome.latencyMs {
                nextAdbHealth.recordLatencySample(ms)
            }
            setIfChanged(\.adbHealth, to: nextAdbHealth)
            setIfChanged(\.adbError, to: nil)
            setIfChanged(\.adbNeedsLocalNetwork, to: false)
            recomputeRouting()
        }
        return true
    }

    private nonisolated static func resolveAdbHpdMode(source: Int, address: String) -> String {
        if source == 0 {
            if let raw = Adb.shell("settings get global mitv.tvplayer.hdmi.last.source", address: address),
               let parsed = Int(raw.trimmingCharacters(in: .whitespacesAndNewlines)) {
                return HpdAdbRunner.mode(for: parsed)
            }
            return "auto"
        }
        return HpdAdbRunner.mode(for: source)
    }
}

extension MonitorController {
    // A UI prediction or the last cached value must never acknowledge a hardware command.
    func gpuiObservedValue(source: Bool) async -> Int? {
        if bluetoothHealth.online || bluetoothStatus == .ready,
           let snapshot = await sendBleRawAsync(.state), snapshot.ok,
           let value = source ? snapshot.source : snapshot.backlight {
            return value
        }
        guard adbHealth.online, let address = profile.adb.normalizedAddress else { return nil }
        return await Task.detached(priority: .utility) {
            if !source, let level = Mtk.readBacklight(address: address) { return level }
            let key = source ? "mitv.tvplayer.hdmi.last.source" : "picture_backlight"
            return Adb.shell("settings get global " + key, address: address)
                .flatMap { Int($0.trimmingCharacters(in: .whitespacesAndNewlines)) }
        }.value
    }
}
