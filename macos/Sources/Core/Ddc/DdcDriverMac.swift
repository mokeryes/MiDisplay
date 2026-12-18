import CoreGraphics
import Darwin
import Foundation
import IOKit
#if arch(x86_64)
import IOKit.i2c
#endif

// MARK: - Apple Silicon / Intel IORegistry 精准路径匹配器（纯逻辑，双同款显示器绝不串扰，可单元测试）

struct DdcRegistryProxyCandidate: Equatable, Sendable {
    let index: Int
    let path: String
    let locationProperty: String?
    let vendorId: UInt32?
    let productId: UInt32?
    let serialNumber: UInt32?

    var isEmbeddedBuiltin: Bool {
        locationProperty?.trimmingCharacters(in: .whitespacesAndNewlines).lowercased() == "embedded"
    }
}

enum DdcRegistryPathMatcher {
    private static let unitRegex = try? NSRegularExpression(
        pattern: #"(?:dispext|dcpext|disp|dcp)(\d+)"#,
        options: [.caseInsensitive]
    )

    static func stripIOServicePrefix(_ raw: String) -> String {
        if raw.hasPrefix("IOService:") {
            return String(raw.dropFirst("IOService:".count))
        }
        return raw
    }

    /// 提取 Apple Silicon 显示管线单元号（如 `dispext0` / `dcpext0` -> `("ext", 0)`，`disp1` / `dcp1` -> `("disp", 1)`）
    static func extractDisplayUnitToken(from path: String) -> String? {
        let lower = path.lowercased()
        guard let regex = unitRegex else { return nil }
        let range = NSRange(lower.startIndex..<lower.endIndex, in: lower)
        let matches = regex.matches(in: lower, options: [], range: range)
        // 取路径中最深层（靠后）的匹配项
        guard let match = matches.last,
              let fullRange = Range(match.range(at: 0), in: lower),
              let digitRange = Range(match.range(at: 1), in: lower) else {
            return nil
        }
        let token = String(lower[fullRange])
        let number = String(lower[digitRange])
        if token.contains("ext") {
            return "ext:\(number)"
        }
        return "disp:\(number)"
    }

    /// 计算两条 IORegistry 路径的公共父节点深度（按 `/` 分段计数）
    static func commonPrefixSegmentCount(_ a: String, _ b: String) -> Int {
        let segA = stripIOServicePrefix(a).split(separator: "/")
        let segB = stripIOServicePrefix(b).split(separator: "/")
        var count = 0
        for (lhs, rhs) in zip(segA, segB) {
            if lhs == rhs {
                count += 1
            } else {
                break
            }
        }
        return count
    }

    /// 从候选 `DCPAVServiceProxy` 列表中精确匹配给定物理外接屏的唯一代理索引，杜绝双同款外接屏串扰：
    /// 1. 排除 `Location == "Embedded"`（内置屏）；
    /// 2. 优先直接注册表父子前缀匹配（`proxyPath` 与 `ioDisplayLocation` 互为前缀）；
    /// 3. 其次匹配 Apple Silicon 显示管线单元号（`dispextN` <-> `dcpextN` / `dispN` <-> `dcpN`）；
    /// 4. 其次若有最长公共前缀（且唯一胜出，>= 4 段，对应同一控制器父子树）则命中；
    /// 5. 仅当全部外接候选只有 1 台且未冲突时做单屏保底匹配。
    static func matchCandidateIndex(
        ioDisplayLocation: String?,
        vendorId: UInt32,
        modelId: UInt32,
        serialNumber: UInt32,
        candidates: [DdcRegistryProxyCandidate]
    ) -> Int? {
        let externalCandidates = candidates.filter { !$0.isEmbeddedBuiltin }
        guard !externalCandidates.isEmpty else { return nil }

        if let rawLoc = ioDisplayLocation?.trimmingCharacters(in: .whitespacesAndNewlines), !rawLoc.isEmpty {
            let normLoc = stripIOServicePrefix(rawLoc)

            // 1. 直接前缀/子树包含匹配
            let directMatches = externalCandidates.filter { candidate in
                let normPath = stripIOServicePrefix(candidate.path)
                guard !normPath.isEmpty else { return false }
                return normPath.hasPrefix(normLoc) || normLoc.hasPrefix(normPath)
            }
            if directMatches.count == 1, let only = directMatches.first {
                return only.index
            }

            // 2. Apple Silicon dispextN <-> dcpextN 单元号精准匹配（双同款显示器核心隔离机制）
            if let locUnit = extractDisplayUnitToken(from: normLoc) {
                let unitMatches = externalCandidates.filter {
                    extractDisplayUnitToken(from: $0.path) == locUnit
                }
                if unitMatches.count == 1, let only = unitMatches.first {
                    return only.index
                }
                if unitMatches.count > 1 {
                    // 同一单元下有多个代理时，优先选择最长公共前缀者
                    let scored = unitMatches.map { ($0, commonPrefixSegmentCount(normLoc, $0.path)) }
                    if let best = scored.max(by: { $0.1 < $1.1 }) {
                        return best.0.index
                    }
                }
            }

            // 3. 同一硬件父子树最长公共前缀匹配（至少 4 段且唯一最高分）
            let scored = externalCandidates.map { ($0, commonPrefixSegmentCount(normLoc, $0.path)) }
            if let bestScore = scored.map(\.1).max(), bestScore >= 4 {
                let top = scored.filter { $0.1 == bestScore }
                if top.count == 1, let only = top.first {
                    return only.0.index
                }
            }
        }

        // 4. EDID 精确三元组匹配（仅唯一命中）
        if vendorId != 0 && modelId != 0 {
            let edidMatches = externalCandidates.filter { c in
                c.vendorId == vendorId && c.productId == modelId && (serialNumber == 0 || c.serialNumber == nil || c.serialNumber == serialNumber)
            }
            if edidMatches.count == 1, let only = edidMatches.first {
                return only.index
            }
        }

        // 5. 仅单台外接代理时的安全兜底
        if externalCandidates.count == 1 {
            return externalCandidates[0].index
        }
        return nil
    }
}

