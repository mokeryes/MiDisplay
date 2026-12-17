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
#include <iphlpapi.h>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "iphlpapi.lib")

#include <algorithm>
#include <array>
#include <cwctype>
#include <unordered_set>
#include <vector>

namespace LanScanner {
namespace {

struct WsaScope {
    bool ok{ false };

    WsaScope() noexcept {
        WSADATA data{};
        ok = (::WSAStartup(MAKEWORD(2, 2), &data) == 0);
    }

    ~WsaScope() noexcept {
        if (ok) {
            ::WSACleanup();
        }
    }

    WsaScope(WsaScope const&) = delete;
    WsaScope& operator=(WsaScope const&) = delete;
};

std::string WideToUtf8(wchar_t const* text) {
    if (!text || !*text) {
        return {};
    }
    int len = ::WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) {
        return {};
    }
    std::string out(static_cast<size_t>(len - 1), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), len - 1, nullptr, nullptr);
    return out;
}

bool IsVirtualAdapterWide(wchar_t const* description, wchar_t const* friendlyName) {
    if (IsVirtualOrTunnelAdapterName(WideToUtf8(description))) {
        return true;
    }
    if (IsVirtualOrTunnelAdapterName(WideToUtf8(friendlyName))) {
        return true;
    }
    return false;
}

enum class ProbeStage {
    Connecting,
    SendingCnxn,
    ReadingHeader,
};

struct InFlightSocket {
    SOCKET sock{ INVALID_SOCKET };
    std::string ip;
    uint32_t ipValue{ 0 };
    ULONGLONG deadlineMs{ 0 };
    ProbeStage stage{ ProbeStage::Connecting };
    size_t txSent{ 0 };
    size_t rxReceived{ 0 };
    std::array<uint8_t, kAdbHeaderSize> rxHeader{};
};

void AbortAndCloseSocket(SOCKET sock) noexcept {
    if (sock == INVALID_SOCKET) {
        return;
    }
    linger abortLinger{};
    abortLinger.l_onoff = 1;
    abortLinger.l_linger = 0;
    ::setsockopt(sock, SOL_SOCKET, SO_LINGER, reinterpret_cast<char const*>(&abortLinger), sizeof(abortLinger));
    ::closesocket(sock);
}

// 连接建立后立即尝试非阻塞发送 31B ADB CNXN 探测包；返回 false 表示连接出错应丢弃
bool AdvanceSendCnxn(InFlightSocket& item, std::vector<uint8_t> const& cnxnPacket) noexcept {
    while (item.txSent < cnxnPacket.size()) {
        int remaining = static_cast<int>(cnxnPacket.size() - item.txSent);
        int sent = ::send(
            item.sock,
            reinterpret_cast<char const*>(cnxnPacket.data() + item.txSent),
            remaining,
            0);
        if (sent > 0) {
            item.txSent += static_cast<size_t>(sent);
            continue;
        }
        int err = ::WSAGetLastError();
        if (sent == SOCKET_ERROR && (err == WSAEWOULDBLOCK || err == WSAEINPROGRESS)) {
            item.stage = ProbeStage::SendingCnxn;
            return true;
        }
        return false;
    }
    item.stage = ProbeStage::ReadingHeader;
    return true;
}

std::wstring FormatEndpointWide(std::string const& ip, uint16_t port) {
    std::string narrow = ip + ":" + std::to_string(port);
    return std::wstring(narrow.begin(), narrow.end());
}

} // namespace

