import Foundation
import ServiceManagement

/// macOS 13+ 原生登录项状态（解耦 SMAppService 以便在核心单测中注入模拟服务）
enum LaunchAtLoginStatus: Equatable {
    case enabled
    case requiresApproval
    case notRegistered
    case notFound

    init(smStatus: SMAppService.Status) {
        switch smStatus {
        case .enabled:
            self = .enabled
        case .requiresApproval:
            self = .requiresApproval
        case .notRegistered:
            self = .notRegistered
        case .notFound:
            self = .notFound
        @unknown default:
            self = .notFound
        }
    }

    var isEnabled: Bool {
        self == .enabled
    }

    var requiresApproval: Bool {
        self == .requiresApproval
    }
}

protocol LaunchAtLoginServicing {
    var status: LaunchAtLoginStatus { get }
    func register() throws
    func unregister() throws
    func openSystemSettingsLoginItems()
}

struct SystemLaunchAtLoginService: LaunchAtLoginServicing {
    var status: LaunchAtLoginStatus {
        LaunchAtLoginStatus(smStatus: SMAppService.mainApp.status)
    }

    func register() throws {
        try SMAppService.mainApp.register()
    }

    func unregister() throws {
        try SMAppService.mainApp.unregister()
    }

    func openSystemSettingsLoginItems() {
        SMAppService.openSystemSettingsLoginItems()
    }
}

/// 基于 SMAppService.mainApp 的开机自启管理封装
enum LaunchAtLogin {
    static func currentStatus(
        service: LaunchAtLoginServicing = SystemLaunchAtLoginService()
    ) -> LaunchAtLoginStatus {
        service.status
    }

    /// 启用或关闭登录时自动启动（调用 SMAppService.mainApp.register() / unregister()）
    static func setEnabled(
        _ enabled: Bool,
        service: LaunchAtLoginServicing = SystemLaunchAtLoginService()
    ) throws {
        if enabled {
            if service.status == .enabled {
                return
            }
            try service.register()
        } else {
            if service.status == .notRegistered {
                return
            }
            try service.unregister()
        }
    }

    /// 一键跳转到「系统设置 → 通用 → 登录项」
    static func openSystemSettingsLoginItems(
        service: LaunchAtLoginServicing = SystemLaunchAtLoginService()
    ) {
        service.openSystemSettingsLoginItems()
    }
}
