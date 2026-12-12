#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace LanScanner {

inline constexpr uint16_t kDefaultAdbPort = 5555;
inline constexpr int kDefaultMaxConcurrency = 64;
inline constexpr int kDefaultTimeoutMs = 350;

struct InterfaceAddress {
    std::string name;
    std::string ipv4;
    std::string netmask;
    bool preferredPhysical{ false };
};

inline std::optional<uint32_t> ParseIPv4(std::string_view raw) noexcept {
    auto isSpace = [](char ch) noexcept {
        return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '\f' || ch == '\v';
    };

    size_t begin = 0;
    size_t end = raw.size();
    while (begin < end && isSpace(raw[begin])) {
        ++begin;
    }
    while (end > begin && isSpace(raw[end - 1])) {
        --end;
    }
    if (begin == end) {
        return std::nullopt;
    }

    std::string_view trimmed = raw.substr(begin, end - begin);
    uint32_t value = 0;
    size_t pos = 0;

    for (int partIndex = 0; partIndex < 4; ++partIndex) {
        size_t dot = (partIndex < 3) ? trimmed.find('.', pos) : std::string_view::npos;
        if (partIndex < 3 && dot == std::string_view::npos) {
            return std::nullopt;
        }
        std::string_view part = (partIndex < 3)
            ? trimmed.substr(pos, dot - pos)
            : trimmed.substr(pos);

        if (part.empty() || part.size() > 3) {
            return std::nullopt;
        }
        if (part.size() > 1 && part[0] == '0') {
            return std::nullopt;
        }

        uint32_t octet = 0;
        for (char ch : part) {
            if (ch < '0' || ch > '9') {
                return std::nullopt;
            }
            octet = octet * 10u + static_cast<uint32_t>(ch - '0');
        }
        if (octet > 255u) {
            return std::nullopt;
        }

        value = (value << 8) | octet;
        if (partIndex < 3) {
            pos = dot + 1;
        }
    }

    return value;
}

inline std::string FormatIPv4(uint32_t hostOrder) {
    uint32_t a = (hostOrder >> 24) & 0xFFu;
    uint32_t b = (hostOrder >> 16) & 0xFFu;
    uint32_t c = (hostOrder >> 8) & 0xFFu;
    uint32_t d = hostOrder & 0xFFu;
    return std::to_string(a) + "." + std::to_string(b) + "." + std::to_string(c) + "." + std::to_string(d);
}

inline bool IsPrivateIPv4(uint32_t hostOrder) noexcept {
    if ((hostOrder & 0xFF000000u) == 0x0A000000u) {
        return true; // 10.0.0.0/8
    }
    if ((hostOrder & 0xFFF00000u) == 0xAC100000u) {
        return true; // 172.16.0.0/12
    }
    if ((hostOrder & 0xFFFF0000u) == 0xC0A80000u) {
        return true; // 192.168.0.0/16
    }
    return false;
}

inline bool IsValidNetmask(uint32_t hostOrder) noexcept {
    if (hostOrder == 0u) {
        return false;
    }
    uint32_t inv = ~hostOrder;
    return (inv & (inv + 1u)) == 0u;
}

inline std::vector<std::string> CandidateHosts(std::string_view ipv4, std::string_view netmask) {
    auto ipOpt = ParseIPv4(ipv4);
    auto maskOpt = ParseIPv4(netmask);
    if (!ipOpt || !maskOpt || !IsPrivateIPv4(*ipOpt) || !IsValidNetmask(*maskOpt)) {
        return {};
    }

    uint32_t ip = *ipOpt;
    uint32_t effectiveMask = (*maskOpt) | 0xFFFFFF00u;
    uint32_t network = ip & effectiveMask;
    uint32_t broadcast = network | ~effectiveMask;
    if (broadcast <= network || (broadcast - network) <= 1u) {
        return {};
    }

    uint32_t firstHost = network + 1u;
    uint32_t lastHost = broadcast - 1u;
    std::vector<std::string> hosts;
    hosts.reserve(static_cast<size_t>(lastHost - firstHost + 1u));
    for (uint32_t current = firstHost; current <= lastHost; ++current) {
        if (current != ip) {
            hosts.push_back(FormatIPv4(current));
        }
    }
    return hosts;
}

inline std::vector<std::string> CollectScanTargets(
    std::vector<InterfaceAddress> const& interfaces,
    size_t maxSubnets = 3) {
    if (interfaces.empty() || maxSubnets == 0) {
        return {};
    }

    std::vector<InterfaceAddress> ordered = interfaces;
    std::stable_sort(ordered.begin(), ordered.end(), [](InterfaceAddress const& lhs, InterfaceAddress const& rhs) {
        return lhs.preferredPhysical && !rhs.preferredPhysical;
    });

    std::unordered_set<uint32_t> selfIPs;
    selfIPs.reserve(ordered.size());
    for (auto const& iface : ordered) {
        if (auto ipOpt = ParseIPv4(iface.ipv4)) {
            selfIPs.insert(*ipOpt);
        }
    }

    std::vector<std::string> targets;
    std::unordered_set<uint32_t> visitedSubnets;
    std::unordered_set<uint32_t> seenHosts;

    for (auto const& iface : ordered) {
        auto ipOpt = ParseIPv4(iface.ipv4);
        auto maskOpt = ParseIPv4(iface.netmask);
        if (!ipOpt || !maskOpt || !IsPrivateIPv4(*ipOpt) || !IsValidNetmask(*maskOpt)) {
            continue;
        }

        auto candidates = CandidateHosts(iface.ipv4, iface.netmask);
        if (candidates.empty()) {
            continue;
        }

        uint32_t subnet24 = (*ipOpt) & 0xFFFFFF00u;
        if (!visitedSubnets.insert(subnet24).second) {
            continue;
        }

        for (auto const& host : candidates) {
            auto hostVal = ParseIPv4(host);
            if (!hostVal || selfIPs.count(*hostVal) > 0) {
                continue;
            }
            if (seenHosts.insert(*hostVal).second) {
                targets.push_back(host);
            }
        }

        if (visitedSubnets.size() >= maxSubnets) {
            break;
        }
    }

    return targets;
}

std::vector<InterfaceAddress> ActivePrivateInterfaces();

std::vector<std::wstring> ProbeHosts(
    std::vector<std::string> const& hosts,
    uint16_t port = kDefaultAdbPort,
    int maxConcurrency = kDefaultMaxConcurrency,
    int timeoutMs = kDefaultTimeoutMs);

std::vector<std::wstring> ScanAdbMonitors(
    uint16_t port = kDefaultAdbPort,
    int maxConcurrency = kDefaultMaxConcurrency,
    int timeoutMs = kDefaultTimeoutMs);

} // namespace LanScanner
