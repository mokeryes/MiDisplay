import Darwin
import Foundation

// MARK: - 1. 底层 POSIX TCP Socket 工具（零外部依赖，兼容 arm64 + x86_64）

enum PeerSocketError: Error, CustomStringConvertible {
    case socketCreateFailed(Int32)
    case bindFailed(UInt16, Int32)
    case listenFailed(Int32)
    case connectFailed(String, UInt16, Int32)
    case connectTimedOut(String, UInt16)
    case ioFailed(String)
    case closed

    var description: String {
        switch self {
        case .socketCreateFailed(let err): return "socket() failed: errno=\(err)"
        case .bindFailed(let port, let err): return "bind(:\(port)) failed: errno=\(err)"
        case .listenFailed(let err): return "listen() failed: errno=\(err)"
        case .connectFailed(let ip, let port, let err): return "connect(\(ip):\(port)) failed: errno=\(err)"
        case .connectTimedOut(let ip, let port): return "connect(\(ip):\(port)) timed out"
        case .ioFailed(let detail): return "socket I/O failed: \(detail)"
        case .closed: return "socket closed"
        }
    }
}

enum PeerSocketHelpers {
    static let bulkSocketBufferBytes: Int32 = 256 * 1024

    static func configureTcpSocket(_ fd: Int32, noDelay: Bool, bufferSize: Int32?, isIPv6: Bool = false) {
        var one: Int32 = 1
        _ = Darwin.setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
        _ = Darwin.setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, socklen_t(MemoryLayout<Int32>.size))
        if noDelay {
            _ = Darwin.setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, socklen_t(MemoryLayout<Int32>.size))
            // Control 通道开启交互低延迟无线 QoS（best-effort），缓解 awdl0 周期活跃时的 Wi-Fi BE 队列毛刺
            var serviceType: Int32 = NET_SERVICE_TYPE_AV
            _ = Darwin.setsockopt(fd, SOL_SOCKET, SO_NET_SERVICE_TYPE, &serviceType, socklen_t(MemoryLayout<Int32>.size))
            var tos: Int32 = IPTOS_LOWDELAY
            if isIPv6 {
                _ = Darwin.setsockopt(fd, IPPROTO_IPV6, IPV6_TCLASS, &tos, socklen_t(MemoryLayout<Int32>.size))
            } else {
                _ = Darwin.setsockopt(fd, IPPROTO_IP, IP_TOS, &tos, socklen_t(MemoryLayout<Int32>.size))
            }
        }
        if var bufSize = bufferSize {
            _ = Darwin.setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &bufSize, socklen_t(MemoryLayout<Int32>.size))
            _ = Darwin.setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &bufSize, socklen_t(MemoryLayout<Int32>.size))
        }
    }

    static func resolveInterfaceIndex(_ scopeOrName: String?) -> UInt32 {
        guard let raw = scopeOrName?.trimmingCharacters(in: .whitespacesAndNewlines),
              !raw.isEmpty else {
            return 0
        }
        if let numeric = UInt32(raw), numeric > 0 {
            return numeric
        }
        return Darwin.if_nametoindex(raw)
    }

    /// 从 `accept` / `recvfrom` 得到的 `sockaddr_storage` 提取对端展示用裸 IP、可回拨地址（含 IPv6 `%scope`）及接口名。
    static func extractRemoteAddress(from storage: sockaddr_storage) -> (displayIP: String, dialTarget: String, scopeInterface: String?) {
        var copy = storage
        if copy.ss_family == sa_family_t(AF_INET) {
            var sin = sockaddr_in()
            memcpy(&sin, &copy, MemoryLayout<sockaddr_in>.size)
            let ip = LanScanner.formatIPv4(UInt32(bigEndian: sin.sin_addr.s_addr))
            return (ip, ip, nil)
        }
        if copy.ss_family == sa_family_t(AF_INET6) {
            var sin6 = sockaddr_in6()
            memcpy(&sin6, &copy, MemoryLayout<sockaddr_in6>.size)
            if let mappedV4 = LanScanner.extractIPv4Mapped(from: sin6.sin6_addr) {
                let ip = LanScanner.formatIPv4(mappedV4)
                return (ip, ip, nil)
            }
            let (cleanAddr, embeddedScope) = LanScanner.clearEmbeddedIPv6Scope(in: sin6.sin6_addr)
            let bareIP = LanScanner.formatIPv6(cleanAddr)
            let scopeId = sin6.sin6_scope_id != 0 ? sin6.sin6_scope_id : embeddedScope
            let iface = PeerLinkSystemProbe.interfaceName(forIfIndex: scopeId)
            if LanScanner.isIPv6LinkLocal(bareIP), let iface, !iface.isEmpty {
                return (bareIP, "\(bareIP)%\(iface)", iface)
            }
            return (bareIP, bareIP, iface)
        }
        return ("", "", nil)
    }

    private static func createIPv4TcpListener(
        port: UInt16,
        bindAddress: String?,
        noDelay: Bool,
        bufferSize: Int32?
    ) throws -> (fd: Int32, boundPort: UInt16) {
        let fd = Darwin.socket(AF_INET, SOCK_STREAM, 0)
        guard fd >= 0 else {
            throw PeerSocketError.socketCreateFailed(errno)
        }
        var one: Int32 = 1
        _ = Darwin.setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, socklen_t(MemoryLayout<Int32>.size))
        configureTcpSocket(fd, noDelay: noDelay, bufferSize: bufferSize, isIPv6: false)

        var addr = sockaddr_in()
        addr.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
        addr.sin_family = sa_family_t(AF_INET)
        addr.sin_port = port.bigEndian
        if let bindAddress, let ipVal = LanScanner.parseIPv4(bindAddress) {
            addr.sin_addr = in_addr(s_addr: ipVal.bigEndian)
        } else {
            addr.sin_addr = in_addr(s_addr: INADDR_ANY.bigEndian)
        }

        let bindRc = withUnsafePointer(to: &addr) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { saPtr in
                Darwin.bind(fd, saPtr, socklen_t(MemoryLayout<sockaddr_in>.size))
            }
        }
        guard bindRc == 0 else {
            let err = errno
            Darwin.close(fd)
            throw PeerSocketError.bindFailed(port, err)
        }
        guard Darwin.listen(fd, 16) == 0 else {
            let err = errno
            Darwin.close(fd)
            throw PeerSocketError.listenFailed(err)
        }

        var actual = sockaddr_in()
        var actualLen = socklen_t(MemoryLayout<sockaddr_in>.size)
        _ = withUnsafeMutablePointer(to: &actual) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { saPtr in
                Darwin.getsockname(fd, saPtr, &actualLen)
            }
        }
        let boundPort = UInt16(bigEndian: actual.sin_port)
        return (fd, boundPort)
    }

    private static func createIPv6TcpListener(
        port: UInt16,
        bindAddress: String?,
        dualStack: Bool,
        noDelay: Bool,
        bufferSize: Int32?
    ) throws -> (fd: Int32, boundPort: UInt16) {
        let fd = Darwin.socket(AF_INET6, SOCK_STREAM, 0)
        guard fd >= 0 else {
            throw PeerSocketError.socketCreateFailed(errno)
        }
        var one: Int32 = 1
        _ = Darwin.setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, socklen_t(MemoryLayout<Int32>.size))
        var v6Only: Int32 = dualStack ? 0 : 1
        if Darwin.setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &v6Only, socklen_t(MemoryLayout<Int32>.size)) != 0 && dualStack {
            let err = errno
            Darwin.close(fd)
            throw PeerSocketError.bindFailed(port, err)
        }
        configureTcpSocket(fd, noDelay: noDelay, bufferSize: bufferSize, isIPv6: true)

        var addr = sockaddr_in6()
        addr.sin6_len = UInt8(MemoryLayout<sockaddr_in6>.size)
        addr.sin6_family = sa_family_t(AF_INET6)
        addr.sin6_port = port.bigEndian
        if let bindAddress {
            let (bare, scope) = LanScanner.splitScopedIP(bindAddress)
            guard let in6 = LanScanner.parseIPv6(bare) else {
                Darwin.close(fd)
                throw PeerSocketError.bindFailed(port, EINVAL)
            }
            addr.sin6_addr = in6
            if let scope {
                addr.sin6_scope_id = resolveInterfaceIndex(scope)
            }
        } else {
            addr.sin6_addr = in6_addr() // in6addr_any (::)
        }

        let bindRc = withUnsafePointer(to: &addr) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { saPtr in
                Darwin.bind(fd, saPtr, socklen_t(MemoryLayout<sockaddr_in6>.size))
            }
        }
        guard bindRc == 0 else {
            let err = errno
            Darwin.close(fd)
            throw PeerSocketError.bindFailed(port, err)
        }
        guard Darwin.listen(fd, 16) == 0 else {
            let err = errno
            Darwin.close(fd)
            throw PeerSocketError.listenFailed(err)
        }

        var actual = sockaddr_in6()
        var actualLen = socklen_t(MemoryLayout<sockaddr_in6>.size)
        _ = withUnsafeMutablePointer(to: &actual) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { saPtr in
                Darwin.getsockname(fd, saPtr, &actualLen)
            }
        }
        let boundPort = UInt16(bigEndian: actual.sin6_port)
        return (fd, boundPort)
    }

    static func createTcpListener(
        port: UInt16,
        bindAddress: String? = nil,
        noDelay: Bool,
        bufferSize: Int32?
    ) throws -> (fd: Int32, boundPort: UInt16) {
        if let bindAddress {
            let trimmed = bindAddress.trimmingCharacters(in: .whitespacesAndNewlines)
            if LanScanner.parseIPv4(trimmed) != nil {
                return try createIPv4TcpListener(port: port, bindAddress: trimmed, noDelay: noDelay, bufferSize: bufferSize)
            }
            if LanScanner.isValidIPv6(trimmed) {
                return try createIPv6TcpListener(port: port, bindAddress: trimmed, dualStack: false, noDelay: noDelay, bufferSize: bufferSize)
            }
        }
        // 默认优先创建双栈 AF_INET6（IPV6_V6ONLY = 0）同时接收 IPv4 与 IPv6 连接；若系统禁用 IPv6 则回退 AF_INET
        do {
            return try createIPv6TcpListener(port: port, bindAddress: nil, dualStack: true, noDelay: noDelay, bufferSize: bufferSize)
        } catch {
            return try createIPv4TcpListener(port: port, bindAddress: nil, noDelay: noDelay, bufferSize: bufferSize)
        }
    }

    private static func waitForNonBlockingConnect(fd: Int32, ip: String, port: UInt16, timeoutMs: Int) throws {
        var pfd = pollfd(fd: fd, events: Int16(POLLOUT), revents: 0)
        let pollRc = Darwin.poll(&pfd, 1, Int32(max(50, timeoutMs)))
        if pollRc == 0 {
            throw PeerSocketError.connectTimedOut(ip, port)
        }
        if pollRc < 0 {
            throw PeerSocketError.connectFailed(ip, port, errno)
        }
        var soErr: Int32 = 0
        var optLen = socklen_t(MemoryLayout<Int32>.size)
        if Darwin.getsockopt(fd, SOL_SOCKET, SO_ERROR, &soErr, &optLen) != 0 || soErr != 0 {
            throw PeerSocketError.connectFailed(ip, port, soErr != 0 ? soErr : errno)
        }
    }

    static func connectTcp(
        ip: String,
        port: UInt16,
        timeoutMs: Int = 3000,
        noDelay: Bool,
        bufferSize: Int32?,
        boundInterfaceName: String? = nil
    ) throws -> Int32 {
        let stripped = LanScanner.stripIPv4MappedPrefix(ip)
        let (bareIP, parsedScope) = LanScanner.splitScopedIP(stripped)

        if let ipVal = LanScanner.parseIPv4(bareIP) {
            let fd = Darwin.socket(AF_INET, SOCK_STREAM, 0)
            guard fd >= 0 else {
                throw PeerSocketError.socketCreateFailed(errno)
            }
            configureTcpSocket(fd, noDelay: noDelay, bufferSize: bufferSize, isIPv6: false)

            // 有线 / Link-Local (169.254/16) 或显式指定网卡时绑定 IP_BOUND_IF，绕开 VPN utun* / Wi-Fi 路由劫持
            var effectiveBindIface = boundInterfaceName?.trimmingCharacters(in: .whitespacesAndNewlines)
            if (effectiveBindIface ?? "").isEmpty {
                let activeIfaces = PeerNetworkInterfaces.activeEligibleInterfaces()
                if let matched = PeerNetworkInterfaces.matchingSourceInterface(forTargetIP: bareIP, among: activeIfaces),
                   matched.isWiredHint || matched.isLinkLocal {
                    effectiveBindIface = matched.name
                }
            }
            if let iface = effectiveBindIface, !iface.isEmpty {
                var ifIdx = resolveInterfaceIndex(iface)
                if ifIdx > 0 {
                    _ = Darwin.setsockopt(fd, IPPROTO_IP, IP_BOUND_IF, &ifIdx, socklen_t(MemoryLayout<UInt32>.size))
                }
            }

            let origFlags = Darwin.fcntl(fd, F_GETFL, 0)
            guard origFlags >= 0, Darwin.fcntl(fd, F_SETFL, origFlags | O_NONBLOCK) == 0 else {
                let err = errno
                Darwin.close(fd)
                throw PeerSocketError.connectFailed(ip, port, err)
            }

            var sin = sockaddr_in()
            sin.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
            sin.sin_family = sa_family_t(AF_INET)
            sin.sin_port = port.bigEndian
            sin.sin_addr = in_addr(s_addr: ipVal.bigEndian)

            let rc = withUnsafePointer(to: &sin) { ptr in
                ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { saPtr in
                    Darwin.connect(fd, saPtr, socklen_t(MemoryLayout<sockaddr_in>.size))
                }
            }

            if rc != 0 {
                if errno != EINPROGRESS {
                    let err = errno
                    Darwin.close(fd)
                    throw PeerSocketError.connectFailed(ip, port, err)
                }
                do {
                    try waitForNonBlockingConnect(fd: fd, ip: ip, port: port, timeoutMs: timeoutMs)
                } catch {
                    Darwin.close(fd)
                    throw error
                }
            }

            _ = Darwin.fcntl(fd, F_SETFL, origFlags)
            return fd
        }

        guard let in6Addr = LanScanner.parseIPv6(bareIP) else {
            throw PeerSocketError.connectFailed(ip, port, EINVAL)
        }

        let scopeToken = (parsedScope?.isEmpty == false) ? parsedScope : boundInterfaceName
        var scopeIdx = resolveInterfaceIndex(scopeToken)
        if LanScanner.isIPv6LinkLocalAddr(in6Addr) && scopeIdx == 0 {
            throw PeerSocketError.connectFailed(ip, port, EINVAL)
        }

        let fd = Darwin.socket(AF_INET6, SOCK_STREAM, 0)
        guard fd >= 0 else {
            throw PeerSocketError.socketCreateFailed(errno)
        }
        configureTcpSocket(fd, noDelay: noDelay, bufferSize: bufferSize, isIPv6: true)

        if scopeIdx > 0 {
            _ = Darwin.setsockopt(fd, IPPROTO_IPV6, IPV6_BOUND_IF, &scopeIdx, socklen_t(MemoryLayout<UInt32>.size))
        }

        let origFlags = Darwin.fcntl(fd, F_GETFL, 0)
        guard origFlags >= 0, Darwin.fcntl(fd, F_SETFL, origFlags | O_NONBLOCK) == 0 else {
            let err = errno
            Darwin.close(fd)
            throw PeerSocketError.connectFailed(ip, port, err)
        }

        var sin6 = sockaddr_in6()
        sin6.sin6_len = UInt8(MemoryLayout<sockaddr_in6>.size)
        sin6.sin6_family = sa_family_t(AF_INET6)
        sin6.sin6_port = port.bigEndian
        sin6.sin6_addr = in6Addr
        sin6.sin6_scope_id = scopeIdx

        let rc = withUnsafePointer(to: &sin6) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { saPtr in
                Darwin.connect(fd, saPtr, socklen_t(MemoryLayout<sockaddr_in6>.size))
            }
        }

        if rc != 0 {
            if errno != EINPROGRESS {
                let err = errno
                Darwin.close(fd)
                throw PeerSocketError.connectFailed(ip, port, err)
            }
            do {
                try waitForNonBlockingConnect(fd: fd, ip: ip, port: port, timeoutMs: timeoutMs)
            } catch {
                Darwin.close(fd)
                throw error
            }
        }

        _ = Darwin.fcntl(fd, F_SETFL, origFlags)
        return fd
    }

    static func sendAll(fd: Int32, data: Data) -> Bool {
        guard !data.isEmpty else { return true }
        return data.withUnsafeBytes { rawBuf -> Bool in
            guard let base = rawBuf.baseAddress else { return false }
            var totalSent = 0
            while totalSent < data.count {
                let n = Darwin.send(fd, base.advanced(by: totalSent), data.count - totalSent, 0)
                if n > 0 {
                    totalSent += n
                } else if n < 0 && errno == EINTR {
                    continue
                } else {
                    return false
                }
            }
            return true
        }
    }

    /// 同步读取单帧 `"MDH2"` 握手 JSON（带超时），支持粘包残留移交。
    static func readHandshakeFrame(
        fd: Int32,
        decoder: inout PeerHandshakeFrameDecoder,
        timeoutMs: Int = 5000
    ) throws -> Data {
        let deadlineNs = DispatchTime.now().uptimeNanoseconds + UInt64(max(50, timeoutMs)) * 1_000_000
        var chunk = [UInt8](repeating: 0, count: 4096)
        while true {
            // server_hello 后可能紧跟二进制心跳，留给会话的流解码器。
            if let first = try decoder.append(Data(), maxFrames: 1).first {
                return first
            }
            let nowNs = DispatchTime.now().uptimeNanoseconds
            guard nowNs < deadlineNs else {
                throw PeerSocketError.ioFailed("handshake read timed out")
            }
            let remainMs = Int32(min(250, max(1, (deadlineNs - nowNs) / 1_000_000)))
            var pfd = pollfd(fd: fd, events: Int16(POLLIN), revents: 0)
            let prc = Darwin.poll(&pfd, 1, remainMs)
            if prc == 0 { continue }
            if prc < 0 {
                if errno == EINTR { continue }
                throw PeerSocketError.ioFailed("poll errno=\(errno)")
            }
            let n = Darwin.recv(fd, &chunk, chunk.count, 0)
            if n > 0 {
                if let first = try decoder.append(Data(chunk[0..<n]), maxFrames: 1).first {
                    return first
                }
            } else if n == 0 {
                throw PeerSocketError.closed
            } else if errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK {
                continue
            } else {
                throw PeerSocketError.ioFailed("recv errno=\(errno)")
            }
        }
    }
}

