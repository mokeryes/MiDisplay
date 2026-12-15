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

    static func configureTcpSocket(_ fd: Int32, noDelay: Bool, bufferSize: Int32?) {
        var one: Int32 = 1
        _ = Darwin.setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
        _ = Darwin.setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, socklen_t(MemoryLayout<Int32>.size))
        if noDelay {
            _ = Darwin.setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, socklen_t(MemoryLayout<Int32>.size))
        }
        if var bufSize = bufferSize {
            _ = Darwin.setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &bufSize, socklen_t(MemoryLayout<Int32>.size))
            _ = Darwin.setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &bufSize, socklen_t(MemoryLayout<Int32>.size))
        }
    }

    static func createTcpListener(
        port: UInt16,
        bindAddress: String? = nil,
        noDelay: Bool,
        bufferSize: Int32?
    ) throws -> (fd: Int32, boundPort: UInt16) {
        let fd = Darwin.socket(AF_INET, SOCK_STREAM, 0)
        guard fd >= 0 else {
            throw PeerSocketError.socketCreateFailed(errno)
        }
        var one: Int32 = 1
        _ = Darwin.setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, socklen_t(MemoryLayout<Int32>.size))
        configureTcpSocket(fd, noDelay: noDelay, bufferSize: bufferSize)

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
        guard Darwin.listen(fd, 8) == 0 else {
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

    static func connectTcp(
        ip: String,
        port: UInt16,
        timeoutMs: Int = 3000,
        noDelay: Bool,
        bufferSize: Int32?
    ) throws -> Int32 {
        guard let ipVal = LanScanner.parseIPv4(ip) else {
            throw PeerSocketError.connectFailed(ip, port, EINVAL)
        }
        let fd = Darwin.socket(AF_INET, SOCK_STREAM, 0)
        guard fd >= 0 else {
            throw PeerSocketError.socketCreateFailed(errno)
        }
        configureTcpSocket(fd, noDelay: noDelay, bufferSize: bufferSize)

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
            var pfd = pollfd(fd: fd, events: Int16(POLLOUT), revents: 0)
            let pollRc = Darwin.poll(&pfd, 1, Int32(max(100, timeoutMs)))
            if pollRc == 0 {
                Darwin.close(fd)
                throw PeerSocketError.connectTimedOut(ip, port)
            }
            if pollRc < 0 {
                let err = errno
                Darwin.close(fd)
                throw PeerSocketError.connectFailed(ip, port, err)
            }
            var soErr: Int32 = 0
            var optLen = socklen_t(MemoryLayout<Int32>.size)
            if Darwin.getsockopt(fd, SOL_SOCKET, SO_ERROR, &soErr, &optLen) != 0 || soErr != 0 {
                Darwin.close(fd)
                throw PeerSocketError.connectFailed(ip, port, soErr != 0 ? soErr : errno)
            }
        }

        // 恢复阻塞模式用于简化精确同步握手与发送（读循环仍配合 poll 超时）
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

    /// 同步读取单帧 `"MDH1"` 握手 JSON（带超时），支持粘包残留移交。
    static func readHandshakeFrame(
        fd: Int32,
        decoder: inout PeerHandshakeFrameDecoder,
        timeoutMs: Int = 5000
    ) throws -> Data {
        let deadlineNs = DispatchTime.now().uptimeNanoseconds + UInt64(max(100, timeoutMs)) * 1_000_000
        var chunk = [UInt8](repeating: 0, count: 4096)
        while true {
            let frames = try decoder.append(Data())
            if let first = frames.first {
                return first
            }
            let nowNs = DispatchTime.now().uptimeNanoseconds
            guard nowNs < deadlineNs else {
                throw PeerSocketError.ioFailed("handshake read timed out")
            }
            let remainMs = Int32(min(500, max(1, (deadlineNs - nowNs) / 1_000_000)))
            var pfd = pollfd(fd: fd, events: Int16(POLLIN), revents: 0)
            let prc = Darwin.poll(&pfd, 1, remainMs)
            if prc == 0 { continue }
            if prc < 0 {
                if errno == EINTR { continue }
                throw PeerSocketError.ioFailed("poll errno=\(errno)")
            }
            let n = Darwin.recv(fd, &chunk, chunk.count, 0)
            if n > 0 {
                let decoded = try decoder.append(Data(chunk[0..<n]))
                if let first = decoded.first {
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

// MARK: - 2. 认证后的加密信道会话（Control / Bulk 复用）

final class PeerChannelSession {
    let channel: PeerChannelKind
    let remoteIP: String
    let peerRecord: TrustedPeerRecord

    private let fd: Int32
    private let cipher: PeerFrameCipher
    private let initialTrailingBytes: Data
    private let sendLock = NSLock()
    private let stateLock = NSLock()
    private var _isClosed = false
    private var _hasStartedReading = false
    private var readThread: Thread?

    var onFrame: ((PeerFrameHeader, Data) -> Void)?
    var onDisconnected: ((String?) -> Void)?

    init(
        channel: PeerChannelKind,
        remoteIP: String,
        fd: Int32,
        handshakeResult: PeerHandshakeResult,
        initialTrailingBytes: Data = Data()
    ) {
        self.channel = channel
        self.remoteIP = remoteIP
        self.peerRecord = handshakeResult.peerRecord
        self.fd = fd
        self.cipher = handshakeResult.cipher
        self.initialTrailingBytes = initialTrailingBytes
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

    @discardableResult
    func send(
        msgType: PeerMessageType,
        flags: UInt8 = 0,
        streamId: UInt16 = 0,
        payload: Data
    ) -> Bool {
        send(rawMsgType: msgType.rawValue, flags: flags, streamId: streamId, payload: payload)
    }

    @discardableResult
    func send(
        rawMsgType: UInt8,
        flags: UInt8 = 0,
        streamId: UInt16 = 0,
        payload: Data
    ) -> Bool {
        guard !isClosed else { return false }
        sendLock.lock()
        defer { sendLock.unlock() }
        guard !isClosed else { return false }
        guard let wire = try? cipher.seal(msgType: rawMsgType, flags: flags, streamId: streamId, payload: payload) else {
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

        _ = Darwin.shutdown(fd, SHUT_RDWR)
        Darwin.close(fd)
        if let reason = notifyReason {
            onDisconnected?(reason)
        }
    }

    private func startReadLoop(initialBytes: Data) {
        let thread = Thread { [weak self] in
            self?.runReadLoop(initialBytes: initialBytes)
        }
        thread.name = "com.midisplay.peer.\(channel.rawValue).reader"
        thread.qualityOfService = (channel == .control) ? .userInteractive : .utility
        readThread = thread
        thread.start()
    }

    private func runReadLoop(initialBytes: Data) {
        var streamDecoder = PeerEncryptedFrameStreamDecoder()
        if !initialBytes.isEmpty {
            do {
                let frames = try streamDecoder.append(initialBytes)
                for frame in frames {
                    let plaintext = try cipher.open(frame)
                    onFrame?(frame.header, plaintext)
                }
            } catch {
                close(notifyReason: "initial_decrypt_failed: \(error)")
                return
            }
        }

        let bufSize = (channel == .bulk) ? 65_536 : 16_384
        var buffer = [UInt8](repeating: 0, count: bufSize)

        while !isClosed {
            var pfd = pollfd(fd: fd, events: Int16(POLLIN), revents: 0)
            let prc = Darwin.poll(&pfd, 1, 250)
            if prc == 0 {
                continue
            }
            if prc < 0 {
                if errno == EINTR { continue }
                close(notifyReason: "poll_error_\(errno)")
                return
            }
            if (pfd.revents & Int16(POLLERR | POLLNVAL)) != 0 {
                close(notifyReason: "socket_error")
                return
            }
            let n = Darwin.recv(fd, &buffer, buffer.count, 0)
            if n > 0 {
                do {
                    let frames = try streamDecoder.append(Data(buffer[0..<n]))
                    for frame in frames {
                        let plaintext = try cipher.open(frame)
                        onFrame?(frame.header, plaintext)
                    }
                } catch {
                    close(notifyReason: "frame_decrypt_failed: \(error)")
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

// MARK: - 3. 双信道 Peer Link 引擎（Control 49528 + Bulk 49529 + 握手 + 心跳 + Wave 3/4 扩展钩子）

enum PeerLinkStatus: Equatable, Sendable {
    case unpaired
    case disconnected
    case connecting(ip: String)
    case connected(peerName: String, ip: String, bulkReady: Bool)
}

final class PeerConnectionEngine {
    let identityStore: PeerIdentityStore
    let pairingCodeManager: PeerPairingCodeManager

    private let localHostNameProvider: () -> String
    private let requestedCtrlPort: UInt16
    private let requestedBulkPort: UInt16
    private let bindAddress: String?

    private let stateLock = NSLock()
    private let ioQueue = DispatchQueue(label: "com.midisplay.peer.connection", qos: .userInitiated, attributes: .concurrent)

    private var ctrlListenFd: Int32 = -1
    private var bulkListenFd: Int32 = -1
    private(set) var boundCtrlPort: UInt16 = 0
    private(set) var boundBulkPort: UInt16 = 0
    private var isListening = false

    private var controlSession: PeerChannelSession?
    private var bulkSession: PeerChannelSession?
    private var activeRemoteBulkPort: UInt16 = PeerWireConstants.bulkPort
    private var lastControlActivityMs: Int64 = 0
    private var heartbeatTimer: DispatchSourceTimer?
    private let heartbeatQueue = DispatchQueue(label: "com.midisplay.peer.heartbeat", qos: .utility)

    /// 供 Wave 2 / Wave 3 (剪贴板 & 文件流) / Wave 4 (软 KVM) 挂载的消息处理器，无需修改底层引擎
    private var controlHandlers: [UInt8: [(PeerFrameHeader, Data) -> Void]] = [:]
    private var bulkHandlers: [UInt8: [(PeerFrameHeader, Data) -> Void]] = [:]

    var onControlFrame: ((PeerFrameHeader, Data) -> Void)?
    var onBulkFrame: ((PeerFrameHeader, Data) -> Void)?
    var onStatusChanged: ((PeerLinkStatus) -> Void)?
    var onPaired: ((TrustedPeerRecord) -> Void)?
    var onControlDisconnected: ((String, String?) -> Void)? // (remoteIp, reason)
    var onBulkDisconnected: ((String, String?) -> Void)? // (remoteIp, reason)

    init(
        identityStore: PeerIdentityStore,
        pairingCodeManager: PeerPairingCodeManager = PeerPairingCodeManager(),
        localHostNameProvider: @escaping () -> String,
        controlPort: UInt16 = PeerWireConstants.controlPort,
        bulkPort: UInt16 = PeerWireConstants.bulkPort,
        bindAddress: String? = nil
    ) {
        self.identityStore = identityStore
        self.pairingCodeManager = pairingCodeManager
        self.localHostNameProvider = localHostNameProvider
        self.requestedCtrlPort = controlPort
        self.requestedBulkPort = bulkPort
        self.bindAddress = bindAddress
    }

    deinit {
        stop()
    }

    var isControlConnected: Bool {
        stateLock.lock()
        defer { stateLock.unlock() }
        return controlSession != nil && !(controlSession?.isClosed ?? true)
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

    // MARK: - 生命周期（监听 Control & Bulk 双端口）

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

        stateLock.lock()
        ctrlListenFd = ctrl.fd
        boundCtrlPort = ctrl.boundPort
        bulkListenFd = bulk.fd
        boundBulkPort = bulk.boundPort
        isListening = true
        stateLock.unlock()

        startAcceptLoop(listenFd: ctrl.fd, channel: .control)
        startAcceptLoop(listenFd: bulk.fd, channel: .bulk)
        startHeartbeatTimer()

        AppLogger.shared.info(
            "PeerConnectionEngine 监听就绪: control=:\(ctrl.boundPort) bulk=:\(bulk.boundPort)",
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
        let ctrl = controlSession
        let bulk = bulkSession
        controlSession = nil
        bulkSession = nil
        stateLock.unlock()

        heartbeatQueue.sync {
            heartbeatTimer?.cancel()
            heartbeatTimer = nil
        }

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
    }

    func disconnectActiveSessions() {
        stateLock.lock()
        let ctrl = controlSession
        let bulk = bulkSession
        controlSession = nil
        bulkSession = nil
        stateLock.unlock()

        ctrl?.close()
        bulk?.close()
        notifyStatusChanged()
    }

    // MARK: - 扩展消息处理器注册（Wave 2 / 3 / 4）

    func registerControlHandler(for msgType: PeerMessageType, handler: @escaping (PeerFrameHeader, Data) -> Void) {
        stateLock.lock()
        controlHandlers[msgType.rawValue, default: []].append(handler)
        stateLock.unlock()
    }

    func registerBulkHandler(for msgType: PeerMessageType, handler: @escaping (PeerFrameHeader, Data) -> Void) {
        stateLock.lock()
        bulkHandlers[msgType.rawValue, default: []].append(handler)
        stateLock.unlock()
    }

    // MARK: - 发送 API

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

    @discardableResult
    func sendBulk(
        msgType: PeerMessageType,
        flags: UInt8 = 0,
        streamId: UInt16 = 0,
        payload: Data
    ) -> Bool {
        stateLock.lock()
        let session = bulkSession
        stateLock.unlock()
        guard let session else { return false }
        return session.send(msgType: msgType, flags: flags, streamId: streamId, payload: payload)
    }

    @discardableResult
    func sendBulkJSON<T: Encodable>(
        msgType: PeerMessageType,
        flags: UInt8 = 0,
        streamId: UInt16 = 0,
        value: T
    ) -> Bool {
        stateLock.lock()
        let session = bulkSession
        stateLock.unlock()
        guard let session else { return false }
        return session.sendJSON(msgType: msgType, flags: flags, streamId: streamId, value: value)
    }

    // MARK: - 主动拨号握手（Pair / Resume）

    func connectPair(
        ip: String,
        ctrlPort: UInt16 = PeerWireConstants.controlPort,
        bulkPort: UInt16 = PeerWireConstants.bulkPort,
        sixDigitCode: String,
        timeoutMs: Int = 4000,
        completion: @escaping (Result<TrustedPeerRecord, Error>) -> Void
    ) {
        let cleanedCode = sixDigitCode.filter(\.isNumber)
        guard cleanedCode.count == 6 else {
            completion(.failure(PeerCryptoError.invalidPairingCode))
            return
        }
        onStatusChanged?(.connecting(ip: ip))

        ioQueue.async { [weak self] in
            guard let self else { return }
            do {
                let (session, result) = try self.performClientHandshake(
                    ip: ip,
                    port: ctrlPort,
                    mode: .pair,
                    channel: .control,
                    pairingCode: cleanedCode,
                    expectedPeerIdPubHex: nil,
                    timeoutMs: timeoutMs
                )
                self.identityStore.savePairedPeer(result.peerRecord)
                self.pairingCodeManager.invalidate()
                self.installSession(session, remoteBulkPort: bulkPort)
                self.onPaired?(result.peerRecord)
                self.dialBulkChannelAsync(ip: ip, bulkPort: bulkPort, peerIdPubHex: result.peerRecord.peerIdPubHex)
                completion(.success(result.peerRecord))
            } catch {
                self.notifyStatusChanged()
                completion(.failure(error))
            }
        }
    }

    func connectResume(
        ip: String,
        ctrlPort: UInt16 = PeerWireConstants.controlPort,
        bulkPort: UInt16 = PeerWireConstants.bulkPort,
        timeoutMs: Int = 3500,
        completion: ((Result<TrustedPeerRecord, Error>) -> Void)? = nil
    ) {
        guard let trusted = identityStore.pairedPeer else {
            completion?(.failure(PeerCryptoError.pairingClosedOrUnpaired))
            return
        }
        onStatusChanged?(.connecting(ip: ip))

        ioQueue.async { [weak self] in
            guard let self else { return }
            do {
                let (session, result) = try self.performClientHandshake(
                    ip: ip,
                    port: ctrlPort,
                    mode: .resume,
                    channel: .control,
                    pairingCode: nil,
                    expectedPeerIdPubHex: trusted.peerIdPubHex,
                    timeoutMs: timeoutMs
                )
                // 更新对端最新主机名
                if result.peerRecord.peerHostName != trusted.peerHostName {
                    self.identityStore.savePairedPeer(result.peerRecord)
                }
                self.installSession(session, remoteBulkPort: bulkPort)
                self.dialBulkChannelAsync(ip: ip, bulkPort: bulkPort, peerIdPubHex: trusted.peerIdPubHex)
                completion?(.success(result.peerRecord))
            } catch {
                self.notifyStatusChanged()
                completion?(.failure(error))
            }
        }
    }

    private func dialBulkChannelAsync(ip: String, bulkPort: UInt16, peerIdPubHex: String) {
        guard bulkPort > 0 else { return }
        ioQueue.async { [weak self] in
            guard let self else { return }
            do {
                let (session, _) = try self.performClientHandshake(
                    ip: ip,
                    port: bulkPort,
                    mode: .resume,
                    channel: .bulk,
                    pairingCode: nil,
                    expectedPeerIdPubHex: peerIdPubHex,
                    timeoutMs: 3500
                )
                self.installSession(session, remoteBulkPort: bulkPort)
            } catch {
                AppLogger.shared.warning("Peer Bulk 通道挂载失败 (\(ip):\(bulkPort)): \(error)", category: .peer)
            }
        }
    }

    private func performClientHandshake(
        ip: String,
        port: UInt16,
        mode: PeerHandshakeMode,
        channel: PeerChannelKind,
        pairingCode: String?,
        expectedPeerIdPubHex: String?,
        timeoutMs: Int
    ) throws -> (PeerChannelSession, PeerHandshakeResult) {
        let fd = try PeerSocketHelpers.connectTcp(
            ip: ip,
            port: port,
            timeoutMs: timeoutMs,
            noDelay: channel == .control,
            bufferSize: channel == .bulk ? PeerSocketHelpers.bulkSocketBufferBytes : nil
        )
        do {
            let initiator = PeerHandshakeInitiator(
                mode: mode,
                channel: channel,
                localHostId: identityStore.hostId,
                localHostName: localHostNameProvider(),
                localSigningKey: identityStore.signingPrivateKey,
                pairingCode: pairingCode,
                expectedPeerIdPubHex: expectedPeerIdPubHex
            )

            let helloBytes = try PeerHandshakeFraming.encode(initiator.makeClientHello())
            guard PeerSocketHelpers.sendAll(fd: fd, data: helloBytes) else {
                throw PeerSocketError.ioFailed("send client_hello failed")
            }

            var decoder = PeerHandshakeFrameDecoder()
            let serverHelloData = try PeerSocketHelpers.readHandshakeFrame(fd: fd, decoder: &decoder, timeoutMs: timeoutMs)
            let serverHello = try JSONDecoder().decode(PeerServerHello.self, from: serverHelloData)
            let clientAuth = try initiator.processServerHello(serverHello)

            let authBytes = try PeerHandshakeFraming.encode(clientAuth)
            guard PeerSocketHelpers.sendAll(fd: fd, data: authBytes) else {
                throw PeerSocketError.ioFailed("send client_auth failed")
            }

            let ackData = try PeerSocketHelpers.readHandshakeFrame(fd: fd, decoder: &decoder, timeoutMs: timeoutMs)
            let ack = try JSONDecoder().decode(PeerServerAck.self, from: ackData)
            let result = try initiator.processServerAck(ack)
            let trailing = decoder.drainRemainingBytes()

            let session = PeerChannelSession(
                channel: channel,
                remoteIP: ip,
                fd: fd,
                handshakeResult: result,
                initialTrailingBytes: trailing
            )
            return (session, result)
        } catch {
            Darwin.close(fd)
            throw error
        }
    }

    // MARK: - 服务端接入循环与握手

    private func startAcceptLoop(listenFd: Int32, channel: PeerChannelKind) {
        let thread = Thread { [weak self] in
            self?.runAcceptLoop(listenFd: listenFd, channel: channel)
        }
        thread.name = "com.midisplay.peer.\(channel.rawValue).accept"
        thread.qualityOfService = .utility
        thread.start()
    }

    private func runAcceptLoop(listenFd: Int32, channel: PeerChannelKind) {
        while true {
            stateLock.lock()
            let running = isListening
            stateLock.unlock()
            guard running else { break }

            var pfd = pollfd(fd: listenFd, events: Int16(POLLIN), revents: 0)
            let prc = Darwin.poll(&pfd, 1, 250)
            if prc == 0 { continue }
            if prc < 0 {
                if errno == EINTR { continue }
                break
            }
            if (pfd.revents & Int16(POLLERR | POLLNVAL | POLLHUP)) != 0 {
                break
            }

            var clientAddr = sockaddr_in()
            var clientLen = socklen_t(MemoryLayout<sockaddr_in>.size)
            let clientFd = withUnsafeMutablePointer(to: &clientAddr) { ptr in
                ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { saPtr in
                    Darwin.accept(listenFd, saPtr, &clientLen)
                }
            }
            if clientFd < 0 {
                if errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK { continue }
                break
            }

            let remoteIP = LanScanner.formatIPv4(UInt32(bigEndian: clientAddr.sin_addr.s_addr))
            PeerSocketHelpers.configureTcpSocket(
                clientFd,
                noDelay: channel == .control,
                bufferSize: channel == .bulk ? PeerSocketHelpers.bulkSocketBufferBytes : nil
            )

            ioQueue.async { [weak self] in
                self?.handleIncomingSocket(fd: clientFd, remoteIP: remoteIP, channel: channel)
            }
        }
    }

    private func handleIncomingSocket(fd: Int32, remoteIP: String, channel: PeerChannelKind) {
        do {
            var decoder = PeerHandshakeFrameDecoder()
            let helloData = try PeerSocketHelpers.readHandshakeFrame(fd: fd, decoder: &decoder, timeoutMs: 5000)
            let clientHello = try JSONDecoder().decode(PeerClientHello.self, from: helloData)

            let responder = PeerHandshakeResponder(
                expectedChannel: channel,
                localHostId: identityStore.hostId,
                localHostName: localHostNameProvider(),
                localSigningKey: identityStore.signingPrivateKey,
                activePairingCodeProvider: { [weak self] in self?.pairingCodeManager.activeCodeIfValid() },
                trustedPeerProvider: { [weak self] in self?.identityStore.pairedPeer }
            )

            let serverHello = responder.processClientHello(clientHello)
            let serverHelloBytes = try PeerHandshakeFraming.encode(serverHello)
            guard PeerSocketHelpers.sendAll(fd: fd, data: serverHelloBytes) else {
                Darwin.close(fd)
                return
            }
            guard serverHello.ok else {
                Darwin.close(fd)
                return
            }

            let clientAuthData = try PeerSocketHelpers.readHandshakeFrame(fd: fd, decoder: &decoder, timeoutMs: 5000)
            let clientAuth = try JSONDecoder().decode(PeerClientAuth.self, from: clientAuthData)

            switch responder.processClientAuth(clientAuth) {
            case .failure(let err):
                let rejectAck = PeerServerAck(ok: false, error: err.description)
                if let rejectBytes = try? PeerHandshakeFraming.encode(rejectAck) {
                    _ = PeerSocketHelpers.sendAll(fd: fd, data: rejectBytes)
                }
                Darwin.close(fd)
                return

            case .success(let (ack, result)):
                let ackBytes = try PeerHandshakeFraming.encode(ack)
                guard PeerSocketHelpers.sendAll(fd: fd, data: ackBytes) else {
                    Darwin.close(fd)
                    return
                }
                if result.mode == .pair {
                    identityStore.savePairedPeer(result.peerRecord)
                    pairingCodeManager.invalidate()
                } else if let existing = identityStore.pairedPeer,
                          existing.peerHostName != result.peerRecord.peerHostName {
                    identityStore.savePairedPeer(result.peerRecord)
                }

                let trailing = decoder.drainRemainingBytes()
                let session = PeerChannelSession(
                    channel: channel,
                    remoteIP: remoteIP,
                    fd: fd,
                    handshakeResult: result,
                    initialTrailingBytes: trailing
                )
                installSession(session, remoteBulkPort: activeRemoteBulkPort)
                if result.mode == .pair {
                    onPaired?(result.peerRecord)
                }
            }
        } catch {
            AppLogger.shared.warning("Peer 入站 \(channel.rawValue) 握手失败 (\(remoteIP)): \(error)", category: .peer)
            Darwin.close(fd)
        }
    }

    // MARK: - 会话安装、帧分发与心跳监测

    private func installSession(_ session: PeerChannelSession, remoteBulkPort: UInt16) {
        var oldSession: PeerChannelSession?
        let nowMs = PeerLayoutEngine.currentEpochMs()

        session.onFrame = { [weak self] header, payload in
            self?.dispatchIncomingFrame(channel: session.channel, header: header, payload: payload)
        }
        session.onDisconnected = { [weak self] reason in
            self?.handleSessionDisconnected(session: session, reason: reason)
        }

        stateLock.lock()
        switch session.channel {
        case .control:
            oldSession = controlSession
            controlSession = session
            activeRemoteBulkPort = remoteBulkPort
            lastControlActivityMs = nowMs
        case .bulk:
            oldSession = bulkSession
            bulkSession = session
        }
        stateLock.unlock()

        oldSession?.onDisconnected = nil
        oldSession?.close()
        session.startReading()
        notifyStatusChanged()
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
            onControlDisconnected?(session.remoteIP, reason)
        }
        if wasActiveBulk || bulkToClose != nil {
            onBulkDisconnected?(session.remoteIP, reason)
        }
    }

    private func dispatchIncomingFrame(channel: PeerChannelKind, header: PeerFrameHeader, payload: Data) {
        if channel == .control {
            stateLock.lock()
            lastControlActivityMs = PeerLayoutEngine.currentEpochMs()
            let handlers = controlHandlers[header.msgType] ?? []
            stateLock.unlock()

            if header.msgType == PeerMessageType.heartbeatPing.rawValue {
                if let ping = try? JSONDecoder().decode(PeerHeartbeatPacket.self, from: payload) {
                    _ = sendControlJSON(msgType: .heartbeatPong, value: PeerHeartbeatPacket(tsMs: ping.tsMs))
                } else {
                    _ = sendControlJSON(msgType: .heartbeatPong, value: PeerHeartbeatPacket(tsMs: PeerLayoutEngine.currentEpochMs()))
                }
            }

            for handler in handlers {
                handler(header, payload)
            }
            onControlFrame?(header, payload)
        } else {
            stateLock.lock()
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
        _ = ctrl.sendJSON(msgType: .heartbeatPing, value: PeerHeartbeatPacket(tsMs: nowMs))
    }

    private func notifyStatusChanged() {
        onStatusChanged?(currentStatus)
    }
}
