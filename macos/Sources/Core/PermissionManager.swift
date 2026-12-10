import AppKit
import ApplicationServices
import CoreBluetooth
import Darwin
import Foundation
import Network

/// 本地网络权限实时探测状态
enum LocalNetworkPermissionStatus: Equatable {
    case checking
    case granted
    case blocked

    var isGranted: Bool {
        self == .granted
    }
}

/// 三项核心系统权限的聚合快照（本地网络 / 蓝牙 / 辅助功能）
struct SystemPermissionSnapshot: Equatable {
    enum SummaryState: Equatable {
        case allReady
        case needsAttention(pendingCount: Int)
    }

    var localNetwork: LocalNetworkPermissionStatus
    var bluetooth: BleAuthorizationStatus
    var accessibility: Bool

    var allGranted: Bool {
        localNetwork == .granted && bluetooth == .allowed && accessibility
    }

    var hasPendingItems: Bool {
        !allGranted
    }

    var grantedCount: Int {
        (localNetwork == .granted ? 1 : 0)
            + (bluetooth == .allowed ? 1 : 0)
            + (accessibility ? 1 : 0)
    }

    var pendingCount: Int {
        3 - grantedCount
    }

    var summaryState: SummaryState {
        allGranted ? .allReady : .needsAttention(pendingCount: pendingCount)
    }
}

/// 本地网络从待定/受限转为已就绪时，控制仅触发一次后台 ADB 重启的纯状态机门控
struct LocalNetworkAdbRecoveryGate: Equatable {
    private(set) var lastStatus: LocalNetworkPermissionStatus = .checking
    private(set) var hasTriggeredRecovery: Bool = false

    mutating func shouldTriggerAdbRestart(for newStatus: LocalNetworkPermissionStatus) -> Bool {
        defer { lastStatus = newStatus }
        guard !hasTriggeredRecovery else { return false }
        guard newStatus == .granted, lastStatus == .checking || lastStatus == .blocked else {
            return false
        }
        hasTriggeredRecovery = true
        return true
    }
}

/// 集中管理系统三项权限（本地网络、蓝牙、辅助功能）的首次启动预热、状态探测与设置页跳转
final class PermissionManager {
    static let captureVolumeKeysDefaultsKey = "MonitorSwitch.captureVolumeKeys"
    static let captureBrightnessKeysDefaultsKey = "MonitorSwitch.captureBrightnessKeys"
    static let initialAccessibilityPromptedKey = "MonitorSwitch.permissions.initialAccessibilityPrompted"

    /// kDNSServiceErr_PolicyDenied = -65570（macOS 15+ 本地网络权限被拒绝或待用户确认阻塞）
    static let dnsPolicyDeniedErrorCode: Int32 = -65570

    struct MediaKeyDefaultsResult: Equatable {
        let captureVolumeKeys: Bool
        let captureBrightnessKeys: Bool
        let appliedVolumeDefault: Bool
        let appliedBrightnessDefault: Bool
    }

    private(set) var snapshot: SystemPermissionSnapshot
    var onSnapshotChange: ((SystemPermissionSnapshot) -> Void)?

    private var browser: NWBrowser?
    private let probeQueue = DispatchQueue(label: "monitorswitch.permissions.localnetwork", qos: .utility)
    private var lastProbeStartedAt: Date?
    private let minReprobeInterval: TimeInterval = 3.5

    init(
        localNetwork: LocalNetworkPermissionStatus = .checking,
        bluetooth: BleAuthorizationStatus = BleAuthorizationStatus(CBCentralManager.authorization),
        accessibility: Bool = PermissionManager.isAccessibilityTrusted(prompt: false)
    ) {
        self.snapshot = SystemPermissionSnapshot(
            localNetwork: localNetwork,
            bluetooth: bluetooth,
            accessibility: accessibility
        )
    }

    deinit {
        stopLocalNetworkProbe()
    }

    // MARK: - 首次启动纯函数策略（便于单元测试覆盖）