// MARK: - Apple Silicon (arm64) IOAVService I2C 驱动

#if arch(arm64)
private enum IOAVServiceBindings {
    typealias CreateWithServiceFn = @convention(c) (CFAllocator?, io_service_t) -> Unmanaged<CFTypeRef>?
    typealias ReadI2CFn = @convention(c) (CFTypeRef, UInt32, UInt32, UnsafeMutableRawPointer, UInt32) -> IOReturn
    typealias WriteI2CFn = @convention(c) (CFTypeRef, UInt32, UInt32, UnsafeRawPointer, UInt32) -> IOReturn

    private static let ioKitHandle: UnsafeMutableRawPointer? = dlopen(
        "/System/Library/Frameworks/IOKit.framework/IOKit",
        RTLD_LAZY
    )

    static let createWithService: CreateWithServiceFn? = {
        guard let sym = ioKitHandle.flatMap({ dlsym($0, "IOAVServiceCreateWithService") }) else { return nil }
        return unsafeBitCast(sym, to: CreateWithServiceFn.self)
    }()

    static let readI2C: ReadI2CFn? = {
        guard let sym = ioKitHandle.flatMap({ dlsym($0, "IOAVServiceReadI2C") }) else { return nil }
        return unsafeBitCast(sym, to: ReadI2CFn.self)
    }()

    static let writeI2C: WriteI2CFn? = {
        guard let sym = ioKitHandle.flatMap({ dlsym($0, "IOAVServiceWriteI2C") }) else { return nil }
        return unsafeBitCast(sym, to: WriteI2CFn.self)
    }()

    static var isAvailable: Bool {
        createWithService != nil && readI2C != nil && writeI2C != nil
    }
}

final class AppleSiliconDdcTransport: DdcI2CTransport {
    private let avService: CFTypeRef
    let matchedRegistryPath: String

    init(avService: CFTypeRef, matchedRegistryPath: String) {
        self.avService = avService
        self.matchedRegistryPath = matchedRegistryPath
    }

    func writeI2C(chipAddress: UInt32, dataAddress: UInt32, data: [UInt8]) -> Bool {
        guard let writeFn = IOAVServiceBindings.writeI2C, !data.isEmpty else { return false }
        var buffer = data
        let status = buffer.withUnsafeMutableBytes { ptr -> IOReturn in
            guard let base = ptr.baseAddress else { return kIOReturnBadArgument }
            return writeFn(avService, chipAddress, dataAddress, base, UInt32(ptr.count))
        }
        return status == kIOReturnSuccess
    }

