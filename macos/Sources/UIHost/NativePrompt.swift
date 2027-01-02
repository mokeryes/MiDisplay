import AppKit
import Carbon.HIToolbox
import Foundation
import UniformTypeIdentifiers

// MARK: - Thin MiDisplayUI.app AppKit Interactive Prompts & JSON Command Enrichment
//
// Zero `core-rs` / `AppState` symbols. Intercepts GPUI event 120 commands that require
// native macOS dialogs (NSAlert, NSSecureTextField, NSOpenPanel, NSSavePanel, modal hotkey
// capture), enriches the command JSON with `"text"` / `"text2"`, or converts to
// `"op": "pref.cancelled"` when the user cancels, before forwarding via `md_ipc_submit_command`.

@MainActor
enum NativePrompt {
    static func ask(
        _ title: String,
        _ message: String,
        fields: [(String, String)] = [],
        secureLast: Bool = false,
        accept: String = "确认"
    ) -> [String]? {
        let alert = NSAlert()
        alert.messageText = title
        alert.informativeText = message
        alert.addButton(withTitle: accept)
        alert.addButton(withTitle: "取消")
        let inputs = fields.enumerated().map { index, pair -> NSTextField in
            let field: NSTextField = (secureLast && index == fields.count - 1)
                ? NSSecureTextField()
                : NSTextField()
            field.placeholderString = pair.0
            field.stringValue = pair.1
            field.setAccessibilityLabel(pair.0)
            field.frame = NSRect(x: 0, y: (fields.count - index - 1) * 34, width: 320, height: 26)
            return field
        }
        if let first = inputs.first {
            let container = NSView(frame: NSRect(x: 0, y: 0, width: 320, height: fields.count * 34))
            inputs.forEach(container.addSubview)
            for (lhs, rhs) in zip(inputs, inputs.dropFirst()) {
                lhs.nextKeyView = rhs
            }
            alert.accessoryView = container
            alert.window.initialFirstResponder = first
        }
        NSApp.activate(ignoringOtherApps: true)
        guard alert.runModal() == .alertFirstButtonReturn else { return nil }
        return inputs.map { $0.stringValue.trimmingCharacters(in: .whitespacesAndNewlines) }
    }

    static func chooseFolder(title: String) -> String? {
        let panel = NSOpenPanel()
        panel.title = title
        panel.canChooseFiles = false
        panel.canChooseDirectories = true
        panel.allowsMultipleSelection = false
        panel.canCreateDirectories = true
        NSApp.activate(ignoringOtherApps: true)
        guard panel.runModal() == .OK, let url = panel.url else { return nil }
        return url.path
    }

    static func chooseSaveLogPath() -> String? {
        let panel = NSSavePanel()
        panel.title = "导出诊断日志"
        let formatter = DateFormatter()
        formatter.locale = Locale(identifier: "en_US_POSIX")
        formatter.dateFormat = "yyyyMMdd-HHmmss"
        panel.nameFieldStringValue = "MiDisplay-Diagnostic-\(formatter.string(from: Date())).log"
        if #available(macOS 12.0, *) {
            panel.allowedContentTypes = [.log, .plainText]
        }
        NSApp.activate(ignoringOtherApps: true)
        guard panel.runModal() == .OK, let url = panel.url else { return nil }
        return url.path
    }

    static func captureHotkey(title: String, allowBareFunctionKeys: Bool) -> String? {
        let window = HotkeyCapturePanel(title: title, allowBareFunctionKeys: allowBareFunctionKeys)
        NSApp.activate(ignoringOtherApps: true)
        let response = NSApp.runModal(for: window)
        window.orderOut(nil)
        return response == .OK ? window.capturedCombo : nil
    }
}

@MainActor
private final class HotkeyCapturePanel: NSPanel {
    private(set) var capturedCombo: String?
    private let allowBareFunctionKeys: Bool
    private let statusLabel = NSTextField(labelWithString: "请按下新的快捷键组合（Esc 取消）")

