import CoreGraphics
import Foundation

// MARK: - Physical Display Topology Config (Wire 0x11 + Local Persistence, CONTRACT.md §2)

struct PhysicalPortEntry: Codable, Equatable, Sendable {
    var portId: String
    var kind: String            // "dp" | "hdmi" | "usbc" | "other"
    var label: String
    var hostId: String?
    var endpointKey: String?
    var confirmed: Bool
    var detected: Bool

    enum CodingKeys: String, CodingKey {
        case portId
        case kind
        case label
        case hostId
        case endpointKey
        case confirmed
        case detected
    }

    init(
        portId: String,
        kind: String,
        label: String,
        hostId: String? = nil,
        endpointKey: String? = nil,
        confirmed: Bool = false,
        detected: Bool = false
    ) {
        self.portId = portId
        self.kind = Self.normalizeKind(kind)
        self.label = Self.truncate(label, maxCodePoints: 32)
        self.hostId = Self.normalizeOptionalString(hostId)
        self.endpointKey = Self.normalizeOptionalString(endpointKey)
        self.confirmed = confirmed
        self.detected = detected
    }

    init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.portId = try c.decodeIfPresent(String.self, forKey: .portId) ?? UUID().uuidString.lowercased()
        let rawKind = try c.decodeIfPresent(String.self, forKey: .kind) ?? "other"
        self.kind = Self.normalizeKind(rawKind)
        let rawLabel = try c.decodeIfPresent(String.self, forKey: .label) ?? Self.defaultLabel(forKind: self.kind)
        self.label = Self.truncate(rawLabel, maxCodePoints: 32)
        self.hostId = Self.normalizeOptionalString(try c.decodeIfPresent(String.self, forKey: .hostId))
        self.endpointKey = Self.normalizeOptionalString(try c.decodeIfPresent(String.self, forKey: .endpointKey))
        self.confirmed = try c.decodeIfPresent(Bool.self, forKey: .confirmed) ?? false
        self.detected = try c.decodeIfPresent(Bool.self, forKey: .detected) ?? false
    }

    func encode(to encoder: Encoder) throws {
        var c = encoder.container(keyedBy: CodingKeys.self)
        try c.encode(portId, forKey: .portId)
        try c.encode(Self.normalizeKind(kind), forKey: .kind)
        try c.encode(Self.truncate(label, maxCodePoints: 32), forKey: .label)
        try c.encodeIfPresent(Self.normalizeOptionalString(hostId), forKey: .hostId)
        try c.encodeIfPresent(Self.normalizeOptionalString(endpointKey), forKey: .endpointKey)
        try c.encode(confirmed, forKey: .confirmed)
        try c.encode(detected, forKey: .detected)
    }

    static func normalizeKind(_ raw: String) -> String {
        switch raw.trimmingCharacters(in: .whitespacesAndNewlines).lowercased() {
        case "dp", "displayport":
            return "dp"
        case "hdmi":
            return "hdmi"
        case "usbc", "usb-c", "typec", "type-c":
            return "usbc"
        default:
            return "other"
        }
    }

    static func defaultLabel(forKind kind: String) -> String {
        switch normalizeKind(kind) {
        case "dp": return "DP"
        case "hdmi": return "HDMI"
        case "usbc": return "USB-C"
        default: return "信号口"
        }
    }

    static func normalizeOptionalString(_ raw: String?) -> String? {
        guard let raw else { return nil }
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        return trimmed.isEmpty ? nil : trimmed
    }

    static func truncate(_ raw: String, maxCodePoints: Int) -> String {
        guard maxCodePoints > 0 else { return "" }
        if raw.unicodeScalars.count <= maxCodePoints {
            return raw
        }
        return String(String.UnicodeScalarView(raw.unicodeScalars.prefix(maxCodePoints)))
    }
}

struct PhysicalMergedGroup: Codable, Equatable, Sendable {
    var groupId: String
    var endpointKeys: [String]
    var activePortId: String?
    var ports: [PhysicalPortEntry]
    var sharedName: String?
    var sharedNameUpdatedAtMs: Int64

    // Keep the wire clock exact for JSON decoders that use doubles.
    static let maxNameTimestamp: Int64 = 9_007_199_254_740_991

    private static func nameTimestamp(_ stamp: Int64, for name: String?) -> Int64 {
        name != nil && (1...maxNameTimestamp).contains(stamp) ? stamp : 0
    }

    static func normalizedName(_ raw: String?) -> String? {
        guard let name = raw?.trimmingCharacters(in: CharacterSet(charactersIn: " \t\r\n")),
              PeerDisplayIdentifyTarget.validText(name, maxBytes: 64), name.unicodeScalars.count <= 16,
              name.rangeOfCharacter(from: CharacterSet(charactersIn: "<>&\"'")) == nil else { return nil }
        return name
    }

    enum CodingKeys: String, CodingKey {
        case groupId
        case endpointKeys
        case activePortId
        case ports
        case sharedName
        case sharedNameUpdatedAtMs
    }

    init(
        groupId: String,
        endpointKeys: [String],
        activePortId: String? = nil,
        ports: [PhysicalPortEntry] = [],
        sharedName: String? = nil,
        sharedNameUpdatedAtMs: Int64 = 0
    ) {
        self.groupId = groupId
        self.endpointKeys = endpointKeys
        let name = Self.normalizedName(sharedName)
        self.sharedName = name
        self.sharedNameUpdatedAtMs = Self.nameTimestamp(sharedNameUpdatedAtMs, for: name)
        self.activePortId = PhysicalPortEntry.normalizeOptionalString(activePortId)
        self.ports = Array(ports.prefix(8))
    }

    init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.groupId = try c.decodeIfPresent(String.self, forKey: .groupId) ?? "grp-\(UUID().uuidString.prefix(8).lowercased())"
        self.endpointKeys = try c.decodeIfPresent([String].self, forKey: .endpointKeys) ?? []
        let name = Self.normalizedName(try? c.decode(String.self, forKey: .sharedName))
        let stamp = (try? c.decode(Int64.self, forKey: .sharedNameUpdatedAtMs)) ?? 0
        self.sharedName = name
        self.sharedNameUpdatedAtMs = Self.nameTimestamp(stamp, for: name)
        self.activePortId = PhysicalPortEntry.normalizeOptionalString(try c.decodeIfPresent(String.self, forKey: .activePortId))
        self.ports = Array((try c.decodeIfPresent([PhysicalPortEntry].self, forKey: .ports) ?? []).prefix(8))
    }

    func encode(to encoder: Encoder) throws {
        var c = encoder.container(keyedBy: CodingKeys.self)
        try c.encode(groupId, forKey: .groupId)
        try c.encode(endpointKeys, forKey: .endpointKeys)
        if let name = Self.normalizedName(sharedName) {
            try c.encode(name, forKey: .sharedName)
            if (1...Self.maxNameTimestamp).contains(sharedNameUpdatedAtMs) {
                try c.encode(sharedNameUpdatedAtMs, forKey: .sharedNameUpdatedAtMs)
            }
        }
        try c.encodeIfPresent(PhysicalPortEntry.normalizeOptionalString(activePortId), forKey: .activePortId)
        try c.encode(Array(ports.prefix(8)), forKey: .ports)
    }
}

struct PhysicalStandaloneOverride: Codable, Equatable, Sendable {
    var endpointKey: String
    var activePortId: String?
    var ports: [PhysicalPortEntry]

    enum CodingKeys: String, CodingKey {
        case endpointKey
        case activePortId
        case ports
    }

    init(
        endpointKey: String,
        activePortId: String? = nil,
        ports: [PhysicalPortEntry] = []
    ) {
        self.endpointKey = endpointKey
        self.activePortId = PhysicalPortEntry.normalizeOptionalString(activePortId)
        self.ports = Array(ports.prefix(8))
    }

    init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.endpointKey = try c.decode(String.self, forKey: .endpointKey)
        self.activePortId = PhysicalPortEntry.normalizeOptionalString(try c.decodeIfPresent(String.self, forKey: .activePortId))
        self.ports = Array((try c.decodeIfPresent([PhysicalPortEntry].self, forKey: .ports) ?? []).prefix(8))
    }

    func encode(to encoder: Encoder) throws {
        var c = encoder.container(keyedBy: CodingKeys.self)
        try c.encode(endpointKey, forKey: .endpointKey)
        try c.encodeIfPresent(PhysicalPortEntry.normalizeOptionalString(activePortId), forKey: .activePortId)
        try c.encode(Array(ports.prefix(8)), forKey: .ports)
    }
}

struct PhysicalTopologyConfig: Codable, Equatable, Sendable {
    var revision: UInt64
    var updatedAtMs: Int64
    var originHostId: String
    var mergedGroups: [PhysicalMergedGroup]
    var standaloneOverrides: [PhysicalStandaloneOverride]
    var splitPairs: [String]
    var manualAttributionOnly: Bool
    // Evidence for a question only. Never feed these groups into routing,
    // layout deduplication, active-port reconciliation or display identification.
    var pendingSplitGroups: [PhysicalMergedGroup]
    static let maxPendingSplits = 16

    static let empty = PhysicalTopologyConfig()

    var isDefaultEmpty: Bool {
        revision == 0 && mergedGroups.isEmpty && standaloneOverrides.isEmpty && splitPairs.isEmpty
            && pendingSplitGroups.isEmpty && !manualAttributionOnly
    }

    enum CodingKeys: String, CodingKey {
        case revision
        case updatedAtMs
        case originHostId
        case mergedGroups
        case standaloneOverrides
        case splitPairs
        case manualAttributionOnly
        case pendingSplitGroups
    }

    init(
        revision: UInt64 = 0,
        updatedAtMs: Int64 = 0,
        originHostId: String = "",
        mergedGroups: [PhysicalMergedGroup] = [],
        standaloneOverrides: [PhysicalStandaloneOverride] = [],
        splitPairs: [String] = [],
        manualAttributionOnly: Bool = false,
        pendingSplitGroups: [PhysicalMergedGroup] = []
    ) {
        self.revision = revision
        self.updatedAtMs = updatedAtMs
        self.originHostId = originHostId
        self.mergedGroups = mergedGroups
        self.standaloneOverrides = standaloneOverrides
        self.splitPairs = Self.canonicalizeSplitPairs(splitPairs)
        self.manualAttributionOnly = manualAttributionOnly
        self.pendingSplitGroups = Array(pendingSplitGroups.prefix(Self.maxPendingSplits))
    }