    func readI2C(chipAddress: UInt32, dataAddress: UInt32, length: Int) -> [UInt8]? {
        guard let readFn = IOAVServiceBindings.readI2C, length > 0 else { return nil }
        var buffer = [UInt8](repeating: 0, count: length)
        let status = buffer.withUnsafeMutableBytes { ptr -> IOReturn in
            guard let base = ptr.baseAddress else { return kIOReturnBadArgument }
            return readFn(avService, chipAddress, dataAddress, base, UInt32(ptr.count))
        }
        guard status == kIOReturnSuccess else { return nil }
        return buffer
    }

    static func open(for display: SystemDisplayInfo) -> AppleSiliconDdcTransport? {
        guard !display.isBuiltin,
              IOAVServiceBindings.isAvailable,
              let createFn = IOAVServiceBindings.createWithService else {
            return nil
        }

        let ioLocation = SystemDisplayManager.ioDisplayLocation(for: display.id)
        let proxyEntries = enumerateDCPAVServiceProxies()
        guard !proxyEntries.isEmpty else { return nil }
        defer {
            for entry in proxyEntries {
                IOObjectRelease(entry.service)
            }
        }

        let candidates = proxyEntries.enumerated().map { idx, entry in
            DdcRegistryProxyCandidate(
                index: idx,
                path: entry.path,
                locationProperty: entry.locationProperty,
                vendorId: entry.vendorId,
                productId: entry.productId,
                serialNumber: entry.serialNumber
            )
        }

        guard let matchedIdx = DdcRegistryPathMatcher.matchCandidateIndex(
            ioDisplayLocation: ioLocation,
            vendorId: display.vendorId,
            modelId: display.modelId,
            serialNumber: display.serialNumber,
            candidates: candidates
        ) else {
            AppLogger.shared.debug(
                "[DDC] displayId=\(display.id) 未匹配到唯一 DCPAVServiceProxy (location=\(ioLocation ?? "nil"), proxies=\(proxyEntries.count))",
                category: .ddc
            )
            return nil
        }

        let entry = proxyEntries[matchedIdx]
        guard let avService = createFn(kCFAllocatorDefault, entry.service)?.takeRetainedValue() else {
            AppLogger.shared.warning(
                "[DDC] IOAVServiceCreateWithService 失败: displayId=\(display.id) path=\(entry.path)",
                category: .ddc
            )
            return nil
        }
        AppLogger.shared.debug(
            "[DDC] Apple Silicon 匹配 DCPAVServiceProxy 成功: displayId=\(display.id) path=\(entry.path)",
            category: .ddc
        )
        return AppleSiliconDdcTransport(avService: avService, matchedRegistryPath: entry.path)
    }

    private struct ProxyEntry {
        let service: io_service_t
        let path: String
        let locationProperty: String?
        let vendorId: UInt32?
        let productId: UInt32?
        let serialNumber: UInt32?
    }

    private static func enumerateDCPAVServiceProxies() -> [ProxyEntry] {
        guard let matching = IOServiceMatching("DCPAVServiceProxy") else { return [] }
        var iterator: io_iterator_t = 0
        guard IOServiceGetMatchingServices(kIOMainPortDefault, matching, &iterator) == KERN_SUCCESS else {
            return []
        }
        defer { IOObjectRelease(iterator) }

        var entries: [ProxyEntry] = []
        while case let service = IOIteratorNext(iterator), service != 0 {
            var pathBuf = [CChar](repeating: 0, count: 1024)
            let path: String
            if IORegistryEntryGetPath(service, kIOServicePlane, &pathBuf) == KERN_SUCCESS {
                path = String(cString: pathBuf)
            } else {
                path = ""
            }
            let location = IORegistryEntryCreateCFProperty(
                service,
                "Location" as CFString,
                kCFAllocatorDefault,
                0
            )?.takeRetainedValue() as? String

            // 向上回溯一层查找 ProductAttributes（部分 Apple Silicon 机型在父节点挂有 EDID 信息）
            var vendorId: UInt32?
            var productId: UInt32?
            var serialNumber: UInt32?
            if let attrs = IORegistryEntrySearchCFProperty(
                service,
                kIOServicePlane,
                "ProductAttributes" as CFString,
                kCFAllocatorDefault,
                IOOptionBits(kIORegistryIterateParents)
            ) as? [String: Any] {
                if let pid = (attrs["ProductID"] as? NSNumber)?.uint32Value {
                    productId = pid
                }
                if let sn = (attrs["SerialNumber"] as? NSNumber)?.uint32Value {
                    serialNumber = sn
                }
                if let mfg = attrs["ManufacturerID"] as? String, mfg.count == 3 {
                    let bytes = Array(mfg.uppercased().utf8)
                    if bytes.allSatisfy({ $0 >= 65 && $0 <= 90 }) {
                        let eisa = (UInt32(bytes[0] - 64) << 10)
                            | (UInt32(bytes[1] - 64) << 5)
                            | UInt32(bytes[2] - 64)
                        vendorId = eisa
                    }
                }
            }

            entries.append(ProxyEntry(
                service: service,
                path: path,
                locationProperty: location,
                vendorId: vendorId,
                productId: productId,
                serialNumber: serialNumber
            ))
        }
        return entries
    }
}
#endif

