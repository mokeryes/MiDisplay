import Foundation

/// 单个传输通道的实时健康状态与延迟采样
struct TransportHealth: Equatable {
    var configured: Bool = false
    var online: Bool = false
    var latencyMs: Int? = nil
    var detail: String = ""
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
/// - 两者同时在线时优先选择实测延迟更低的通道；延迟相同时优先蓝牙（免子进程开销）
/// - 当主通道执行失败时可显式传入 failedPrimary 触发即时故障转移到另一在线通道
enum TransportRouter {
    static func select(
        bluetooth: TransportHealth,
        adb: TransportHealth,
        failedPrimary: TransportKind? = nil
    ) -> TransportSelection {
        let bleReady = bluetooth.configured && bluetooth.online && failedPrimary != .bluetooth
        let adbReady = adb.configured && adb.online && failedPrimary != .adb

        let primary: TransportKind?
        switch (bleReady, adbReady) {
        case (true, true):
            switch (bluetooth.latencyMs, adb.latencyMs) {
            case let (bleMs?, adbMs?):
                primary = adbMs < bleMs ? .adb : .bluetooth
            case (nil, _?):
                // 蓝牙刚连上尚未完成首轮 RTT 采样时仍优先蓝牙（典型 BLE RTT 显著低于 ADB），
                // 除非已有显式延迟对比证明 ADB 更低
                primary = .bluetooth
            case (_?, nil), (nil, nil):
                primary = .bluetooth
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