    init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.revision = try c.decodeIfPresent(UInt64.self, forKey: .revision) ?? 0
        self.updatedAtMs = try c.decodeIfPresent(Int64.self, forKey: .updatedAtMs) ?? 0
        self.originHostId = try c.decodeIfPresent(String.self, forKey: .originHostId) ?? ""
        self.mergedGroups = try c.decodeIfPresent([PhysicalMergedGroup].self, forKey: .mergedGroups) ?? []
        self.standaloneOverrides = try c.decodeIfPresent([PhysicalStandaloneOverride].self, forKey: .standaloneOverrides) ?? []
        self.splitPairs = Self.canonicalizeSplitPairs(try c.decodeIfPresent([String].self, forKey: .splitPairs) ?? [])
        self.manualAttributionOnly = try c.decodeIfPresent(Bool.self, forKey: .manualAttributionOnly) ?? false
        let pending = (try? c.decode([PendingSplit].self, forKey: .pendingSplitGroups)) ?? []
        self.pendingSplitGroups = pending.prefix(Self.maxPendingSplits).compactMap(\.group)
    }

    // The legacy group/port decoders create missing IDs. History must always
    // refer to the same IDs on both hosts, and must never replay an input.
    private struct PendingSplit: Decodable {
        private struct PortID: Decodable { let portId: String }
        let group: PhysicalMergedGroup?

        init(from decoder: Decoder) throws {
            guard let c = try? decoder.container(keyedBy: PhysicalMergedGroup.CodingKeys.self),
                  let id = try? c.decode(String.self, forKey: .groupId),
                  !id.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty,
                  let ports = try? c.decode([PortID].self, forKey: .ports), ports.count == 2,
                  var record = try? PhysicalMergedGroup(from: decoder), record.canRestoreSplit else {
                group = nil
                return
            }
            record.activePortId = nil
            group = record
        }
    }

    func encode(to encoder: Encoder) throws {
        var c = encoder.container(keyedBy: CodingKeys.self)
        try c.encode(revision, forKey: .revision)
        try c.encode(updatedAtMs, forKey: .updatedAtMs)
        try c.encode(originHostId, forKey: .originHostId)
        try c.encode(mergedGroups, forKey: .mergedGroups)
        try c.encode(standaloneOverrides, forKey: .standaloneOverrides)
        try c.encode(Self.canonicalizeSplitPairs(splitPairs), forKey: .splitPairs)
        if manualAttributionOnly {
            try c.encode(true, forKey: .manualAttributionOnly)
        }
        if !pendingSplitGroups.isEmpty {
            try c.encode(Array(pendingSplitGroups.prefix(Self.maxPendingSplits)), forKey: .pendingSplitGroups)
        }
    }

    // MARK: - Canonical Keys & LWW Rules (CONTRACT.md §2)

    static func endpointKey(hostId: String, displayKey: String) -> String {
        "\(hostId)|\(displayKey)"
    }

    static func parseEndpointKey(_ key: String) -> (hostId: String, displayKey: String)? {
        guard let sep = key.firstIndex(of: "|") else { return nil }
        let hostId = String(key[..<sep])
        let displayKey = String(key[key.index(after: sep)...])
        guard !hostId.isEmpty, !displayKey.isEmpty else { return nil }
        return (hostId, displayKey)
    }

    static func asciiLessThan(_ lhs: String, _ rhs: String) -> Bool {
        lhs.utf8.lexicographicallyPrecedes(rhs.utf8)
    }

    static func canonicalSplitPairKey(_ a: String, _ b: String) -> String {
        if asciiLessThan(a, b) || a == b {
            return "\(a)+\(b)"
        }
        return "\(b)+\(a)"
    }

    static func canonicalizeSplitPairs(_ pairs: [String]) -> [String] {
        var set = Set<String>()
        set.reserveCapacity(pairs.count)
        for p in pairs {
            let trimmed = p.trimmingCharacters(in: .whitespacesAndNewlines)
            guard !trimmed.isEmpty else { continue }
            set.insert(trimmed)
        }
        return set.sorted(by: asciiLessThan)
    }

    /// 严格 LWW 仲裁（CONTRACT.md §2）：
    /// 1. `incoming.revision > current.revision`
    /// 2. `revision` 相等且 `incoming.updatedAtMs > current.updatedAtMs`
    /// 3. `revision` 与 `updatedAtMs` 均相等且 `incoming.originHostId > current.originHostId`（ASCII 字典序）
    static func shouldAccept(incoming: PhysicalTopologyConfig, over current: PhysicalTopologyConfig) -> Bool {
        if incoming.revision != current.revision {
            return incoming.revision > current.revision
        }
        if incoming.updatedAtMs != current.updatedAtMs {
            return incoming.updatedAtMs > current.updatedAtMs
        }
        return asciiLessThan(current.originHostId, incoming.originHostId)
    }

    func containsSplitPair(_ epA: String, _ epB: String) -> Bool {
        let key = Self.canonicalSplitPairKey(epA, epB)
        return splitPairs.contains(key)
    }

    func mergedGroup(containingEndpointA epA: String, endpointB epB: String) -> PhysicalMergedGroup? {
        mergedGroups.first { group in
            group.endpointKeys.contains(epA) && group.endpointKeys.contains(epB)
        }
    }

    func mergedGroup(containingEndpoint ep: String) -> PhysicalMergedGroup? {
        mergedGroups.first { $0.endpointKeys.contains(ep) }
    }

    mutating func discardPendingSplits(touching endpoints: Set<String>) {
        pendingSplitGroups.removeAll { !endpoints.isDisjoint(with: $0.endpointKeys) }
    }

    // Reject ambiguous or stale evidence even if a peer supplied it.
    func pendingSplits(for hosts: Set<String>) -> [PhysicalMergedGroup] {
        guard hosts.count == 2, !pendingSplitGroups.isEmpty else { return [] }
        var seen = Set<String>()
        var repeated = Set<String>()
        var ids = Set<UInt32>()
        var collisions = Set<UInt32>()
        for group in pendingSplitGroups {
            if !ids.insert(group.splitPromptId).inserted { collisions.insert(group.splitPromptId) }
            for key in group.endpointKeys where !seen.insert(key).inserted { repeated.insert(key) }
        }
        return pendingSplitGroups.filter { group in
            guard group.canRestoreSplit, !collisions.contains(group.splitPromptId),
                  repeated.isDisjoint(with: group.endpointKeys),
                  !containsSplitPair(group.endpointKeys[0], group.endpointKeys[1]),
                  !mergedGroups.contains(where: { $0.groupId == group.groupId }) else { return false }
            return group.endpointKeys.allSatisfy {
                guard let key = Self.parseEndpointKey($0) else { return false }
                return hosts.contains(key.hostId) && mergedGroup(containingEndpoint: $0) == nil
            }
        }
    }

    // Never turn an inferred hard match into a persisted group by renaming it.
    private func sharedGroupIndex(id: String, endpoints: [String]) -> Int? {
        let keys = Set(endpoints)
        guard !id.isEmpty, !keys.isEmpty, keys.count == endpoints.count,
              keys.allSatisfy({ Self.parseEndpointKey($0) != nil }) else { return nil }
        let matches = mergedGroups.indices.filter {
            mergedGroups[$0].groupId == id || !keys.isDisjoint(with: mergedGroups[$0].endpointKeys)
        }
        guard matches.count == 1, let index = matches.first,
              mergedGroups[index].groupId == id, mergedGroups[index].endpointKeys.count == keys.count,
              Set(mergedGroups[index].endpointKeys) == keys else { return nil }
        return index
    }

    func sharedGroupIndex(for monitor: ResolvedPhysicalMonitor) -> Int? {
        guard monitor.merged, !monitor.builtin, let id = monitor.groupId,
              monitor.stableKey == "grp:" + id else { return nil }
        return sharedGroupIndex(id: id, endpoints: monitor.endpointKeys)
    }

    func sharedName(for monitor: ResolvedPhysicalMonitor) -> String? {
        guard let index = sharedGroupIndex(for: monitor) else { return nil }
        return mergedGroups[index].sharedName
    }

    func sharedName(forEndpoint endpoint: String) -> String? {
        guard let group = mergedGroup(containingEndpoint: endpoint), let name = group.sharedName,
              sharedGroupIndex(id: group.groupId, endpoints: group.endpointKeys) != nil else { return nil }
        return name
    }

    // Labels have per-group clocks independent of cabling and layout. Compare
    // the raw UTF-8 bytes on ties; Swift String equality normalizes Unicode.
    @discardableResult
    mutating func mergeSharedNames(from source: Self) -> Bool {
        var changed = false
        for (i, group) in mergedGroups.enumerated() {
            guard sharedGroupIndex(id: group.groupId, endpoints: group.endpointKeys) == i,
                  let index = source.sharedGroupIndex(id: group.groupId, endpoints: group.endpointKeys),
                  let name = source.mergedGroups[index].sharedName
            else { continue }
            let stamp = source.mergedGroups[index].sharedNameUpdatedAtMs
            if let local = group.sharedName {
                guard stamp > group.sharedNameUpdatedAtMs ||
                    (stamp == group.sharedNameUpdatedAtMs && local.utf8.lexicographicallyPrecedes(name.utf8))
                else { continue }
            }
            mergedGroups[i].sharedName = name
            mergedGroups[i].sharedNameUpdatedAtMs = stamp
            changed = true
        }
        return changed
    }

    func preservingSharedNames(from source: Self) -> Self {
        var result = self
        result.mergeSharedNames(from: source)
        return result
    }
}

private extension PhysicalMergedGroup {
    // Keep a pending prompt stable when a second display appears or disappears.
    // Same FNV-1a handle as Windows, disjoint from numbered live suggestions.
    var splitPromptId: UInt32 {
        let hash = groupId.utf8.reduce(UInt32(2_166_136_261)) { ($0 ^ UInt32($1)) &* 16_777_619 }
        return (hash & 0x3fff_ffff) | 0x4000_0000
    }

    var canRestoreSplit: Bool {
        guard !groupId.isEmpty, endpointKeys.count == 2, endpointKeys[0] != endpointKeys[1], ports.count == 2,
              ports[0].portId != ports[1].portId, ports[0].hostId != ports[1].hostId else { return false }
        return endpointKeys.allSatisfy { key in
            guard let ep = PhysicalTopologyConfig.parseEndpointKey(key),
                  ep.displayKey.lowercased() != "builtin" else { return false }
            return ports.contains {
                $0.endpointKey == key && $0.hostId == ep.hostId && $0.detected && !$0.portId.isEmpty
            }
        }
    }
}

// MARK: - Resolved View-Model & OS Action Types

struct ResolvedPhysicalHost: Equatable, Sendable {
    let id: UInt32          // 0 = Windows, 1 = Mac
    let hostId: String
    let name: String
    let local: Bool
    let online: Bool
}

struct ResolvedPhysicalPort: Equatable, Sendable {
    let portId: String
    let monitorKey: String
    let label: String
    let kind: String        // "dp" | "hdmi" | "usbc" | "other"
    let host: Int32         // -1 = unwired, 0 = Windows, 1 = Mac
    let hostId: String?
    let endpointKey: String?
    let confirmed: Bool
    let active: Bool
    let detected: Bool
    let canActivate: Bool
}

enum HardwareSwitchKind: String, Codable, Equatable, Sendable {
    case none
    case smart
    case ddc
    case peerDdc
}

struct ResolvedPhysicalMonitor: Equatable, Sendable {
    let stableKey: String
    let groupId: String?
    let endpointKeys: [String]
    let name: String
    let pnp: String
    let week: UInt32
    let year: UInt32
    let mmW: UInt32
    let mmH: UInt32
    let pxW: UInt32
    let pxH: UInt32
    let hz: UInt32
    let localDisplayKey: String?
    let portrait: Bool
    let builtin: Bool
    let merged: Bool
    let isHardMatch: Bool
    let needsActiveChoice: Bool
    let off: Bool
    let offline: Bool
    let activeOnLocal: Bool
    let hardwareSwitchKind: HardwareSwitchKind
    let needsSmartPairing: Bool
    let remoteLight: Int32
    let suspectGroup: UInt32
    let suspectHint: String
    let ports: [ResolvedPhysicalPort]

    init(
        stableKey: String,
        groupId: String?,
        endpointKeys: [String],
        name: String,
        pnp: String,
        week: UInt32,
        year: UInt32,
        mmW: UInt32,
        mmH: UInt32,
        pxW: UInt32,
        pxH: UInt32,
        hz: UInt32 = 0,
        localDisplayKey: String? = nil,
        portrait: Bool,
        builtin: Bool,
        merged: Bool,
        isHardMatch: Bool = false,
        needsActiveChoice: Bool,
        off: Bool = false,
        offline: Bool = false,
        activeOnLocal: Bool = false,
        hardwareSwitchKind: HardwareSwitchKind = .none,
        needsSmartPairing: Bool = false,
        remoteLight: Int32 = -1,
        suspectGroup: UInt32,
        suspectHint: String,
        ports: [ResolvedPhysicalPort]
    ) {
        self.stableKey = stableKey
        self.groupId = groupId
        self.endpointKeys = endpointKeys
        self.name = name
        self.pnp = pnp
        self.week = week
        self.year = year
        self.mmW = mmW
        self.mmH = mmH
        self.pxW = pxW
        self.pxH = pxH
        self.hz = hz
        self.localDisplayKey = localDisplayKey
        self.portrait = portrait
        self.builtin = builtin
        self.merged = merged
        self.isHardMatch = isHardMatch
        self.needsActiveChoice = needsActiveChoice
        self.off = off
        self.offline = offline
        self.activeOnLocal = activeOnLocal
        self.hardwareSwitchKind = hardwareSwitchKind
        self.needsSmartPairing = needsSmartPairing
        self.remoteLight = remoteLight
        self.suspectGroup = suspectGroup
        self.suspectHint = suspectHint
        self.ports = ports
    }

    func withName(_ newName: String) -> ResolvedPhysicalMonitor {
        ResolvedPhysicalMonitor(
            stableKey: stableKey,
            groupId: groupId,
            endpointKeys: endpointKeys,
            name: newName,
            pnp: pnp,
            week: week,
            year: year,
            mmW: mmW,
            mmH: mmH,
            pxW: pxW,
            pxH: pxH,
            hz: hz,
            localDisplayKey: localDisplayKey,
            portrait: portrait,
            builtin: builtin,
            merged: merged,
            isHardMatch: isHardMatch,
            needsActiveChoice: needsActiveChoice,
            off: off,
            offline: offline,
            activeOnLocal: activeOnLocal,
            hardwareSwitchKind: hardwareSwitchKind,
            needsSmartPairing: needsSmartPairing,
            remoteLight: remoteLight,
            suspectGroup: suspectGroup,
            suspectHint: suspectHint,
            ports: ports
        )
    }
}

struct ResolvedPhysicalTopology: Equatable, Sendable {
    let monitors: [ResolvedPhysicalMonitor]
    let hosts: [ResolvedPhysicalHost]
    let suspectCount: UInt32
}

/// 识别只基于解析后的物理屏与明确的接线关系。切源后发起端的显示器可能已不在 OS 活跃列表中。
enum DisplayIdentifyRouting {
    static func participates(_ monitor: ResolvedPhysicalMonitor, hostId: String) -> Bool {
        guard !hostId.isEmpty else { return false }
        return monitor.endpointKeys.contains { PhysicalTopologyConfig.parseEndpointKey($0)?.hostId == hostId }
            || monitor.ports.contains { $0.confirmed && $0.hostId == hostId }
    }

    /// 两端按同一规则核对。已保存的来源端点、明确指派的端口均可证明参与，
    /// 但收件端必须有唯一的活跃外接屏端点，不能凭型号、名称、主机或活动信号猜测。
    static func destinationKey(
        for monitor: ResolvedPhysicalMonitor,
        senderHostId: String,
        receiver: PeerHostTopology
    ) -> String? {
        guard !monitor.builtin, !receiver.hostId.isEmpty, senderHostId != receiver.hostId,
              participates(monitor, hostId: senderHostId) else { return nil }
        let confirmedKeys = monitor.ports.compactMap { port -> String? in
            guard port.confirmed, port.hostId == receiver.hostId else { return nil }
            return port.endpointKey
        }
        let keys = Set((monitor.endpointKeys + confirmedKeys).compactMap { key -> String? in
            guard let endpoint = PhysicalTopologyConfig.parseEndpointKey(key),
                  endpoint.hostId == receiver.hostId else { return nil }
            return endpoint.displayKey
        })
        guard !keys.isEmpty else { return nil }
        let candidates = receiver.displays.filter { keys.contains($0.displayKey) && !$0.isBuiltin && $0.isActive }
        guard candidates.count == 1, let key = candidates.first?.displayKey,
              receiver.displays.filter({ $0.displayKey == key }).count == 1 else { return nil }
        return key
    }

    static func outgoing(
        _ selection: [(monitor: ResolvedPhysicalMonitor, number: Int, name: String)],
        senderHostId: String,
        receiver: PeerHostTopology
    ) -> PeerDisplayIdentifyRequest? {
        guard receiver.supportsDisplayIdentify == true else { return nil }
        let targets = selection.compactMap { item -> PeerDisplayIdentifyTarget? in
            guard let key = destinationKey(for: item.monitor, senderHostId: senderHostId, receiver: receiver) else { return nil }
            return PeerDisplayIdentifyTarget(displayKey: key, number: item.number, name: item.name)
        }
        return PeerDisplayIdentifyRequest(targets: targets)
    }

    static func incoming(
        _ request: PeerDisplayIdentifyRequest,
        senderHostId: String,
        receiver: PeerHostTopology,
        resolved: ResolvedPhysicalTopology
    ) -> [PeerDisplayIdentifyTarget] {
        let keys = resolved.monitors.compactMap {
            destinationKey(for: $0, senderHostId: senderHostId, receiver: receiver)
        }
        let byKey = Dictionary(grouping: keys, by: { $0 })
        return request.targets.filter { byKey[$0.displayKey]?.count == 1 }
    }
}

enum PhysicalPortOsAction: Equatable, Sendable {
    case enable(displayId: CGDirectDisplayID, displayKey: String)
    case disable(displayId: CGDirectDisplayID, displayKey: String)
}

enum PhysicalTopologyActivateOutcome: Equatable, Sendable {
    case applied
    case protected
    case denied
    case switchUnavailable(needsSmartPairing: Bool)
}

// MARK: - Pure Physical Topology Engine (Deterministic Grouping, Suspected-Duplicate Heuristic & Mutations)

enum PhysicalTopologyEngine {
    static let maxMonitors = 32
    static let maxPortsPerMonitor = 8
    static let maxHosts = 4
    static let unwireHostValue: UInt32 = 0xFFFF

    static func presetPortLabel(for value: UInt32) -> String? {
        switch value {
        case 1: return "DP"
        case 2: return "HDMI"
        case 3: return "USB-C"
        case 4: return "HDMI 1"
        case 5: return "HDMI 2"
        case 6: return "DP 1"
        case 7: return "DP 2"
        default: return nil
        }
    }

    /// 根据实测 MCCS VCP 0x60 锚定输入码推导精确编号接口标签与类型（替代泛化 `"HDMI"` / `"DP"`）。
    static func precisePortSpec(forAnchoredVcp60 code: UInt16) -> (kind: String, label: String)? {
        switch code {
        case 0x11: return ("hdmi", "HDMI 1")
        case 0x12: return ("hdmi", "HDMI 2")
        case 0x0F: return ("dp", "DP 1")
        case 0x10: return ("dp", "DP 2")
        case 0x1B: return ("usbc", "USB-C")
        default: return nil
        }
    }

