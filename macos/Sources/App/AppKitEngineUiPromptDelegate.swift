import AppKit
import Foundation
import UniformTypeIdentifiers

// MARK: - GUI 模式 AppKit 交互弹窗委托（保留 Phase 1 既有 NSAlert/NSSavePanel/NSOpenPanel 体验）

@MainActor
final class AppKitEngineUiPromptDelegate: EngineUiPromptDelegate {
    let isHeadless: Bool = false

    private var activeSavePanels: [String: NSSavePanel] = [:]
    private var activeDirectoryPanels: [String: NSOpenPanel] = [:]

    func confirm(_ request: EngineConfirmPrompt) -> Bool {
        NSApp.activate(ignoringOtherApps: true)
        let alert = NSAlert()
        alert.alertStyle = Self.nsAlertStyle(for: request.style)
        alert.messageText = request.title
        alert.informativeText = request.message
        alert.addButton(withTitle: request.confirmTitle)
        alert.addButton(withTitle: request.cancelTitle)
        return alert.runModal() == .alertFirstButtonReturn
    }

    func showAlert(_ request: EngineAlertPrompt) {
        MainRunLoopDispatcher.performOnMainRunLoop {
            NSApp.activate(ignoringOtherApps: true)
            let alert = NSAlert()
            alert.alertStyle = Self.nsAlertStyle(for: request.style)
            alert.messageText = request.title
            alert.informativeText = request.message
            alert.addButton(withTitle: request.buttonTitle)
            alert.runModal()
        }
    }

    func chooseSaveURL(
        _ request: EngineSavePanelRequest,
        completion: @escaping @MainActor (URL?) -> Void
    ) {
        if let existing = activeSavePanels[request.identifier] {
            NSApp.activate(ignoringOtherApps: true)
            existing.makeKeyAndOrderFront(nil)
            return
        }

        let panel = NSSavePanel()
        panel.title = request.title
        panel.prompt = request.prompt
        panel.nameFieldStringValue = request.defaultFileName
        let contentTypes: [UTType] = request.allowedFileExtensions.compactMap { ext in
            switch ext.lowercased() {
            case "log": return .log
            case "txt": return .plainText
            case "json": return .json
            default: return UTType(filenameExtension: ext)
            }
        }
        if !contentTypes.isEmpty {
            panel.allowedContentTypes = contentTypes
        }
        panel.canCreateDirectories = request.canCreateDirectories

        activeSavePanels[request.identifier] = panel
        NSApp.activate(ignoringOtherApps: true)
        panel.begin { [weak self] response in
            MainActor.assumeIsolated {
                self?.activeSavePanels.removeValue(forKey: request.identifier)
                guard response == .OK else {
                    completion(nil)
                    return
                }
                completion(panel.url)
            }
        }
    }

    func chooseDirectory(
        _ request: EngineDirectoryPanelRequest,
        completion: @escaping @MainActor (URL?) -> Void
    ) {
        if let existing = activeDirectoryPanels[request.identifier] {
            NSApp.activate(ignoringOtherApps: true)
            existing.makeKeyAndOrderFront(nil)
            return
        }

        let panel = NSOpenPanel()
        panel.title = request.title
        panel.message = request.message
        panel.canChooseFiles = false
        panel.canChooseDirectories = true
        panel.canCreateDirectories = request.canCreateDirectories
        panel.allowsMultipleSelection = false
        panel.directoryURL = request.initialDirectoryURL

        activeDirectoryPanels[request.identifier] = panel
        NSApp.activate(ignoringOtherApps: true)
        panel.begin { [weak self] response in
            MainActor.assumeIsolated {
                self?.activeDirectoryPanels.removeValue(forKey: request.identifier)
                guard response == .OK else {
                    completion(nil)
                    return
                }
                completion(panel.url)
            }
        }
    }

    func shouldPresentInteractiveOverlayPanels() -> Bool {
        true
    }

    private static func nsAlertStyle(for style: EnginePromptStyle) -> NSAlert.Style {
        switch style {
        case .informational: return .informational
        case .warning: return .warning
        case .critical: return .critical
        }
    }
}