// MARK: - 1.5 Bulk 优先级 + DRR 加权公平调度器（P0 > P1 > P2，单流有界额度，支持即时撤回/暂停）

final class PeerBulkScheduler {
    static let defaultMaxQueuedFramesPerStream: Int = 2
    static let defaultClipboardBlobMaxQueuedFrames: Int = 4
    static let defaultDrrQuantumBytes: Int = 64 * 1024
    static let fileStreamIdThreshold: UInt16 = 100

    private struct StreamQueueState {
        var frames: [PeerBulkFrame] = []
        var deficit: Int = 0
        var isSuspended: Bool = false
        var purgeGeneration: UInt64 = 0
        var lastActivityUptime: TimeInterval = 0
    }

    private let maxQueuedFramesPerStream: Int
    private let drrQuantumBytes: Int
    private let writeHandler: (PeerBulkFrame) -> Bool

    private let condition = NSCondition()
    private var isClosed = false
    private var writerStarted = false
    private var expressP0Queue: [PeerBulkFrame] = []
    private var streamQueues: [UInt16: StreamQueueState] = [:]
    private var rrOrder: [UInt16] = []
    private var rrCursorP0: Int = 0
    private var rrCursorP1: Int = 0
    private var rrCursorP2: Int = 0
    private var inFlightPriority: PeerBulkPriority?
    private var inFlightStreamId: UInt16?

    init(
        maxQueuedFramesPerStream: Int = PeerBulkScheduler.defaultMaxQueuedFramesPerStream,
        drrQuantumBytes: Int = PeerBulkScheduler.defaultDrrQuantumBytes,
        autoStartWriter: Bool = true,
        writeHandler: @escaping (PeerBulkFrame) -> Bool
    ) {
        self.maxQueuedFramesPerStream = max(1, maxQueuedFramesPerStream)
        self.drrQuantumBytes = max(4096, drrQuantumBytes)
        self.writeHandler = writeHandler
        if autoStartWriter {
            startWriterThreadIfNeeded()
        }
    }

    deinit {
        close()
    }

    var closed: Bool {
        condition.lock()
        defer { condition.unlock() }
        return isClosed
    }

    var hasPendingHighPriorityBulk: Bool {
        condition.lock()
        defer { condition.unlock() }
        guard !isClosed else { return false }
        if !expressP0Queue.isEmpty { return true }
        if let p = inFlightPriority, p <= .p1FastLane { return true }
        for sid in rrOrder {
            if let state = streamQueues[sid],
               !state.isSuspended,
               state.frames.contains(where: { $0.priority <= .p1FastLane }) {
                return true
            }
        }
        return false
    }

    var activeBulkFileStreamCount: Int {
        condition.lock()
        defer { condition.unlock() }
        guard !isClosed else { return 0 }
        let now = ProcessInfo.processInfo.systemUptime
        var activeStreams = Set<UInt16>()
        if let inFlightSid = inFlightStreamId, inFlightSid >= Self.fileStreamIdThreshold {
            activeStreams.insert(inFlightSid)
        }
        for (sid, state) in streamQueues where sid >= Self.fileStreamIdThreshold {
            guard !state.isSuspended else { continue }
            if !state.frames.isEmpty || (state.lastActivityUptime > 0 && now - state.lastActivityUptime <= 0.75) {
                activeStreams.insert(sid)
            }
        }
        return activeStreams.count
    }

    @discardableResult
    func enqueue(_ frame: PeerBulkFrame) -> PeerBulkEnqueueResult {
        condition.lock()
        guard !isClosed else {
            condition.unlock()
            return .disconnected
        }

        // 0x26 FileStreamManifest 为独立元信息帧，无 chunk 顺序依赖，直接走 P0 快轨防阻塞 statQueue
        if frame.msgType == .fileStreamManifest {
            expressP0Queue.append(frame)
            condition.broadcast()
            condition.unlock()
            return .enqueued
        }

        let sid = frame.streamId
        var state = streamQueues[sid] ?? StreamQueueState()
        if state.isSuspended {
            condition.unlock()
            return .suspended
        }

        let startGen = state.purgeGeneration
        let limit: Int?
        if sid >= Self.fileStreamIdThreshold && frame.msgType == .fileChunkData {
            limit = maxQueuedFramesPerStream
        } else if sid > 0 && sid < Self.fileStreamIdThreshold && frame.msgType == .clipboardBlobChunk {
            limit = Self.defaultClipboardBlobMaxQueuedFrames
        } else {
            limit = nil
        }

        if let limit {
            while !isClosed {
                let current = streamQueues[sid] ?? state
                if current.isSuspended {
                    condition.unlock()
                    return .suspended
                }
                if current.purgeGeneration != startGen {
                    condition.unlock()
                    return .purged
                }
                if current.frames.count < limit {
                    break
                }
                condition.wait()
            }
            guard !isClosed else {
                condition.unlock()
                return .disconnected
            }
            state = streamQueues[sid] ?? state
            if state.isSuspended {
                condition.unlock()
                return .suspended
            }
            if state.purgeGeneration != startGen {
                condition.unlock()
                return .purged
            }
        }

        state.frames.append(frame)
        if sid >= Self.fileStreamIdThreshold {
            state.lastActivityUptime = ProcessInfo.processInfo.systemUptime
        }
        streamQueues[sid] = state
        if !rrOrder.contains(sid) {
            rrOrder.append(sid)
        }
        condition.broadcast()
        condition.unlock()
        return .enqueued
    }

    /// 取消或清理流：立即撤回该流所有尚未写入 socket 的待发帧并唤醒等待额度的发送者。
    func purgeBulkStream(streamId: UInt16) {
        condition.lock()
        expressP0Queue.removeAll { $0.streamId == streamId }
        if var state = streamQueues[streamId] {
            state.frames.removeAll()
            state.deficit = 0
            state.isSuspended = false
            state.purgeGeneration &+= 1
            state.lastActivityUptime = 0
            streamQueues[streamId] = state
        }
        rrOrder.removeAll { $0 == streamId }
        condition.broadcast()
        condition.unlock()
    }

    /// 暂停流：原子挂起该流、撤回并返回尚未写入 socket 的所有待发帧（按原 FIFO 顺序），并唤醒等待额度的发送者。
    @discardableResult
    func suspendBulkStream(streamId: UInt16) -> [PeerBulkFrame] {
        condition.lock()
        var state = streamQueues[streamId] ?? StreamQueueState()
        let removed = state.frames
        state.frames.removeAll()
        state.deficit = 0
        state.isSuspended = true
        state.purgeGeneration &+= 1
        state.lastActivityUptime = 0
        streamQueues[streamId] = state
        rrOrder.removeAll { $0 == streamId }
        condition.broadcast()
        condition.unlock()
        return removed
    }

    /// 恢复被暂停的流，允许继续入队发送。
    func resumeBulkStream(streamId: UInt16) {
        condition.lock()
        if var state = streamQueues[streamId] {
            state.isSuspended = false
            state.deficit = 0
            streamQueues[streamId] = state
        }
        condition.broadcast()
        condition.unlock()
    }