    init(title: String, allowBareFunctionKeys: Bool) {
        self.allowBareFunctionKeys = allowBareFunctionKeys
        super.init(
            contentRect: NSRect(x: 0, y: 0, width: 360, height: 128),
            styleMask: [.titled, .closable],
            backing: .buffered,
            defer: false
        )
        self.title = title
        self.isFloatingPanel = true
        self.center()

        let content = NSView(frame: NSRect(x: 0, y: 0, width: 360, height: 128))
        statusLabel.alignment = .center
        statusLabel.font = NSFont.systemFont(ofSize: 13, weight: .medium)
        statusLabel.frame = NSRect(x: 20, y: 66, width: 320, height: 24)
        content.addSubview(statusLabel)

        let cancelBtn = NSButton(title: "取消", target: self, action: #selector(cancelPressed))
        cancelBtn.frame = NSRect(x: 264, y: 16, width: 76, height: 28)
        content.addSubview(cancelBtn)

        self.contentView = content
    }

    override var canBecomeKey: Bool { true }

    @objc private func cancelPressed() {
        capturedCombo = nil
        NSApp.stopModal(withCode: .cancel)
    }

    override func keyDown(with event: NSEvent) {
        if event.keyCode == UInt16(kVK_Escape) {
            cancelPressed()
            return
        }
        guard let combo = Self.formatCanonicalCombo(
            keyCode: event.keyCode,
            flags: event.modifierFlags,
            allowBareFunctionKeys: allowBareFunctionKeys
        ) else {
            NSSound.beep()
            statusLabel.stringValue = allowBareFunctionKeys
                ? "请使用修饰键组合或 F13–F20"
                : "请至少包含一个修饰键（Ctrl/Option/Shift/Cmd）"
            return
        }
        capturedCombo = combo
        NSApp.stopModal(withCode: .OK)
    }

    private static func formatCanonicalCombo(
        keyCode: UInt16,
        flags: NSEvent.ModifierFlags,
        allowBareFunctionKeys: Bool
    ) -> String? {
        guard let keyName = keyNameMap[keyCode] else { return nil }
        let relevant = flags.intersection([.control, .option, .shift, .command])
        let isHighFKey = [
            UInt16(kVK_F13), UInt16(kVK_F14), UInt16(kVK_F15), UInt16(kVK_F16),
            UInt16(kVK_F17), UInt16(kVK_F18), UInt16(kVK_F19), UInt16(kVK_F20),
        ].contains(keyCode)
        if relevant.isEmpty && !(allowBareFunctionKeys && isHighFKey) {
            return nil
        }
        var parts: [String] = []
        if relevant.contains(.control) { parts.append("Ctrl") }
        if relevant.contains(.option) { parts.append("Option") }
        if relevant.contains(.shift) { parts.append("Shift") }
        if relevant.contains(.command) { parts.append("Cmd") }
        parts.append(keyName)
        return parts.joined(separator: "+")
    }

    private static let keyNameMap: [UInt16: String] = [
        UInt16(kVK_ANSI_0): "0", UInt16(kVK_ANSI_1): "1", UInt16(kVK_ANSI_2): "2",
        UInt16(kVK_ANSI_3): "3", UInt16(kVK_ANSI_4): "4", UInt16(kVK_ANSI_5): "5",
        UInt16(kVK_ANSI_6): "6", UInt16(kVK_ANSI_7): "7", UInt16(kVK_ANSI_8): "8",
        UInt16(kVK_ANSI_9): "9",
        UInt16(kVK_ANSI_A): "A", UInt16(kVK_ANSI_B): "B", UInt16(kVK_ANSI_C): "C",
        UInt16(kVK_ANSI_D): "D", UInt16(kVK_ANSI_E): "E", UInt16(kVK_ANSI_F): "F",
        UInt16(kVK_ANSI_G): "G", UInt16(kVK_ANSI_H): "H", UInt16(kVK_ANSI_I): "I",
        UInt16(kVK_ANSI_J): "J", UInt16(kVK_ANSI_K): "K", UInt16(kVK_ANSI_L): "L",
        UInt16(kVK_ANSI_M): "M", UInt16(kVK_ANSI_N): "N", UInt16(kVK_ANSI_O): "O",
        UInt16(kVK_ANSI_P): "P", UInt16(kVK_ANSI_Q): "Q", UInt16(kVK_ANSI_R): "R",
        UInt16(kVK_ANSI_S): "S", UInt16(kVK_ANSI_T): "T", UInt16(kVK_ANSI_U): "U",
        UInt16(kVK_ANSI_V): "V", UInt16(kVK_ANSI_W): "W", UInt16(kVK_ANSI_X): "X",
        UInt16(kVK_ANSI_Y): "Y", UInt16(kVK_ANSI_Z): "Z",
        UInt16(kVK_F1): "F1", UInt16(kVK_F2): "F2", UInt16(kVK_F3): "F3",
        UInt16(kVK_F4): "F4", UInt16(kVK_F5): "F5", UInt16(kVK_F6): "F6",
        UInt16(kVK_F7): "F7", UInt16(kVK_F8): "F8", UInt16(kVK_F9): "F9",
        UInt16(kVK_F10): "F10", UInt16(kVK_F11): "F11", UInt16(kVK_F12): "F12",
        UInt16(kVK_F13): "F13", UInt16(kVK_F14): "F14", UInt16(kVK_F15): "F15",
        UInt16(kVK_F16): "F16", UInt16(kVK_F17): "F17", UInt16(kVK_F18): "F18",
        UInt16(kVK_F19): "F19", UInt16(kVK_F20): "F20",
        UInt16(kVK_Space): "Space", UInt16(kVK_Return): "Return", UInt16(kVK_Tab): "Tab",
        UInt16(kVK_Delete): "Backspace", UInt16(kVK_ForwardDelete): "Delete",
        UInt16(kVK_LeftArrow): "Left", UInt16(kVK_RightArrow): "Right",
        UInt16(kVK_UpArrow): "Up", UInt16(kVK_DownArrow): "Down",
        UInt16(kVK_Home): "Home", UInt16(kVK_End): "End",
        UInt16(kVK_PageUp): "PageUp", UInt16(kVK_PageDown): "PageDown",
        UInt16(kVK_ANSI_Minus): "-", UInt16(kVK_ANSI_Equal): "=",
        UInt16(kVK_ANSI_LeftBracket): "[", UInt16(kVK_ANSI_RightBracket): "]",
        UInt16(kVK_ANSI_Backslash): "\\", UInt16(kVK_ANSI_Semicolon): ";",
        UInt16(kVK_ANSI_Quote): "'", UInt16(kVK_ANSI_Comma): ",",
        UInt16(kVK_ANSI_Period): ".", UInt16(kVK_ANSI_Slash): "/",
        UInt16(kVK_ANSI_Grave): "`",
    ]
}

@MainActor
enum NativeUiCommandEnricher {
    static func makeRenameCommandJson(key: UInt32, name: String) -> Data? {
        let obj: [String: Any] = [
            "op": "profileName",
            "key": Int(key),
            "request": 0,
            "text": name,
        ]
        return try? JSONSerialization.data(withJSONObject: obj)
    }