std::vector<InterfaceAddress> ActivePrivateInterfaces() {
    ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_INCLUDE_GATEWAYS;
    ULONG bufSize = 16 * 1024;
    std::vector<BYTE> buffer;
    ULONG rc = ERROR_BUFFER_OVERFLOW;

    for (int attempt = 0; attempt < 3 && rc == ERROR_BUFFER_OVERFLOW; ++attempt) {
        buffer.resize(bufSize);
        rc = ::GetAdaptersAddresses(
            AF_INET,
            flags,
            nullptr,
            reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data()),
            &bufSize);
    }
    if (rc != NO_ERROR) {
        return {};
    }

    std::vector<InterfaceAddress> result;
    for (PIP_ADAPTER_ADDRESSES adapter = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data());
         adapter != nullptr;
         adapter = adapter->Next) {
        if (adapter->OperStatus != IfOperStatusUp) {
            continue;
        }
        // 仅接受真实有线以太网与 802.11 Wi-Fi，直接排除 Wintun (IF_TYPE_PROP_VIRTUAL=53)、TUN (IF_TYPE_TUNNEL=131) 等虚拟接口
        bool isPhysicalType = (adapter->IfType == IF_TYPE_ETHERNET_CSMACD ||
                               adapter->IfType == IF_TYPE_IEEE80211);
        if (!isPhysicalType || adapter->PhysicalAddressLength != 6) {
            continue;
        }
        // 彻底剔除 sing-box / Wintun / Clash / WSL / Hyper-V / Docker / VMware / 蓝牙 PAN / Wi-Fi Direct 等虚拟网卡
        if (IsVirtualAdapterWide(adapter->Description, adapter->FriendlyName)) {
            continue;
        }

        bool hasGateway = false;
        for (auto* gw = adapter->FirstGatewayAddress; gw != nullptr; gw = gw->Next) {
            if (gw->Address.lpSockaddr && gw->Address.lpSockaddr->sa_family == AF_INET) {
                auto const* gwSin = reinterpret_cast<sockaddr_in const*>(gw->Address.lpSockaddr);
                if (gwSin->sin_addr.s_addr != 0) {
                    hasGateway = true;
                    break;
                }
            }
        }

        for (PIP_ADAPTER_UNICAST_ADDRESS ua = adapter->FirstUnicastAddress;
             ua != nullptr;
             ua = ua->Next) {
            if (!ua->Address.lpSockaddr || ua->Address.lpSockaddr->sa_family != AF_INET) {
                continue;
            }
            if (ua->OnLinkPrefixLength < 1 || ua->OnLinkPrefixLength > 30) {
                continue;
            }

            auto const* sin = reinterpret_cast<sockaddr_in const*>(ua->Address.lpSockaddr);
            uint32_t ipHost = ::ntohl(sin->sin_addr.s_addr);
            uint32_t maskHost = (ua->OnLinkPrefixLength == 0)
                ? 0u
                : (~0u << (32u - static_cast<uint32_t>(ua->OnLinkPrefixLength)));
            if (!IsPrivateIPv4(ipHost) || !IsValidNetmask(maskHost)) {
                continue;
            }

            std::string name = WideToUtf8(adapter->FriendlyName);
            if (name.empty()) {
                name = WideToUtf8(adapter->Description);
            }
            if (name.empty() && adapter->AdapterName) {
                name = adapter->AdapterName;
            }

            bool isWired = (adapter->IfType == IF_TYPE_ETHERNET_CSMACD);
            result.push_back(InterfaceAddress{
                std::move(name),
                FormatIPv4(ipHost),
                FormatIPv4(maskHost),
                hasGateway,
                isWired,
                false
            });
            break; // 仅取该适配器的首个有效私有单播 IPv4
        }
    }

    std::stable_sort(result.begin(), result.end(), [](InterfaceAddress const& lhs, InterfaceAddress const& rhs) {
        if (lhs.preferredPhysical != rhs.preferredPhysical) {
            return lhs.preferredPhysical;
        }
        return lhs.name < rhs.name;
    });

    return result;
}