    /// 通道断开时清空所有队列并立即唤醒全部等待者返回 `.disconnected`，绝不死锁。
    func close() {
        condition.lock()
        if isClosed {
            condition.unlock()
            return
        }
        isClosed = true
        expressP0Queue.removeAll()
        streamQueues.removeAll()
        rrOrder.removeAll()
        inFlightPriority = nil
        inFlightStreamId = nil
        condition.broadcast()
        condition.unlock()
    }

    /// 仅供单元测试在 `autoStartWriter == false` 模式下确定性单步出队验证调度顺序。
    func dequeueNextForTesting() -> PeerBulkFrame? {
        condition.lock()
        defer { condition.unlock() }
        guard !isClosed else { return nil }
        let frame = dequeueNextLocked()
        if frame != nil {
            condition.broadcast()
        }
        return frame
    }

    private func startWriterThreadIfNeeded() {
        condition.lock()
        guard !writerStarted, !isClosed else {
            condition.unlock()
            return
        }
        writerStarted = true
        condition.unlock()

        let thread = Thread { [weak self] in
            self?.runWriterLoop()
        }
        thread.name = "com.midisplay.peer.bulk.scheduler"
        thread.qualityOfService = .utility
        thread.start()
    }

    private func runWriterLoop() {
        while true {
            condition.lock()
            var nextFrame: PeerBulkFrame?
            while !isClosed {
                if let candidate = dequeueNextLocked() {
                    nextFrame = candidate
                    inFlightPriority = candidate.priority
                    inFlightStreamId = candidate.streamId
                    // 出队释放了单流额度，立即唤醒可能等待背压的发送者
                    condition.broadcast()
                    break
                }
                condition.wait()
            }
            if isClosed {
                condition.unlock()
                return
            }
            condition.unlock()

            guard let frame = nextFrame else { continue }
            let ok = writeHandler(frame)

            condition.lock()
            inFlightPriority = nil
            inFlightStreamId = nil
            if !ok {
                isClosed = true
                expressP0Queue.removeAll()
                streamQueues.removeAll()
                rrOrder.removeAll()
                condition.broadcast()
                condition.unlock()
                return
            }
            condition.broadcast()
            condition.unlock()
        }
    }

    private func dequeueNextLocked() -> PeerBulkFrame? {
        if !expressP0Queue.isEmpty {
            return expressP0Queue.removeFirst()
        }

        // 严格优先级：P0 > P1 > P2；同级内 P0 轮询，P1/P2 使用 DRR 加权公平轮询
        if let p0 = dequeueFromTierLocked(.p0Control, useDRR: false) {
            return p0
        }
        if let p1 = dequeueFromTierLocked(.p1FastLane, useDRR: true) {
            return p1
        }
        if let p2 = dequeueFromTierLocked(.p2BulkFair, useDRR: true) {
            return p2
        }
        return nil
    }

    private func dequeueFromTierLocked(_ tier: PeerBulkPriority, useDRR: Bool) -> PeerBulkFrame? {
        let eligible = rrOrder.filter { sid in
            guard let st = streamQueues[sid], !st.isSuspended, let head = st.frames.first else {
                return false
            }
            return head.priority == tier
        }
        guard !eligible.isEmpty else { return nil }

        let startCursor: Int
        switch tier {
        case .p0Control: startCursor = rrCursorP0 % eligible.count
        case .p1FastLane: startCursor = rrCursorP1 % eligible.count
        case .p2BulkFair: startCursor = rrCursorP2 % eligible.count
        }

        let selectedIndex: Int
        if !useDRR || eligible.count == 1 {
            selectedIndex = startCursor
            if useDRR, let sid = eligible.first, var st = streamQueues[sid] {
                st.deficit = 0
                streamQueues[sid] = st
            }
        } else {
            // 真实 DRR：先检查是否已有足够 deficit 的流，否则按轮询为各流补充 quantum 直到某流满足队头帧长度
            var chosen: Int?
            for offset in 0..<eligible.count {
                let idx = (startCursor + offset) % eligible.count
                let sid = eligible[idx]
                guard let st = streamQueues[sid], let head = st.frames.first else { continue }
                let cost = max(1, head.payload.count)
                if st.deficit >= cost {
                    chosen = idx
                    break
                }
            }
            var rounds = 0
            while chosen == nil && rounds < 32 {
                rounds += 1
                for offset in 0..<eligible.count {
                    let idx = (startCursor + offset) % eligible.count
                    let sid = eligible[idx]
                    guard var st = streamQueues[sid], let head = st.frames.first else { continue }
                    let cost = max(1, head.payload.count)
                    let maxCap = max(drrQuantumBytes * 4, cost)
                    st.deficit = min(maxCap, st.deficit + drrQuantumBytes)
                    streamQueues[sid] = st
                    if st.deficit >= cost {
                        chosen = idx
                        break
                    }
                }
            }
            selectedIndex = chosen ?? startCursor
        }

        let chosenSid = eligible[selectedIndex]
        guard var st = streamQueues[chosenSid], !st.frames.isEmpty else { return nil }
        let frame = st.frames.removeFirst()
        if useDRR {
            let cost = max(1, frame.payload.count)
            st.deficit = max(0, st.deficit - cost)
        }
        if st.frames.isEmpty {
            st.deficit = 0
            if frame.msgType == .fileStreamEnd {
                st.lastActivityUptime = 0
            }
            rrOrder.removeAll { $0 == chosenSid }
        }
        streamQueues[chosenSid] = st

        let nextCursor = selectedIndex + 1
        switch tier {
        case .p0Control: rrCursorP0 = nextCursor
        case .p1FastLane: rrCursorP1 = nextCursor
        case .p2BulkFair: rrCursorP2 = nextCursor
        }
        return frame
    }
}

// MARK: - 1.9 阻塞式 poll 自唤醒管道（消除 250ms 轮询空醒，O_NONBLOCK | FD_CLOEXEC）

private final class PeerWakePipe {
    let readFd: Int32
    private var writeFd: Int32
    private let lock = NSLock()

    init?() {
        var fds: [Int32] = [-1, -1]
        guard Darwin.pipe(&fds) == 0 else { return nil }
        for fd in fds {
            let flags = Darwin.fcntl(fd, F_GETFL, 0)
            if flags >= 0 { _ = Darwin.fcntl(fd, F_SETFL, flags | O_NONBLOCK) }
            let fdFlags = Darwin.fcntl(fd, F_GETFD, 0)
            if fdFlags >= 0 { _ = Darwin.fcntl(fd, F_SETFD, fdFlags | FD_CLOEXEC) }
        }
        self.readFd = fds[0]
        self.writeFd = fds[1]
    }

    func signal() {
        lock.lock()
        let wfd = writeFd
        lock.unlock()
        guard wfd >= 0 else { return }
        var byte: UInt8 = 1
        _ = Darwin.write(wfd, &byte, 1)
    }

    func drain() {
        var buf = [UInt8](repeating: 0, count: 16)
        while Darwin.read(readFd, &buf, buf.count) > 0 {}
    }

    deinit {
        lock.lock()
        let wfd = writeFd
        writeFd = -1
        lock.unlock()
        if wfd >= 0 { Darwin.close(wfd) }
        if readFd >= 0 { Darwin.close(readFd) }
    }
}

// MARK: - 2. 握手后 12B 明文二进制帧信道会话（Control / Bulk 复用，兼容 Wave 3 & Wave 4）

final class PeerChannelSession {
    let channel: PeerChannelKind
    let remoteIP: String
    let remoteDialTarget: String
    let boundInterfaceName: String?
    let localInterfaceName: String?
    let localIP: String?
    let localTransportKind: PeerTransportKind
    let isLinkLocal: Bool
    let dialedByUs: Bool
    let connectedAtUptime: TimeInterval
    let peerRecord: TrustedPeerRecord

    private let fd: Int32
    private let wakePipe = PeerWakePipe()
    private let initialTrailingBytes: Data
    private let sendLock = NSLock()
    private let stateLock = NSLock()
    private var sendSeq: UInt32 = 1
    private var _isClosed = false
    private var _hasStartedReading = false
    private var readThread: Thread?
    private var bulkScheduler: PeerBulkScheduler?

    var onFrame: ((PeerFrameHeader, Data) -> Void)?
    /// Control 通道在读线程原地解出 `0x35 KvmClockSync` 后的零抖动微秒回调（不切主线程）
    var onClockSyncReceived: ((PeerKvmClockSyncPacket, Int64) -> Void)?
    var onDisconnected: ((String?) -> Void)?

    init(
        channel: PeerChannelKind,
        remoteIP: String,
        remoteDialTarget: String? = nil,
        boundInterfaceName: String? = nil,
        dialedByUs: Bool = false,
        fd: Int32,
        peerRecord: TrustedPeerRecord,
        initialTrailingBytes: Data = Data()
    ) {
        self.channel = channel
        let strippedRemote = LanScanner.stripIPv4MappedPrefix(remoteIP)
        let (cleanRemote, parsedScope) = LanScanner.splitScopedIP(strippedRemote)
        self.remoteIP = cleanRemote
        let localEndpoint = PeerLinkSystemProbe.localEndpointInfo(forSocketFd: fd)
        let resolvedIface = localEndpoint.interfaceName ?? boundInterfaceName ?? parsedScope
        self.localInterfaceName = resolvedIface
        self.localIP = localEndpoint.localIP
        self.boundInterfaceName = boundInterfaceName ?? parsedScope ?? localEndpoint.interfaceName
        if let explicitTarget = remoteDialTarget, !explicitTarget.isEmpty {
            self.remoteDialTarget = explicitTarget
        } else if LanScanner.isIPv6LinkLocal(cleanRemote), let iface = self.boundInterfaceName, !iface.isEmpty {
            self.remoteDialTarget = "\(cleanRemote)%\(iface)"
        } else {
            self.remoteDialTarget = cleanRemote
        }
        let syncHint = PeerLinkSystemProbe.interfaceTransportKind(forBSDName: resolvedIface)
        self.localTransportKind = PeerLinkDiagnosticsEvaluator.resolveTransportKind(
            localInterfaceName: resolvedIface,
            wifiInterfaceName: nil,
            remoteIP: cleanRemote,
            localInterfaceTransportHint: syncHint
        )
        self.isLinkLocal = PeerLinkDiagnosticsEvaluator.isLinkLocalAddress(localEndpoint.localIP)
            || PeerLinkDiagnosticsEvaluator.isLinkLocalAddress(cleanRemote)
        self.dialedByUs = dialedByUs
        self.connectedAtUptime = ProcessInfo.processInfo.systemUptime
        self.peerRecord = peerRecord
        self.fd = fd
        self.initialTrailingBytes = initialTrailingBytes
        if channel == .bulk {
            self.bulkScheduler = PeerBulkScheduler(autoStartWriter: true) { [weak self] frame in
                guard let self else { return false }
                return self.writeRawFrameDirect(
                    rawMsgType: frame.rawMsgType,
                    flags: frame.flags,
                    streamId: frame.streamId,
                    payload: frame.payload
                )
            }
        }
    }

    func startReading() {
        stateLock.lock()
        guard !_hasStartedReading, !_isClosed else {
            stateLock.unlock()
            return
        }
        _hasStartedReading = true
        let trailing = initialTrailingBytes
        stateLock.unlock()
        startReadLoop(initialBytes: trailing)
    }

    deinit {
        close()
    }

    var isClosed: Bool {
        stateLock.lock()
        defer { stateLock.unlock() }
        return _isClosed
    }

    var hasPendingHighPriorityBulk: Bool {
        bulkScheduler?.hasPendingHighPriorityBulk ?? false
    }

    var activeBulkFileStreamCount: Int {
        bulkScheduler?.activeBulkFileStreamCount ?? 0
    }

    @discardableResult
    func send(
        msgType: PeerMessageType,
        flags: UInt8 = 0,
        streamId: UInt16 = 0,
        payload: Data
    ) -> Bool {
        if channel == .bulk, let scheduler = bulkScheduler {
            let prio = PeerBulkPriority.defaultPriority(for: msgType)
            let frame = PeerBulkFrame(
                msgType: msgType,
                flags: flags,
                streamId: streamId,
                payload: payload,
                priority: prio
            )
            return scheduler.enqueue(frame) == .enqueued
        }
        return writeRawFrameDirect(rawMsgType: msgType.rawValue, flags: flags, streamId: streamId, payload: payload)
    }

    @discardableResult
    func sendBulkScheduled(
        msgType: PeerMessageType,
        flags: UInt8 = 0,
        streamId: UInt16 = 0,
        payload: Data,
        priority: PeerBulkPriority
    ) -> PeerBulkEnqueueResult {
        guard !isClosed else { return .disconnected }
        if channel == .bulk, let scheduler = bulkScheduler {
            let frame = PeerBulkFrame(
                msgType: msgType,
                flags: flags,
                streamId: streamId,
                payload: payload,
                priority: priority
            )
            return scheduler.enqueue(frame)
        }
        let ok = writeRawFrameDirect(rawMsgType: msgType.rawValue, flags: flags, streamId: streamId, payload: payload)
        return ok ? .enqueued : .disconnected
    }

