import AppKit
import CoreBluetooth
import Foundation

enum BleAuthorizationStatus: Equatable {
    case notDetermined
    case allowed
    case denied
    case restricted

    init(_ authorization: CBManagerAuthorization) {
        switch authorization {
        case .notDetermined:
            self = .notDetermined
        case .allowedAlways:
            self = .allowed
        case .denied:
            self = .denied
        case .restricted:
            self = .restricted
        @unknown default:
            self = .notDetermined
        }
    }

    var isGranted: Bool {
        self == .allowed
    }
}

enum BleStatus: Equatable {
    case stopped, waiting, unavailable, poweredOff, permissionDenied
    case scanning, connecting, authenticating, ready, retrying, authFailed, invalidToken

    var label: String {
        switch self {
        case .stopped: return "已停止"
        case .waiting: return "等待蓝牙"
        case .unavailable: return "蓝牙不可用"
        case .poweredOff: return "蓝牙已关闭"
        case .permissionDenied: return "未授权蓝牙访问"
        case .scanning: return "正在搜索显示器"
        case .connecting: return "正在连接显示器"
        case .authenticating: return "正在验证 Token"
        case .ready: return "蓝牙已连接"
        case .retrying: return "等待蓝牙重连"
        case .authFailed: return "蓝牙 Token 验证失败，请核对显示器状态页显示的 Token"
        case .invalidToken: return "蓝牙 Token 格式无效"
        }
    }
}

struct DiscoveredBleMonitor: Identifiable, Equatable {
    let peripheralUUID: UUID
    let deviceId: String?
    let name: String
    let rssi: Int
    let lastSeen: Date

    var id: String { deviceId ?? peripheralUUID.uuidString }

    /// 合并同一外设的新旧扫描结果。设备短 ID 只出现在扫描响应里，
    /// 仅含广播包的回调拿不到它——此时沿用之前已识别的 ID，避免同一台显示器被误标为「旧版 APK」。
    func merged(over previous: DiscoveredBleMonitor?) -> DiscoveredBleMonitor {
        guard let previous, previous.peripheralUUID == peripheralUUID, deviceId == nil,
              previous.deviceId != nil else { return self }
        return DiscoveredBleMonitor(
            peripheralUUID: peripheralUUID,
            deviceId: previous.deviceId,
            name: name,
            rssi: rssi,
            lastSeen: lastSeen
        )
    }

    var displaySubtitle: String {
        if let deviceId {
            return "ID \(Config.formatDeviceId(deviceId)) · \(rssi) dBm"
        }
        return "旧版 APK · \(rssi) dBm"
    }
}

struct BleTarget: Equatable {
    let monitorId: UUID
    let token: String
    let deviceId: String?
    let preferredPeripheralUUID: UUID?
}

/// 共享 Core Bluetooth 管理器（全部在主队列运行）：
/// - 单一 CBCentralManager 并发管理多台显示器的 BLE 连接与自动重连
/// - 优先按 APK 广播的 8 位持久化设备短 ID 精准绑定，彻底避免双屏串台，同时兼容旧版无 ID APK
/// - 每次 AUTH 成功后自动 PING 采样真实 RTT（毫秒），供双通道路由择优
final class BleManager: NSObject, CBCentralManagerDelegate, CBPeripheralDelegate {
    private final class Request {
        let command: BleProtocol.CommandName
        let data: Data
        let startedAt: DispatchTime
        let completion: (BleProtocol.Response?, Int?) -> Void
        var sent = 0
        var awaitingWrite = false
        var response: BleProtocol.Response?

        init(
            command: BleProtocol.CommandName,
            data: Data,
            completion: @escaping (BleProtocol.Response?, Int?) -> Void
        ) {
            self.command = command
            self.data = data
            self.startedAt = DispatchTime.now()
            self.completion = completion
        }
    }