std::vector<InterfaceAddress> ActivePeerInterfaces() {
    ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_INCLUDE_GATEWAYS;
    ULONG bufSize = 16 * 1024;
    std::vector<BYTE> buffer;
    ULONG rc = ERROR_BUFFER_OVERFLOW;

    for (int attempt = 0; attempt < 3 && rc == ERROR_BUFFER_OVERFLOW; ++attempt) {
        buffer.resize(bufSize);
        rc = ::GetAdaptersAddresses(
            AF_INET,
            flags,
            nullptr,
            reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data()),
            &bufSize);
    }
    if (rc != NO_ERROR) {
        return {};
    }

    std::vector<InterfaceAddress> raw;
    for (PIP_ADAPTER_ADDRESSES adapter = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data());
         adapter != nullptr;
         adapter = adapter->Next) {
        if (adapter->OperStatus != IfOperStatusUp) {
            continue;
        }
        bool isWired = (adapter->IfType == IF_TYPE_ETHERNET_CSMACD);
        bool isWifi = (adapter->IfType == IF_TYPE_IEEE80211);
        if ((!isWired && !isWifi) || adapter->PhysicalAddressLength != 6) {
            continue;
        }
        if (IsVirtualAdapterWide(adapter->Description, adapter->FriendlyName)) {
            continue;
        }

        bool hasGateway = false;
        for (auto* gw = adapter->FirstGatewayAddress; gw != nullptr; gw = gw->Next) {
            if (gw->Address.lpSockaddr && gw->Address.lpSockaddr->sa_family == AF_INET) {
                auto const* gwSin = reinterpret_cast<sockaddr_in const*>(gw->Address.lpSockaddr);
                if (gwSin->sin_addr.s_addr != 0) {
                    hasGateway = true;
                    break;
                }
            }
        }

        for (PIP_ADAPTER_UNICAST_ADDRESS ua = adapter->FirstUnicastAddress;
             ua != nullptr;
             ua = ua->Next) {
            if (!ua->Address.lpSockaddr || ua->Address.lpSockaddr->sa_family != AF_INET) {
                continue;
            }
            if (ua->OnLinkPrefixLength < 1 || ua->OnLinkPrefixLength > 30) {
                continue;
            }

            auto const* sin = reinterpret_cast<sockaddr_in const*>(ua->Address.lpSockaddr);
            uint32_t ipHost = ::ntohl(sin->sin_addr.s_addr);
            uint32_t maskHost = (~0u << (32u - static_cast<uint32_t>(ua->OnLinkPrefixLength)));
            if (!IsPeerEligibleIPv4(ipHost) || !IsValidNetmask(maskHost)) {
                continue;
            }

            std::string name = WideToUtf8(adapter->FriendlyName);
            if (name.empty()) {
                name = WideToUtf8(adapter->Description);
            }
            if (name.empty() && adapter->AdapterName) {
                name = adapter->AdapterName;
            }

            raw.push_back(InterfaceAddress{
                std::move(name),
                FormatIPv4(ipHost),
                FormatIPv4(maskHost),
                // 无网关的物理有线网口（如双机网线直连 10.10.10.2/24）同样视为优选物理网卡；
                // 虚拟网卡已被上方 IF_TYPE / PhysicalAddressLength / IsVirtualAdapterWide 三道守卫排除
                hasGateway || isWired || IsLinkLocalIPv4(ipHost),
                isWired,
                IsLinkLocalIPv4(ipHost),
                static_cast<uint32_t>(adapter->IfIndex)
            });
        }
    }

    return FilterPeerInterfaces(raw);
}

LocalInterfaceTransport ProbeLocalInterfaceTransport(uint32_t localIpHostOrder) {
    if (localIpHostOrder == 0u) {
        return LocalInterfaceTransport::Unknown;
    }
    ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG bufSize = 16 * 1024;
    std::vector<BYTE> buffer;
    ULONG rc = ERROR_BUFFER_OVERFLOW;

    for (int attempt = 0; attempt < 3 && rc == ERROR_BUFFER_OVERFLOW; ++attempt) {
        buffer.resize(bufSize);
        rc = ::GetAdaptersAddresses(
            AF_INET,
            flags,
            nullptr,
            reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data()),
            &bufSize);
    }
    if (rc != NO_ERROR) {
        return IsLinkLocalIPv4(localIpHostOrder) ? LocalInterfaceTransport::Wired : LocalInterfaceTransport::Unknown;
    }

    for (PIP_ADAPTER_ADDRESSES adapter = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data());
         adapter != nullptr;
         adapter = adapter->Next) {
        if (adapter->OperStatus != IfOperStatusUp) {
            continue;
        }
        for (PIP_ADAPTER_UNICAST_ADDRESS ua = adapter->FirstUnicastAddress;
             ua != nullptr;
             ua = ua->Next) {
            if (!ua->Address.lpSockaddr || ua->Address.lpSockaddr->sa_family != AF_INET) {
                continue;
            }
            auto const* sin = reinterpret_cast<sockaddr_in const*>(ua->Address.lpSockaddr);
            if (::ntohl(sin->sin_addr.s_addr) != localIpHostOrder) {
                continue;
            }
            return ClassifyLocalInterfaceTransport(static_cast<uint32_t>(adapter->IfType), localIpHostOrder);
        }
    }
    return IsLinkLocalIPv4(localIpHostOrder) ? LocalInterfaceTransport::Wired : LocalInterfaceTransport::Unknown;
}

