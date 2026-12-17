import CoreGraphics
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

    private static let menuChromeAXRoles: Set<String> = [
        "AXMenuBar",
        "AXMenuBarItem",
        "AXMenu",
        "AXMenuItem",
    ]

    public struct ParsedFinderWindowBounds: Equatable, Sendable {
        public let rect: CGRect
        public let path: String?

        public init(rect: CGRect, path: String?) {
            self.rect = rect
            self.path = path
        }
    }

    public enum FinderBoundsPolicyMatch: Equatable, Sendable {
        case matchedPath(String)
        case virtualView
        case noMatch
    }

    public static func isInteractiveAppWindowLayer(_ layer: Int, dockWindowLevel: Int) -> Bool {
        layer >= 0 && layer < dockWindowLevel
    }

    public static func isDesktopAXSubrole(_ subrole: String?) -> Bool {
        subrole == "AXDesktop" || subrole == "AXDesktopWindow"
    }

    public static func isMenuChromeAXRole(_ role: String?) -> Bool {
        guard let role else { return false }
        return menuChromeAXRoles.contains(role)
    }

    public static func parseFinderBoundsAppleScriptOutput(_ rawOutput: String) -> [ParsedFinderWindowBounds] {
        var windows: [ParsedFinderWindowBounds] = []
        for rawLine in rawOutput.split(whereSeparator: \.isNewline) {
            let line = rawLine.trimmingCharacters(in: .whitespacesAndNewlines)
            guard !line.isEmpty, let pipeIdx = line.firstIndex(of: "|") else { continue }
            let boundsPart = line[..<pipeIdx]
            let targetPart = line[line.index(after: pipeIdx)...]
            let nums = boundsPart.split(separator: ",").compactMap { Double($0.trimmingCharacters(in: .whitespaces)) }
            guard nums.count == 4 else { continue }
            let rect = CGRect(
                x: nums[0],
                y: nums[1],
                width: max(0, nums[2] - nums[0]),
                height: max(0, nums[3] - nums[1])
            )
            let path: String?
            if targetPart.hasPrefix("path:") {
                let p = String(targetPart.dropFirst("path:".count)).trimmingCharacters(in: .whitespacesAndNewlines)
                path = p.hasPrefix("/") ? p : nil
            } else {
                path = nil
            }
            windows.append(ParsedFinderWindowBounds(rect: rect, path: path))
        }
        return windows
    }

    public static func matchFinderWindowBounds(
        windows: [ParsedFinderWindowBounds],
        targetWindowBounds: CGRect?,
        dropCGPoint: CGPoint,
        edgeTolerance: CGFloat = 16.0
    ) -> FinderBoundsPolicyMatch {
        // 优先与命中的访达窗口 bounds 精确匹配（防命中前层「最近使用」虚拟窗却误落到后层普通窗）
        if let targetBounds = targetWindowBounds {
            var bestMatch: (win: ParsedFinderWindowBounds, score: CGFloat)?
            for win in windows {
                let dMinX = abs(win.rect.minX - targetBounds.minX)
                let dMinY = abs(win.rect.minY - targetBounds.minY)
                let dMaxX = abs(win.rect.maxX - targetBounds.maxX)
                let dMaxY = abs(win.rect.maxY - targetBounds.maxY)
                let maxEdgeDiff = max(max(dMinX, dMinY), max(dMaxX, dMaxY))
                if maxEdgeDiff <= edgeTolerance {
                    let score = dMinX + dMinY + dMaxX + dMaxY
                    if bestMatch == nil || score < bestMatch!.score {
                        bestMatch = (win, score)
                    }
                }
            }
            if let matched = bestMatch?.win {
                if let p = matched.path {
                    return .matchedPath(p)
                }
                return .virtualView
            }
        }

        // 次选：按 AppleScript 从前到后 Z-order 匹配首个包含 dropCGPoint 的访达窗口
        for win in windows where win.rect.contains(dropCGPoint) {
            if let p = win.path {
                return .matchedPath(p)
            }
            return .virtualView
        }

        return .noMatch
    }

    public static func formatPrivacySafeDiagnosticSummary(
        frontmostBundleId: String?,
        targetKindLabel: String,
        source: PasteTargetResolutionSource,
        elapsedMs: Double,
        itemCount: Int,
        dropPoint: CGPoint? = nil,
        resolutionStage: String? = nil
    ) -> String {
        let appLabel: String
        if let bundleId = frontmostBundleId, !bundleId.isEmpty {
            appLabel = bundleId
        } else {
            appLabel = "unknown"
        }
        let safeElapsed = max(0.0, elapsedMs)
        let formattedCost = String(format: "%.1f", safeElapsed)
        var summary = "跨机文件粘贴目标解析: app=\(appLabel) kind=\(targetKindLabel) source=\(source.rawValue) items=\(itemCount) cost=\(formattedCost)ms"
        if let dropPoint {
            let x = Int(dropPoint.x.rounded())
            let y = Int(dropPoint.y.rounded())
            summary += " pt=(\(x),\(y))"
        }
        if let resolutionStage, !resolutionStage.isEmpty {
            summary += " stage=\(resolutionStage)"
        }
        return summary
    }
}