    /// 首次启动默认将键盘音量键与亮度键接管预设为开启，
    /// 使辅助功能一旦授权即刻生效；若老用户已存在显式偏好（哪怕为 false），绝不覆盖。
    @discardableResult
    static func applyDefaultMediaKeyPreferencesIfUnset(
        in defaults: UserDefaults = .standard
    ) -> MediaKeyDefaultsResult {
        var appliedVolume = false
        if defaults.object(forKey: captureVolumeKeysDefaultsKey) == nil {
            defaults.set(true, forKey: captureVolumeKeysDefaultsKey)
            appliedVolume = true
        }

        var appliedBrightness = false
        if defaults.object(forKey: captureBrightnessKeysDefaultsKey) == nil {
            defaults.set(true, forKey: captureBrightnessKeysDefaultsKey)
            appliedBrightness = true
        }

        return MediaKeyDefaultsResult(
            captureVolumeKeys: defaults.bool(forKey: captureVolumeKeysDefaultsKey),
            captureBrightnessKeys: defaults.bool(forKey: captureBrightnessKeysDefaultsKey),
            appliedVolumeDefault: appliedVolume,
            appliedBrightnessDefault: appliedBrightness
        )
    }

    /// 控制仅在首次冷启动（或尚未触发过首次提示且尚未授权）时自动弹出辅助功能系统提示，
    /// 避免用户明确拒绝后每次冷启动都重复强弹骚扰。
    static func consumeInitialAccessibilityPromptIfNeeded(
        accessibilityGranted: Bool,
        in defaults: UserDefaults = .standard
    ) -> Bool {
        if accessibilityGranted {
            defaults.set(true, forKey: initialAccessibilityPromptedKey)
            return false
        }
        if defaults.bool(forKey: initialAccessibilityPromptedKey) {
            return false
        }
        defaults.set(true, forKey: initialAccessibilityPromptedKey)
        return true
    }

    /// 归类 NWBrowser 回调错误：精准识别 macOS 15+ 本地网络策略拦截（-65570）与 POSIX 拒绝
    static func classifyNWBrowserError(_ error: NWError) -> LocalNetworkPermissionStatus {
        switch error {
        case .dns(let dnsError):
            return dnsError == dnsPolicyDeniedErrorCode ? .blocked : .checking
        case .posix(let code):
            switch code {
            case .EACCES, .EPERM, .EHOSTUNREACH, .ENETUNREACH:
                return .blocked
            default:
                return .checking
            }
        default:
            return .checking
        }
    }

    /// 归类局域网探测/连接时遇到的 POSIX errno
    static func classifyPosixErrno(_ err: Int32) -> LocalNetworkPermissionStatus? {
        if err == EHOSTUNREACH || err == EACCES || err == EPERM {
            return .blocked
        }
        return nil
    }

    // MARK: - 系统权限查询与设置页跳转

    static func isAccessibilityTrusted(prompt: Bool = false) -> Bool {
        if prompt {
            let options = [kAXTrustedCheckOptionPrompt.takeUnretainedValue() as String: true] as CFDictionary
            return AXIsProcessTrustedWithOptions(options)
        }
        return AXIsProcessTrusted()
    }

    static func openLocalNetworkPrivacySettings() {
        if let url = URL(string: "x-apple.systempreferences:com.apple.preference.security?Privacy_LocalNetwork") {
            NSWorkspace.shared.open(url)
        }
    }

    static func openAccessibilityPrivacySettings() {
        _ = isAccessibilityTrusted(prompt: true)
        if let url = URL(string: "x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility") {
            NSWorkspace.shared.open(url)
        }
    }

    static func openBluetoothPrivacySettings() {
        if let url = URL(string: "x-apple.systempreferences:com.apple.preference.security?Privacy_Bluetooth") {
            NSWorkspace.shared.open(url)
        }
    }

    // MARK: - 统一预热与实时刷新