    private static func isGenericPortLabel(_ label: String) -> Bool {
        let trimmed = trimAsciiWhitespace(label)
        return trimmed == "HDMI" || trimmed == "DP" || trimmed == "信号口" || trimmed.isEmpty
    }

    static func manualPortSpec(for kindCode: UInt32) -> (kind: String, label: String)? {
        switch kindCode {
        case 1: return ("dp", "DP")
        case 2: return ("hdmi", "HDMI")
        case 3: return ("usbc", "USB-C")
        default: return nil
        }
    }

    private static func trimAsciiWhitespace(_ raw: String) -> String {
        let bytes = Array(raw.utf8)
        var start = 0
        var end = bytes.count
        while start < end && (bytes[start] == 0x20 || bytes[start] == 0x09 || bytes[start] == 0x0D || bytes[start] == 0x0A) {
            start += 1
        }
        while end > start && (bytes[end - 1] == 0x20 || bytes[end - 1] == 0x09 || bytes[end - 1] == 0x0D || bytes[end - 1] == 0x0A) {
            end -= 1
        }
        if start == 0 && end == bytes.count {
            return raw
        }
        return String(decoding: bytes[start..<end], as: UTF8.self)
    }

    private static func asciiLowercased(_ raw: String) -> String {
        var out = [UInt8]()
        out.reserveCapacity(raw.utf8.count)
        for b in raw.utf8 {
            if b >= 0x41 && b <= 0x5A {
                out.append(b + 32)
            } else {
                out.append(b)
            }
        }
        return String(decoding: out, as: UTF8.self)
    }

    /// 剥离操作系统为同名显示器附加的尾随重复序号后缀（例如 `"Mi Monitor (2)"` → `"Mi Monitor"`）。
    /// 严格仅剥离尾部 `" (N)"`（其中 `N` 为 `1...99` 且不含前导零，左括号前必须有 ASCII 空格且前缀非空），
    /// 严禁误剥年份如 `"(2025)"`、端口名如 `"(HDMI)"` 或 `"(0)"`/`"(01)"`。
    /// 与 Windows `PhysicalTopology.h` 保持逐字节 100% 语义对称。
    static func stripOsDuplicateOrdinalSuffix(_ raw: String) -> String {
        let trimmed = trimAsciiWhitespace(raw)
        let bytes = Array(trimmed.utf8)
        guard bytes.count >= 5, bytes[bytes.count - 1] == 0x29 /* ')' */ else {
            return trimmed
        }
        var openIdx: Int? = nil
        var i = bytes.count - 2
        while i >= 0 {
            if bytes[i] == 0x28 /* '(' */ {
                openIdx = i
                break
            }
            i -= 1
        }
        guard let open = openIdx, open > 0, bytes[open - 1] == 0x20 /* ' ' */ else {
            return trimmed
        }
        let digitStart = open + 1
        let digitEnd = bytes.count - 1
        let digitLen = digitEnd - digitStart
        guard digitLen == 1 || digitLen == 2 else {
            return trimmed
        }
        let firstDigit = bytes[digitStart]
        guard firstDigit >= 0x31 && firstDigit <= 0x39 /* '1'...'9' */ else {
            return trimmed
        }
        if digitLen == 2 {
            let secondDigit = bytes[digitStart + 1]
            guard secondDigit >= 0x30 && secondDigit <= 0x39 /* '0'...'9' */ else {
                return trimmed
            }
        }
        var prefixEnd = open
        while prefixEnd > 0 && (bytes[prefixEnd - 1] == 0x20 || bytes[prefixEnd - 1] == 0x09) {
            prefixEnd -= 1
        }
        guard prefixEnd > 0 else {
            return trimmed
        }
        return String(decoding: bytes[0..<prefixEnd], as: UTF8.self)
    }

    private struct LiveEndpoint {
        let endpointKey: String
        let hostId: String
        let hostUiId: Int32
        let isLocal: Bool
        let descriptor: PeerDisplayDescriptor
        let normalizedPnp: String
        let manufactureYear: Int
        let manufactureWeek: Int
        let transport: String?
        let isPortrait: Bool
    }