namespace {

// 统一拉取 AF_UNSPEC 适配器地址表（含 IPv4 单播与 IPv6 Link-Local）
bool FetchAdaptersAll(std::vector<BYTE>& buffer) {
    ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG bufSize = 32 * 1024;
    ULONG rc = ERROR_BUFFER_OVERFLOW;
    for (int attempt = 0; attempt < 3 && rc == ERROR_BUFFER_OVERFLOW; ++attempt) {
        buffer.resize(bufSize);
        rc = ::GetAdaptersAddresses(
            AF_UNSPEC,
            flags,
            nullptr,
            reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data()),
            &bufSize);
    }
    return rc == NO_ERROR;
}

// 仅放行物理以太网 / Wi-Fi / 千兆以太网（严格排除 Loopback / Tunnel / Wintun / PPP 等）
bool IsPhysicalPeerIfType(ULONG ifType) noexcept {
    return ifType == IF_TYPE_ETHERNET_CSMACD || ifType == IF_TYPE_IEEE80211 || ifType == 117u /* IF_TYPE_GIGABITETHERNET */;
}

} // namespace

LocalInterfaceTransport ClassifyInterfaceByIfIndex(uint32_t ifIndex) {
    if (ifIndex == 0u) {
        return LocalInterfaceTransport::Unknown;
    }
    std::vector<BYTE> buffer;
    if (!FetchAdaptersAll(buffer)) {
        return LocalInterfaceTransport::Unknown;
    }
    for (PIP_ADAPTER_ADDRESSES adapter = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data());
         adapter != nullptr;
         adapter = adapter->Next) {
        if (adapter->OperStatus != IfOperStatusUp) {
            continue;
        }
        if (static_cast<uint32_t>(adapter->IfIndex) != ifIndex && static_cast<uint32_t>(adapter->Ipv6IfIndex) != ifIndex) {
            continue;
        }
        return ClassifyLocalInterfaceTransport(static_cast<uint32_t>(adapter->IfType), 0u);
    }
    return LocalInterfaceTransport::Unknown;
}

