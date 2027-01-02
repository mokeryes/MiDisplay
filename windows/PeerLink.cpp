#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

// 严格遵守 Winsock2 头文件顺序：winsock2.h 必须在 windows.h 及任何项目头文件之前
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <windows.h>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "iphlpapi.lib")

#endif // _WIN32

#include "PeerLink.h"
#include "LanScanner.h"

#ifdef _WIN32

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <random>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "AppLogger.h"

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

        struct SendAllResult
        {
            bool ok{ false };
            size_t bytesSent{ 0 };
            int wsaError{ 0 };
        };

        SendAllResult SendAllDetailed(SOCKET s, uint8_t const* data, size_t len) noexcept
        {
            SendAllResult res{};
            while (res.bytesSent < len)
            {
                int n = ::send(
                    s,
                    reinterpret_cast<char const*>(data + res.bytesSent),
                    static_cast<int>(std::min<size_t>(len - res.bytesSent, 65536)),
                    0);
                if (n <= 0)
                {
                    res.wsaError = (n == SOCKET_ERROR) ? ::WSAGetLastError() : 0;
                    res.ok = false;
                    return res;
                }
                res.bytesSent += static_cast<size_t>(n);
            }
            res.ok = true;
            return res;
        }

        bool SendAll(SOCKET s, uint8_t const* data, size_t len) noexcept
        {
            return SendAllDetailed(s, data, len).ok;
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

        // ---- 日志（统一接入 AppLogger，Topology 类别）----
        void LogInfo(std::string const& message)
        {
            MiDisplay::AppLogger::Shared().Info(message, MiDisplay::LogCategory::Topology);
        }

        void LogWarn(std::string const& message)
        {
            MiDisplay::AppLogger::Shared().Warn(message, MiDisplay::LogCategory::Topology);
        }

        char const* TransportName(TransportKind kind) noexcept
        {
            switch (kind)
            {
            case TransportKind::Wired: return "wired";
            case TransportKind::Wifi: return "wifi";
            default: return "unknown";
            }
        }

        TransportKind ToTransportKind(LanScanner::LocalInterfaceTransport t) noexcept
        {
            switch (t)
            {
            case LanScanner::LocalInterfaceTransport::Wired: return TransportKind::Wired;
            case LanScanner::LocalInterfaceTransport::Wifi: return TransportKind::Wifi;
            default: return TransportKind::Unknown;
            }
        }

        // 从 sockaddr_storage 提取干净对端地址：::ffff:a.b.c.d 还原为 IPv4；原生 IPv6 保留 sin6_scope_id
        struct SockEndpoint
        {
            std::string ip;
            uint32_t scopeId{ 0 };
            bool isIpv6{ false };
        };

        SockEndpoint ParseSockaddr(sockaddr_storage const& ss)
        {
            SockEndpoint out;
            if (ss.ss_family == AF_INET)
            {
                auto const* sin = reinterpret_cast<sockaddr_in const*>(&ss);
                char buf[INET_ADDRSTRLEN]{};
                if (::inet_ntop(AF_INET, const_cast<IN_ADDR*>(&sin->sin_addr), buf, sizeof(buf)))
                {
                    out.ip = buf;
                }
            }
            else if (ss.ss_family == AF_INET6)
            {
                auto const* sin6 = reinterpret_cast<sockaddr_in6 const*>(&ss);
                if (IN6_IS_ADDR_V4MAPPED(&sin6->sin6_addr))
                {
                    IN_ADDR v4{};
                    std::memcpy(&v4, &sin6->sin6_addr.s6_addr[12], sizeof(v4));
                    char buf[INET_ADDRSTRLEN]{};
                    if (::inet_ntop(AF_INET, &v4, buf, sizeof(buf)))
                    {
                        out.ip = buf;
                    }
                }
                else
                {
                    char buf[INET6_ADDRSTRLEN]{};
                    if (::inet_ntop(AF_INET6, const_cast<IN6_ADDR*>(&sin6->sin6_addr), buf, sizeof(buf)))
                    {
                        out.ip = LanScanner::SplitScopedIP(buf).address;
                        out.scopeId = static_cast<uint32_t>(sin6->sin6_scope_id);
                        out.isIpv6 = true;
                    }
                }
            }
            return out;
        }

        // "%12" / "%Ethernet" -> ifIndex；无法解析返回 0
        uint32_t ParseScopeId(std::string const& scope)
        {
            if (scope.empty()) return 0;
            bool numeric = true;
            for (char ch : scope)
            {
                if (ch < '0' || ch > '9') { numeric = false; break; }
            }
            if (numeric)
            {
                unsigned long v = std::strtoul(scope.c_str(), nullptr, 10);
                return static_cast<uint32_t>(v);
            }
            return static_cast<uint32_t>(::if_nametoindex(scope.c_str()));
        }

        // 对端 IPv4 与本机某个物理有线口同子网（或同为 169.254/16 APIPA）时，返回该有线口源 IPv4，
        // 用于 bind() 强制从有线物理口出站，防止被 VPN / Wintun 路由劫持。无匹配返回空串。
        std::string ResolveWiredBindIpv4(std::string const& peerIp)
        {
            auto peer = LanScanner::ParseIPv4(peerIp);
            if (!peer) return {};
            for (auto const& iface : LanScanner::ActivePeerInterfaces())
            {
                if (!iface.isWiredHint) continue;
                auto src = LanScanner::ParseIPv4(iface.ipv4);
                auto mask = LanScanner::ParseIPv4(iface.netmask);
                if (!src || !mask) continue;
                if ((*src & *mask) == (*peer & *mask)) return iface.ipv4;
                if (LanScanner::IsLinkLocalIPv4(*src) && LanScanner::IsLinkLocalIPv4(*peer)) return iface.ipv4;
            }
            return {};
        }

        struct LocalEndpointProbe
        {
            std::string localIp;
            TransportKind transport{ TransportKind::Unknown };
            bool isLinkLocal{ false };
            uint32_t scopeId{ 0 };
        };

        // 读取 socket 真实本机出站端点并判定介质：
        //  - AF_INET / ::ffff:a.b.c.d：按本机 IPv4 查适配器类型；
        //  - 原生 IPv6：以 sin6_scope_id（缺失则用 fallbackScopeId）反查适配器介质，并标记 Link-Local。
        LocalEndpointProbe ProbeChannelLocalEndpoint(SOCKET s, uint32_t fallbackScopeId)
        {
            LocalEndpointProbe out;
            sockaddr_storage local{};
            int localLen = static_cast<int>(sizeof(local));
            if (::getsockname(s, reinterpret_cast<sockaddr*>(&local), &localLen) != 0)
            {
                return out;
            }
            SockEndpoint ep = ParseSockaddr(local);
            out.localIp = ep.ip;
            if (ep.ip.empty())
            {
                return out;
            }
            if (!ep.isIpv6)
            {
                if (auto ipOpt = LanScanner::ParseIPv4(ep.ip))
                {
                    out.isLinkLocal = LanScanner::IsLinkLocalIPv4(*ipOpt);
                    out.transport = ToTransportKind(LanScanner::ProbeLocalInterfaceTransport(*ipOpt));
                }
            }
            else
            {
                uint32_t scope = ep.scopeId != 0 ? ep.scopeId : fallbackScopeId;
                out.scopeId = scope;
                out.isLinkLocal = LanScanner::IsIPv6LinkLocal(ep.ip);
                out.transport = ToTransportKind(LanScanner::ClassifyInterfaceByIfIndex(scope));
            }
            return out;
        }

        // 双栈出站连接：IPv4（可选先 bind 到物理有线口源 IP）/ IPv6（Link-Local 必须带 scope_id=ifIndex）
        SOCKET ConnectTcpWithTimeout(
            std::string const& ip,
            uint16_t port,
            int timeoutMs,
            uint32_t scopeId = 0,
            std::string const& bindLocalIpv4 = {})
        {
            bool const isV6 = (ip.find(':') != std::string::npos);

            sockaddr_storage target{};
            int targetLen = 0;
            if (isV6)
            {
                sockaddr_in6 a6{};
                a6.sin6_family = AF_INET6;
                a6.sin6_port = ::htons(port);
                if (::inet_pton(AF_INET6, ip.c_str(), &a6.sin6_addr) != 1)
                {
                    return INVALID_SOCKET;
                }
                if (IN6_IS_ADDR_LINKLOCAL(&a6.sin6_addr))
                {
                    if (scopeId == 0) return INVALID_SOCKET; // fe80:: 无 scope 不可路由
                    a6.sin6_scope_id = scopeId;
                }
                std::memcpy(&target, &a6, sizeof(a6));
                targetLen = static_cast<int>(sizeof(a6));
            }
            else
            {
                sockaddr_in a4{};
                a4.sin_family = AF_INET;
                a4.sin_port = ::htons(port);
                if (::inet_pton(AF_INET, ip.c_str(), &a4.sin_addr) != 1)
                {
                    return INVALID_SOCKET;
                }
                std::memcpy(&target, &a4, sizeof(a4));
                targetLen = static_cast<int>(sizeof(a4));
            }

            SOCKET s = ::socket(isV6 ? AF_INET6 : AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (s == INVALID_SOCKET) return INVALID_SOCKET;

            if (!isV6 && !bindLocalIpv4.empty())
            {
                sockaddr_in src{};
                src.sin_family = AF_INET;
                src.sin_port = 0;
                if (::inet_pton(AF_INET, bindLocalIpv4.c_str(), &src.sin_addr) != 1
                    || ::bind(s, reinterpret_cast<sockaddr*>(&src), sizeof(src)) != 0)
                {
                    ::closesocket(s);
                    return INVALID_SOCKET;
                }
            }

            u_long nonBlocking = 1;
            ::ioctlsocket(s, FIONBIO, &nonBlocking);

            int rc = ::connect(s, reinterpret_cast<sockaddr*>(&target), targetLen);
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

        // 双栈监听：优先 AF_INET6 + IPV6_V6ONLY=0 绑定 in6addr_any（同时接收 IPv4 映射连接），失败回退 AF_INET
        SOCKET CreateTcpListener(uint16_t port) noexcept
        {
            SOCKET s6 = ::socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP);
            if (s6 != INVALID_SOCKET)
            {
                DWORD v6Only = 0;
                ::setsockopt(s6, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<char const*>(&v6Only), sizeof(v6Only));
                BOOL reuse6 = TRUE;
                ::setsockopt(s6, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<char const*>(&reuse6), sizeof(reuse6));

                sockaddr_in6 addr6{};
                addr6.sin6_family = AF_INET6;
                addr6.sin6_addr = in6addr_any;
                addr6.sin6_port = ::htons(port);
                if (::bind(s6, reinterpret_cast<sockaddr*>(&addr6), sizeof(addr6)) == 0
                    && ::listen(s6, 16) == 0)
                {
                    return s6;
                }
                ::closesocket(s6);
            }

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

        // OS 单播地址变化通知的共享状态（回调线程只写原子量，监督线程防抖后消费）
        struct NetChangeSink
        {
            std::atomic<bool> pending{ false };
            std::atomic<uint64_t> tickMs{ 0 };
        };

        VOID WINAPI UnicastIpChangeCallback(PVOID context, PMIB_UNICASTIPADDRESS_ROW, MIB_NOTIFICATION_TYPE)
        {
            auto* sink = static_cast<NetChangeSink*>(context);
            if (!sink) return;
            sink->tickMs.store(SteadyNowMs(), std::memory_order_release);
            sink->pending.store(true, std::memory_order_release);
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
            // IPv6 Link-Local 端点对应的本机 scope_id（ifIndex）：同一 fe80:: 必须经收到它的网卡回拨
            std::unordered_map<std::string, uint32_t> ipScopes;
        };

        struct ActiveChannel
        {
            SOCKET sock{ INVALID_SOCKET };
            bool isBulk{ false };
            std::string peerIp;          // 无 scope 的干净对端地址
            uint32_t peerScopeId{ 0 };   // IPv6 Link-Local 的 scope_id（Bulk 通道复用同一物理口）
            std::string bindLocalIpv4;   // 出站 IPv4 绑定的物理有线口源 IP（Bulk 通道复用）
            bool dialedByUs{ false };    // true = 本机主动出站建立（false = 对端入站）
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

        // 权威网络时钟校准器与 16 样本控制信道 RTT 统计器
        mutable PeerLayout::CanonicalClock canonicalClock;
        ControlRttTracker controlRttTracker{ ControlRttTracker::kDefaultCapacity, ControlRttTracker::kDefaultSpikeThresholdMs };
        TransportKind peerTransport{ TransportKind::Unknown };

        // Phase 3 Rust core-rs 协同桥接（非拥有指针；严禁在持 mutex 时调用 Bridge 方法）
        std::atomic<MiDisplay::Synergy::RustSynergyBridge*> synergyBridge{ nullptr };
        std::string registeredRustPeerId;

        // Symmetric KVM v2 微秒级 0x35 乒乓时钟同步器与高频调度状态
        mutable std::mutex clockSyncMutex;
        PeerProtocol::PeerClockSync clockSync;
        std::atomic<bool> peerSupportsSymmetricV2{ false };
        std::atomic<bool> clockSyncHighRate{ false };
        std::mutex clockSyncWakeMutex;
        std::condition_variable clockSyncWakeCv;
        int clockSyncBurstRemaining{ 0 };
        bool clockSyncWakeImmediate{ false };
        std::thread clockSyncThread;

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
        std::thread bulkSendThread;
        std::thread wiredUpgradeThread;

        // Bulk Priority + DRR 发送调度器（P0 > P1 > P2，单流背压 2 帧，支持暂停/取消 PurgeStream）
        ClipboardSync::BulkFrameScheduler bulkScheduler;

        // IPv6 链路本地组播发现（ff02::1:49527）
        SOCKET udp6Sock{ INVALID_SOCKET };
        std::mutex udpSendMutex; // 保护 udpSock / udp6Sock 上的 IP_UNICAST_IF / IPV6_MULTICAST_IF 与发送序列
        std::unordered_set<uint32_t> joinedMcastIfs;

        // OS 网卡插拔监听
        NetChangeSink netSink;
        HANDLE netNotifyHandle{ nullptr };

        // 对端带内通告的物理端点 + 有线升轨阶梯退避（3s -> 10s -> 30s）
        std::unordered_map<std::string, std::vector<PeerProtocol::PeerAdvertisedEndpoint>> peerAdvertised;
        int wiredBackoffStep{ 0 };
        uint64_t nextWiredUpgradeMs{ 0 };
        std::atomic<bool> upgradeDialInFlight{ false };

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
            bool fromBeacon = false,
            uint32_t scopeId = 0)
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
            else if (LanScanner::IsIPv6LinkLocal(ip))
            {
                senderLinkLocal = true;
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
            if (scopeId != 0)
            {
                rec.ipScopes[ip] = scopeId;
            }
            rec.selector.UpsertBeacon(
                ip,
                ctrlPort > 0 ? ctrlPort : PeerProtocol::kTcpControlPort,
                bulkPort > 0 ? bulkPort : PeerProtocol::kTcpBulkPort,
                senderLinkLocal,
                // IPv4 169.254/16 APIPA 视为有线直连；IPv6 fe80:: 既可能在有线也可能在 Wi-Fi 上，必须依赖真实介质提示
                isWiredHint || (senderLinkLocal && ip.find(':') == std::string::npos),
                nowMs,
                fromBeacon);
            bool switched = false;
            rec.selector.SelectBest(nowMs, &switched);
            return changed || switched;
        }

        uint32_t ScopeForIpLocked(std::string const& hostId, std::string const& ip) const
        {
            auto it = discovered.find(hostId);
            if (it != discovered.end())
            {
                auto sit = it->second.ipScopes.find(ip);
                if (sit != it->second.ipScopes.end()) return sit->second;
            }
            for (auto const& [hid, rec] : discovered)
            {
                auto sit = rec.ipScopes.find(ip);
                if (sit != rec.ipScopes.end()) return sit->second;
            }
            return 0;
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
            if (snap.bulkConnected) snap.bulkSessionGeneration = bulkChannel->generation;
            if (!snap.paired)
            {
                snap.state = connecting ? ConnectionState::Connecting : ConnectionState::Unpaired;
            }
            else if (snap.controlConnected)
            {
                snap.state = ConnectionState::Connected;
                snap.controlSessionGeneration = controlChannel->generation;
                snap.activePeerIp = controlChannel->peerIp;
                snap.activePeerScopeId = controlChannel->peerScopeId;
                snap.activeIsLinkLocal = controlChannel->isLinkLocal;
                snap.isLinkLocal = controlChannel->isLinkLocal;
                snap.activeIsWired = controlChannel->isWired;
                snap.activeLocalIp = controlChannel->localIp;
                snap.activeLocalTransport = controlChannel->localTransport;
                snap.peerTransport = peerTransport;
                snap.rttSampleCount = controlRttTracker.SampleCount();
                snap.rttLatestMs = controlRttTracker.LatestMs();
                snap.rttMedianMs = controlRttTracker.MedianMs();
                snap.rttMaxMs = controlRttTracker.MaxMs();
                snap.rttSpikeCount = controlRttTracker.SpikeCount();
            }
            else
            {
                snap.state = connecting ? ConnectionState::Connecting : ConnectionState::Disconnected;
            }
            snap.peerSupportsSymmetricV2 = peerSupportsSymmetricV2.load(std::memory_order_acquire);
            {
                std::lock_guard<std::mutex> clkLock(clockSyncMutex);
                snap.clockSynchronized = clockSync.IsSynchronized();
                snap.clockMinRttUs = clockSync.MinRttUs();
                snap.clockEpsilonUs = clockSync.EpsilonUs();
                snap.clockPeerMinusLocalOffsetUs = clockSync.PeerMinusLocalOffsetUs();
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
            if (snap.controlConnected && snap.activeRttMs < 0 && snap.rttSampleCount > 0)
            {
                snap.activeRttMs = static_cast<int>(snap.rttLatestMs);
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
            std::shared_ptr<ActiveChannel> companionBulk;
            std::string failedIp;
            std::string peerHostId;
            std::string unregRustPeerId;
            {
                std::lock_guard<std::mutex> lock(mutex);
                auto& slot = isBulk ? bulkChannel : controlChannel;
                if (!slot) return;
                if (expectedGen != 0 && slot->generation != expectedGen) return;
                dropped = std::move(slot);
                failedIp = dropped->peerIp;
                if (!isBulk)
                {
                    unregRustPeerId = std::move(registeredRustPeerId);
                    registeredRustPeerId.clear();
                    controlRttTracker.Reset();
                    peerTransport = TransportKind::Unknown;
                    peerSupportsSymmetricV2.store(false, std::memory_order_release);
                    {
                        std::lock_guard<std::mutex> clkLock(clockSyncMutex);
                        clockSync.Reset();
                    }
                    {
                        std::lock_guard<std::mutex> wakeLock(clockSyncWakeMutex);
                        clockSyncBurstRemaining = 0;
                        clockSyncWakeImmediate = false;
                    }
                    clockSyncWakeCv.notify_all();
                }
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
                // 仅在真正失去当前唯一 Control（controlChannel 已为空）时一并清理旧 Bulk，
                // 且不误杀已为新连接建立的更新一代 Bulk 通道
                if (!isBulk && !controlChannel && bulkChannel
                    && (bulkChannel->peerIp == dropped->peerIp || bulkChannel->generation <= dropped->generation + 1))
                {
                    companionBulk = std::move(bulkChannel);
                }
            }
            if (dropped)
            {
                LogInfo(std::string("PeerLink ") + (isBulk ? "bulk" : "control") + " channel dropped: peer="
                    + dropped->peerIp + " medium=" + TransportName(dropped->localTransport)
                    + (dropped->isLinkLocal ? " link-local" : ""));
                if (!isBulk && dropped->isWired && running.load(std::memory_order_acquire))
                {
                    LogInfo("PeerLink wired link lost; falling back to the best known wireless endpoint");
                }
                if (!isBulk && !unregRustPeerId.empty())
                {
                    if (auto* bridge = synergyBridge.load(std::memory_order_acquire))
                    {
                        (void)bridge->UnregisterPeer(unregRustPeerId);
                    }
                }
                std::lock_guard<std::mutex> sl(dropped->sendLock);
                CloseSocketSafe(dropped->sock);
            }
            if (companionBulk)
            {
                LogInfo("PeerLink bulk channel dropped with control: peer=" + companionBulk->peerIp);
                std::lock_guard<std::mutex> sl(companionBulk->sendLock);
                CloseSocketSafe(companionBulk->sock);
            }
            if ((isBulk && dropped) || companionBulk)
            {
                bulkScheduler.FlushAndFailWaiters();
            }
            NotifyStateChanged();
        }

        void InstallChannel(
            bool isBulk,
            SOCKET sock,
            std::string peerIp,
            uint32_t peerScopeId = 0,
            std::string bindLocalIpv4 = {},
            bool dialedByUs = false)
        {
            auto ch = std::make_shared<ActiveChannel>();
            ch->sock = sock;
            ch->isBulk = isBulk;
            ch->peerIp = peerIp;
            ch->peerScopeId = peerScopeId;
            ch->bindLocalIpv4 = std::move(bindLocalIpv4);
            ch->dialedByUs = dialedByUs;

            // 读取 socket 真实本机出站端点（AF_INET / AF_INET6），并探测其所在网卡介质（有线 / 无线）
            LocalEndpointProbe probe = ProbeChannelLocalEndpoint(sock, peerScopeId);
            if (ch->peerScopeId == 0 && LanScanner::IsIPv6LinkLocal(peerIp) && probe.scopeId != 0)
            {
                ch->peerScopeId = probe.scopeId;
            }
            ch->localIp = probe.localIp;
            ch->localTransport = probe.transport;
            bool const localIsLinkLocal = probe.isLinkLocal;
            bool const peerIsLinkLocal = LanScanner::IsLinkLocalAddress(peerIp);
            ch->isLinkLocal = localIsLinkLocal || peerIsLinkLocal;
            ch->isWired = (ch->localTransport == TransportKind::Wired);
            ch->connectedAtMs = SteadyNowMs();
            ch->lastActivityMs = ch->connectedAtMs;

            std::shared_ptr<ActiveChannel> oldChannel;
            std::thread oldThread;
            std::string prevRustPeerId;
            std::string newRustPeerId;
            std::string newRustPeerOs;
            {
                std::lock_guard<std::mutex> lock(mutex);
                ch->generation = nextChannelGen++;
                auto& slot = isBulk ? bulkChannel : controlChannel;
                oldChannel = std::move(slot);
                slot = ch;
                if (!isBulk)
                {
                    prevRustPeerId = std::move(registeredRustPeerId);
                    registeredRustPeerId.clear();
                    if (config.IsPaired() && !config.trustedPeer->peerHostId.empty())
                    {
                        newRustPeerId = config.trustedPeer->peerHostId;
                        newRustPeerOs = config.trustedPeer->peerOs;
                        registeredRustPeerId = newRustPeerId;
                    }
                    connecting = false;
                    dialingHostId.clear();
                    dialingIp.clear();
                    lastError.clear();
                    controlRttTracker.Reset();
                    peerTransport = TransportKind::Unknown;
                    peerSupportsSymmetricV2.store(false, std::memory_order_release);
                    {
                        std::lock_guard<std::mutex> clkLock(clockSyncMutex);
                        clockSync.Reset();
                    }
                    {
                        std::lock_guard<std::mutex> wakeLock(clockSyncWakeMutex);
                        clockSyncBurstRemaining = 0;
                        clockSyncWakeImmediate = true;
                    }
                    clockSyncWakeCv.notify_all();
                }
                auto& thr = isBulk ? bulkReadThread : ctrlReadThread;
                oldThread = std::move(thr);
            }

            if (oldChannel)
            {
                std::lock_guard<std::mutex> sl(oldChannel->sendLock);
                CloseSocketSafe(oldChannel->sock);
            }
            if (isBulk && oldChannel)
            {
                bulkScheduler.FlushAndFailWaiters();
            }
            if (oldThread.joinable())
            {
                if (oldThread.get_id() == std::this_thread::get_id()) oldThread.detach();
                else oldThread.join();
            }
            LogInfo(std::string("PeerLink TCP ") + (isBulk ? "bulk" : "control") + " established: peer=" + peerIp
                + (peerScopeId != 0 ? ("%" + std::to_string(peerScopeId)) : std::string())
                + " local=" + ch->localIp + " medium=" + TransportName(ch->localTransport)
                + (ch->isLinkLocal ? " link-local" : "")
                + (dialedByUs ? " (outbound)" : " (inbound)"));
            if (!isBulk)
            {
                if (auto* bridge = synergyBridge.load(std::memory_order_acquire))
                {
                    if (!prevRustPeerId.empty() && prevRustPeerId != newRustPeerId)
                    {
                        (void)bridge->UnregisterPeer(prevRustPeerId);
                    }
                    if (!newRustPeerId.empty())
                    {
                        (void)bridge->RegisterPeer(
                            newRustPeerId,
                            MiDisplay::Synergy::HostOsKindFromTag(newRustPeerOs));
                    }
                }
            }
            // 先推送新通道状态快照（保证上层 AppState::HandlePeerStateChanged 严格排在后续新通道首包 0x40 之前）
            NotifyStateChanged();

            std::thread staleReadThread;
            {
                std::lock_guard<std::mutex> lock(mutex);
                auto& slot = isBulk ? bulkChannel : controlChannel;
                if (running.load(std::memory_order_acquire) && slot == ch)
                {
                    auto& thr = isBulk ? bulkReadThread : ctrlReadThread;
                    if (thr.joinable())
                    {
                        staleReadThread = std::move(thr);
                    }
                    thr = std::thread([this, isBulk, ch] {
                        ChannelReadLoop(isBulk, ch);
                    });
                }
            }
            if (staleReadThread.joinable())
            {
                if (staleReadThread.get_id() == std::this_thread::get_id()) staleReadThread.detach();
                else staleReadThread.join();
            }
        }

        // Synergy v2 握手后 12B 大端明文二进制帧发送（无密文、无 GCM Tag）
        // 闭合 W4：遇到任意写错误或半帧写超时（WSAETIMEDOUT）立即拆除损坏 TCP 通道，避免后续复用帧头错位
        bool SendFrameOnChannel(
            std::shared_ptr<ActiveChannel> const& ch,
            PeerProtocol::PeerMessageType msgType,
            uint8_t const* payload,
            size_t payloadLen,
            uint16_t streamId)
        {
            if (!ch) return false;
            SendAllResult sendRes{};
            uint64_t chGen = 0;
            bool chIsBulk = false;
            bool attempted = false;
            {
                std::unique_lock<std::mutex> lock(ch->sendLock, std::defer_lock);
                if (msgType == PeerProtocol::PeerMessageType::KvmEdgeGlow)
                {
                    // Decorative frames have no queue. Yield to input, audio or a
                    // congested socket before assigning a sequence number.
                    if (!lock.try_lock() || ch->sock == INVALID_SOCKET) return false;
                    WSAPOLLFD fd{ ch->sock, POLLWRNORM, 0 };
                    if (WSAPoll(&fd, 1, 0) != 1 || !(fd.revents & POLLWRNORM)) return false;
                }
                else
                {
                    lock.lock();
                }
                if (ch->sock == INVALID_SOCKET) return false;
                chGen = ch->generation;
                chIsBulk = ch->isBulk;
                uint32_t seq = ch->sendSeq.fetch_add(1, std::memory_order_relaxed) + 1u;
                auto wire = PeerProtocol::EncodePlainFrame(msgType, payload, payloadLen, streamId, seq, 0);
                if (!wire) return false;
                attempted = true;
                sendRes = SendAllDetailed(ch->sock, wire->data(), wire->size());
            }
            if (attempted && !sendRes.ok)
            {
                LogWarn(std::string("PeerLink ") + (chIsBulk ? "bulk" : "control")
                    + " send failed (bytesSent=" + std::to_string(sendRes.bytesSent)
                    + " wsa=" + std::to_string(sendRes.wsaError)
                    + "); dropping channel to prevent half-frame framing desync");
                DropChannel(chIsBulk, chGen);
                return false;
            }
            return sendRes.ok;
        }

        // Bulk 专用调度发送线程：按 P0 > P1 > P2(DRR) 从 bulkScheduler 出队并写出，彻底解除多流队头阻塞
        void BulkSendLoop()
        {
            while (running.load(std::memory_order_acquire))
            {
                auto frameOpt = bulkScheduler.Dequeue();
                if (!frameOpt.has_value())
                {
                    if (!running.load(std::memory_order_acquire))
                    {
                        break;
                    }
                    continue;
                }
                std::shared_ptr<ActiveChannel> ch;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    ch = bulkChannel;
                }
                if (!ch || ch->sock == INVALID_SOCKET)
                {
                    bulkScheduler.FlushAndFailWaiters();
                    continue;
                }
                (void)SendFrameOnChannel(
                    ch,
                    frameOpt->msgType,
                    frameOpt->payload.data(),
                    frameOpt->payload.size(),
                    frameOpt->streamId);
            }
        }

        void ChannelReadLoop(bool isBulk, std::shared_ptr<ActiveChannel> ch)
        {
            MiDisplay::AppLogger::ScopedAsyncLog const asyncLog(!isBulk);
            if (!isBulk)
            {
                // 控制通道读线程承载心跳 + Soft KVM 0x30..0x34 高频输入帧：提升优先级避免被 UI / 扫描线程抢占造成抖动
                ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
            }
            SetSocketTimeouts(ch->sock, 500, 2000);
            std::vector<uint8_t> readBuf(isBulk ? 65536u : 8192u);
            PeerProtocol::PlainFrameStreamDecoder decoder;
            std::vector<PeerProtocol::PlainFrame> frames;
            frames.reserve(16);

            bool shouldStop = false;
            std::string endReason = "stopped";
            uint64_t lastBurstLogMs = 0;
            while (running.load(std::memory_order_acquire) && !shouldStop)
            {
                int n = ::recv(
                    ch->sock,
                    reinterpret_cast<char*>(readBuf.data()),
                    static_cast<int>(readBuf.size()),
                    0);
                if (n == SOCKET_ERROR)
                {
                    int const wsaErr = ::WSAGetLastError();
                    if (wsaErr == WSAETIMEDOUT)
                    {
                        // 空闲等待继续循环，由 supervisor 检测心跳超时
                        continue;
                    }
                    endReason = "recv_error(wsa=" + std::to_string(wsaErr) + ")";
                    break;
                }
                if (n <= 0)
                {
                    endReason = "peer_closed";
                    break;
                }

                frames.clear();
                if (!decoder.Feed(readBuf.data(), static_cast<size_t>(n), frames))
                {
                    endReason = "frame_decode_error";
                    break;
                }
                if (frames.empty())
                {
                    continue;
                }

                ch->lastActivityMs = SteadyNowMs();

                // 单次 recv() 解出 >= 4 帧：对端突发 / 本端读线程被延迟调度的征兆，限频（2s）告警便于排查 Soft KVM 抖动
                if (frames.size() >= 4)
                {
                    uint64_t const burstNowMs = ch->lastActivityMs;
                    if (lastBurstLogMs == 0 || (burstNowMs - lastBurstLogMs) >= 2000)
                    {
                        lastBurstLogMs = burstNowMs;
                        LogWarn(std::string("PeerLink ") + (isBulk ? "bulk" : "control") + " recv() burst: "
                            + std::to_string(frames.size()) + " frames in " + std::to_string(n) + " bytes (peer="
                            + ch->peerIp + ", medium=" + TransportName(ch->localTransport) + ")");
                    }
                }

                Callbacks::MessageHandler cb;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    cb = isBulk ? callbacks.onBulkMessage : callbacks.onControlMessage;
                }

                for (auto const& frame : frames)
                {
                    auto const& hdr = frame.header;
                    auto const& payload = frame.payload;
                    if (hdr.msgType == PeerProtocol::PeerMessageType::DisplayHandoff
                        && (isBulk || hdr.flags || hdr.streamId || payload.empty()
                            || payload.size() > DisplayHandoff::kMaxPayload)) continue;
                    if (hdr.msgType == PeerProtocol::PeerMessageType::DisplayIdentify
                        && (isBulk || hdr.flags || hdr.streamId || payload.empty()
                            || payload.size() > DisplayIdentify::kMaxPayload)) continue;
                    if (hdr.msgType == PeerProtocol::PeerMessageType::KvmEdgeGlow
                        && (isBulk || hdr.flags || hdr.streamId || payload.size() < 8
                            || payload.size() > 8 + 2 * 255)) continue;

                    if (!isBulk && hdr.msgType == PeerProtocol::PeerMessageType::KvmClockSync)
                    {
                        // 0x35 KvmClockSync 在 CtrlReadLoop 线程原地微秒采样回包，绝不切主线程
                        int64_t const recvMonoUs = PeerProtocol::MonotonicNowUs();
                        if (auto pkt = PeerProtocol::DecodeKvmClockSync(payload))
                        {
                            if (pkt->IsPing())
                            {
                                PeerProtocol::KvmClockSyncPacket pong{};
                                pong.kind = PeerProtocol::kKvmClockSyncKindPong;
                                pong.t1MonoUs = pkt->t1MonoUs;
                                pong.t2MonoUs = recvMonoUs;
                                pong.t3MonoUs = PeerProtocol::MonotonicNowUs();
                                auto rawPong = PeerProtocol::EncodeKvmClockSync(pong);
                                SendFrameOnChannel(
                                    ch,
                                    PeerProtocol::PeerMessageType::KvmClockSync,
                                    rawPong.data(),
                                    rawPong.size(),
                                    0);
                                if (!peerSupportsSymmetricV2.exchange(true, std::memory_order_acq_rel))
                                {
                                    TriggerClockSyncBurstInternal(8);
                                    NotifyStateChanged();
                                }
                            }
                            else if (pkt->IsPong())
                            {
                                bool const becameV2 = !peerSupportsSymmetricV2.exchange(true, std::memory_order_acq_rel);
                                bool shouldNotify = becameV2;
                                {
                                    std::lock_guard<std::mutex> clkLock(clockSyncMutex);
                                    bool const wasSynced = clockSync.IsSynchronized();
                                    int64_t const prevMinRtt = clockSync.MinRttUs();
                                    if (clockSync.RecordPong(pkt->t1MonoUs, pkt->t2MonoUs, pkt->t3MonoUs, recvMonoUs))
                                    {
                                        if (!wasSynced || std::llabs(clockSync.MinRttUs() - prevMinRtt) >= 100LL)
                                        {
                                            shouldNotify = true;
                                        }
                                    }
                                }
                                if (becameV2)
                                {
                                    TriggerClockSyncBurstInternal(8);
                                }
                                if (shouldNotify)
                                {
                                    NotifyStateChanged();
                                }
                            }
                        }
                        continue;
                    }
                    if (!isBulk && hdr.msgType == PeerProtocol::PeerMessageType::HeartbeatPing)
                    {
                        int64_t const t2MonoUs = PeerProtocol::MonotonicNowUs();
                        std::string pingJson(reinterpret_cast<char const*>(payload.data()), payload.size());
                        auto ping = PeerProtocol::ParseHeartbeatPing(pingJson);
                        int64_t const t1 = ping ? ping->tsMs : PeerProtocol::ParseHeartbeatTsMs(pingJson).value_or(0);
                        std::optional<int64_t> t1MonoOpt;
                        std::optional<int64_t> t2MonoOpt;
                        std::optional<int64_t> t3MonoOpt;
                        if (ping && ping->t1MonoUs.has_value())
                        {
                            t1MonoOpt = *ping->t1MonoUs;
                            t2MonoOpt = t2MonoUs;
                            t3MonoOpt = PeerProtocol::MonotonicNowUs();
                        }
                        std::string reply = PeerProtocol::SerializeHeartbeatPong(
                            EpochNowMs(),
                            t1,
                            PeerProtocol::kKvmSymmetricProtocolVersion,
                            t1MonoOpt,
                            t2MonoOpt,
                            t3MonoOpt);
                        SendFrameOnChannel(
                            ch,
                            PeerProtocol::PeerMessageType::HeartbeatPong,
                            reinterpret_cast<uint8_t const*>(reply.data()),
                            reply.size(),
                            0);
                        if (ping && ping->kvmSymVer.has_value()
                            && *ping->kvmSymVer >= PeerProtocol::kKvmSymmetricProtocolVersion)
                        {
                            if (!peerSupportsSymmetricV2.exchange(true, std::memory_order_acq_rel))
                            {
                                TriggerClockSyncBurstInternal(8);
                                NotifyStateChanged();
                            }
                        }
                        continue;
                    }
                    if (!isBulk && hdr.msgType == PeerProtocol::PeerMessageType::HeartbeatPong)
                    {
                        int64_t const t4MonoUs = PeerProtocol::MonotonicNowUs();
                        std::string pongJson(reinterpret_cast<char const*>(payload.data()), payload.size());
                        if (auto pong = PeerProtocol::ParseHeartbeatPong(pongJson))
                        {
                            bool becameV2 = false;
                            if (pong->kvmSymVer.has_value()
                                && *pong->kvmSymVer >= PeerProtocol::kKvmSymmetricProtocolVersion)
                            {
                                becameV2 = !peerSupportsSymmetricV2.exchange(true, std::memory_order_acq_rel);
                                if (becameV2)
                                {
                                    TriggerClockSyncBurstInternal(8);
                                }
                            }
                            if (pong->t1MonoUs.has_value()
                                && pong->t2MonoUs.has_value()
                                && pong->t3MonoUs.has_value())
                            {
                                std::lock_guard<std::mutex> clkLock(clockSyncMutex);
                                (void)clockSync.RecordPong(*pong->t1MonoUs, *pong->t2MonoUs, *pong->t3MonoUs, t4MonoUs);
                            }
                            bool shouldNotify = becameV2;
                            if (pong->echoTsMs > 0 && pong->tsMs > 0)
                            {
                                int64_t const t3 = EpochNowMs();
                                int64_t const sampleRttMs = (t3 >= pong->echoTsMs) ? (t3 - pong->echoTsMs) : 0;
                                std::string rttPeerId;
                                bool rttWired = false;
                                {
                                    std::lock_guard<std::mutex> lock(mutex);
                                    canonicalClock.RecordSample(pong->echoTsMs, pong->tsMs, t3);
                                    if (controlChannel && controlChannel->generation == ch->generation)
                                    {
                                        controlRttTracker.Record(sampleRttMs);
                                        rttWired = controlChannel->isWired;
                                        if (config.IsPaired())
                                        {
                                            rttPeerId = config.trustedPeer->peerHostId;
                                        }
                                        shouldNotify = true;
                                    }
                                }
                                if (!rttPeerId.empty())
                                {
                                    if (auto* bridge = synergyBridge.load(std::memory_order_acquire))
                                    {
                                        int64_t const clampedMs = std::clamp<int64_t>(sampleRttMs, 0, 60000);
                                        uint32_t const rttUs = static_cast<uint32_t>(clampedMs * 1000LL);
                                        (void)bridge->UpdatePeerRtt(rttPeerId, rttUs, rttWired, 0u);
                                    }
                                }
                            }
                            if (shouldNotify)
                            {
                                NotifyStateChanged();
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
                        endReason = "peer_unpair";
                        shouldStop = true;
                        break;
                    }

                    if (cb)
                    {
                        cb(hdr.msgType, hdr.streamId, payload, ch->generation);
                    }
                }
            }

            LogInfo(std::string("PeerLink ") + (isBulk ? "bulk" : "control") + " read loop ended: peer=" + ch->peerIp
                + " reason=" + endReason);
            DropChannel(isBulk, ch->generation);
        }

        // =====================================================================
        // 服务端接入：处理 "MDH2" probe_hello 或 client_hello (零配对码 + 30s 信任确认)
        // =====================================================================
        void HandleIncomingTcpConnection(SOCKET clientSock, std::string peerIp, uint32_t peerScopeId, bool isBulkListener)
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

            // 依据本地入站 socket 所在网卡判定介质（不再硬编码 isWiredHint=false）：
            // 有线直连 / 有线 LAN 入站即使对端 IP 非 169.254 也能被正确标记为有线端点
            LocalEndpointProbe inbound = ProbeChannelLocalEndpoint(clientSock, peerScopeId);
            bool const inboundWired = (inbound.transport == TransportKind::Wired);
            bool const inboundLinkLocal = inbound.isLinkLocal || LanScanner::IsLinkLocalAddress(peerIp);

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
                            inboundLinkLocal,
                            inboundWired,
                            SteadyNowMs(),
                            false,
                            peerScopeId);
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
            bool yieldToOwnUpgrade = false;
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
                    inboundLinkLocal, inboundWired, SteadyNowMs(), false, peerScopeId);

                alreadyTrusted = (config.IsPaired() && config.trustedPeer->peerHostId == ch.hostId);
                // 双向同时主动升轨并发时的确定性仲裁：hostId 字典序更小（优先）的一方在自己的升轨拨号进行中，
                // 拒绝对端的并发入站 control，避免双方互相替换 + 互相关闭导致两条通道同时被拆掉
                if (alreadyTrusted && !isBulkListener
                    && upgradeDialInFlight.load(std::memory_order_acquire)
                    && localIdStr < ch.hostId)
                {
                    yieldToOwnUpgrade = true;
                }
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

            if (yieldToOwnUpgrade)
            {
                PeerProtocol::ServerHelloPacket rej{};
                rej.ok = false;
                rej.error = "simultaneous_dial";
                rej.hostId = localIdStr;
                rej.hostName = localNameStr;
                rej.os = "windows";
                SendHandshakeJson(clientSock, PeerProtocol::SerializeServerHello(rej));
                CloseSocketSafe(clientSock);
                LogInfo("PeerLink inbound control from " + peerIp + " yielded to local simultaneous wired upgrade");
                return;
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

            InstallChannel(isBulkListener, clientSock, peerIp, peerScopeId, std::string{}, false);
        }

        // =====================================================================
        // 客户端握手：发起 "MDH2" client_hello -> 等待 server_hello (首次允许最多 32s)
        // =====================================================================
        bool PerformClientHandshake(
            std::string const& ip,
            uint16_t port,
            std::string const& channel,
            bool interactiveFirstConnect,
            std::string* outError = nullptr,
            uint32_t scopeId = 0,
            std::string bindLocalIpv4 = {},
            int connectTimeoutMs = 2500)
        {
            // IPv4 对端落在本机物理有线口所属子网 / APIPA 时，强制从该有线口源 IP 出站，防止被 VPN / Wintun 劫持路由
            if (bindLocalIpv4.empty() && ip.find(':') == std::string::npos)
            {
                bindLocalIpv4 = ResolveWiredBindIpv4(ip);
            }
            SOCKET sock = ConnectTcpWithTimeout(ip, port, connectTimeoutMs, scopeId, bindLocalIpv4);
            if (sock == INVALID_SOCKET)
            {
                if (outError) *outError = "connect_failed";
                LogWarn(std::string("PeerLink TCP ") + channel + " connect failed: peer=" + ip + ":" + std::to_string(port)
                    + (scopeId != 0 ? (" scope=" + std::to_string(scopeId)) : std::string())
                    + (bindLocalIpv4.empty() ? std::string() : (" bind=" + bindLocalIpv4)));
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
                        port, PeerProtocol::kTcpBulkPort, false, false, SteadyNowMs(), false, scopeId);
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

            InstallChannel(isBulk, sock, ip, scopeId, bindLocalIpv4, true);
            return true;
        }

        // Bulk 通道必须复用控制通道完全相同的物理口 / scope_id / 绑定源 IP（不存在时回退发现表中的 scope）
        bool PerformBulkHandshakeLike(std::string const& ip, uint16_t port)
        {
            uint32_t scopeId = 0;
            std::string bindIp;
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (controlChannel && controlChannel->peerIp == ip)
                {
                    scopeId = controlChannel->peerScopeId;
                    bindIp = controlChannel->bindLocalIpv4;
                }
                else if (config.IsPaired())
                {
                    scopeId = ScopeForIpLocked(config.trustedPeer->peerHostId, ip);
                }
            }
            std::string err;
            bool ok = PerformClientHandshake(ip, port, "bulk", false, &err, scopeId, bindIp);
            if (!ok)
            {
                LogWarn("PeerLink bulk dial failed: peer=" + ip + ":" + std::to_string(port)
                    + (scopeId != 0 ? ("%" + std::to_string(scopeId)) : std::string())
                    + " err=" + (err.empty() ? std::string("unknown") : err));
            }
            return ok;
        }

        // =====================================================================
        // UDP 49527 发现（beacon / discover / ping / pong）：IPv4 广播 + IPv6 链路本地组播 ff02::1
        // 发送全部经持久主 socket（udpSock / udp6Sock，绑定 49527），按物理口设置 IP_UNICAST_IF / IPV6_MULTICAST_IF，
        // 不再创建后立即 closesocket 的临时 socket（旧实现会破坏 Windows 防火墙为回包打开的临时洞）。
        // =====================================================================
        bool SendUdpV4ViaIf(uint32_t ifIndex, std::string const& dstIp, std::vector<uint8_t> const& pkt)
        {
            if (udpSock == INVALID_SOCKET) return false;
            sockaddr_in dst{};
            dst.sin_family = AF_INET;
            dst.sin_port = ::htons(PeerProtocol::kUdpDiscoveryPort);
            if (::inet_pton(AF_INET, dstIp.c_str(), &dst.sin_addr) != 1) return false;

            std::lock_guard<std::mutex> lock(udpSendMutex);
            auto doSend = [&]() {
                return ::sendto(
                    udpSock,
                    reinterpret_cast<char const*>(pkt.data()),
                    static_cast<int>(pkt.size()),
                    0,
                    reinterpret_cast<sockaddr*>(&dst),
                    sizeof(dst));
            };
            if (ifIndex != 0)
            {
                DWORD idx = ::htonl(ifIndex); // IP_UNICAST_IF（IPv4）要求网络字节序
                ::setsockopt(udpSock, IPPROTO_IP, IP_UNICAST_IF, reinterpret_cast<char const*>(&idx), sizeof(idx));
                int sent = doSend();
                DWORD zero = 0;
                ::setsockopt(udpSock, IPPROTO_IP, IP_UNICAST_IF, reinterpret_cast<char const*>(&zero), sizeof(zero));
                if (sent > 0) return true;
            }
            return doSend() > 0;
        }

        bool SendUdpV6ViaIf(uint32_t ifIndex, std::string const& dstIp, uint32_t scopeId, std::vector<uint8_t> const& pkt)
        {
            if (udp6Sock == INVALID_SOCKET) return false;
            sockaddr_in6 dst{};
            dst.sin6_family = AF_INET6;
            dst.sin6_port = ::htons(PeerProtocol::kUdpDiscoveryPort);
            if (::inet_pton(AF_INET6, dstIp.c_str(), &dst.sin6_addr) != 1) return false;
            uint32_t const scope = scopeId != 0 ? scopeId : ifIndex;
            if (scope == 0 && (IN6_IS_ADDR_LINKLOCAL(&dst.sin6_addr) || IN6_IS_ADDR_MC_LINKLOCAL(&dst.sin6_addr)))
            {
                return false; // 链路本地目标必须有 scope
            }
            dst.sin6_scope_id = scope;

            std::lock_guard<std::mutex> lock(udpSendMutex);
            if (ifIndex != 0)
            {
                DWORD idx = ifIndex; // IPV6_MULTICAST_IF 使用主机字节序
                ::setsockopt(udp6Sock, IPPROTO_IPV6, IPV6_MULTICAST_IF, reinterpret_cast<char const*>(&idx), sizeof(idx));
            }
            return ::sendto(
                       udp6Sock,
                       reinterpret_cast<char const*>(pkt.data()),
                       static_cast<int>(pkt.size()),
                       0,
                       reinterpret_cast<sockaddr*>(&dst),
                       sizeof(dst)) > 0;
        }

        // 加入各活跃物理口的 ff02::1 链路本地组播（冷插网线、无 Wi-Fi 时也能发现对端 fe80::）；网卡变化后重新调用
        void RefreshIpv6Multicast()
        {
            if (udp6Sock == INVALID_SOCKET) return;
            auto eps = LanScanner::ActivePeerEndpoints();
            std::unordered_set<uint32_t> wanted;
            for (auto const& ep : eps)
            {
                if (ep.family == "ipv6" && ep.ipv6IfIndex != 0) wanted.insert(ep.ipv6IfIndex);
            }

            IN6_ADDR group{};
            if (::inet_pton(AF_INET6, "ff02::1", &group) != 1) return;

            std::lock_guard<std::mutex> lock(udpSendMutex);
            for (uint32_t idx : wanted)
            {
                ipv6_mreq mreq{};
                mreq.ipv6mr_multiaddr = group;
                mreq.ipv6mr_interface = idx;
                if (::setsockopt(udp6Sock, IPPROTO_IPV6, IPV6_ADD_MEMBERSHIP, reinterpret_cast<char const*>(&mreq), sizeof(mreq)) == 0
                    || ::WSAGetLastError() == WSAEADDRINUSE)
                {
                    joinedMcastIfs.insert(idx);
                }
            }
            for (auto it = joinedMcastIfs.begin(); it != joinedMcastIfs.end();)
            {
                if (wanted.count(*it) == 0)
                {
                    ipv6_mreq mreq{};
                    mreq.ipv6mr_multiaddr = group;
                    mreq.ipv6mr_interface = *it;
                    ::setsockopt(udp6Sock, IPPROTO_IPV6, IPV6_DROP_MEMBERSHIP, reinterpret_cast<char const*>(&mreq), sizeof(mreq));
                    it = joinedMcastIfs.erase(it);
                }
                else
                {
                    ++it;
                }
            }
        }

        void SendUdpBroadcasts(std::string_view kind, bool sendRttPings)
        {
            if (udpSock == INVALID_SOCKET && udp6Sock == INVALID_SOCKET) return;

            auto ifaces = LanScanner::ActivePeerInterfaces();
            auto localEps = LanScanner::ActivePeerEndpoints();
            PeerProtocol::PeerBeaconPacket baseBeacon{};
            struct PingTarget
            {
                std::string ip;
                uint32_t scopeId{ 0 };
            };
            std::vector<PingTarget> probeTargets;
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
                                PingTarget target;
                                target.ip = ep.ip;
                                auto sit = rec.ipScopes.find(ep.ip);
                                if (sit != rec.ipScopes.end()) target.scopeId = sit->second;
                                probeTargets.push_back(std::move(target));
                            }
                        }
                    }
                }
            }

            auto sendV4 = [&](uint32_t ifIndex, std::string const& dstIp, std::vector<uint8_t> const& pkt) {
                SendUdpV4ViaIf(ifIndex, dstIp, pkt);
            };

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
                    sendV4(iface.ifIndex, *bcast, bytes);
                }
                // 每个接口同时经该物理口发送受限广播，保证各网卡均有出口
                sendV4(iface.ifIndex, "255.255.255.255", bytes);
            }

            baseBeacon.isLinkLocal = anyLinkLocal;
            baseBeacon.isWiredHint = anyWired;
            if (ifaces.empty())
            {
                auto globalBytes = PeerProtocol::EncodeUdpBeaconPacket(baseBeacon);
                sendV4(0, "255.255.255.255", globalBytes);
            }
            if (kind == "discover" && !sentLinkLocalBcast)
            {
                PeerProtocol::PeerBeaconPacket llPkt = baseBeacon;
                llPkt.isLinkLocal = true;
                llPkt.isWiredHint = true;
                sendV4(0, "169.254.255.255", PeerProtocol::EncodeUdpBeaconPacket(llPkt));
            }

            // IPv6 链路本地组播冷发现：对每个活跃物理口（有线优先）向 ff02::1 发送一次
            std::unordered_set<uint32_t> sentV6If;
            for (auto const& ep : localEps)
            {
                if (ep.family != "ipv6" || ep.ipv6IfIndex == 0 || !sentV6If.insert(ep.ipv6IfIndex).second) continue;
                PeerProtocol::PeerBeaconPacket pkt6 = baseBeacon;
                pkt6.isLinkLocal = true;
                pkt6.isWiredHint = ep.isWired;
                SendUdpV6ViaIf(ep.ipv6IfIndex, "ff02::1", ep.ipv6IfIndex, PeerProtocol::EncodeUdpBeaconPacket(pkt6));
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
                for (auto const& target : probeTargets)
                {
                    if (target.ip.find(':') != std::string::npos)
                    {
                        SendUdpV6ViaIf(0, target.ip, target.scopeId, pingBytes);
                        continue;
                    }
                    // 目标与某接口同子网时，经该物理口发出，确保 RTT 反映该介质且 pong 能回落主 udpSock
                    uint32_t viaIf = 0;
                    if (auto dstOpt = LanScanner::ParseIPv4(target.ip))
                    {
                        for (auto const& iface : ifaces)
                        {
                            auto srcOpt = LanScanner::ParseIPv4(iface.ipv4);
                            auto maskOpt = LanScanner::ParseIPv4(iface.netmask);
                            if (srcOpt && maskOpt && ((*srcOpt & *maskOpt) == (*dstOpt & *maskOpt)))
                            {
                                viaIf = iface.ifIndex;
                                break;
                            }
                        }
                    }
                    sendV4(viaIf, target.ip, pingBytes);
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

        // 对 from 单播回包（共用 udpSendMutex，避免与 IP_UNICAST_IF 发送序列交错）
        void ReplyUdp(SOCKET s, std::vector<uint8_t> const& bytes, sockaddr_storage const& from, int fromLen)
        {
            std::lock_guard<std::mutex> lock(udpSendMutex);
            ::sendto(
                s,
                reinterpret_cast<char const*>(bytes.data()),
                static_cast<int>(bytes.size()),
                0,
                reinterpret_cast<sockaddr const*>(&from),
                fromLen);
        }

        void ReceiveUdp(SOCKET s)
        {
            uint8_t buf[1024]{};
            sockaddr_storage from{};
            int fromLen = static_cast<int>(sizeof(from));
            int n = ::recvfrom(
                s,
                reinterpret_cast<char*>(buf),
                static_cast<int>(sizeof(buf)),
                0,
                reinterpret_cast<sockaddr*>(&from),
                &fromLen);
            if (n <= 4) return;

            SockEndpoint sender = ParseSockaddr(from);
            if (sender.ip.empty()) return;
            std::string const& senderIp = sender.ip;
            auto jsonOpt = PeerProtocol::DecodeUdpMagicJson(buf, static_cast<size_t>(n));
            if (!jsonOpt) return;

            uint64_t rxNowMs = SteadyNowMs();
            if (auto beacon = PeerProtocol::ParseUdpBeaconPacket(*jsonOpt))
            {
                // IPv6 Link-Local：以收到该组播的本机网卡（sin6_scope_id）判定有线 / 无线
                bool const senderIsV6 = sender.isIpv6;
                bool const localWiredV6 = senderIsV6
                    && LanScanner::ClassifyInterfaceByIfIndex(sender.scopeId) == LanScanner::LocalInterfaceTransport::Wired;

                bool changed = false;
                bool shouldUnicastReply = false;
                PeerProtocol::PeerBeaconPacket replyPkt{};
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (beacon->hostId == config.localHostId) return;
                    changed = UpsertDiscoveredLocked(
                        beacon->hostId,
                        beacon->hostName,
                        beacon->os,
                        senderIp,
                        beacon->ctrlPort,
                        beacon->bulkPort,
                        beacon->isLinkLocal || senderIsV6,
                        beacon->isWiredHint || localWiredV6,
                        rxNowMs,
                        true,
                        sender.scopeId);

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
                        if (senderIsV6)
                        {
                            replyPkt.isLinkLocal = true;
                            replyPkt.isWiredHint = localWiredV6;
                        }
                        else if (auto ipOpt = LanScanner::ParseIPv4(senderIp))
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
                    if (!senderIsV6)
                    {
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
                    }
                    ReplyUdp(s, PeerProtocol::EncodeUdpBeaconPacket(replyPkt), from, fromLen);
                }
                if (changed) NotifyStateChanged();
                return;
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
                    if (probe->hostId == localId) return;

                    PeerProtocol::PeerRttProbePacket pong = *probe;
                    pong.v = PeerProtocol::kProtocolVersion;
                    pong.kind = "pong";
                    pong.hostId = localId;
                    ReplyUdp(s, PeerProtocol::EncodeUdpRttProbePacket(pong), from, fromLen);
                }
                else if (probe->kind == "pong")
                {
                    int64_t rttUs = std::max<int64_t>(50, SteadyNowUs() - probe->sentUs);
                    bool switched = false;
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        if (probe->hostId == config.localHostId) return;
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

        void UdpLoop()
        {
            uint64_t lastBeaconMs = 0;
            while (running.load(std::memory_order_acquire))
            {
                uint64_t nowMs = SteadyNowMs();
                if (lastBeaconMs == 0 || (nowMs - lastBeaconMs) >= PeerProtocol::kBeaconIntervalMs)
                {
                    lastBeaconMs = nowMs;
                    SendUdpBroadcasts("beacon", true);
                }

                SOCKET s4 = udpSock;
                SOCKET s6 = udp6Sock;
                fd_set readSet{};
                FD_ZERO(&readSet);
                if (s4 != INVALID_SOCKET) FD_SET(s4, &readSet);
                if (s6 != INVALID_SOCKET) FD_SET(s6, &readSet);
                if (s4 == INVALID_SOCKET && s6 == INVALID_SOCKET)
                {
                    ::Sleep(200);
                    continue;
                }
                timeval tv{};
                tv.tv_sec = 0;
                tv.tv_usec = 200000; // 200ms
                int sel = ::select(0, &readSet, nullptr, nullptr, &tv);
                if (sel <= 0) continue;

                if (s4 != INVALID_SOCKET && FD_ISSET(s4, &readSet)) ReceiveUdp(s4);
                if (s6 != INVALID_SOCKET && FD_ISSET(s6, &readSet)) ReceiveUdp(s6);
            }
        }

        void AcceptLoop(bool isBulkListener)
        {
            SOCKET listenSock = isBulkListener ? bulkListenSock : ctrlListenSock;
            while (running.load(std::memory_order_acquire) && listenSock != INVALID_SOCKET)
            {
                sockaddr_storage peerAddr{};
                int addrLen = static_cast<int>(sizeof(peerAddr));
                SOCKET clientSock = ::accept(listenSock, reinterpret_cast<sockaddr*>(&peerAddr), &addrLen);
                if (clientSock == INVALID_SOCKET)
                {
                    if (!running.load(std::memory_order_acquire)) break;
                    ::Sleep(50);
                    continue;
                }
                // 双栈监听：::ffff:a.b.c.d 自动还原为 IPv4；原生 IPv6 保留 sin6_scope_id
                SockEndpoint peer = ParseSockaddr(peerAddr);
                if (peer.ip.empty())
                {
                    ::closesocket(clientSock);
                    continue;
                }
                std::thread([this, clientSock, peerIp = peer.ip, scopeId = peer.scopeId, isBulkListener] {
                    HandleIncomingTcpConnection(clientSock, peerIp, scopeId, isBulkListener);
                }).detach();
            }
        }

        // =====================================================================
        // OS 网卡变化（插拔网线 / DHCP / APIPA / fe80:: 就绪）防抖后的统一处理（运行于监督线程）
        // =====================================================================
        void HandleLocalNetworkChanged()
        {
            LogInfo("PeerLink local network change detected; refreshing discovery and re-evaluating wired uplink");
            std::function<void()> changedCb;
            std::shared_ptr<ActiveChannel> ctrl;
            {
                std::lock_guard<std::mutex> lock(mutex);
                // 清零有线升轨阶梯退避：网卡刚变化，立即允许新一轮尝试
                wiredBackoffStep = 0;
                nextWiredUpgradeMs = 0;
                changedCb = callbacks.onLocalNetworkChanged;
                ctrl = controlChannel;
            }

            RefreshIpv6Multicast();
            // 新网卡就绪后立即补发一轮 discover（IPv4 定向广播 + IPv6 ff02::1 组播）
            SendUdpBroadcasts("discover", false);

            // 有线链路拔线：活跃有线通道的本机源地址已不在任何物理网卡上 -> 立即断开，由监督线程退回已知无线端点，
            // 无需等待 5s 心跳超时
            if (ctrl && ctrl->isWired && !ctrl->localIp.empty())
            {
                bool stillPresent = false;
                for (auto const& ep : LanScanner::ActivePeerEndpoints())
                {
                    if (ep.ip == ctrl->localIp)
                    {
                        stillPresent = true;
                        break;
                    }
                }
                if (!stillPresent)
                {
                    LogWarn("PeerLink wired local address " + ctrl->localIp + " vanished (cable unplugged?); dropping wired channel and falling back to wireless");
                    DropChannel(false, ctrl->generation);
                }
            }

            if (changedCb) changedCb();
        }

        // =====================================================================
        // 双向有线主动出站升轨（运行于独立工作线程，不阻塞心跳）：
        // 当前连接为 Wi-Fi（或有线 LAN 而对端有更优的直连）且对端通告了有线端点时，本机主动向对端有线端点外连。
        // Windows -> Mac 的主动出站 TCP 默认放行，即便 Windows 公用网络防火墙拦截了 Mac -> Windows 入站也能成功；
        // 不受 ShouldInitiateResume 单边限制，握手成功后原子替换 Control + Bulk。
        // =====================================================================
        void RunWiredUpgrade(
            std::shared_ptr<ActiveChannel> ctrl,
            std::vector<PeerProtocol::PeerAdvertisedEndpoint> peerAdv)
        {
            struct Candidate
            {
                std::string ip;
                uint16_t ctrlPort{ PeerProtocol::kTcpControlPort };
                uint16_t bulkPort{ PeerProtocol::kTcpBulkPort };
                uint32_t scopeId{ 0 };
                std::string bindIpv4;
                bool linkLocal{ false };
            };

            auto armBackoff = [this]() {
                static constexpr uint64_t kBackoffMs[] = { 3000, 10000, 30000 };
                std::lock_guard<std::mutex> lock(mutex);
                int step = std::min(wiredBackoffStep, 2);
                nextWiredUpgradeMs = SteadyNowMs() + kBackoffMs[step];
                wiredBackoffStep = std::min(wiredBackoffStep + 1, 2);
            };

            auto localEps = LanScanner::ActivePeerEndpoints();
            std::vector<uint32_t> wiredV6Scopes;
            bool haveWiredLocal = false;
            for (auto const& ep : localEps)
            {
                if (!ep.isWired) continue;
                haveWiredLocal = true;
                if (ep.family == "ipv6" && ep.ipv6IfIndex != 0
                    && std::find(wiredV6Scopes.begin(), wiredV6Scopes.end(), ep.ipv6IfIndex) == wiredV6Scopes.end())
                {
                    wiredV6Scopes.push_back(ep.ipv6IfIndex);
                }
            }
            if (!haveWiredLocal)
            {
                armBackoff();
                return;
            }

            std::vector<Candidate> cands;
            for (auto const& pe : peerAdv)
            {
                if (pe.transport != "wired") continue;
                if (pe.family == "ipv6")
                {
                    if (!LanScanner::IsIPv6LinkLocal(pe.ip)) continue;
                    std::string cleanIp = LanScanner::SplitScopedIP(pe.ip).address;
                    for (uint32_t scope : wiredV6Scopes)
                    {
                        cands.push_back(Candidate{ cleanIp, pe.ctrlPort, pe.bulkPort, scope, {}, true });
                    }
                }
                else
                {
                    std::string bindIp = ResolveWiredBindIpv4(pe.ip);
                    if (bindIp.empty()) continue; // 与本机有线口不同子网：IPv4 不可达，交由 fe80:: 候选处理
                    bool const ll = pe.isLinkLocal || LanScanner::IsLinkLocalAddress(pe.ip);
                    cands.push_back(Candidate{ pe.ip, pe.ctrlPort, pe.bulkPort, 0, bindIp, ll });
                }
            }
            std::stable_sort(cands.begin(), cands.end(), [](Candidate const& a, Candidate const& b) {
                return a.linkLocal && !b.linkLocal;
            });

            std::vector<Candidate> eligible;
            for (auto const& c : cands)
            {
                if (c.ip == ctrl->peerIp && c.scopeId == ctrl->peerScopeId) continue;
                // 仅尝试严格更优的介质层级（Wi-Fi -> 有线、有线 LAN -> 有线直连）
                if (!PeerLayout::ShouldSwitchActiveConnection(ctrl->isWired, ctrl->isLinkLocal, true, c.linkLocal)) continue;
                eligible.push_back(c);
            }
            if (eligible.empty())
            {
                armBackoff();
                return;
            }

            for (auto const& c : eligible)
            {
                if (!running.load(std::memory_order_acquire)) return;
                LogInfo("PeerLink wired uplink attempt: peer=" + c.ip
                    + (c.scopeId != 0 ? ("%" + std::to_string(c.scopeId)) : std::string())
                    + (c.bindIpv4.empty() ? std::string() : (" bind=" + c.bindIpv4)));
                std::string err;
                if (PerformClientHandshake(c.ip, c.ctrlPort, "control", false, &err, c.scopeId, c.bindIpv4, 1500))
                {
                    PerformBulkHandshakeLike(c.ip, c.bulkPort);
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        wiredBackoffStep = 0;
                        nextWiredUpgradeMs = 0;
                    }
                    LogInfo("PeerLink wired uplink succeeded: peer=" + c.ip + (c.linkLocal ? " (link-local)" : ""));
                    return;
                }
                if (err == "simultaneous_dial")
                {
                    // 对端优先方正在做自己的升轨拨号并已拒绝本次：稍后复查，不计入失败退避
                    LogInfo("PeerLink wired uplink yielded to peer's simultaneous upgrade");
                    std::lock_guard<std::mutex> lock(mutex);
                    nextWiredUpgradeMs = SteadyNowMs() + 1500;
                    return;
                }
                LogWarn("PeerLink wired uplink failed: peer=" + c.ip + " err=" + err);
            }
            armBackoff();
        }

        // =====================================================================
        // 连接监督线程：启动 500ms 自动扫描 / 心跳 / 故障切换 / 滞回升轨 / 自动重连
        // =====================================================================
        void SupervisorLoop()
        {
            uint64_t startedAtMs = SteadyNowMs();
            bool initialScanTriggered = false;
            uint64_t lastHeartbeatSentMs = 0;
            uint64_t lastBulkDialAttemptMs = 0;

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

                // OS 网卡变化：500ms 防抖后处理
                if (netSink.pending.load(std::memory_order_acquire)
                    && nowMs >= netSink.tickMs.load(std::memory_order_acquire)
                    && (nowMs - netSink.tickMs.load(std::memory_order_acquire)) >= 500)
                {
                    netSink.pending.store(false, std::memory_order_release);
                    HandleLocalNetworkChanged();
                    nowMs = SteadyNowMs();
                }

                std::shared_ptr<ActiveChannel> ctrlCopy;
                std::shared_ptr<ActiveChannel> bulkCopy;
                std::optional<PeerLayout::CandidateEndpoint> desiredEp;
                uint32_t desiredScope = 0;
                bool shouldDialControl = false;
                bool shouldDialBulk = false;
                std::string bulkDialTargetIp;
                uint16_t bulkDialTargetPort = PeerProtocol::kTcpBulkPort;
                bool shouldUpgradeEndpoint = false;
                bool shouldRunWiredUpgrade = false;
                std::vector<PeerProtocol::PeerAdvertisedEndpoint> peerAdvCopy;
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
                        std::string const peerId = config.trustedPeer->peerHostId;
                        auto it = discovered.find(peerId);
                        if (it != discovered.end())
                        {
                            desiredEp = it->second.selector.SelectBest(nowMs);
                            if (desiredEp)
                            {
                                auto sit = it->second.ipScopes.find(desiredEp->ip);
                                if (sit != it->second.ipScopes.end()) desiredScope = sit->second;

                                uint64_t elapsedDisc = (nowMs >= it->second.firstSeenMs)
                                    ? (nowMs - it->second.firstSeenMs)
                                    : 0;
                                bool canInitiate = PeerProtocol::ShouldInitiateResume(
                                    config.localHostId,
                                    peerId,
                                    elapsedDisc);

                                if (!ctrlCopy && canInitiate && (nowMs - lastDialAttemptMs) >= 1500)
                                {
                                    shouldDialControl = true;
                                    connecting = true;
                                    lastDialAttemptMs = nowMs;
                                }
                                // 严格介质分级铁律：仅当候选端点的介质层级严格更优（Wi-Fi -> 有线、有线 LAN -> 有线直连）时才升轨；
                                // 健康的有线连接绝不因 peerIp != desiredEp->ip（例如有线 beacon 暂时过期、Wi-Fi 端点 RTT 更低）而被踢回 Wi-Fi。
                                // 升轨为本机主动出站，不受 ShouldInitiateResume 单边限制。
                                else if (ctrlCopy && ctrlCopy->peerIp != desiredEp->ip
                                    && PeerLayout::ShouldSwitchActiveConnection(
                                        ctrlCopy->isWired, ctrlCopy->isLinkLocal,
                                        desiredEp->isWiredHint, desiredEp->isLinkLocal)
                                    && (nowMs - lastDialAttemptMs) >= 4000)
                                {
                                    shouldUpgradeEndpoint = true;
                                    lastDialAttemptMs = nowMs;
                                }
                            }
                        }

                        // Bulk 自愈补连：不依赖 discovered 发现表与 canInitiate；
                        // 只要 Control 在线但 Bulk 缺失（或本机升轨后 Bulk 仍停在旧端点），沿当前 Control 同物理口自动补拨。
                        if (ctrlCopy && !shouldDialControl && !shouldUpgradeEndpoint)
                        {
                            bool const bulkMissing = !bulkCopy;
                            bool const bulkMismatched = bulkCopy && ctrlCopy->dialedByUs
                                && (bulkCopy->peerIp != ctrlCopy->peerIp || bulkCopy->peerScopeId != ctrlCopy->peerScopeId);
                            bool const inboundGraceElapsed = ctrlCopy->dialedByUs
                                || (nowMs >= ctrlCopy->connectedAtMs && (nowMs - ctrlCopy->connectedAtMs) >= 3500);
                            uint64_t const minInterval = bulkMismatched ? 5000u : 2000u;
                            if ((bulkMissing || bulkMismatched)
                                && inboundGraceElapsed
                                && (nowMs - lastBulkDialAttemptMs) >= minInterval)
                            {
                                shouldDialBulk = true;
                                lastBulkDialAttemptMs = nowMs;
                                bulkDialTargetIp = ctrlCopy->peerIp;
                                bulkDialTargetPort = (desiredEp && desiredEp->ip == ctrlCopy->peerIp && desiredEp->bulkPort > 0)
                                    ? desiredEp->bulkPort
                                    : PeerProtocol::kTcpBulkPort;
                            }
                        }

                        // 带内交换的有线端点主动升轨（独立于 beacon 选路，覆盖对端防火墙拦截入站的场景）
                        if (ctrlCopy && !shouldDialControl && !shouldUpgradeEndpoint
                            && PeerLayout::EndpointMediumTier(ctrlCopy->isWired, ctrlCopy->isLinkLocal) > 0
                            && nowMs >= nextWiredUpgradeMs
                            && !upgradeDialInFlight.load(std::memory_order_acquire))
                        {
                            auto adv = peerAdvertised.find(peerId);
                            if (adv != peerAdvertised.end() && !adv->second.empty())
                            {
                                peerAdvCopy = adv->second;
                                shouldRunWiredUpgrade = true;
                            }
                        }
                    }
                }

                if (dropCtrlGen != 0)
                {
                    LogWarn("PeerLink control heartbeat timeout; dropping channel and reconnecting");
                    DropChannel(false, dropCtrlGen);
                    continue;
                }

                if (ctrlCopy && (nowMs - lastHeartbeatSentMs) >= PeerProtocol::kHeartbeatIntervalMs)
                {
                    lastHeartbeatSentMs = nowMs;
                    std::string hb = PeerProtocol::SerializeHeartbeat(
                        EpochNowMs(),
                        PeerProtocol::kKvmSymmetricProtocolVersion,
                        PeerProtocol::MonotonicNowUs());
                    if (!SendFrameOnChannel(
                            ctrlCopy,
                            PeerProtocol::PeerMessageType::HeartbeatPing,
                            reinterpret_cast<uint8_t const*>(hb.data()),
                            hb.size(),
                            0))
                    {
                        LogWarn("PeerLink heartbeat send failed; dropping control channel");
                        DropChannel(false, ctrlCopy->generation);
                        continue;
                    }
                }

                if (shouldRunWiredUpgrade && ctrlCopy)
                {
                    if (!upgradeDialInFlight.exchange(true, std::memory_order_acq_rel))
                    {
                        if (wiredUpgradeThread.joinable()) wiredUpgradeThread.join();
                        wiredUpgradeThread = std::thread([this, ctrlCopy, peerAdvCopy]() mutable {
                            RunWiredUpgrade(ctrlCopy, std::move(peerAdvCopy));
                            upgradeDialInFlight.store(false, std::memory_order_release);
                        });
                    }
                }

                if ((shouldDialControl || shouldUpgradeEndpoint) && desiredEp)
                {
                    if (shouldUpgradeEndpoint)
                    {
                        LogInfo("PeerLink medium upgrade: " + ctrlCopy->peerIp + " -> " + desiredEp->ip);
                        upgradeDialInFlight.store(true, std::memory_order_release);
                    }
                    std::string err;
                    bool ok = PerformClientHandshake(desiredEp->ip, desiredEp->ctrlPort, "control", false, &err, desiredScope);
                    if (shouldUpgradeEndpoint) upgradeDialInFlight.store(false, std::memory_order_release);
                    if (ok)
                    {
                        PerformBulkHandshakeLike(desiredEp->ip, desiredEp->bulkPort);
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
                        LogWarn("PeerLink dial failed: peer=" + desiredEp->ip + " err=" + err
                            + (shouldUpgradeEndpoint ? " (medium upgrade; current channel kept)" : " (will try next known endpoint)"));
                    }
                }
                else if (shouldDialBulk && !bulkDialTargetIp.empty())
                {
                    PerformBulkHandshakeLike(bulkDialTargetIp, bulkDialTargetPort);
                }
            }
        }

        void TriggerClockSyncBurstInternal(int count)
        {
            if (count <= 0)
            {
                return;
            }
            {
                std::lock_guard<std::mutex> wakeLock(clockSyncWakeMutex);
                if (count > clockSyncBurstRemaining)
                {
                    clockSyncBurstRemaining = count;
                }
                clockSyncWakeImmediate = true;
            }
            clockSyncWakeCv.notify_all();
        }

        // 0x35 微秒级乒乓时钟同步调度线程：连接建立后即刻发一次 v2 心跳探测，
        // 协商成功后按 8×25ms 快速收敛、合体态 250ms、独立态 2000ms 发送 0x35 Ping。
        void ClockSyncLoop()
        {
            uint64_t lastProbedGen = 0;
            uint64_t lastPingSentMs = 0;

            while (running.load(std::memory_order_acquire))
            {
                std::shared_ptr<ActiveChannel> ctrlCopy;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    ctrlCopy = controlChannel;
                }

                if (!ctrlCopy || ctrlCopy->sock == INVALID_SOCKET)
                {
                    lastProbedGen = 0;
                    lastPingSentMs = 0;
                    std::unique_lock<std::mutex> wakeLock(clockSyncWakeMutex);
                    clockSyncWakeImmediate = false;
                    clockSyncWakeCv.wait_for(wakeLock, std::chrono::milliseconds(500), [this] {
                        return !running.load(std::memory_order_acquire) || clockSyncWakeImmediate;
                    });
                    continue;
                }

                // 新控制通道建立后立刻发一次附带 kvmSymVer=2 的心跳以毫秒级完成 v2 协商
                if (ctrlCopy->generation != lastProbedGen)
                {
                    lastProbedGen = ctrlCopy->generation;
                    lastPingSentMs = 0;
                    std::string hb = PeerProtocol::SerializeHeartbeat(
                        EpochNowMs(),
                        PeerProtocol::kKvmSymmetricProtocolVersion,
                        PeerProtocol::MonotonicNowUs());
                    (void)SendFrameOnChannel(
                        ctrlCopy,
                        PeerProtocol::PeerMessageType::HeartbeatPing,
                        reinterpret_cast<uint8_t const*>(hb.data()),
                        hb.size(),
                        0);
                }

                if (!peerSupportsSymmetricV2.load(std::memory_order_acquire))
                {
                    std::unique_lock<std::mutex> wakeLock(clockSyncWakeMutex);
                    clockSyncWakeImmediate = false;
                    clockSyncWakeCv.wait_for(wakeLock, std::chrono::milliseconds(250), [this] {
                        return !running.load(std::memory_order_acquire)
                            || clockSyncWakeImmediate
                            || peerSupportsSymmetricV2.load(std::memory_order_acquire);
                    });
                    continue;
                }

                bool immediateRequested = false;
                int burstPending = 0;
                {
                    std::lock_guard<std::mutex> wakeLock(clockSyncWakeMutex);
                    burstPending = clockSyncBurstRemaining;
                    immediateRequested = clockSyncWakeImmediate;
                    clockSyncWakeImmediate = false;
                }

                uint64_t const intervalMs = (burstPending > 0)
                    ? 25ULL
                    : (clockSyncHighRate.load(std::memory_order_acquire) ? 250ULL : 2000ULL);
                uint64_t const nowMs = SteadyNowMs();
                bool const due = immediateRequested
                    || lastPingSentMs == 0
                    || (nowMs >= lastPingSentMs && (nowMs - lastPingSentMs) >= intervalMs);

                if (due)
                {
                    PeerProtocol::KvmClockSyncPacket ping{};
                    ping.kind = PeerProtocol::kKvmClockSyncKindPing;
                    ping.t1MonoUs = PeerProtocol::MonotonicNowUs();
                    auto rawPing = PeerProtocol::EncodeKvmClockSync(ping);
                    if (SendFrameOnChannel(
                            ctrlCopy,
                            PeerProtocol::PeerMessageType::KvmClockSync,
                            rawPing.data(),
                            rawPing.size(),
                            0))
                    {
                        lastPingSentMs = SteadyNowMs();
                        if (burstPending > 0)
                        {
                            std::lock_guard<std::mutex> wakeLock(clockSyncWakeMutex);
                            if (clockSyncBurstRemaining > 0)
                            {
                                --clockSyncBurstRemaining;
                            }
                        }
                    }
                    else
                    {
                        continue;
                    }
                }

                uint64_t nextIntervalMs = 2000ULL;
                {
                    std::lock_guard<std::mutex> wakeLock(clockSyncWakeMutex);
                    if (clockSyncBurstRemaining > 0)
                    {
                        nextIntervalMs = 25ULL;
                    }
                    else
                    {
                        nextIntervalMs = clockSyncHighRate.load(std::memory_order_acquire) ? 250ULL : 2000ULL;
                    }
                }
                uint64_t const afterSendMs = SteadyNowMs();
                uint64_t const elapsedMs = (afterSendMs >= lastPingSentMs) ? (afterSendMs - lastPingSentMs) : 0ULL;
                uint64_t const sleepMs = (elapsedMs < nextIntervalMs) ? (nextIntervalMs - elapsedMs) : 1ULL;

                std::unique_lock<std::mutex> wakeLock(clockSyncWakeMutex);
                clockSyncWakeCv.wait_for(wakeLock, std::chrono::milliseconds(sleepMs), [this] {
                    return !running.load(std::memory_order_acquire) || clockSyncWakeImmediate;
                });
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

        // 1b. IPv6 UDP 49527（V6ONLY，与 IPv4 socket 并存）：接收 ff02::1 链路本地组播发现与 fe80:: 单播 beacon / ping / pong
        m_impl->udp6Sock = ::socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
        if (m_impl->udp6Sock != INVALID_SOCKET)
        {
            DWORD v6Only = 1;
            BOOL reuse6 = TRUE;
            ::setsockopt(m_impl->udp6Sock, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<char const*>(&v6Only), sizeof(v6Only));
            ::setsockopt(m_impl->udp6Sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<char const*>(&reuse6), sizeof(reuse6));
            sockaddr_in6 udp6Addr{};
            udp6Addr.sin6_family = AF_INET6;
            udp6Addr.sin6_addr = in6addr_any;
            udp6Addr.sin6_port = ::htons(PeerProtocol::kUdpDiscoveryPort);
            if (::bind(m_impl->udp6Sock, reinterpret_cast<sockaddr*>(&udp6Addr), sizeof(udp6Addr)) != 0)
            {
                CloseSocketSafe(m_impl->udp6Sock);
            }
        }
        m_impl->RefreshIpv6Multicast();

        // 2. TCP Control (49528) 与 Bulk (49529) 监听套接字（双栈）
        m_impl->ctrlListenSock = CreateTcpListener(PeerProtocol::kTcpControlPort);
        m_impl->bulkListenSock = CreateTcpListener(PeerProtocol::kTcpBulkPort);
        LogInfo(std::string("PeerLink started: udp4=") + (m_impl->udpSock != INVALID_SOCKET ? "ok" : "fail")
            + " udp6=" + (m_impl->udp6Sock != INVALID_SOCKET ? "ok" : "fail")
            + " ctrlListen=" + (m_impl->ctrlListenSock != INVALID_SOCKET ? "ok" : "fail")
            + " bulkListen=" + (m_impl->bulkListenSock != INVALID_SOCKET ? "ok" : "fail"));

        // 3. 监听 OS 单播地址变化（插拔网线 / DHCP / APIPA / fe80:: 就绪）
        m_impl->netSink.pending.store(false, std::memory_order_release);
        {
            HANDLE handle = nullptr;
            if (::NotifyUnicastIpAddressChange(AF_UNSPEC, &UnicastIpChangeCallback, &m_impl->netSink, FALSE, &handle) == NO_ERROR)
            {
                m_impl->netNotifyHandle = handle;
            }
            else
            {
                LogWarn("NotifyUnicastIpAddressChange registration failed; wired plug detection falls back to beacons only");
            }
        }

        m_impl->bulkScheduler.ResetForRestart();
        m_impl->running.store(true, std::memory_order_release);
        if (m_impl->udpSock != INVALID_SOCKET || m_impl->udp6Sock != INVALID_SOCKET)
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
        m_impl->bulkSendThread = std::thread([this] { m_impl->BulkSendLoop(); });
        m_impl->supervisorThread = std::thread([this] { m_impl->SupervisorLoop(); });
        m_impl->clockSyncThread = std::thread([this] { m_impl->ClockSyncLoop(); });
        m_impl->NotifyStateChanged();
        return true;
    }

    void Manager::Stop()
    {
        if (!m_impl) return;
        m_impl->running.store(false, std::memory_order_release);
        m_impl->clockSyncWakeCv.notify_all();
        m_impl->bulkScheduler.Shutdown();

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

        if (m_impl->netNotifyHandle)
        {
            ::CancelMibChangeNotify2(m_impl->netNotifyHandle);
            m_impl->netNotifyHandle = nullptr;
        }
        CloseSocketSafe(m_impl->udpSock);
        CloseSocketSafe(m_impl->udp6Sock);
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
        joinSafe(m_impl->bulkSendThread);
        joinSafe(m_impl->supervisorThread);
        joinSafe(m_impl->clockSyncThread);
        joinSafe(m_impl->wiredUpgradeThread);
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
        uint32_t scopeId = 0;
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
            auto sit = it->second.ipScopes.find(ip);
            if (sit != it->second.ipScopes.end()) scopeId = sit->second;
            m_impl->connecting = true;
            m_impl->dialingHostId = targetHostId;
            m_impl->dialingIp = ip;
            m_impl->lastError.clear();
        }
        m_impl->NotifyStateChanged();

        std::thread([this, ip, ctrlPort, bulkPort, scopeId] {
            std::string err;
            bool ok = m_impl->PerformClientHandshake(ip, ctrlPort, "control", true, &err, scopeId);
            if (ok)
            {
                m_impl->PerformBulkHandshakeLike(ip, bulkPort);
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

    bool Manager::ConnectToIp(std::string const& rawIp, uint16_t ctrlPort)
    {
        // 手动 IP 兜底：接受 IPv4 / IPv6（可带 %scope），自动还原 ::ffff: 映射前缀
        LanScanner::ScopedIP split = LanScanner::SplitScopedIP(LanScanner::StripIPv4MappedPrefix(rawIp));
        std::string const ip = split.address;
        if (ip.empty() || !LanScanner::IsValidHostAddress(ip)) return false;
        uint32_t const explicitScope = ParseScopeId(split.scope);
        uint16_t bulkPort = PeerProtocol::kTcpBulkPort;
        {
            std::lock_guard<std::mutex> lock(m_impl->mutex);
            m_impl->connecting = true;
            m_impl->dialingHostId.clear();
            m_impl->dialingIp = ip;
            m_impl->lastError.clear();
        }
        m_impl->NotifyStateChanged();

        std::thread([this, ip, ctrlPort, bulkPort, explicitScope] {
            // IPv6 Link-Local 未显式给出 scope 时，逐个尝试本机活跃物理口（有线优先）
            std::vector<uint32_t> scopes;
            if (LanScanner::IsIPv6LinkLocal(ip))
            {
                if (explicitScope != 0)
                {
                    scopes.push_back(explicitScope);
                }
                else
                {
                    for (auto const& ep : LanScanner::ActivePeerEndpoints())
                    {
                        if (ep.family == "ipv6" && ep.ipv6IfIndex != 0
                            && std::find(scopes.begin(), scopes.end(), ep.ipv6IfIndex) == scopes.end())
                        {
                            scopes.push_back(ep.ipv6IfIndex);
                        }
                    }
                }
            }
            if (scopes.empty()) scopes.push_back(0);

            std::string err;
            bool ok = false;
            for (uint32_t scopeId : scopes)
            {
                err.clear();
                ok = m_impl->PerformClientHandshake(ip, ctrlPort, "control", true, &err, scopeId);
                if (ok || err != "connect_failed") break;
            }
            if (ok)
            {
                m_impl->PerformBulkHandshakeLike(ip, bulkPort);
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

    bool Manager::SendTopologyHello(std::string_view jsonPayload, uint64_t generation, std::string_view peerId)
    {
        return SendSessionJson(PeerProtocol::PeerMessageType::TopologyHello, jsonPayload, generation, peerId);
    }

    bool Manager::SendDisplayIdentify(std::string_view jsonPayload, uint64_t generation, std::string_view peerId)
    {
        return SendSessionJson(PeerProtocol::PeerMessageType::DisplayIdentify, jsonPayload, generation, peerId);
    }

    bool Manager::SendDisplayHandoff(std::string_view jsonPayload, uint64_t generation, std::string_view peerId)
    {
        return !jsonPayload.empty() && jsonPayload.size() <= DisplayHandoff::kMaxPayload
            && SendSessionJson(PeerProtocol::PeerMessageType::DisplayHandoff, jsonPayload, generation, peerId);
    }

    bool Manager::SendSessionJson(PeerProtocol::PeerMessageType type, std::string_view jsonPayload,
        uint64_t generation, std::string_view peerId)
    {
        // Pin the negotiated control channel so a simultaneous reconnect cannot
        // deliver a command intended for the previous peer or an older client.
        std::shared_ptr<Impl::ActiveChannel> ch;
        {
            std::lock_guard<std::mutex> lock(m_impl->mutex);
            ch = m_impl->controlChannel;
            if (!ch || !generation || ch->generation != generation || !m_impl->config.IsPaired()
                || m_impl->config.trustedPeer->peerHostId != peerId) return false;
        }
        return m_impl->SendFrameOnChannel(ch, type,
            reinterpret_cast<uint8_t const*>(jsonPayload.data()), jsonPayload.size(), 0);
    }

    bool Manager::SendBulkMessage(
        PeerProtocol::PeerMessageType msgType,
        uint8_t const* payload,
        size_t payloadLen,
        uint16_t streamId)
    {
        return EnqueueBulkFrame(msgType, payload, payloadLen, streamId, ClipboardSync::BulkPriority::Auto);
    }

    bool Manager::EnqueueBulkFrame(
        PeerProtocol::PeerMessageType msgType,
        uint8_t const* payload,
        size_t payloadLen,
        uint16_t streamId,
        ClipboardSync::BulkPriority priority)
    {
        if (!m_impl || !m_impl->running.load(std::memory_order_acquire)) return false;
        {
            std::lock_guard<std::mutex> lock(m_impl->mutex);
            if (!m_impl->bulkChannel || m_impl->bulkChannel->sock == INVALID_SOCKET)
            {
                return false;
            }
        }
        ClipboardSync::BulkFrame frame{};
        frame.msgType = msgType;
        frame.streamId = streamId;
        frame.priority = priority;
        if (payload && payloadLen > 0)
        {
            frame.payload.assign(payload, payload + payloadLen);
        }
        return m_impl->bulkScheduler.Enqueue(std::move(frame));
    }

    std::vector<ClipboardSync::BulkFrame> Manager::PurgeBulkStream(
        uint16_t streamId,
        bool rejectFutureUntilUnblocked)
    {
        if (!m_impl) return {};
        return m_impl->bulkScheduler.PurgeStream(streamId, rejectFutureUntilUnblocked);
    }

    void Manager::UnblockBulkStream(uint16_t streamId)
    {
        if (!m_impl) return;
        m_impl->bulkScheduler.UnblockStream(streamId);
    }

    void Manager::RemoveBulkStream(uint16_t streamId)
    {
        if (!m_impl) return;
        m_impl->bulkScheduler.RemoveStream(streamId);
    }

    void Manager::SetBulkStreamMetadata(uint16_t streamId, bool manifestFinal, uint64_t totalBytes)
    {
        if (!m_impl) return;
        m_impl->bulkScheduler.SetStreamMetadata(streamId, manifestFinal, totalBytes);
    }

    bool Manager::ShouldUseSmallBulkChunks() const
    {
        if (!m_impl) return false;
        return m_impl->bulkScheduler.ShouldUseSmallChunks();
    }

    void Manager::SetPeerAdvertisedEndpoints(
        std::string const& hostId,
        std::vector<PeerProtocol::PeerAdvertisedEndpoint> const& endpoints)
    {
        if (!m_impl || hostId.empty()) return;
        bool changed = false;
        {
            std::lock_guard<std::mutex> lock(m_impl->mutex);
            auto& slot = m_impl->peerAdvertised[hostId];
            if (!(slot == endpoints))
            {
                slot = endpoints;
                changed = true;
                // 收到新的对端端点：清零有线升轨退避，下一监督周期立即尝试
                m_impl->wiredBackoffStep = 0;
                m_impl->nextWiredUpgradeMs = 0;
            }
        }
        if (changed)
        {
            size_t wiredCount = 0;
            for (auto const& e : endpoints)
            {
                if (e.transport == "wired") ++wiredCount;
            }
            LogInfo("PeerLink peer advertised endpoints updated: total=" + std::to_string(endpoints.size())
                + " wired=" + std::to_string(wiredCount));
        }
    }

    void Manager::SetPeerTransport(TransportKind transport)
    {
        bool changed = false;
        {
            std::lock_guard<std::mutex> lock(m_impl->mutex);
            if (m_impl->peerTransport != transport)
            {
                m_impl->peerTransport = transport;
                changed = true;
            }
        }
        if (changed)
        {
            m_impl->NotifyStateChanged();
        }
    }

    PeerProtocol::PeerClockSync Manager::ClockSyncSnapshot() const
    {
        if (!m_impl)
        {
            return {};
        }
        std::lock_guard<std::mutex> clkLock(m_impl->clockSyncMutex);
        return m_impl->clockSync;
    }

    bool Manager::PeerSupportsSymmetricV2() const noexcept
    {
        return m_impl && m_impl->peerSupportsSymmetricV2.load(std::memory_order_acquire);
    }

    void Manager::TriggerClockSyncWarmupBurst(int count)
    {
        if (!m_impl || count <= 0)
        {
            return;
        }
        m_impl->TriggerClockSyncBurstInternal(count);
    }

    void Manager::SetClockSyncHighRate(bool pooledActive) noexcept
    {
        if (!m_impl)
        {
            return;
        }
        bool const prev = m_impl->clockSyncHighRate.exchange(pooledActive, std::memory_order_acq_rel);
        if (prev != pooledActive)
        {
            {
                std::lock_guard<std::mutex> wakeLock(m_impl->clockSyncWakeMutex);
                if (pooledActive && m_impl->clockSyncBurstRemaining < 8)
                {
                    m_impl->clockSyncBurstRemaining = 8;
                }
                m_impl->clockSyncWakeImmediate = true;
            }
            m_impl->clockSyncWakeCv.notify_all();
        }
    }

    StateSnapshot Manager::GetStateSnapshot() const
    {
        std::lock_guard<std::mutex> lock(m_impl->mutex);
        return m_impl->BuildSnapshotUnlocked();
    }

    bool Manager::IsCurrentSession(bool isBulk, uint64_t generation) const
    {
        std::lock_guard<std::mutex> lock(m_impl->mutex);
        auto const& channel = isBulk ? m_impl->bulkChannel : m_impl->controlChannel;
        return generation == (channel && channel->sock != INVALID_SOCKET ? channel->generation : 0);
    }

    void Manager::AttachSynergyBridge(MiDisplay::Synergy::RustSynergyBridge* bridge) noexcept
    {
        if (!m_impl) return;
        MiDisplay::Synergy::RustSynergyBridge* prevBridge =
            m_impl->synergyBridge.exchange(bridge, std::memory_order_acq_rel);
        std::string activePeerId;
        std::string activePeerOs;
        std::string prevRegisteredPeerId;
        {
            std::lock_guard<std::mutex> lock(m_impl->mutex);
            prevRegisteredPeerId = m_impl->registeredRustPeerId;
            if (m_impl->controlChannel && m_impl->config.IsPaired())
            {
                activePeerId = m_impl->config.trustedPeer->peerHostId;
                activePeerOs = m_impl->config.trustedPeer->peerOs;
                m_impl->registeredRustPeerId = (bridge != nullptr) ? activePeerId : std::string{};
            }
            else
            {
                m_impl->registeredRustPeerId.clear();
            }
        }
        std::string const unregId = !prevRegisteredPeerId.empty() ? prevRegisteredPeerId : activePeerId;
        if (prevBridge != nullptr && prevBridge != bridge && !unregId.empty())
        {
            (void)prevBridge->UnregisterPeer(unregId);
        }
        if (bridge != nullptr && !activePeerId.empty())
        {
            (void)bridge->RegisterPeer(
                activePeerId,
                MiDisplay::Synergy::HostOsKindFromTag(activePeerOs));
        }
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
        PeerProtocol::PeerClockSync clockSync;
        bool clockHighRate{ false };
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
    bool Manager::SendTopologyHello(std::string_view, uint64_t, std::string_view) { return false; }
    bool Manager::SendDisplayIdentify(std::string_view, uint64_t, std::string_view) { return false; }
    bool Manager::SendDisplayHandoff(std::string_view, uint64_t, std::string_view) { return false; }
    bool Manager::SendBulkMessage(PeerProtocol::PeerMessageType, uint8_t const*, size_t, uint16_t) { return false; }
    bool Manager::EnqueueBulkFrame(PeerProtocol::PeerMessageType, uint8_t const*, size_t, uint16_t, ClipboardSync::BulkPriority) { return false; }
    std::vector<ClipboardSync::BulkFrame> Manager::PurgeBulkStream(uint16_t, bool) { return {}; }
    void Manager::UnblockBulkStream(uint16_t) {}
    void Manager::RemoveBulkStream(uint16_t) {}
    void Manager::SetBulkStreamMetadata(uint16_t, bool, uint64_t) {}
    bool Manager::ShouldUseSmallBulkChunks() const { return false; }
    void Manager::SetPeerAdvertisedEndpoints(std::string const&, std::vector<PeerProtocol::PeerAdvertisedEndpoint> const&) {}
    void Manager::SetPeerTransport(TransportKind transport) { m_impl->snapshot.peerTransport = transport; }
    PeerProtocol::PeerClockSync Manager::ClockSyncSnapshot() const { return m_impl->clockSync; }
    bool Manager::PeerSupportsSymmetricV2() const noexcept { return m_impl->snapshot.peerSupportsSymmetricV2; }
    void Manager::TriggerClockSyncWarmupBurst(int) {}
    void Manager::SetClockSyncHighRate(bool pooledActive) noexcept { m_impl->clockHighRate = pooledActive; }
    StateSnapshot Manager::GetStateSnapshot() const { return m_impl->snapshot; }
    bool Manager::IsCurrentSession(bool isBulk, uint64_t generation) const
    {
        auto const& snap = m_impl->snapshot;
        return generation == (isBulk ? snap.bulkSessionGeneration : snap.controlSessionGeneration);
    }
    void Manager::AttachSynergyBridge(MiDisplay::Synergy::RustSynergyBridge*) noexcept {}
} // namespace PeerLink

#endif
