import Foundation

/// A panel handle belongs to a single paired control session. The peer never sends
/// credentials or shell commands. A port in this catalogue is a capability, not a wire.
struct HandoffPanel: Codable, Equatable, Sendable {
    let key: UInt32
    let name: String
    let source: UInt32
    let inputs: [UInt32]
    /// Windows reports control availability independently of the current video
    /// output. A ready Bluetooth link or wireless ADB can provide that control.
    let online: Bool
    let displayKey: String
    var localSource: UInt32 = 0

    static let sources: Set<UInt32> = [23, 24, 29, 30]
    var isValid: Bool {
        key > 0 && PeerDisplayIdentifyTarget.validText(name, maxBytes: 1024)
            && (displayKey.isEmpty || PeerDisplayIdentifyTarget.validText(displayKey, maxBytes: 512))
            && (localSource == 0 || Self.sources.contains(localSource))
            && (source == 0 || Self.sources.contains(source))
            && Set(inputs).count == inputs.count && Set(inputs).isSubset(of: Self.sources)
    }

    /// Never match two identical displays by model, list order, rotation or name.
    static func matching(_ endpoints: [String], hostId: String, panels: [Self]) -> Self? {
        let keys = Set(endpoints.compactMap { raw -> String? in
            guard let pair = PhysicalTopologyConfig.parseEndpointKey(raw), pair.hostId == hostId
            else { return nil }
            return pair.displayKey.lowercased()
        })
        guard keys.count == 1 else { return nil }
        let candidates = panels.filter { !$0.displayKey.isEmpty && keys.contains($0.displayKey.lowercased()) }
        return candidates.count == 1 ? candidates[0] : nil
    }

    func target(kind: String, label: String, toWindows: Bool) -> UInt32? {
        let code: UInt32
        switch kind {
        case "dp": code = 29
        case "usbc": code = 30
        case "hdmi":
            let normalized = label.uppercased().filter { !$0.isWhitespace && $0 != "-" }
            if normalized == "HDMI1" { code = 23 }
            else if normalized == "HDMI2" { code = 24 }
            else if toWindows {
                if (localSource == 23 || localSource == 24) && inputs.contains(localSource) {
                    code = localSource
                } else if inputs.contains(23) {
                    code = 23
                } else if inputs.contains(24) {
                    code = 24
                } else {
                    return nil
                }
            } else {
                // Switching to Mac with a generic OS-detected "HDMI" label:
                // exclude Windows's known HDMI port when both hosts use HDMI,
                // keep current HDMI 2 if already observed there, otherwise default to HDMI 1 (23) -> HDMI 2 (24).
                if localSource == 23 && inputs.contains(24) {
                    code = 24
                } else if localSource == 24 && inputs.contains(23) {
                    code = 23
                } else if source == 24 && localSource != 24 && inputs.contains(24) {
                    code = 24
                } else if inputs.contains(23) {
                    code = 23
                } else if inputs.contains(24) {
                    code = 24
                } else {
                    return nil
                }
            }
        default: return nil
        }
        return inputs.contains(code) ? code : nil
    }
}

struct HandoffFrame: Codable, Equatable, Sendable {
    enum Kind: String, Codable, Sendable {
        case list, catalog, request, begin, state, cancel, done, failed, restored, uncertain
        case rebuild, held, wake, awake, pulse, pulsed, release, released, finish
    }
    var v = 1
    let kind: Kind
    var id: String?
    var key: UInt32?
    var source: UInt32?
    var panels: [HandoffPanel]?
    var hdmi: Int?
    var dp: Int?
    var external: Int?
    var builtin: Bool?
    var hdmiKey: String?
    var dpKey: String?
    var holderKey: UInt32?
    var holderSource: UInt32?

    static func decodeIncoming(_ data: Data) -> Self? {
        guard (1...16384).contains(data.count),
              let frame = try? JSONDecoder().decode(Self.self, from: data), frame.v == 1 else { return nil }
        if frame.kind == .catalog {
            guard frame.id == nil, let panels = frame.panels, panels.count <= 16,
                  Set(panels.map(\.key)).count == panels.count, panels.allSatisfy(\.isValid) else { return nil }
            return frame
        }
        guard let id = frame.id, id.utf8.count == 32, id.allSatisfy({ $0.isASCII && $0.isHexDigit })
        else { return nil }
        switch frame.kind {
        case .begin:
            guard let key = frame.key, key != 0, let source = frame.source,
                  HandoffPanel.sources.contains(source) else { return nil }
        case .held, .awake, .pulsed, .released, .done, .failed, .restored, .uncertain:
            // Remote acknowledgements are never allowed to redirect the job.
            guard let object = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
                  Set(object.keys) == ["v", "kind", "id"] else { return nil }
        default: return nil // Windows may observe the Mac. It cannot command a local input write.
        }
        return frame
    }

