import Foundation

// MARK: - 跨机文件粘贴目标解析纯逻辑策略（无 AppKit/AX 依赖，支持核心单元测试）

public enum PasteTargetResolutionSource: String, Equatable, Sendable {
    case axWindowDocument = "ax_window_doc"
    case axPathBar = "ax_pathbar"
    case axDesktop = "ax_desktop"
    case appleScriptInsertion = "applescript_insertion"
    case appleScriptFrontWindow = "applescript_front_window"
    case otherAppDefault = "other_app_default"
    case fallbackDesktopTimeout = "fallback_desktop_timeout"
    case fallbackDesktopNoPermission = "fallback_desktop_no_permission"
    case fallbackDesktopError = "fallback_desktop_error"
}

public enum FinderAutomationPermissionStatus: Equatable, Sendable {
    case authorized
    case requiresUserConsent
    case denied
    case targetNotRunning
    case unknown(Int32)

    public static func from(osStatus: Int32) -> FinderAutomationPermissionStatus {
        switch osStatus {
        case 0: // noErr
            return .authorized
        case -1744: // errAEEventWouldRequireUserConsent
            return .requiresUserConsent
        case -1743: // errAEEventNotPermitted
            return .denied
        case -600: // procNotFound
            return .targetNotRunning
        default:
            return .unknown(osStatus)
        }
    }
}

public enum PasteTargetPolicy {
    private static let skippedAXRoles: Set<String> = [
        "AXToolbar",
        "AXButton",
        "AXMenuBar",
        "AXMenu",
        "AXTabGroup",
        "AXSheet",
        "AXDrawer",
        "AXPopover",
    ]

    public static func appleScriptTimeoutSeconds(
        for status: FinderAutomationPermissionStatus,
        authorizedDefault: TimeInterval = 1.0,
        consentTimeout: TimeInterval = 15.0
    ) -> TimeInterval? {
        switch status {
        case .authorized, .unknown:
            return max(0.1, authorizedDefault)
        case .requiresUserConsent:
            return max(5.0, consentTimeout)
        case .denied, .targetNotRunning:
            return nil
        }
    }

    public static func shouldSkipAXSubtree(
        role: String,
        identifier: String,
        description: String
    ) -> Bool {
        if skippedAXRoles.contains(role) {
            return true
        }
        let lowerId = identifier.lowercased()
        let lowerDesc = description.lowercased()
        if lowerId.contains("sidebar") || lowerDesc.contains("sidebar") || description.contains("边栏") {
            return true
        }
        return false
    }

    public static func parseAppleScriptResult(
        _ rawOutput: String
    ) -> (source: PasteTargetResolutionSource, path: String)? {
        let trimmed = rawOutput.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else { return nil }

        let insertionPrefix = "insertion:"
        let frontWindowPrefix = "front_window:"

        let source: PasteTargetResolutionSource
        let candidatePath: String

        if trimmed.hasPrefix(insertionPrefix) {
            source = .appleScriptInsertion
            candidatePath = String(trimmed.dropFirst(insertionPrefix.count))
                .trimmingCharacters(in: .whitespacesAndNewlines)
        } else if trimmed.hasPrefix(frontWindowPrefix) {
            source = .appleScriptFrontWindow
            candidatePath = String(trimmed.dropFirst(frontWindowPrefix.count))
                .trimmingCharacters(in: .whitespacesAndNewlines)
        } else if trimmed.hasPrefix("/") {
            source = .appleScriptInsertion
            candidatePath = trimmed
        } else {
            return nil
        }

        guard !candidatePath.isEmpty, candidatePath.hasPrefix("/") else {
            return nil
        }
        return (source, candidatePath)
    }

    public static func formatPrivacySafeDiagnosticSummary(
        frontmostBundleId: String?,
        targetKindLabel: String,
        source: PasteTargetResolutionSource,
        elapsedMs: Double,
        itemCount: Int
    ) -> String {
        let appLabel: String
        if let bundleId = frontmostBundleId, !bundleId.isEmpty {
            appLabel = bundleId
        } else {
            appLabel = "unknown"
        }
        let safeElapsed = max(0.0, elapsedMs)
        let formattedCost = String(format: "%.1f", safeElapsed)
        return "跨机文件粘贴目标解析: app=\(appLabel) kind=\(targetKindLabel) source=\(source.rawValue) items=\(itemCount) cost=\(formattedCost)ms"
    }
}
