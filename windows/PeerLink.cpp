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
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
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
                FD_ZERO(&writeSet);
                FD_SET(s, &writeSet);
                timeval tv{};
                tv.tv_sec = timeoutMs / 1000;
                tv.tv_usec = (timeoutMs % 1000) * 1000;
                int sel = ::select(0, nullptr, &writeSet, nullptr, &tv);
                if (sel <= 0 || !FD_ISSET(s, &writeSet))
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
            if (::listen(s, 8) != 0)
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
            std::string idFingerprint;
            bool pairingOpen{ false };
            uint64_t firstSeenMs{ 0 };
            uint64_t lastSeenMs{ 0 };
            PeerLayout::EndpointSelector selector;
        };

        struct ActiveChannel
        {
            SOCKET sock{ INVALID_SOCKET };
            std::shared_ptr<PeerCrypto::SessionCipher> cipher;
            std::string peerIp;
            bool isLinkLocal{ false };
            bool isWired{ false };
            uint64_t connectedAtMs{ 0 };
            uint64_t lastActivityMs{ 0 };
            uint64_t generation{ 0 };
            std::mutex sendLock;
        };

        bool wsaReady{ false };
        std::atomic<bool> running{ false };
        mutable std::mutex mutex;

        PeerProtocol::PeerLinkConfig config{};
        PeerCrypto::P256KeyPair identity{};
        std::string localHostName{ "Windows-PC" };
        Callbacks callbacks{};

        // 6 位一次性配对码状态
        bool pairingOpen{ false };
        std::string pairingCode;
        uint64_t pairingExpiresAtMs{ 0 };

        // 发现与选路表
        std::unordered_map<std::string, HostRecord> discovered;
        uint64_t rttSeq{ 0 };
        std::string lastError;
        bool connecting{ false };
        uint64_t lastDialAttemptMs{ 0 };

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

        bool EnsureIdentityLoaded()
        {
            auto pubOpt = PeerProtocol::HexToFixedBytes<PeerProtocol::kX963PublicKeyBytes>(config.localIdPubHex);
            auto privOpt = PeerProtocol::HexToFixedBytes<32>(config.localIdPrivHex);
            if (pubOpt && privOpt && (*pubOpt)[0] == 0x04)
            {
                identity.publicKeyX963 = *pubOpt;
                identity.privateKeyRaw = *privOpt;
                return true;
            }
            auto generated = PeerCrypto::GenerateP256KeyPair();
            if (!generated) return false;
            identity = *generated;
            config.localIdPubHex = identity.PublicKeyHex();
            config.localIdPrivHex = identity.PrivateKeyHex();
            if (config.localHostId.empty())
            {
                config.localHostId = PeerCrypto::GenerateUuidV4();
            }
            return true;
        }

        StateSnapshot BuildSnapshotUnlocked() const
        {
            StateSnapshot snap{};
            snap.localHostId = config.localHostId;
            snap.localHostName = localHostName;
            snap.localFingerprint = identity.Fingerprint();
            snap.paired = config.IsPaired();
            if (snap.paired)
            {
                snap.peerHostId = config.trustedPeer->peerHostId;
                snap.peerHostName = config.trustedPeer->peerHostName;
                snap.peerOs = config.trustedPeer->peerOs;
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
            }
            else
            {
                snap.state = connecting ? ConnectionState::Connecting : ConnectionState::Disconnected;
            }

            uint64_t nowMs = SteadyNowMs();
            snap.pairingCodeActive = pairingOpen && !pairingCode.empty() && nowMs < pairingExpiresAtMs;
            if (snap.pairingCodeActive)
            {
                snap.pairingCode = pairingCode;
            }
            snap.lastError = lastError;

            for (auto const& [hid, rec] : discovered)
            {
                if (nowMs > rec.lastSeenMs && (nowMs - rec.lastSeenMs) > 12000)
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
                dh.pairingOpen = rec.pairingOpen;
                dh.idFingerprint = rec.idFingerprint;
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
                            snap.activeIsLinkLocal = ep.isLinkLocal;
                            snap.activeIsWired = ep.isWiredHint;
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
                    if (a.pairingOpen != b.pairingOpen) return a.pairingOpen;
                    if (a.isLinkLocal != b.isLinkLocal) return a.isLinkLocal;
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

        void InstallChannel(
            bool isBulk,
            SOCKET sock,
            std::shared_ptr<PeerCrypto::SessionCipher> cipher,
            std::string peerIp)
        {
            auto ch = std::make_shared<ActiveChannel>();
            ch->sock = sock;
            ch->cipher = std::move(cipher);
            ch->peerIp = peerIp;
            if (auto ipOpt = LanScanner::ParseIPv4(peerIp))
            {
                ch->isLinkLocal = LanScanner::IsLinkLocalIPv4(*ipOpt);
                ch->isWired = ch->isLinkLocal;
            }
            ch->connectedAtMs = SteadyNowMs();
            ch->lastActivityMs = ch->connectedAtMs;

            std::shared_ptr<ActiveChannel> oldChannel;
            std::thread oldThread;
            {
                std::lock_guard<std::mutex> lock(mutex);
                ch->generation = nextChannelGen++;
                if (config.IsPaired())
                {
                    auto it = discovered.find(config.trustedPeer->peerHostId);
                    if (it != discovered.end())
                    {
                        for (auto const& ep : it->second.selector.AllEndpoints())
                        {
                            if (ep.ip == peerIp)
                            {
                                ch->isLinkLocal = ep.isLinkLocal;
                                ch->isWired = ep.isWiredHint;
                                break;
                            }
                        }
                    }
                }
                auto& slot = isBulk ? bulkChannel : controlChannel;
                oldChannel = std::move(slot);
                slot = ch;
                if (!isBulk)
                {
                    connecting = false;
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

        bool SendFrameOnChannel(
            std::shared_ptr<ActiveChannel> const& ch,
            PeerProtocol::PeerMessageType msgType,
            uint8_t const* payload,
            size_t payloadLen,
            uint16_t streamId)
        {
            if (!ch || !ch->cipher) return false;
            auto wire = ch->cipher->SealFrame(msgType, payload, payloadLen, streamId, 0);
            if (!wire) return false;
            std::lock_guard<std::mutex> lock(ch->sendLock);
            if (ch->sock == INVALID_SOCKET) return false;
            return SendAll(ch->sock, wire->data(), wire->size());
        }

        void ChannelReadLoop(bool isBulk, std::shared_ptr<ActiveChannel> ch)
        {
            SetSocketTimeouts(ch->sock, 500, 2000);
            while (running.load(std::memory_order_acquire))
            {
                std::array<uint8_t, PeerProtocol::kFrameHeaderBytes> hdrBytes{};
                size_t got = 0;
                bool fatal = false;
                while (got < hdrBytes.size() && running.load(std::memory_order_acquire))
                {
                    int n = ::recv(
                        ch->sock,
                        reinterpret_cast<char*>(hdrBytes.data() + got),
                        static_cast<int>(hdrBytes.size() - got),
                        0);
                    if (n > 0)
                    {
                        got += static_cast<size_t>(n);
                        continue;
                    }
                    if (n == SOCKET_ERROR && ::WSAGetLastError() == WSAETIMEDOUT)
                    {
                        if (got == 0) continue; // 空闲读超时继续等待，由 supervisor 检测心跳超时
                    }
                    fatal = true;
                    break;
                }
                if (fatal || !running.load(std::memory_order_acquire)) break;

                auto hdrOpt = PeerProtocol::DecodeFrameHeader(hdrBytes);
                if (!hdrOpt) break;

                std::vector<uint8_t> cipher(hdrOpt->payloadLen);
                if (hdrOpt->payloadLen > 0 && !RecvExact(ch->sock, cipher.data(), cipher.size()))
                {
                    break;
                }
                std::array<uint8_t, PeerProtocol::kGcmTagBytes> tag{};
                if (!RecvExact(ch->sock, tag.data(), tag.size()))
                {
                    break;
                }

                auto plain = ch->cipher->OpenFrame(hdrBytes, cipher.data(), cipher.size(), tag);
                if (!plain)
                {
                    break; // 认证失败或重放攻击：立即断开通道
                }

                ch->lastActivityMs = SteadyNowMs();

                if (!isBulk && plain->header.msgType == PeerProtocol::PeerMessageType::HeartbeatPing)
                {
                    std::string pongJson(reinterpret_cast<char const*>(plain->payload.data()), plain->payload.size());
                    auto tsOpt = PeerProtocol::ParseHeartbeatTsMs(pongJson);
                    std::string reply = PeerProtocol::SerializeHeartbeat(tsOpt.value_or(EpochNowMs()));
                    SendFrameOnChannel(
                        ch,
                        PeerProtocol::PeerMessageType::HeartbeatPong,
                        reinterpret_cast<uint8_t const*>(reply.data()),
                        reply.size(),
                        0);
                    continue;
                }
                if (!isBulk && plain->header.msgType == PeerProtocol::PeerMessageType::HeartbeatPong)
                {
                    continue;
                }

                std::function<void(PeerProtocol::PeerMessageType, uint16_t, std::vector<uint8_t> const&)> cb;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    cb = isBulk ? callbacks.onBulkMessage : callbacks.onControlMessage;
                }
                if (cb)
                {
                    cb(plain->header.msgType, plain->header.streamId, plain->payload);
                }
            }

            DropChannel(isBulk, ch->generation);
        }

        // =====================================================================
        // 服务端握手流程（接收 ClientHello -> ServerHello -> ClientAuth -> ServerAck）
        // =====================================================================
        void HandleIncomingTcpConnection(SOCKET clientSock, std::string peerIp, bool isBulkListener)
        {
            if (isBulkListener) ConfigureBulkSocket(clientSock);
            else ConfigureControlSocket(clientSock);
            SetSocketTimeouts(clientSock, 5000, 5000);

            auto rawHello = RecvHandshakeJson(clientSock);
            if (!rawHello)
            {
                CloseSocketSafe(clientSock);
                return;
            }
            auto chOpt = PeerProtocol::ParseClientHello(*rawHello);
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

            auto clientEphPub = PeerProtocol::HexToFixedBytes<PeerProtocol::kX963PublicKeyBytes>(ch.ephPubHex);
            auto clientIdPub = PeerProtocol::HexToFixedBytes<PeerProtocol::kX963PublicKeyBytes>(ch.idPubHex);
            auto clientNonce = PeerProtocol::HexToFixedBytes<16>(ch.nonceHex);
            if (!clientEphPub || !clientIdPub || !clientNonce)
            {
                CloseSocketSafe(clientSock);
                return;
            }

            bool isPairMode = (ch.mode == "pair");
            std::string activePairCode;
            PeerCrypto::P256KeyPair localIdCopy{};
            std::string localIdStr;
            std::string localNameStr;
            {
                std::lock_guard<std::mutex> lock(mutex);
                uint64_t nowMs = SteadyNowMs();
                if (isPairMode)
                {
                    if (isBulkListener || !pairingOpen || pairingCode.empty() || nowMs >= pairingExpiresAtMs)
                    {
                        PeerProtocol::ServerHelloPacket rej{};
                        rej.ok = false;
                        rej.error = "unpaired_or_closed";
                        SendHandshakeJson(clientSock, PeerProtocol::SerializeServerHello(rej));
                        CloseSocketSafe(clientSock);
                        return;
                    }
                    activePairCode = pairingCode;
                }
                else if (ch.mode == "resume")
                {
                    if (!config.IsPaired() || config.trustedPeer->peerIdPubHex != ch.idPubHex)
                    {
                        PeerProtocol::ServerHelloPacket rej{};
                        rej.ok = false;
                        rej.error = "unpaired_or_closed";
                        SendHandshakeJson(clientSock, PeerProtocol::SerializeServerHello(rej));
                        CloseSocketSafe(clientSock);
                        return;
                    }
                }
                else
                {
                    PeerProtocol::ServerHelloPacket rej{};
                    rej.ok = false;
                    rej.error = "invalid_mode";
                    SendHandshakeJson(clientSock, PeerProtocol::SerializeServerHello(rej));
                    CloseSocketSafe(clientSock);
                    return;
                }
                localIdCopy = identity;
                localIdStr = config.localHostId;
                localNameStr = localHostName;
            }

            auto serverEph = PeerCrypto::GenerateP256KeyPair();
            if (!serverEph)
            {
                CloseSocketSafe(clientSock);
                return;
            }
            auto sharedBe32 = PeerCrypto::ComputeEcdhSharedSecretBe32(*serverEph, *clientEphPub);
            if (!sharedBe32)
            {
                CloseSocketSafe(clientSock);
                return;
            }

            auto serverNonce = PeerCrypto::GenerateNonce16();
            auto transcriptHash = PeerProtocol::ComputeTranscriptHash(
                *clientEphPub,
                serverEph->publicKeyX963,
                *clientIdPub,
                localIdCopy.publicKeyX963,
                *clientNonce,
                serverNonce);

            auto salt = isPairMode
                ? PeerProtocol::ComputePairSalt(activePairCode)
                : transcriptHash;
            auto sessionKeys = PeerProtocol::DeriveSessionKeysHkdf(
                salt,
                *sharedBe32,
                PeerProtocol::SessionInfoString(ch.channel));

            auto serverAuthTag = PeerProtocol::ComputeServerAuthTag(sessionKeys.handshakeAuthKey, transcriptHash);
            auto serverSignPayload = PeerProtocol::BuildServerIdSignPayload(transcriptHash);
            auto serverIdSig = PeerCrypto::EcdsaSignRaw64(localIdCopy, serverSignPayload.data(), serverSignPayload.size());
            if (!serverIdSig)
            {
                CloseSocketSafe(clientSock);
                return;
            }

            PeerProtocol::ServerHelloPacket sh{};
            sh.ok = true;
            sh.hostId = localIdStr;
            sh.hostName = localNameStr;
            sh.os = "windows";
            sh.ephPubHex = serverEph->PublicKeyHex();
            sh.idPubHex = localIdCopy.PublicKeyHex();
            sh.nonceHex = PeerProtocol::BytesToHex(serverNonce);
            sh.authTagHex = PeerProtocol::BytesToHex(serverAuthTag);
            sh.idSigHex = PeerProtocol::BytesToHex(*serverIdSig);
            if (!SendHandshakeJson(clientSock, PeerProtocol::SerializeServerHello(sh)))
            {
                CloseSocketSafe(clientSock);
                return;
            }

            auto rawAuth = RecvHandshakeJson(clientSock);
            if (!rawAuth)
            {
                CloseSocketSafe(clientSock);
                return;
            }
            auto caOpt = PeerProtocol::ParseClientAuth(*rawAuth);
            if (!caOpt)
            {
                CloseSocketSafe(clientSock);
                return;
            }
            auto clientTagBytes = PeerProtocol::HexToFixedBytes<32>(caOpt->authTagHex);
            auto clientSigBytes = PeerProtocol::HexToFixedBytes<PeerProtocol::kRawSignatureBytes>(caOpt->idSigHex);
            if (!clientTagBytes || !clientSigBytes)
            {
                CloseSocketSafe(clientSock);
                return;
            }

            auto expectedClientTag = PeerProtocol::ComputeClientAuthTag(sessionKeys.handshakeAuthKey, transcriptHash);
            auto clientSignPayload = PeerProtocol::BuildClientIdSignPayload(transcriptHash);
            bool tagOk = PeerProtocol::ConstantTimeEqual(clientTagBytes->data(), expectedClientTag.data(), 32);
            bool sigOk = PeerCrypto::EcdsaVerifyRaw64(
                *clientIdPub,
                clientSignPayload.data(),
                clientSignPayload.size(),
                *clientSigBytes);

            if (!tagOk || !sigOk)
            {
                PeerProtocol::ServerAckPacket ack{};
                ack.ok = false;
                ack.error = "auth_failed";
                SendHandshakeJson(clientSock, PeerProtocol::SerializeServerAck(ack));
                CloseSocketSafe(clientSock);
                if (isPairMode)
                {
                    std::function<void(std::string const&)> failCb;
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        lastError = "配对码校验失败";
                        failCb = callbacks.onPairingFailed;
                    }
                    if (failCb) failCb("auth_failed");
                    NotifyStateChanged();
                }
                return;
            }

            PeerProtocol::ServerAckPacket ack{};
            ack.ok = true;
            if (!SendHandshakeJson(clientSock, PeerProtocol::SerializeServerAck(ack)))
            {
                CloseSocketSafe(clientSock);
                return;
            }

            if (isPairMode)
            {
                PeerProtocol::TrustedPeerRecord rec{};
                rec.peerHostId = ch.hostId;
                rec.peerHostName = ch.hostName;
                rec.peerOs = ch.os;
                rec.peerIdPubHex = ch.idPubHex;

                std::function<void(PeerProtocol::TrustedPeerRecord const&)> pairCb;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    config.trustedPeer = rec;
                    pairingOpen = false;
                    pairingCode.clear();
                    pairingExpiresAtMs = 0;
                    lastError.clear();
                    pairCb = callbacks.onPairingSucceeded;
                }
                if (pairCb) pairCb(rec);
            }

            auto cipher = std::make_shared<PeerCrypto::SessionCipher>(sessionKeys, /*isClientRole=*/false);
            InstallChannel(isBulkListener, clientSock, std::move(cipher), peerIp);
        }

        // =====================================================================
        // 客户端握手流程（发起 ClientHello -> 验证 ServerHello -> ClientAuth -> ServerAck）
        // =====================================================================
        bool PerformClientHandshake(
            std::string const& ip,
            uint16_t port,
            std::string const& mode,
            std::string const& channel,
            std::string const& sixDigitCode,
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
            SetSocketTimeouts(sock, 5000, 5000);

            PeerCrypto::P256KeyPair localIdCopy{};
            std::string localIdStr;
            std::string localNameStr;
            std::optional<PeerProtocol::TrustedPeerRecord> trustedCopy;
            {
                std::lock_guard<std::mutex> lock(mutex);
                localIdCopy = identity;
                localIdStr = config.localHostId;
                localNameStr = localHostName;
                trustedCopy = config.trustedPeer;
            }

            auto clientEph = PeerCrypto::GenerateP256KeyPair();
            if (!clientEph)
            {
                CloseSocketSafe(sock);
                if (outError) *outError = "keygen_failed";
                return false;
            }
            auto clientNonce = PeerCrypto::GenerateNonce16();

            PeerProtocol::ClientHelloPacket ch{};
            ch.mode = mode;
            ch.channel = channel;
            ch.hostId = localIdStr;
            ch.hostName = localNameStr;
            ch.os = "windows";
            ch.ephPubHex = clientEph->PublicKeyHex();
            ch.idPubHex = localIdCopy.PublicKeyHex();
            ch.nonceHex = PeerProtocol::BytesToHex(clientNonce);

            if (!SendHandshakeJson(sock, PeerProtocol::SerializeClientHello(ch)))
            {
                CloseSocketSafe(sock);
                if (outError) *outError = "send_hello_failed";
                return false;
            }

            auto rawServerHello = RecvHandshakeJson(sock);
            if (!rawServerHello)
            {
                CloseSocketSafe(sock);
                if (outError) *outError = "recv_server_hello_failed";
                return false;
            }
            auto shOpt = PeerProtocol::ParseServerHello(*rawServerHello);
            if (!shOpt || !shOpt->ok)
            {
                CloseSocketSafe(sock);
                if (outError) *outError = (shOpt && !shOpt->error.empty()) ? shOpt->error : "server_rejected";
                return false;
            }
            auto const& sh = *shOpt;

            if (mode == "resume")
            {
                if (!trustedCopy || trustedCopy->peerIdPubHex != sh.idPubHex)
                {
                    CloseSocketSafe(sock);
                    if (outError) *outError = "untrusted_peer_identity";
                    return false;
                }
            }

            auto serverEphPub = PeerProtocol::HexToFixedBytes<PeerProtocol::kX963PublicKeyBytes>(sh.ephPubHex);
            auto serverIdPub = PeerProtocol::HexToFixedBytes<PeerProtocol::kX963PublicKeyBytes>(sh.idPubHex);
            auto serverNonce = PeerProtocol::HexToFixedBytes<16>(sh.nonceHex);
            auto serverTag = PeerProtocol::HexToFixedBytes<32>(sh.authTagHex);
            auto serverSig = PeerProtocol::HexToFixedBytes<PeerProtocol::kRawSignatureBytes>(sh.idSigHex);
            if (!serverEphPub || !serverIdPub || !serverNonce || !serverTag || !serverSig)
            {
                CloseSocketSafe(sock);
                if (outError) *outError = "malformed_server_hello";
                return false;
            }

            auto sharedBe32 = PeerCrypto::ComputeEcdhSharedSecretBe32(*clientEph, *serverEphPub);
            if (!sharedBe32)
            {
                CloseSocketSafe(sock);
                if (outError) *outError = "ecdh_failed";
                return false;
            }

            auto transcriptHash = PeerProtocol::ComputeTranscriptHash(
                clientEph->publicKeyX963,
                *serverEphPub,
                localIdCopy.publicKeyX963,
                *serverIdPub,
                clientNonce,
                *serverNonce);

            auto salt = (mode == "pair")
                ? PeerProtocol::ComputePairSalt(sixDigitCode)
                : transcriptHash;
            auto sessionKeys = PeerProtocol::DeriveSessionKeysHkdf(
                salt,
                *sharedBe32,
                PeerProtocol::SessionInfoString(channel));

            auto expectedServerTag = PeerProtocol::ComputeServerAuthTag(sessionKeys.handshakeAuthKey, transcriptHash);
            auto serverSignPayload = PeerProtocol::BuildServerIdSignPayload(transcriptHash);
            if (!PeerProtocol::ConstantTimeEqual(serverTag->data(), expectedServerTag.data(), 32)
                || !PeerCrypto::EcdsaVerifyRaw64(*serverIdPub, serverSignPayload.data(), serverSignPayload.size(), *serverSig))
            {
                CloseSocketSafe(sock);
                if (outError) *outError = "code_or_signature_mismatch";
                return false;
            }

            auto clientAuthTag = PeerProtocol::ComputeClientAuthTag(sessionKeys.handshakeAuthKey, transcriptHash);
            auto clientSignPayload = PeerProtocol::BuildClientIdSignPayload(transcriptHash);
            auto clientIdSig = PeerCrypto::EcdsaSignRaw64(localIdCopy, clientSignPayload.data(), clientSignPayload.size());
            if (!clientIdSig)
            {
                CloseSocketSafe(sock);
                if (outError) *outError = "sign_failed";
                return false;
            }

            PeerProtocol::ClientAuthPacket ca{};
            ca.authTagHex = PeerProtocol::BytesToHex(clientAuthTag);
            ca.idSigHex = PeerProtocol::BytesToHex(*clientIdSig);
            if (!SendHandshakeJson(sock, PeerProtocol::SerializeClientAuth(ca)))
            {
                CloseSocketSafe(sock);
                if (outError) *outError = "send_auth_failed";
                return false;
            }

            auto rawAck = RecvHandshakeJson(sock);
            auto ackOpt = rawAck ? PeerProtocol::ParseServerAck(*rawAck) : std::nullopt;
            if (!ackOpt || !ackOpt->ok)
            {
                CloseSocketSafe(sock);
                if (outError) *outError = (ackOpt && !ackOpt->error.empty()) ? ackOpt->error : "ack_rejected";
                return false;
            }

            if (mode == "pair")
            {
                PeerProtocol::TrustedPeerRecord rec{};
                rec.peerHostId = sh.hostId;
                rec.peerHostName = sh.hostName;
                rec.peerOs = sh.os;
                rec.peerIdPubHex = sh.idPubHex;

                std::function<void(PeerProtocol::TrustedPeerRecord const&)> pairCb;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    config.trustedPeer = rec;
                    pairingOpen = false;
                    pairingCode.clear();
                    pairingExpiresAtMs = 0;
                    lastError.clear();
                    pairCb = callbacks.onPairingSucceeded;
                }
                if (pairCb) pairCb(rec);
            }

            auto cipher = std::make_shared<PeerCrypto::SessionCipher>(sessionKeys, /*isClientRole=*/true);
            InstallChannel(isBulk, sock, std::move(cipher), ip);
            return true;
        }

        // =====================================================================
        // UDP 49527 发现与 RTT 探针线程
        // =====================================================================
        void SendUdpBeaconsAndProbes()
        {
            if (udpSock == INVALID_SOCKET) return;

            auto ifaces = LanScanner::ActivePeerInterfaces();
            PeerProtocol::PeerBeaconPacket baseBeacon{};
            std::vector<std::string> probeTargets;
            uint64_t seq = 0;
            {
                std::lock_guard<std::mutex> lock(mutex);
                uint64_t nowMs = SteadyNowMs();
                if (pairingOpen && nowMs >= pairingExpiresAtMs)
                {
                    pairingOpen = false;
                    pairingCode.clear();
                }
                baseBeacon.hostId = config.localHostId;
                baseBeacon.hostName = localHostName;
                baseBeacon.os = "windows";
                baseBeacon.ctrlPort = PeerProtocol::kTcpControlPort;
                baseBeacon.bulkPort = PeerProtocol::kTcpBulkPort;
                baseBeacon.pairingOpen = pairingOpen && !pairingCode.empty();
                baseBeacon.idFingerprint = identity.Fingerprint();
                baseBeacon.tsMs = EpochNowMs();

                seq = ++rttSeq;
                for (auto const& [_, rec] : discovered)
                {
                    for (auto const& ep : rec.selector.AllEndpoints())
                    {
                        if (nowMs <= rec.lastSeenMs + 15000)
                        {
                            probeTargets.push_back(ep.ip);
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

            bool anyWired = false;
            bool anyLinkLocal = false;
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
                    sendToIp(*bcast, bytes);
                }
            }

            // 同步发送全局受限广播 255.255.255.255（符合 Wire Contract Section 1.2）
            baseBeacon.isLinkLocal = anyLinkLocal;
            baseBeacon.isWiredHint = anyWired;
            sendToIp("255.255.255.255", PeerProtocol::EncodeUdpBeaconPacket(baseBeacon));

            // 单播 RTT Ping 探测所有已发现对端候选 IP
            PeerProtocol::PeerRttProbePacket ping{};
            ping.kind = "ping";
            ping.hostId = baseBeacon.hostId;
            ping.seq = seq;
            ping.sentUs = SteadyNowUs();
            auto pingBytes = PeerProtocol::EncodeUdpRttProbePacket(ping);
            for (auto const& ip : probeTargets)
            {
                sendToIp(ip, pingBytes);
            }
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
                    SendUdpBeaconsAndProbes();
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
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        if (beacon->hostId == config.localHostId) continue;

                        bool senderLinkLocal = beacon->isLinkLocal;
                        if (auto ipOpt = LanScanner::ParseIPv4(senderIp))
                        {
                            senderLinkLocal = LanScanner::IsLinkLocalIPv4(*ipOpt);
                        }
                        auto& rec = discovered[beacon->hostId];
                        if (rec.hostId.empty())
                        {
                            rec.hostId = beacon->hostId;
                            rec.firstSeenMs = rxNowMs;
                            changed = true;
                        }
                        if (rec.hostName != beacon->hostName || rec.pairingOpen != beacon->pairingOpen)
                        {
                            changed = true;
                        }
                        rec.hostName = beacon->hostName;
                        rec.os = beacon->os;
                        rec.idFingerprint = beacon->idFingerprint;
                        rec.pairingOpen = beacon->pairingOpen;
                        rec.lastSeenMs = rxNowMs;
                        rec.selector.UpsertBeacon(
                            senderIp,
                            beacon->ctrlPort,
                            beacon->bulkPort,
                            senderLinkLocal,
                            beacon->isWiredHint || senderLinkLocal,
                            rxNowMs);
                        rec.selector.SelectBest(rxNowMs);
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
        // 连接监督线程：心跳发送 / 心跳超时故障切换 / 滞回升轨 / 自动 resume & bulk 拨号
        // =====================================================================
        void SupervisorLoop()
        {
            uint64_t lastHeartbeatSentMs = 0;
            while (running.load(std::memory_order_acquire))
            {
                ::Sleep(400);
                if (!running.load(std::memory_order_acquire)) break;

                uint64_t nowMs = SteadyNowMs();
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
                            bool switched = false;
                            desiredEp = it->second.selector.SelectBest(nowMs, &switched);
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
                                else if (ctrlCopy && switched && ctrlCopy->peerIp != desiredEp->ip
                                    && canInitiate && (nowMs - lastDialAttemptMs) >= 2000)
                                {
                                    // 滞回选路判定出现更优直连网线端点：无缝切换升级！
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
                    if (PerformClientHandshake(desiredEp->ip, desiredEp->ctrlPort, "resume", "control", ""))
                    {
                        // Control 通道就绪后立即拉起 Bulk 通道供 Phase 3 大文件传输复用
                        PerformClientHandshake(desiredEp->ip, desiredEp->bulkPort, "resume", "bulk", "");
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
                    PerformClientHandshake(desiredEp->ip, desiredEp->bulkPort, "resume", "bulk", "");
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
            if (!m_impl->EnsureIdentityLoaded())
            {
                return false;
            }
        }

        // 1. 创建 UDP 49527 发现与 RTT 探针套接字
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

        // 2. 创建 TCP Control (49528) 与 Bulk (49529) 监听套接字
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
        m_impl->EnsureIdentityLoaded();
    }

    std::string Manager::OpenPairingCode()
    {
        std::string code = PeerCrypto::GenerateSixDigitPairingCode();
        {
            std::lock_guard<std::mutex> lock(m_impl->mutex);
            m_impl->pairingCode = code;
            m_impl->pairingOpen = true;
            m_impl->pairingExpiresAtMs = SteadyNowMs() + PeerProtocol::kPairingCodeTtlMs;
            m_impl->lastError.clear();
        }
        m_impl->NotifyStateChanged();
        return code;
    }

    void Manager::ClosePairingCode()
    {
        {
            std::lock_guard<std::mutex> lock(m_impl->mutex);
            m_impl->pairingOpen = false;
            m_impl->pairingCode.clear();
            m_impl->pairingExpiresAtMs = 0;
        }
        m_impl->NotifyStateChanged();
    }

    bool Manager::PairWithHost(std::string const& targetHostId, std::string const& sixDigitCode)
    {
        std::string ip;
        uint16_t port = PeerProtocol::kTcpControlPort;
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
            port = ep->ctrlPort;
        }
        return PairWithEndpoint(ip, port, sixDigitCode);
    }

    bool Manager::PairWithEndpoint(std::string const& ip, uint16_t ctrlPort, std::string const& sixDigitCode)
    {
        if (ip.empty() || sixDigitCode.size() != 6) return false;
        {
            std::lock_guard<std::mutex> lock(m_impl->mutex);
            m_impl->connecting = true;
            m_impl->lastError.clear();
        }
        m_impl->NotifyStateChanged();

        std::thread([this, ip, ctrlPort, sixDigitCode] {
            std::string err;
            bool ok = m_impl->PerformClientHandshake(ip, ctrlPort, "pair", "control", sixDigitCode, &err);
            if (!ok)
            {
                std::function<void(std::string const&)> failCb;
                {
                    std::lock_guard<std::mutex> lock(m_impl->mutex);
                    m_impl->connecting = false;
                    m_impl->lastError = err.empty() ? "配对失败" : err;
                    failCb = m_impl->callbacks.onPairingFailed;
                }
                if (failCb) failCb(err);
                m_impl->NotifyStateChanged();
            }
        }).detach();
        return true;
    }

    void Manager::Unpair()
    {
        {
            std::lock_guard<std::mutex> lock(m_impl->mutex);
            m_impl->config.trustedPeer.reset();
            m_impl->pairingOpen = false;
            m_impl->pairingCode.clear();
            m_impl->lastError.clear();
        }
        m_impl->DropChannel(false, 0);
        m_impl->DropChannel(true, 0);
        m_impl->NotifyStateChanged();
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

namespace PeerLink
{
    struct Manager::Impl
    {
        StateSnapshot snapshot{};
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
    std::string Manager::OpenPairingCode() { return "123456"; }
    void Manager::ClosePairingCode() {}
    bool Manager::PairWithHost(std::string const&, std::string const&) { return false; }
    bool Manager::PairWithEndpoint(std::string const&, uint16_t, std::string const&) { return false; }
    void Manager::Unpair() { m_impl->snapshot.paired = false; }
    bool Manager::SendControlMessage(PeerProtocol::PeerMessageType, uint8_t const*, size_t, uint16_t) { return false; }
    bool Manager::SendControlJson(PeerProtocol::PeerMessageType, std::string_view, uint16_t) { return false; }
    bool Manager::SendBulkMessage(PeerProtocol::PeerMessageType, uint8_t const*, size_t, uint16_t) { return false; }
    StateSnapshot Manager::GetStateSnapshot() const { return m_impl->snapshot; }
} // namespace PeerLink

#endif
