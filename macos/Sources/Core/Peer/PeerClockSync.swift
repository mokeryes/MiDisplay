import Darwin
import Foundation

// MARK: - PeerClockSync 微秒级单调硬件时钟与 16 样本最低 RTT 乒乓校准器（SYMMETRIC_KVM_SPEC §2, §7.1.1）

/// 微秒级 16 样本最低 RTT 乒乓时钟同步器。
///
/// - 独立于系统日历时间跳变（基于 `mach_continuous_time()` 与缓存的 `mach_timebase_info_data_t`）；
/// - 128 位整数换算（`multipliedFullWidth` / `dividingFullWidth`），长期运行绝不发生 64 位乘法溢出；
/// - 异构配对（`macos` ↔ `windows`）固定以 `macos` 为统一时间轴基准；
/// - 同构配对（`macos` ↔ `macos` 或 `windows` ↔ `windows`）以归一化小写 `hostId` 字典序较小端为基准。
public struct PeerClockSync: Sendable, Equatable {
    public static let windowCapacity = 16
    public static let minEpsilonUs: Int64 = 250
    public static let maxEpsilonUs: Int64 = 4_000
    public static let bootstrapEpsilonUs: Int64 = 2_000
    public static let maxAcceptedRttUs: Int64 = 200_000
    public static let bootstrapMaxAcceptedRttUs: Int64 = 500_000
    public static let maxCgEventBackdateUs: Int64 = 50_000

    private struct Sample: Sendable, Equatable {
        let rttUs: Int64
        let offsetUs: Int64
        let arrivalSeq: UInt64
    }

    private static let timebaseInfo: mach_timebase_info_data_t = {
        var info = mach_timebase_info_data_t(numer: 1, denom: 1)
        mach_timebase_info(&info)
        if info.denom == 0 {
            info = mach_timebase_info_data_t(numer: 1, denom: 1)
        }
        return info
    }()

    public private(set) var isSynchronized: Bool = false
    public private(set) var minRttUs: Int64 = 4_000
    public private(set) var peerMinusLocalOffsetUs: Int64 = 0
    public private(set) var sampleCount: Int = 0

    private var samples: [Sample] = []
    private var nextWriteIndex: Int = 0
    private var nextArrivalSeq: UInt64 = 1

    public init() {}

    /// 动态跨机时钟不确定度窗口 `ε = clamp(floor(minRttUs / 2), 250, 4_000) μs`；未同步前返回 `2_000 μs`。
    public var epsilonUs: Int64 {
        guard isSynchronized else { return Self.bootstrapEpsilonUs }
        let half = minRttUs >> 1
        return min(max(half, Self.minEpsilonUs), Self.maxEpsilonUs)
    }

    /// 获取本机单调连续微秒时钟（基于 `mach_continuous_time()` + 128 位无溢出整数运算）。
    @inline(__always)
    public static func monotonicNowUs() -> Int64 {
        ticksToUs(UInt64(mach_continuous_time()))
    }

    /// 将 `CGEvent.timestamp`（`mach_absolute_time` 纳秒值）无损桥接至 `mach_continuous_time` 微秒轴，
    /// 并钳位在 `[nowMonoUs - 50_000, nowMonoUs]` 区间内防异常历史时间戳。
    public static func cgEventTimestampToMonoUs(
        _ cgEventTimestampNs: UInt64,
        nowMonoUs: Int64 = monotonicNowUs()
    ) -> Int64 {
        let contNowNs = ticksToNs(UInt64(mach_continuous_time()))
        let absNowNs = ticksToNs(UInt64(mach_absolute_time()))
        return cgEventTimestampToMonoUs(
            cgEventTimestampNs,
            contNowNs: contNowNs,
            absNowNs: absNowNs,
            nowMonoUs: nowMonoUs
        )
    }

    /// 可确定性单测的 `CGEvent.timestamp` -> `mach_continuous_time` 微秒转换纯函数。
    public static func cgEventTimestampToMonoUs(
        _ cgEventTimestampNs: UInt64,
        contNowNs: UInt64,
        absNowNs: UInt64,
        nowMonoUs: Int64
    ) -> Int64 {
        let deltaContAbsNs = Int64(bitPattern: contNowNs &- absNowNs)
        let rawEventNs: Int64 = cgEventTimestampNs > UInt64(Int64.max)
            ? Int64.max
            : Int64(cgEventTimestampNs)
        let (sumNs, overflow) = rawEventNs.addingReportingOverflow(deltaContAbsNs)
        let estimatedUs: Int64
        if overflow {
            estimatedUs = deltaContAbsNs >= 0 ? nowMonoUs : (nowMonoUs &- maxCgEventBackdateUs)
        } else {
            estimatedUs = floorDiv(sumNs, by: 1_000)
        }
        let lowerBound = nowMonoUs &- maxCgEventBackdateUs
        return min(max(estimatedUs, lowerBound), nowMonoUs)
    }