    private final class Session {
        let monitorId: UUID
        var target: BleTarget
        var authData: Data?
        var status: BleStatus = .stopped
        var latencyMs: Int?
        var peripheral: CBPeripheral?
        var command: CBCharacteristic?
        var response: CBCharacteristic?
        var pending: [Request] = []
        var inFlight: Request?
        var lines = BleProtocol.LineBuffer()
        var retryDelay: TimeInterval = 1
        var triedPreferred = false
        var rejectedPeripherals: Set<UUID> = []
        var timer: DispatchWorkItem?
        var pingTimer: DispatchWorkItem?

        init(target: BleTarget, authData: Data?) {
            self.monitorId = target.monitorId
            self.target = target
            self.authData = authData
        }
    }

    private let serviceUUID = CBUUID(string: BleProtocol.serviceUUID)
    private let commandUUID = CBUUID(string: BleProtocol.commandUUID)
    private let responseUUID = CBUUID(string: BleProtocol.responseUUID)
    private var central: CBCentralManager?
    private var sessions: [UUID: Session] = [:]
    private var isDiscovering = false
    private var scanningWithDuplicates = false
    /// 以外设 UUID 为键：同一台显示器的广播包与扫描响应会分别回调，不能拆成两条
    private var discovered: [UUID: DiscoveredBleMonitor] = [:]

    var onStatus: ((_ monitorId: UUID, _ status: BleStatus, _ latencyMs: Int?) -> Void)?
    var onIdentify: ((_ monitorId: UUID, _ deviceId: String?, _ peripheralUUID: UUID) -> Void)?
    var onState: ((_ monitorId: UUID, _ response: BleProtocol.Response) -> Void)?
    var onDiscoveryUpdate: (([DiscoveredBleMonitor]) -> Void)?
    var onCentralStateChange: ((BleStatus) -> Void)?

    var centralStatus: BleStatus {
        guard let central else { return .waiting }
        return mapCentralState(central.state)
    }

    var authorizationState: BleAuthorizationStatus {
        BleAuthorizationStatus(CBCentralManager.authorization)
    }

    /// 启动阶段立即初始化 CBCentralManager，使系统在首次打开应用时即刻弹出蓝牙授权框，
    /// 而不必等到配置显示器或手动扫描才触发。
    func prewarmAuthorization() {
        ensureCentral()
        if let central {
            onCentralStateChange?(mapCentralState(central.state))
        }
    }

    func openBluetoothPrivacySettings() {
        if let url = URL(string: "x-apple.systempreferences:com.apple.preference.security?Privacy_Bluetooth") {
            NSWorkspace.shared.open(url)
        }
    }

    // MARK: - 多显示器会话管理

    func setTarget(_ target: BleTarget) {
        configureTarget(target, skipPreferredIfIdentified: false)
    }

    func removeTarget(monitorId: UUID) {
        guard let session = sessions.removeValue(forKey: monitorId) else { return }
        session.authData = nil
        closeConnection(for: session)
        setStatus(session, .stopped, latencyMs: nil)
        updateScanningState()
    }

    func reconnect(monitorId: UUID) {
        guard let session = sessions[monitorId] else { return }
        let target = session.target
        // 已有 8 位设备短 ID 的新版 APK 持续在 Service Data 广播 ID，主动扫描 ~0.2s 即可命中真实活跃外设；
        // 跳过旧缓存 preferredPeripheralUUID，避免休眠唤醒后 RPA 轮换盲等 8 秒死连接。
        configureTarget(target, skipPreferredIfIdentified: true)
    }

    /// 判断某会话状态是否应被 `reconnectIfNeeded` 立即打断退避/过期扫描（不打断已在线或正在握手中的健康会话）
    static func shouldInterruptForReconnect(status: BleStatus) -> Bool {
        switch status {
        case .ready, .connecting, .authenticating, .authFailed, .invalidToken:
            return false
        case .retrying, .scanning, .waiting, .stopped, .poweredOff, .unavailable, .permissionDenied:
            return true
        }
    }