    static func resolve(
        localTopology: PeerHostTopology?,
        peerTopology: PeerHostTopology?,
        localHostId: String,
        localHostName: String,
        peerHostId: String?,
        peerHostName: String?,
        peerOs: String? = "windows",
        peerOnline: Bool,
        config: PhysicalTopologyConfig,
        activeLocalPhysicalCount: Int,
        pairedSmartMonitorIds: Set<String> = [],
        pairedSmartLocalDisplayKeys: Set<String> = [],
        remoteSmartPeerDisplayKeys: Set<String> = []
    ) -> ResolvedPhysicalTopology {
        _ = activeLocalPhysicalCount

        let normalizedPairedSmartIds: Set<String> = Set(
            pairedSmartMonitorIds.compactMap { Config.normalizeDeviceId($0) }
        )
        let normalizedPairedLocalDisplayKeys: Set<String> = Set(
            pairedSmartLocalDisplayKeys
                .map { trimAsciiWhitespace($0).lowercased() }
                .filter { !$0.isEmpty }
        )
        let normalizedRemoteSmartPeerDisplayKeys: Set<String> = Set(
            remoteSmartPeerDisplayKeys
                .map { trimAsciiWhitespace($0).lowercased() }
                .filter { !$0.isEmpty }
        )
        let peerClaimedSmartIds: Set<String> = {
            guard peerOnline, let claims = peerTopology?.smartPortClaims else { return [] }
            return Set(claims.compactMap { Config.normalizeDeviceId($0.smartMonitorId) })
        }()
        let reachableSmartIds = normalizedPairedSmartIds.union(peerClaimedSmartIds)

        let resolvedPeerHostId: String? = {
            if let id = peerTopology?.hostId, !id.isEmpty { return id }
            if let id = peerHostId, !id.isEmpty { return id }
            return nil
        }()
        let resolvedPeerOs = PeerWireConstants.normalizeOsTag(peerTopology?.os ?? peerOs) ?? "windows"
        let localUiHostId: Int32 = 1 // macOS is always 1 (Mac)
        let peerUiHostId: Int32 = (resolvedPeerOs == "windows") ? 0 : 0

        var hosts: [ResolvedPhysicalHost] = []
        if let pId = resolvedPeerHostId {
            let pName = PhysicalPortEntry.truncate(
                (peerTopology?.hostName.isEmpty == false ? peerTopology!.hostName : (peerHostName ?? "Windows")),
                maxCodePoints: 64
            )
            hosts.append(ResolvedPhysicalHost(
                id: UInt32(peerUiHostId),
                hostId: pId,
                name: pName.isEmpty ? "Windows" : pName,
                local: false,
                online: peerOnline
            ))
        }
        let lName = PhysicalPortEntry.truncate(localHostName.isEmpty ? "Mac" : localHostName, maxCodePoints: 64)
        hosts.append(ResolvedPhysicalHost(
            id: UInt32(localUiHostId),
            hostId: localHostId,
            name: lName,
            local: true,
            online: true
        ))
        hosts.sort { $0.id < $1.id }
        if hosts.count > maxHosts {
            hosts = Array(hosts.prefix(maxHosts))
        }

        func uiHostId(for hostId: String?) -> Int32 {
            guard let hostId, !hostId.isEmpty else { return -1 }
            if hostId == localHostId { return localUiHostId }
            if let pId = resolvedPeerHostId, hostId == pId { return peerUiHostId }
            return -1
        }

        // Collect all live endpoints across local + peer topologies
        var endpointsByKey: [String: LiveEndpoint] = [:]
        var orderedEndpoints: [LiveEndpoint] = []

        func appendTopology(_ topo: PeerHostTopology?, isLocal: Bool) {
            guard let topo else { return }
            let hUi: Int32 = isLocal ? localUiHostId : peerUiHostId
            for desc in topo.displays {
                let epKey = PhysicalTopologyConfig.endpointKey(hostId: topo.hostId, displayKey: desc.displayKey)
                guard endpointsByKey[epKey] == nil else { continue }
                let pnp = desc.pnpId.trimmingCharacters(in: .whitespacesAndNewlines).uppercased()
                let year = (desc.manufactureYear.flatMap { (1990...2245).contains($0) ? $0 : nil }) ?? 0
                let week = (desc.manufactureWeek.flatMap { (1...54).contains($0) ? $0 : nil }) ?? 0
                let transport = PeerDisplayDescriptor.normalizeTransportFamily(desc.transportFamily)
                let portrait: Bool = !desc.isBuiltin && (
                    desc.rotationDegrees == 90 || desc.rotationDegrees == 270
                    || (desc.pixelWidth > 0 && desc.pixelHeight > desc.pixelWidth)
                    || (desc.orientedHeightMm > desc.orientedWidthMm + 1.0)
                )
                let ep = LiveEndpoint(
                    endpointKey: epKey,
                    hostId: topo.hostId,
                    hostUiId: hUi,
                    isLocal: isLocal,
                    descriptor: desc,
                    normalizedPnp: pnp,
                    manufactureYear: year,
                    manufactureWeek: week,
                    transport: transport,
                    isPortrait: portrait
                )
                endpointsByKey[epKey] = ep
                orderedEndpoints.append(ep)
            }
        }

        appendTopology(localTopology, isLocal: true)
        appendTopology(peerTopology, isLocal: false)

        let splitPairSet = Set(config.splitPairs)
        var assignedEndpoints = Set<String>()
        var monitors: [ResolvedPhysicalMonitor] = []

        func resolvePanelFields(
            endpoints: [LiveEndpoint],
            rep: LiveEndpoint,
            resolvedPorts: [ResolvedPhysicalPort],
            needsActiveChoice: Bool
        ) -> (
            hz: UInt32,
            localDisplayKey: String?,
            off: Bool,
            offline: Bool,
            activeOnLocal: Bool,
            hardwareSwitchKind: HardwareSwitchKind,
            needsSmartPairing: Bool,
            remoteLight: Int32
        ) {
            let rawHz: Int = {
                if let repHz = rep.descriptor.refreshRateHz, repHz > 0 {
                    return repHz
                }
                return endpoints.compactMap { ep -> Int? in
                    guard let v = ep.descriptor.refreshRateHz, v > 0 else { return nil }
                    return v
                }.first ?? 0
            }()
            let hz = UInt32(max(0, rawHz))
            let localEndpoint = endpoints.first(where: { $0.isLocal })
            let localDisplayKey = localEndpoint?.descriptor.displayKey
            let anyEndpointActive = endpoints.contains(where: { $0.descriptor.isActive })
            let localSoftDisconnected = (localEndpoint != nil && localEndpoint!.descriptor.isActive == false)
            let off = !anyEndpointActive && localSoftDisconnected
            let hasOnlineEndpoint = endpoints.contains(where: { $0.isLocal || peerOnline })
            let offline = !hasOnlineEndpoint
            let activeOnLocal: Bool = {
                if let activePort = resolvedPorts.first(where: { $0.active }) {
                    return activePort.hostId == localHostId
                }
                if needsActiveChoice {
                    return localEndpoint?.descriptor.isActive == true
                }
                return false
            }()

            let anySmartMonitor = endpoints.contains(where: { $0.descriptor.isSmartMonitor })
            let hardwareSwitchKind: HardwareSwitchKind
            let needsSmartPairing: Bool
            if rep.descriptor.isBuiltin {
                hardwareSwitchKind = .none
                needsSmartPairing = false
            } else {
                let hasReachableSmart = endpoints.contains { ep in
                    if let sid = Config.normalizeDeviceId(ep.descriptor.smartMonitorId),
                       reachableSmartIds.contains(sid) {
                        return true
                    }
                    if ep.isLocal,
                       normalizedPairedLocalDisplayKeys.contains(ep.descriptor.displayKey.lowercased()) {
                        return true
                    }
                    if !ep.isLocal,
                       peerOnline,
                       normalizedRemoteSmartPeerDisplayKeys.contains(ep.descriptor.displayKey.lowercased()) {
                        return true
                    }
                    return false
                }
                if hasReachableSmart {
                    hardwareSwitchKind = .smart
                } else if !anySmartMonitor,
                          endpoints.contains(where: {
                              $0.isLocal && $0.descriptor.isActive && !$0.descriptor.isSmartMonitor && $0.descriptor.supportsDdcInput
                          }) {
                    hardwareSwitchKind = .ddc
                } else if !anySmartMonitor,
                          peerOnline,
                          endpoints.contains(where: {
                              !$0.isLocal && $0.descriptor.isActive && !$0.descriptor.isSmartMonitor && $0.descriptor.supportsDdcInput
                          }) {
                    hardwareSwitchKind = .peerDdc
                } else {
                    hardwareSwitchKind = .none
                }
                needsSmartPairing = (hardwareSwitchKind == .none && anySmartMonitor)
            }

            let remoteLight: Int32 = {
                guard peerOnline else { return -1 }
                let peerEp = endpoints.first(where: { !$0.isLocal && $0.descriptor.isActive && $0.descriptor.brightnessPercent != nil })
                    ?? endpoints.first(where: { !$0.isLocal && $0.descriptor.brightnessPercent != nil })
                if let pct = peerEp?.descriptor.brightnessPercent, (0...100).contains(pct) {
                    return Int32(pct)
                }
                return -1
            }()

            return (
                hz,
                localDisplayKey,
                off,
                offline,
                activeOnLocal,
                hardwareSwitchKind,
                needsSmartPairing,
                remoteLight
            )
        }

        // Helper: resolve ports + metadata for a merged group
        func buildMergedMonitor(
            stableKey: String,
            groupId: String,
            endpointKeys: [String],
            persistedPorts: [PhysicalPortEntry],
            activePortId: String?,
            defaultConfirmed: Bool
        ) -> ResolvedPhysicalMonitor? {
            let liveEps = endpointKeys.compactMap { endpointsByKey[$0] }
            guard !liveEps.isEmpty else { return nil }

            // Representative display: prefer active local, then any active, then local, then first
            let rep = liveEps.first(where: { $0.isLocal && $0.descriptor.isActive })
                ?? liveEps.first(where: { $0.descriptor.isActive })
                ?? liveEps.first(where: { $0.isLocal })
                ?? liveEps[0]

            // Build port list from persistedPorts + synthesize any missing live endpoints
            var workingPorts: [PhysicalPortEntry] = []
            var seenEndpointKeys = Set<String>()
            for var port in persistedPorts {
                if let epKey = port.endpointKey {
                    seenEndpointKeys.insert(epKey)
                    if let ep = endpointsByKey[epKey] {
                        port.detected = true
                        if !port.confirmed,
                           !ep.descriptor.isBuiltin,
                           isGenericPortLabel(port.label),
                           let precise = precisePortSpec(forAnchoredVcp60: ep.descriptor.anchoredVcp60) {
                            port.kind = precise.kind
                            port.label = precise.label
                        }
                    }
                }
                workingPorts.append(port)
            }
            for ep in liveEps where !seenEndpointKeys.contains(ep.endpointKey) {
                let precise = ep.descriptor.isBuiltin
                    ? nil
                    : precisePortSpec(forAnchoredVcp60: ep.descriptor.anchoredVcp60)
                let kind = precise?.kind ?? (ep.transport ?? "other")
                let label = precise?.label ?? PhysicalPortEntry.defaultLabel(forKind: kind)
                workingPorts.append(PhysicalPortEntry(
                    portId: "det:\(ep.endpointKey)",
                    kind: kind,
                    label: label,
                    hostId: ep.hostId,
                    endpointKey: ep.endpointKey,
                    confirmed: defaultConfirmed,
                    detected: true
                ))
                seenEndpointKeys.insert(ep.endpointKey)
            }
            if workingPorts.count > maxPortsPerMonitor {
                workingPorts = Array(workingPorts.prefix(maxPortsPerMonitor))
            }

            let liveActiveCount = workingPorts.filter { port in
                guard let epKey = port.endpointKey, let ep = endpointsByKey[epKey] else { return false }
                return ep.descriptor.isActive
            }.count

            let normalizedActivePortId = PhysicalPortEntry.normalizeOptionalString(activePortId)
            let hasValidActiveChoice: Bool = {
                guard let activeId = normalizedActivePortId,
                      let ap = workingPorts.first(where: { $0.portId == activeId }),
                      uiHostId(for: ap.hostId) >= 0 else {
                    return false
                }
                if liveActiveCount > 1 {
                    guard let epKey = ap.endpointKey, let ep = endpointsByKey[epKey] else {
                        return false
                    }
                    return ep.descriptor.isActive
                }
                return true
            }()
            let needsActiveChoice = (liveActiveCount > 1 && !hasValidActiveChoice)

            let resolvedPorts: [ResolvedPhysicalPort] = workingPorts.map { port in
                let hostUi = uiHostId(for: port.hostId)
                let boundLiveEp = port.endpointKey.flatMap { endpointsByKey[$0] }
                let active: Bool
                if let ep = boundLiveEp, !ep.descriptor.isActive {
                    active = false
                } else if liveActiveCount > 1 {
                    active = hasValidActiveChoice && (port.portId == normalizedActivePortId)
                } else if liveActiveCount == 1 {
                    active = (boundLiveEp?.descriptor.isActive == true)
                } else {
                    active = false
                }
                let hasBoundEndpoint = (port.endpointKey != nil && !port.endpointKey!.isEmpty)
                let canActivate = hostUi >= 0 && hasBoundEndpoint
                return ResolvedPhysicalPort(
                    portId: port.portId,
                    monitorKey: stableKey,
                    label: PhysicalPortEntry.truncate(port.label, maxCodePoints: 32),
                    kind: PhysicalPortEntry.normalizeKind(port.kind),
                    host: hostUi,
                    hostId: port.hostId,
                    endpointKey: port.endpointKey,
                    confirmed: port.confirmed,
                    active: active,
                    detected: port.detected,
                    canActivate: canActivate
                )
            }

            let repPnp = liveEps.first(where: { !$0.normalizedPnp.isEmpty })?.normalizedPnp ?? rep.normalizedPnp
            let repWeek = liveEps.first(where: { $0.manufactureWeek > 0 })?.manufactureWeek ?? 0
            let repYear = liveEps.first(where: { $0.manufactureYear > 0 })?.manufactureYear ?? 0

            var isHardMatch = stableKey.hasPrefix("hard:")
            if !isHardMatch && liveEps.count >= 2 {
                outer: for i in 0..<liveEps.count {
                    for j in (i + 1)..<liveEps.count {
                        if liveEps[i].hostId != liveEps[j].hostId && isHardConfirmedMatch(liveEps[i], liveEps[j]) {
                            isHardMatch = true
                            break outer
                        }
                    }
                }
            }

            let panel = resolvePanelFields(
                endpoints: liveEps,
                rep: rep,
                resolvedPorts: resolvedPorts,
                needsActiveChoice: needsActiveChoice
            )

            // 主机无关的跨端一致规范代表名（与 Windows PhysicalTopology.h 100% 对称）
            let namedEps = liveEps
                .filter { !trimAsciiWhitespace($0.descriptor.name).isEmpty }
                .sorted { PhysicalTopologyConfig.asciiLessThan($0.endpointKey, $1.endpointKey) }
            let chosenName: String = {
                guard !namedEps.isEmpty else { return rep.descriptor.name }
                let normalized = namedEps.map { ep -> (raw: String, base: String, baseLower: String) in
                    let raw = trimAsciiWhitespace(ep.descriptor.name)
                    let base = stripOsDuplicateOrdinalSuffix(raw)
                    return (raw, base, asciiLowercased(base))
                }
                let firstLower = normalized[0].baseLower
                let allSameBase = normalized.allSatisfy { $0.baseLower == firstLower }
                if allSameBase {
                    if let clean = normalized.first(where: { $0.raw == $0.base }) {
                        return clean.base
                    }
                    return normalized[0].base
                } else {
                    if let activePort = resolvedPorts.first(where: { $0.active }),
                       let activeEpKey = activePort.endpointKey,
                       let activeEp = endpointsByKey[activeEpKey] {
                        let activeRaw = trimAsciiWhitespace(activeEp.descriptor.name)
                        if !activeRaw.isEmpty {
                            return stripOsDuplicateOrdinalSuffix(activeRaw)
                        }
                    }
                    return normalized[0].base
                }
            }()

            return ResolvedPhysicalMonitor(
                stableKey: stableKey,
                groupId: groupId,
                endpointKeys: endpointKeys,
                name: PhysicalPortEntry.truncate(chosenName, maxCodePoints: 64),
                pnp: PhysicalPortEntry.truncate(repPnp, maxCodePoints: 16),
                week: UInt32(max(0, repWeek)),
                year: UInt32(max(0, repYear)),
                mmW: UInt32(max(0, Int(rep.descriptor.orientedWidthMm.rounded()))),
                mmH: UInt32(max(0, Int(rep.descriptor.orientedHeightMm.rounded()))),
                pxW: UInt32(max(0, rep.descriptor.pixelWidth)),
                pxH: UInt32(max(0, rep.descriptor.pixelHeight)),
                hz: panel.hz,
                localDisplayKey: panel.localDisplayKey,
                portrait: rep.isPortrait,
                builtin: rep.descriptor.isBuiltin,
                merged: true,
                isHardMatch: isHardMatch,
                needsActiveChoice: needsActiveChoice,
                off: panel.off,
                offline: panel.offline,
                activeOnLocal: panel.activeOnLocal,
                hardwareSwitchKind: panel.hardwareSwitchKind,
                needsSmartPairing: panel.needsSmartPairing,
                remoteLight: panel.remoteLight,
                suspectGroup: 0,
                suspectHint: "",
                ports: resolvedPorts
            )
        }

        // 1. Authoritative persisted mergedGroups
        for group in config.mergedGroups {
            let groupLive = group.endpointKeys.filter { endpointsByKey[$0] != nil && !assignedEndpoints.contains($0) }
            guard !groupLive.isEmpty else { continue }
            let stableKey = "grp:\(group.groupId)"
            if let mon = buildMergedMonitor(
                stableKey: stableKey,
                groupId: group.groupId,
                endpointKeys: group.endpointKeys,
                persistedPorts: group.ports,
                activePortId: group.activePortId,
                defaultConfirmed: true
            ) {
                monitors.append(mon)
                for epKey in group.endpointKeys {
                    assignedEndpoints.insert(epKey)
                }
            }
        }

        // 2. Hard Confirmed Match (same smartMonitorId, OR same 7-char pnpId + non-zero serialNumber, not in splitPairs)
        let remainingAfterExplicit = orderedEndpoints
            .filter { !assignedEndpoints.contains($0.endpointKey) && !$0.descriptor.isBuiltin }
            .sorted { PhysicalTopologyConfig.asciiLessThan($0.endpointKey, $1.endpointKey) }

        var hardCandidates: [(LiveEndpoint, LiveEndpoint, String)] = []
        for i in 0..<remainingAfterExplicit.count {
            let a = remainingAfterExplicit[i]
            for j in (i + 1)..<remainingAfterExplicit.count {
                let b = remainingAfterExplicit[j]
                guard a.hostId != b.hostId else { continue }
                let pairKey = PhysicalTopologyConfig.canonicalSplitPairKey(a.endpointKey, b.endpointKey)
                guard !splitPairSet.contains(pairKey) else { continue }
                if isHardConfirmedMatch(a, b) {
                    hardCandidates.append((a, b, pairKey))
                }
            }
        }
        hardCandidates.sort { PhysicalTopologyConfig.asciiLessThan($0.2, $1.2) }
        for (a, b, pairKey) in hardCandidates {
            guard !assignedEndpoints.contains(a.endpointKey),
                  !assignedEndpoints.contains(b.endpointKey) else { continue }
            let stableKey = "hard:\(pairKey)"
            let eps = [a.endpointKey, b.endpointKey].sorted(by: PhysicalTopologyConfig.asciiLessThan)
            if let mon = buildMergedMonitor(
                stableKey: stableKey,
                groupId: stableKey,
                endpointKeys: eps,
                persistedPorts: [],
                activePortId: nil,
                defaultConfirmed: true
            ) {
                monitors.append(mon)
                assignedEndpoints.insert(a.endpointKey)
                assignedEndpoints.insert(b.endpointKey)
            }
        }

        // 3. Suspected Same-Physical-Monitor Pairing (deterministic 1-to-1 greedy matching per CONTRACT.md §2)
        let remainingForSuspect = orderedEndpoints
            .filter { !assignedEndpoints.contains($0.endpointKey) && !$0.descriptor.isBuiltin }
            .sorted { PhysicalTopologyConfig.asciiLessThan($0.endpointKey, $1.endpointKey) }

        struct SuspectCandidate {
            let a: LiveEndpoint
            let b: LiveEndpoint
            let sameOrientation: Bool
            let mmDiff: Double
            let minEp: String
            let maxEp: String
        }

        var suspectCandidates: [SuspectCandidate] = []
        for i in 0..<remainingForSuspect.count {
            let a = remainingForSuspect[i]
            for j in (i + 1)..<remainingForSuspect.count {
                let b = remainingForSuspect[j]
                guard a.hostId != b.hostId else { continue }
                let pairKey = PhysicalTopologyConfig.canonicalSplitPairKey(a.endpointKey, b.endpointKey)
                guard !splitPairSet.contains(pairKey) else { continue }
                // Same non-empty 7-char pnpId (case-insensitive)
                guard a.normalizedPnp.count == 7, a.normalizedPnp == b.normalizedPnp else { continue }
                // Same valid manufactureYear (1990..2245) AND same valid manufactureWeek (1..54)
                guard (1990...2245).contains(a.manufactureYear),
                      a.manufactureYear == b.manufactureYear,
                      (1...54).contains(a.manufactureWeek),
                      a.manufactureWeek == b.manufactureWeek else { continue }
                // Complementary transport family: DP <-> HDMI
                let complementary = (a.transport == "dp" && b.transport == "hdmi")
                    || (a.transport == "hdmi" && b.transport == "dp")
                guard complementary else { continue }

                let sameOrientation = (a.isPortrait == b.isPortrait)
                let mmDiff = abs(a.descriptor.orientedWidthMm - b.descriptor.orientedWidthMm)
                    + abs(a.descriptor.orientedHeightMm - b.descriptor.orientedHeightMm)
                let minEp = PhysicalTopologyConfig.asciiLessThan(a.endpointKey, b.endpointKey) ? a.endpointKey : b.endpointKey
                let maxEp = minEp == a.endpointKey ? b.endpointKey : a.endpointKey
                suspectCandidates.append(SuspectCandidate(
                    a: a,
                    b: b,
                    sameOrientation: sameOrientation,
                    mmDiff: mmDiff,
                    minEp: minEp,
                    maxEp: maxEp
                ))
            }
        }

        suspectCandidates.sort { lhs, rhs in
            if lhs.sameOrientation != rhs.sameOrientation {
                return lhs.sameOrientation && !rhs.sameOrientation
            }
            if abs(lhs.mmDiff - rhs.mmDiff) > 1e-6 {
                return lhs.mmDiff < rhs.mmDiff
            }
            if lhs.minEp != rhs.minEp {
                return PhysicalTopologyConfig.asciiLessThan(lhs.minEp, rhs.minEp)
            }
            return PhysicalTopologyConfig.asciiLessThan(lhs.maxEp, rhs.maxEp)
        }

        var suspectGroupByEndpoint: [String: (group: UInt32, hint: String)] = [:]
        var nextSuspectGroup: UInt32 = 1
        var matchedSuspectEndpoints = Set<String>()
        var pendingCount: UInt32 = 0
        // A switched-away input may disappear from the OS entirely. Attach the
        // question to its live counterpart without adding a phantom monitor.
        for group in config.pendingSplits(for: Set(hosts.map(\.hostId))) {
            let live = group.endpointKeys.compactMap { endpointsByKey[$0] }
            guard !live.isEmpty, assignedEndpoints.isDisjoint(with: group.endpointKeys),
                  !live.contains(where: { $0.descriptor.isBuiltin }) else { continue }
            let hint: String
            if live.count == 1 {
                guard let missing = group.ports.first(where: { $0.endpointKey != live[0].endpointKey }),
                      let host = hosts.first(where: { $0.hostId == missing.hostId }) else { continue }
                let name = PhysicalPortEntry.truncate(host.name, maxCodePoints: 18)
                let label = PhysicalPortEntry.truncate(missing.label, maxCodePoints: 29)
                hint = "上次连接 · \(name) · \(label)（当前未上报）"
            } else {
                hint = "此前已合并，拆分后请重新确认"
            }
            for ep in live {
                suspectGroupByEndpoint[ep.endpointKey] = (group.splitPromptId, hint)
                matchedSuspectEndpoints.insert(ep.endpointKey)
            }
            pendingCount += 1
        }
        for cand in suspectCandidates {
            guard !matchedSuspectEndpoints.contains(cand.a.endpointKey),
                  !matchedSuspectEndpoints.contains(cand.b.endpointKey) else { continue }
            let hint = "同型号 · \(cand.a.manufactureYear)W\(cand.a.manufactureWeek) · DP/HDMI"
            suspectGroupByEndpoint[cand.a.endpointKey] = (nextSuspectGroup, hint)
            suspectGroupByEndpoint[cand.b.endpointKey] = (nextSuspectGroup, hint)
            matchedSuspectEndpoints.insert(cand.a.endpointKey)
            matchedSuspectEndpoints.insert(cand.b.endpointKey)
            nextSuspectGroup += 1
        }
        let suspectCount = nextSuspectGroup - 1 + pendingCount

        // 4. Standalone monitors (all remaining unassigned endpoints, including builtin & suspected)
        let standaloneOverridesByKey = Dictionary(
            config.standaloneOverrides.map { ($0.endpointKey, $0) },
            uniquingKeysWith: { first, _ in first }
        )

        for ep in orderedEndpoints where !assignedEndpoints.contains(ep.endpointKey) {
            let stableKey = "ep:\(ep.endpointKey)"
            let override = standaloneOverridesByKey[ep.endpointKey]
            var workingPorts: [PhysicalPortEntry] = []
            var hasDetected = false
            if let override {
                for var port in override.ports {
                    if port.endpointKey == ep.endpointKey {
                        hasDetected = true
                        port.detected = true
                        if !port.confirmed,
                           !ep.descriptor.isBuiltin,
                           isGenericPortLabel(port.label),
                           let precise = precisePortSpec(forAnchoredVcp60: ep.descriptor.anchoredVcp60) {
                            port.kind = precise.kind
                            port.label = precise.label
                        }
                    }
                    workingPorts.append(port)
                }
            }
            if !hasDetected {
                let precise = ep.descriptor.isBuiltin
                    ? nil
                    : precisePortSpec(forAnchoredVcp60: ep.descriptor.anchoredVcp60)
                let kind = ep.descriptor.isBuiltin ? "other" : (precise?.kind ?? (ep.transport ?? "other"))
                let defaultLabel: String
                if ep.descriptor.isBuiltin {
                    defaultLabel = "内置"
                } else if let precise {
                    defaultLabel = precise.label
                } else if kind == "dp" || kind == "hdmi" || kind == "usbc" {
                    defaultLabel = PhysicalPortEntry.defaultLabel(forKind: kind)
                } else {
                    defaultLabel = "信号口"
                }
                workingPorts.insert(PhysicalPortEntry(
                    portId: "det:\(ep.endpointKey)",
                    kind: kind,
                    label: defaultLabel,
                    hostId: ep.hostId,
                    endpointKey: ep.endpointKey,
                    confirmed: false,
                    detected: true
                ), at: 0)
            }
            if workingPorts.count > maxPortsPerMonitor {
                workingPorts = Array(workingPorts.prefix(maxPortsPerMonitor))
            }

            let resolvedPorts: [ResolvedPhysicalPort] = workingPorts.map { port in
                let hostUi = uiHostId(for: port.hostId)
                let hasBoundEndpoint = (port.endpointKey != nil && !port.endpointKey!.isEmpty)
                let active: Bool
                if port.endpointKey == ep.endpointKey {
                    active = ep.descriptor.isActive
                } else {
                    active = false
                }
                let canActivate = hostUi >= 0 && hasBoundEndpoint && (workingPorts.count >= 2 || !active)
                return ResolvedPhysicalPort(
                    portId: port.portId,
                    monitorKey: stableKey,
                    label: PhysicalPortEntry.truncate(port.label, maxCodePoints: 32),
                    kind: PhysicalPortEntry.normalizeKind(port.kind),
                    host: hostUi,
                    hostId: port.hostId,
                    endpointKey: port.endpointKey,
                    confirmed: port.confirmed,
                    active: active,
                    detected: port.detected,
                    canActivate: canActivate
                )
            }

            let suspect = suspectGroupByEndpoint[ep.endpointKey]
            let panel = resolvePanelFields(
                endpoints: [ep],
                rep: ep,
                resolvedPorts: resolvedPorts,
                needsActiveChoice: false
            )
            monitors.append(ResolvedPhysicalMonitor(
                stableKey: stableKey,
                groupId: nil,
                endpointKeys: [ep.endpointKey],
                name: PhysicalPortEntry.truncate(ep.descriptor.name, maxCodePoints: 64),
                pnp: PhysicalPortEntry.truncate(ep.normalizedPnp, maxCodePoints: 16),
                week: UInt32(max(0, ep.manufactureWeek)),
                year: UInt32(max(0, ep.manufactureYear)),
                mmW: UInt32(max(0, Int(ep.descriptor.orientedWidthMm.rounded()))),
                mmH: UInt32(max(0, Int(ep.descriptor.orientedHeightMm.rounded()))),
                pxW: UInt32(max(0, ep.descriptor.pixelWidth)),
                pxH: UInt32(max(0, ep.descriptor.pixelHeight)),
                hz: panel.hz,
                localDisplayKey: panel.localDisplayKey,
                portrait: ep.isPortrait,
                builtin: ep.descriptor.isBuiltin,
                merged: false,
                isHardMatch: false,
                needsActiveChoice: false,
                off: panel.off,
                offline: panel.offline,
                activeOnLocal: panel.activeOnLocal,
                hardwareSwitchKind: panel.hardwareSwitchKind,
                needsSmartPairing: panel.needsSmartPairing,
                remoteLight: panel.remoteLight,
                suspectGroup: suspect?.group ?? 0,
                suspectHint: PhysicalPortEntry.truncate(suspect?.hint ?? "", maxCodePoints: 64),
                ports: resolvedPorts
            ))
            assignedEndpoints.insert(ep.endpointKey)
        }

        // Deterministic monitor ordering:
        // 1) External merged monitors
        // 2) Suspected pairs grouped by suspectGroup
        // 3) Unmerged external monitors
        // 4) Builtin monitors
        monitors.sort { lhs, rhs in
            if lhs.builtin != rhs.builtin { return !lhs.builtin && rhs.builtin }
            if lhs.merged != rhs.merged { return lhs.merged && !rhs.merged }
            let lhsSuspect = lhs.suspectGroup > 0
            let rhsSuspect = rhs.suspectGroup > 0
            if lhsSuspect != rhsSuspect { return lhsSuspect && !rhsSuspect }
            if lhs.suspectGroup != rhs.suspectGroup { return lhs.suspectGroup < rhs.suspectGroup }
            return PhysicalTopologyConfig.asciiLessThan(lhs.stableKey, rhs.stableKey)
        }
        if monitors.count > maxMonitors {
            monitors = Array(monitors.prefix(maxMonitors))
        }

        // 拓扑级跨端确定性规范命名与编号（仅针对非内置显示器，在排序与截断后执行）
        var indicesByBaseLower: [String: [Int]] = [:]
        var baseLowerOrder: [String] = []
        for idx in monitors.indices {
            let mon = monitors[idx]
            guard !mon.builtin else { continue }
            // Explicit labels, including an intentional "(2)", are not OS suffixes.
            if let shared = config.sharedName(for: mon) {
                monitors[idx] = mon.withName(shared)
                continue
            }
            let raw = trimAsciiWhitespace(mon.name)
            guard !raw.isEmpty else { continue }
            let base = stripOsDuplicateOrdinalSuffix(raw)
            guard !base.isEmpty else { continue }
            let key = asciiLowercased(base)
            if indicesByBaseLower[key] == nil {
                baseLowerOrder.append(key)
            }
            indicesByBaseLower[key, default: []].append(idx)
        }

        for key in baseLowerOrder {
            guard let indices = indicesByBaseLower[key], !indices.isEmpty else { continue }
            let displayBase: String = {
                for idx in indices {
                    let raw = trimAsciiWhitespace(monitors[idx].name)
                    let base = stripOsDuplicateOrdinalSuffix(raw)
                    if raw == base {
                        return base
                    }
                }
                return stripOsDuplicateOrdinalSuffix(trimAsciiWhitespace(monitors[indices[0]].name))
            }()

            if indices.count >= 2 {
                for (k, idx) in indices.enumerated() {
                    let suffix = " (\(k + 1))"
                    let maxBaseLen = max(0, 64 - suffix.count)
                    let finalName = PhysicalPortEntry.truncate(displayBase, maxCodePoints: maxBaseLen) + suffix
                    monitors[idx] = monitors[idx].withName(finalName)
                }
            } else {
                let idx = indices[0]
                let raw = trimAsciiWhitespace(monitors[idx].name)
                let base = stripOsDuplicateOrdinalSuffix(raw)
                if monitors[idx].merged || raw != base {
                    let finalName = PhysicalPortEntry.truncate(displayBase, maxCodePoints: 64)
                    monitors[idx] = monitors[idx].withName(finalName)
                }
            }
        }

        return ResolvedPhysicalTopology(
            monitors: monitors,
            hosts: hosts,
            suspectCount: suspectCount
        )
    }