    func purgeBulkStream(streamId: UInt16) {
        bulkScheduler?.purgeBulkStream(streamId: streamId)
    }

    @discardableResult
    func suspendBulkStream(streamId: UInt16) -> [PeerBulkFrame] {
        bulkScheduler?.suspendBulkStream(streamId: streamId) ?? []
    }

    func resumeBulkStream(streamId: UInt16) {
        bulkScheduler?.resumeBulkStream(streamId: streamId)
    }

    @discardableResult
    func send(
        rawMsgType: UInt8,
        flags: UInt8 = 0,
        streamId: UInt16 = 0,
        payload: Data
    ) -> Bool {
        if channel == .bulk,
           let scheduler = bulkScheduler,
           let knownType = PeerMessageType(rawValue: rawMsgType) {
            let frame = PeerBulkFrame(
                msgType: knownType,
                flags: flags,
                streamId: streamId,
                payload: payload,
                priority: PeerBulkPriority.defaultPriority(for: knownType)
            )
            return scheduler.enqueue(frame) == .enqueued
        }
        return writeRawFrameDirect(rawMsgType: rawMsgType, flags: flags, streamId: streamId, payload: payload)
    }

    @discardableResult
    private func writeRawFrameDirect(
        rawMsgType: UInt8,
        flags: UInt8,
        streamId: UInt16,
        payload: Data
    ) -> Bool {
        guard !isClosed else { return false }
        if rawMsgType == PeerMessageType.kvmEdgeGlow.rawValue {
            // A visual preview is expendable. Do not queue behind input,
            // and do not wait for room on a congested Control socket.
            guard sendLock.try() else { return false }
            var pfd = pollfd(fd: fd, events: Int16(POLLOUT), revents: 0)
            guard Darwin.poll(&pfd, 1, 0) == 1, pfd.revents & Int16(POLLOUT) != 0 else {
                sendLock.unlock()
                return false
            }
        } else {
            sendLock.lock()
        }
        defer { sendLock.unlock() }
        guard !isClosed else { return false }
        let seq = sendSeq
        sendSeq = (sendSeq == UInt32.max) ? 1 : (sendSeq &+ 1)
        guard let wire = try? PeerPlaintextFrameCodec.encode(
            msgType: rawMsgType,
            flags: flags,
            streamId: streamId,
            seqLow32: seq,
            payload: payload
        ) else {
            return false
        }
        let ok = PeerSocketHelpers.sendAll(fd: fd, data: wire)
        if !ok {
            close(notifyReason: "send_failed")
        }
        return ok
    }

    @discardableResult
    func sendJSON<T: Encodable>(
        msgType: PeerMessageType,
        flags: UInt8 = 0,
        streamId: UInt16 = 0,
        value: T
    ) -> Bool {
        guard let json = try? JSONEncoder().encode(value) else { return false }
        return send(msgType: msgType, flags: flags, streamId: streamId, payload: json)
    }

    func close(notifyReason: String? = nil) {
        stateLock.lock()
        if _isClosed {
            stateLock.unlock()
            return
        }
        _isClosed = true
        stateLock.unlock()

        bulkScheduler?.close()
        wakePipe?.signal()
        _ = Darwin.shutdown(fd, SHUT_RDWR)
        Darwin.close(fd)
        if let reason = notifyReason {
            onDisconnected?(reason)
        }
    }

    private func startReadLoop(initialBytes: Data) {
        let pipeRef = wakePipe
        let thread = Thread { [weak self] in
            self?.runReadLoop(initialBytes: initialBytes, wakePipe: pipeRef)
        }
        thread.name = "com.midisplay.peer.\(channel.rawValue).reader"
        thread.qualityOfService = (channel == .control) ? .userInteractive : .utility
        readThread = thread
        thread.start()
    }

    /// Control 通道读线程原地处理 `0x35 KvmClockSync`：
    /// - 收到 Ping (kind=0)：立即在当前读线程采样 `t2` / `t3` 并直接写回 Pong (kind=1)，确保 `(t3 - t2) < 20μs`；
    /// - 收到 Pong (kind=1)：立即以 `t4 = recvMonoUs` 通知引擎更新 `PeerClockSync` 16 槽最低 RTT 滤波器。
    private func handleIncomingControlFrameOnReadThread(_ frame: PeerPlaintextWireFrame) {
        if channel == .control && frame.header.msgType == PeerMessageType.kvmClockSync.rawValue {
            let recvMonoUs = PeerClockSync.monotonicNowUs()
            if let pkt = try? PeerKvmClockSyncPacket.decode(frame.payload) {
                if pkt.kind == PeerKvmClockSyncPacket.kindPing {
                    let sendMonoUs = PeerClockSync.monotonicNowUs()
                    let pongPayload = PeerKvmClockSyncPacket.pong(
                        t1MonoUs: pkt.t1MonoUs,
                        t2MonoUs: recvMonoUs,
                        t3MonoUs: sendMonoUs
                    ).encode()
                    _ = writeRawFrameDirect(
                        rawMsgType: PeerMessageType.kvmClockSync.rawValue,
                        flags: 0,
                        streamId: 0,
                        payload: pongPayload
                    )
                }
                onClockSyncReceived?(pkt, recvMonoUs)
            }
        }
        onFrame?(frame.header, frame.payload)
    }

    private func runReadLoop(initialBytes: Data, wakePipe: PeerWakePipe?) {
        var streamDecoder = PeerPlaintextFrameStreamDecoder()
        if !initialBytes.isEmpty {
            do {
                let frames = try streamDecoder.append(initialBytes)
                for frame in frames {
                    handleIncomingControlFrameOnReadThread(frame)
                }
            } catch {
                close(notifyReason: "initial_frame_decode_failed: \(error)")
                return
            }
        }

        let bufSize = (channel == .bulk) ? 65_536 : 16_384
        var buffer = [UInt8](repeating: 0, count: bufSize)

        while !isClosed {
            let prc: Int32
            var sockRevents: Int16 = 0
            if let wakePipe {
                var pfds = [
                    pollfd(fd: fd, events: Int16(POLLIN), revents: 0),
                    pollfd(fd: wakePipe.readFd, events: Int16(POLLIN), revents: 0),
                ]
                prc = Darwin.poll(&pfds, 2, -1)
                sockRevents = pfds[0].revents
                if (pfds[1].revents & Int16(POLLIN)) != 0 {
                    wakePipe.drain()
                    if isClosed { return }
                }
            } else {
                var pfd = pollfd(fd: fd, events: Int16(POLLIN), revents: 0)
                prc = Darwin.poll(&pfd, 1, 250)
                sockRevents = pfd.revents
            }
            if prc == 0 {
                continue
            }
            if prc < 0 {
                if errno == EINTR { continue }
                close(notifyReason: "poll_error_\(errno)")
                return
            }
            if (sockRevents & Int16(POLLERR | POLLNVAL)) != 0 {
                close(notifyReason: "socket_error")
                return
            }
            if (sockRevents & Int16(POLLIN | POLLHUP)) == 0 {
                continue
            }
            let n = Darwin.recv(fd, &buffer, buffer.count, 0)
            if n > 0 {
                do {
                    let frames = try streamDecoder.append(Data(buffer[0..<n]))
                    for frame in frames {
                        handleIncomingControlFrameOnReadThread(frame)
                    }
                } catch {
                    close(notifyReason: "frame_decode_failed: \(error)")
                    return
                }
            } else if n == 0 {
                close(notifyReason: "peer_eof")
                return
            } else if errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK {
                continue
            } else {
                close(notifyReason: "recv_error_\(errno)")
                return
            }
        }
    }
}

// MARK: - 3. 入站首次连接审批请求与双信道 Peer Connection 引擎 v2

struct PendingTrustRequest: Equatable, Identifiable, Sendable {
    let id: String
    let hostId: String
    let hostName: String
    let os: String
    let ip: String
    let receivedAtMs: Int64

    init(
        hostId: String,
        hostName: String,
        os: String,
        ip: String,
        receivedAtMs: Int64 = PeerLayoutEngine.currentEpochMs()
    ) {
        self.id = hostId
        self.hostId = hostId
        self.hostName = hostName
        self.os = os.lowercased()
        self.ip = ip
        self.receivedAtMs = receivedAtMs
    }

    var osDisplayLabel: String {
        os.lowercased() == "windows" ? "Windows" : "macOS"
    }
}

enum PeerLinkStatus: Equatable, Sendable {
    case unpaired
    case disconnected
    case connecting(ip: String)
    case connected(peerName: String, ip: String, bulkReady: Bool)
}

final class PeerConnectionEngine {
    static let pendingTrustHoldTimeoutSeconds: TimeInterval = 30.0

    private final class PendingTrustGate {
        let request: PendingTrustRequest
        let semaphore = DispatchSemaphore(value: 0)
        private let lock = NSLock()
        private var _decision: Bool?

        init(request: PendingTrustRequest) {
            self.request = request
        }

        var decision: Bool? {
            lock.lock()
            defer { lock.unlock() }
            return _decision
        }

        func resolve(approved: Bool) {
            lock.lock()
            guard _decision == nil else {
                lock.unlock()
                return
            }
            _decision = approved
            lock.unlock()
            semaphore.signal()
        }
    }

    let identityStore: PeerIdentityStore

    private let localHostNameProvider: () -> String
    private let requestedCtrlPort: UInt16
    private let requestedBulkPort: UInt16
    private let bindAddress: String?
    private let trustHoldTimeoutSeconds: TimeInterval

    private let stateLock = NSLock()
    private let ioQueue = DispatchQueue(label: "com.midisplay.peer.connection", qos: .userInitiated, attributes: .concurrent)

    private var ctrlListenFd: Int32 = -1
    private var bulkListenFd: Int32 = -1
    private var ctrlAcceptWakePipe: PeerWakePipe?
    private var bulkAcceptWakePipe: PeerWakePipe?
    private(set) var boundCtrlPort: UInt16 = 0
    private(set) var boundBulkPort: UInt16 = 0
    private var isListening = false

    private var controlSession: PeerChannelSession?
    private var controlSessionGeneration: UInt64 = 0
    private var bulkSession: PeerChannelSession?
    private var activeRemoteBulkPort: UInt16 = PeerWireConstants.bulkPort
    private var lastControlActivityMs: Int64 = 0
    private var lastPingTsMs: Int64 = 0
    private var lastPingSentUptime: TimeInterval = 0
    private var bulkDialInFlight: Bool = false
    private var lastBulkDialAttemptUptime: TimeInterval = 0
    private var bulkReadyWaiters: [(Bool) -> Void] = []
    private var heartbeatTimer: DispatchSourceTimer?
    private let heartbeatQueue = DispatchQueue(label: "com.midisplay.peer.heartbeat", qos: .utility)

    /// Soft KVM v2 微秒乒乓时钟同步状态（0x35 KvmClockSync + 心跳能力协商 kvmSymVer >= 2）
    private let clockSyncLock = NSLock()
    private var _clockSync = PeerClockSync()
    private var _peerSupportsSymmetricV2: Bool = false
    private var _clockSyncHighRateActive: Bool = false
    private var _clockSyncBurstRemaining: Int = 0
    private var clockSyncTimer: DispatchSourceTimer?
    private let clockSyncQueue = DispatchQueue(label: "com.midisplay.peer.clocksync", qos: .userInteractive)

    /// 正在主动发起的外拨记录（用于双方同时点“连接”时的双向互拨自动信任）
    private var activeOutboundDialHostIds = Set<String>()
    private var activeOutboundDialIPs = Set<String>()
    private var activePendingGate: PendingTrustGate?

    /// 供 Wave 2 / Wave 3 (剪贴板 & 文件流) / Wave 4 (软 KVM) 挂载的消息处理器，签名 100% 保持兼容
    private var controlHandlers: [UInt8: [(PeerFrameHeader, Data, UInt64) -> Void]] = [:]
    private var bulkHandlers: [UInt8: [(PeerFrameHeader, Data) -> Void]] = [:]

    var onControlFrame: ((PeerFrameHeader, Data) -> Void)?
    var onBulkFrame: ((PeerFrameHeader, Data) -> Void)?
    var onStatusChanged: ((PeerLinkStatus) -> Void)?
    var onPaired: ((TrustedPeerRecord) -> Void)?
    var onControlDisconnected: ((String, String?) -> Void)? // (remoteIp, reason)
    var onBulkDisconnected: ((String, String?) -> Void)?    // (remoteIp, reason)
    var onProbeReceived: ((PeerProbeHello, String) -> Void)? // (probe, remoteIp)
    var onPendingTrustRequestChanged: ((PendingTrustRequest?) -> Void)?
    var onPeerUnpaired: (() -> Void)?
    var onClockSample: ((Int64, Int64, Int64, String) -> Void)? // (t1, t2, t3, peerHostId)
    var onControlRttSample: ((Int) -> Void)? // 单调时钟测得的 Control 往返延迟（ms）
    var onClockSyncUpdated: ((PeerClockSync, Bool) -> Void)? // (clockSyncSnapshot, peerSupportsSymmetricV2)