    /// 立即唤醒所有已配置但未在线（如处于退避定时器等待或休眠后过期扫描中）的 BLE 会话，不打断健康连接。
    func reconnectAllIfNeeded() {
        for monitorId in Array(sessions.keys) {
            reconnectIfNeeded(monitorId: monitorId)
        }
    }

    /// 立即打断指定显示器的退避等待或过期扫描并启动新一轮重连（若已在线或正在连接/认证握手则原样保持）。
    func reconnectIfNeeded(monitorId: UUID) {
        guard let session = sessions[monitorId],
              session.authData != nil,
              Self.shouldInterruptForReconnect(status: session.status) else {
            return
        }

        let wasScanning = (session.status == .scanning)
        session.timer?.cancel()
        session.timer = nil
        session.retryDelay = 1
        session.triedPreferred = false
        session.rejectedPeripherals.removeAll()

        ensureCentral()
        guard let central else { return }
        if central.state == .poweredOn {
            if wasScanning && central.isScanning {
                central.stopScan()
                scanningWithDuplicates = false
            }
            discover(for: session)
        } else {
            applyCentralState(central, to: session)
        }
    }

    private func configureTarget(_ target: BleTarget, skipPreferredIfIdentified: Bool) {
        removeTarget(monitorId: target.monitorId)

        guard let authData = try? BleProtocol.Command.auth(target.token).encode() else {
            let session = Session(target: target, authData: nil)
            sessions[target.monitorId] = session
            setStatus(session, .invalidToken, latencyMs: nil)
            return
        }

        let session = Session(target: target, authData: authData)
        session.triedPreferred = skipPreferredIfIdentified && (target.deviceId != nil)
        session.retryDelay = 1
        sessions[target.monitorId] = session
        setStatus(session, .waiting, latencyMs: nil)

        ensureCentral()
        if let central {
            if central.state == .poweredOn {
                session.rejectedPeripherals.removeAll()
                discover(for: session)
            } else {
                applyCentralState(central, to: session)
            }
        }
    }

    func send(
        monitorId: UUID,
        command: BleProtocol.Command,
        completion: @escaping (BleProtocol.Response?) -> Void
    ) {
        guard let session = sessions[monitorId],
              session.status == .ready,
              command.name != .auth,
              let data = try? command.encode() else {
            completion(nil)
            return
        }
        session.pending.append(Request(command: command.name, data: data) { response, _ in
            completion(response)
        })
        sendNext(for: session)
    }

    func ping(monitorId: UUID, completion: ((Int?) -> Void)? = nil) {
        guard let session = sessions[monitorId],
              session.status == .ready,
              let data = try? BleProtocol.Command.ping.encode() else {
            completion?(nil)
            return
        }
        session.pending.append(Request(command: .ping, data: data) { [weak self, weak session] response, rtt in
            guard let self, let session else { completion?(nil); return }
            if let response, response.ok, let rtt {
                session.latencyMs = rtt
                self.onStatus?(session.monitorId, session.status, rtt)
                completion?(rtt)
            } else {
                completion?(nil)
            }
        })
        sendNext(for: session)
    }

    // MARK: - 引导/设置扫描附近设备

    func startDiscovery() {
        isDiscovering = true
        discovered.removeAll()
        onDiscoveryUpdate?([])
        ensureCentral()
        if let central {
            onCentralStateChange?(mapCentralState(central.state))
        }
        updateScanningState()
    }

    func stopDiscovery() {
        isDiscovering = false
        updateScanningState()
    }

    // MARK: - CBCentralManagerDelegate

    private func ensureCentral() {
        guard central == nil else { return }
        central = CBCentralManager(
            delegate: self,
            queue: .main,
            options: [CBCentralManagerOptionShowPowerAlertKey: false]
        )
    }

    private func mapCentralState(_ state: CBManagerState) -> BleStatus {
        switch state {
        case .poweredOn: return .scanning
        case .poweredOff: return .poweredOff
        case .unauthorized: return .permissionDenied
        case .unsupported: return .unavailable
        default: return .waiting
        }
    }

