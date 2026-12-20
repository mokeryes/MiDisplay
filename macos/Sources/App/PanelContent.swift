import SwiftUI
import AppKit
import Combine

/// 独立窗口与菜单栏共用快捷面板。
@MainActor
final class MainWindowController: NSObject, NSWindowDelegate {
    static let shared = MainWindowController()
    private var window: NSWindow?
    private weak var boundState: AppState?
    private var themeAppearanceCancellable: AnyCancellable?

    deinit {
        themeAppearanceCancellable?.cancel()
        themeAppearanceCancellable = nil
    }

    private func observeThemeAppearance(adapter: UITransitionAdapter?) {
        themeAppearanceCancellable?.cancel()
        themeAppearanceCancellable = nil
        guard let adapter else { return }
        themeAppearanceCancellable = adapter.themeRuntime.objectWillChange
            .receive(on: DispatchQueue.main)
            .sink { [weak self, weak adapter] _ in
                Task { @MainActor [weak self, weak adapter] in
                    guard let self, let adapter else { return }
                    self.syncWindowAppearance(adapter: adapter)
                }
            }
    }

    private func syncWindowAppearance(adapter: UITransitionAdapter?) {
        guard let window else { return }
        if let adapter {
            let targetName: NSAppearance.Name = (adapter.themeRuntime.resolvedMode == .dark) ? .darkAqua : .aqua
            if window.appearance?.name != targetName {
                window.appearance = NSAppearance(named: targetName)
            }
        } else if window.appearance != nil {
            window.appearance = nil
        }
    }

    func show(state: AppState) {
        boundState = state
        guard let p3Adapter = MenuBarController.shared?.transition else { return }
        p3Adapter.onQuickPanelOpened()
        let rootView = UIP3StandaloneWindowShell(state: state, adapter: p3Adapter)

        if let window {
            observeThemeAppearance(adapter: p3Adapter)
            syncWindowAppearance(adapter: p3Adapter)
            window.contentView = NSHostingView(rootView: rootView)
            window.makeKeyAndOrderFront(nil)
            NSApp.activate(ignoringOtherApps: true)
            state.onPanelOpened()
            return
        }
        let newWindow = NSWindow(
            contentRect: NSRect(x: 0, y: 0, width: 380, height: 610),
            styleMask: [.titled, .closable, .miniaturizable, .resizable, .fullSizeContentView],
            backing: .buffered,
            defer: false
        )
        newWindow.minSize = NSSize(width: 376, height: 480)
        newWindow.maxSize = NSSize(width: 430, height: 860)
        newWindow.title = "MiDisplay"
        newWindow.titlebarAppearsTransparent = true
        newWindow.titleVisibility = .hidden
        newWindow.isMovableByWindowBackground = true
        newWindow.contentView = NSHostingView(rootView: rootView)
        newWindow.isReleasedWhenClosed = false
        newWindow.delegate = self
        newWindow.center()
        window = newWindow
        observeThemeAppearance(adapter: p3Adapter)
        syncWindowAppearance(adapter: p3Adapter)
        newWindow.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
        state.onPanelOpened()
    }

    func windowWillClose(_ notification: Notification) {
        themeAppearanceCancellable?.cancel()
        themeAppearanceCancellable = nil
        MenuBarController.shared?.transition.cancelActiveBrightnessDrag(reason: .cancelled)
        boundState?.onPanelClosed()
        boundState?.applyDockPolicy()
    }
}

private struct UIP3StandaloneWindowShell: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter
    @ObservedObject var themeRuntime: UIP3ThemeRuntime

    init(state: AppState, adapter: UITransitionAdapter) {
        self.state = state
        self.adapter = adapter
        self.themeRuntime = adapter.themeRuntime
    }

    var body: some View {
        ZStack {
            UIThemeAirBackdrop()
            ScrollView(showsIndicators: false) {
                UIP3QuickPanelView(
                    state: state,
                    adapter: adapter,
                    isStandaloneWindow: true,
                    onDismiss: nil
                )
            }
            .uiThemeSoftTopScrollEdge()
        }
        .environment(\.uiTheme, themeRuntime.renderContext)
    }
}