    private static func isHardConfirmedMatch(_ a: LiveEndpoint, _ b: LiveEndpoint) -> Bool {
        if let idA = Config.normalizeDeviceId(a.descriptor.smartMonitorId),
           let idB = Config.normalizeDeviceId(b.descriptor.smartMonitorId),
           idA.caseInsensitiveCompare(idB) == .orderedSame {
            return true
        }
        if a.normalizedPnp.count == 7,
           a.normalizedPnp == b.normalizedPnp,
           a.descriptor.serialNumber != 0,
           a.descriptor.serialNumber == b.descriptor.serialNumber {
            return true
        }
        return false
    }

    // A label edit must never win a concurrent input switch or layout edit.
    static func renameSharedMonitor(
        _ monitor: ResolvedPhysicalMonitor, name: String, in config: PhysicalTopologyConfig,
        localHostId: String, nowMs: Int64
    ) -> PhysicalTopologyConfig? {
        guard let index = config.sharedGroupIndex(for: monitor),
              DisplayIdentifyRouting.participates(monitor, hostId: localHostId),
              let normalized = PhysicalMergedGroup.normalizedName(name) else { return nil }
        let old = config.mergedGroups[index]
        if old.sharedName?.utf8.elementsEqual(normalized.utf8) == true { return config }
        guard old.sharedNameUpdatedAtMs < PhysicalMergedGroup.maxNameTimestamp,
              nowMs <= PhysicalMergedGroup.maxNameTimestamp else { return nil }
        var next = config
        next.mergedGroups[index].sharedName = normalized
        next.mergedGroups[index].sharedNameUpdatedAtMs = max(2, nowMs, old.sharedNameUpdatedAtMs + 1)
        return next
    }

    // MARK: - Config Mutations (Pure Functions Bumping Revision + Timestamp)

    private static func pendingSplit(
        id: UInt32, members: [ResolvedPhysicalMonitor],
        config: PhysicalTopologyConfig, resolved: ResolvedPhysicalTopology
    ) -> PhysicalMergedGroup? {
        guard !members.isEmpty, members.count <= 2,
              let group = config.pendingSplits(for: Set(resolved.hosts.map(\.hostId)))
                .first(where: { $0.splitPromptId == id }) else { return nil }
        let keys = Set(group.endpointKeys)
        guard members.allSatisfy({ $0.endpointKeys.count == 1 && keys.contains($0.endpointKeys[0]) }),
              resolved.monitors.allSatisfy({
                  keys.isDisjoint(with: $0.endpointKeys) || $0.suspectGroup == id
              }) else { return nil }
        return group
    }

    static func mergeSuspectGroup(
        suspectGroupId: UInt32,
        in config: PhysicalTopologyConfig,
        resolved: ResolvedPhysicalTopology,
        localHostId: String,
        nowMs: Int64
    ) -> PhysicalTopologyConfig? {
        guard suspectGroupId > 0 else { return nil }
        let pair = resolved.monitors.filter { $0.suspectGroup == suspectGroupId && !$0.merged && !$0.builtin }
        if suspectGroupId & 0x4000_0000 != 0 {
            guard let group = pendingSplit(id: suspectGroupId, members: pair, config: config, resolved: resolved)
            else { return nil }
            if pair.count == 1 {
                // The absent input has no live handle. Restore just the exact
                // remembered pair, with no active-port command for either OS.
                var ports = group.ports
                guard let live = pair[0].ports.first(where: { $0.detected && $0.endpointKey == pair[0].endpointKeys[0] }),
                      let index = ports.firstIndex(where: { $0.endpointKey == live.endpointKey }),
                      ports[index].hostId == live.hostId else { return nil }
                ports[index].label = live.label
                ports[index].kind = live.kind
                return finishMerge(group.endpointKeys, ports: ports, activePortId: nil, in: config,
                                   resolved: resolved, localHostId: localHostId, nowMs: nowMs)
            }
        }
        guard pair.count == 2 else { return nil }
        return mergeMonitors(
            monitorKeyA: pair[0].stableKey,
            monitorKeyB: pair[1].stableKey,
            in: config,
            resolved: resolved,
            localHostId: localHostId,
            nowMs: nowMs
        )
    }

    static func mergeMonitors(
        monitorKeyA: String,
        monitorKeyB: String,
        in config: PhysicalTopologyConfig,
        resolved: ResolvedPhysicalTopology,
        localHostId: String,
        nowMs: Int64
    ) -> PhysicalTopologyConfig? {
        guard monitorKeyA != monitorKeyB,
              let monA = resolved.monitors.first(where: { $0.stableKey == monitorKeyA }),
              let monB = resolved.monitors.first(where: { $0.stableKey == monitorKeyB }),
              !monA.merged, !monB.merged,
              !monA.builtin, !monB.builtin else {
            return nil
        }
        // A manual merge from the name menu must not consume two unrelated
        // pending pairs. Resolve one of the two prompts first.
        if monA.suspectGroup & monB.suspectGroup & 0x4000_0000 != 0,
           monA.suspectGroup != monB.suspectGroup { return nil }

        let endpointKeys = Array(Set(monA.endpointKeys + monB.endpointKeys))
            .sorted(by: PhysicalTopologyConfig.asciiLessThan)
        guard endpointKeys.count >= 2 else { return nil }

        var ports: [PhysicalPortEntry] = []
        var mergedResolvedPorts: [ResolvedPhysicalPort] = []
        var seenPortIds = Set<String>()
        for mon in [monA, monB] {
            for p in mon.ports {
                guard seenPortIds.insert(p.portId).inserted else { continue }
                ports.append(PhysicalPortEntry(
                    portId: p.portId,
                    kind: p.kind,
                    label: p.label,
                    hostId: p.hostId,
                    endpointKey: p.endpointKey,
                    confirmed: p.detected ? true : p.confirmed,
                    detected: p.detected
                ))
                mergedResolvedPorts.append(p)
            }
        }
        if ports.count > maxPortsPerMonitor {
            ports = Array(ports.prefix(maxPortsPerMonitor))
            mergedResolvedPorts = Array(mergedResolvedPorts.prefix(maxPortsPerMonitor))
        }

        // Only prefill activePortId when exactly one port is live-active; when both OSes are
        // active simultaneously (dual-active) or none is active, leave activePortId = nil.
        let liveActivePorts = mergedResolvedPorts.filter { $0.active }
        let activePortId: String? = (liveActivePorts.count == 1) ? liveActivePorts[0].portId : nil
        return finishMerge(endpointKeys, ports: ports, activePortId: activePortId, in: config,
                           resolved: resolved, localHostId: localHostId, nowMs: nowMs)
    }