    func centralManagerDidUpdateState(_ central: CBCentralManager) {
        onCentralStateChange?(mapCentralState(central.state))
        for session in sessions.values {
            applyCentralState(central, to: session)
        }
        updateScanningState()
    }

    private func applyCentralState(_ central: CBCentralManager, to session: Session) {
        guard session.authData != nil else { return }
        switch central.state {
        case .poweredOn:
            switch session.status {
            case .scanning, .connecting, .authenticating, .ready, .retrying, .authFailed:
                return
            case .waiting:
                session.rejectedPeripherals.removeAll()
                discover(for: session)
            default:
                session.triedPreferred = false
                session.rejectedPeripherals.removeAll()
                discover(for: session)
            }
        case .poweredOff:
            suspend(session, status: .poweredOff)
        case .unauthorized:
            suspend(session, status: .permissionDenied)
        case .unsupported:
            suspend(session, status: .unavailable)
        default:
            suspend(session, status: .waiting)
        }
    }

    private func suspend(_ session: Session, status: BleStatus) {
        closeConnection(for: session)
        setStatus(session, status, latencyMs: nil)
        updateScanningState()
    }

    private func discover(for session: Session) {
        guard session.authData != nil, let central, central.state == .poweredOn else { return }
        if !session.triedPreferred,
           let preferredUUID = session.target.preferredPeripheralUUID,
           !session.rejectedPeripherals.contains(preferredUUID),
           !isPeripheralClaimed(preferredUUID, excluding: session.monitorId),
           let remembered = central.retrievePeripherals(withIdentifiers: [preferredUUID]).first,
           remembered.state != .disconnecting {
            session.triedPreferred = true
            connect(remembered, for: session)
            return
        }
        setStatus(session, .scanning, latencyMs: nil)
        after(10, for: session) { [weak self, weak session] in
            guard let self, let session, session.status == .scanning else { return }
            self.recover(session)
        }
        updateScanningState()
    }

    private func updateScanningState() {
        guard let central else { return }
        let needsScan = isDiscovering || sessions.values.contains(where: { $0.status == .scanning })
        guard central.state == .poweredOn, needsScan else {
            if central.isScanning {
                central.stopScan()
                scanningWithDuplicates = false
            }
            return
        }
        if central.isScanning && scanningWithDuplicates == isDiscovering {
            return
        }
        if central.isScanning {
            central.stopScan()
        }
        scanningWithDuplicates = isDiscovering
        central.scanForPeripherals(
            withServices: [serviceUUID],
            options: [CBCentralManagerScanOptionAllowDuplicatesKey: isDiscovering]
        )
    }

    private func isPeripheralClaimed(_ peripheralUUID: UUID, excluding monitorId: UUID) -> Bool {
        sessions.values.contains {
            $0.monitorId != monitorId && $0.peripheral?.identifier == peripheralUUID
        }
    }

    private func isDeviceIdReserved(_ deviceId: String, excluding monitorId: UUID) -> Bool {
        sessions.values.contains {
            $0.monitorId != monitorId && $0.target.deviceId == deviceId
        }
    }