    init(
        identityStore: PeerIdentityStore,
        localHostNameProvider: @escaping () -> String,
        controlPort: UInt16 = PeerWireConstants.controlPort,
        bulkPort: UInt16 = PeerWireConstants.bulkPort,
        bindAddress: String? = nil,
        trustHoldTimeoutSeconds: TimeInterval = PeerConnectionEngine.pendingTrustHoldTimeoutSeconds
    ) {
        self.identityStore = identityStore
        self.localHostNameProvider = localHostNameProvider
        self.requestedCtrlPort = controlPort
        self.requestedBulkPort = bulkPort
        self.bindAddress = bindAddress
        self.trustHoldTimeoutSeconds = trustHoldTimeoutSeconds
    }

    deinit {
        stop()
    }

    var isControlConnected: Bool {
        stateLock.lock()
        defer { stateLock.unlock() }
        return controlSession != nil && !(controlSession?.isClosed ?? true)
    }

    /// 单调递增的 Control TCP 会话代际（即使静默替换旧连接且 `isControlConnected` 维持 `true`，代际仍会递增，用于触发音频 `0x40` 重握手）。
    var activeControlSessionGeneration: UInt64 {
        stateLock.lock()
        defer { stateLock.unlock() }
        guard controlSession != nil && !(controlSession?.isClosed ?? true) else { return 0 }
        return controlSessionGeneration
    }

    func isActiveControlSession(generation: UInt64, peerHostId: String) -> Bool {
        stateLock.lock()
        defer { stateLock.unlock() }
        guard let session = controlSession, !session.isClosed else { return false }
        return generation != 0 && generation == controlSessionGeneration && session.peerRecord.peerHostId == peerHostId
    }

    var isBulkConnected: Bool {
        stateLock.lock()
        defer { stateLock.unlock() }
        return bulkSession != nil && !(bulkSession?.isClosed ?? true)
    }

    var activeControlRemoteIP: String? {
        stateLock.lock()
        defer { stateLock.unlock() }
        return controlSession?.remoteIP
    }

    var activeControlDialTarget: String? {
        stateLock.lock()
        defer { stateLock.unlock() }
        return controlSession?.remoteDialTarget
    }

    var activeControlBoundInterface: String? {
        stateLock.lock()
        defer { stateLock.unlock() }
        return controlSession?.boundInterfaceName
    }

    var activeControlLocalInterface: String? {
        stateLock.lock()
        defer { stateLock.unlock() }
        return controlSession?.localInterfaceName
    }

    var activeControlLocalIP: String? {
        stateLock.lock()
        defer { stateLock.unlock() }
        return controlSession?.localIP
    }

    var activeControlLocalTransport: PeerTransportKind {
        stateLock.lock()
        defer { stateLock.unlock() }
        return controlSession?.localTransportKind ?? .unknown
    }

    var activeControlIsLinkLocal: Bool {
        stateLock.lock()
        defer { stateLock.unlock() }
        return controlSession?.isLinkLocal ?? false
    }

    var isActiveControlHeartbeatHealthy: Bool {
        stateLock.lock()
        let ctrl = controlSession
        let lastAct = lastControlActivityMs
        stateLock.unlock()
        guard let ctrl, !ctrl.isClosed else { return false }
        if lastAct <= 0 { return true }
        return (PeerLayoutEngine.currentEpochMs() - lastAct) <= 5500
    }

    var clockSyncSnapshot: PeerClockSync {
        clockSyncLock.lock()
        defer { clockSyncLock.unlock() }
        return _clockSync
    }

    var peerSupportsSymmetricV2: Bool {
        clockSyncLock.lock()
        defer { clockSyncLock.unlock() }
        return _peerSupportsSymmetricV2
    }

    /// 触发 `8 × 25ms` 快速收敛突发采样（建连协商 `kvmSymVer >= 2` 或切入合体态时调用）。
    func triggerClockSyncWarmupBurst() {
        clockSyncQueue.async { [weak self] in
            guard let self else { return }
            self.clockSyncLock.lock()
            let supported = self._peerSupportsSymmetricV2
            if supported {
                self._clockSyncBurstRemaining = 8
            }
            self.clockSyncLock.unlock()
            guard supported, self.isControlConnected else { return }
            self.rescheduleClockSyncTimerLockedOnQueue(delayMs: 0)
        }
    }

    /// 切换时钟同步稳态巡航频率：合体激活态 `250ms` 周期（并触发 `8 × 25ms` 快速收敛），独立 `Locked` 态 `2000ms` 周期。
    func setClockSyncHighRate(_ pooledActive: Bool) {
        clockSyncQueue.async { [weak self] in
            guard let self else { return }
            self.clockSyncLock.lock()
            let wasHighRate = self._clockSyncHighRateActive
            self._clockSyncHighRateActive = pooledActive
            let supported = self._peerSupportsSymmetricV2
            if pooledActive && !wasHighRate && supported {
                self._clockSyncBurstRemaining = 8
            }
            self.clockSyncLock.unlock()
            guard supported, self.isControlConnected else { return }
            if pooledActive && !wasHighRate {
                self.rescheduleClockSyncTimerLockedOnQueue(delayMs: 0)
            } else {
                let nextMs = pooledActive ? 250 : 2000
                self.rescheduleClockSyncTimerLockedOnQueue(delayMs: nextMs)
            }
        }
    }

    var currentPendingTrustRequest: PendingTrustRequest? {
        stateLock.lock()
        defer { stateLock.unlock() }
        return activePendingGate?.request
    }

    var currentStatus: PeerLinkStatus {
        stateLock.lock()
        let ctrl = controlSession
        let bulk = bulkSession
        stateLock.unlock()

        if let ctrl, !ctrl.isClosed {
            return .connected(
                peerName: ctrl.peerRecord.peerHostName,
                ip: ctrl.remoteIP,
                bulkReady: bulk != nil && !(bulk?.isClosed ?? true)
            )
        }
        return identityStore.pairedPeer == nil ? .unpaired : .disconnected
    }

    // MARK: - 生命周期（监听 Control 49528 & Bulk 49529）

    func startListeners() throws {
        stateLock.lock()
        if isListening {
            stateLock.unlock()
            return
        }
        stateLock.unlock()

        let ctrl = try PeerSocketHelpers.createTcpListener(
            port: requestedCtrlPort,
            bindAddress: bindAddress,
            noDelay: true,
            bufferSize: nil
        )
        let bulk: (fd: Int32, boundPort: UInt16)
        do {
            bulk = try PeerSocketHelpers.createTcpListener(
                port: requestedBulkPort,
                bindAddress: bindAddress,
                noDelay: false,
                bufferSize: PeerSocketHelpers.bulkSocketBufferBytes
            )
        } catch {
            Darwin.close(ctrl.fd)
            throw error
        }

        let ctrlWake = PeerWakePipe()
        let bulkWake = PeerWakePipe()
        stateLock.lock()
        ctrlListenFd = ctrl.fd
        boundCtrlPort = ctrl.boundPort
        bulkListenFd = bulk.fd
        boundBulkPort = bulk.boundPort
        ctrlAcceptWakePipe = ctrlWake
        bulkAcceptWakePipe = bulkWake
        isListening = true
        stateLock.unlock()

        startAcceptLoop(listenFd: ctrl.fd, channel: .control, wakePipe: ctrlWake)
        startAcceptLoop(listenFd: bulk.fd, channel: .bulk, wakePipe: bulkWake)
        startHeartbeatTimer()

        AppLogger.shared.info(
            "PeerConnectionEngine v2 监听就绪: control=:\(ctrl.boundPort) bulk=:\(bulk.boundPort)",
            category: .peer
        )
    }

    func stop() {
        stateLock.lock()
        isListening = false
        let cFd = ctrlListenFd
        let bFd = bulkListenFd
        ctrlListenFd = -1
        bulkListenFd = -1
        let cWake = ctrlAcceptWakePipe
        let bWake = bulkAcceptWakePipe
        ctrlAcceptWakePipe = nil
        bulkAcceptWakePipe = nil
        let ctrl = controlSession
        let bulk = bulkSession
        controlSession = nil
        bulkSession = nil
        let pending = activePendingGate
        activePendingGate = nil
        stateLock.unlock()

        cWake?.signal()
        bWake?.signal()
        pending?.resolve(approved: false)

        heartbeatQueue.sync {
            heartbeatTimer?.cancel()
            heartbeatTimer = nil
        }
        stopClockSyncTimerAndReset()

        if cFd >= 0 {
            _ = Darwin.shutdown(cFd, SHUT_RDWR)
            Darwin.close(cFd)
        }
        if bFd >= 0 {
            _ = Darwin.shutdown(bFd, SHUT_RDWR)
            Darwin.close(bFd)
        }
        ctrl?.close()
        bulk?.close()
        resolveBulkWaiters(false)
    }

    func disconnectActiveSessions() {
        stateLock.lock()
        let ctrl = controlSession
        let bulk = bulkSession
        controlSession = nil
        bulkSession = nil
        bulkDialInFlight = false
        stateLock.unlock()

        ctrl?.close()
        bulk?.close()
        stopClockSyncTimerAndReset()
        resolveBulkWaiters(false)
        notifyStatusChanged()
    }

    /// 仅关闭 Bulk 信道（保持 Control 在线），用于测试 Bulk 意外断开后的自动自愈与按需补连。
    func closeBulkSessionOnly(reason: String = "manual_drop") {
        stateLock.lock()
        let bulk = bulkSession
        stateLock.unlock()
        bulk?.close(notifyReason: reason)
    }

    /// 主动解除配对：若控制信道在线则先发送 `0x03 PeerUnpairNotify` 通知对端同步清除信任记录，再关闭双信道。
    func sendUnpairNotifyAndDisconnect() {
        _ = sendControlJSON(
            msgType: .peerUnpairNotify,
            value: PeerUnpairNotifyPacket(hostId: identityStore.hostId)
        )
        disconnectActiveSessions()
    }

    // MARK: - 入站首次连接审批操作（允许 / 拒绝）

    func approvePendingTrustRequest() {
        stateLock.lock()
        let gate = activePendingGate
        stateLock.unlock()
        gate?.resolve(approved: true)
    }

    func rejectPendingTrustRequest() {
        stateLock.lock()
        let gate = activePendingGate
        stateLock.unlock()
        gate?.resolve(approved: false)
    }

    // MARK: - 扩展消息处理器注册（Wave 2 / 3 / 4，签名保持 100% 不变）

    func registerControlHandler(for msgType: PeerMessageType, handler: @escaping (PeerFrameHeader, Data) -> Void) {
        registerSessionControlHandler(for: msgType) { header, payload, _ in handler(header, payload) }
    }

    /// 锁内随帧捕获会话代次，防止热重连后将旧 Hello 的能力误认为来自新对端。
    func registerSessionControlHandler(
        for msgType: PeerMessageType, handler: @escaping (PeerFrameHeader, Data, UInt64) -> Void
    ) {
        stateLock.lock()
        controlHandlers[msgType.rawValue, default: []].append(handler)
        stateLock.unlock()
    }

    func registerBulkHandler(for msgType: PeerMessageType, handler: @escaping (PeerFrameHeader, Data) -> Void) {
        stateLock.lock()
        bulkHandlers[msgType.rawValue, default: []].append(handler)
        stateLock.unlock()
    }

    // MARK: - 发送 API（签名保持 100% 不变）

    @discardableResult
    func sendControl(
        msgType: PeerMessageType,
        flags: UInt8 = 0,
        streamId: UInt16 = 0,
        payload: Data
    ) -> Bool {
        stateLock.lock()
        let session = controlSession
        stateLock.unlock()
        guard let session else { return false }
        return session.send(msgType: msgType, flags: flags, streamId: streamId, payload: payload)
    }

    @discardableResult
    func sendControlJSON<T: Encodable>(
        msgType: PeerMessageType,
        flags: UInt8 = 0,
        streamId: UInt16 = 0,
        value: T
    ) -> Bool {
        stateLock.lock()
        let session = controlSession
        stateLock.unlock()
        guard let session else { return false }
        return session.sendJSON(msgType: msgType, flags: flags, streamId: streamId, value: value)
    }

    func sendEdgeGlow(_ packet: KvmEdgeGlowPacket, requiringGeneration generation: UInt64) {
        stateLock.lock()
        let session = generation != 0 && controlSessionGeneration == generation ? controlSession : nil
        stateLock.unlock()
        guard let session, let payload = packet.encode() else { return }
        _ = session.send(msgType: .kvmEdgeGlow, payload: payload)
    }

