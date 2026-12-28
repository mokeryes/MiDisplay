import Foundation

/// A panel handle belongs to a single paired control session. The peer never sends
/// credentials or shell commands. A port in this catalogue is a capability, not a wire.
struct HandoffPanel: Codable, Equatable, Sendable {
    let key: UInt32
    let name: String
    let source: UInt32
    let inputs: [UInt32]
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
            else if toWindows && (localSource == 23 || localSource == 24) { code = localSource }
            else {
                let supported = inputs.filter { $0 == 23 || $0 == 24 }
                guard supported.count == 1 else { return nil }
                code = supported[0]
            }
        default: return nil
        }
        return inputs.contains(code) ? code : nil
    }
}

struct HandoffFrame: Codable, Equatable, Sendable {
    enum Kind: String, Codable, Sendable {
        case list, catalog, request, begin, state, cancel, done, failed, restored, uncertain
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
        case .done, .failed, .restored, .uncertain: break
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
    private(set) var panels: [HandoffPanel] = []
    private(set) var transaction: HandoffFrame?
    private(set) var status = ""
    private(set) var cancelId: UInt32 = 0
    private var serial: UInt32 = 0
    private var recent = [String]()

    mutating func reset(to generation: UInt64) {
        guard self.generation != generation else { return }
        self.generation = generation
        panels = []
        recent.removeAll()
        status = transaction == nil ? "" : "连接已中断，请确认原信号源是否已恢复"
        transaction = nil
        cancelId = 0
    }

    mutating func accept(_ f: HandoffFrame, generation: UInt64) -> Bool {
        guard generation != 0, generation == self.generation else { return false }
        if f.kind == .catalog, let incoming = f.panels {
            panels = incoming
            return true
        }
        guard let id = f.id, !recent.contains(id) else { return false }
        switch f.kind {
        case .request, .begin:
            if let old = transaction {
                guard old.kind == .request, f.kind == .begin, old.id == id,
                      old.key == f.key, old.source == f.source, cancelId != 0 else { return false }
            } else {
                serial = serial == .max ? 1 : serial + 1
                cancelId = serial
            }
            transaction = f
            status = f.kind == .request ? "正在请求切换…" : "正在等待 Mac 接管显示器…"
        case .cancel:
            guard transaction?.id == id, cancelId != 0 else { return false }
            cancelId = 0
            status = "正在请求回切…"
        case .done, .failed, .restored, .uncertain:
            guard transaction?.id == id else { return false }
            switch f.kind {
            case .done: status = "切换完成"
            case .restored: status = "已回切原信号源"
            case .failed: status = "未能切换，请检查显示器控制连接和接线"
            default: status = "未能确认回切，请在硬件切源中选择原接口"
            }
            recent.append(id)
            if recent.count > 64 { recent.removeFirst() }
            transaction = nil
            cancelId = 0
        default: return false
        }
        return true
    }
}
