import Foundation

/// 端口 -> 主机 OS 租约同步（运行时胶水层）。纯决策逻辑全部位于 `PortHostSync.swift`
/// 的 `PortHostAttributionEngine`（Choice B：插着期间粘滞、切源即时更新、拔线即时清除）。
///
/// 通道策略：优先 BLE `PORT_HOST`（`STATE` 推送带 `ports` / `plugged`），旧版 APK 返回 `unknown_command`
/// 或 BLE 不可用时回退共享 `Settings.Global midisplay_port_hosts`（显示器单调 `/proc/uptime` 时钟，TTL 45 秒）。
@MainActor
extension MonitorController {
    /// 租约续约心跳：约每个 10 秒 tick 续约一次（显示器侧 TTL 45 秒）
    private static let portHostRenewInterval: TimeInterval = 9
    private static let portHostTickInterval: TimeInterval = 10

    var lockedLocalPort: Int? { portHostLockedPort }
    var effectiveLocalPort: Int? { portHostLockedPort ?? autoSoftDisconnectPin?.localPort }

    /// 显示器当前上报的已插视频线端口集合（只读）：BLE 在线取 `STATE.plugged`，否则 ADB 在线取 `dumpsys tv_input` 快照，均不可用为 `nil`
    var currentPluggedPorts: Set<Int>? {
        if bluetoothHealth.online { return portHostBlePlugged }
        if adbHealth.online { return portHostAdbSnapshot?.pluggedPorts }
        return nil
    }

    // MARK: 生命周期

    func startPortHostSync() {
        portHostTimer?.invalidate()
        portHostTimer = Timer.scheduledTimer(withTimeInterval: Self.portHostTickInterval, repeats: true) { [weak self] _ in
            Task { @MainActor in
                self?.portHostTick()
            }
        }
        reconcilePortHost()
    }

    func stopPortHostSync() {
        portHostTimer?.invalidate()
        portHostTimer = nil
        portHostFollowUpWork?.cancel()
        portHostFollowUpWork = nil
        if hasOwnPortHostLeaseToRelease {
            releasePortHostLeaseBeforeExit()
        }
        portHostLockedPort = nil
        updatePeerClaimedPorts([])
        setIfChanged(\.portHosts, to: [:])
    }

    private func portHostTick() {
        if bluetoothHealth.online {
            // BLE 路径靠 STATE 刷新 ports / plugged（显示器端推送之外的兜底轮询）
            refreshBleState()
        }
        reconcilePortHost()
    }

    /// 切源成功后：立即归属一次 + 约 1.5 秒后复核（HPD / 握手稳定后的最终端口）
    func handlePortHostSourceSwitched() {
        reconcilePortHost()
        schedulePortHostFollowUp()
    }