    private static func finishMerge(
        _ endpointKeys: [String], ports: [PhysicalPortEntry], activePortId: String?,
        in config: PhysicalTopologyConfig, resolved: ResolvedPhysicalTopology,
        localHostId: String, nowMs: Int64
    ) -> PhysicalTopologyConfig {
        var next = config
        let epSet = Set(endpointKeys)
        let previous = config.pendingSplits(for: Set(resolved.hosts.map(\.hostId)))
            .first { Set($0.endpointKeys) == epSet }
        next.discardPendingSplits(touching: epSet)
        next.standaloneOverrides.removeAll { epSet.contains($0.endpointKey) }
        next.mergedGroups.removeAll { group in
            group.endpointKeys.contains(where: { epSet.contains($0) })
        }
        // Remove splitPairs between these endpoints since user explicitly merged them
        var pairKeysToRemove = Set<String>()
        for i in 0..<endpointKeys.count {
            for j in (i + 1)..<endpointKeys.count {
                pairKeysToRemove.insert(PhysicalTopologyConfig.canonicalSplitPairKey(endpointKeys[i], endpointKeys[j]))
            }
        }
        next.splitPairs.removeAll { pairKeysToRemove.contains($0) }

        let groupId = "grp-\(UUID().uuidString.prefix(8).lowercased())"
        next.mergedGroups.append(PhysicalMergedGroup(
            groupId: groupId,
            endpointKeys: endpointKeys,
            // Reconfirming identity must not be interpreted by the peer as
            // a new OS activation request, even if both inputs are visible.
            activePortId: previous == nil ? activePortId : nil,
            ports: ports,
            sharedName: previous?.sharedName,
            sharedNameUpdatedAtMs: previous?.sharedNameUpdatedAtMs ?? 0
        ))
        return bumpRevision(next, localHostId: localHostId, nowMs: nowMs)
    }

    static func separateSuspectGroup(
        suspectGroupId: UInt32,
        in config: PhysicalTopologyConfig,
        resolved: ResolvedPhysicalTopology,
        localHostId: String,
        nowMs: Int64
    ) -> PhysicalTopologyConfig? {
        guard suspectGroupId > 0 else { return nil }
        let pair = resolved.monitors.filter { $0.suspectGroup == suspectGroupId && !$0.merged && !$0.builtin }
        let endpointKeys: [String]
        if suspectGroupId & 0x4000_0000 != 0 {
            guard let group = pendingSplit(id: suspectGroupId, members: pair, config: config, resolved: resolved)
            else { return nil }
            endpointKeys = group.endpointKeys
        } else {
            guard pair.count == 2 else { return nil }
            endpointKeys = Array(Set(pair[0].endpointKeys + pair[1].endpointKeys))
                .sorted(by: PhysicalTopologyConfig.asciiLessThan)
        }
        guard endpointKeys.count >= 2 else { return nil }

        var next = config
        next.discardPendingSplits(touching: Set(endpointKeys))
        var pairs = next.splitPairs
        for i in 0..<endpointKeys.count {
            for j in (i + 1)..<endpointKeys.count {
                pairs.append(PhysicalTopologyConfig.canonicalSplitPairKey(endpointKeys[i], endpointKeys[j]))
            }
        }
        next.splitPairs = PhysicalTopologyConfig.canonicalizeSplitPairs(pairs)
        return bumpRevision(next, localHostId: localHostId, nowMs: nowMs)
    }

    static func splitGroup(
        monitorKey: String,
        in config: PhysicalTopologyConfig,
        resolved: ResolvedPhysicalTopology,
        localHostId: String,
        nowMs: Int64
    ) -> PhysicalTopologyConfig? {
        guard let mon = resolved.monitors.first(where: { $0.stableKey == monitorKey }),
              mon.merged,
              mon.endpointKeys.count >= 2 else {
            return nil
        }

        var next = config
        let epSet = Set(mon.endpointKeys)
        next.discardPendingSplits(touching: epSet)
        if !mon.isHardMatch, !mon.builtin, let index = config.sharedGroupIndex(for: mon) {
            var history = config.mergedGroups[index]
            history.activePortId = nil
            history.ports = history.endpointKeys.compactMap { key in
                let matches = mon.ports.filter { $0.detected && $0.endpointKey == key }
                guard matches.count == 1, let p = matches.first else { return nil }
                return PhysicalPortEntry(portId: p.portId, kind: p.kind, label: p.label,
                                         hostId: p.hostId, endpointKey: key, confirmed: p.confirmed, detected: true)
            }
            if history.canRestoreSplit {
                // Retain port edits for each endpoint independently. History
                // cannot activate an input or claim another host's display.
                next.standaloneOverrides.removeAll { epSet.contains($0.endpointKey) }
                for (key, port) in zip(history.endpointKeys, history.ports) {
                    next.standaloneOverrides.append(PhysicalStandaloneOverride(endpointKey: key, ports: [port]))
                }
                next.pendingSplitGroups.append(history)
                next.pendingSplitGroups = Array(next.pendingSplitGroups.suffix(PhysicalTopologyConfig.maxPendingSplits))
            }
        }
        next.mergedGroups.removeAll { group in
            group.groupId == mon.groupId || group.endpointKeys.contains(where: { epSet.contains($0) })
        }

        var pairKeys = Set<String>()
        for i in 0..<mon.endpointKeys.count {
            for j in (i + 1)..<mon.endpointKeys.count {
                pairKeys.insert(PhysicalTopologyConfig.canonicalSplitPairKey(mon.endpointKeys[i], mon.endpointKeys[j]))
            }
        }
        if mon.isHardMatch {
            var pairs = next.splitPairs
            pairs.append(contentsOf: pairKeys)
            next.splitPairs = PhysicalTopologyConfig.canonicalizeSplitPairs(pairs)
        } else {
            next.splitPairs.removeAll { pairKeys.contains($0) }
        }
        return bumpRevision(next, localHostId: localHostId, nowMs: nowMs)
    }

    static func newlyMergedGroupId(
        before previous: PhysicalTopologyConfig,
        after updated: PhysicalTopologyConfig
    ) -> String? {
        let prevIds = Set(previous.mergedGroups.map(\.groupId))
        return updated.mergedGroups.first(where: { !prevIds.contains($0.groupId) })?.groupId
            ?? updated.mergedGroups.last?.groupId
    }

    static func resolveUndoMergeGroupId(
        lastMergedGroupId: String?,
        in resolved: ResolvedPhysicalTopology
    ) -> String? {
        guard let lastId = lastMergedGroupId, !lastId.isEmpty else { return nil }
        return resolved.monitors.contains(where: { $0.merged && $0.groupId == lastId }) ? lastId : nil
    }

    static func resolveUndoMergeMonitorId(
        lastMergedGroupId: String?,
        in resolved: ResolvedPhysicalTopology,
        monitorIdForStableKey: (String) -> UInt32
    ) -> UInt32 {
        guard let lastId = lastMergedGroupId, !lastId.isEmpty,
              let mon = resolved.monitors.first(where: { $0.merged && $0.groupId == lastId }) else {
            return 0
        }
        return monitorIdForStableKey(mon.stableKey)
    }

    static func wirePort(
        monitorKey: String,
        portId: String,
        targetHostUiId: UInt32,
        in config: PhysicalTopologyConfig,
        resolved: ResolvedPhysicalTopology,
        localHostId: String,
        nowMs: Int64
    ) -> PhysicalTopologyConfig? {
        guard let mon = resolved.monitors.first(where: { $0.stableKey == monitorKey }),
              mon.ports.contains(where: { $0.portId == portId }) else {
            return nil
        }

        let newHostId: String?
        let newConfirmed: Bool
        if targetHostUiId == unwireHostValue {
            newHostId = nil
            newConfirmed = false
        } else {
            guard let host = resolved.hosts.first(where: { $0.id == targetHostUiId }) else {
                return nil
            }
            newHostId = host.hostId
            newConfirmed = true
        }

        var next = config
        let ok = mutateMonitorPorts(for: mon, in: &next) { ports, activePortId in
            guard let idx = ports.firstIndex(where: { $0.portId == portId }) else { return false }
            ports[idx].hostId = newHostId
            ports[idx].confirmed = newConfirmed
            if newHostId == nil && activePortId == portId {
                activePortId = nil
            }
            return true
        }
        guard ok else { return nil }
        return bumpRevision(next, localHostId: localHostId, nowMs: nowMs)
    }

    static func activatePort(
        monitorKey: String,
        portId: String,
        in config: PhysicalTopologyConfig,
        resolved: ResolvedPhysicalTopology,
        localHostId: String,
        nowMs: Int64,
        manualAttributionOnly: Bool = false
    ) -> (config: PhysicalTopologyConfig, materializedGroup: PhysicalMergedGroup?, targetStandaloneEndpointKey: String?)? {
        guard let mon = resolved.monitors.first(where: { $0.stableKey == monitorKey }),
              let port = mon.ports.first(where: { $0.portId == portId }),
              port.host >= 0,
              port.hostId != nil,
              let boundEndpointKey = port.endpointKey,
              !boundEndpointKey.isEmpty,
              port.canActivate else {
            return nil
        }

        var next = config
        var resultingGroup: PhysicalMergedGroup?
        var standaloneEp: String?
        let ok = mutateMonitorPorts(for: mon, in: &next) { _, activePortId in
            activePortId = portId
            return true
        }
        guard ok else { return nil }

        if mon.merged {
            resultingGroup = next.mergedGroups.first { group in
                group.groupId == mon.groupId || group.endpointKeys.contains(where: { mon.endpointKeys.contains($0) })
            }
        } else {
            standaloneEp = port.endpointKey ?? mon.endpointKeys.first
        }

        return (
            config: bumpRevision(
                next,
                localHostId: localHostId,
                nowMs: nowMs,
                manualAttributionOnly: manualAttributionOnly
            ),
            materializedGroup: resultingGroup,
            targetStandaloneEndpointKey: standaloneEp
        )
    }

    static func setPortLabel(
        monitorKey: String,
        portId: String,
        label: String,
        in config: PhysicalTopologyConfig,
        resolved: ResolvedPhysicalTopology,
        localHostId: String,
        nowMs: Int64
    ) -> PhysicalTopologyConfig? {
        let trimmed = PhysicalPortEntry.truncate(
            label.trimmingCharacters(in: .whitespacesAndNewlines),
            maxCodePoints: 32
        )
        guard !trimmed.isEmpty,
              let mon = resolved.monitors.first(where: { $0.stableKey == monitorKey }),
              mon.ports.contains(where: { $0.portId == portId }) else {
            return nil
        }

        var next = config
        let ok = mutateMonitorPorts(for: mon, in: &next) { ports, _ in
            guard let idx = ports.firstIndex(where: { $0.portId == portId }) else { return false }
            ports[idx].label = trimmed
            return true
        }
        guard ok else { return nil }
        return bumpRevision(next, localHostId: localHostId, nowMs: nowMs)
    }

    static func addManualPort(
        monitorKey: String,
        kindCode: UInt32,
        in config: PhysicalTopologyConfig,
        resolved: ResolvedPhysicalTopology,
        localHostId: String,
        nowMs: Int64
    ) -> PhysicalTopologyConfig? {
        guard let spec = manualPortSpec(for: kindCode),
              let mon = resolved.monitors.first(where: { $0.stableKey == monitorKey }),
              !mon.builtin,
              mon.ports.count < maxPortsPerMonitor else {
            return nil
        }

        var next = config
        let ok = mutateMonitorPorts(for: mon, in: &next) { ports, _ in
            guard ports.count < maxPortsPerMonitor else { return false }
            let portId = "man-\(UUID().uuidString.prefix(8).lowercased())"
            ports.append(PhysicalPortEntry(
                portId: portId,
                kind: spec.kind,
                label: spec.label,
                hostId: nil,
                endpointKey: nil,
                confirmed: false,
                detected: false
            ))
            return true
        }
        guard ok else { return nil }
        return bumpRevision(next, localHostId: localHostId, nowMs: nowMs)
    }

    static func removeManualPort(
        monitorKey: String,
        portId: String,
        in config: PhysicalTopologyConfig,
        resolved: ResolvedPhysicalTopology,
        localHostId: String,
        nowMs: Int64
    ) -> PhysicalTopologyConfig? {
        guard let mon = resolved.monitors.first(where: { $0.stableKey == monitorKey }),
              let target = mon.ports.first(where: { $0.portId == portId }),
              !target.detected else {
            return nil
        }

        var next = config
        let ok = mutateMonitorPorts(for: mon, in: &next) { ports, activePortId in
            guard let idx = ports.firstIndex(where: { $0.portId == portId }),
                  !ports[idx].detected else { return false }
            ports.remove(at: idx)
            if activePortId == portId {
                activePortId = nil
            }
            return true
        }
        guard ok else { return nil }
        return bumpRevision(next, localHostId: localHostId, nowMs: nowMs)
    }

    // MARK: - Active-Port OS Soft-Disconnect Closed Loop Helpers

    /// 找出在 `oldConfig` → `newConfig` 变更中，`activePortId` 发生变化的已合并物理屏组。
    static func changedActivePortGroups(
        from oldConfig: PhysicalTopologyConfig,
        to newConfig: PhysicalTopologyConfig
    ) -> [PhysicalMergedGroup] {
        var oldActiveByGroupId: [String: String?] = [:]
        var oldActiveByEndpointSet: [Set<String>: String?] = [:]
        for g in oldConfig.mergedGroups {
            oldActiveByGroupId[g.groupId] = g.activePortId
            oldActiveByEndpointSet[Set(g.endpointKeys)] = g.activePortId
        }

        var changed: [PhysicalMergedGroup] = []
        for g in newConfig.mergedGroups {
            guard let newActive = g.activePortId, !newActive.isEmpty else { continue }
            let prev: String?
            if let byId = oldActiveByGroupId[g.groupId] {
                prev = byId
            } else if let bySet = oldActiveByEndpointSet[Set(g.endpointKeys)] {
                prev = bySet
            } else {
                prev = nil
            }
            if prev != newActive {
                changed.append(g)
            }
        }
        return changed
    }

