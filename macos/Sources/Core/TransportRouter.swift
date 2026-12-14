import Foundation

/// 单个传输通道的实时健康状态与延迟采样
struct TransportHealth: Equatable {
    var configured: Bool = false
    var online: Bool = false
    var latencyMs: Int? = nil
    var detail: String = ""
    /// EWMA 平滑 RTT（毫秒），用于抑制单次 30s BLE 空闲唤醒毛刺
    var smoothedLatencyMs: Int? = nil

    /// 供路由决策使用的有效延迟：优先平滑延迟，未采样时回退单次 `latencyMs`
    var effectiveLatencyMs: Int? {
        smoothedLatencyMs ?? latencyMs
    }

    /// 写入一次最新 RTT 采样并同步更新 EWMA 平滑值（alpha = 0.3）
    mutating func recordLatencySample(_ sampleMs: Int) {
        let clamped = max(1, sampleMs)
        latencyMs = clamped
        if let prev = smoothedLatencyMs {
            smoothedLatencyMs = Int((Double(prev) * 0.7 + Double(clamped) * 0.3).rounded())
        } else {
            smoothedLatencyMs = clamped
        }
    }
}

/// 路由结果：主通道、在线热备通道、已配置的备用通道
struct TransportSelection: Equatable {
    var primary: TransportKind?
    var standbyOnline: TransportKind?
    var configuredBackup: TransportKind?

    var isOnline: Bool { primary != nil }
}

/// 双通道路由策略（纯函数，无副作用，可单元测试）：
/// - 蓝牙与 ADB 可同时配置、互为主备（非互斥）
/// - `.preferBluetooth(...)`（#04 迟滞粘性策略）：双在线时默认优先蓝牙（BLE GATT 切源仅 ~20ms，远快于 `adb shell` 1.5~2.5s）；
///   仅当 BLE 延迟严重退化（`> bleDegradeThresholdMs` 且 `adbMs + hysteresisMarginMs < bleMs`）时切到 ADB，彻底根除每 30s 蓝牙 <-> ADB 横跳
/// - `.lowestLatency`：历史纯延迟对比策略（保持向后兼容既有单测语义）
/// - 当主通道执行失败时可显式传入 failedPrimary 触发即时故障转移到另一在线通道
/// - 当主通道为旧版 BLE APK（返回 unknown_command / unknown_cmd）且无线 ADB 在线时，保持 BLE 连接并单次优雅回退 ADB 执行
enum TransportRouter {
    static let defaultBleDegradeThresholdMs = 350
    static let defaultBleRecoverThresholdMs = 250
    static let defaultHysteresisMarginMs = 150

    enum RoutingPolicy: Equatable {
        /// BLE 优先粘性与迟滞策略（#04）
        case preferBluetooth(
            bleDegradeThresholdMs: Int = TransportRouter.defaultBleDegradeThresholdMs,
            bleRecoverThresholdMs: Int = TransportRouter.defaultBleRecoverThresholdMs,
            hysteresisMarginMs: Int = TransportRouter.defaultHysteresisMarginMs
        )
        /// 纯延迟对比策略（兼容历史调用与既有单测）
        case lowestLatency
    }

    enum BleFallbackAction: Equatable {
        /// 无需回退（BLE 已正常处理，或无可用备用通道）
        case none
        /// 旧版 BLE APK 不识别新增指令：保持 BLE 为主通道在线，仅将本次指令回退至 ADB 执行并刷新
        case fallbackViaAdbKeepingBle
        /// BLE 通信超时或中断：标记 BLE 故障并切换至在线 ADB
        case failoverToAdb
    }

    static func decideBleFallback(
        response: BleProtocol.Response?,
        adb: TransportHealth
    ) -> BleFallbackAction {
        let adbReady = adb.configured && adb.online
        guard let response else {
            return adbReady ? .failoverToAdb : .none
        }
        if !response.ok && BleProtocol.isUnknownCommandError(response.err) {
            return adbReady ? .fallbackViaAdbKeepingBle : .none
        }
        return .none
    }

    /// BLE 优先粘性与迟滞路由便捷入口（直接采用 `.preferBluetooth()` 策略）
    static func selectSticky(
        bluetooth: TransportHealth,
        adb: TransportHealth,
        failedPrimary: TransportKind? = nil,
        currentPrimary: TransportKind? = nil
    ) -> TransportSelection {
        select(
            bluetooth: bluetooth,
            adb: adb,
            failedPrimary: failedPrimary,
            currentPrimary: currentPrimary,
            policy: .preferBluetooth()
        )
    }

    static func select(
        bluetooth: TransportHealth,
        adb: TransportHealth,
        failedPrimary: TransportKind? = nil,
        currentPrimary: TransportKind? = nil,
        policy: RoutingPolicy = .lowestLatency
    ) -> TransportSelection {
        let bleReady = bluetooth.configured && bluetooth.online && failedPrimary != .bluetooth
        let adbReady = adb.configured && adb.online && failedPrimary != .adb

        let primary: TransportKind?
        switch (bleReady, adbReady) {
        case (true, true):
            switch policy {
            case let .preferBluetooth(bleDegradeThresholdMs, bleRecoverThresholdMs, hysteresisMarginMs):
                if let bleMs = bluetooth.effectiveLatencyMs, let adbMs = adb.effectiveLatencyMs {
                    let threshold = (currentPrimary == .adb) ? bleRecoverThresholdMs : bleDegradeThresholdMs
                    let bleSeverelyDegraded = bleMs > threshold && (adbMs + hysteresisMarginMs < bleMs)
                    primary = bleSeverelyDegraded ? .adb : .bluetooth
                } else {
                    primary = .bluetooth
                }
            case .lowestLatency:
                switch (bluetooth.effectiveLatencyMs, adb.effectiveLatencyMs) {
                case let (bleMs?, adbMs?):
                    primary = adbMs < bleMs ? .adb : .bluetooth
                case (nil, _?), (_?, nil), (nil, nil):
                    // 蓝牙刚连上尚未完成首轮 RTT 采样时仍优先蓝牙（典型 BLE RTT 显著低于 ADB），
                    // 除非已有显式延迟对比证明 ADB 更低
                    primary = .bluetooth
                }
            }
        case (true, false):
            primary = .bluetooth
        case (false, true):
            primary = .adb
        case (false, false):
            primary = nil
        }

        let standbyOnline: TransportKind?
        let configuredBackup: TransportKind?
        switch primary {
        case .bluetooth:
            standbyOnline = adbReady ? .adb : nil
            configuredBackup = adb.configured ? .adb : nil
        case .adb:
            standbyOnline = bleReady ? .bluetooth : nil
            configuredBackup = bluetooth.configured ? .bluetooth : nil
        case nil:
            standbyOnline = nil
            configuredBackup = nil
        }

        return TransportSelection(
            primary: primary,
            standbyOnline: standbyOnline,
            configuredBackup: configuredBackup
        )
    }
}
