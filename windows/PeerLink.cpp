#include "PeerLink.h"
#include "LanScanner.h"

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <winsock2.h>
#include <ws2tcpip.h>

#pragma comment(lib, "ws2_32.lib")

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <random>
#include <thread>
#include <unordered_map>

namespace PeerLink
{
    namespace
    {
        uint64_t SteadyNowMs() noexcept
        {
            return static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count());
        }

        int64_t SteadyNowUs() noexcept
        {
            return std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count();
        }

        int64_t EpochNowMs() noexcept
        {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count();
        }

        std::string GenerateUuidV4Fallback()
        {
            std::random_device rd;
            std::array<uint8_t, 16> bytes{};
            for (size_t i = 0; i < bytes.size(); i += 4)
            {
                uint32_t w = rd();
                bytes[i + 0] = static_cast<uint8_t>(w & 0xFFu);
                bytes[i + 1] = static_cast<uint8_t>((w >> 8) & 0xFFu);
                bytes[i + 2] = static_cast<uint8_t>((w >> 16) & 0xFFu);
                bytes[i + 3] = static_cast<uint8_t>((w >> 24) & 0xFFu);
            }
            bytes[6] = static_cast<uint8_t>((bytes[6] & 0x0Fu) | 0x40u);
            bytes[8] = static_cast<uint8_t>((bytes[8] & 0x3Fu) | 0x80u);
            static constexpr char kHex[] = "0123456789abcdef";
            std::string out;
            out.reserve(36);
            for (size_t i = 0; i < bytes.size(); ++i)
            {
                if (i == 4 || i == 6 || i == 8 || i == 10) out.push_back('-');
                out.push_back(kHex[(bytes[i] >> 4) & 0x0Fu]);
                out.push_back(kHex[bytes[i] & 0x0Fu]);
            }
            return out;
        }

        void CloseSocketSafe(SOCKET& s) noexcept
        {
            if (s != INVALID_SOCKET)
            {
                ::shutdown(s, SD_BOTH);
                ::closesocket(s);
                s = INVALID_SOCKET;
            }
        }