    func schedulePortHostFollowUp() {
        portHostFollowUpWork?.cancel()
        let work = DispatchWorkItem { [weak self] in
            Task { @MainActor in
                guard let self else { return }
                if self.bluetoothHealth.online { self.refreshBleState() }
                self.reconcilePortHost()
            }
        }
        portHostFollowUpWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 1.5, execute: work)
    }

    // MARK: 输入采集

    func recordBlePortHosts(_ response: BleProtocol.Response) {
        if let inputs = response.supportedInputs, !inputs.isEmpty {
            updateSupportedInputs(inputs)
        }
        if let leases = PortHostSync.leases(from: response) {
            portHostBleLeases = leases
            portHostBleUnsupported = false
        } else if response.cmd == .state {
            // 旧版 APK 的 STATE 不含 ports：改用 ADB 共享设置通道
            portHostBleLeases = nil
        }
        if let plugged = response.pluggedPorts {
            portHostBlePlugged = plugged
        }
        reconcilePortHost()
    }

    func applyPortHostAdbSnapshot(_ snapshot: PortHostAdbSnapshot?) {
        guard let snapshot else { return }
        portHostAdbSnapshot = snapshot
        reconcilePortHost()
        maybeUpgradePortHostApk()
    }

    /// 单次 ADB 往返读取 `/proc/uptime` + 租约表 + `dumpsys tv_input` 插拔状态
    nonisolated static func readPortHostSnapshot(address: String) -> PortHostAdbSnapshot? {
        guard let output = Adb.shell(PortHostSync.probeShellCommand, address: address, timeout: 5),
              !output.isEmpty else { return nil }
        return PortHostSync.parseProbeOutput(output)
    }

    private func currentPortHostSources() -> (leases: [PortHostLease], plugged: Set<Int>?)? {
        if bluetoothHealth.online, let leases = portHostBleLeases {
            return (leases, portHostBlePlugged)
        }
        if adbHealth.online, let snapshot = portHostAdbSnapshot {
            return (snapshot.activeLeases, snapshot.pluggedPorts)
        }
        return nil
    }

    // MARK: 归属评估

    /// 运行归属状态机并按结果发送 claim / clear。触发点：周期 tick、显示拓扑变化、面板打开 / 手动刷新、切源后、STATE 推送。
    func reconcilePortHost() {
        let display = resolveLinkedSmartDisplay?()
        let pin = autoSoftDisconnectPin
        let sources = currentPortHostSources()
        let localHostId = Config.hostId

        let peerContext = resolvePeerSmartPortClaims?()
        let peerClaims = peerContext?.claims ?? []
        let nextPeerClaimedPorts = Set(peerClaims.map(\.port))
        updatePeerClaimedPorts(nextPeerClaimedPorts)

        let syntheticPeerLeases: [PortHostLease] = {
            guard let peerContext, !peerContext.claims.isEmpty else { return [] }
            let peerToken = PeerSmartPortClaim.makePeerSyntheticPortHostId(peerHostId: peerContext.peerHostId)
            return peerContext.claims.compactMap { claim in
                guard let os = claim.connectedHostOS,
                      BleProtocol.isValidPortHostSource(claim.port) else { return nil }
                return PortHostLease(port: claim.port, os: os, hostId: peerToken)
            }
        }()

        let pinClaimedByOtherHost: Bool = {
            guard let pin, let leases = sources?.leases else { return false }
            return leases.contains { lease in
                guard lease.port == pin.localPort else { return false }
                if let hostId = lease.hostId {
                    return hostId != localHostId
                }
                return lease.os != .mac
            }
        }()
        let activePin: AutoSoftDisconnectPin? = {
            guard let pin else { return nil }
            if display?.isOnline != true && pinClaimedByOtherHost {
                return nil
            }
            return pin
        }()

        let transport: PortHostAttributionEngine.LinkedTransport
        if let display {
            transport = .connected(display.transportFamily ?? activePin?.transportFamily)
        } else if let activePin {
            transport = .connected(activePin.transportFamily)
        } else {
            transport = .none
        }

        guard let sources else {
            // 显示器 BLE/ADB 当前不可达：若在线 PeerLink 有对端声明则按本地已锁端口与对端声明展示基础映射；
            // 断连或无声明时不展示陈旧标识，仅在非自动软断开且物理拔线时解除本地锁定
            if !syntheticPeerLeases.isEmpty {
                var fallbackHosts = PortHostSync.hostMap(from: syntheticPeerLeases)
                if let localPort = portHostLockedPort ?? activePin?.localPort {
                    fallbackHosts[localPort] = .mac
                }
                setIfChanged(\.portHosts, to: fallbackHosts)
            } else {
                setIfChanged(\.portHosts, to: [:])
            }
            if activePin == nil, case .none = transport, portHostLockedPort != nil {
                portHostLockedPort = nil
            }
            return
        }

        let previousLock = portHostLockedPort ?? activePin?.localPort
        let rawHardwarePluggedPorts = sources.plugged
        let effectivePlugged: Set<Int>? = {
            guard var plugged = rawHardwarePluggedPorts else { return nil }
            if let activePin {
                plugged.insert(activePin.localPort)
            }
            if !nextPeerClaimedPorts.isEmpty {
                plugged.formUnion(nextPeerClaimedPorts)
            }
            return plugged
        }()
        let mergedRawLeases: [PortHostLease] = {
            guard !syntheticPeerLeases.isEmpty else { return sources.leases }
            let realOtherHostPorts = Set(sources.leases.compactMap { lease -> Int? in
                if let hostId = lease.hostId {
                    return hostId != localHostId ? lease.port : nil
                }
                return lease.os != .mac ? lease.port : nil
            })
            var merged = sources.leases
            for synthetic in syntheticPeerLeases where !realOtherHostPorts.contains(synthetic.port) {
                merged.append(synthetic)
            }
            return merged
        }()
        let confirmedDp = display?.isConfirmedDpDownstream ?? activePin?.isConfirmedDpDownstream ?? false

        let portHostInput = PortHostAttributionEngine.Input(
            localHostId: localHostId,
            localOS: .mac,
            linkedTransport: transport,
            currentSource: currentSource,
            lockedLocalPort: previousLock,
            rawLeases: mergedRawLeases,
            pluggedPorts: effectivePlugged,
            supportedPorts: supportedInputs.map(Set.init) ?? PortHostSync.defaultSupportedPorts,
            allowDpToHdmiFallback: !confirmedDp
        )
        let output = AppState.current?.evaluatePortHostViaRust(
            monitorId: id.uuidString,
            input: portHostInput
        ) ?? PortHostAttributionEngine.evaluate(portHostInput)

        if portHostLockedPort != output.lockedLocalPort {
            portHostLockedPort = output.lockedLocalPort
        }
        setIfChanged(\.portHosts, to: output.portHosts)
        if output.lockedLocalPort != previousLock {
            AppLogger.shared.info(
                "[\(profile.displayName)] 端口归属 lockedLocalPort: \(previousLock.map(String.init) ?? "-") -> \(output.lockedLocalPort.map(String.init) ?? "-") (connected=\(display != nil), source=\(currentSource.map(String.init) ?? "-"))",
                category: .input
            )
        }

        switch output.action {
        case .none:
            break
        case .claim(let source):
            // 软断开期间若显示器硬件 pluggedPorts 明确回报本机端口为 unplugged，
            // 本地维持 lockedLocalPort 与 portHosts 不变，但跳过远端 PORT_HOST claim 写请求，避免 10s claim -> prune 写盘乒乓
            if let activePin,
               source == activePin.localPort,
               PortHostAttributionEngine.unpluggedPorts(from: rawHardwarePluggedPorts).contains(source) {
                break
            }
            let due = Date().timeIntervalSince(portHostLastClaimAt) >= Self.portHostRenewInterval
            if output.lockChanged || due {
                sendPortHostClaim(source: source)
            }
        case .clear:
            stripOwnPortHostLeases(previousLockedPort: previousLock)
            if Date().timeIntervalSince(portHostLastClearAt) >= 3 || output.lockChanged {
                sendPortHostClear()
            }
        }
    }

    /// 本地即刻剥离本机租约（显示器端确认前就让 UI 立刻消失）
    private func stripOwnPortHostLeases(previousLockedPort: Int?) {
        let hostId = Config.hostId
        if let previousLockedPort {
            portHostBleLeases = portHostBleLeases?.filter {
                !($0.port == previousLockedPort && ($0.hostId == nil || $0.hostId == hostId))
            }
        }
        portHostBleLeases = portHostBleLeases?.filter { $0.hostId != hostId }
        if let snapshot = portHostAdbSnapshot {
            portHostAdbSnapshot = PortHostAdbSnapshot(
                uptimeSec: snapshot.uptimeSec,
                rawLeases: snapshot.rawLeases.filter { $0.hostId != hostId },
                pluggedPorts: snapshot.pluggedPorts
            )
        }
    }

    // MARK: 写入

    private func sendPortHostClaim(source: Int) {
        portHostLastClaimAt = Date()
        let hostId = Config.hostId
        if bluetoothHealth.online, !portHostBleUnsupported {
            bleManager.send(monitorId: id, command: .portHostClaim(source: source, os: .mac, hostId: hostId)) { [weak self] response in
                MainActor.assumeIsolated {
                    guard let self else { return }
                    if let response, response.ok {
                        if response.ports != nil || response.portHostLeases != nil || response.pluggedPorts != nil || response.supportedInputs != nil {
                            self.recordBlePortHosts(response)
                        }
                        return
                    }
                    if BleProtocol.isUnknownCommandError(response?.err) {
                        self.portHostBleUnsupported = true
                        self.portHostBleLeases = nil
                        self.portHostNeedsApkUpgrade = true
                        AppLogger.shared.info("[\(self.profile.displayName)] 显示器 BLE 服务不支持 PORT_HOST，回退 ADB 共享设置通道", category: .ble)
                        self.maybeUpgradePortHostApk()
                    }
                    self.writePortHostViaAdb(claimSource: source)
                }
            }
        } else {
            writePortHostViaAdb(claimSource: source)
        }
    }

    private func sendPortHostClear() {
        portHostLastClearAt = Date()
        let hostId = Config.hostId
        if bluetoothHealth.online, !portHostBleUnsupported {
            bleManager.send(monitorId: id, command: .portHostClear(source: 0, hostId: hostId)) { [weak self] response in
                MainActor.assumeIsolated {
                    guard let self else { return }
                    if let response, response.ok { return }
                    if BleProtocol.isUnknownCommandError(response?.err) {
                        self.portHostBleUnsupported = true
                        self.portHostNeedsApkUpgrade = true
                    }
                    self.writePortHostViaAdb(claimSource: nil)
                }
            }
        } else {
            writePortHostViaAdb(claimSource: nil)
        }
    }

    /// ADB 共享设置读-改-写：`claimSource == nil` 表示清除本机全部租约
    private func writePortHostViaAdb(claimSource: Int?) {
        guard profile.hasAdb, adbHealth.online, let address = profile.adb.normalizedAddress else { return }
        let hostId = Config.hostId
        let version = connectionVersion
        DispatchQueue.global(qos: .utility).async { [weak self] in
            guard let snapshot = Self.readPortHostSnapshot(address: address), let now = snapshot.uptimeSec else { return }
            let merged: [PortHostLease]
            if let claimSource {
                merged = PortHostSync.claiming(
                    existing: snapshot.rawLeases, source: claimSource, os: .mac, hostId: hostId,
                    nowUptimeSec: now, pluggedPorts: snapshot.pluggedPorts
                )
            } else {
                merged = PortHostSync.clearing(
                    existing: snapshot.rawLeases, source: 0, hostId: hostId,
                    nowUptimeSec: now, pluggedPorts: snapshot.pluggedPorts
                )
            }
            _ = Adb.shell(PortHostSync.adbPutCommand(for: merged), address: address, timeout: 5)
            let updated = PortHostAdbSnapshot(uptimeSec: now, rawLeases: merged, pluggedPorts: snapshot.pluggedPorts)
            Task { @MainActor [weak self] in
                guard let self, self.connectionVersion == version else { return }
                self.portHostAdbSnapshot = updated
                self.reconcilePortHost()
            }
        }
    }

    /// 当前是否持有或缓存了属于本机的端口租约（即使 `portHostLockedPort == nil`，只要缓存租约里含本机 `hostId` 也应发送 `clear`）
    var hasOwnPortHostLeaseToRelease: Bool {
        if portHostLockedPort != nil { return true }
        let hostId = Config.hostId
        if portHostBleLeases?.contains(where: { $0.hostId == hostId }) == true {
            return true
        }
        if portHostAdbSnapshot?.rawLeases.contains(where: { $0.hostId == hostId }) == true {
            return true
        }
        return false
    }

    /// 派发退出前 `clear` 释放请求并通过 `onComplete` 回调通知完成（供单控制器及 `AppState` 共享总预算冲刷）
    @discardableResult
    func dispatchPortHostClearBeforeExit(onComplete: (() -> Void)? = nil) -> Bool {
        let hostId = Config.hostId
        let cachedAdbSnapshot = portHostAdbSnapshot
        stripOwnPortHostLeases(previousLockedPort: portHostLockedPort)

        let canUseBle = bluetoothHealth.online && !portHostBleUnsupported
        let adbAddress: String? = (profile.hasAdb && adbHealth.online) ? profile.adb.normalizedAddress : nil
        guard canUseBle || adbAddress != nil else {
            onComplete?()
            return false
        }

        if canUseBle {
            bleManager.send(monitorId: id, command: .portHostClear(source: 0, hostId: hostId)) { _ in
                onComplete?()
            }
            // 若 ADB 同时在线且本地缓存了本机 ADB 租约，异步短超时顺带清理一份，不阻塞主线程退出
            if let address = adbAddress,
               let snapshot = cachedAdbSnapshot,
               snapshot.rawLeases.contains(where: { $0.hostId == hostId }) {
                let merged = PortHostSync.clearing(
                    existing: snapshot.rawLeases, source: 0, hostId: hostId,
                    nowUptimeSec: snapshot.uptimeSec, pluggedPorts: snapshot.pluggedPorts
                )
                DispatchQueue.global(qos: .userInitiated).async {
                    _ = Adb.shell(PortHostSync.adbPutCommand(for: merged), address: address, timeout: 0.18)
                }
            }
            return true
        }

        if let address = adbAddress {
            DispatchQueue.global(qos: .userInitiated).async {
                if let snapshot = cachedAdbSnapshot {
                    let merged = PortHostSync.clearing(
                        existing: snapshot.rawLeases, source: 0, hostId: hostId,
                        nowUptimeSec: snapshot.uptimeSec, pluggedPorts: snapshot.pluggedPorts
                    )
                    _ = Adb.shell(PortHostSync.adbPutCommand(for: merged), address: address, timeout: 0.18)
                } else if let output = Adb.shell(PortHostSync.probeShellCommand, address: address, timeout: 0.1),
                          !output.isEmpty {
                    let snapshot = PortHostSync.parseProbeOutput(output)
                    if let now = snapshot.uptimeSec {
                        let merged = PortHostSync.clearing(
                            existing: snapshot.rawLeases, source: 0, hostId: hostId,
                            nowUptimeSec: now, pluggedPorts: snapshot.pluggedPorts
                        )
                        _ = Adb.shell(PortHostSync.adbPutCommand(for: merged), address: address, timeout: 0.1)
                    }
                }
                DispatchQueue.main.async {
                    onComplete?()
                }
            }
            return true
        }

        onComplete?()
        return false
    }

    /// 应用退出 / 停用监控前的尽力而为清除（给予短暂 RunLoop 冲刷窗口，总阻塞上限 160ms，绝不卡死 `NSApp.terminate`）
    func releasePortHostLeaseBeforeExit() {
        var finished = false
        let dispatched = dispatchPortHostClearBeforeExit {
            finished = true
        }
        guard dispatched else { return }
        let deadline = Date().addingTimeInterval(0.16)
        while !finished && Date() < deadline {
            RunLoop.current.run(mode: .default, before: Date().addingTimeInterval(0.01))
        }
    }

    // MARK: 静默升级显示器端 APK

    /// 当显示器 BLE 服务过旧（`PORT_HOST` 返回 `unknown_command`）且 ADB 在线、已配对蓝牙凭证、App 内置 APK 可用时，
    /// 每个会话仅一次后台 `adb install -r`（保留数据，不重置 Token / deviceId），成功后主动拉起 `BleControlService` 前台服务。
    func maybeUpgradePortHostApk() {
        guard portHostNeedsApkUpgrade,
              profile.bluetooth.hasPairedCredentials,
              profile.hasAdb, adbHealth.online,
              let address = profile.adb.normalizedAddress,
              let apkPath = BleProvisioner.bundledApkPath,
              FileManager.default.fileExists(atPath: apkPath),
              !Self.portHostApkUpgradeAttempted.contains(id) else { return }
        Self.portHostApkUpgradeAttempted.insert(id)
        portHostNeedsApkUpgrade = false
        let name = profile.displayName
        let monitorId = profile.id
        let version = connectionVersion
        AppLogger.shared.info("[\(name)] 显示器端 BLE 服务较旧，后台静默升级 APK（adb install -r，保留配对凭证）", category: .adb)
        DispatchQueue.global(qos: .utility).async { [weak self] in
            let result = Adb.execDetailed(["install", "-r", apkPath], address: address, timeout: 120)
            let output = (result?.out ?? "") + "\n" + (result?.err ?? "")
            let success = result?.code == 0 && output.contains("Success")
            if success {
                _ = Adb.shell(
                    "am broadcast --include-stopped-packages -n com.monitorswitch.ble/.BootReceiver -a com.monitorswitch.ble.ACTION_KEEP_ALIVE",
                    address: address,
                    timeout: 10
                )
            }
            Task { @MainActor [weak self] in
                if success {
                    AppLogger.shared.info("[\(name)] 显示器端 APK 静默升级完成，已拉起 BleControlService 前台服务", category: .adb)
                    guard let self, self.connectionVersion == version else { return }
                    self.portHostBleUnsupported = false
                    if self.profile.hasBluetooth {
                        self.bleManager.reconnectIfNeeded(monitorId: monitorId)
                        DispatchQueue.main.asyncAfter(deadline: .now() + 1.0) { [weak self] in
                            guard let self, self.connectionVersion == version, self.profile.hasBluetooth else { return }
                            self.bleManager.reconnectIfNeeded(monitorId: monitorId)
                        }
                    }
                } else {
                    AppLogger.shared.warning("[\(name)] 显示器端 APK 静默升级失败: \(output.trimmingCharacters(in: .whitespacesAndNewlines).prefix(160))", category: .adb)
                }
            }
        }
    }
}