std::vector<ActivePhysicalEndpoint> ActivePeerEndpoints() {
    std::vector<BYTE> buffer;
    if (!FetchAdaptersAll(buffer)) {
        return {};
    }

    std::vector<ActivePhysicalEndpoint> result;
    std::unordered_set<std::string> seen;
    for (PIP_ADAPTER_ADDRESSES adapter = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data());
         adapter != nullptr;
         adapter = adapter->Next) {
        if (adapter->OperStatus != IfOperStatusUp) {
            continue;
        }
        if (!IsPhysicalPeerIfType(adapter->IfType) || adapter->PhysicalAddressLength != 6) {
            continue;
        }
        if (IsVirtualAdapterWide(adapter->Description, adapter->FriendlyName)) {
            continue;
        }

        LocalInterfaceTransport const transport = ClassifyLocalInterfaceTransport(static_cast<uint32_t>(adapter->IfType), 0u);
        bool const isWired = (transport == LocalInterfaceTransport::Wired);
        std::string name = WideToUtf8(adapter->FriendlyName);
        if (name.empty()) {
            name = WideToUtf8(adapter->Description);
        }

        for (PIP_ADAPTER_UNICAST_ADDRESS ua = adapter->FirstUnicastAddress; ua != nullptr; ua = ua->Next) {
            if (!ua->Address.lpSockaddr) {
                continue;
            }
            // 仅接受已完成 DAD 的首选地址，避免 Tentative / Deprecated 的 fe80:: 被误上报
            if (ua->DadState != IpDadStatePreferred) {
                continue;
            }

            ActivePhysicalEndpoint ep;
            ep.isWired = isWired;
            ep.ipv4IfIndex = static_cast<uint32_t>(adapter->IfIndex);
            ep.ipv6IfIndex = static_cast<uint32_t>(adapter->Ipv6IfIndex);
            ep.name = name;

            if (ua->Address.lpSockaddr->sa_family == AF_INET) {
                if (ua->OnLinkPrefixLength < 1 || ua->OnLinkPrefixLength > 30) {
                    continue;
                }
                auto const* sin = reinterpret_cast<sockaddr_in const*>(ua->Address.lpSockaddr);
                uint32_t ipHost = ::ntohl(sin->sin_addr.s_addr);
                if (!IsPeerEligibleIPv4(ipHost)) {
                    continue;
                }
                ep.ip = FormatIPv4(ipHost);
                ep.family = "ipv4";
                ep.isLinkLocal = IsLinkLocalIPv4(ipHost);
            } else if (ua->Address.lpSockaddr->sa_family == AF_INET6) {
                if (adapter->Ipv6IfIndex == 0) {
                    continue;
                }
                auto const* sin6 = reinterpret_cast<sockaddr_in6 const*>(ua->Address.lpSockaddr);
                if (!IN6_IS_ADDR_LINKLOCAL(&sin6->sin6_addr)) {
                    continue;
                }
                char text[INET6_ADDRSTRLEN]{};
                if (!::inet_ntop(AF_INET6, const_cast<IN6_ADDR*>(&sin6->sin6_addr), text, sizeof(text))) {
                    continue;
                }
                ep.ip = SplitScopedIP(text).address; // 剥离任何 %scope
                ep.family = "ipv6";
                ep.isLinkLocal = true;
            } else {
                continue;
            }

            if (seen.insert(ep.ip).second) {
                result.push_back(std::move(ep));
            }
        }
    }

    SortPhysicalEndpoints(result);
    return result;
}