// MARK: - Intel Mac 多 I2C 总线遍历选择器（纯逻辑，跨架构可单元测试）

enum IntelI2CBusProbeStatus: Equatable, Sendable {
    /// 发送只读 GetVCP 后收到合法 DDC/CI 应答帧（最优总线）
    case ddcReplyValid
    /// 仅收到 I2C 写 ACK，未读到有效应答帧（次优兜底总线）
    case writeAckOnly
    /// 无法打开接口或 I2C 无应答
    case unavailable
}

enum IntelI2CBusSelector {
    /// 遍历 `0..<busCount`，优先命中首个返回合法 DDC 应答的总线；若均无应答则回退首个 ACK 总线；全不可用返回 `nil`。
    static func selectBus(
        busCount: Int,
        probe: (Int) -> IntelI2CBusProbeStatus
    ) -> Int? {
        guard busCount > 0 else { return nil }
        var firstAckOnly: Int?
        for bus in 0..<busCount {
            switch probe(bus) {
            case .ddcReplyValid:
                return bus
            case .writeAckOnly:
                if firstAckOnly == nil {
                    firstAckOnly = bus
                }
            case .unavailable:
                continue
            }
        }
        return firstAckOnly
    }
}

// MARK: - Intel Mac (x86_64) IOFramebuffer / IOI2CInterface 驱动

#if arch(x86_64)
final class IntelI2CDdcTransport: DdcI2CTransport {
    private let framebufferService: io_service_t
    let busIndex: IOOptionBits

    init(framebufferService: io_service_t, busIndex: IOOptionBits) {
        self.framebufferService = framebufferService
        self.busIndex = busIndex
    }

    deinit {
        if framebufferService != 0 {
            IOObjectRelease(framebufferService)
        }
    }

    func writeI2C(chipAddress: UInt32, dataAddress: UInt32, data: [UInt8]) -> Bool {
        Self.sendWriteI2C(
            framebufferService: framebufferService,
            busIndex: busIndex,
            chipAddress: chipAddress,
            dataAddress: dataAddress,
            data: data
        )
    }

    func readI2C(chipAddress: UInt32, dataAddress: UInt32, length: Int) -> [UInt8]? {
        Self.sendReadI2C(
            framebufferService: framebufferService,
            busIndex: busIndex,
            chipAddress: chipAddress,
            dataAddress: dataAddress,
            length: length
        )
    }

    private static func sendWriteI2C(
        framebufferService: io_service_t,
        busIndex: IOOptionBits,
        chipAddress: UInt32,
        dataAddress: UInt32,
        data: [UInt8]
    ) -> Bool {
        guard !data.isEmpty else { return false }
        var fullBuffer = [UInt8(dataAddress & 0xFF)]
        fullBuffer.append(contentsOf: data)

        return withOpenI2CConnection(framebufferService: framebufferService, busIndex: busIndex) { connect in
            var request = IOI2CRequest()
            request.commFlags = 0
            request.sendAddress = (chipAddress << 1) & 0xFE
            request.sendTransactionType = IOOptionBits(kIOI2CSimpleTransactionType)
            request.replyTransactionType = IOOptionBits(kIOI2CNoTransactionType)
            request.replyBytes = 0

            return fullBuffer.withUnsafeMutableBufferPointer { bufPtr -> Bool in
                guard let base = bufPtr.baseAddress else { return false }
                request.sendBuffer = vm_address_t(UInt(bitPattern: base))
                request.sendBytes = UInt32(bufPtr.count)
                let kr = IOI2CSendRequest(connect, 0, &request)
                return kr == KERN_SUCCESS && request.result == kIOReturnSuccess
            }
        } ?? false
    }

