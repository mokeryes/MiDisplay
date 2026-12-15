import AppKit
import ApplicationServices
import Foundation

// MARK: - <1ms 智能粘贴目标解析器（纯 Accessibility AXUIElement，零 AppleScript / Automation 弹窗）

enum PasteTargetKind: Equatable, Sendable {
    case finderWindow
    case desktop
    case otherApp
}

struct PasteTargetResolution: Equatable, Sendable {
    let directoryURL: URL
    let kind: PasteTargetKind
    let frontmostBundleId: String?
}

enum PasteTargetResolver {
    private static let finderBundleId = "com.apple.finder"

    /// 实时检测前台应用并解析最终接收目录（耗时 `< 1ms`）：
    /// - 前台为访达（`com.apple.finder`）：通过本应用已有的辅助功能权限读取当前聚焦窗口的 `kAXDocumentAttribute`；
    ///   若为有效本地文件夹路径则返回 `.finderWindow`，否则（桌面聚焦或无打开窗口）返回 `~/Desktop`（`.desktop`）。
    /// - 前台为任意其他应用（微信、飞书、Slack、浏览器、IDE 等）：返回用户配置的默认接收目录（默认 `~/Downloads/MiDisplay`，自动建目录）。
    @MainActor
    static func resolve(defaultDirectory: URL) -> PasteTargetResolution {
        let frontApp = NSWorkspace.shared.frontmostApplication
        let bundleId = frontApp?.bundleIdentifier

        if bundleId == finderBundleId, let pid = frontApp?.processIdentifier {
            if let finderFolder = activeFinderFolderURL(pid: pid) {
                return PasteTargetResolution(
                    directoryURL: finderFolder,
                    kind: .finderWindow,
                    frontmostBundleId: bundleId
                )
            }
            let desktopURL = FileManager.default.homeDirectoryForCurrentUser
                .appendingPathComponent("Desktop", isDirectory: true)
            return PasteTargetResolution(
                directoryURL: desktopURL,
                kind: .desktop,
                frontmostBundleId: bundleId
            )
        }

        let targetDir = defaultDirectory.standardizedFileURL
        try? FileManager.default.createDirectory(at: targetDir, withIntermediateDirectories: true)
        return PasteTargetResolution(
            directoryURL: targetDir,
            kind: .otherApp,
            frontmostBundleId: bundleId
        )
    }

    /// 仅借助 `ApplicationServices` 的 `AXUIElement` 读取 Finder 当前聚焦标准窗口的 `kAXDocumentAttribute`。
    /// 绝不调用 `NSAppleScript` / `ScriptingBridge` / `osascript`，零新增 Automation TCC 弹窗。
    private static func activeFinderFolderURL(pid: pid_t) -> URL? {
        guard AXIsProcessTrusted() else { return nil }

        let appElement = AXUIElementCreateApplication(pid)
        var focusedWindowRef: CFTypeRef?
        let winStatus = AXUIElementCopyAttributeValue(
            appElement,
            kAXFocusedWindowAttribute as CFString,
            &focusedWindowRef
        )
        guard winStatus == .success, let windowObj = focusedWindowRef else {
            return nil
        }
        guard CFGetTypeID(windowObj) == AXUIElementGetTypeID() else {
            return nil
        }
        let windowElement = windowObj as! AXUIElement

        // 确认是标准访达窗口（排除桌面底层窗口等无路径视图）
        var roleRef: CFTypeRef?
        if AXUIElementCopyAttributeValue(windowElement, kAXRoleAttribute as CFString, &roleRef) == .success,
           let role = roleRef as? String,
           role != (kAXWindowRole as String) {
            return nil
        }

        var subroleRef: CFTypeRef?
        if AXUIElementCopyAttributeValue(windowElement, kAXSubroleAttribute as CFString, &subroleRef) == .success,
           let subrole = subroleRef as? String,
           subrole == "AXDesktopWindow" {
            return nil
        }

        var docRef: CFTypeRef?
        let docStatus = AXUIElementCopyAttributeValue(
            windowElement,
            kAXDocumentAttribute as CFString,
            &docRef
        )
        guard docStatus == .success, let docString = docRef as? String, !docString.isEmpty else {
            return nil
        }

        guard let parsedURL = URL(string: docString), parsedURL.isFileURL else {
            return nil
        }
        let standardized = parsedURL.standardizedFileURL
        var isDir: ObjCBool = false
        guard FileManager.default.fileExists(atPath: standardized.path, isDirectory: &isDir), isDir.boolValue else {
            return nil
        }
        return standardized
    }
}