std::vector<std::wstring> ProbeHosts(
    std::vector<std::string> const& hosts,
    uint16_t port,
    int maxConcurrency,
    int timeoutMs) {
    if (port == 0 || hosts.empty()) {
        return {};
    }

    WsaScope wsa;
    if (!wsa.ok) {
        return {};
    }

    size_t concurrency = static_cast<size_t>(std::clamp(maxConcurrency, 1, 128));
    ULONGLONG connectTimeout = static_cast<ULONGLONG>(std::max(20, timeoutMs));
    ULONGLONG handshakeTimeout = std::max<ULONGLONG>(connectTimeout, 450);
    std::vector<uint8_t> const cnxnPacket = BuildAdbCnxnPacket();

    struct Target {
        std::string ip;
        uint32_t ipValue;
    };

    std::vector<Target> targets;
    targets.reserve(hosts.size());
    std::unordered_set<uint32_t> seen;
    seen.reserve(hosts.size());
    for (auto const& host : hosts) {
        if (auto ipOpt = ParseIPv4(host)) {
            if (seen.insert(*ipOpt).second) {
                targets.push_back(Target{ FormatIPv4(*ipOpt), *ipOpt });
            }
        }
    }
    if (targets.empty()) {
        return {};
    }

    size_t nextIndex = 0;
    std::vector<InFlightSocket> inFlight;
    inFlight.reserve(concurrency);
    std::vector<Target> openHosts;

    while (nextIndex < targets.size() || !inFlight.empty()) {
        ULONGLONG nowStart = ::GetTickCount64();
        while (inFlight.size() < concurrency && nextIndex < targets.size()) {
            Target const& target = targets[nextIndex++];
            SOCKET sock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (sock == INVALID_SOCKET) {
                break;
            }

            u_long nonBlocking = 1;
            if (::ioctlsocket(sock, FIONBIO, &nonBlocking) != 0) {
                ::closesocket(sock);
                continue;
            }

            sockaddr_in sin{};
            sin.sin_family = AF_INET;
            sin.sin_port = ::htons(port);
            sin.sin_addr.s_addr = ::htonl(target.ipValue);

            int rc = ::connect(sock, reinterpret_cast<sockaddr const*>(&sin), sizeof(sin));
            if (rc == 0) {
                InFlightSocket connectedItem{};
                connectedItem.sock = sock;
                connectedItem.ip = target.ip;
                connectedItem.ipValue = target.ipValue;
                connectedItem.deadlineMs = nowStart + handshakeTimeout;
                if (AdvanceSendCnxn(connectedItem, cnxnPacket)) {
                    inFlight.push_back(std::move(connectedItem));
                } else {
                    AbortAndCloseSocket(sock);
                }
            } else {
                int err = ::WSAGetLastError();
                if (err == WSAEWOULDBLOCK || err == WSAEINPROGRESS) {
                    InFlightSocket pendingItem{};
                    pendingItem.sock = sock;
                    pendingItem.ip = target.ip;
                    pendingItem.ipValue = target.ipValue;
                    pendingItem.deadlineMs = nowStart + connectTimeout;
                    pendingItem.stage = ProbeStage::Connecting;
                    inFlight.push_back(std::move(pendingItem));
                } else {
                    ::closesocket(sock);
                }
            }
        }

        if (inFlight.empty()) {
            continue;
        }

        ULONGLONG nowBeforePoll = ::GetTickCount64();
        ULONGLONG earliestDeadline = inFlight.front().deadlineMs;
        for (auto const& item : inFlight) {
            if (item.deadlineMs < earliestDeadline) {
                earliestDeadline = item.deadlineMs;
            }
        }

        INT waitMs = 1;
        if (earliestDeadline > nowBeforePoll) {
            ULONGLONG delta = std::min<ULONGLONG>(earliestDeadline - nowBeforePoll, handshakeTimeout);
            waitMs = static_cast<INT>(std::max<ULONGLONG>(1, delta));
        }

        std::vector<WSAPOLLFD> pollFds;
        pollFds.reserve(inFlight.size());
        for (auto const& item : inFlight) {
            WSAPOLLFD pfd{};
            pfd.fd = item.sock;
            pfd.events = (item.stage == ProbeStage::ReadingHeader) ? POLLRDNORM : POLLWRNORM;
            pfd.revents = 0;
            pollFds.push_back(pfd);
        }

        int pollRc = ::WSAPoll(pollFds.data(), static_cast<ULONG>(pollFds.size()), waitMs);
        if (pollRc == SOCKET_ERROR) {
            int err = ::WSAGetLastError();
            if (err == WSAEINTR) {
                continue;
            }
        }

        ULONGLONG nowAfterPoll = ::GetTickCount64();
        std::vector<InFlightSocket> remaining;
        remaining.reserve(inFlight.size());

        for (size_t i = 0; i < inFlight.size(); ++i) {
            auto item = std::move(inFlight[i]);
            SHORT revents = pollFds[i].revents;

            if (item.stage == ProbeStage::Connecting) {
                if (revents != 0) {
                    int soErr = 0;
                    int optLen = sizeof(soErr);
                    bool gotOpt = (::getsockopt(
                        item.sock,
                        SOL_SOCKET,
                        SO_ERROR,
                        reinterpret_cast<char*>(&soErr),
                        &optLen) == 0);
                    if (gotOpt &&
                        soErr == 0 &&
                        (revents & (POLLERR | POLLHUP | POLLNVAL)) == 0 &&
                        (revents & POLLWRNORM) != 0) {
                        item.deadlineMs = nowAfterPoll + handshakeTimeout;
                        if (AdvanceSendCnxn(item, cnxnPacket)) {
                            remaining.push_back(std::move(item));
                            continue;
                        }
                    }
                    AbortAndCloseSocket(item.sock);
                } else if (nowAfterPoll >= item.deadlineMs) {
                    AbortAndCloseSocket(item.sock);
                } else {
                    remaining.push_back(std::move(item));
                }
            } else if (item.stage == ProbeStage::SendingCnxn) {
                if ((revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
                    AbortAndCloseSocket(item.sock);
                } else if ((revents & POLLWRNORM) != 0) {
                    if (AdvanceSendCnxn(item, cnxnPacket) && nowAfterPoll < item.deadlineMs) {
                        remaining.push_back(std::move(item));
                    } else {
                        AbortAndCloseSocket(item.sock);
                    }
                } else if (nowAfterPoll >= item.deadlineMs) {
                    AbortAndCloseSocket(item.sock);
                } else {
                    remaining.push_back(std::move(item));
                }
            } else { // ProbeStage::ReadingHeader
                if ((revents & POLLNVAL) != 0) {
                    AbortAndCloseSocket(item.sock);
                    continue;
                }
                if ((revents & (POLLRDNORM | POLLHUP | POLLERR)) != 0) {
                    bool closedOrError = false;
                    while (item.rxReceived < kAdbHeaderSize) {
                        int want = static_cast<int>(kAdbHeaderSize - item.rxReceived);
                        int got = ::recv(
                            item.sock,
                            reinterpret_cast<char*>(item.rxHeader.data() + item.rxReceived),
                            want,
                            0);
                        if (got > 0) {
                            item.rxReceived += static_cast<size_t>(got);
                        } else if (got == 0) {
                            closedOrError = true;
                            break;
                        } else {
                            int err = ::WSAGetLastError();
                            if (err != WSAEWOULDBLOCK && err != WSAEINPROGRESS) {
                                closedOrError = true;
                            }
                            break;
                        }
                    }

                    if (item.rxReceived >= kAdbHeaderSize) {
                        if (IsValidAdbPacketHeader(item.rxHeader.data(), item.rxReceived)) {
                            openHosts.push_back(Target{ item.ip, item.ipValue });
                        }
                        AbortAndCloseSocket(item.sock);
                    } else if (closedOrError || (revents & (POLLHUP | POLLERR)) != 0 || nowAfterPoll >= item.deadlineMs) {
                        AbortAndCloseSocket(item.sock);
                    } else {
                        remaining.push_back(std::move(item));
                    }
                } else if (nowAfterPoll >= item.deadlineMs) {
                    AbortAndCloseSocket(item.sock);
                } else {
                    remaining.push_back(std::move(item));
                }
            }
        }

        inFlight = std::move(remaining);
    }

    std::sort(openHosts.begin(), openHosts.end(), [](Target const& lhs, Target const& rhs) {
        return lhs.ipValue < rhs.ipValue;
    });

    std::vector<std::wstring> result;
    result.reserve(openHosts.size());
    for (auto const& host : openHosts) {
        result.push_back(FormatEndpointWide(host.ip, port));
    }
    return result;
}

std::vector<std::wstring> ScanAdbMonitors(uint16_t port, int maxConcurrency, int timeoutMs) {
    auto interfaces = ActivePrivateInterfaces();
    if (interfaces.empty()) {
        return {};
    }
    auto targets = CollectScanTargets(interfaces, 3);
    if (targets.empty()) {
        return {};
    }
    return ProbeHosts(targets, port, maxConcurrency, timeoutMs);
}

} // namespace LanScanner

#else

namespace LanScanner {

std::vector<InterfaceAddress> ActivePrivateInterfaces() {
    return {};
}

std::vector<InterfaceAddress> ActivePeerInterfaces() {
    return {};
}

LocalInterfaceTransport ProbeLocalInterfaceTransport(uint32_t localIpHostOrder) {
    // 非 Windows 便携实现：仅 Link-Local 推断为有线，其余未知
    return IsLinkLocalIPv4(localIpHostOrder) ? LocalInterfaceTransport::Wired : LocalInterfaceTransport::Unknown;
}

LocalInterfaceTransport ClassifyInterfaceByIfIndex(uint32_t /*ifIndex*/) {
    return LocalInterfaceTransport::Unknown;
}

std::vector<ActivePhysicalEndpoint> ActivePeerEndpoints() {
    return {};
}

std::vector<std::wstring> ProbeHosts(
    std::vector<std::string> const& /*hosts*/,
    uint16_t /*port*/,
    int /*maxConcurrency*/,
    int /*timeoutMs*/) {
    return {};
}

std::vector<std::wstring> ScanAdbMonitors(
    uint16_t /*port*/,
    int /*maxConcurrency*/,
    int /*timeoutMs*/) {
    return {};
}

} // namespace LanScanner

#endif