    private static func sendReadI2C(
        framebufferService: io_service_t,
        busIndex: IOOptionBits,
        chipAddress: UInt32,
        dataAddress: UInt32,
        length: Int
    ) -> [UInt8]? {
        guard length > 0 else { return nil }
        var replyBuffer = [UInt8](repeating: 0, count: length)

        let ok = withOpenI2CConnection(framebufferService: framebufferService, busIndex: busIndex) { connect in
            var request = IOI2CRequest()
            request.commFlags = 0
            request.sendTransactionType = IOOptionBits(kIOI2CNoTransactionType)
            request.sendBytes = 0
            request.replyAddress = ((chipAddress << 1) | 0x01) & 0xFF
            request.replyTransactionType = IOOptionBits(kIOI2CSimpleTransactionType)
            request.minReplyDelay = 0

            return replyBuffer.withUnsafeMutableBufferPointer { bufPtr -> Bool in
                guard let base = bufPtr.baseAddress else { return false }
                request.replyBuffer = vm_address_t(UInt(bitPattern: base))
                request.replyBytes = UInt32(bufPtr.count)
                let kr = IOI2CSendRequest(connect, 0, &request)
                return kr == KERN_SUCCESS && request.result == kIOReturnSuccess
            }
        } ?? false

        return ok ? replyBuffer : nil
    }

    private static func withOpenI2CConnection<T>(
        framebufferService: io_service_t,
        busIndex: IOOptionBits,
        _ body: (IOI2CConnectRef) -> T
    ) -> T? {
        var interface: io_service_t = 0
        guard IOFBCopyI2CInterfaceForBus(framebufferService, busIndex, &interface) == KERN_SUCCESS,
              interface != 0 else {
            return nil
        }
        defer { IOObjectRelease(interface) }

        var connect: IOI2CConnectRef?
        guard IOI2CInterfaceOpen(interface, 0, &connect) == KERN_SUCCESS,
              let opened = connect else {
            return nil
        }
        defer { IOI2CInterfaceClose(opened, 0) }
        return body(opened)
    }

    /// 对单个 Intel I2C 总线执行只读无副作用 DDC 探测（仅发 GetVCP 0x10，绝不发 SetVCP）
    private static func probeReadOnlyDdcBus(
        framebufferService: io_service_t,
        busIndex: IOOptionBits
    ) -> IntelI2CBusProbeStatus {
        let getLum = DdcPacket.buildGetVcp(code: DdcVcpCode.luminance)
        let wrote = sendWriteI2C(
            framebufferService: framebufferService,
            busIndex: busIndex,
            chipAddress: DdcProtocolConstants.slaveAddress7Bit,
            dataAddress: UInt32(DdcProtocolConstants.hostSourceAddress),
            data: getLum
        )
        guard wrote else { return .unavailable }
        Thread.sleep(forTimeInterval: DdcSyncTiming.default.readSettleDelay)
        if let reply = sendReadI2C(
            framebufferService: framebufferService,
            busIndex: busIndex,
            chipAddress: DdcProtocolConstants.slaveAddress7Bit,
            dataAddress: UInt32(DdcProtocolConstants.hostSourceAddress),
            length: DdcProtocolConstants.getVcpReplyByteCount
        ), DdcPacket.verifyReplyChecksum(reply) {
            return .ddcReplyValid
        }
        return .writeAckOnly
    }