    func centralManager(
        _ central: CBCentralManager,
        didDiscover peripheral: CBPeripheral,
        advertisementData: [String: Any],
        rssi RSSI: NSNumber
    ) {
        let serviceData = advertisementData[CBAdvertisementDataServiceDataKey] as? [CBUUID: Data]
        let advDeviceId = serviceData?[serviceUUID].flatMap(BleProtocol.decodeDeviceId)
        let localName = (advertisementData[CBAdvertisementDataLocalNameKey] as? String)
            ?? peripheral.name
            ?? "Redmi G Pro 27U"
        let rssiValue = RSSI.intValue == 127 ? -99 : RSSI.intValue

        if isDiscovering {
            let item = DiscoveredBleMonitor(
                peripheralUUID: peripheral.identifier,
                deviceId: advDeviceId,
                name: localName.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty ? "Redmi G Pro 27U" : localName,
                rssi: rssiValue,
                lastSeen: Date()
            )
            discovered[peripheral.identifier] = item.merged(over: discovered[peripheral.identifier])
            let sorted = discovered.values.sorted {
                if $0.rssi != $1.rssi { return $0.rssi > $1.rssi }
                return $0.id < $1.id
            }
            onDiscoveryUpdate?(sorted)
        }

        guard peripheral.state != .disconnecting else { return }

        // 匹配需要连接的扫描中会话
        let scanningSessions = sessions.values.filter {
            $0.status == .scanning && !$0.rejectedPeripherals.contains(peripheral.identifier)
        }
        guard !scanningSessions.isEmpty else { return }

        // 1. 优先精确匹配持久化设备短 ID
        if let advDeviceId,
           let exact = scanningSessions.first(where: {
               $0.target.deviceId == advDeviceId && !isPeripheralClaimed(peripheral.identifier, excluding: $0.monitorId)
           }) {
            connect(peripheral, for: exact)
            return
        }

        // 2. 兼容无设备 ID 的旧版 APK：先匹配记住的 UUID，再匹配未指定设备 ID 的会话
        if let preferredMatch = scanningSessions.first(where: {
            $0.target.deviceId == nil
                && $0.target.preferredPeripheralUUID == peripheral.identifier
                && !isPeripheralClaimed(peripheral.identifier, excluding: $0.monitorId)
        }) {
            connect(peripheral, for: preferredMatch)
            return
        }

        if let fallbackMatch = scanningSessions.first(where: { session in
            guard session.target.deviceId == nil,
                  !isPeripheralClaimed(peripheral.identifier, excluding: session.monitorId) else {
                return false
            }
            if let advDeviceId, isDeviceIdReserved(advDeviceId, excluding: session.monitorId) {
                return false
            }
            return true
        }) {
            connect(peripheral, for: fallbackMatch)
        }
    }

    private func connect(_ peripheral: CBPeripheral, for session: Session) {
        session.peripheral = peripheral
        peripheral.delegate = self
        setStatus(session, .connecting, latencyMs: nil)
        updateScanningState()
        after(8, for: session) { [weak self, weak session] in
            guard let self, let session, session.status == .connecting else { return }
            self.recover(session)
        }
        if peripheral.state == .connected {
            peripheral.discoverServices([serviceUUID])
        } else {
            central?.connect(peripheral)
        }
    }

    private func session(for peripheral: CBPeripheral) -> Session? {
        sessions.values.first(where: { $0.peripheral === peripheral })
    }

    func centralManager(_ central: CBCentralManager, didConnect peripheral: CBPeripheral) {
        guard let session = session(for: peripheral), session.status == .connecting else { return }
        peripheral.discoverServices([serviceUUID])
    }

    func centralManager(_ central: CBCentralManager, didFailToConnect peripheral: CBPeripheral, error: Error?) {
        guard let session = session(for: peripheral) else { return }
        recover(session)
    }

    func centralManager(_ central: CBCentralManager, didDisconnectPeripheral peripheral: CBPeripheral, error: Error?) {
        guard let session = session(for: peripheral) else { return }
        recover(session)
    }

    // MARK: - CBPeripheralDelegate

    func peripheral(_ peripheral: CBPeripheral, didDiscoverServices error: Error?) {
        guard let session = session(for: peripheral), session.status == .connecting else { return }
        guard error == nil, let service = peripheral.services?.first(where: { $0.uuid == serviceUUID }) else {
            recover(session)
            return
        }
        peripheral.discoverCharacteristics([commandUUID, responseUUID], for: service)
    }