        bool SetSocketTimeouts(SOCKET s, DWORD recvMs, DWORD sendMs) noexcept
        {
            ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<char const*>(&recvMs), sizeof(recvMs));
            ::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<char const*>(&sendMs), sizeof(sendMs));
            return true;
        }

        void ConfigureControlSocket(SOCKET s) noexcept
        {
            BOOL nodelay = TRUE;
            ::setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<char const*>(&nodelay), sizeof(nodelay));
            BOOL keepalive = TRUE;
            ::setsockopt(s, SOL_SOCKET, SO_KEEPALIVE, reinterpret_cast<char const*>(&keepalive), sizeof(keepalive));
        }

        void ConfigureBulkSocket(SOCKET s) noexcept
        {
            int bufSize = PeerProtocol::kBulkSocketBufferBytes;
            ::setsockopt(s, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<char const*>(&bufSize), sizeof(bufSize));
            ::setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<char const*>(&bufSize), sizeof(bufSize));
            BOOL keepalive = TRUE;
            ::setsockopt(s, SOL_SOCKET, SO_KEEPALIVE, reinterpret_cast<char const*>(&keepalive), sizeof(keepalive));
        }

        bool SendAll(SOCKET s, uint8_t const* data, size_t len) noexcept
        {
            size_t sent = 0;
            while (sent < len)
            {
                int n = ::send(
                    s,
                    reinterpret_cast<char const*>(data + sent),
                    static_cast<int>(std::min<size_t>(len - sent, 65536)),
                    0);
                if (n <= 0)
                {
                    return false;
                }
                sent += static_cast<size_t>(n);
            }
            return true;
        }

        bool RecvExact(SOCKET s, uint8_t* out, size_t len) noexcept
        {
            size_t got = 0;
            while (got < len)
            {
                int n = ::recv(
                    s,
                    reinterpret_cast<char*>(out + got),
                    static_cast<int>(std::min<size_t>(len - got, 65536)),
                    0);
                if (n <= 0)
                {
                    return false;
                }
                got += static_cast<size_t>(n);
            }
            return true;
        }

        bool SendHandshakeJson(SOCKET s, std::string_view json)
        {
            auto frame = PeerProtocol::EncodeHandshakeFrame(json);
            if (!frame) return false;
            return SendAll(s, frame->data(), frame->size());
        }

        std::optional<std::string> RecvHandshakeJson(SOCKET s)
        {
            uint8_t hdr[8]{};
            if (!RecvExact(s, hdr, 8)) return std::nullopt;
            auto payloadLen = PeerProtocol::DecodeHandshakeFrameLength(hdr, 8);
            if (!payloadLen) return std::nullopt;
            std::string json(*payloadLen, '\0');
            if (!RecvExact(s, reinterpret_cast<uint8_t*>(json.data()), *payloadLen)) return std::nullopt;
            return json;
        }

        SOCKET ConnectTcpWithTimeout(std::string const& ip, uint16_t port, int timeoutMs) noexcept
        {
            SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (s == INVALID_SOCKET) return INVALID_SOCKET;

            u_long nonBlocking = 1;
            ::ioctlsocket(s, FIONBIO, &nonBlocking);

            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_port = ::htons(port);
            if (::inet_pton(AF_INET, ip.c_str(), &addr.sin_addr) != 1)
            {
                ::closesocket(s);
                return INVALID_SOCKET;
            }

            int rc = ::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
            if (rc == SOCKET_ERROR)
            {
                int err = ::WSAGetLastError();
                if (err != WSAEWOULDBLOCK && err != WSAEINPROGRESS)
                {
                    ::closesocket(s);
                    return INVALID_SOCKET;
                }
                fd_set writeSet{};
                fd_set exceptSet{};
                FD_ZERO(&writeSet);
                FD_ZERO(&exceptSet);
                FD_SET(s, &writeSet);
                FD_SET(s, &exceptSet);
                timeval tv{};
                tv.tv_sec = timeoutMs / 1000;
                tv.tv_usec = (timeoutMs % 1000) * 1000;
                int sel = ::select(0, nullptr, &writeSet, &exceptSet, &tv);
                if (sel <= 0 || !FD_ISSET(s, &writeSet) || FD_ISSET(s, &exceptSet))
                {
                    ::closesocket(s);
                    return INVALID_SOCKET;
                }
                int soErr = 0;
                int soLen = sizeof(soErr);
                if (::getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&soErr), &soLen) != 0 || soErr != 0)
                {
                    ::closesocket(s);
                    return INVALID_SOCKET;
                }
            }

            u_long blocking = 0;
            ::ioctlsocket(s, FIONBIO, &blocking);
            return s;
        }

        SOCKET CreateTcpListener(uint16_t port) noexcept
        {
            SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (s == INVALID_SOCKET) return INVALID_SOCKET;

            BOOL reuse = TRUE;
            ::setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<char const*>(&reuse), sizeof(reuse));

            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = INADDR_ANY;
            addr.sin_port = ::htons(port);
            if (::bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0)
            {
                ::closesocket(s);
                return INVALID_SOCKET;
            }
            if (::listen(s, 16) != 0)
            {
                ::closesocket(s);
                return INVALID_SOCKET;
            }
            return s;
        }

        std::string PeerIpFromSockaddr(sockaddr_in const& addr)
        {
            char buf[INET_ADDRSTRLEN]{};
            if (::inet_ntop(AF_INET, &addr.sin_addr, buf, sizeof(buf)))
            {
                return std::string(buf);
            }
            return {};
        }
    } // namespace

    struct Manager::Impl
    {
        struct HostRecord
        {
            std::string hostId;
            std::string hostName;
            std::string os;
            uint64_t firstSeenMs{ 0 };
            uint64_t lastSeenMs{ 0 };
            PeerLayout::EndpointSelector selector;
        };

        struct ActiveChannel
        {
            SOCKET sock{ INVALID_SOCKET };
            std::string peerIp;
            bool isLinkLocal{ false };
            bool isWired{ false };
            std::string localIp;
            TransportKind localTransport{ TransportKind::Unknown };
            uint64_t connectedAtMs{ 0 };
            uint64_t lastActivityMs{ 0 };
            uint64_t generation{ 0 };
            std::atomic<uint32_t> sendSeq{ 0 };
            std::mutex sendLock;
        };

        struct PendingTrustSlot
        {
            PendingTrustRequest request{};
            uint64_t id{ 0 };
            bool decided{ false };
            bool allowed{ false };
            std::condition_variable cv;
        };

        bool wsaReady{ false };
        std::atomic<bool> running{ false };
        std::atomic<bool> scanning{ false };
        mutable std::mutex mutex;

        PeerProtocol::PeerLinkConfig config{};
        std::string localHostName{ "Windows-PC" };
        Callbacks callbacks{};

        // 发现与选路表（30s TTL）
        std::unordered_map<std::string, HostRecord> discovered;
        uint64_t rttSeq{ 0 };
        std::string lastError;
        bool connecting{ false };
        std::string dialingHostId;
        std::string dialingIp;
        uint64_t lastDialAttemptMs{ 0 };

        // 首次来连信任确认槽位（最多持留 30s）
        std::shared_ptr<PendingTrustSlot> pendingTrust;
        uint64_t nextTrustId{ 1 };

        // 权威网络时钟校准器
        mutable PeerLayout::CanonicalClock canonicalClock;

        // 监听套接字
        SOCKET udpSock{ INVALID_SOCKET };
        SOCKET ctrlListenSock{ INVALID_SOCKET };
        SOCKET bulkListenSock{ INVALID_SOCKET };

        // 活跃控制/大文件通道
        std::shared_ptr<ActiveChannel> controlChannel;
        std::shared_ptr<ActiveChannel> bulkChannel;
        uint64_t nextChannelGen{ 1 };

        // 工作线程
        std::thread udpThread;
        std::thread ctrlAcceptThread;
        std::thread bulkAcceptThread;
        std::thread supervisorThread;
        std::thread ctrlReadThread;
        std::thread bulkReadThread;

        void EnsureLocalHostIdLocked()
        {
            if (config.localHostId.empty())
            {
                config.localHostId = GenerateUuidV4Fallback();
            }
        }

        // 将发现的主机（来自 UDP beacon/discover 或 TCP probe_hello/probe_ack）合并进 discovered 表
        bool UpsertDiscoveredLocked(
            std::string const& hostId,
            std::string const& hostName,
            std::string const& os,
            std::string const& ip,
            uint16_t ctrlPort,
            uint16_t bulkPort,
            bool isLinkLocalHint,
            bool isWiredHint,
            uint64_t nowMs,
            bool fromBeacon = false)
        {
            if (hostId.empty() || hostId == config.localHostId || ip.empty())
            {
                return false;
            }
            bool senderLinkLocal = isLinkLocalHint;
            if (auto ipOpt = LanScanner::ParseIPv4(ip))
            {
                senderLinkLocal = LanScanner::IsLinkLocalIPv4(*ipOpt);
            }
            std::string normOs = PeerProtocol::NormalizeOsTag(os);
            bool changed = false;
            auto& rec = discovered[hostId];
            if (rec.hostId.empty())
            {
                rec.hostId = hostId;
                rec.firstSeenMs = nowMs;
                changed = true;
            }
            if (rec.hostName != hostName || rec.os != normOs)
            {
                changed = true;
            }
            rec.hostName = hostName.empty() ? ip : hostName;
            rec.os = normOs;
            rec.lastSeenMs = nowMs;
            rec.selector.UpsertBeacon(
                ip,
                ctrlPort > 0 ? ctrlPort : PeerProtocol::kTcpControlPort,
                bulkPort > 0 ? bulkPort : PeerProtocol::kTcpBulkPort,
                senderLinkLocal,
                isWiredHint || senderLinkLocal,
                nowMs,
                fromBeacon);
            bool switched = false;
            rec.selector.SelectBest(nowMs, &switched);
            return changed || switched;
        }

        StateSnapshot BuildSnapshotUnlocked() const
        {
            StateSnapshot snap{};
            snap.localHostId = config.localHostId;
            snap.localHostName = localHostName;
            snap.paired = config.IsPaired();
            snap.isScanning = scanning.load(std::memory_order_acquire);
            if (snap.paired)
            {
                snap.peerHostId = config.trustedPeer->peerHostId;
                snap.peerHostName = config.trustedPeer->peerHostName;
                snap.peerOs = PeerProtocol::NormalizeOsTag(config.trustedPeer->peerOs);
            }
            snap.controlConnected = (controlChannel != nullptr && controlChannel->sock != INVALID_SOCKET);
            snap.bulkConnected = (bulkChannel != nullptr && bulkChannel->sock != INVALID_SOCKET);
            if (!snap.paired)
            {
                snap.state = connecting ? ConnectionState::Connecting : ConnectionState::Unpaired;
            }
            else if (snap.controlConnected)
            {
                snap.state = ConnectionState::Connected;
                snap.activePeerIp = controlChannel->peerIp;
                snap.activeIsLinkLocal = controlChannel->isLinkLocal;
                snap.activeIsWired = controlChannel->isWired;
                snap.activeLocalIp = controlChannel->localIp;
                snap.activeLocalTransport = controlChannel->localTransport;
            }
            else
            {
                snap.state = connecting ? ConnectionState::Connecting : ConnectionState::Disconnected;
            }

            if (pendingTrust && !pendingTrust->decided)
            {
                snap.pendingTrust = pendingTrust->request;
            }
            snap.lastError = lastError;

            uint64_t nowMs = SteadyNowMs();
            for (auto const& [hid, rec] : discovered)
            {
                if (nowMs > rec.lastSeenMs && (nowMs - rec.lastSeenMs) > PeerProtocol::kDiscoveredHostTtlMs)
                {
                    continue;
                }
                auto activeEp = rec.selector.ActiveEndpoint();
                if (!activeEp)
                {
                    auto all = rec.selector.AllEndpoints();
                    if (!all.empty()) activeEp = all.front();
                }
                if (!activeEp) continue;

                DiscoveredHost dh{};
                dh.hostId = rec.hostId;
                dh.hostName = rec.hostName;
                dh.os = rec.os;
                dh.bestIp = activeEp->ip;
                dh.ctrlPort = activeEp->ctrlPort;
                dh.bulkPort = activeEp->bulkPort;
                dh.isLinkLocal = activeEp->isLinkLocal;
                dh.isWiredHint = activeEp->isWiredHint;
                dh.rttMs = activeEp->hasRttSample
                    ? std::max(0, static_cast<int>(std::lround(activeEp->ewmaRttUs / 1000.0)))
                    : -1;
                dh.lastSeenMs = rec.lastSeenMs;

                if (snap.paired && hid == snap.peerHostId && snap.controlConnected)
                {
                    for (auto const& ep : rec.selector.AllEndpoints())
                    {
                        if (ep.ip == snap.activePeerIp)
                        {
                            // 介质 / Link-Local 以控制通道 socket 的真实网卡为准，此处仅补充 RTT
                            if (ep.hasRttSample)
                            {
                                snap.activeRttMs = std::max(0, static_cast<int>(std::lround(ep.ewmaRttUs / 1000.0)));
                            }
                            break;
                        }
                    }
                }
                snap.discoveredHosts.push_back(std::move(dh));
            }
            std::sort(snap.discoveredHosts.begin(), snap.discoveredHosts.end(),
                [](DiscoveredHost const& a, DiscoveredHost const& b) {
                    if (a.isLinkLocal != b.isLinkLocal) return a.isLinkLocal;
                    if (a.isWiredHint != b.isWiredHint) return a.isWiredHint;
                    return a.hostName < b.hostName;
                });
            return snap;
        }

        void NotifyStateChanged()
        {
            Callbacks cbCopy;
            StateSnapshot snap;
            {
                std::lock_guard<std::mutex> lock(mutex);
                cbCopy.onStateChanged = callbacks.onStateChanged;
                snap = BuildSnapshotUnlocked();
            }
            if (cbCopy.onStateChanged)
            {
                cbCopy.onStateChanged(snap);
            }
        }

        void DropChannel(bool isBulk, uint64_t expectedGen)
        {
            std::shared_ptr<ActiveChannel> dropped;
            std::string failedIp;
            std::string peerHostId;
            {
                std::lock_guard<std::mutex> lock(mutex);
                auto& slot = isBulk ? bulkChannel : controlChannel;
                if (!slot) return;
                if (expectedGen != 0 && slot->generation != expectedGen) return;
                dropped = std::move(slot);
                failedIp = dropped->peerIp;
                if (!isBulk && config.IsPaired())
                {
                    peerHostId = config.trustedPeer->peerHostId;
                }
                if (!isBulk && !peerHostId.empty() && !failedIp.empty())
                {
                    auto it = discovered.find(peerHostId);
                    if (it != discovered.end())
                    {
                        it->second.selector.MarkEndpointFailed(failedIp);
                    }
                }
            }
            if (dropped)
            {
                std::lock_guard<std::mutex> sl(dropped->sendLock);
                CloseSocketSafe(dropped->sock);
            }
            if (!isBulk)
            {
                DropChannel(true, 0);
            }
            NotifyStateChanged();
        }

        void InstallChannel(bool isBulk, SOCKET sock, std::string peerIp)
        {
            auto ch = std::make_shared<ActiveChannel>();
            ch->sock = sock;
            ch->peerIp = peerIp;

            // 读取 socket 真实本机出站 IP，并探测其所在网卡介质（有线 / 无线）
            bool localIsLinkLocal = false;
            {
                sockaddr_in localAddr{};
                int localLen = sizeof(localAddr);
                if (::getsockname(sock, reinterpret_cast<sockaddr*>(&localAddr), &localLen) == 0
                    && localAddr.sin_family == AF_INET)
                {
                    ch->localIp = PeerIpFromSockaddr(localAddr);
                    uint32_t const localIpHost = ::ntohl(localAddr.sin_addr.s_addr);
                    localIsLinkLocal = LanScanner::IsLinkLocalIPv4(localIpHost);
                    switch (LanScanner::ProbeLocalInterfaceTransport(localIpHost))
                    {
                    case LanScanner::LocalInterfaceTransport::Wired: ch->localTransport = TransportKind::Wired; break;
                    case LanScanner::LocalInterfaceTransport::Wifi: ch->localTransport = TransportKind::Wifi; break;
                    default: ch->localTransport = TransportKind::Unknown; break;
                    }
                }
            }
            bool peerIsLinkLocal = false;
            if (auto ipOpt = LanScanner::ParseIPv4(peerIp))
            {
                peerIsLinkLocal = LanScanner::IsLinkLocalIPv4(*ipOpt);
            }
            ch->isLinkLocal = localIsLinkLocal || peerIsLinkLocal;
            ch->isWired = (ch->localTransport == TransportKind::Wired);
            ch->connectedAtMs = SteadyNowMs();
            ch->lastActivityMs = ch->connectedAtMs;

            std::shared_ptr<ActiveChannel> oldChannel;
            std::thread oldThread;
            {
                std::lock_guard<std::mutex> lock(mutex);
                ch->generation = nextChannelGen++;
                auto& slot = isBulk ? bulkChannel : controlChannel;
                oldChannel = std::move(slot);
                slot = ch;
                if (!isBulk)
                {
                    connecting = false;
                    dialingHostId.clear();
                    dialingIp.clear();
                    lastError.clear();
                }
                auto& thr = isBulk ? bulkReadThread : ctrlReadThread;
                oldThread = std::move(thr);
                thr = std::thread([this, isBulk, ch] {
                    ChannelReadLoop(isBulk, ch);
                });
            }

            if (oldChannel)
            {
                std::lock_guard<std::mutex> sl(oldChannel->sendLock);
                CloseSocketSafe(oldChannel->sock);
            }
            if (oldThread.joinable())
            {
                if (oldThread.get_id() == std::this_thread::get_id()) oldThread.detach();
                else oldThread.join();
            }
            NotifyStateChanged();
        }

        // Synergy v2 握手后 12B 大端明文二进制帧发送（无密文、无 GCM Tag）
        bool SendFrameOnChannel(
            std::shared_ptr<ActiveChannel> const& ch,
            PeerProtocol::PeerMessageType msgType,
            uint8_t const* payload,
            size_t payloadLen,
            uint16_t streamId)
        {
            if (!ch) return false;
            std::lock_guard<std::mutex> lock(ch->sendLock);
            if (ch->sock == INVALID_SOCKET) return false;
            uint32_t seq = ch->sendSeq.fetch_add(1, std::memory_order_relaxed) + 1u;
            auto wire = PeerProtocol::EncodePlainFrame(msgType, payload, payloadLen, streamId, seq, 0);
            if (!wire) return false;
            return SendAll(ch->sock, wire->data(), wire->size());
        }

        void ChannelReadLoop(bool isBulk, std::shared_ptr<ActiveChannel> ch)
        {
            SetSocketTimeouts(ch->sock, 500, 2000);
            std::vector<uint8_t> readBuf(isBulk ? 65536u : 8192u);
            PeerProtocol::PlainFrameStreamDecoder decoder;
            std::vector<PeerProtocol::PlainFrame> frames;
            frames.reserve(16);

            bool shouldStop = false;
            while (running.load(std::memory_order_acquire) && !shouldStop)
            {
                int n = ::recv(
                    ch->sock,
                    reinterpret_cast<char*>(readBuf.data()),
                    static_cast<int>(readBuf.size()),
                    0);
                if (n == SOCKET_ERROR)
                {
                    if (::WSAGetLastError() == WSAETIMEDOUT)
                    {
                        // 空闲等待继续循环，由 supervisor 检测心跳超时
                        continue;
                    }
                    break;
                }
                if (n <= 0)
                {
                    break;
                }

                frames.clear();
                if (!decoder.Feed(readBuf.data(), static_cast<size_t>(n), frames))
                {
                    break;
                }
                if (frames.empty())
                {
                    continue;
                }

                ch->lastActivityMs = SteadyNowMs();

                std::function<void(PeerProtocol::PeerMessageType, uint16_t, std::vector<uint8_t> const&)> cb;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    cb = isBulk ? callbacks.onBulkMessage : callbacks.onControlMessage;
                }

                for (auto const& frame : frames)
                {
                    auto const& hdr = frame.header;
                    auto const& payload = frame.payload;

                    if (!isBulk && hdr.msgType == PeerProtocol::PeerMessageType::HeartbeatPing)
                    {
                        std::string pingJson(reinterpret_cast<char const*>(payload.data()), payload.size());
                        auto t1 = PeerProtocol::ParseHeartbeatTsMs(pingJson).value_or(0);
                        std::string reply = PeerProtocol::SerializeHeartbeatPong(EpochNowMs(), t1);
                        SendFrameOnChannel(
                            ch,
                            PeerProtocol::PeerMessageType::HeartbeatPong,
                            reinterpret_cast<uint8_t const*>(reply.data()),
                            reply.size(),
                            0);
                        continue;
                    }
                    if (!isBulk && hdr.msgType == PeerProtocol::PeerMessageType::HeartbeatPong)
                    {
                        std::string pongJson(reinterpret_cast<char const*>(payload.data()), payload.size());
                        if (auto pong = PeerProtocol::ParseHeartbeatPong(pongJson))
                        {
                            if (pong->echoTsMs > 0 && pong->tsMs > 0)
                            {
                                int64_t t3 = EpochNowMs();
                                std::lock_guard<std::mutex> lock(mutex);
                                canonicalClock.RecordSample(pong->echoTsMs, pong->tsMs, t3);
                            }
                        }
                        continue;
                    }
                    if (!isBulk && hdr.msgType == PeerProtocol::PeerMessageType::PeerUnpairNotify)
                    {
                        std::function<void()> unpairCb;
                        {
                            std::lock_guard<std::mutex> lock(mutex);
                            config.trustedPeer.reset();
                            lastError.clear();
                            unpairCb = callbacks.onRemoteUnpaired;
                        }
                        if (unpairCb) unpairCb();
                        shouldStop = true;
                        break;
                    }

                    if (cb)
                    {
                        cb(hdr.msgType, hdr.streamId, payload);
                    }
                }
            }

            DropChannel(isBulk, ch->generation);
        }

        // =====================================================================
        // 服务端接入：处理 "MDH2" probe_hello 或 client_hello (零配对码 + 30s 信任确认)
        // =====================================================================
        void HandleIncomingTcpConnection(SOCKET clientSock, std::string peerIp, bool isBulkListener)
        {
            if (isBulkListener) ConfigureBulkSocket(clientSock);
            else ConfigureControlSocket(clientSock);
            SetSocketTimeouts(clientSock, 5000, 5000);

            auto rawMsg = RecvHandshakeJson(clientSock);
            if (!rawMsg)
            {
                CloseSocketSafe(clientSock);
                return;
            }

            // 1. 主动子网扫描探测包 (probe_hello -> 双向记录 + probe_ack)
            if (!isBulkListener)
            {
                if (auto probe = PeerProtocol::ParseProbeHello(*rawMsg))
                {
                    std::string localId;
                    std::string localName;
                    bool discoveredChanged = false;
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        localId = config.localHostId;
                        localName = localHostName;
                        discoveredChanged = UpsertDiscoveredLocked(
                            probe->hostId,
                            probe->hostName,
                            probe->os,
                            peerIp,
                            probe->ctrlPort,
                            probe->bulkPort,
                            false,
                            false,
                            SteadyNowMs());
                    }

                    PeerProtocol::ProbeAckPacket ack{};
                    ack.v = PeerProtocol::kProtocolVersion;
                    ack.ok = true;
                    ack.hostId = localId;
                    ack.hostName = localName;
                    ack.os = "windows";
                    ack.ctrlPort = PeerProtocol::kTcpControlPort;
                    ack.bulkPort = PeerProtocol::kTcpBulkPort;
                    ack.tsMs = EpochNowMs();
                    SendHandshakeJson(clientSock, PeerProtocol::SerializeProbeAck(ack));
                    CloseSocketSafe(clientSock);
                    if (discoveredChanged) NotifyStateChanged();
                    return;
                }
            }

            // 2. 会话握手 client_hello
            auto chOpt = PeerProtocol::ParseClientHello(*rawMsg);
            if (!chOpt)
            {
                CloseSocketSafe(clientSock);
                return;
            }
            auto const& ch = *chOpt;
            bool const expectedBulk = isBulkListener;
            if ((expectedBulk && ch.channel != "bulk") || (!expectedBulk && ch.channel != "control"))
            {
                PeerProtocol::ServerHelloPacket rej{};
                rej.ok = false;
                rej.error = "channel_mismatch";
                SendHandshakeJson(clientSock, PeerProtocol::SerializeServerHello(rej));
                CloseSocketSafe(clientSock);
                return;
            }

            std::string localIdStr;
            std::string localNameStr;
            bool alreadyTrusted = false;
            bool mutualDial = false;
            std::shared_ptr<PendingTrustSlot> waitSlot;
            {
                std::lock_guard<std::mutex> lock(mutex);
                localIdStr = config.localHostId;
                localNameStr = localHostName;
                if (ch.hostId == localIdStr)
                {
                    CloseSocketSafe(clientSock);
                    return;
                }

                // 同步将对端记入发现表
                UpsertDiscoveredLocked(
                    ch.hostId, ch.hostName, ch.os, peerIp,
                    PeerProtocol::kTcpControlPort, PeerProtocol::kTcpBulkPort,
                    false, false, SteadyNowMs());

                alreadyTrusted = (config.IsPaired() && config.trustedPeer->peerHostId == ch.hostId);
                if (!alreadyTrusted && !isBulkListener)
                {
                    mutualDial = (!dialingHostId.empty() && dialingHostId == ch.hostId)
                        || (!dialingIp.empty() && dialingIp == peerIp);
                }

                if (!alreadyTrusted && !mutualDial)
                {
                    if (isBulkListener)
                    {
                        PeerProtocol::ServerHelloPacket rej{};
                        rej.ok = false;
                        rej.error = "untrusted";
                        rej.hostId = localIdStr;
                        rej.hostName = localNameStr;
                        rej.os = "windows";
                        SendHandshakeJson(clientSock, PeerProtocol::SerializeServerHello(rej));
                        CloseSocketSafe(clientSock);
                        return;
                    }

                    // 若已有旧的待确认槽位，先拒绝旧的避免挂死
                    if (pendingTrust && !pendingTrust->decided)
                    {
                        pendingTrust->decided = true;
                        pendingTrust->allowed = false;
                        pendingTrust->cv.notify_all();
                    }

                    waitSlot = std::make_shared<PendingTrustSlot>();
                    waitSlot->id = nextTrustId++;
                    waitSlot->request.hostId = ch.hostId;
                    waitSlot->request.hostName = ch.hostName.empty() ? peerIp : ch.hostName;
                    waitSlot->request.os = PeerProtocol::NormalizeOsTag(ch.os);
                    waitSlot->request.ip = peerIp;
                    pendingTrust = waitSlot;
                }
            }

            bool newlyTrusted = mutualDial;
            if (waitSlot)
            {
                // 通知 UI 自动弹起信任确认横幅，并在后台持留套接字最多 30s
                NotifyStateChanged();
                std::unique_lock<std::mutex> ul(mutex);
                waitSlot->cv.wait_for(
                    ul,
                    std::chrono::milliseconds(PeerProtocol::kPendingTrustTimeoutMs),
                    [&] { return waitSlot->decided || !running.load(std::memory_order_acquire); });

                bool allowed = waitSlot->decided && waitSlot->allowed && running.load(std::memory_order_acquire);
                if (pendingTrust && pendingTrust->id == waitSlot->id)
                {
                    pendingTrust.reset();
                }
                ul.unlock();

                if (!allowed)
                {
                    PeerProtocol::ServerHelloPacket rej{};
                    rej.ok = false;
                    rej.error = "rejected";
                    rej.hostId = localIdStr;
                    rej.hostName = localNameStr;
                    rej.os = "windows";
                    rej.clientTsEchoMs = ch.clientTsMs;
                    rej.serverTsMs = EpochNowMs();
                    SendHandshakeJson(clientSock, PeerProtocol::SerializeServerHello(rej));
                    CloseSocketSafe(clientSock);
                    NotifyStateChanged();
                    return;
                }
                newlyTrusted = true;
            }

            // 持久化互信记录（首次允许 / 双向同时拨号 / 更新已信主机名）
            if (newlyTrusted || alreadyTrusted)
            {
                PeerProtocol::TrustedPeerRecord rec{};
                rec.peerHostId = ch.hostId;
                rec.peerHostName = ch.hostName.empty() ? peerIp : ch.hostName;
                rec.peerOs = PeerProtocol::NormalizeOsTag(ch.os);
                rec.pairedAtMs = EpochNowMs();

                std::function<void(PeerProtocol::TrustedPeerRecord const&)> pairCb;
                bool shouldNotifyPaired = newlyTrusted;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (alreadyTrusted && config.trustedPeer)
                    {
                        rec.pairedAtMs = config.trustedPeer->pairedAtMs > 0 ? config.trustedPeer->pairedAtMs : rec.pairedAtMs;
                        rec.peerIdPubHex = config.trustedPeer->peerIdPubHex;
                        if (config.trustedPeer->peerHostName != rec.peerHostName || config.trustedPeer->peerOs != rec.peerOs)
                        {
                            config.trustedPeer = rec;
                            shouldNotifyPaired = true;
                        }
                    }
                    else
                    {
                        config.trustedPeer = rec;
                    }
                    lastError.clear();
                    pairCb = callbacks.onPairingSucceeded;
                }
                if (shouldNotifyPaired && pairCb) pairCb(rec);
            }

            PeerProtocol::ServerHelloPacket sh{};
            sh.v = PeerProtocol::kProtocolVersion;
            sh.ok = true;
            sh.hostId = localIdStr;
            sh.hostName = localNameStr;
            sh.os = "windows";
            sh.clientTsEchoMs = ch.clientTsMs;
            sh.serverTsMs = EpochNowMs();
            if (!SendHandshakeJson(clientSock, PeerProtocol::SerializeServerHello(sh)))
            {
                CloseSocketSafe(clientSock);
                return;
            }

            InstallChannel(isBulkListener, clientSock, peerIp);
        }

        // =====================================================================
        // 客户端握手：发起 "MDH2" client_hello -> 等待 server_hello (首次允许最多 32s)
        // =====================================================================
        bool PerformClientHandshake(
            std::string const& ip,
            uint16_t port,
            std::string const& channel,
            bool interactiveFirstConnect,
            std::string* outError = nullptr)
        {
            SOCKET sock = ConnectTcpWithTimeout(ip, port, 2500);
            if (sock == INVALID_SOCKET)
            {
                if (outError) *outError = "connect_failed";
                return false;
            }
            bool isBulk = (channel == "bulk");
            if (isBulk) ConfigureBulkSocket(sock);
            else ConfigureControlSocket(sock);
            // 首次人工点击连接时对端需要最多 30s 弹出确认框，留足 32s 读超时
            DWORD recvTimeoutMs = (!isBulk && interactiveFirstConnect) ? 32000u : 5000u;
            SetSocketTimeouts(sock, recvTimeoutMs, 5000);

            std::string localIdStr;
            std::string localNameStr;
            {
                std::lock_guard<std::mutex> lock(mutex);
                localIdStr = config.localHostId;
                localNameStr = localHostName;
            }

            int64_t t1 = EpochNowMs();
            PeerProtocol::ClientHelloPacket ch{};
            ch.v = PeerProtocol::kProtocolVersion;
            ch.channel = channel;
            ch.hostId = localIdStr;
            ch.hostName = localNameStr;
            ch.os = "windows";
            ch.clientTsMs = t1;

            if (!SendHandshakeJson(sock, PeerProtocol::SerializeClientHello(ch)))
            {
                CloseSocketSafe(sock);
                if (outError) *outError = "send_hello_failed";
                return false;
            }

            auto rawServerHello = RecvHandshakeJson(sock);
            int64_t t3 = EpochNowMs();
            if (!rawServerHello)
            {
                CloseSocketSafe(sock);
                if (outError) *outError = "timeout_or_closed";
                return false;
            }
            auto shOpt = PeerProtocol::ParseServerHello(*rawServerHello);
            if (!shOpt || !shOpt->ok)
            {
                CloseSocketSafe(sock);
                if (outError) *outError = (shOpt && !shOpt->error.empty()) ? shOpt->error : "rejected";
                return false;
            }
            auto const& sh = *shOpt;

            // 记录时钟校准样本
            if (sh.serverTsMs > 0)
            {
                int64_t echoT1 = sh.clientTsEchoMs > 0 ? sh.clientTsEchoMs : t1;
                std::lock_guard<std::mutex> lock(mutex);
                canonicalClock.RecordSample(echoT1, sh.serverTsMs, t3);
            }

            if (!isBulk)
            {
                PeerProtocol::TrustedPeerRecord rec{};
                rec.peerHostId = sh.hostId;
                rec.peerHostName = sh.hostName.empty() ? ip : sh.hostName;
                rec.peerOs = PeerProtocol::NormalizeOsTag(sh.os);
                rec.pairedAtMs = t3;

                std::function<void(PeerProtocol::TrustedPeerRecord const&)> pairCb;
                bool shouldPersist = false;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    UpsertDiscoveredLocked(
                        sh.hostId, rec.peerHostName, rec.peerOs, ip,
                        port, PeerProtocol::kTcpBulkPort, false, false, SteadyNowMs());
                    if (!config.IsPaired()
                        || config.trustedPeer->peerHostId != rec.peerHostId
                        || config.trustedPeer->peerHostName != rec.peerHostName
                        || config.trustedPeer->peerOs != rec.peerOs)
                    {
                        config.trustedPeer = rec;
                        shouldPersist = true;
                    }
                    lastError.clear();
                    pairCb = callbacks.onPairingSucceeded;
                }
                if (shouldPersist && pairCb) pairCb(rec);
            }

            InstallChannel(isBulk, sock, ip);
            return true;
        }

        // =====================================================================
        // UDP 49527 发现（beacon / discover / ping / pong）
        // =====================================================================
        void SendUdpBroadcasts(std::string_view kind, bool sendRttPings)
        {
            if (udpSock == INVALID_SOCKET) return;

            auto ifaces = LanScanner::ActivePeerInterfaces();
            PeerProtocol::PeerBeaconPacket baseBeacon{};
            std::vector<std::string> probeTargets;
            uint64_t seq = 0;
            {
                std::lock_guard<std::mutex> lock(mutex);
                uint64_t nowMs = SteadyNowMs();
                baseBeacon.v = PeerProtocol::kProtocolVersion;
                baseBeacon.kind = std::string(kind);
                baseBeacon.hostId = config.localHostId;
                baseBeacon.hostName = localHostName;
                baseBeacon.os = "windows";
                baseBeacon.ctrlPort = PeerProtocol::kTcpControlPort;
                baseBeacon.bulkPort = PeerProtocol::kTcpBulkPort;
                baseBeacon.tsMs = EpochNowMs();

                if (sendRttPings)
                {
                    seq = ++rttSeq;
                    for (auto const& [_, rec] : discovered)
                    {
                        for (auto const& ep : rec.selector.AllEndpoints())
                        {
                            if (nowMs <= rec.lastSeenMs + PeerProtocol::kDiscoveredHostTtlMs)
                            {
                                probeTargets.push_back(ep.ip);
                            }
                        }
                    }
                }
            }

            auto sendToIp = [&](std::string const& dstIp, std::vector<uint8_t> const& pkt) {
                sockaddr_in dst{};
                dst.sin_family = AF_INET;
                dst.sin_port = ::htons(PeerProtocol::kUdpDiscoveryPort);
                if (::inet_pton(AF_INET, dstIp.c_str(), &dst.sin_addr) == 1)
                {
                    ::sendto(
                        udpSock,
                        reinterpret_cast<char const*>(pkt.data()),
                        static_cast<int>(pkt.size()),
                        0,
                        reinterpret_cast<sockaddr*>(&dst),
                        sizeof(dst));
                }
            };

            // 多网卡场景：为每个活跃物理接口创建绑定该接口源 IP 的临时 UDP socket 发送，
            // 避免所有广播/探测都只走默认 Wi-Fi 出口。优先绑定 49527（让对端回包仍落到主 udpSock）；
            // 当需要接收回包（discover / RTT ping）时严禁退化到立即关闭的临时端口 0，失败则返回 false 交由主 udpSock 兜底。
            auto sendFromIface = [&](
                std::string const& srcIp,
                std::string const& dstIp,
                std::vector<uint8_t> const& pkt,
                bool requireDiscoveryPort = false) -> bool {
                sockaddr_in dst{};
                dst.sin_family = AF_INET;
                dst.sin_port = ::htons(PeerProtocol::kUdpDiscoveryPort);
                if (::inet_pton(AF_INET, dstIp.c_str(), &dst.sin_addr) != 1) return false;

                uint16_t const ports[2] = { static_cast<uint16_t>(PeerProtocol::kUdpDiscoveryPort), static_cast<uint16_t>(0) };
                size_t const portAttempts = requireDiscoveryPort ? 1u : 2u;
                for (size_t attempt = 0; attempt < portAttempts; ++attempt)
                {
                    uint16_t const port = ports[attempt];
                    SOCKET s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
                    if (s == INVALID_SOCKET) return false;
                    BOOL on = TRUE;
                    ::setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<char const*>(&on), sizeof(on));
                    ::setsockopt(s, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<char const*>(&on), sizeof(on));
                    sockaddr_in src{};
                    src.sin_family = AF_INET;
                    src.sin_port = ::htons(port);
                    if (::inet_pton(AF_INET, srcIp.c_str(), &src.sin_addr) != 1)
                    {
                        ::closesocket(s);
                        return false;
                    }
                    if (::bind(s, reinterpret_cast<sockaddr*>(&src), sizeof(src)) != 0)
                    {
                        ::closesocket(s);
                        continue;
                    }
                    int sent = ::sendto(
                        s,
                        reinterpret_cast<char const*>(pkt.data()),
                        static_cast<int>(pkt.size()),
                        0,
                        reinterpret_cast<sockaddr*>(&dst),
                        sizeof(dst));
                    ::closesocket(s);
                    return sent > 0;
                }
                return false;
            };

            bool const needsReply = (kind == "discover");
            bool anyWired = false;
            bool anyLinkLocal = false;
            bool sentLinkLocalBcast = false;
            for (auto const& iface : ifaces)
            {
                PeerProtocol::PeerBeaconPacket pkt = baseBeacon;
                pkt.isLinkLocal = iface.isLinkLocal;
                pkt.isWiredHint = iface.isWiredHint;
                anyWired = anyWired || iface.isWiredHint;
                anyLinkLocal = anyLinkLocal || iface.isLinkLocal;
                auto bytes = PeerProtocol::EncodeUdpBeaconPacket(pkt);
                if (auto bcast = LanScanner::DirectedBroadcastIPv4(iface.ipv4, iface.netmask))
                {
                    if (*bcast == "169.254.255.255") sentLinkLocalBcast = true;
                    if (!sendFromIface(iface.ipv4, *bcast, bytes, needsReply))
                    {
                        sendToIp(*bcast, bytes);
                    }
                }
                // 每个接口同时以自身源 IP 发送受限广播，保证各网卡均有出口
                sendFromIface(iface.ipv4, "255.255.255.255", bytes, needsReply);
            }

            baseBeacon.isLinkLocal = anyLinkLocal;
            baseBeacon.isWiredHint = anyWired;
            if (ifaces.empty())
            {
                auto globalBytes = PeerProtocol::EncodeUdpBeaconPacket(baseBeacon);
                sendToIp("255.255.255.255", globalBytes);
            }
            if (kind == "discover" && !sentLinkLocalBcast)
            {
                PeerProtocol::PeerBeaconPacket llPkt = baseBeacon;
                llPkt.isLinkLocal = true;
                llPkt.isWiredHint = true;
                sendToIp("169.254.255.255", PeerProtocol::EncodeUdpBeaconPacket(llPkt));
            }

            if (sendRttPings && !probeTargets.empty())
            {
                PeerProtocol::PeerRttProbePacket ping{};
                ping.v = PeerProtocol::kProtocolVersion;
                ping.kind = "ping";
                ping.hostId = baseBeacon.hostId;
                ping.seq = seq;
                ping.sentUs = SteadyNowUs();
                auto pingBytes = PeerProtocol::EncodeUdpRttProbePacket(ping);
                for (auto const& ip : probeTargets)
                {
                    // 目标与某接口同子网时，绑定该接口源 IP + 49527 发出，确保 RTT 反映该介质且 pong 能回落主 udpSock
                    bool sent = false;
                    if (auto dstOpt = LanScanner::ParseIPv4(ip))
                    {
                        for (auto const& iface : ifaces)
                        {
                            auto srcOpt = LanScanner::ParseIPv4(iface.ipv4);
                            auto maskOpt = LanScanner::ParseIPv4(iface.netmask);
                            if (srcOpt && maskOpt && ((*srcOpt & *maskOpt) == (*dstOpt & *maskOpt)))
                            {
                                sent = sendFromIface(iface.ipv4, ip, pingBytes, true);
                                break;
                            }
                        }
                    }
                    if (!sent)
                    {
                        sendToIp(ip, pingBytes);
                    }
                }
            }
        }

        // 主动 /24 子网 32 并发非阻塞 TCP 49528 probe_hello 扫描（Section 1.2.2）
        void RunActiveSubnetScan()
        {
            if (scanning.exchange(true, std::memory_order_acq_rel))
            {
                return;
            }
            NotifyStateChanged();

            // 1. 立即发送 UDP "discover" 广播（含 169.254.255.255:49527）
            SendUdpBroadcasts("discover", false);

            // 2. 枚举全部符合条件的 RFC 1918 接口局部 /24 网段目标 IP
            auto allIfaces = LanScanner::ActivePeerInterfaces();
            auto targets = LanScanner::CollectScanTargets(allIfaces, 4);

            PeerProtocol::ProbeHelloPacket helloPkt{};
            {
                std::lock_guard<std::mutex> lock(mutex);
                helloPkt.v = PeerProtocol::kProtocolVersion;
                helloPkt.hostId = config.localHostId;
                helloPkt.hostName = localHostName;
                helloPkt.os = "windows";
                helloPkt.ctrlPort = PeerProtocol::kTcpControlPort;
                helloPkt.bulkPort = PeerProtocol::kTcpBulkPort;
                helloPkt.tsMs = EpochNowMs();
            }
            auto helloFrame = PeerProtocol::EncodeHandshakeFrame(PeerProtocol::SerializeProbeHello(helloPkt));

            constexpr size_t kBatchConcurrency = 32;
            constexpr uint64_t kProbeTimeoutMs = 250;

            if (helloFrame && !targets.empty())
            {
                for (size_t base = 0; base < targets.size() && running.load(std::memory_order_acquire); base += kBatchConcurrency)
                {
                    size_t batchCount = std::min(kBatchConcurrency, targets.size() - base);
                    struct PendingProbe
                    {
                        SOCKET sock{ INVALID_SOCKET };
                        std::string ip;
                        bool done{ false };
                        bool connected{ false };
                    };
                    std::vector<PendingProbe> batch;
                    batch.reserve(batchCount);

                    for (size_t i = 0; i < batchCount; ++i)
                    {
                        std::string const& ip = targets[base + i];
                        SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                        if (s == INVALID_SOCKET) continue;
                        u_long nb = 1;
                        ::ioctlsocket(s, FIONBIO, &nb);
                        sockaddr_in addr{};
                        addr.sin_family = AF_INET;
                        addr.sin_port = ::htons(PeerProtocol::kTcpControlPort);
                        if (::inet_pton(AF_INET, ip.c_str(), &addr.sin_addr) != 1)
                        {
                            ::closesocket(s);
                            continue;
                        }
                        int rc = ::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
                        if (rc == 0)
                        {
                            batch.push_back(PendingProbe{ s, ip, true, true });
                        }
                        else
                        {
                            int err = ::WSAGetLastError();
                            if (err == WSAEWOULDBLOCK || err == WSAEINPROGRESS)
                            {
                                batch.push_back(PendingProbe{ s, ip, false, false });
                            }
                            else
                            {
                                ::closesocket(s);
                            }
                        }
                    }

                    uint64_t deadlineMs = SteadyNowMs() + kProbeTimeoutMs;
                    while (running.load(std::memory_order_acquire))
                    {
                        fd_set writeSet{};
                        fd_set exceptSet{};
                        FD_ZERO(&writeSet);
                        FD_ZERO(&exceptSet);
                        int pending = 0;
                        for (auto const& p : batch)
                        {
                            if (!p.done && p.sock != INVALID_SOCKET)
                            {
                                FD_SET(p.sock, &writeSet);
                                FD_SET(p.sock, &exceptSet);
                                ++pending;
                            }
                        }
                        if (pending == 0) break;
                        uint64_t nowMs = SteadyNowMs();
                        if (nowMs >= deadlineMs) break;
                        uint64_t remMs = deadlineMs - nowMs;
                        timeval tv{};
                        tv.tv_sec = static_cast<long>(remMs / 1000);
                        tv.tv_usec = static_cast<long>((remMs % 1000) * 1000);
                        int sel = ::select(0, nullptr, &writeSet, &exceptSet, &tv);
                        if (sel <= 0) break;
                        for (auto& p : batch)
                        {
                            if (p.done || p.sock == INVALID_SOCKET) continue;
                            if (FD_ISSET(p.sock, &exceptSet))
                            {
                                p.done = true;
                                p.connected = false;
                            }
                            else if (FD_ISSET(p.sock, &writeSet))
                            {
                                int soErr = 0;
                                int soLen = sizeof(soErr);
                                bool ok = (::getsockopt(p.sock, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&soErr), &soLen) == 0 && soErr == 0);
                                p.done = true;
                                p.connected = ok;
                            }
                        }
                    }

                    bool anyFound = false;
                    for (auto& p : batch)
                    {
                        if (p.connected && p.sock != INVALID_SOCKET && running.load(std::memory_order_acquire))
                        {
                            u_long blocking = 0;
                            ::ioctlsocket(p.sock, FIONBIO, &blocking);
                            ConfigureControlSocket(p.sock);
                            SetSocketTimeouts(p.sock, static_cast<DWORD>(kProbeTimeoutMs), static_cast<DWORD>(kProbeTimeoutMs));
                            if (SendAll(p.sock, helloFrame->data(), helloFrame->size()))
                            {
                                if (auto ackJson = RecvHandshakeJson(p.sock))
                                {
                                    if (auto ack = PeerProtocol::ParseProbeAck(*ackJson); ack && ack->ok)
                                    {
                                        std::lock_guard<std::mutex> lock(mutex);
                                        if (UpsertDiscoveredLocked(
                                                ack->hostId,
                                                ack->hostName,
                                                ack->os,
                                                p.ip,
                                                ack->ctrlPort,
                                                ack->bulkPort,
                                                false,
                                                false,
                                                SteadyNowMs()))
                                        {
                                            anyFound = true;
                                        }
                                    }
                                }
                            }
                        }
                        CloseSocketSafe(p.sock);
                    }
                    if (anyFound) NotifyStateChanged();
                }
            }

            scanning.store(false, std::memory_order_release);
            NotifyStateChanged();
        }

        void UdpLoop()
        {
            uint64_t lastBeaconMs = 0;
            uint8_t buf[1024]{};
            while (running.load(std::memory_order_acquire))
            {
                uint64_t nowMs = SteadyNowMs();
                if (lastBeaconMs == 0 || (nowMs - lastBeaconMs) >= PeerProtocol::kBeaconIntervalMs)
                {
                    lastBeaconMs = nowMs;
                    SendUdpBroadcasts("beacon", true);
                }

                fd_set readSet{};
                FD_ZERO(&readSet);
                FD_SET(udpSock, &readSet);
                timeval tv{};
                tv.tv_sec = 0;
                tv.tv_usec = 200000; // 200ms
                int sel = ::select(0, &readSet, nullptr, nullptr, &tv);
                if (sel <= 0 || !FD_ISSET(udpSock, &readSet)) continue;

                sockaddr_in from{};
                int fromLen = sizeof(from);
                int n = ::recvfrom(
                    udpSock,
                    reinterpret_cast<char*>(buf),
                    static_cast<int>(sizeof(buf)),
                    0,
                    reinterpret_cast<sockaddr*>(&from),
                    &fromLen);
                if (n <= 4) continue;

                std::string senderIp = PeerIpFromSockaddr(from);
                auto jsonOpt = PeerProtocol::DecodeUdpMagicJson(buf, static_cast<size_t>(n));
                if (!jsonOpt) continue;

                uint64_t rxNowMs = SteadyNowMs();
                if (auto beacon = PeerProtocol::ParseUdpBeaconPacket(*jsonOpt))
                {
                    bool changed = false;
                    bool shouldUnicastReply = false;
                    PeerProtocol::PeerBeaconPacket replyPkt{};
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        if (beacon->hostId == config.localHostId) continue;
                        changed = UpsertDiscoveredLocked(
                            beacon->hostId,
                            beacon->hostName,
                            beacon->os,
                            senderIp,
                            beacon->ctrlPort,
                            beacon->bulkPort,
                            beacon->isLinkLocal,
                            beacon->isWiredHint,
                            rxNowMs,
                            true);

                        if (beacon->kind == "discover")
                        {
                            shouldUnicastReply = true;
                            replyPkt.v = PeerProtocol::kProtocolVersion;
                            replyPkt.kind = "beacon";
                            replyPkt.hostId = config.localHostId;
                            replyPkt.hostName = localHostName;
                            replyPkt.os = "windows";
                            replyPkt.ctrlPort = PeerProtocol::kTcpControlPort;
                            replyPkt.bulkPort = PeerProtocol::kTcpBulkPort;
                            if (auto ipOpt = LanScanner::ParseIPv4(senderIp))
                            {
                                replyPkt.isLinkLocal = LanScanner::IsLinkLocalIPv4(*ipOpt);
                                replyPkt.isWiredHint = replyPkt.isLinkLocal;
                            }
                            replyPkt.tsMs = EpochNowMs();
                        }
                    }

                    if (shouldUnicastReply)
                    {
                        // 以与对端同子网的本机物理网卡介质填充 isWiredHint，避免有线直连（非 169.254）被误报为无线
                        if (auto senderOpt = LanScanner::ParseIPv4(senderIp))
                        {
                            for (auto const& iface : LanScanner::ActivePeerInterfaces())
                            {
                                auto srcOpt = LanScanner::ParseIPv4(iface.ipv4);
                                auto maskOpt = LanScanner::ParseIPv4(iface.netmask);
                                if (srcOpt && maskOpt && ((*srcOpt & *maskOpt) == (*senderOpt & *maskOpt)))
                                {
                                    replyPkt.isWiredHint = replyPkt.isWiredHint || iface.isWiredHint;
                                    replyPkt.isLinkLocal = replyPkt.isLinkLocal || iface.isLinkLocal;
                                    break;
                                }
                            }
                        }
                        auto bytes = PeerProtocol::EncodeUdpBeaconPacket(replyPkt);
                        ::sendto(
                            udpSock,
                            reinterpret_cast<char const*>(bytes.data()),
                            static_cast<int>(bytes.size()),
                            0,
                            reinterpret_cast<sockaddr*>(&from),
                            fromLen);
                    }
                    if (changed) NotifyStateChanged();
                    continue;
                }

                if (auto probe = PeerProtocol::ParseUdpRttProbePacket(*jsonOpt))
                {
                    if (probe->kind == "ping")
                    {
                        std::string localId;
                        {
                            std::lock_guard<std::mutex> lock(mutex);
                            localId = config.localHostId;
                        }
                        if (probe->hostId == localId) continue;

                        PeerProtocol::PeerRttProbePacket pong = *probe;
                        pong.v = PeerProtocol::kProtocolVersion;
                        pong.kind = "pong";
                        pong.hostId = localId;
                        auto bytes = PeerProtocol::EncodeUdpRttProbePacket(pong);
                        ::sendto(
                            udpSock,
                            reinterpret_cast<char const*>(bytes.data()),
                            static_cast<int>(bytes.size()),
                            0,
                            reinterpret_cast<sockaddr*>(&from),
                            fromLen);
                    }
                    else if (probe->kind == "pong")
                    {
                        int64_t rttUs = std::max<int64_t>(50, SteadyNowUs() - probe->sentUs);
                        bool switched = false;
                        {
                            std::lock_guard<std::mutex> lock(mutex);
                            if (probe->hostId == config.localHostId) continue;
                            auto it = discovered.find(probe->hostId);
                            if (it != discovered.end())
                            {
                                it->second.lastSeenMs = rxNowMs;
                                it->second.selector.RecordRttSample(senderIp, static_cast<double>(rttUs), rxNowMs);
                                it->second.selector.SelectBest(rxNowMs, &switched);
                            }
                        }
                        if (switched) NotifyStateChanged();
                    }
                }
            }
        }

        void AcceptLoop(bool isBulkListener)
        {
            SOCKET listenSock = isBulkListener ? bulkListenSock : ctrlListenSock;
            while (running.load(std::memory_order_acquire) && listenSock != INVALID_SOCKET)
            {
                sockaddr_in peerAddr{};
                int addrLen = sizeof(peerAddr);
                SOCKET clientSock = ::accept(listenSock, reinterpret_cast<sockaddr*>(&peerAddr), &addrLen);
                if (clientSock == INVALID_SOCKET)
                {
                    if (!running.load(std::memory_order_acquire)) break;
                    ::Sleep(50);
                    continue;
                }
                std::string peerIp = PeerIpFromSockaddr(peerAddr);
                std::thread([this, clientSock, peerIp, isBulkListener] {
                    HandleIncomingTcpConnection(clientSock, peerIp, isBulkListener);
                }).detach();
            }
        }

        // =====================================================================
        // 连接监督线程：启动 500ms 自动扫描 / 心跳 / 故障切换 / 滞回升轨 / 自动重连
        // =====================================================================
        void SupervisorLoop()
        {
            uint64_t startedAtMs = SteadyNowMs();
            bool initialScanTriggered = false;
            uint64_t lastHeartbeatSentMs = 0;

            while (running.load(std::memory_order_acquire))
            {
                ::Sleep(250);
                if (!running.load(std::memory_order_acquire)) break;

                uint64_t nowMs = SteadyNowMs();
                if (!initialScanTriggered && (nowMs - startedAtMs) >= 500)
                {
                    initialScanTriggered = true;
                    std::thread([this] { RunActiveSubnetScan(); }).detach();
                }

                std::shared_ptr<ActiveChannel> ctrlCopy;
                std::shared_ptr<ActiveChannel> bulkCopy;
                std::optional<PeerLayout::CandidateEndpoint> desiredEp;
                bool shouldDialControl = false;
                bool shouldDialBulk = false;
                bool shouldUpgradeEndpoint = false;
                uint64_t dropCtrlGen = 0;

                {
                    std::lock_guard<std::mutex> lock(mutex);
                    ctrlCopy = controlChannel;
                    bulkCopy = bulkChannel;

                    if (ctrlCopy && nowMs > ctrlCopy->lastActivityMs
                        && (nowMs - ctrlCopy->lastActivityMs) > PeerProtocol::kHeartbeatTimeoutMs * 2)
                    {
                        dropCtrlGen = ctrlCopy->generation;
                    }

                    if (config.IsPaired())
                    {
                        auto it = discovered.find(config.trustedPeer->peerHostId);
                        if (it != discovered.end())
                        {
                            desiredEp = it->second.selector.SelectBest(nowMs);
                            if (desiredEp)
                            {
                                uint64_t elapsedDisc = (nowMs >= it->second.firstSeenMs)
                                    ? (nowMs - it->second.firstSeenMs)
                                    : 0;
                                bool canInitiate = PeerProtocol::ShouldInitiateResume(
                                    config.localHostId,
                                    config.trustedPeer->peerHostId,
                                    elapsedDisc);

                                if (!ctrlCopy && canInitiate && (nowMs - lastDialAttemptMs) >= 1500)
                                {
                                    shouldDialControl = true;
                                    connecting = true;
                                    lastDialAttemptMs = nowMs;
                                }
                                // UdpLoop 的 pong 回调已消费 SelectBest 的 switched 标志，
                                // 这里直接以“活跃端点 != 当前控制通道端点”为准，并带 4s 退避平滑升轨
                                else if (ctrlCopy && ctrlCopy->peerIp != desiredEp->ip
                                    && canInitiate && (nowMs - lastDialAttemptMs) >= 4000)
                                {
                                    shouldUpgradeEndpoint = true;
                                    lastDialAttemptMs = nowMs;
                                }
                                else if (ctrlCopy && !bulkCopy && canInitiate && (nowMs - lastDialAttemptMs) >= 1500)
                                {
                                    shouldDialBulk = true;
                                    lastDialAttemptMs = nowMs;
                                }
                            }
                        }
                    }
                }

                if (dropCtrlGen != 0)
                {
                    DropChannel(false, dropCtrlGen);
                    continue;
                }

                if (ctrlCopy && (nowMs - lastHeartbeatSentMs) >= PeerProtocol::kHeartbeatIntervalMs)
                {
                    lastHeartbeatSentMs = nowMs;
                    std::string hb = PeerProtocol::SerializeHeartbeat(EpochNowMs());
                    if (!SendFrameOnChannel(
                            ctrlCopy,
                            PeerProtocol::PeerMessageType::HeartbeatPing,
                            reinterpret_cast<uint8_t const*>(hb.data()),
                            hb.size(),
                            0))
                    {
                        DropChannel(false, ctrlCopy->generation);
                        continue;
                    }
                }

                if ((shouldDialControl || shouldUpgradeEndpoint) && desiredEp)
                {
                    if (PerformClientHandshake(desiredEp->ip, desiredEp->ctrlPort, "control", false))
                    {
                        PerformClientHandshake(desiredEp->ip, desiredEp->bulkPort, "bulk", false);
                    }
                    else
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        connecting = false;
                        if (config.IsPaired())
                        {
                            auto it = discovered.find(config.trustedPeer->peerHostId);
                            if (it != discovered.end())
                            {
                                it->second.selector.MarkEndpointFailed(desiredEp->ip);
                            }
                        }
                    }
                }
                else if (shouldDialBulk && desiredEp)
                {
                    PerformClientHandshake(desiredEp->ip, desiredEp->bulkPort, "bulk", false);
                }
            }
        }
    };

    Manager::Manager() : m_impl(std::make_unique<Impl>()) {}

    Manager::~Manager()
    {
        Stop();
    }

    bool Manager::Start(
        PeerProtocol::PeerLinkConfig const& config,
        std::string localHostName,
        Callbacks callbacks)
    {
        Stop();

        WSADATA wsaData{};
        if (::WSAStartup(MAKEWORD(2, 2), &wsaData) != 0)
        {
            return false;
        }
        m_impl->wsaReady = true;

        {
            std::lock_guard<std::mutex> lock(m_impl->mutex);
            m_impl->config = config;
            if (!localHostName.empty())
            {
                m_impl->localHostName = std::move(localHostName);
            }
            m_impl->callbacks = std::move(callbacks);
            m_impl->EnsureLocalHostIdLocked();
        }

        // 1. UDP 49527 发现与 RTT 探针套接字
        m_impl->udpSock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (m_impl->udpSock != INVALID_SOCKET)
        {
            BOOL reuse = TRUE;
            BOOL bcast = TRUE;
            ::setsockopt(m_impl->udpSock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<char const*>(&reuse), sizeof(reuse));
            ::setsockopt(m_impl->udpSock, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<char const*>(&bcast), sizeof(bcast));
            sockaddr_in udpAddr{};
            udpAddr.sin_family = AF_INET;
            udpAddr.sin_addr.s_addr = INADDR_ANY;
            udpAddr.sin_port = ::htons(PeerProtocol::kUdpDiscoveryPort);
            if (::bind(m_impl->udpSock, reinterpret_cast<sockaddr*>(&udpAddr), sizeof(udpAddr)) != 0)
            {
                CloseSocketSafe(m_impl->udpSock);
            }
        }

        // 2. TCP Control (49528) 与 Bulk (49529) 监听套接字
        m_impl->ctrlListenSock = CreateTcpListener(PeerProtocol::kTcpControlPort);
        m_impl->bulkListenSock = CreateTcpListener(PeerProtocol::kTcpBulkPort);

        m_impl->running.store(true, std::memory_order_release);
        if (m_impl->udpSock != INVALID_SOCKET)
        {
            m_impl->udpThread = std::thread([this] { m_impl->UdpLoop(); });
        }
        if (m_impl->ctrlListenSock != INVALID_SOCKET)
        {
            m_impl->ctrlAcceptThread = std::thread([this] { m_impl->AcceptLoop(false); });
        }
        if (m_impl->bulkListenSock != INVALID_SOCKET)
        {
            m_impl->bulkAcceptThread = std::thread([this] { m_impl->AcceptLoop(true); });
        }
        m_impl->supervisorThread = std::thread([this] { m_impl->SupervisorLoop(); });
        m_impl->NotifyStateChanged();
        return true;
    }

    void Manager::Stop()
    {
        if (!m_impl) return;
        m_impl->running.store(false, std::memory_order_release);

        {
            std::lock_guard<std::mutex> lock(m_impl->mutex);
            if (m_impl->pendingTrust)
            {
                m_impl->pendingTrust->decided = true;
                m_impl->pendingTrust->allowed = false;
                m_impl->pendingTrust->cv.notify_all();
                m_impl->pendingTrust.reset();
            }
        }

        CloseSocketSafe(m_impl->udpSock);
        CloseSocketSafe(m_impl->ctrlListenSock);
        CloseSocketSafe(m_impl->bulkListenSock);
        m_impl->DropChannel(false, 0);
        m_impl->DropChannel(true, 0);

        auto joinSafe = [](std::thread& t) {
            if (t.joinable()) t.join();
        };
        joinSafe(m_impl->udpThread);
        joinSafe(m_impl->ctrlAcceptThread);
        joinSafe(m_impl->bulkAcceptThread);
        joinSafe(m_impl->supervisorThread);
        joinSafe(m_impl->ctrlReadThread);
        joinSafe(m_impl->bulkReadThread);

        if (m_impl->wsaReady)
        {
            ::WSACleanup();
            m_impl->wsaReady = false;
        }
    }

    void Manager::UpdateConfig(PeerProtocol::PeerLinkConfig const& config)
    {
        std::lock_guard<std::mutex> lock(m_impl->mutex);
        m_impl->config = config;
        m_impl->EnsureLocalHostIdLocked();
    }

    void Manager::ScanNow()
    {
        if (!m_impl || !m_impl->running.load(std::memory_order_acquire)) return;
        std::thread([this] { m_impl->RunActiveSubnetScan(); }).detach();
    }

    bool Manager::ConnectToHost(std::string const& targetHostId)
    {
        std::string ip;
        uint16_t ctrlPort = PeerProtocol::kTcpControlPort;
        uint16_t bulkPort = PeerProtocol::kTcpBulkPort;
        {
            std::lock_guard<std::mutex> lock(m_impl->mutex);
            auto it = m_impl->discovered.find(targetHostId);
            if (it == m_impl->discovered.end()) return false;
            auto ep = it->second.selector.ActiveEndpoint();
            if (!ep)
            {
                auto all = it->second.selector.AllEndpoints();
                if (!all.empty()) ep = all.front();
            }
            if (!ep) return false;
            ip = ep->ip;
            ctrlPort = ep->ctrlPort;
            bulkPort = ep->bulkPort;
            m_impl->connecting = true;
            m_impl->dialingHostId = targetHostId;
            m_impl->dialingIp = ip;
            m_impl->lastError.clear();
        }
        m_impl->NotifyStateChanged();

        std::thread([this, ip, ctrlPort, bulkPort] {
            std::string err;
            bool ok = m_impl->PerformClientHandshake(ip, ctrlPort, "control", true, &err);
            if (ok)
            {
                m_impl->PerformClientHandshake(ip, bulkPort, "bulk", false);
            }
            else
            {
                std::function<void(std::string const&)> failCb;
                {
                    std::lock_guard<std::mutex> lock(m_impl->mutex);
                    m_impl->connecting = false;
                    m_impl->dialingHostId.clear();
                    m_impl->dialingIp.clear();
                    m_impl->lastError = (err == "rejected") ? "对方已拒绝连接" : "连接失败";
                    failCb = m_impl->callbacks.onPairingFailed;
                }
                if (failCb) failCb(err);
                m_impl->NotifyStateChanged();
            }
        }).detach();
        return true;
    }

    bool Manager::ConnectToIp(std::string const& ip, uint16_t ctrlPort)
    {
        if (ip.empty()) return false;
        uint16_t bulkPort = PeerProtocol::kTcpBulkPort;
        {
            std::lock_guard<std::mutex> lock(m_impl->mutex);
            m_impl->connecting = true;
            m_impl->dialingHostId.clear();
            m_impl->dialingIp = ip;
            m_impl->lastError.clear();
        }
        m_impl->NotifyStateChanged();

        std::thread([this, ip, ctrlPort, bulkPort] {
            std::string err;
            bool ok = m_impl->PerformClientHandshake(ip, ctrlPort, "control", true, &err);
            if (ok)
            {
                m_impl->PerformClientHandshake(ip, bulkPort, "bulk", false);
            }
            else
            {
                std::function<void(std::string const&)> failCb;
                {
                    std::lock_guard<std::mutex> lock(m_impl->mutex);
                    m_impl->connecting = false;
                    m_impl->dialingHostId.clear();
                    m_impl->dialingIp.clear();
                    m_impl->lastError = (err == "rejected") ? "对方已拒绝连接" : "无法连接到该 IP";
                    failCb = m_impl->callbacks.onPairingFailed;
                }
                if (failCb) failCb(err);
                m_impl->NotifyStateChanged();
            }
        }).detach();
        return true;
    }

    void Manager::ApprovePendingTrust(bool allow)
    {
        if (!m_impl) return;
        {
            std::lock_guard<std::mutex> lock(m_impl->mutex);
            if (m_impl->pendingTrust)
            {
                m_impl->pendingTrust->decided = true;
                m_impl->pendingTrust->allowed = allow;
                m_impl->pendingTrust->cv.notify_all();
            }
        }
        m_impl->NotifyStateChanged();
    }

    void Manager::Unpair()
    {
        std::shared_ptr<Impl::ActiveChannel> ctrl;
        std::string localId;
        {
            std::lock_guard<std::mutex> lock(m_impl->mutex);
            ctrl = m_impl->controlChannel;
            localId = m_impl->config.localHostId;
            m_impl->config.trustedPeer.reset();
            m_impl->dialingHostId.clear();
            m_impl->dialingIp.clear();
            m_impl->connecting = false;
            m_impl->lastError.clear();
        }
        if (ctrl)
        {
            PeerProtocol::PeerUnpairNotifyPacket pkt{ localId };
            std::string json = PeerProtocol::SerializePeerUnpairNotify(pkt);
            m_impl->SendFrameOnChannel(
                ctrl,
                PeerProtocol::PeerMessageType::PeerUnpairNotify,
                reinterpret_cast<uint8_t const*>(json.data()),
                json.size(),
                0);
        }
        m_impl->DropChannel(false, 0);
        m_impl->DropChannel(true, 0);
        m_impl->NotifyStateChanged();
    }

    int64_t Manager::CanonicalNowMs(int64_t currentLayoutUpdatedAtMs) const
    {
        std::lock_guard<std::mutex> lock(m_impl->mutex);
        bool connected = (m_impl->controlChannel != nullptr && m_impl->controlChannel->sock != INVALID_SOCKET);
        std::string peerId = m_impl->config.IsPaired() ? m_impl->config.trustedPeer->peerHostId : std::string{};
        return m_impl->canonicalClock.CanonicalNowMs(
            EpochNowMs(),
            m_impl->config.localHostId,
            peerId,
            connected,
            currentLayoutUpdatedAtMs);
    }

    bool Manager::SendControlMessage(
        PeerProtocol::PeerMessageType msgType,
        uint8_t const* payload,
        size_t payloadLen,
        uint16_t streamId)
    {
        std::shared_ptr<Impl::ActiveChannel> ch;
        {
            std::lock_guard<std::mutex> lock(m_impl->mutex);
            ch = m_impl->controlChannel;
        }
        return m_impl->SendFrameOnChannel(ch, msgType, payload, payloadLen, streamId);
    }

    bool Manager::SendControlJson(
        PeerProtocol::PeerMessageType msgType,
        std::string_view jsonPayload,
        uint16_t streamId)
    {
        return SendControlMessage(
            msgType,
            reinterpret_cast<uint8_t const*>(jsonPayload.data()),
            jsonPayload.size(),
            streamId);
    }

    bool Manager::SendBulkMessage(
        PeerProtocol::PeerMessageType msgType,
        uint8_t const* payload,
        size_t payloadLen,
        uint16_t streamId)
    {
        std::shared_ptr<Impl::ActiveChannel> ch;
        {
            std::lock_guard<std::mutex> lock(m_impl->mutex);
            ch = m_impl->bulkChannel;
        }
        return m_impl->SendFrameOnChannel(ch, msgType, payload, payloadLen, streamId);
    }

    StateSnapshot Manager::GetStateSnapshot() const
    {
        std::lock_guard<std::mutex> lock(m_impl->mutex);
        return m_impl->BuildSnapshotUnlocked();
    }
} // namespace PeerLink