    static func open(for display: SystemDisplayInfo) -> IntelI2CDdcTransport? {
        guard !display.isBuiltin else { return nil }
        guard let matching = IOServiceMatching("IOFramebuffer") else { return nil }
        var iterator: io_iterator_t = 0
        guard IOServiceGetMatchingServices(kIOMainPortDefault, matching, &iterator) == KERN_SUCCESS else {
            return nil
        }
        defer { IOObjectRelease(iterator) }

        let targetLocation = SystemDisplayManager.ioDisplayLocation(for: display.id)
        var fbEntries: [(service: io_service_t, busCount: IOItemCount, path: String, vendorId: UInt32?, productId: UInt32?, serialNumber: UInt32?)] = []

        while case let service = IOIteratorNext(iterator), service != 0 {
            var busCount: IOItemCount = 0
            guard IOFBGetI2CInterfaceCount(service, &busCount) == KERN_SUCCESS, busCount > 0 else {
                IOObjectRelease(service)
                continue
            }
            var pathBuf = [CChar](repeating: 0, count: 1024)
            let path: String
            if IORegistryEntryGetPath(service, kIOServicePlane, &pathBuf) == KERN_SUCCESS {
                path = String(cString: pathBuf)
            } else {
                path = ""
            }
            var vendorId: UInt32?
            var productId: UInt32?
            var serialNumber: UInt32?
            if let info = IODisplayCreateInfoDictionary(service, IOOptionBits(kIODisplayOnlyPreferredName))?.takeRetainedValue() as? [String: Any] {
                vendorId = (info[kDisplayVendorID] as? NSNumber)?.uint32Value
                productId = (info[kDisplayProductID] as? NSNumber)?.uint32Value
                serialNumber = (info[kDisplaySerialNumber] as? NSNumber)?.uint32Value
            }
            fbEntries.append((service, busCount, path, vendorId, productId, serialNumber))
        }

        guard !fbEntries.isEmpty else { return nil }
        let candidates = fbEntries.enumerated().map { idx, item in
            DdcRegistryProxyCandidate(
                index: idx,
                path: item.path,
                locationProperty: nil,
                vendorId: item.vendorId,
                productId: item.productId,
                serialNumber: item.serialNumber
            )
        }

        let matchedIdx = DdcRegistryPathMatcher.matchCandidateIndex(
            ioDisplayLocation: targetLocation,
            vendorId: display.vendorId,
            modelId: display.modelId,
            serialNumber: display.serialNumber,
            candidates: candidates
        )

        for (idx, item) in fbEntries.enumerated() where idx != matchedIdx {
            IOObjectRelease(item.service)
        }
        guard let matchedIdx else { return nil }

        let matched = fbEntries[matchedIdx]
        let totalBuses = Int(matched.busCount)
        let selectedBus: Int
        if totalBuses <= 1 {
            selectedBus = 0
        } else if let found = IntelI2CBusSelector.selectBus(busCount: totalBuses, probe: { bus in
            probeReadOnlyDdcBus(framebufferService: matched.service, busIndex: IOOptionBits(bus))
        }) {
            selectedBus = found
        } else {
            // 若所有总线均未返回 DDC 应答，回退首个可打开 I2C 接口的总线（不盲写）
            var fallbackBus: Int?
            for bus in 0..<totalBuses {
                if withOpenI2CConnection(framebufferService: matched.service, busIndex: IOOptionBits(bus), { _ in true }) == true {
                    fallbackBus = bus
                    break
                }
            }
            guard let fallbackBus else {
                IOObjectRelease(matched.service)
                return nil
            }
            selectedBus = fallbackBus
        }

        return IntelI2CDdcTransport(framebufferService: matched.service, busIndex: IOOptionBits(selectedBus))
    }
}
#endif

// MARK: - 跨架构 DDC 驱动工厂与硬件能力异步探测引擎

enum DdcDriverMac {
    /// 打开指定非内置物理外接屏的硬件 I2C 通道（arm64 走 IOAVService，x86_64 走 IOI2CInterface）
    static func openTransport(for display: SystemDisplayInfo) -> DdcI2CTransport? {
        guard display.isPhysicalExternal else { return nil }
        #if arch(arm64)
        return AppleSiliconDdcTransport.open(for: display)
        #elseif arch(x86_64)
        return IntelI2CDdcTransport.open(for: display)
        #else
        return nil
        #endif
    }

    /// write-only 盲写默认亮度记忆值（绝不向硬件发 SetVCP 探活，仅初始化本地缓存状态）
    static let defaultRememberedBrightnessPercent = 75
    /// write-only 盲写默认对比度记忆值
    static let defaultRememberedContrastPercent = 50

