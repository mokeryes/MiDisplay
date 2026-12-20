import AppKit
import SwiftUI

// This executable has no AppState. Only synthetic device names and transfer
// records can reach the rendered views, and preferences use a disposable suite.
@MainActor
private struct ReviewSheet: View {
    let runtime: UIP3ThemeRuntime
    let transfers: TransferCapsuleModel

    private var displays: [UIP4DisplayLayout.DisplayIdentityItem] {
        ["Studio 27", "Design Studio Extended Display 24"].enumerated().map { index, name in
            UIP4DisplayLayout.DisplayIdentityItem(
                id: String(index), displayName: name, subtitle: "外接显示器",
                kind: .externalDdc, isPrimary: index == 0, isOnline: true, isSleeping: false,
                isReadOnly: false, activeTransportLabel: "DDC/CI", latencyText: nil, offlineReason: nil
            )
        }
    }

    private var panel: some View {
        VStack(spacing: 12) {
            UIP3QuickPanelHeader(selection: .screen, onSelect: { _ in }, onRefresh: {}, onOpenCenter: {})
            UIP4DisplaySelectorList(items: displays, selectedId: "0") { _ in }
            UIBaseGroup(title: "亮度与画面") {
                UIBaseRangeSlider(label: "亮度", reading: .value(72), scrollWheelEnabled: false)
            }
            UIBaseGroup(title: "输入源") {
                UIBaseOptionGroup(
                    items: ["DP", "HDMI 1", "HDMI 2"].map { UIBaseOptionItem(id: $0, title: $0) },
                    mode: .single(selected: "DP", onSelect: { _ in })
                )
                HStack {
                    Text("多屏同步切源")
                    Spacer()
                    UIBaseToggle(value: true, label: "多屏同步切源") { _ in }
                }
            }
        }
        .padding(16)
        .frame(width: UIP3QuickPanelView.popupWidth)
        .environment(\.quickPanelDensity, true)
    }

    var body: some View {
        let context = runtime.renderContext
        let shell = runtime.skeletonState(moduleVisibility: .init())
        HStack(alignment: .top, spacing: 16) {
            VStack(spacing: 12) {
                panel
                TransferCapsuleView(
                    model: transfers, onPause: { _ in }, onResume: { _ in },
                    onCancel: { _ in }, onDismiss: { _ in }, onReveal: { _ in }, onOpenPanel: {}
                )
            }
            VStack(spacing: 16) {
                ForEach(shell.availableThemes, id: \.id) { card in
                    UIP5ThemeCatalogCard(card: card, themeRuntime: runtime, resolvedMode: shell.resolvedMode)
                }
            }
            .frame(width: 342)
        }
        .padding(20)
        .fixedSize()
        .foregroundStyle(context.palette.ink)
        .background { UIThemeAirBackdrop() }
        .environment(\.uiTheme, context)
        .environment(\.colorScheme, shell.resolvedMode == .dark ? .dark : .light)
    }
}

@main
@MainActor
private enum NativeUIReview {
    static func main() throws {
        NSApplication.shared.setActivationPolicy(.accessory)
        guard let regular = UIReadingFont.font(size: 14, weight: .regular),
              let bold = UIReadingFont.font(size: 14, weight: .bold) else {
            fatalError("Missing embedded Noto Sans SC")
        }
        precondition((CTFontCopyFamilyName(regular) as String).contains("Noto Sans SC"))
        precondition(CTFontCopyVariation(regular) as? [NSNumber: NSNumber] != CTFontCopyVariation(bold) as? [NSNumber: NSNumber])
        let output = URL(fileURLWithPath: CommandLine.arguments[1], isDirectory: true)
        let suite = "MiDisplay.NativeUIReview." + UUID().uuidString
        let defaults = UserDefaults(suiteName: suite)!
        defer { defaults.removePersistentDomain(forName: suite) }
        let preferences = UITransition.Preferences(defaults: defaults)
        let runtime = UIP3ThemeRuntime(
            policy: UITransition.Policy(applicationEnvironment: [:]), startupRecord: nil,
            initialEnvironment: UITheme.Environment(reduceMotion: true),
            preferences: preferences, pendingVerifyStore: .userDefaults(defaults)
        )
        let transfers = TransferCapsuleModel()
        transfers.snapshots = [false, true].map { known in
            TransferProgressSnapshot(
                transferId: known ? "copy" : "scan", direction: .receiving,
                title: known ? "Studio.zip" : "项目资料", itemCount: 1,
                completedFiles: 0, totalFiles: 1, bytesDone: known ? 650 : 0,
                totalBytes: known ? 1000 : 0, manifestFinal: known, speedBytesPerSec: 0,
                etaSeconds: nil, phase: .active, destinationURL: nil, finalizedURLs: [], startedAtUptime: 0
            )
        }
        var images = Set<Data>()
        for id in ["liquid-glass", "hybrid-neumorphism"] {
            _ = runtime.applyTheme(id: id)
            for appearance in [UITheme.AppearanceMode.light, .dark] {
                _ = runtime.applyAppearance(appearance)
                let snapshot = runtime.activeSnapshot
                precondition(snapshot.themeId == id && !snapshot.isEmergencyFallback)
                precondition(snapshot.resolvedMode == (appearance == .dark ? .dark : .light))
                let record = preferences.read()
                precondition(record?.active.themeId == id)
                precondition(record?.active.appearance.rawValue == appearance.rawValue)
                transfers.themeContext = runtime.renderContext
                let image = try render(ReviewSheet(runtime: runtime, transfers: transfers), dark: appearance == .dark)
                precondition(images.insert(image).inserted, "Duplicate theme render")
                let name = "\(id)-\(appearance.rawValue).png"
                try image.write(to: output.appendingPathComponent(name))
                print("Rendered \(name)")
                let other = id == "liquid-glass" ? "hybrid-neumorphism" : "liquid-glass"
                precondition(runtime.startPreview(themeId: other)?.themeId == other)
                runtime.closePreview()
                precondition(runtime.activeSnapshot == snapshot && preferences.read() == record)
            }
        }
    }

    private static func render(_ sheet: ReviewSheet, dark: Bool) throws -> Data {
        let host = NSHostingView(rootView: sheet)
        host.appearance = NSAppearance(named: dark ? .darkAqua : .aqua)
        host.frame = NSRect(x: 0, y: 0, width: 774, height: 900)
        host.layoutSubtreeIfNeeded()
        let size = host.fittingSize
        precondition((760...820).contains(size.width) && (300...1400).contains(size.height),
                     "Unexpected component sheet size \(size)")
        host.frame = NSRect(origin: .zero, size: size)
        // Give lazy grids and AppKit-backed controls a real layout pass.
        // Capture only the view's backing store, never the runner desktop.
        let window = NSPanel(
            contentRect: NSRect(origin: NSPoint(x: -12000, y: -12000), size: size),
            styleMask: [.borderless, .nonactivatingPanel], backing: .buffered, defer: false
        )
        window.appearance = host.appearance
        window.contentView = host
        window.orderBack(nil)
        defer { window.orderOut(nil) }
        RunLoop.main.run(until: Date().addingTimeInterval(0.25))
        host.layoutSubtreeIfNeeded()
        guard let bitmap = host.bitmapImageRepForCachingDisplay(in: host.bounds) else {
            throw CocoaError(.fileWriteUnknown)
        }
        host.cacheDisplay(in: host.bounds, to: bitmap)
        guard let data = bitmap.representation(using: .png, properties: [:]), data.count > 4096 else {
            throw CocoaError(.fileWriteUnknown)
        }
        return data
    }
}
