import Foundation

// MARK: - 引擎可注入交互提示委托（Phase 1 GUI/Engine 解耦）

enum EnginePromptStyle: String, Codable, Equatable, Sendable {
    case informational
    case warning
    case critical
}

struct EngineConfirmPrompt: Equatable, Sendable {
    let identifier: String
    let title: String
    let message: String
    let confirmTitle: String
    let cancelTitle: String
    let style: EnginePromptStyle

    init(
        identifier: String,
        title: String,
        message: String,
        confirmTitle: String = "确认",
        cancelTitle: String = "取消",
        style: EnginePromptStyle = .informational
    ) {
        self.identifier = identifier
        self.title = title
        self.message = message
        self.confirmTitle = confirmTitle
        self.cancelTitle = cancelTitle
        self.style = style
    }
}

struct EngineAlertPrompt: Equatable, Sendable {
    let identifier: String
    let title: String
    let message: String
    let buttonTitle: String
    let style: EnginePromptStyle

    init(
        identifier: String,
        title: String,
        message: String,
        buttonTitle: String = "好",
        style: EnginePromptStyle = .informational
    ) {
        self.identifier = identifier
        self.title = title
        self.message = message
        self.buttonTitle = buttonTitle
        self.style = style
    }
}

struct EngineSavePanelRequest: Equatable, Sendable {
    let identifier: String
    let title: String
    let prompt: String
    let defaultFileName: String
    let allowedFileExtensions: [String]
    let canCreateDirectories: Bool

    init(
        identifier: String,
        title: String,
        prompt: String = "保存",
        defaultFileName: String,
        allowedFileExtensions: [String] = ["log", "txt"],
        canCreateDirectories: Bool = true
    ) {
        self.identifier = identifier
        self.title = title
        self.prompt = prompt
        self.defaultFileName = defaultFileName
        self.allowedFileExtensions = allowedFileExtensions
        self.canCreateDirectories = canCreateDirectories
    }
}

struct EngineDirectoryPanelRequest: Equatable, Sendable {
    let identifier: String
    let title: String
    let message: String
    let initialDirectoryURL: URL?
    let canCreateDirectories: Bool

    init(
        identifier: String,
        title: String,
        message: String,
        initialDirectoryURL: URL? = nil,
        canCreateDirectories: Bool = true
    ) {
        self.identifier = identifier
        self.title = title
        self.message = message
        self.initialDirectoryURL = initialDirectoryURL
        self.canCreateDirectories = canCreateDirectories
    }
}

/// 隔离引擎控制器（`AppState` / `ClipboardSyncController` / `PeerLinkController`）中的交互式弹窗与文件选择框：
/// - GUI 模式注入 `AppKitEngineUiPromptDelegate`，保持 Phase 1 既有 `NSAlert`/`NSSavePanel`/`NSOpenPanel` 交互 100% 不变；
/// - `--daemon` 无头与 CLI/测试模式注入 `HeadlessEngineUiPromptDelegate`，绝不调用 `NSAlert.runModal()`、`NSOpenPanel`、`NSSavePanel` 或激活 AppKit 窗口。
@MainActor
protocol EngineUiPromptDelegate: AnyObject {
    var isHeadless: Bool { get }
    func confirm(_ request: EngineConfirmPrompt) -> Bool
    func showAlert(_ request: EngineAlertPrompt)
    func chooseSaveURL(_ request: EngineSavePanelRequest, completion: @escaping @MainActor (URL?) -> Void)
    func chooseDirectory(_ request: EngineDirectoryPanelRequest, completion: @escaping @MainActor (URL?) -> Void)
    func shouldPresentInteractiveOverlayPanels() -> Bool
}

@MainActor
final class HeadlessEngineUiPromptDelegate: EngineUiPromptDelegate {
    enum RecordedEvent: Equatable {
        case confirm(EngineConfirmPrompt, result: Bool)
        case alert(EngineAlertPrompt)
        case savePanel(EngineSavePanelRequest, resolvedURL: URL?)
        case directoryPanel(EngineDirectoryPanelRequest, resolvedURL: URL?)
    }

    let isHeadless: Bool = true

    /// 可选测试/脚本覆盖回调；默认全部 fail-closed（确认返回 `false`，文件选择返回 `nil`），绝不触发任何模态弹窗。
    var confirmHandler: ((EngineConfirmPrompt) -> Bool)?
    var saveURLHandler: ((EngineSavePanelRequest) -> URL?)?
    var directoryURLHandler: ((EngineDirectoryPanelRequest) -> URL?)?

    private(set) var recordedEvents: [RecordedEvent] = []

    init(
        confirmHandler: ((EngineConfirmPrompt) -> Bool)? = nil,
        saveURLHandler: ((EngineSavePanelRequest) -> URL?)? = nil,
        directoryURLHandler: ((EngineDirectoryPanelRequest) -> URL?)? = nil
    ) {
        self.confirmHandler = confirmHandler
        self.saveURLHandler = saveURLHandler
        self.directoryURLHandler = directoryURLHandler
    }

    func confirm(_ request: EngineConfirmPrompt) -> Bool {
        let decision = confirmHandler?(request) ?? false
        recordedEvents.append(.confirm(request, result: decision))
        AppLogger.shared.warning(
            "无头引擎拦截交互确认弹窗 [\(request.identifier)] title=\(request.title) -> \(decision ? "approved" : "declined")",
            category: .app
        )
        return decision
    }

    func showAlert(_ request: EngineAlertPrompt) {
        recordedEvents.append(.alert(request))
        AppLogger.shared.info(
            "无头引擎记录提示消息 [\(request.identifier)] \(request.title): \(request.message)",
            category: .app
        )
    }

    func chooseSaveURL(_ request: EngineSavePanelRequest, completion: @escaping @MainActor (URL?) -> Void) {
        let resolved = saveURLHandler?(request)
        recordedEvents.append(.savePanel(request, resolvedURL: resolved))
        AppLogger.shared.info(
            "无头引擎拦截保存路径面板 [\(request.identifier)] -> \(resolved?.path ?? "nil")",
            category: .app
        )
        completion(resolved)
    }

    func chooseDirectory(_ request: EngineDirectoryPanelRequest, completion: @escaping @MainActor (URL?) -> Void) {
        let resolved = directoryURLHandler?(request)
        recordedEvents.append(.directoryPanel(request, resolvedURL: resolved))
        AppLogger.shared.info(
            "无头引擎拦截目录选择面板 [\(request.identifier)] -> \(resolved?.path ?? "nil")",
            category: .app
        )
        completion(resolved)
    }

    func shouldPresentInteractiveOverlayPanels() -> Bool {
        false
    }

    func clearRecordedEvents() {
        recordedEvents.removeAll()
    }
}