    /// 能力协商仅对当前已认证会话有效，不向尚未交换 Hello 的替代会话发送新消息。
    func sendControlJSON<T: Encodable>(msgType: PeerMessageType, value: T, requiringGeneration generation: UInt64) -> Bool {
        stateLock.lock()
        let session = generation != 0 && controlSessionGeneration == generation ? controlSession : nil
        stateLock.unlock()
        guard let session else { return false }
        return session.sendJSON(msgType: msgType, flags: 0, streamId: 0, value: value)
    }

    @discardableResult
    func sendBulk(
        msgType: PeerMessageType,
        flags: UInt8 = 0,
        streamId: UInt16 = 0,
        payload: Data
    ) -> Bool {
        sendBulk(
            msgType: msgType,
            flags: flags,
            streamId: streamId,
            payload: payload,
            priority: PeerBulkPriority.defaultPriority(for: msgType)
        )
    }

    @discardableResult
    func sendBulk(
        msgType: PeerMessageType,
        flags: UInt8 = 0,
        streamId: UInt16 = 0,
        payload: Data,
        priority: PeerBulkPriority
    ) -> Bool {
        sendBulkScheduled(
            msgType: msgType,
            flags: flags,
            streamId: streamId,
            payload: payload,
            priority: priority
        ) == .enqueued
    }

    @discardableResult
    func sendBulkScheduled(
        msgType: PeerMessageType,
        flags: UInt8 = 0,
        streamId: UInt16 = 0,
        payload: Data,
        priority: PeerBulkPriority
    ) -> PeerBulkEnqueueResult {
        stateLock.lock()
        let session = bulkSession
        stateLock.unlock()
        guard let session else { return .disconnected }
        return session.sendBulkScheduled(
            msgType: msgType,
            flags: flags,
            streamId: streamId,
            payload: payload,
            priority: priority
        )
    }

    @discardableResult
    func sendBulkJSON<T: Encodable>(
        msgType: PeerMessageType,
        flags: UInt8 = 0,
        streamId: UInt16 = 0,
        value: T,
        priority: PeerBulkPriority = .p0Control
    ) -> Bool {
        guard let json = try? JSONEncoder().encode(value) else { return false }
        return sendBulk(msgType: msgType, flags: flags, streamId: streamId, payload: json, priority: priority)
    }

    func purgeBulkStream(streamId: UInt16) {
        stateLock.lock()
        let session = bulkSession
        stateLock.unlock()
        session?.purgeBulkStream(streamId: streamId)
    }

    @discardableResult
    func suspendBulkStream(streamId: UInt16) -> [PeerBulkFrame] {
        stateLock.lock()
        let session = bulkSession
        stateLock.unlock()
        return session?.suspendBulkStream(streamId: streamId) ?? []
    }

    func resumeBulkStream(streamId: UInt16) {
        stateLock.lock()
        let session = bulkSession
        stateLock.unlock()
        session?.resumeBulkStream(streamId: streamId)
    }

    var hasPendingHighPriorityBulk: Bool {
        stateLock.lock()
        let session = bulkSession
        stateLock.unlock()
        return session?.hasPendingHighPriorityBulk ?? false
    }

    var activeBulkFileStreamCount: Int {
        stateLock.lock()
        let session = bulkSession
        stateLock.unlock()
        return session?.activeBulkFileStreamCount ?? 0
    }

    // MARK: - 无码一键连接 / 自动重连（"MDH2" `client_hello` -> `server_hello`）

    func connect(
        ip: String,
        ctrlPort: UInt16 = PeerWireConstants.controlPort,
        bulkPort: UInt16 = PeerWireConstants.bulkPort,
        expectedHostId: String? = nil,
        boundInterfaceName: String? = nil,
        connectTimeoutMs: Int = 3000,
        handshakeTimeoutMs: Int = 32_000,
        suppressConnectingStatus: Bool = false,
        completion: ((Result<TrustedPeerRecord, Error>) -> Void)? = nil
    ) {
        let stripped = LanScanner.stripIPv4MappedPrefix(ip)
        let (cleanDisplayIP, parsedScope) = LanScanner.splitScopedIP(stripped)
        let effectiveBoundIface = (boundInterfaceName?.isEmpty == false) ? boundInterfaceName : parsedScope
        let dialTarget: String
        if LanScanner.isIPv6LinkLocal(cleanDisplayIP),
           parsedScope == nil,
           let iface = effectiveBoundIface,
           !iface.isEmpty {
            dialTarget = "\(cleanDisplayIP)%\(iface)"
        } else {
            dialTarget = stripped
        }

        if !suppressConnectingStatus && !isControlConnected {
            onStatusChanged?(.connecting(ip: cleanDisplayIP))
        }

        ioQueue.async { [weak self] in
            guard let self else { return }
            self.markOutboundDial(hostId: expectedHostId, ip: cleanDisplayIP, active: true)
            defer {
                self.markOutboundDial(hostId: expectedHostId, ip: cleanDisplayIP, active: false)
            }

            do {
                let (session, record) = try self.performClientHandshake(
                    ip: dialTarget,
                    port: ctrlPort,
                    channel: .control,
                    boundInterfaceName: effectiveBoundIface,
                    connectTimeoutMs: connectTimeoutMs,
                    handshakeTimeoutMs: handshakeTimeoutMs
                )
                let wasAlreadyTrusted = (self.identityStore.pairedPeer?.peerHostId == record.peerHostId)
                if !wasAlreadyTrusted
                    || self.identityStore.pairedPeer?.peerHostName != record.peerHostName
                    || self.identityStore.pairedPeer?.peerOs != record.peerOs {
                    self.identityStore.savePairedPeer(record)
                }
                self.installSession(session, remoteBulkPort: bulkPort)
                if !wasAlreadyTrusted {
                    self.onPaired?(record)
                }
                self.maybeRedialBulkIfNeeded(forceImmediate: true)
                completion?(.success(record))
            } catch {
                if !suppressConnectingStatus && !self.isControlConnected {
                    self.notifyStatusChanged()
                }
                completion?(.failure(error))
            }
        }
    }

    /// 确保 Bulk 数据通道已连通：若已连通立刻回调 `true`；若 Control 在线但 Bulk 缺失/断开则立即触发按需补连并等待就绪。
    func ensureBulkConnected(timeoutMs: Int = 1800, completion: @escaping (Bool) -> Void) {
        let alreadyReady: Bool
        let ctrlAlive: Bool
        let guardedCompletion: (Bool) -> Void

        let finishLock = NSLock()
        var didFinish = false
        guardedCompletion = { ok in
            finishLock.lock()
            if didFinish {
                finishLock.unlock()
                return
            }
            didFinish = true
            finishLock.unlock()
            completion(ok)
        }

        stateLock.lock()
        alreadyReady = (bulkSession != nil && !(bulkSession?.isClosed ?? true))
        ctrlAlive = (controlSession != nil && !(controlSession?.isClosed ?? true))
        if !alreadyReady && ctrlAlive {
            bulkReadyWaiters.append(guardedCompletion)
        }
        stateLock.unlock()

        if alreadyReady {
            guardedCompletion(true)
            return
        }
        if !ctrlAlive {
            guardedCompletion(false)
            return
        }

        maybeRedialBulkIfNeeded(forceImmediate: true)

        let boundedTimeoutMs = max(250, timeoutMs)
        ioQueue.asyncAfter(deadline: .now() + .milliseconds(boundedTimeoutMs)) { [weak self] in
            let readyNow = self?.isBulkConnected ?? false
            guardedCompletion(readyNow)
        }
    }

    private func resolveBulkWaiters(_ ready: Bool) {
        stateLock.lock()
        let waiters = bulkReadyWaiters
        bulkReadyWaiters.removeAll()
        stateLock.unlock()
        for waiter in waiters {
            waiter(ready)
        }
    }

    /// 当 Control 在线但 Bulk 缺失、关闭或与升轨后的 Control 介质不一致时自动补拨 Bulk 通道。
    private func maybeRedialBulkIfNeeded(forceImmediate: Bool = false) {
        let now = ProcessInfo.processInfo.systemUptime
        var dialTarget: String = ""
        var dialPort: UInt16 = PeerWireConstants.bulkPort
        var boundIface: String?
        var alreadyHealthy = false

        stateLock.lock()
        guard let ctrl = controlSession, !ctrl.isClosed else {
            stateLock.unlock()
            resolveBulkWaiters(false)
            return
        }

        let bulkMissing = (bulkSession == nil || (bulkSession?.isClosed ?? true))
        let bulkMismatched: Bool
        if let bulk = bulkSession, !bulk.isClosed {
            let ipDiffers = (bulk.remoteIP != ctrl.remoteIP)
            let ifaceDiffers = (ctrl.localInterfaceName != nil
                && bulk.localInterfaceName != nil
                && bulk.localInterfaceName != ctrl.localInterfaceName)
            bulkMismatched = ctrl.dialedByUs && (ipDiffers || ifaceDiffers)
        } else {
            bulkMismatched = false
        }

        if !bulkMissing && !bulkMismatched {
            alreadyHealthy = true
            stateLock.unlock()
            resolveBulkWaiters(true)
            return
        }

        if bulkDialInFlight {
            stateLock.unlock()
            return
        }

        if !forceImmediate {
            // 若 Control 由对端拨入，先给对端 3.5s 主动建 Bulk 窗口，超时未到则由本端兜底补拨
            if !ctrl.dialedByUs && (now - ctrl.connectedAtUptime) < 3.5 {
                stateLock.unlock()
                return
            }
            if (now - lastBulkDialAttemptUptime) < 2.0 {
                stateLock.unlock()
                return
            }
        }

        bulkDialInFlight = true
        lastBulkDialAttemptUptime = now
        dialTarget = ctrl.remoteDialTarget
        dialPort = activeRemoteBulkPort > 0 ? activeRemoteBulkPort : PeerWireConstants.bulkPort
        boundIface = ctrl.boundInterfaceName ?? ctrl.localInterfaceName
        stateLock.unlock()

        guard !alreadyHealthy, dialPort > 0, !dialTarget.isEmpty else {
            stateLock.lock()
            bulkDialInFlight = false
            stateLock.unlock()
            return
        }

        let connectTimeout = forceImmediate ? 1500 : 2500
        let handshakeTimeout = forceImmediate ? 3000 : 5000
        ioQueue.async { [weak self] in
            guard let self else { return }
            do {
                let (session, _) = try self.performClientHandshake(
                    ip: dialTarget,
                    port: dialPort,
                    channel: .bulk,
                    boundInterfaceName: boundIface,
                    connectTimeoutMs: connectTimeout,
                    handshakeTimeoutMs: handshakeTimeout
                )
                self.stateLock.lock()
                self.bulkDialInFlight = false
                self.stateLock.unlock()
                self.installSession(session, remoteBulkPort: dialPort)
                AppLogger.shared.info(
                    "Peer Bulk 通道已建立: \(dialTarget):\(dialPort) (iface=\(boundIface ?? "-"))",
                    category: .peer
                )
            } catch {
                self.stateLock.lock()
                self.bulkDialInFlight = false
                let readyNow = (self.bulkSession != nil && !(self.bulkSession?.isClosed ?? true))
                let hasWaiters = !self.bulkReadyWaiters.isEmpty
                self.stateLock.unlock()
                AppLogger.shared.warning("Peer Bulk 通道挂载失败 (\(dialTarget):\(dialPort)): \(error)", category: .peer)
                if readyNow {
                    self.resolveBulkWaiters(true)
                } else if forceImmediate || hasWaiters {
                    self.resolveBulkWaiters(false)
                }
            }
        }
    }