    /// 录入选通一组 `0x35 KvmClockSync` 四时间戳乒乓样本（`t1, t2, t3, t4`，单位 μs）。
    ///
    /// - 有效性门控：`rtt < 0 || (t3 - t2) < 0 || rtt > 200_000` 丢弃（窗口尚空时放宽至 `<= 500_000`）；
    /// - 维护 16 槽环形缓冲，精确锁定窗口内最小 RTT 样本（同最小 RTT 取最新到达样本）。
    @discardableResult
    public mutating func recordPong(
        t1MonoUs: Int64,
        t2MonoUs: Int64,
        t3MonoUs: Int64,
        t4MonoUs: Int64
    ) -> Bool {
        let (dwellUs, dwellOverflow) = t3MonoUs.subtractingReportingOverflow(t2MonoUs)
        guard !dwellOverflow, dwellUs >= 0 else { return false }

        let (totalUs, totalOverflow) = t4MonoUs.subtractingReportingOverflow(t1MonoUs)
        guard !totalOverflow else { return false }

        let (rttUs, rttOverflow) = totalUs.subtractingReportingOverflow(dwellUs)
        guard !rttOverflow, rttUs >= 0 else { return false }

        let maxRtt = samples.isEmpty ? Self.bootstrapMaxAcceptedRttUs : Self.maxAcceptedRttUs
        guard rttUs <= maxRtt else { return false }

        let (d1, d1Overflow) = t2MonoUs.subtractingReportingOverflow(t1MonoUs)
        let (d2, d2Overflow) = t3MonoUs.subtractingReportingOverflow(t4MonoUs)
        guard !d1Overflow, !d2Overflow else { return false }

        // 精确且无溢出的 floor(((t2 - t1) + (t3 - t4)) / 2)
        let offsetUs = Self.floorAverage(d1, d2)

        let sample = Sample(rttUs: rttUs, offsetUs: offsetUs, arrivalSeq: nextArrivalSeq)
        nextArrivalSeq &+= 1

        if samples.count < Self.windowCapacity {
            samples.append(sample)
        } else {
            samples[nextWriteIndex] = sample
        }
        nextWriteIndex = (nextWriteIndex + 1) % Self.windowCapacity
        sampleCount = samples.count

        var best = samples[0]
        for s in samples.dropFirst() {
            if s.rttUs < best.rttUs || (s.rttUs == best.rttUs && s.arrivalSeq > best.arrivalSeq) {
                best = s
            }
        }

        isSynchronized = true
        minRttUs = best.rttUs
        peerMinusLocalOffsetUs = best.offsetUs
        return true
    }

    /// 判定本机是否为全网唯一权威统一时间轴的基准端：
    /// - 异构配对（`macos` ↔ `windows`）：固定以 `macos` 端为基准轴；
    /// - 同构配对（`macos` ↔ `macos` 或 `windows` ↔ `windows`）：以归一化小写 `hostId` 字典序较小者为基准轴。
    public static func isLocalReferenceAxis(
        localOs: String,
        peerOs: String?,
        localHostId: String,
        peerHostId: String
    ) -> Bool {
        let normLocal = PeerWireConstants.normalizeOsTag(localOs) ?? localOs.lowercased()
        let normPeer = PeerWireConstants.normalizeOsTag(peerOs)

        if let normPeer, normLocal != normPeer {
            if normLocal == "macos" { return true }
            if normPeer == "macos" { return false }
        } else if normPeer == nil && normLocal == "macos" {
            return true
        }

        let localId = localHostId.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        let peerId = peerHostId.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        if peerId.isEmpty { return true }
        if localId.isEmpty { return false }
        return localId <= peerId
    }

    /// 将本机单调微秒时间戳映射至全网唯一权威统一时间轴 `T_unified`。
    public func localToUnifiedUs(
        _ localMonoUs: Int64,
        localOs: String,
        peerOs: String?,
        localHostId: String,
        peerHostId: String
    ) -> Int64 {
        if Self.isLocalReferenceAxis(
            localOs: localOs,
            peerOs: peerOs,
            localHostId: localHostId,
            peerHostId: peerHostId
        ) {
            return localMonoUs
        }
        return localMonoUs &+ peerMinusLocalOffsetUs
    }

    /// 当对端发送未校准原生 `monoUs`（`senderClockSynced == false`）时，由接收端使用自身 `-Δθ` 换算至权威统一时间轴。
    public func peerToUnifiedUs(
        _ peerMonoUs: Int64,
        localOs: String,
        peerOs: String?,
        localHostId: String,
        peerHostId: String
    ) -> Int64 {
        if Self.isLocalReferenceAxis(
            localOs: localOs,
            peerOs: peerOs,
            localHostId: localHostId,
            peerHostId: peerHostId
        ) {
            return peerMonoUs &- peerMinusLocalOffsetUs
        }
        return peerMonoUs
    }

    /// 断连或重置链路时清空全部时钟样本。
    public mutating func reset() {
        isSynchronized = false
        minRttUs = 4_000
        peerMinusLocalOffsetUs = 0
        sampleCount = 0
        samples.removeAll(keepingCapacity: true)
        nextWriteIndex = 0
        nextArrivalSeq = 1
    }

    // MARK: - 内部 128 位时间换算与无溢出向下取整工具

    @inline(__always)
    private static func ticksToUs(_ ticks: UInt64) -> Int64 {
        let info = timebaseInfo
        let (high, low) = ticks.multipliedFullWidth(by: UInt64(info.numer))
        let denomUs = UInt64(info.denom) * 1_000
        let (quotient, _) = denomUs.dividingFullWidth((high: high, low: low))
        return Int64(bitPattern: quotient)
    }

    @inline(__always)
    private static func ticksToNs(_ ticks: UInt64) -> UInt64 {
        let info = timebaseInfo
        let (high, low) = ticks.multipliedFullWidth(by: UInt64(info.numer))
        let denom = UInt64(info.denom)
        let (quotient, _) = denom.dividingFullWidth((high: high, low: low))
        return quotient
    }

    /// 精确且无溢出的 `floor((a + b) / 2)`（利用二进制补码恒等式 `a + b == 2*(a & b) + (a ^ b)`）。
    @inline(__always)
    private static func floorAverage(_ a: Int64, _ b: Int64) -> Int64 {
        (a & b) &+ ((a ^ b) >> 1)
    }

    @inline(__always)
    private static func floorDiv(_ dividend: Int64, by divisor: Int64) -> Int64 {
        precondition(divisor > 0)
        let q = dividend / divisor
        let r = dividend % divisor
        return (r < 0) ? (q - 1) : q
    }
}