    static func makeCancelledJson(from obj: [String: Any]) -> Data? {
        var cancelled: [String: Any] = [
            "version": obj["version"] ?? 1,
            "session": obj["session"] ?? 0,
            "generation": obj["generation"] ?? 0,
            "key": obj["key"] ?? 0,
            "request": obj["request"] ?? 0,
            "op": "pref.cancelled",
            "value": 0,
        ]
        if let v = obj["version"] { cancelled["version"] = v }
        return try? JSONSerialization.data(withJSONObject: cancelled)
    }

    /// Intercepts interactive UI ops on the main runloop and enriches with `"text"` / `"text2"`,
    /// or returns a `pref.cancelled` payload when the user dismisses the native dialog.
    static func processInteractiveCommand(_ rawPayload: Data) -> Data {
        guard var obj = (try? JSONSerialization.jsonObject(with: rawPayload)) as? [String: Any],
              let op = obj["op"] as? String else {
            return rawPayload
        }
        let value = (obj["value"] as? NSNumber)?.uint32Value ?? 0
        let existingText = (obj["text"] as? String)?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
        let existingText2 = (obj["text2"] as? String)?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""

        // 1. Confirmation dialogs for destructive/disruptive ops
        switch op {
        case "forget":
            if NativePrompt.ask("删除离线配置", "确定删除此离线显示器的保存配置吗？", accept: "删除") == nil {
                return makeCancelledJson(from: obj) ?? rawPayload
            }
            return rawPayload
        case "learn":
            if NativePrompt.ask("试切输入端口", "即将向显示器发送切源指令。请确认可以使用显示器按键切回当前画面。", accept: "试切") == nil {
                return makeCancelledJson(from: obj) ?? rawPayload
            }
            return rawPayload
        case "portRemove":
            if NativePrompt.ask("移除输入端口", "确定移除此自定义输入端口吗？", accept: "移除") == nil {
                return makeCancelledJson(from: obj) ?? rawPayload
            }
            return rawPayload
        case "portReset":
            if NativePrompt.ask("还原默认端口", "确定将输入端口列表还原为默认值吗？", accept: "还原") == nil {
                return makeCancelledJson(from: obj) ?? rawPayload
            }
            return rawPayload
        case "unbind":
            if NativePrompt.ask("解除无线 ADB 绑定", "解除后蓝牙配对将保留，确定继续吗？", accept: "解绑") == nil {
                return makeCancelledJson(from: obj) ?? rawPayload
            }
            return rawPayload
        case "restart":
            if NativePrompt.ask("重启 ADB 服务", "现有 ADB 连接将暂时断开，确定重启吗？", accept: "重启") == nil {
                return makeCancelledJson(from: obj) ?? rawPayload
            }
            return rawPayload
        case "peer.forget":
            if NativePrompt.ask("移除已信任设备", "确定从信任列表中移除该设备吗？", accept: "移除") == nil {
                return makeCancelledJson(from: obj) ?? rawPayload
            }
            return rawPayload
        case "pref.clear":
            if NativePrompt.ask("清空诊断日志", "清空后无法恢复，确定清空吗？", accept: "清空") == nil {
                return makeCancelledJson(from: obj) ?? rawPayload
            }
            return rawPayload
        case "pref.install":
            if NativePrompt.ask("下载并安装更新", "即将下载、校验并覆盖升级 MiDisplay，安装期间应用将自动重启。是否继续？", accept: "继续") == nil {
                return makeCancelledJson(from: obj) ?? rawPayload
            }
            return rawPayload
        default:
            break
        }

        // 2. Single-field text prompts
        if existingText.isEmpty {
            switch op {
            case "address":
                guard let fields = NativePrompt.ask(
                    "无线 ADB", "输入显示器 IP 或 IP:端口（默认端口 5555）：",
                    fields: [("IP 地址", "")], accept: "保存"
                ) else {
                    return makeCancelledJson(from: obj) ?? rawPayload
                }
                obj["text"] = fields[0]
                return (try? JSONSerialization.data(withJSONObject: obj)) ?? rawPayload

            case "inches":
                guard let fields = NativePrompt.ask(
                    "物理尺寸", "对角线为 5 至 200 英寸，留空恢复自动检测。",
                    fields: [("英寸", "")], accept: "保存"
                ) else {
                    return makeCancelledJson(from: obj) ?? rawPayload
                }
                obj["text"] = fields[0]
                return (try? JSONSerialization.data(withJSONObject: obj)) ?? rawPayload

            case "portAdd":
                guard let fields = NativePrompt.ask(
                    "添加输入端口", "示例 0x1B、0x0F01 或 0xF4:0x0090",
                    fields: [("端口代码", ""), ("名称", "")], accept: "添加"
                ) else {
                    return makeCancelledJson(from: obj) ?? rawPayload
                }
                let combined = fields[1].isEmpty ? fields[0] : "\(fields[1])=\(fields[0])"
                obj["text"] = combined
                return (try? JSONSerialization.data(withJSONObject: obj)) ?? rawPayload

            case "portEdit":
                guard let fields = NativePrompt.ask(
                    "编辑端口名称", "请输入新的输入端口显示名称：",
                    fields: [("名称", "")], accept: "保存"
                ) else {
                    return makeCancelledJson(from: obj) ?? rawPayload
                }
                obj["text"] = fields[0]
                return (try? JSONSerialization.data(withJSONObject: obj)) ?? rawPayload

            case "peer.manual":
                guard let fields = NativePrompt.ask(
                    "手动连接", "输入对端的 IPv4 或 IPv6 地址：",
                    fields: [("IP 地址", "")], accept: "连接"
                ) else {
                    return makeCancelledJson(from: obj) ?? rawPayload
                }
                obj["text"] = fields[0]
                return (try? JSONSerialization.data(withJSONObject: obj)) ?? rawPayload

            case "profileName":
                guard let fields = NativePrompt.ask(
                    "重命名显示器", "请输入新的显示器名称（1–16 个字符）：",
                    fields: [("名称", "")], accept: "保存"
                ), !fields[0].isEmpty else {
                    return makeCancelledJson(from: obj) ?? rawPayload
                }
                obj["text"] = String(fields[0].prefix(16))
                return (try? JSONSerialization.data(withJSONObject: obj)) ?? rawPayload

            case "layout.topo.portLabel" where value == 0:
                guard let fields = NativePrompt.ask(
                    "编辑接口标签", "请输入接口显示名称（如 DP 1、HDMI 2、USB-C）：",
                    fields: [("接口名称", "")], accept: "保存"
                ) else {
                    return makeCancelledJson(from: obj) ?? rawPayload
                }
                obj["text"] = fields[0]
                return (try? JSONSerialization.data(withJSONObject: obj)) ?? rawPayload

            default:
                break
            }
        }

        // 3. BLE pairing token prompt (secure field)
        if op == "pair" && existingText2.isEmpty {
            if value == 0 {
                guard let fields = NativePrompt.ask(
                    "手动蓝牙配对", "输入设备短 ID（8 位十六进制，可留空）和配对令牌。",
                    fields: [("设备 ID", existingText), ("配对令牌", "")],
                    secureLast: true,
                    accept: "保存配对"
                ), !fields[1].isEmpty else {
                    return makeCancelledJson(from: obj) ?? rawPayload
                }
                obj["text"] = fields[0]
                obj["text2"] = fields[1]
                return (try? JSONSerialization.data(withJSONObject: obj)) ?? rawPayload
            } else {
                guard let fields = NativePrompt.ask(
                    "蓝牙配对密钥", "请输入该蓝牙设备的配对密钥 Token：",
                    fields: [("配对令牌", "")],
                    secureLast: true,
                    accept: "保存配对"
                ), !fields[0].isEmpty else {
                    return makeCancelledJson(from: obj) ?? rawPayload
                }
                if !existingText.isEmpty {
                    obj["text"] = existingText
                }
                obj["text2"] = fields[0]
                return (try? JSONSerialization.data(withJSONObject: obj)) ?? rawPayload
            }
        }

        // 4. Folder picker for default receive directory
        if op == "peer.choose" && existingText.isEmpty {
            guard let path = NativePrompt.chooseFolder(title: "选择默认接收目录"), !path.isEmpty else {
                return makeCancelledJson(from: obj) ?? rawPayload
            }
            obj["text"] = path
            return (try? JSONSerialization.data(withJSONObject: obj)) ?? rawPayload
        }

        // 5. Save file dialog for exporting diagnostic logs
        if op == "pref.export" && existingText.isEmpty {
            guard let path = NativePrompt.chooseSaveLogPath(), !path.isEmpty else {
                return makeCancelledJson(from: obj) ?? rawPayload
            }
            obj["text"] = path
            return (try? JSONSerialization.data(withJSONObject: obj)) ?? rawPayload
        }

        // 6. Hotkey capture dialogs
        if (op == "peer.record" || op == "pref.recordBrightnessUp" || op == "pref.recordBrightnessDown")
            && existingText.isEmpty {
            let title: String
            switch op {
            case "peer.record": title = "录制跨屏快捷键"
            case "pref.recordBrightnessUp": title = "录制增加亮度快捷键"
            default: title = "录制降低亮度快捷键"
            }
            guard let combo = NativePrompt.captureHotkey(
                title: title,
                allowBareFunctionKeys: op != "peer.record"
            ) else {
                return makeCancelledJson(from: obj) ?? rawPayload
            }
            obj["text"] = combo
            return (try? JSONSerialization.data(withJSONObject: obj)) ?? rawPayload
        }

        return rawPayload
    }
}