    private func performClientHandshake(
        ip: String,
        port: UInt16,
        channel: PeerChannelKind,
        boundInterfaceName: String? = nil,
        connectTimeoutMs: Int,
        handshakeTimeoutMs: Int
    ) throws -> (PeerChannelSession, TrustedPeerRecord) {
        let fd = try PeerSocketHelpers.connectTcp(
            ip: ip,
            port: port,
            timeoutMs: connectTimeoutMs,
            noDelay: channel == .control,
            bufferSize: channel == .bulk ? PeerSocketHelpers.bulkSocketBufferBytes : nil,
            boundInterfaceName: boundInterfaceName
        )
        do {
            let t1 = PeerLayoutEngine.currentEpochMs()
            let hello = PeerClientHello(
                channel: channel,
                hostId: identityStore.hostId,
                hostName: localHostNameProvider(),
                os: "macos",
                clientTsMs: t1
            )
            let helloBytes = try PeerHandshakeFraming.encode(hello)
            guard PeerSocketHelpers.sendAll(fd: fd, data: helloBytes) else {
                throw PeerSocketError.ioFailed("send client_hello failed")
            }

            var decoder = PeerHandshakeFrameDecoder()
            let serverHelloData = try PeerSocketHelpers.readHandshakeFrame(
                fd: fd,
                decoder: &decoder,
                timeoutMs: handshakeTimeoutMs
            )
            let t3 = PeerLayoutEngine.currentEpochMs()
            let serverHello = try JSONDecoder().decode(PeerServerHello.self, from: serverHelloData)
            guard serverHello.type == "server_hello" else {
                throw PeerCryptoError.invalidHandshakeMessage("expected server_hello")
            }
            guard serverHello.ok else {
                throw PeerCryptoError.handshakeRejected(serverHello.error ?? "rejected")
            }
            guard let serverHostId = serverHello.hostId, !serverHostId.isEmpty else {
                throw PeerCryptoError.invalidHandshakeMessage("missing hostId in server_hello")
            }

            if channel == .control, let serverTs = serverHello.serverTsMs {
                let echoTs = serverHello.clientTsEchoMs ?? t1
                onClockSample?(echoTs, serverTs, t3, serverHostId)
            }

            let (cleanIP, _) = LanScanner.splitScopedIP(LanScanner.stripIPv4MappedPrefix(ip))
            let record = TrustedPeerRecord(
                peerHostId: serverHostId,
                peerHostName: serverHello.hostName ?? cleanIP,
                peerOs: serverHello.os ?? "windows",
                pairedAtMs: t3
            )
            let trailing = decoder.drainRemainingBytes()
            let session = PeerChannelSession(
                channel: channel,
                remoteIP: cleanIP,
                remoteDialTarget: ip,
                boundInterfaceName: boundInterfaceName,
                dialedByUs: true,
                fd: fd,
                peerRecord: record,
                initialTrailingBytes: trailing
            )
            return (session, record)
        } catch {
            Darwin.close(fd)
            throw error
        }
    }

    // MARK: - 服务端接入循环与 "MDH2" 探测/无码握手审批

    private func startAcceptLoop(listenFd: Int32, channel: PeerChannelKind, wakePipe: PeerWakePipe?) {
        let thread = Thread { [weak self] in
            self?.runAcceptLoop(listenFd: listenFd, channel: channel, wakePipe: wakePipe)
        }
        thread.name = "com.midisplay.peer.\(channel.rawValue).accept"
        thread.qualityOfService = .utility
        thread.start()
    }

    private func runAcceptLoop(listenFd: Int32, channel: PeerChannelKind, wakePipe: PeerWakePipe?) {
        while true {
            stateLock.lock()
            let running = isListening
            stateLock.unlock()
            guard running else { break }

            let prc: Int32
            var listenRevents: Int16 = 0
            if let wakePipe {
                var pfds = [
                    pollfd(fd: listenFd, events: Int16(POLLIN), revents: 0),
                    pollfd(fd: wakePipe.readFd, events: Int16(POLLIN), revents: 0),
                ]
                prc = Darwin.poll(&pfds, 2, -1)
                listenRevents = pfds[0].revents
                if (pfds[1].revents & Int16(POLLIN)) != 0 {
                    wakePipe.drain()
                    continue
                }
            } else {
                var pfd = pollfd(fd: listenFd, events: Int16(POLLIN), revents: 0)
                prc = Darwin.poll(&pfd, 1, 250)
                listenRevents = pfd.revents
            }
            if prc == 0 { continue }
            if prc < 0 {
                if errno == EINTR { continue }
                break
            }
            if (listenRevents & Int16(POLLERR | POLLNVAL | POLLHUP)) != 0 {
                break
            }
            if (listenRevents & Int16(POLLIN)) == 0 {
                continue
            }

            var clientAddr = sockaddr_storage()
            var clientLen = socklen_t(MemoryLayout<sockaddr_storage>.size)
            let clientFd = withUnsafeMutablePointer(to: &clientAddr) { ptr in
                ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { saPtr in
                    Darwin.accept(listenFd, saPtr, &clientLen)
                }
            }
            if clientFd < 0 {
                if errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK { continue }
                break
            }

            let remote = PeerSocketHelpers.extractRemoteAddress(from: clientAddr)
            let isIPv6 = (clientAddr.ss_family == sa_family_t(AF_INET6)) && !remote.displayIP.contains(".")
            PeerSocketHelpers.configureTcpSocket(
                clientFd,
                noDelay: channel == .control,
                bufferSize: channel == .bulk ? PeerSocketHelpers.bulkSocketBufferBytes : nil,
                isIPv6: isIPv6
            )

            ioQueue.async { [weak self] in
                self?.handleIncomingSocket(
                    fd: clientFd,
                    remoteDisplayIP: remote.displayIP,
                    remoteDialTarget: remote.dialTarget,
                    scopeInterface: remote.scopeInterface,
                    channel: channel
                )
            }
        }
    }

    private func handleIncomingSocket(
        fd: Int32,
        remoteDisplayIP: String,
        remoteDialTarget: String,
        scopeInterface: String?,
        channel: PeerChannelKind
    ) {
        do {
            var decoder = PeerHandshakeFrameDecoder()
            let firstData = try PeerSocketHelpers.readHandshakeFrame(fd: fd, decoder: &decoder, timeoutMs: 5000)
            let probeType = try JSONDecoder().decode(PeerHandshakeTypeProbe.self, from: firstData)

            // 1. 主动子网扫描 probe_hello -> 双向发现并回复 probe_ack
            if probeType.type == "probe_hello" && channel == .control {
                let probe = try JSONDecoder().decode(PeerProbeHello.self, from: firstData)
                if probe.v == PeerWireConstants.protocolVersion,
                   !probe.hostId.isEmpty,
                   probe.hostId != identityStore.hostId {
                    onProbeReceived?(probe, remoteDialTarget)
                    let ack = PeerProbeAck(
                        ok: true,
                        hostId: identityStore.hostId,
                        hostName: localHostNameProvider(),
                        os: "macos",
                        ctrlPort: boundCtrlPort > 0 ? boundCtrlPort : PeerWireConstants.controlPort,
                        bulkPort: boundBulkPort > 0 ? boundBulkPort : PeerWireConstants.bulkPort,
                        tsMs: PeerLayoutEngine.currentEpochMs()
                    )
                    if let ackBytes = try? PeerHandshakeFraming.encode(ack) {
                        _ = PeerSocketHelpers.sendAll(fd: fd, data: ackBytes)
                    }
                }
                Darwin.close(fd)
                return
            }

            // 2. 会话连接 client_hello（control / bulk）
            guard probeType.type == "client_hello" else {
                sendRejectedServerHello(fd: fd, error: "invalid_hello")
                Darwin.close(fd)
                return
            }

            let hello = try JSONDecoder().decode(PeerClientHello.self, from: firstData)
            guard hello.v == PeerWireConstants.protocolVersion,
                  hello.channel == channel.rawValue,
                  !hello.hostId.isEmpty,
                  hello.hostId != identityStore.hostId else {
                sendRejectedServerHello(fd: fd, error: "invalid_hello")
                Darwin.close(fd)
                return
            }

            let existingTrusted = identityStore.pairedPeer
            let isAlreadyTrusted = (existingTrusted?.peerHostId == hello.hostId)
            let isMutualDial = isCurrentlyDialing(hostId: hello.hostId, ip: remoteDisplayIP)
            var newlyPaired = false

            if isAlreadyTrusted {
                // 已信任主机直接放行
            } else if isMutualDial && channel == .control {
                // 双方同时点击「连接」自动信任
                newlyPaired = true
            } else if channel == .control {
                // 首次入站连接：弹审批并保活控制 socket 最多 30s 等待用户点击「允许/拒绝」
                let approved = waitForUserTrustApproval(hello: hello, remoteIP: remoteDisplayIP, fd: fd)
                guard approved else {
                    sendRejectedServerHello(fd: fd, error: "rejected")
                    Darwin.close(fd)
                    return
                }
                newlyPaired = true
            } else {
                // 未信任主机不允许直连 bulk
                sendRejectedServerHello(fd: fd, error: "untrusted")
                Darwin.close(fd)
                return
            }

            let nowMs = PeerLayoutEngine.currentEpochMs()
            let record = TrustedPeerRecord(
                peerHostId: hello.hostId,
                peerHostName: hello.hostName,
                peerOs: hello.os,
                pairedAtMs: existingTrusted?.pairedAtMs ?? nowMs
            )

            if newlyPaired
                || existingTrusted?.peerHostName != record.peerHostName
                || existingTrusted?.peerOs != record.peerOs {
                identityStore.savePairedPeer(record)
            }

            let serverHello = PeerServerHello.accepted(
                hostId: identityStore.hostId,
                hostName: localHostNameProvider(),
                os: "macos",
                clientTsEchoMs: hello.clientTsMs,
                serverTsMs: PeerLayoutEngine.currentEpochMs()
            )
            let serverHelloBytes = try PeerHandshakeFraming.encode(serverHello)
            guard PeerSocketHelpers.sendAll(fd: fd, data: serverHelloBytes) else {
                Darwin.close(fd)
                return
            }

            let trailing = decoder.drainRemainingBytes()
            let session = PeerChannelSession(
                channel: channel,
                remoteIP: remoteDisplayIP,
                remoteDialTarget: remoteDialTarget,
                boundInterfaceName: scopeInterface,
                fd: fd,
                peerRecord: record,
                initialTrailingBytes: trailing
            )
            installSession(session, remoteBulkPort: activeRemoteBulkPort)
            if newlyPaired {
                onPaired?(record)
            }
        } catch {
            AppLogger.shared.warning("Peer 入站 \(channel.rawValue) 握手失败 (\(remoteDisplayIP)): \(error)", category: .peer)
            Darwin.close(fd)
        }
    }

    private func waitForUserTrustApproval(hello: PeerClientHello, remoteIP: String, fd: Int32) -> Bool {
        let request = PendingTrustRequest(
            hostId: hello.hostId,
            hostName: hello.hostName,
            os: hello.os,
            ip: remoteIP
        )
        let gate = PendingTrustGate(request: request)

        stateLock.lock()
        let previous = activePendingGate
        activePendingGate = gate
        stateLock.unlock()

        previous?.resolve(approved: false)
        onPendingTrustRequestChanged?(request)

        let deadline = Date().addingTimeInterval(trustHoldTimeoutSeconds)
        var approved = false
        while Date() < deadline {
            if gate.semaphore.wait(timeout: .now() + 0.25) == .success {
                approved = (gate.decision == true)
                break
            }
            // 若对端提前主动断开 TCP，立即释放审批状态
            var pfd = pollfd(fd: fd, events: Int16(POLLIN | POLLHUP | POLLERR), revents: 0)
            let prc = Darwin.poll(&pfd, 1, 0)
            if prc > 0 && (pfd.revents & Int16(POLLHUP | POLLERR | POLLNVAL)) != 0 {
                break
            }
            if prc > 0 && (pfd.revents & Int16(POLLIN)) != 0 {
                var peekByte: UInt8 = 0
                let peekRc = Darwin.recv(fd, &peekByte, 1, MSG_PEEK)
                if peekRc == 0 {
                    break
                }
            }
        }

        stateLock.lock()
        if activePendingGate === gate {
            activePendingGate = nil
            stateLock.unlock()
            onPendingTrustRequestChanged?(nil)
        } else {
            stateLock.unlock()
        }

        return approved
    }

    private func sendRejectedServerHello(fd: Int32, error: String) {
        let reject = PeerServerHello.rejected(error: error)
        if let bytes = try? PeerHandshakeFraming.encode(reject) {
            _ = PeerSocketHelpers.sendAll(fd: fd, data: bytes)
        }
    }

    private func markOutboundDial(hostId: String?, ip: String, active: Bool) {
        stateLock.lock()
        if active {
            if let hostId, !hostId.isEmpty {
                activeOutboundDialHostIds.insert(hostId)
            }
            activeOutboundDialIPs.insert(ip)
        } else {
            if let hostId, !hostId.isEmpty {
                activeOutboundDialHostIds.remove(hostId)
            }
            activeOutboundDialIPs.remove(ip)
        }
        stateLock.unlock()
    }

    private func isCurrentlyDialing(hostId: String, ip: String) -> Bool {
        stateLock.lock()
        defer { stateLock.unlock() }
        return activeOutboundDialHostIds.contains(hostId) || activeOutboundDialIPs.contains(ip)
    }

    // MARK: - 会话安装、帧分发与心跳监测

