import Foundation

/// Windows owns the display controls and rollback. Only the Mac plans and
/// sequences the manual rebuild. None of these helpers edit saved wiring.
struct RebuildProxyOffer: Equatable {
    let supported: Bool
    let hint: String
    var holder: HandoffPanel?
    var ports: [UInt32: [UInt32]] = [:]

    static func unavailable(_ hint: String, supported: Bool = false) -> Self {
        Self(supported: supported, hint: hint)
    }

    /// A legacy peer can send a valid Hello without ever opening a handoff
    /// session. Check its capabilities before interpreting an empty catalogue.
    static func sessionBlock(
        hello: PeerHostTopology?, generation: UInt64, windows: String, session: HandoffSession
    ) -> Self? {
        guard generation != 0, let hello, hello.hostId == windows, hello.os == "windows" else {
            return .unavailable("请连接已配对的 Windows 电脑")
        }
        guard hello.supportsDisplayHandoff == true, hello.supportsRebuildProxy == true else {
            return .unavailable("当前版本不支持代控重建，请更新 Windows 端 MiDisplay")
        }
        guard session.generation == generation, session.receivedCatalog else {
            return .unavailable("尚未收到 Windows 的显示器列表，请稍后重试", supported: true)
        }
        return nil
    }

    // This uses the latest display report for UI, then fresh CG/IOKit evidence
    // when the user actually requests a rebuild. Never poll hardware for UI.
    static func evaluate(
        state: HandoffFrame, panels: [HandoffPanel], topology: PhysicalTopologyConfig,
        mac: String, windows: String
    ) -> Self {
        func denied(_ text: String) -> Self { .unavailable(text, supported: true) }
        guard panels.count >= 2 else { return denied("请在 Windows 端配置两台智能显示器") }
        guard panels.filter(\.online).count >= 2 else {
            let offline = panels.filter { !$0.online }
            if offline.count == 1, let name = offline.first?.name, name.utf8.count <= 128 {
                return denied("「\(name)」控制离线，请在 Windows 端检查蓝牙或无线 ADB")
            }
            return denied("Windows 端需能通过蓝牙或无线 ADB 控制两台显示器")
        }
        if state.external == 2, state.hdmi == 1, state.dp == 1 {
            return denied("Mac 已检测到两台外接屏，无需重建")
        }
        guard state.external == 1, let hdmi = state.hdmi, let dp = state.dp, hdmi + dp == 1,
              let key = hdmi == 1 ? state.hdmiKey : state.dpKey, !key.isEmpty else {
            return denied("Mac 需有一台正在显示且能识别接口的智能外接屏")
        }
        let endpoint = PhysicalTopologyConfig.endpointKey(hostId: mac, displayKey: key).lowercased()
        let holderGroups = topology.mergedGroups.filter { $0.endpointKeys.contains { $0.lowercased() == endpoint } }
        guard !mac.isEmpty, !windows.isEmpty, mac != windows, holderGroups.count == 1,
              let group = holderGroups.first, group.endpointKeys.count == 2,
              let holder = HandoffPanel.matching(group.endpointKeys, hostId: windows, panels: panels),
              holder.online, holder.inputs.contains(holder.source), holder.source != holder.localSource,
              (hdmi == 1) == TopologyRolePlanner.isHdmiSource(Int(holder.source)),
              group.ports.filter({ $0.confirmed && $0.hostId == mac && $0.endpointKey?.lowercased() == endpoint
                  && matches($0, source: holder.source) }).count == 1,
              group.ports.contains(where: {
                  $0.confirmed && $0.hostId == windows && $0.endpointKey?.lowercased() ==
                      PhysicalTopologyConfig.endpointKey(hostId: windows, displayKey: holder.displayKey).lowercased()
              }) else {
            return denied("请核对当前外接屏的双端接线和 Windows 端的显示器绑定")
        }

        var choices = [UInt32: [UInt32]]()
        for target in panels where target.key != holder.key && target.online && !target.displayKey.isEmpty {
            guard target.inputs.contains(target.source),
                  panels.filter({ $0.displayKey.lowercased() == target.displayKey.lowercased() }).count == 1
            else { continue }
            let winKey = PhysicalTopologyConfig.endpointKey(hostId: windows, displayKey: target.displayKey).lowercased()
            let groups = topology.mergedGroups.filter { $0.endpointKeys.contains { $0.lowercased() == winKey } }
            guard groups.count <= 1 else { continue }
            // A currently unmerged target is valid: the user selects its Mac
            // input explicitly. Never overwrite an existing confirmed mapping.
            let confirmed = groups.first?.ports.filter { $0.confirmed && $0.hostId == mac } ?? []
            if let targetGroup = groups.first {
                guard confirmed.count == 1, let other = confirmed.first?.endpointKey,
                      let endpointPair = PhysicalTopologyConfig.parseEndpointKey(other),
                      endpointPair.hostId == mac, other.lowercased() != endpoint,
                      targetGroup.endpointKeys.contains(where: { $0.lowercased() == other.lowercased() })
                else { continue }
            }
            // Allow rebuilding even when target is already on the dark Mac input (target.source == source),
            // as long as it is not Windows's local input and matches the opposite transport family.
            let available = target.inputs.filter { source in
                source != target.localSource
                    && TopologyRolePlanner.isDpSource(Int(source)) == (hdmi == 1)
                    && (confirmed.first.map { matches($0, source: source) } ?? true)
            }
            if !available.isEmpty { choices[target.key] = available }
        }
        guard !choices.isEmpty else { return denied("另一台显示器没有可用的 Mac 输入，请核对接线和当前信号源") }
        return Self(supported: true, hint: "", holder: holder, ports: choices)
    }