    struct Output: Equatable, Sendable {
        let key: String
        let transport: DisplayTransportFamily?
    }

    static func observation(id: String, active: [Output], builtin: Bool) -> Self {
        let hdmi = active.filter { $0.transport == .hdmi }
        let dp = active.filter { $0.transport == .dp }
        return Self(kind: .state, id: id, hdmi: hdmi.count, dp: dp.count,
                    external: active.count, builtin: builtin,
                    hdmiKey: hdmi.count == 1 ? hdmi[0].key : "",
                    dpKey: dp.count == 1 ? dp[0].key : "")
    }
}

/// A late result, duplicate start, or message for a previous socket cannot
/// finish an unrelated request. Only Windows owns the rollback decision.
struct HandoffSession {
    private(set) var generation: UInt64 = 0
    private(set) var receivedCatalog = false
    private(set) var panels: [HandoffPanel] = []
    private(set) var transaction: HandoffFrame?
    private(set) var status = ""
    private(set) var cancelId: UInt32 = 0
    private(set) var rebuildStep: HandoffFrame.Kind?
    private var serial: UInt32 = 0
    private var recent = [String]()

    mutating func reset(to generation: UInt64) {
        guard self.generation != generation else { return }
        self.generation = generation
        rebuildStep = nil
        receivedCatalog = false
        panels = []
        recent.removeAll()
        status = transaction == nil ? "" : "连接已中断，请确认原信号源是否已恢复"
        transaction = nil
        cancelId = 0
    }

    mutating func accept(_ f: HandoffFrame, generation: UInt64) -> Bool {
        guard generation != 0, generation == self.generation else { return false }
        if f.kind == .catalog, let incoming = f.panels {
            receivedCatalog = true
            panels = incoming
            return true
        }
        guard let id = f.id, !recent.contains(id) else { return false }
        switch f.kind {
        case .request, .begin, .rebuild:
            if f.kind == .rebuild {
                guard transaction == nil, let key = f.key, let holder = f.holderKey, key != holder,
                      key != 0, holder != 0, let source = f.source, let holding = f.holderSource,
                      HandoffPanel.sources.contains(source), HandoffPanel.sources.contains(holding),
                      TopologyRolePlanner.isDpSource(Int(source)) != TopologyRolePlanner.isDpSource(Int(holding))
                else { return false }
            }
            if let old = transaction {
                guard (old.kind == .request || old.kind == .rebuild), f.kind == .begin, old.id == id,
                      old.key == f.key, old.source == f.source, cancelId != 0 else { return false }
            } else {
                serial = serial == .max ? 1 : serial + 1
                cancelId = serial
            }
            transaction = f
            if f.kind == .rebuild || rebuildStep == .rebuild {
                rebuildStep = f.kind
                status = f.kind == .rebuild ? "正在核对接线和当前输入…" : "正在释放外接屏带宽…"
            } else {
                status = f.kind == .request ? "正在请求切换…" : "正在等待 Mac 接管显示器…"
            }
        case .held, .wake, .awake, .pulse, .pulsed, .release, .released, .finish:
            guard transaction?.id == id, cancelId != 0, let step = rebuildStep else { return false }
            switch (step, f.kind) {
            case (.begin, .held), (.held, .wake): status = "正在唤醒目标显示器…"
            case (.wake, .awake), (.pulse, .pulsed): status = "正在等待 Mac 检测目标显示器…"
            case (.awake, .pulse): status = "正在重新握手…"
            case (.awake, .release), (.pulsed, .release): status = "正在恢复原有外接屏…"
            case (.release, .released), (.released, .finish): status = "正在核对内置屏和两台外接屏…"
            default: return false
            }
            rebuildStep = f.kind
        case .cancel:
            guard transaction?.id == id, cancelId != 0 else { return false }
            cancelId = 0
            // After finish the Windows commit may already have won the race
            // with cancel. In that case accept its verified terminal result.
            if rebuildStep != nil && rebuildStep != .finish { rebuildStep = .cancel }
            status = "正在请求回切…"
        case .done, .failed, .restored, .uncertain:
            guard transaction?.id == id else { return false }
            switch f.kind {
            case .done:
                guard rebuildStep == nil || rebuildStep == .finish else { return false }
                status = rebuildStep == nil ? "切换完成" : "双屏显示拓扑已重建"
            case .restored: status = "已回切原信号源"
            case .failed:
                status = rebuildStep == nil ? "未能切换，请检查显示器控制连接和接线" : "重建未完成，请检查 Windows 端的显示器控制连接和接线"
            default: status = "未能确认回切，请在硬件切源中选择原接口"
            }
            rebuildStep = nil
            recent.append(id)
            if recent.count > 64 { recent.removeFirst() }
            transaction = nil
            cancelId = 0
        default: return false
        }
        return true
    }
}