    func peripheral(_ peripheral: CBPeripheral, didDiscoverCharacteristicsFor service: CBService, error: Error?) {
        guard let session = session(for: peripheral), session.status == .connecting, service.uuid == serviceUUID else { return }
        guard error == nil,
              let command = service.characteristics?.first(where: { $0.uuid == commandUUID }),
              command.properties.contains(.write),
              let response = service.characteristics?.first(where: { $0.uuid == responseUUID }),
              response.properties.contains(.notify) else {
            recover(session)
            return
        }
        session.command = command
        session.response = response
        peripheral.setNotifyValue(true, for: response)
    }

    func peripheral(_ peripheral: CBPeripheral, didUpdateNotificationStateFor characteristic: CBCharacteristic, error: Error?) {
        guard let session = session(for: peripheral), characteristic === session.response else { return }
        guard error == nil, characteristic.isNotifying else {
            recover(session)
            return
        }
        guard let authData = session.authData, session.status == .connecting else { return }
        setStatus(session, .authenticating, latencyMs: nil)
        session.pending.append(Request(command: .auth, data: authData) { [weak self, weak session] result, authRtt in
            guard let self, let session, let result, session.status == .authenticating else { return }
            guard result.ok else {
                if result.err == BleProtocol.rateLimitedError {
                    // 显示器端因连续 AUTH 失败（可能来自其他设备）暂时锁定：Token 未必有误，按退避重连即可
                    self.recover(session)
                } else {
                    self.suspend(session, status: .authFailed)
                }
                return
            }

            // 如果配置指定了设备短 ID，而 AUTH 返回的设备 ID 不匹配（例如记住的旧 UUID 发生了漂移），拒绝该外设并重新扫描
            let remoteId = Config.normalizeDeviceId(result.deviceId)
            if let expectedId = session.target.deviceId, let remoteId, expectedId != remoteId {
                session.rejectedPeripherals.insert(peripheral.identifier)
                self.recover(session, immediate: true)
                return
            }

            session.retryDelay = 1
            let resolvedId = remoteId ?? session.target.deviceId
            session.target = BleTarget(
                monitorId: session.monitorId,
                token: session.target.token,
                deviceId: resolvedId,
                preferredPeripheralUUID: peripheral.identifier
            )
            self.onIdentify?(session.monitorId, resolvedId, peripheral.identifier)
            self.setStatus(session, .ready, latencyMs: authRtt)
            self.schedulePing(for: session, initialDelay: 0.25)
        })
        sendNext(for: session)
    }

    func peripheral(_ peripheral: CBPeripheral, didModifyServices invalidatedServices: [CBService]) {
        guard let session = session(for: peripheral),
              invalidatedServices.contains(where: { $0.uuid == serviceUUID }) else { return }
        recover(session)
    }

    private func sendNext(for session: Session) {
        guard session.inFlight == nil, !session.pending.isEmpty else { return }
        session.inFlight = session.pending.removeFirst()
        after(5, for: session) { [weak self, weak session] in
            guard let self, let session else { return }
            self.recover(session)
        }
        writeNextChunk(for: session)
    }

    private func writeNextChunk(for session: Session) {
        guard let peripheral = session.peripheral,
              let command = session.command,
              let request = session.inFlight else { return }
        if request.sent == request.data.count {
            completeRequestIfReady(for: session)
            return
        }
        let chunkSize = min(
            peripheral.maximumWriteValueLength(for: .withoutResponse),
            peripheral.maximumWriteValueLength(for: .withResponse)
        )
        guard chunkSize > 0 else {
            recover(session)
            return
        }
        let end = min(request.sent + chunkSize, request.data.count)
        let chunk = request.data.subdata(in: request.sent..<end)
        request.sent = end
        request.awaitingWrite = true
        peripheral.writeValue(chunk, for: command, type: .withResponse)
    }

    func peripheral(_ peripheral: CBPeripheral, didWriteValueFor characteristic: CBCharacteristic, error: Error?) {
        guard let session = session(for: peripheral),
              characteristic === session.command,
              let request = session.inFlight else { return }
        guard error == nil else {
            recover(session)
            return
        }
        request.awaitingWrite = false
        writeNextChunk(for: session)
    }