    /// 针对 `activePortId` 变化的合并组（或单屏唤醒目标），计算本机需要执行的 OS 软重连 / 软断开动作（enable 在前，disable 在后）。
    static func computeActivePortOsActions(
        changedMergedGroups: [PhysicalMergedGroup],
        targetStandaloneEndpointKey: String? = nil,
        localHostId: String,
        localDisplays: [SystemDisplayInfo],
        isTrackedDisabled: (CGDirectDisplayID) -> Bool
    ) -> [PhysicalPortOsAction] {
        let displayByKey = Dictionary(
            localDisplays.map { ($0.stableSettingsKey, $0) },
            uniquingKeysWith: { first, _ in first }
        )
        let displayByLowerKey = Dictionary(
            localDisplays.map { ($0.stableSettingsKey.lowercased(), $0) },
            uniquingKeysWith: { first, _ in first }
        )
        func findLocalDisplay(_ key: String) -> SystemDisplayInfo? {
            displayByKey[key] ?? displayByLowerKey[key.lowercased()]
        }

        var enables: [PhysicalPortOsAction] = []
        var disables: [PhysicalPortOsAction] = []
        var seenEnableIds = Set<CGDirectDisplayID>()
        var seenDisableIds = Set<CGDirectDisplayID>()

        for group in changedMergedGroups {
            guard let activePortId = group.activePortId,
                  let activePort = group.ports.first(where: { $0.portId == activePortId }),
                  activePort.hostId != nil else {
                continue
            }

            // Collect all local endpointKeys associated with this merged physical monitor
            var localEndpoints = Set<String>()
            for ep in group.endpointKeys {
                if let parsed = PhysicalTopologyConfig.parseEndpointKey(ep), parsed.hostId == localHostId {
                    localEndpoints.insert(ep)
                }
            }
            for port in group.ports {
                if let ep = port.endpointKey,
                   let parsed = PhysicalTopologyConfig.parseEndpointKey(ep),
                   parsed.hostId == localHostId {
                    localEndpoints.insert(ep)
                }
            }

            for ep in localEndpoints.sorted(by: PhysicalTopologyConfig.asciiLessThan) {
                guard let parsed = PhysicalTopologyConfig.parseEndpointKey(ep),
                      let disp = findLocalDisplay(parsed.displayKey) else {
                    continue
                }
                let isTargetPort = (activePort.endpointKey == ep)
                    || (activePort.endpointKey == nil && activePort.hostId == localHostId && localEndpoints.count == 1)

                if isTargetPort {
                    if !disp.isActive || isTrackedDisabled(disp.id) {
                        if seenEnableIds.insert(disp.id).inserted {
                            enables.append(.enable(displayId: disp.id, displayKey: parsed.displayKey))
                        }
                    }
                } else {
                    if disp.isActive && !isTrackedDisabled(disp.id) {
                        if seenDisableIds.insert(disp.id).inserted {
                            disables.append(.disable(displayId: disp.id, displayKey: parsed.displayKey))
                        }
                    }
                }
            }
        }

        // Single-display wake-up from topology tab when user clicks activate on a soft-disconnected local display
        if let standaloneEp = targetStandaloneEndpointKey,
           let parsed = PhysicalTopologyConfig.parseEndpointKey(standaloneEp),
           parsed.hostId == localHostId,
           let disp = findLocalDisplay(parsed.displayKey),
           (!disp.isActive || isTrackedDisabled(disp.id)),
           seenEnableIds.insert(disp.id).inserted {
            enables.append(.enable(displayId: disp.id, displayKey: parsed.displayKey))
        }

        // Always enable before disable so active display count rises before checking anti-headless guard
        return enables + disables
    }

    /// 当用户手动在本机开关某台显示器电源（软重连 / 软断开）时，同步更新包含该端点的合并物理屏 `activePortId` 并递增 revision。
    static func syncManualDisplayToggle(
        localHostId: String,
        displayKey: String,
        enabled: Bool,
        in config: PhysicalTopologyConfig,
        localTopology: PeerHostTopology?,
        peerTopology: PeerHostTopology?,
        nowMs: Int64
    ) -> (config: PhysicalTopologyConfig, changedGroups: [PhysicalMergedGroup])? {
        guard !localHostId.isEmpty, !displayKey.isEmpty, !config.mergedGroups.isEmpty else {
            return nil
        }
        let localEp = PhysicalTopologyConfig.endpointKey(hostId: localHostId, displayKey: displayKey)

        func endpointMatches(_ a: String, _ b: String) -> Bool {
            a == b || a.caseInsensitiveCompare(b) == .orderedSame
        }

        func isEndpointActive(_ epKey: String) -> Bool {
            guard let parsed = PhysicalTopologyConfig.parseEndpointKey(epKey) else { return false }
            let topologies: [PeerHostTopology] = [localTopology, peerTopology].compactMap { $0 }
            for topo in topologies where topo.hostId == parsed.hostId {
                if let exact = topo.displays.first(where: { $0.displayKey == parsed.displayKey }) {
                    return exact.isActive
                }
                if let ci = topo.displays.first(where: { $0.displayKey.caseInsensitiveCompare(parsed.displayKey) == .orderedSame }) {
                    return ci.isActive
                }
            }
            return false
        }

        var next = config
        var changed: [PhysicalMergedGroup] = []

        for idx in 0..<next.mergedGroups.count {
            let group = next.mergedGroups[idx]
            let inEndpointKeys = group.endpointKeys.contains(where: { endpointMatches($0, localEp) })
            let inPorts = group.ports.contains(where: { port in
                port.endpointKey.map { endpointMatches($0, localEp) } ?? false
            })
            guard inEndpointKeys || inPorts else { continue }

            let localPort: PhysicalPortEntry? = {
                if let exact = group.ports.first(where: { $0.endpointKey == localEp }) {
                    return exact
                }
                if let ci = group.ports.first(where: { port in
                    port.endpointKey.map { endpointMatches($0, localEp) } ?? false
                }) {
                    return ci
                }
                let byHost = group.ports.filter { $0.hostId == localHostId }
                return byHost.count == 1 ? byHost[0] : nil
            }()
            guard let localPort else { continue }

            let currentActive = PhysicalPortEntry.normalizeOptionalString(group.activePortId)
            if enabled {
                let newActive = localPort.portId
                if currentActive != newActive {
                    next.mergedGroups[idx].activePortId = newActive
                    changed.append(next.mergedGroups[idx])
                }
            } else {
                guard currentActive == localPort.portId || currentActive == nil else { continue }
                let activeAlternatives = group.ports.filter { port in
                    guard port.portId != localPort.portId,
                          let epKey = port.endpointKey, !epKey.isEmpty,
                          !endpointMatches(epKey, localEp) else {
                        return false
                    }
                    return isEndpointActive(epKey)
                }
                let newActive: String?
                if activeAlternatives.count == 1 {
                    newActive = activeAlternatives[0].portId
                } else if currentActive == localPort.portId {
                    newActive = nil
                } else {
                    newActive = nil
                }
                if currentActive != newActive {
                    next.mergedGroups[idx].activePortId = newActive
                    changed.append(next.mergedGroups[idx])
                }
            }
        }

        guard !changed.isEmpty else { return nil }
        let bumped = bumpRevision(next, localHostId: localHostId, nowMs: nowMs)
        return (config: bumped, changedGroups: changed)
    }

    // MARK: - Internal Helpers

    private static func bumpRevision(
        _ config: PhysicalTopologyConfig,
        localHostId: String,
        nowMs: Int64,
        manualAttributionOnly: Bool = false
    ) -> PhysicalTopologyConfig {
        var copy = config
        copy.revision = config.revision &+ 1
        copy.updatedAtMs = max(nowMs, config.updatedAtMs + 1)
        copy.originHostId = localHostId
        copy.manualAttributionOnly = manualAttributionOnly
        return copy
    }

    /// 将当前解析后的显示器条目（包含隐式硬匹配合并组或单屏默认端口）物化进 `config` 并执行端口变更闭包。
    private static func mutateMonitorPorts(
        for mon: ResolvedPhysicalMonitor,
        in config: inout PhysicalTopologyConfig,
        body: (inout [PhysicalPortEntry], inout String?) -> Bool
    ) -> Bool {
        if mon.merged {
            let groupIdx: Int
            if let existing = config.mergedGroups.firstIndex(where: {
                $0.groupId == mon.groupId || $0.endpointKeys.contains(where: { mon.endpointKeys.contains($0) })
            }) {
                groupIdx = existing
                // Ensure all currently resolved ports are materialized so portId edits always find them
                var mergedPorts = config.mergedGroups[groupIdx].ports
                let existingIds = Set(mergedPorts.map(\.portId))
                for p in mon.ports where !existingIds.contains(p.portId) {
                    mergedPorts.append(PhysicalPortEntry(
                        portId: p.portId,
                        kind: p.kind,
                        label: p.label,
                        hostId: p.hostId,
                        endpointKey: p.endpointKey,
                        confirmed: p.confirmed,
                        detected: p.detected
                    ))
                }
                config.mergedGroups[groupIdx].ports = Array(mergedPorts.prefix(maxPortsPerMonitor))
            } else {
                let materializedPorts = mon.ports.map { p in
                    PhysicalPortEntry(
                        portId: p.portId,
                        kind: p.kind,
                        label: p.label,
                        hostId: p.hostId,
                        endpointKey: p.endpointKey,
                        confirmed: p.confirmed,
                        detected: p.detected
                    )
                }
                let activePorts = mon.ports.filter(\.active)
                let activeId: String? = (activePorts.count == 1) ? activePorts[0].portId : nil
                let newGroup = PhysicalMergedGroup(
                    groupId: mon.groupId ?? "grp-\(UUID().uuidString.prefix(8).lowercased())",
                    endpointKeys: mon.endpointKeys,
                    activePortId: activeId,
                    ports: materializedPorts
                )
                config.mergedGroups.append(newGroup)
                groupIdx = config.mergedGroups.count - 1
            }
            var ports = config.mergedGroups[groupIdx].ports
            var activePortId = config.mergedGroups[groupIdx].activePortId
            guard body(&ports, &activePortId) else { return false }
            config.mergedGroups[groupIdx].ports = Array(ports.prefix(maxPortsPerMonitor))
            config.mergedGroups[groupIdx].activePortId = activePortId
            return true
        } else {
            guard let epKey = mon.endpointKeys.first else { return false }
            let overrideIdx: Int
            if let existing = config.standaloneOverrides.firstIndex(where: { $0.endpointKey == epKey }) {
                overrideIdx = existing
                var existingPorts = config.standaloneOverrides[overrideIdx].ports
                let existingIds = Set(existingPorts.map(\.portId))
                for p in mon.ports where !existingIds.contains(p.portId) {
                    existingPorts.append(PhysicalPortEntry(
                        portId: p.portId,
                        kind: p.kind,
                        label: p.label,
                        hostId: p.hostId,
                        endpointKey: p.endpointKey,
                        confirmed: p.confirmed,
                        detected: p.detected
                    ))
                }
                config.standaloneOverrides[overrideIdx].ports = Array(existingPorts.prefix(maxPortsPerMonitor))
            } else {
                let materializedPorts = mon.ports.map { p in
                    PhysicalPortEntry(
                        portId: p.portId,
                        kind: p.kind,
                        label: p.label,
                        hostId: p.hostId,
                        endpointKey: p.endpointKey,
                        confirmed: p.confirmed,
                        detected: p.detected
                    )
                }
                let activePorts = mon.ports.filter(\.active)
                let activeId: String? = (activePorts.count == 1) ? activePorts[0].portId : nil
                config.standaloneOverrides.append(PhysicalStandaloneOverride(
                    endpointKey: epKey,
                    activePortId: activeId,
                    ports: materializedPorts
                ))
                overrideIdx = config.standaloneOverrides.count - 1
            }
            var ports = config.standaloneOverrides[overrideIdx].ports
            var activePortId = config.standaloneOverrides[overrideIdx].activePortId
            guard body(&ports, &activePortId) else { return false }
            config.standaloneOverrides[overrideIdx].ports = Array(ports.prefix(maxPortsPerMonitor))
            config.standaloneOverrides[overrideIdx].activePortId = activePortId
            // A label edit survives even if the input later disappears.
            // Rewiring or removing the input invalidates its previous pairing.
            for i in config.pendingSplitGroups.indices.reversed() {
                guard let j = config.pendingSplitGroups[i].ports.firstIndex(where: { $0.endpointKey == epKey })
                else { continue }
                let saved = config.pendingSplitGroups[i].ports[j]
                if let port = ports.first(where: { $0.endpointKey == epKey && $0.portId == saved.portId }),
                   port.detected, port.hostId == saved.hostId {
                    config.pendingSplitGroups[i].ports[j] = port
                } else {
                    config.pendingSplitGroups.remove(at: i)
                }
            }
            return true
        }
    }

    // MARK: - Signal Switch Guard, DDC Relay Gating, OS Soft-Disconnect & Brightness Routing Helpers (Pure Core)

    /// 信号源切换永不因单屏防全黑保护返回 `.protected` 或构造回滚配置：
    /// 当切源导致本机最后 1 块活跃物理屏需断开时，由底层静默跳过 0-屏 OS API，activePortId 与音频归属照常转移。
    static func evaluateActivationOutcome(
        hardwareSwitched: Bool,
        blockedByAntiHeadless: Bool,
        isLocalInitiated: Bool
    ) -> PhysicalTopologyActivateOutcome {
        _ = hardwareSwitched
        _ = blockedByAntiHeadless
        _ = isLocalInitiated
        return .applied
    }

    /// 绝对红线：OS 软断开（`disable`）仅在安全且满足硬件切源条件时才允许触发。
    /// - `manualMarkOnly == true`（`value == 2` / `manualAttributionOnly == true` 纯手动归属校正）：永远返回 `false`；
    /// - `isLocalInitiated == true`：仅当 `hardwareSwitched == true` 才返回 `true`（仍遵守 0-屏静默跳过）；
    /// - `isLocalInitiated == false`（收到远端 `0x11` 调和）：仅当 `hardwareSwitchKind == .smart` 才返回 `true`！
    ///   对于 `.ddc` / `.peerDdc` / `.none` 一律返回 `false`（普通 DDC 屏在 `0x11` 中绝不能抢先软断开，必须保持活跃以接收紧随其后的 `0x12 DdcRelayRequest`，待 I2C 写入完成并回发 `0x13(ok: true)` 后再软断开）。
    static func shouldAllowOsSoftDisconnect(
        hardwareSwitched: Bool,
        isLocalInitiated: Bool,
        hardwareSwitchKind: HardwareSwitchKind,
        manualMarkOnly: Bool = false
    ) -> Bool {
        if manualMarkOnly {
            return false
        }
        if isLocalInitiated {
            return hardwareSwitched
        }
        return hardwareSwitchKind == .smart
    }

    /// 发送 `0x12 DdcRelayRequest` 前的严格双向能力门控：
    /// 必须对端在线、双方端点均非智能显示器（`!isSmartMonitor`）且对端明确声明 `supportsDdcInput == true`。
    static func canSendDdcRelayRequest(
        localIsSmartMonitor: Bool,
        peerDisplay: PeerDisplayDescriptor?,
        peerOnline: Bool
    ) -> Bool {
        guard peerOnline, !localIsSmartMonitor, let peerDisplay else {
            return false
        }
        return !peerDisplay.isSmartMonitor && peerDisplay.supportsDdcInput
    }

    /// 屏幕电源按钮（`Op::Power(_, false)`）关闭保护判定：
    /// - 多块活跃物理屏时始终允许关闭；
    /// - 仅剩最后 1 块活跃物理屏时：单机离线（`!peerConnected`）保留防误触保护返回 `false`；互联在线且存在跨机屏/切源能力时不拦截。
    static func canDisableSystemDisplayForPowerControl(
        displayId: CGDirectDisplayID,
        among displays: [SystemDisplayInfo],
        peerConnected: Bool,
        hasCrossHostDisplayOrSwitch: Bool = true
    ) -> Bool {
        if DisplayPowerPolicy.canDisable(displayId: displayId, among: displays) {
            return true
        }
        guard displays.contains(where: { $0.id == displayId && $0.isActive }) else {
            return false
        }
        return peerConnected && hasCrossHostDisplayOrSwitch
    }