    /// 应用启动时一次性拉起三项系统权限预热：
    /// 1. NWBrowser（_adb._tcp）触发 macOS 原生本地网络授权弹窗并监测结果
    /// 2. BleManager.prewarmAuthorization() 立即初始化 CBCentralManager 触发蓝牙授权弹窗
    /// 3. 首次冷启动时调用 AXIsProcessTrustedWithOptions(prompt: true) 触发辅助功能引导
    func prewarmAll(bleManager: BleManager, defaults: UserDefaults = .standard) {
        Self.applyDefaultMediaKeyPreferencesIfUnset(in: defaults)

        startLocalNetworkProbe(forceRestart: true)
        bleManager.prewarmAuthorization()

        let currentAX = Self.isAccessibilityTrusted(prompt: false)
        let shouldPromptAX = Self.consumeInitialAccessibilityPromptIfNeeded(
            accessibilityGranted: currentAX,
            in: defaults
        )
        let resolvedAX = shouldPromptAX ? Self.isAccessibilityTrusted(prompt: true) : currentAX

        updateSnapshot(
            localNetwork: snapshot.localNetwork,
            bluetooth: bleManager.authorizationState,
            accessibility: resolvedAX
        )
    }

    /// 轻量刷新三项权限快照；当本地网络尚未就绪且允许重探时，按节流间隔重新拉起一次探测
    func refresh(bleManager: BleManager, reprobeLocalNetworkIfNeeded: Bool = false) {
        if reprobeLocalNetworkIfNeeded && snapshot.localNetwork != .granted {
            let now = Date()
            if lastProbeStartedAt == nil || now.timeIntervalSince(lastProbeStartedAt!) >= minReprobeInterval {
                startLocalNetworkProbe(forceRestart: true)
            }
        }
        updateSnapshot(
            localNetwork: snapshot.localNetwork,
            bluetooth: bleManager.authorizationState,
            accessibility: Self.isAccessibilityTrusted(prompt: false)
        )
    }

    /// 供局域网扫描或 ADB 连通后立即确认本地网络权限已就绪
    func reportLocalNetworkGranted() {
        guard snapshot.localNetwork != .granted else { return }
        stopLocalNetworkProbe()
        updateSnapshot(
            localNetwork: .granted,
            bluetooth: snapshot.bluetooth,
            accessibility: snapshot.accessibility
        )
    }

    /// 供局域网扫描或 ADB 遇到 EHOSTUNREACH / EACCES 时标记本地网络被拦截
    func reportLocalNetworkBlocked() {
        guard snapshot.localNetwork != .granted else { return }
        updateSnapshot(
            localNetwork: .blocked,
            bluetooth: snapshot.bluetooth,
            accessibility: snapshot.accessibility
        )
    }

    // MARK: - 本地网络探测（NWBrowser + 轻量局域网网关探测）