    /// 对给定 `DdcSyncQueue` 执行完整能力探测（纯只读探测，**绝不发送任何 SetVCP 盲写**）：
    /// 1. 探测亮度 VCP `0x10`：优先 `GetVCP(0x10)`；读取失败时仅当 MCCS Capabilities 明确包含 `0x10`（`vcp(... 10 ...)`）才开放基于记忆值的 write-only 盲写并推荐软件遮罩降级选项；
    /// 2. 探测对比度 VCP `0x12`；
    /// 3. 探测音量 VCP `0x62` 与静音 VCP `0x8D`；
    /// 4. 读取当前输入源 VCP `0x60` 进行本机端口自动锚定；
    /// 5. 读取并解析 Capabilities 字符串中的 `60(...)` 候选输入口与 `model(...)`。
    static func probe(
        display: SystemDisplayInfo,
        queue: DdcSyncQueue,
        previouslyAnchoredCode: UInt16? = nil,
        allowBlindWriteProbe: Bool = true,
        rememberedBrightnessPercent: Int? = nil,
        rememberedContrastPercent: Int? = nil
    ) -> DdcProbeResult {
        var supportsBrightness = false
        var isBrightnessReadable = false
        var isBlindWriteBrightness = false
        var brightnessMax = 100
        var initialBrightness: Int?

        var fetchedCapabilities = false
        var rawCapabilitiesText: String?
        var parsedCapabilities: DdcParsedCapabilities?

        func loadCapabilitiesIfNeeded() -> DdcParsedCapabilities? {
            if fetchedCapabilities {
                return parsedCapabilities
            }
            fetchedCapabilities = true
            if let capText = queue.readCapabilitiesSync() {
                rawCapabilitiesText = capText
                parsedCapabilities = DdcCapabilitiesParser.parse(capText)
            }
            return parsedCapabilities
        }

        switch queue.readVcpSync(code: DdcVcpCode.luminance) {
        case .reading(let reading):
            supportsBrightness = true
            isBrightnessReadable = true
            brightnessMax = reading.maxValue > 0 ? Int(reading.maxValue) : 100
            initialBrightness = reading.normalizedPercent
        case .blindWriteCache(_, let cached):
            supportsBrightness = true
            isBrightnessReadable = false
            isBlindWriteBrightness = true
            initialBrightness = cached
        case .unsupported, .timedOut, .failed:
            // 严禁盲写 SetVCP(0x10, 75)！仅当 MCCS Capabilities 明确包含亮度 VCP 0x10 时，
            // 才基于本地记忆值（不触发任何 I2C SetVCP）开放 write-only 盲写并暴露降级软件遮罩选项。
            if allowBlindWriteProbe,
               let parsed = loadCapabilitiesIfNeeded(),
               parsed.supportedVcpCodes.contains(DdcVcpCode.luminance) {
                let remembered = rememberedBrightnessPercent.map { min(max($0, 1), 100) }
                    ?? queue.currentBlindWriteState.cachedValue(for: DdcVcpCode.luminance)
                    ?? defaultRememberedBrightnessPercent
                supportsBrightness = true
                isBrightnessReadable = false
                isBlindWriteBrightness = true
                initialBrightness = remembered
                queue.seedBlindWriteCache(vcpCode: DdcVcpCode.luminance, normalizedPercent: remembered)
            }
        }

        // 若连亮度 I2C 均不可用（且 MCCS 未声明支持 0x10），判定该显示链路不支持硬件 DDC/CI 亮度，回退软件 Gamma / 遮罩
        guard supportsBrightness else {
            let anchor = DdcLocalPortAnchor.build(
                vendorId: display.vendorId,
                modelId: display.modelId,
                serialNumber: display.serialNumber,
                observedVcp60: nil,
                previouslyAnchoredCode: previouslyAnchoredCode,
                transportFamily: display.transportFamily
            )
            let fallbackSummary = DdcCapabilitiesSummary(
                supportsBrightness: false,
                isBrightnessReadable: false,
                detectedInputCodes: parsedCapabilities?.inputSourceCodes ?? [],
                anchoredLocalInputCode: anchor.anchoredLocalInputCode,
                modelName: parsedCapabilities?.modelName,
                recommendsSoftwareOverlayFallback: true
            )
            return DdcProbeResult(
                displayId: display.id,
                hasI2CTransport: true,
                capabilities: fallbackSummary,
                initialBrightnessPercent: nil,
                initialVolumePercent: nil,
                initialMuted: nil,
                localPortAnchor: anchor,
                initialContrastPercent: nil,
                rawCapabilitiesString: rawCapabilitiesText
            )
        }

        // 探测硬件对比度 (VCP 0x12)
        var supportsContrast = false
        var isBlindWriteContrast = false
        var contrastMax = 100
        var initialContrast: Int?
        switch queue.readVcpSync(code: DdcVcpCode.contrast) {
        case .reading(let reading):
            supportsContrast = true
            contrastMax = reading.maxValue > 0 ? Int(reading.maxValue) : 100
            initialContrast = reading.normalizedPercent
        case .blindWriteCache(_, let cached):
            supportsContrast = true
            isBlindWriteContrast = true
            initialContrast = cached
        case .unsupported, .timedOut, .failed:
            break
        }

        // 探测音频音量 (0x62)
        var supportsVolume = false
        var isBlindWriteVolume = false
        var volumeMax = 100
        var initialVolume: Int?
        switch queue.readVcpSync(code: DdcVcpCode.audioVolume) {
        case .reading(let reading):
            supportsVolume = true
            volumeMax = reading.maxValue > 0 ? Int(reading.maxValue) : 100
            initialVolume = reading.normalizedPercent
        case .blindWriteCache(_, let cached):
            supportsVolume = true
            isBlindWriteVolume = true
            initialVolume = cached
        case .unsupported, .timedOut, .failed:
            break
        }

        // 探测静音 VCP (0x8D)
        var supportsMuteVcp = false
        var initialMuted: Bool?
        if supportsVolume {
            if case .reading(let muteReading) = queue.readVcpSync(code: DdcVcpCode.audioMute) {
                supportsMuteVcp = true
                initialMuted = (muteReading.currentValue == DdcMuteCommandValue.mute)
            } else if let vol = initialVolume {
                initialMuted = (vol == 0)
            }
        }

        // 探测当前输入源 VCP (0x60) -> 本机端口自动锚定
        var observedInputCode: UInt16?
        var supportsInputSwitch = false
        if case .reading(let inputReading) = queue.readVcpSync(code: DdcVcpCode.inputSource) {
            supportsInputSwitch = true
            observedInputCode = inputReading.currentValue
        }

        // 读取 Capabilities 串（若前置盲写判定已拉取则直接复用，避免重复 I2C 传输）
        var detectedInputCodes: [UInt16] = []
        var modelName: String?
        if let parsed = loadCapabilitiesIfNeeded() {
            modelName = parsed.modelName
            detectedInputCodes = parsed.inputSourceCodes
            if parsed.supportedVcpCodes.contains(DdcVcpCode.inputSource)
                || parsed.supportedVcpCodes.contains(DdcVcpCode.lgInputSource)
                || !detectedInputCodes.isEmpty {
                supportsInputSwitch = true
            }
            if !supportsContrast && parsed.supportedVcpCodes.contains(DdcVcpCode.contrast) {
                let remembered = rememberedContrastPercent.map { min(max($0, 0), 100) }
                    ?? queue.currentBlindWriteState.cachedValue(for: DdcVcpCode.contrast)
                    ?? defaultRememberedContrastPercent
                supportsContrast = true
                isBlindWriteContrast = true
                initialContrast = remembered
                queue.seedBlindWriteCache(vcpCode: DdcVcpCode.contrast, normalizedPercent: remembered)
            }
            if !supportsVolume && parsed.supportedVcpCodes.contains(DdcVcpCode.audioVolume) {
                supportsVolume = true
                isBlindWriteVolume = true
                initialVolume = 50
                queue.seedBlindWriteCache(vcpCode: DdcVcpCode.audioVolume, normalizedPercent: 50)
            }
            if !supportsMuteVcp && parsed.supportedVcpCodes.contains(DdcVcpCode.audioMute) {
                supportsMuteVcp = true
            }
        }

        let anchor = DdcLocalPortAnchor.build(
            vendorId: display.vendorId,
            modelId: display.modelId,
            serialNumber: display.serialNumber,
            observedVcp60: observedInputCode,
            previouslyAnchoredCode: previouslyAnchoredCode,
            transportFamily: display.transportFamily,
            capabilitiesInputCodes: detectedInputCodes
        )

        let summary = DdcCapabilitiesSummary(
            supportsBrightness: supportsBrightness,
            isBrightnessReadable: isBrightnessReadable,
            supportsContrast: supportsContrast,
            supportsVolume: supportsVolume,
            supportsMuteVcp: supportsMuteVcp,
            supportsInputSwitch: supportsInputSwitch,
            isBlindWriteBrightness: isBlindWriteBrightness,
            isBlindWriteContrast: isBlindWriteContrast,
            isBlindWriteVolume: isBlindWriteVolume,
            brightnessMax: brightnessMax,
            contrastMax: contrastMax,
            volumeMax: volumeMax,
            detectedInputCodes: detectedInputCodes,
            anchoredLocalInputCode: anchor.anchoredLocalInputCode,
            modelName: modelName,
            recommendsSoftwareOverlayFallback: isBlindWriteBrightness || !isBrightnessReadable
        )

        return DdcProbeResult(
            displayId: display.id,
            hasI2CTransport: true,
            capabilities: summary,
            initialBrightnessPercent: initialBrightness,
            initialVolumePercent: initialVolume,
            initialMuted: initialMuted,
            localPortAnchor: anchor,
            initialContrastPercent: initialContrast,
            rawCapabilitiesString: rawCapabilitiesText
        )
    }
}