    /// 亮度键 `.cursor` 模式纯路由决策（严格跟指针，绝不跨屏回退到其他在线显示器）。
    enum CursorBrightnessRouteDecision: Equatable, Sendable {
        case passThrough
        case remoteKvmForward
        case localSmart(UUID, displayId: CGDirectDisplayID)
        case localExternal(displayId: CGDirectDisplayID)
        case peerSmartRelay(groupId: String, peerDisplayKey: String, localDisplayId: CGDirectDisplayID, monitorName: String)
    }

    /// 根据当前 KVM 远程焦点状态、光标所在屏幕、本机控制器与物理拓扑归属，做出确定性亮度键路由决策。
    /// - 跨机焦点（`isPooledRemoteFocus && peerConnected`）-> `.remoteKvmForward`（发 `0x16` 给对端）；
    /// - 光标取不到或落在不可控屏 -> `.passThrough`（绝不回退到旁边另一块屏！）；
    /// - 合并屏 `activeOnLocal == false` -> `.passThrough`（绝不误调归属对端的屏）；
    /// - 合并屏 `activeOnLocal == true` 且本机无已配对在线智能屏控制器、但对端声明了该智能屏 -> `.peerSmartRelay`（发 `0x16(relayExecutionOnly: true)` 借道调背光，本机收 `0x17` 弹 HUD）。
    static func routeCursorBrightnessKey(
        isPooledRemoteFocus: Bool,
        peerConnected: Bool,
        cursorDisplayId: CGDirectDisplayID?,
        displays: [SystemDisplayInfo],
        localHostId: String,
        smartBindings: [DisplayCursorResolver.MonitorBinding],
        controllableExternalDisplayIds: Set<CGDirectDisplayID>,
        shouldPassThroughBuiltinOrAppleNative: Bool,
        resolvedTopology: ResolvedPhysicalTopology?,
        peerTopology: PeerHostTopology?
    ) -> CursorBrightnessRouteDecision {
        if isPooledRemoteFocus && peerConnected {
            return .remoteKvmForward
        }
        guard let displayId = cursorDisplayId else {
            return .passThrough
        }
        if shouldPassThroughBuiltinOrAppleNative {
            return .passThrough
        }
        let cursorDisplay = displays.first(where: { $0.id == displayId })

        let matchedTopoMon: ResolvedPhysicalMonitor? = {
            guard let cursorDisplay, let resolvedTopology else { return nil }
            let key = cursorDisplay.stableSettingsKey
            return resolvedTopology.monitors.first { mon in
                if let localKey = mon.localDisplayKey,
                   localKey.caseInsensitiveCompare(key) == .orderedSame {
                    return true
                }
                let expectedEp = PhysicalTopologyConfig.endpointKey(hostId: localHostId, displayKey: key)
                return mon.endpointKeys.contains { $0.caseInsensitiveCompare(expectedEp) == .orderedSame }
            }
        }()

        if let mon = matchedTopoMon, mon.merged && !mon.activeOnLocal {
            return .passThrough
        }

        switch DisplayCursorResolver.classifyScreen(
            atDisplayId: displayId,
            displays: displays,
            monitors: smartBindings
        ) {
        case .builtin:
            return .passThrough
        case .smartMonitor(let id):
            if smartBindings.contains(where: { $0.monitorId == id && $0.isOnline }) {
                return .localSmart(id, displayId: displayId)
            }
        case .ordinaryExternal, .offlineOrUnboundSmartMonitor, .unknown:
            break
        }

        // 若本机无已配对在线智能屏控制器，但该合并屏归属本机且对端已配对在线该智能屏 -> 借道对端 BLE/ADB 执行背光写入
        if peerConnected,
           let mon = matchedTopoMon,
           mon.merged && mon.activeOnLocal,
           let peerTopo = peerTopology {
            let peerClaimedIds = Set((peerTopo.smartPortClaims ?? []).compactMap { Config.normalizeDeviceId($0.smartMonitorId) })
            let peerEndpointKeys = mon.endpointKeys.compactMap { PhysicalTopologyConfig.parseEndpointKey($0) }
                .filter { $0.hostId != localHostId }
            if let peerEp = peerEndpointKeys.first,
               let peerDesc = peerTopo.displays.first(where: {
                   $0.displayKey.caseInsensitiveCompare(peerEp.displayKey) == .orderedSame
               }) {
                let peerSmartId = Config.normalizeDeviceId(peerDesc.smartMonitorId)
                let peerHasSmart = (peerSmartId != nil && (peerClaimedIds.contains(peerSmartId!) || mon.hardwareSwitchKind == .smart))
                if peerHasSmart {
                    return .peerSmartRelay(
                        groupId: mon.groupId ?? mon.stableKey,
                        peerDisplayKey: peerDesc.displayKey,
                        localDisplayId: displayId,
                        monitorName: mon.name
                    )
                }
            }
        }

        if controllableExternalDisplayIds.contains(displayId) {
            return .localExternal(displayId: displayId)
        }
        return .passThrough
    }

    /// 若新 `activePortId` 提交后 DDC 中继 `0x13` 返回失败或 3.0s 超时，构造以递增 revision 回滚到 `previous` 内容的新配置，
    /// 保证 LWW 严格胜出已发出的失败 revision 且 `lastReconciledTopologyRevision` 推进后不产生 `0x11` 乒乓循环。
    static func rollbackFailedActivation(
        previous: PhysicalTopologyConfig,
        failed: PhysicalTopologyConfig,
        localHostId: String,
        nowMs: Int64
    ) -> PhysicalTopologyConfig {
        let baseRev = max(previous.revision, failed.revision)
        let baseTs = max(previous.updatedAtMs, failed.updatedAtMs)
        return PhysicalTopologyConfig(
            revision: baseRev &+ 1,
            updatedAtMs: max(nowMs, baseTs + 1),
            originHostId: localHostId,
            mergedGroups: previous.mergedGroups,
            standaloneOverrides: previous.standaloneOverrides,
            splitPairs: previous.splitPairs,
            manualAttributionOnly: false
        )
    }
}

// MARK: - Hardware Input Source Mapper for Physical Topology Ports (Pure Core)

enum PhysicalTopologyHardwareSwitchMapper {
    /// 将物理拓扑端口（`kind` + `label`）映射为智能显示器 `InputSource`（Tier 1 BLE/ADB）。
    static func resolveSmartInputSource(
        portKind: String,
        label: String,
        supportedSourceIds: Set<Int>? = nil,
        localPortSourceId: Int? = nil,
        peerPortSourceIds: [Int] = [],
        targetIsLocal: Bool = false
    ) -> InputSource? {
        let normalizedKind = PhysicalPortEntry.normalizeKind(portKind)
        let trimmedLabel = label.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        let compactLabel = trimmedLabel
            .replacingOccurrences(of: " ", with: "")
            .replacingOccurrences(of: "-", with: "")
            .replacingOccurrences(of: "_", with: "")

        func isSupported(_ source: InputSource) -> Bool {
            guard let supportedSourceIds, !supportedSourceIds.isEmpty else {
                return true
            }
            return supportedSourceIds.contains(source.sourceId)
        }

        // 1. Explicit numbered / typed label takes top priority
        if compactLabel.contains("hdmi2") || (normalizedKind == "hdmi" && trimmedLabel.contains("2")) {
            return isSupported(.hdmi2) ? .hdmi2 : nil
        }
        if compactLabel.contains("hdmi1") || (normalizedKind == "hdmi" && trimmedLabel.contains("1")) {
            return isSupported(.hdmi1) ? .hdmi1 : nil
        }
        if compactLabel.contains("usbc") || compactLabel.contains("typec") || normalizedKind == "usbc" {
            if isSupported(.usbc) { return .usbc }
            return nil
        }
        if compactLabel.contains("dp") || compactLabel.contains("displayport") || normalizedKind == "dp" {
            return isSupported(.dp) ? .dp : nil
        }

        // 2. Generic HDMI label without explicit 1/2: leverage learned host port hints before defaulting to HDMI 1
        if compactLabel.contains("hdmi") || normalizedKind == "hdmi" {
            if targetIsLocal,
               let localId = localPortSourceId,
               let localSrc = InputSource.from(sourceId: localId),
               (localSrc == .hdmi1 || localSrc == .hdmi2),
               isSupported(localSrc) {
                return localSrc
            }
            if !targetIsLocal {
                if let peerHdmi = peerPortSourceIds
                    .compactMap({ InputSource.from(sourceId: $0) })
                    .first(where: { ($0 == .hdmi1 || $0 == .hdmi2) && isSupported($0) }) {
                    return peerHdmi
                }
                if localPortSourceId == InputSource.hdmi1.sourceId && isSupported(.hdmi2) {
                    return .hdmi2
                }
                if localPortSourceId == InputSource.hdmi2.sourceId && isSupported(.hdmi1) {
                    return .hdmi1
                }
            }
            if isSupported(.hdmi1) { return .hdmi1 }
            if isSupported(.hdmi2) { return .hdmi2 }
        }
        return nil
    }

    /// 将物理拓扑端口（`kind` + `label`）映射为 DDC/CI `DdcInputPortSpec`（Tier 2 VCP 0x60 / 自定义选项）。
    static func resolveDdcInputSpec(
        portKind: String,
        label: String,
        availableOptions: [DdcInputSourceOption] = [],
        targetIsLocal: Bool = false,
        anchoredLocalCode: UInt16? = nil,
        peerAnchoredCode: UInt16? = nil
    ) -> DdcInputPortSpec? {
        let normalizedKind = PhysicalPortEntry.normalizeKind(portKind)
        let trimmedLabel = label.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        let compactLabel = trimmedLabel
            .replacingOccurrences(of: " ", with: "")
            .replacingOccurrences(of: "-", with: "")
            .replacingOccurrences(of: "_", with: "")

        func compact(_ text: String) -> String {
            text.trimmingCharacters(in: .whitespacesAndNewlines)
                .lowercased()
                .replacingOccurrences(of: " ", with: "")
                .replacingOccurrences(of: "-", with: "")
                .replacingOccurrences(of: "_", with: "")
        }

        func optionMatchesKind(_ opt: DdcInputSourceOption, kind: String) -> Bool {
            let optCompact = compact(opt.label)
            switch kind {
            case "hdmi":
                return optCompact.contains("hdmi")
                    || (opt.spec.isStandardInputVcp && (opt.code == 0x11 || opt.code == 0x12 || opt.code == 0x13))
            case "dp":
                return optCompact.contains("dp") || optCompact.contains("displayport")
                    || (opt.spec.isStandardInputVcp && (opt.code == 0x0F || opt.code == 0x10))
            case "usbc":
                return optCompact.contains("usbc") || optCompact.contains("typec")
                    || (opt.spec.isStandardInputVcp && (opt.code == 0x1B || opt.code == 0x19 || opt.code == 0x1A || opt.code == 0xD0))
            default:
                return false
            }
        }

        func specMatchesKind(_ code: UInt16, kind: String) -> Bool {
            switch kind {
            case "hdmi": return code == 0x11 || code == 0x12 || code == 0x13
            case "dp": return code == 0x0F || code == 0x10
            case "usbc": return code == 0x1B || code == 0x19 || code == 0x1A || code == 0xD0
            default: return true
            }
        }

        let explicitIndex: Int? = {
            if compactLabel.contains("hdmi2") || compactLabel.contains("dp2") || compactLabel.contains("usbc2") {
                return 2
            }
            if compactLabel.contains("hdmi1") || compactLabel.contains("dp1") || compactLabel.contains("usbc1") {
                return 1
            }
            if compactLabel.contains("hdmi3") { return 3 }
            return nil
        }()

        // 1. Exact label match in available DDC options (respects custom / 16-bit / LG 0xF4 ports)
        if !compactLabel.isEmpty,
           let exact = availableOptions.first(where: { compact($0.label) == compactLabel }) {
            return exact.spec
        }

        // 2. Anchor code priority when no explicit conflicting index is requested
        if explicitIndex == nil {
            if targetIsLocal, let anchored = anchoredLocalCode, anchored != 0 {
                if let opt = availableOptions.first(where: { $0.code == anchored }) {
                    if normalizedKind == "other" || optionMatchesKind(opt, kind: normalizedKind) {
                        return opt.spec
                    }
                } else if normalizedKind == "other" || specMatchesKind(anchored, kind: normalizedKind) {
                    return DdcInputPortSpec(value: anchored)
                }
            }
            if !targetIsLocal, let peerCode = peerAnchoredCode, peerCode != 0 {
                if let opt = availableOptions.first(where: { $0.code == peerCode }) {
                    if normalizedKind == "other" || optionMatchesKind(opt, kind: normalizedKind) {
                        return opt.spec
                    }
                } else if normalizedKind == "other" || specMatchesKind(peerCode, kind: normalizedKind) {
                    return DdcInputPortSpec(value: peerCode)
                }
            }
        }

        // 3. Kind + optional explicit index match in available DDC options
        let preferredCodes: [UInt16] = {
            switch normalizedKind {
            case "hdmi":
                switch explicitIndex {
                case 2: return [0x12]
                case 3: return [0x13]
                case 1: return [0x11]
                default:
                    if !targetIsLocal && anchoredLocalCode == 0x11 {
                        return [0x12, 0x11]
                    }
                    return [0x11, 0x12]
                }
            case "dp":
                switch explicitIndex {
                case 2: return [0x10]
                case 1: return [0x0F]
                default:
                    if !targetIsLocal && anchoredLocalCode == 0x0F {
                        return [0x10, 0x0F]
                    }
                    return [0x0F, 0x10]
                }
            case "usbc":
                return [0x1B, 0x19, 0x1A, 0xD0]
            default:
                return []
            }
        }()

        for code in preferredCodes {
            if let opt = availableOptions.first(where: { $0.spec.isStandardInputVcp && $0.code == code }) {
                return opt.spec
            }
        }

        let kindMatchedOptions = availableOptions.filter { optionMatchesKind($0, kind: normalizedKind) }
        if let idx = explicitIndex, idx >= 1, idx <= kindMatchedOptions.count {
            return kindMatchedOptions[idx - 1].spec
        }
        if !targetIsLocal, let nonAnchored = kindMatchedOptions.first(where: { !$0.isAnchoredLocal }) {
            return nonAnchored.spec
        }
        if targetIsLocal, let anchoredOpt = kindMatchedOptions.first(where: { $0.isAnchoredLocal }) {
            return anchoredOpt.spec
        }
        if let firstKind = kindMatchedOptions.first {
            return firstKind.spec
        }

        // 4. Standard MCCS VCP 0x60 fallback
        if let fallbackCode = preferredCodes.first {
            return DdcInputPortSpec(value: fallbackCode)
        }
        return nil
    }
}