    private func installSession(_ session: PeerChannelSession, remoteBulkPort: UInt16) {
        var oldSession: PeerChannelSession?
        let nowMs = PeerLayoutEngine.currentEpochMs()

        session.onFrame = { [weak self, weak session] header, payload in
            guard let session else { return }
            self?.dispatchIncomingFrame(
                from: session,
                header: header,
                payload: payload
            )
        }
        if session.channel == .control {
            session.onClockSyncReceived = { [weak self] pkt, recvMonoUs in
                self?.handleIncomingClockSyncOnReadThread(pkt, recvMonoUs: recvMonoUs)
            }
        }
        session.onDisconnected = { [weak self, weak session] reason in
            guard let session else { return }
            self?.handleSessionDisconnected(session: session, reason: reason)
        }

        stateLock.lock()
        switch session.channel {
        case .control:
            oldSession = controlSession
            controlSession = session
            controlSessionGeneration &+= 1
            activeRemoteBulkPort = remoteBulkPort
            lastControlActivityMs = nowMs
        case .bulk:
            oldSession = bulkSession
            bulkSession = session
        }
        stateLock.unlock()

        if session.channel == .control {
            resetClockSyncForNewSession()
        }

        oldSession?.onDisconnected = nil
        oldSession?.close()
        // Publish the new session before the reader can deliver a buffered
        // Hello. Otherwise the first copy can wait on a Hello we already saw.
        notifyStatusChanged()
        session.startReading()
        if session.channel == .control {
            // 建连后立即发一帧携带 kvmSymVer=2 的心跳以在首个 RTT 内完成 v2 能力协商并启动 8×25ms 突发采样
            sendInitialV2Heartbeat(on: session)
        }
        if session.channel == .bulk {
            resolveBulkWaiters(true)
        }
    }

    private func handleSessionDisconnected(session: PeerChannelSession, reason: String?) {
        var wasActiveControl = false
        var wasActiveBulk = false
        var bulkToClose: PeerChannelSession?

        stateLock.lock()
        switch session.channel {
        case .control:
            if controlSession === session {
                controlSession = nil
                wasActiveControl = true
                bulkToClose = bulkSession
                bulkSession = nil
            }
        case .bulk:
            if bulkSession === session {
                bulkSession = nil
                wasActiveBulk = true
            }
        }
        stateLock.unlock()

        bulkToClose?.onDisconnected = nil
        bulkToClose?.close()
        notifyStatusChanged()

        if wasActiveControl {
            stopClockSyncTimerAndReset()
            resolveBulkWaiters(false)
            onControlDisconnected?(session.remoteIP, reason)
        }
        if wasActiveBulk || bulkToClose != nil {
            onBulkDisconnected?(session.remoteIP, reason)
        }
        // Control 仍健康但 Bulk 意外断开：300ms 后自动自愈补拨 Bulk
        if wasActiveBulk && !wasActiveControl && isControlConnected {
            ioQueue.asyncAfter(deadline: .now() + .milliseconds(300)) { [weak self] in
                self?.maybeRedialBulkIfNeeded(forceImmediate: false)
            }
        }
    }

    private func dispatchIncomingFrame(
        from session: PeerChannelSession,
        header: PeerFrameHeader,
        payload: Data
    ) {
        if session.channel == .control {
            let peerHostId = session.peerRecord.peerHostId
            let nowMs = PeerLayoutEngine.currentEpochMs()
            stateLock.lock()
            guard controlSession === session else { stateLock.unlock(); return }
            lastControlActivityMs = nowMs
            let handlers = controlHandlers[header.msgType] ?? []
            let generation = controlSessionGeneration
            stateLock.unlock()

            if header.msgType == PeerMessageType.heartbeatPing.rawValue {
                let t2MonoUs = PeerClockSync.monotonicNowUs()
                if let ping = try? JSONDecoder().decode(PeerHeartbeatPacket.self, from: payload) {
                    if (ping.kvmSymVer ?? 0) >= 2 {
                        markPeerSupportsSymmetricV2()
                    }
                    let t3MonoUs = PeerClockSync.monotonicNowUs()
                    _ = sendControlJSON(
                        msgType: .heartbeatPong,
                        value: PeerHeartbeatPacket(
                            tsMs: PeerLayoutEngine.currentEpochMs(),
                            echoTsMs: ping.tsMs,
                            kvmSymVer: 2,
                            t1MonoUs: ping.t1MonoUs,
                            t2MonoUs: ping.t1MonoUs != nil ? t2MonoUs : nil,
                            t3MonoUs: ping.t1MonoUs != nil ? t3MonoUs : nil
                        )
                    )
                } else {
                    _ = sendControlJSON(
                        msgType: .heartbeatPong,
                        value: PeerHeartbeatPacket(
                            tsMs: PeerLayoutEngine.currentEpochMs(),
                            kvmSymVer: 2
                        )
                    )
                }
            } else if header.msgType == PeerMessageType.heartbeatPong.rawValue {
                let t4MonoUs = PeerClockSync.monotonicNowUs()
                if let pong = try? JSONDecoder().decode(PeerHeartbeatPacket.self, from: payload) {
                    if (pong.kvmSymVer ?? 0) >= 2 {
                        markPeerSupportsSymmetricV2()
                    }
                    if let t1Us = pong.t1MonoUs,
                       let t2Us = pong.t2MonoUs,
                       let t3Us = pong.t3MonoUs {
                        recordClockSyncPongSample(t1: t1Us, t2: t2Us, t3: t3Us, t4: t4MonoUs)
                    }
                    if let echoTs = pong.echoTsMs {
                        onClockSample?(echoTs, pong.tsMs, nowMs, peerHostId)
                        var measuredRttMs: Int?
                        stateLock.lock()
                        if echoTs == lastPingTsMs && lastPingSentUptime > 0 {
                            let elapsedMs = (ProcessInfo.processInfo.systemUptime - lastPingSentUptime) * 1000.0
                            if elapsedMs >= 0 && elapsedMs <= 5000 {
                                measuredRttMs = Int(elapsedMs.rounded())
                            }
                            lastPingSentUptime = 0
                        }
                        stateLock.unlock()
                        if let measuredRttMs {
                            onControlRttSample?(measuredRttMs)
                        }
                    }
                }
            } else if header.msgType == PeerMessageType.peerUnpairNotify.rawValue {
                if let notify = try? JSONDecoder().decode(PeerUnpairNotifyPacket.self, from: payload),
                   notify.hostId == peerHostId || notify.hostId.isEmpty {
                    onPeerUnpaired?()
                    disconnectActiveSessions()
                    return
                }
            }

            for handler in handlers {
                handler(header, payload, generation)
            }
            onControlFrame?(header, payload)
        } else {
            stateLock.lock()
            guard bulkSession === session else { stateLock.unlock(); return }
            let handlers = bulkHandlers[header.msgType] ?? []
            stateLock.unlock()

            for handler in handlers {
                handler(header, payload)
            }
            onBulkFrame?(header, payload)
        }
    }

    private func startHeartbeatTimer() {
        heartbeatQueue.sync {
            heartbeatTimer?.cancel()
            let timer = DispatchSource.makeTimerSource(queue: heartbeatQueue)
            timer.schedule(deadline: .now() + .seconds(2), repeating: .seconds(2), leeway: .milliseconds(100))
            timer.setEventHandler { [weak self] in
                self?.tickHeartbeat()
            }
            timer.resume()
            heartbeatTimer = timer
        }
    }

    private func tickHeartbeat() {
        stateLock.lock()
        let ctrl = controlSession
        let lastAct = lastControlActivityMs
        stateLock.unlock()

        guard let ctrl, !ctrl.isClosed else { return }
        let nowMs = PeerLayoutEngine.currentEpochMs()
        if lastAct > 0 && (nowMs - lastAct) > 5500 {
            AppLogger.shared.warning("Peer Control 心跳超时 (>5.5s)，主动断开触发故障转移", category: .peer)
            ctrl.close(notifyReason: "heartbeat_timeout")
            return
        }
        stateLock.lock()
        lastPingTsMs = nowMs
        lastPingSentUptime = ProcessInfo.processInfo.systemUptime
        stateLock.unlock()
        _ = ctrl.sendJSON(
            msgType: .heartbeatPing,
            value: PeerHeartbeatPacket(
                tsMs: nowMs,
                kvmSymVer: 2,
                t1MonoUs: PeerClockSync.monotonicNowUs()
            )
        )
        maybeRedialBulkIfNeeded(forceImmediate: false)
    }

    // MARK: - 0x35 KvmClockSync 微秒乒乓同步调度

    private func sendInitialV2Heartbeat(on session: PeerChannelSession) {
        let nowMs = PeerLayoutEngine.currentEpochMs()
        stateLock.lock()
        lastPingTsMs = nowMs
        lastPingSentUptime = ProcessInfo.processInfo.systemUptime
        stateLock.unlock()
        _ = session.sendJSON(
            msgType: .heartbeatPing,
            value: PeerHeartbeatPacket(
                tsMs: nowMs,
                kvmSymVer: 2,
                t1MonoUs: PeerClockSync.monotonicNowUs()
            )
        )
    }

    private func handleIncomingClockSyncOnReadThread(_ pkt: PeerKvmClockSyncPacket, recvMonoUs: Int64) {
        markPeerSupportsSymmetricV2()
        if pkt.kind == PeerKvmClockSyncPacket.kindPong {
            recordClockSyncPongSample(
                t1: pkt.t1MonoUs,
                t2: pkt.t2MonoUs,
                t3: pkt.t3MonoUs,
                t4: recvMonoUs
            )
        }
    }

    private func markPeerSupportsSymmetricV2() {
        var becameSupported = false
        var snapshot: PeerClockSync?
        clockSyncLock.lock()
        if !_peerSupportsSymmetricV2 {
            _peerSupportsSymmetricV2 = true
            becameSupported = true
            snapshot = _clockSync
        }
        clockSyncLock.unlock()

        if becameSupported {
            if let snapshot {
                onClockSyncUpdated?(snapshot, true)
            }
            triggerClockSyncWarmupBurst()
        }
    }

    private func recordClockSyncPongSample(t1: Int64, t2: Int64, t3: Int64, t4: Int64) {
        var updatedSnapshot: PeerClockSync?
        var supported = false
        clockSyncLock.lock()
        if _clockSync.recordPong(t1MonoUs: t1, t2MonoUs: t2, t3MonoUs: t3, t4MonoUs: t4) {
            updatedSnapshot = _clockSync
            supported = _peerSupportsSymmetricV2
        }
        clockSyncLock.unlock()

        if let updatedSnapshot {
            onClockSyncUpdated?(updatedSnapshot, supported)
        }
    }

    private func resetClockSyncForNewSession() {
        var snapshot: PeerClockSync
        clockSyncLock.lock()
        _clockSync.reset()
        _peerSupportsSymmetricV2 = false
        _clockSyncBurstRemaining = 0
        snapshot = _clockSync
        clockSyncLock.unlock()
        clockSyncQueue.async { [weak self] in
            self?.clockSyncTimer?.cancel()
            self?.clockSyncTimer = nil
        }
        onClockSyncUpdated?(snapshot, false)
    }

    private func stopClockSyncTimerAndReset() {
        var snapshot: PeerClockSync
        clockSyncLock.lock()
        _clockSync.reset()
        _peerSupportsSymmetricV2 = false
        _clockSyncHighRateActive = false
        _clockSyncBurstRemaining = 0
        snapshot = _clockSync
        clockSyncLock.unlock()
        clockSyncQueue.async { [weak self] in
            self?.clockSyncTimer?.cancel()
            self?.clockSyncTimer = nil
        }
        onClockSyncUpdated?(snapshot, false)
    }

    /// 必须在 `clockSyncQueue` 上调用
    private func rescheduleClockSyncTimerLockedOnQueue(delayMs: Int) {
        clockSyncTimer?.cancel()
        clockSyncTimer = nil
        let timer = DispatchSource.makeTimerSource(queue: clockSyncQueue)
        timer.schedule(
            deadline: .now() + .milliseconds(max(0, delayMs)),
            repeating: .never,
            leeway: .milliseconds(2)
        )
        timer.setEventHandler { [weak self] in
            self?.tickClockSyncOnQueue()
        }
        timer.resume()
        clockSyncTimer = timer
    }

    /// 必须在 `clockSyncQueue` 上调用
    private func tickClockSyncOnQueue() {
        stateLock.lock()
        let ctrl = controlSession
        stateLock.unlock()
        guard let ctrl, !ctrl.isClosed else {
            clockSyncTimer?.cancel()
            clockSyncTimer = nil
            return
        }

        clockSyncLock.lock()
        let supported = _peerSupportsSymmetricV2
        let highRate = _clockSyncHighRateActive
        var nextDelayMs: Int
        if _clockSyncBurstRemaining > 0 {
            _clockSyncBurstRemaining -= 1
            nextDelayMs = _clockSyncBurstRemaining > 0 ? 25 : (highRate ? 250 : 2000)
        } else {
            nextDelayMs = highRate ? 250 : 2000
        }
        clockSyncLock.unlock()

        guard supported else {
            clockSyncTimer?.cancel()
            clockSyncTimer = nil
            return
        }

        let pingPayload = PeerKvmClockSyncPacket.ping(t1MonoUs: PeerClockSync.monotonicNowUs()).encode()
        _ = ctrl.send(msgType: .kvmClockSync, payload: pingPayload)
        rescheduleClockSyncTimerLockedOnQueue(delayMs: nextDelayMs)
    }

    private func notifyStatusChanged() {
        onStatusChanged?(currentStatus)
    }
}
