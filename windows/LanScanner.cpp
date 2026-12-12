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

std::wstring ToLowerWide(wchar_t const* text) {
    if (!text) {
        return {};
    }
    std::wstring out;
    for (wchar_t const* p = text; *p; ++p) {
        out.push_back(static_cast<wchar_t>(std::towlower(*p)));
    }
    return out;
}

bool ContainsVirtualAdapterKeyword(wchar_t const* description, wchar_t const* friendlyName) {
    static constexpr std::array<wchar_t const*, 8> kVirtualKeywords = {
        L"hyper-v",
        L"vethernet",
        L"wsl",
        L"vmware",
        L"virtualbox",
        L"tap-windows",
        L"tailscale",
        L"zerotier",
    };

    std::wstring descLower = ToLowerWide(description);
    std::wstring nameLower = ToLowerWide(friendlyName);
    for (auto const* kw : kVirtualKeywords) {
        if (descLower.find(kw) != std::wstring::npos || nameLower.find(kw) != std::wstring::npos) {
            return true;
        }
    }
    return false;
}

struct InFlightSocket {
    SOCKET sock{ INVALID_SOCKET };
    std::string ip;
    uint32_t ipValue{ 0 };
    ULONGLONG deadlineMs{ 0 };
};

std::wstring FormatEndpointWide(std::string const& ip, uint16_t port) {
    std::string narrow = ip + ":" + std::to_string(port);
    return std::wstring(narrow.begin(), narrow.end());
}

} // namespace

std::vector<InterfaceAddress> ActivePrivateInterfaces() {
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
        return {};
    }

    std::vector<InterfaceAddress> result;
    for (PIP_ADAPTER_ADDRESSES adapter = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data());
         adapter != nullptr;
         adapter = adapter->Next) {
        if (adapter->OperStatus != IfOperStatusUp) {
            continue;
        }
        if (adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK || adapter->IfType == IF_TYPE_TUNNEL) {
            continue;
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

            bool isPhysicalType = (adapter->IfType == IF_TYPE_ETHERNET_CSMACD ||
                                   adapter->IfType == IF_TYPE_IEEE80211);
            bool preferred = isPhysicalType &&
                             !ContainsVirtualAdapterKeyword(adapter->Description, adapter->FriendlyName);

            std::string name = WideToUtf8(adapter->FriendlyName);
            if (name.empty() && adapter->AdapterName) {
                name = adapter->AdapterName;
            }

            result.push_back(InterfaceAddress{
                std::move(name),
                FormatIPv4(ipHost),
                FormatIPv4(maskHost),
                preferred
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
    ULONGLONG timeout = static_cast<ULONGLONG>(std::max(20, timeoutMs));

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
                openHosts.push_back(target);
                ::closesocket(sock);
            } else {
                int err = ::WSAGetLastError();
                if (err == WSAEWOULDBLOCK || err == WSAEINPROGRESS) {
                    inFlight.push_back(InFlightSocket{
                        sock,
                        target.ip,
                        target.ipValue,
                        nowStart + timeout
                    });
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
            ULONGLONG delta = std::min<ULONGLONG>(earliestDeadline - nowBeforePoll, timeout);
            waitMs = static_cast<INT>(std::max<ULONGLONG>(1, delta));
        }

        std::vector<WSAPOLLFD> pollFds;
        pollFds.reserve(inFlight.size());
        for (auto const& item : inFlight) {
            WSAPOLLFD pfd{};
            pfd.fd = item.sock;
            pfd.events = POLLWRNORM;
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
            auto const& item = inFlight[i];
            SHORT revents = pollFds[i].revents;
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
                    openHosts.push_back(Target{ item.ip, item.ipValue });
                }
                ::closesocket(item.sock);
            } else if (nowAfterPoll >= item.deadlineMs) {
                ::closesocket(item.sock);
            } else {
                remaining.push_back(item);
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