    func peripheral(_ peripheral: CBPeripheral, didUpdateValueFor characteristic: CBCharacteristic, error: Error?) {
        guard let session = session(for: peripheral),
              characteristic === session.response else { return }
        guard error == nil, let value = characteristic.value else {
            recover(session)
            return
        }
        do {
            for line in try session.lines.append(value) {
                let update = try BleProtocol.Response.decode(line)
                if let request = session.inFlight, request.command == update.cmd, request.response == nil {
                    request.response = update
                    completeRequestIfReady(for: session)
                } else if session.status == .ready, update.cmd == .state, update.ok {
                    onState?(session.monitorId, update)
                }
            }
        } catch {
            recover(session)
        }
    }

    private func completeRequestIfReady(for session: Session) {
        guard let request = session.inFlight,
              let response = request.response,
              request.sent == request.data.count,
              !request.awaitingWrite else { return }
        session.timer?.cancel()
        session.timer = nil
        session.inFlight = nil
        let elapsedMs = max(1, Int((DispatchTime.now().uptimeNanoseconds - request.startedAt.uptimeNanoseconds) / 1_000_000))
        request.completion(response, elapsedMs)
        sendNext(for: session)
    }

    private func schedulePing(for session: Session, initialDelay: TimeInterval) {
        session.pingTimer?.cancel()
        let work = DispatchWorkItem { [weak self, weak session] in
            guard let self, let session, session.status == .ready else { return }
            self.ping(monitorId: session.monitorId) { [weak self, weak session] _ in
                guard let self, let session, session.status == .ready else { return }
                self.schedulePing(for: session, initialDelay: 30)
            }
        }
        session.pingTimer = work
        DispatchQueue.main.asyncAfter(deadline: .now() + initialDelay, execute: work)
    }

    private func after(_ seconds: TimeInterval, for session: Session, _ action: @escaping () -> Void) {
        session.timer?.cancel()
        let work = DispatchWorkItem(block: action)
        session.timer = work
        DispatchQueue.main.asyncAfter(deadline: .now() + seconds, execute: work)
    }

    private func setStatus(_ session: Session, _ newStatus: BleStatus, latencyMs: Int?) {
        let changed = session.status != newStatus || session.latencyMs != latencyMs
        session.status = newStatus
        session.latencyMs = latencyMs
        if changed {
            onStatus?(session.monitorId, newStatus, latencyMs)
        }
    }

    private func recover(_ session: Session, immediate: Bool = false) {
        guard session.authData != nil else { return }
        closeConnection(for: session)
        guard let central, central.state == .poweredOn else {
            applyCentralStateIfPossible(session)
            return
        }
        if immediate {
            discover(for: session)
            return
        }
        setStatus(session, .retrying, latencyMs: nil)
        let delay = session.retryDelay
        session.retryDelay = min(session.retryDelay * 2, 15)
        after(delay, for: session) { [weak self, weak session] in
            guard let self, let session else { return }
            self.discover(for: session)
        }
        updateScanningState()
    }

    private func applyCentralStateIfPossible(_ session: Session) {
        if let central {
            applyCentralState(central, to: session)
        }
    }

    private func closeConnection(for session: Session) {
        session.timer?.cancel()
        session.timer = nil
        session.pingTimer?.cancel()
        session.pingTimer = nil

        let failing = (session.inFlight.map { [$0] } ?? []) + session.pending
        session.inFlight = nil
        session.pending.removeAll()
        session.lines = BleProtocol.LineBuffer()
        session.command = nil
        session.response = nil

        if let peripheral = session.peripheral {
            peripheral.delegate = nil
            session.peripheral = nil
            if peripheral.state == .connecting || peripheral.state == .connected {
                central?.cancelPeripheralConnection(peripheral)
            }
        }
        for request in failing {
            request.completion(nil, nil)
        }
    }
}