    func startLocalNetworkProbe(forceRestart: Bool = false) {
        if snapshot.localNetwork == .granted && !forceRestart {
            return
        }
        stopLocalNetworkProbe()
        lastProbeStartedAt = Date()

        let newBrowser = NWBrowser(for: .bonjour(type: "_adb._tcp", domain: "local."), using: .tcp)
        browser = newBrowser

        newBrowser.stateUpdateHandler = { [weak self, weak newBrowser] state in
            DispatchQueue.main.async {
                guard let self, let newBrowser, self.browser === newBrowser else { return }
                switch state {
                case .ready:
                    self.stopLocalNetworkProbe()
                    self.updateSnapshot(
                        localNetwork: .granted,
                        bluetooth: self.snapshot.bluetooth,
                        accessibility: self.snapshot.accessibility
                    )
                case .waiting(let error):
                    let mapped = Self.classifyNWBrowserError(error)
                    if mapped == .blocked && self.snapshot.localNetwork != .granted {
                        self.updateSnapshot(
                            localNetwork: .blocked,
                            bluetooth: self.snapshot.bluetooth,
                            accessibility: self.snapshot.accessibility
                        )
                    }
                case .failed(let error):
                    let mapped = Self.classifyNWBrowserError(error)
                    if mapped == .blocked && self.snapshot.localNetwork != .granted {
                        self.updateSnapshot(
                            localNetwork: .blocked,
                            bluetooth: self.snapshot.bluetooth,
                            accessibility: self.snapshot.accessibility
                        )
                    }
                default:
                    break
                }
            }
        }

        newBrowser.browseResultsChangedHandler = { [weak self, weak newBrowser] _, _ in
            DispatchQueue.main.async {
                guard let self, let newBrowser, self.browser === newBrowser else { return }
                if self.snapshot.localNetwork != .granted {
                    self.stopLocalNetworkProbe()
                    self.updateSnapshot(
                        localNetwork: .granted,
                        bluetooth: self.snapshot.bluetooth,
                        accessibility: self.snapshot.accessibility
                    )
                }
            }
        }

        newBrowser.start(queue: probeQueue)
        probeLocalGatewayErrnoIfNeeded()
    }

    func stopLocalNetworkProbe() {
        browser?.stateUpdateHandler = nil
        browser?.browseResultsChangedHandler = nil
        browser?.cancel()
        browser = nil
    }

    /// 辅助轻量探测：向本机活跃私有网段网关（.1）发起一次非阻塞 UDP socket connect，
    /// 若内核直接返回 EHOSTUNREACH / EACCES / EPERM，则及时将状态更新为 .blocked。
    private func probeLocalGatewayErrnoIfNeeded() {
        probeQueue.async { [weak self] in
            guard let iface = LanScanner.activePrivateInterfaces().first,
                  let ip = LanScanner.parseIPv4(iface.ipv4),
                  let mask = LanScanner.parseIPv4(iface.netmask),
                  LanScanner.isValidNetmask(mask) else {
                return
            }
            let effectiveMask = mask | 0xFFFF_FF00
            let gatewayIP = (ip & effectiveMask) + 1
            let gatewayHost = LanScanner.formatIPv4(gatewayIP)

            let fd = Darwin.socket(AF_INET, SOCK_DGRAM, 0)
            guard fd >= 0 else { return }
            defer { Darwin.close(fd) }

            let flags = Darwin.fcntl(fd, F_GETFL, 0)
            if flags >= 0 {
                _ = Darwin.fcntl(fd, F_SETFL, flags | O_NONBLOCK)
            }

            var addr = sockaddr_in()
            addr.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
            addr.sin_family = sa_family_t(AF_INET)
            addr.sin_port = UInt16(5555).bigEndian
            guard Darwin.inet_pton(AF_INET, gatewayHost, &addr.sin_addr) == 1 else { return }

            let connectResult = withUnsafePointer(to: &addr) { ptr -> Int32 in
                ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sockPtr in
                    Darwin.connect(fd, sockPtr, socklen_t(MemoryLayout<sockaddr_in>.size))
                }
            }

            var detectedErrno: Int32 = 0
            if connectResult != 0 {
                detectedErrno = errno
            } else {
                var byte: UInt8 = 0
                let sent = Darwin.send(fd, &byte, 1, 0)
                if sent < 0 {
                    detectedErrno = errno
                }
            }

            if detectedErrno != 0, Self.classifyPosixErrno(detectedErrno) == .blocked {
                DispatchQueue.main.async {
                    self?.reportLocalNetworkBlocked()
                }
            }
        }
    }

    private func updateSnapshot(
        localNetwork: LocalNetworkPermissionStatus,
        bluetooth: BleAuthorizationStatus,
        accessibility: Bool
    ) {
        let next = SystemPermissionSnapshot(
            localNetwork: localNetwork,
            bluetooth: bluetooth,
            accessibility: accessibility
        )
        guard next != snapshot else { return }
        snapshot = next
        onSnapshotChange?(next)
    }
}