    private static func matches(_ port: PhysicalPortEntry, source: UInt32) -> Bool {
        switch port.kind {
        case "dp": return source == 29
        case "usbc": return source == 30
        case "hdmi":
            switch port.label.uppercased().filter({ !$0.isWhitespace && $0 != "-" }) {
            case "HDMI1": return source == 23
            case "HDMI2": return source == 24
            default: return source == 23 || source == 24
            }
        default: return false
        }
    }
}

struct RebuildProxyPlan: Sendable {
    let request: HandoffFrame
    let plan: TopologyRebuildPlan
    let holderId: UUID
    let targetId: UUID
    let heldSource: Int
    let targetSource: Int

    init?(id: String, offer: RebuildProxyOffer, target: HandoffPanel, source: UInt32, snapshot: MacTopologySnapshot) {
        guard let holder = offer.holder, offer.ports[target.key]?.contains(source) == true,
              snapshot.externalCount == 1, let display = snapshot.externalDisplayIds.first,
              snapshot.activeHdmiCount + snapshot.activeDpCount == 1,
              snapshot.hasHdmiExternal == TopologyRolePlanner.isHdmiSource(Int(holder.source))
        else { return nil }
        let held = UUID(), wake = UUID()
        let from = Int(holder.source), to = Int(source)
        // Project the two Mac-side roles into the original planner. The target
        // role uses the user's explicit port; its actual Windows source is
        // separately read back and retained by the Windows rollback lease.
        let roles = [
            TopologyMonitorCandidate(id: held, name: holder.name, currentSource: from,
                                     linkedDisplayId: display, isReachable: holder.online),
            TopologyMonitorCandidate(id: wake, name: target.name, currentSource: to,
                                     linkedDisplayId: nil, isReachable: target.online)
        ]
        let planned = TopologyRolePlanner.plan(candidates: roles, snapshot: snapshot)
        switch planned {
        case .hdmiAndDp(held, from, wake, to), .dpAndHdmi(held, from, wake, to): break
        default: return nil
        }
        request = HandoffFrame(kind: .rebuild, id: id, key: target.key, source: source,
                               holderKey: holder.key, holderSource: holder.source)
        plan = planned
        holderId = held
        targetId = wake
        heldSource = from
        targetSource = to
    }

    /// Each original driver operation waits for an authenticated acknowledgement
    /// of exactly one step. Windows binds the handles and inputs at the first step.
    func driver(
        exchange: @escaping @Sendable (HandoffFrame.Kind, HandoffFrame.Kind) async -> Bool
    ) -> TopologyRebuildDriver {
        TopologyRebuildDriver(
            holdHpd: { id, source, lease in
                guard id == holderId, source == heldSource, lease == 15_000 else { return false }
                return await exchange(.rebuild, .held)
            },
            releaseHpd: { id, source in
                guard id == holderId, source == heldSource else { return }
                _ = await exchange(.release, .released)
            },
            switchSource: { id, source in
                guard id == targetId, source == targetSource else { return false }
                return await exchange(.wake, .awake)
            },
            pulseHpd: { id, source, ms in
                guard id == targetId, source == targetSource, ms == 800 else { return false }
                return await exchange(.pulse, .pulsed)
            })
    }
}