#else // Non-Windows host stub

#include <chrono>

namespace PeerLink
{
    struct Manager::Impl
    {
        StateSnapshot snapshot{};
        mutable PeerLayout::CanonicalClock clock;
    };

    Manager::Manager() : m_impl(std::make_unique<Impl>()) {}
    Manager::~Manager() = default;

    bool Manager::Start(PeerProtocol::PeerLinkConfig const& config, std::string localHostName, Callbacks)
    {
        m_impl->snapshot.localHostId = config.localHostId;
        m_impl->snapshot.localHostName = std::move(localHostName);
        m_impl->snapshot.paired = config.IsPaired();
        return true;
    }

    void Manager::Stop() {}
    void Manager::UpdateConfig(PeerProtocol::PeerLinkConfig const& config) { m_impl->snapshot.paired = config.IsPaired(); }
    void Manager::ScanNow() {}
    bool Manager::ConnectToHost(std::string const&) { return false; }
    bool Manager::ConnectToIp(std::string const&, uint16_t) { return false; }
    void Manager::ApprovePendingTrust(bool) {}
    void Manager::Unpair() { m_impl->snapshot.paired = false; }
    int64_t Manager::CanonicalNowMs(int64_t currentLayoutUpdatedAtMs) const
    {
        int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        return m_impl->clock.CanonicalNowMs(nowMs, m_impl->snapshot.localHostId, m_impl->snapshot.peerHostId, false, currentLayoutUpdatedAtMs);
    }
    bool Manager::SendControlMessage(PeerProtocol::PeerMessageType, uint8_t const*, size_t, uint16_t) { return false; }
    bool Manager::SendControlJson(PeerProtocol::PeerMessageType, std::string_view, uint16_t) { return false; }
    bool Manager::SendBulkMessage(PeerProtocol::PeerMessageType, uint8_t const*, size_t, uint16_t) { return false; }
    StateSnapshot Manager::GetStateSnapshot() const { return m_impl->snapshot; }
} // namespace PeerLink

#endif
