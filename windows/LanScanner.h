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
    bool isWiredHint{ false };
    bool isLinkLocal{ false };
};

namespace Detail {

inline char AsciiLower(char ch) noexcept {
    return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
}

inline bool IsAsciiAlnum(char ch) noexcept {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9');
}

inline std::string ToLowerAscii(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (char ch : text) {
        out.push_back(AsciiLower(ch));
    }
    return out;
}

// 词边界匹配短令牌（如 tun / tap / tun0 / singbox_tun / meta tun），防止误伤普通英文单词
inline bool ContainsTokenPrefixDigits(std::string_view lowerText, std::string_view token) noexcept {
    if (token.empty() || lowerText.size() < token.size()) {
        return false;
    }
    size_t pos = 0;
    while ((pos = lowerText.find(token, pos)) != std::string_view::npos) {
        bool leftBoundary = (pos == 0) || !IsAsciiAlnum(lowerText[pos - 1]);
        size_t after = pos + token.size();
        while (after < lowerText.size() && lowerText[after] >= '0' && lowerText[after] <= '9') {
            ++after;
        }
        bool rightBoundary = (after == lowerText.size()) || !IsAsciiAlnum(lowerText[after]);
        if (leftBoundary && rightBoundary) {
            return true;
        }
        pos += 1;
    }
    return false;
}

inline constexpr uint32_t ReadLe32(uint8_t const* p) noexcept {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

inline constexpr void WriteLe32(uint8_t* p, uint32_t v) noexcept {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

} // namespace Detail

// 识别代理 TUN/TAP（sing-box / Wintun / Clash / Mihomo / WireGuard 等）与主机虚拟交换机（WSL / Hyper-V / Docker / VMware 等）
inline bool IsVirtualOrTunnelAdapterName(std::string_view text) {
    if (text.empty()) {
        return false;
    }
    std::string lower = Detail::ToLowerAscii(text);

    static constexpr std::string_view kSubstrings[] = {
        "wintun",
        "sing-box",
        "singbox",
        "tap-windows",
        "tap adapter",
        "clash",
        "mihomo",
        "flclash",
        "nekoray",
        "nekobox",
        "hiddify",
        "karing",
        "v2ray",
        "xray",
        "surge",
        "wireguard",
        "openvpn",
        "tailscale",
        "zerotier",
        "radmin",
        "hamachi",
        "nordlynx",
        "mullvad",
        "protonvpn",
        "cloudflare",
        "hyper-v",
        "vethernet",
        "wsl",
        "docker",
        "vmware",
        "vmnet",
        "virtualbox",
        "vbox",
        "loopback",
        "npcap",
        "bluetooth",
        "wi-fi direct",
        "hosted network",
        "virtual adapter",
        "pseudo",
    };
    for (auto kw : kSubstrings) {
        if (lower.find(kw) != std::string::npos) {
            return true;
        }
    }

    static constexpr std::string_view kTokens[] = {
        "tun",
        "utun",
        "tap",
        "meta",
        "warp",
    };
    for (auto tok : kTokens) {
        if (Detail::ContainsTokenPrefixDigits(lower, tok)) {
            return true;
        }
    }
    return false;
}

// Android ADB 传输层协议常量（system/core/adb/protocol.txt）
inline constexpr uint32_t kAdbCmdSync = 0x434e5953u; // 'SYNC'
inline constexpr uint32_t kAdbCmdCnxn = 0x4e584e43u; // 'CNXN'
inline constexpr uint32_t kAdbCmdAuth = 0x48545541u; // 'AUTH'
inline constexpr uint32_t kAdbCmdOpen = 0x4e45504fu; // 'OPEN'
inline constexpr uint32_t kAdbCmdOkay = 0x59414b4fu; // 'OKAY'
inline constexpr uint32_t kAdbCmdClse = 0x45534c43u; // 'CLSE'
inline constexpr uint32_t kAdbCmdWrte = 0x45545257u; // 'WRTE'
inline constexpr uint32_t kAdbCmdStls = 0x534c5453u; // 'STLS'
inline constexpr uint32_t kAdbVersion = 0x01000000u;
inline constexpr uint32_t kAdbMaxPayload = 4096u;
inline constexpr size_t kAdbHeaderSize = 24;
inline constexpr size_t kAdbCnxnProbeSize = 31; // 24B header + "host::\0" (7B)

// 构造 31 字节标准 ADB CNXN 探测包：真实显示器 adbd 会立即回复 24B AUTH/CNXN/STLS 头，
// 而 sing-box TUN (stack: mixed) 伪造 TCP 握手对不存在的局域网 IP 不会返回合法 ADB 帧头。
inline std::vector<uint8_t> BuildAdbCnxnPacket() {
    static constexpr char kBanner[] = "host::"; // 含末尾 '\0' 共 7 字节
    constexpr uint32_t payloadLen = sizeof(kBanner);
    uint32_t checksum = 0;
    for (size_t i = 0; i < payloadLen; ++i) {
        checksum += static_cast<uint8_t>(kBanner[i]);
    }

    std::vector<uint8_t> packet(kAdbHeaderSize + payloadLen, 0);
    Detail::WriteLe32(packet.data() + 0, kAdbCmdCnxn);
    Detail::WriteLe32(packet.data() + 4, kAdbVersion);
    Detail::WriteLe32(packet.data() + 8, kAdbMaxPayload);
    Detail::WriteLe32(packet.data() + 12, payloadLen);
    Detail::WriteLe32(packet.data() + 16, checksum);
    Detail::WriteLe32(packet.data() + 20, kAdbCmdCnxn ^ 0xFFFFFFFFu);
    for (size_t i = 0; i < payloadLen; ++i) {
        packet[kAdbHeaderSize + i] = static_cast<uint8_t>(kBanner[i]);
    }
    return packet;
}

// 校验对端首包 24 字节是否为真实 Android adbd 协议帧头（command ^ 0xFFFFFFFF == magic）
inline bool IsValidAdbPacketHeader(uint8_t const* data, size_t length) noexcept {
    if (!data || length < kAdbHeaderSize) {
        return false;
    }
    uint32_t cmd = Detail::ReadLe32(data + 0);
    uint32_t dataLen = Detail::ReadLe32(data + 12);
    uint32_t magic = Detail::ReadLe32(data + 20);
    if (magic != (cmd ^ 0xFFFFFFFFu)) {
        return false;
    }
    if (dataLen > (1024u * 1024u)) {
        return false;
    }
    switch (cmd) {
    case kAdbCmdCnxn:
    case kAdbCmdAuth:
    case kAdbCmdStls:
    case kAdbCmdOpen:
    case kAdbCmdOkay:
    case kAdbCmdClse:
    case kAdbCmdSync:
    case kAdbCmdWrte:
        return true;
    default:
        return false;
    }
}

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

// IPv4 Link-Local (RFC 3927): 169.254.1.0 - 169.254.254.255（零配置网线直连 Mac <-> Windows）
inline bool IsLinkLocalIPv4(uint32_t hostOrder) noexcept {
    return hostOrder >= 0xA9FE0100u && hostOrder <= 0xA9FEFEFFu;
}

inline bool IsPeerEligibleIPv4(uint32_t hostOrder) noexcept {
    return IsPrivateIPv4(hostOrder) || IsLinkLocalIPv4(hostOrder);
}

inline bool IsValidNetmask(uint32_t hostOrder) noexcept {
    if (hostOrder == 0u) {
        return false;
    }
    uint32_t inv = ~hostOrder;
    return (inv & (inv + 1u)) == 0u;
}

inline std::optional<std::string> DirectedBroadcastIPv4(std::string_view ipv4, std::string_view netmask) {
    auto ipOpt = ParseIPv4(ipv4);
    auto maskOpt = ParseIPv4(netmask);
    if (!ipOpt || !maskOpt || !IsValidNetmask(*maskOpt)) {
        return std::nullopt;
    }
    uint32_t broadcast = (*ipOpt & *maskOpt) | ~(*maskOpt);
    return FormatIPv4(broadcast);
}

// 过滤可用于 Peer Link 发现与直连的物理网卡（同时放行 RFC 1918 私有网段与 169.254.0.0/16 Link-Local）
inline std::vector<InterfaceAddress> FilterPeerInterfaces(std::vector<InterfaceAddress> const& interfaces) {
    std::vector<InterfaceAddress> out;
    out.reserve(interfaces.size());
    std::unordered_set<uint32_t> seenIps;
    for (auto const& iface : interfaces) {
        if (IsVirtualOrTunnelAdapterName(iface.name)) {
            continue;
        }
        auto ipOpt = ParseIPv4(iface.ipv4);
        auto maskOpt = ParseIPv4(iface.netmask);
        if (!ipOpt || !maskOpt || !IsPeerEligibleIPv4(*ipOpt) || !IsValidNetmask(*maskOpt)) {
            continue;
        }
        if (!seenIps.insert(*ipOpt).second) {
            continue;
        }
        InterfaceAddress item = iface;
        item.isLinkLocal = IsLinkLocalIPv4(*ipOpt);
        out.push_back(std::move(item));
    }
    std::stable_sort(out.begin(), out.end(), [](InterfaceAddress const& a, InterfaceAddress const& b) {
        int rankA = (a.isLinkLocal && a.isWiredHint) ? 0 : (a.isWiredHint ? 1 : (a.isLinkLocal ? 2 : 3));
        int rankB = (b.isLinkLocal && b.isWiredHint) ? 0 : (b.isWiredHint ? 1 : (b.isLinkLocal ? 2 : 3));
        if (rankA != rankB) return rankA < rankB;
        if (a.preferredPhysical != b.preferredPhysical) return a.preferredPhysical;
        return a.name < b.name;
    });
    return out;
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

    // 1. 收集全部本机私有 IP（无论物理/虚拟网卡均排除自身 IP），并彻底剔除 TUN/代理/虚拟交换机网卡
    std::unordered_set<uint32_t> selfIPs;
    selfIPs.reserve(interfaces.size());
    std::vector<InterfaceAddress> eligible;
    eligible.reserve(interfaces.size());
    bool hasPreferredPhysical = false;

    for (auto const& iface : interfaces) {
        if (auto ipOpt = ParseIPv4(iface.ipv4)) {
            selfIPs.insert(*ipOpt);
        }
        if (IsVirtualOrTunnelAdapterName(iface.name)) {
            continue;
        }
        auto ipOpt = ParseIPv4(iface.ipv4);
        auto maskOpt = ParseIPv4(iface.netmask);
        if (!ipOpt || !maskOpt || !IsPrivateIPv4(*ipOpt) || !IsValidNetmask(*maskOpt)) {
            continue;
        }
        if (iface.preferredPhysical) {
            hasPreferredPhysical = true;
        }
        eligible.push_back(iface);
    }

    if (eligible.empty()) {
        return {};
    }

    // 2. 当存在真实物理局域网网卡（preferredPhysical）时，只扫描物理局域网，绝不外溢到无网关/次级虚拟网段；
    //    仅当全部候选均为非 preferred（例如特殊直连网口）时才作为兜底扫描。
    std::vector<InterfaceAddress> ordered;
    ordered.reserve(eligible.size());
    for (auto const& iface : eligible) {
        if (!hasPreferredPhysical || iface.preferredPhysical) {
            ordered.push_back(iface);
        }
    }

    std::vector<std::string> targets;
    std::unordered_set<uint32_t> visitedSubnets;
    std::unordered_set<uint32_t> seenHosts;

    for (auto const& iface : ordered) {
        auto ipOpt = ParseIPv4(iface.ipv4);
        auto candidates = CandidateHosts(iface.ipv4, iface.netmask);
        if (!ipOpt || candidates.empty()) {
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
std::vector<InterfaceAddress> ActivePeerInterfaces();

// 本机出站 Socket 所在网卡介质（有线 / 无线 / 未知），用于连接介质展示与 TopologyHello 上报
enum class LocalInterfaceTransport : uint8_t {
    Unknown = 0,
    Wired = 1,
    Wifi = 2,
};

// 根据适配器 IfType 与本机 IP 推断介质（纯逻辑，便携可测）
// ifType 取值：6=ETHERNET_CSMACD, 62=FASTETHER, 69=FASTETHER_FX, 71=IEEE80211, 117=GIGABITETHERNET
inline LocalInterfaceTransport ClassifyLocalInterfaceTransport(uint32_t ifType, uint32_t localIpHostOrder) noexcept {
    constexpr uint32_t kIfEthernet = 6u;
    constexpr uint32_t kIfFastEther = 62u;
    constexpr uint32_t kIfFastEtherFx = 69u;
    constexpr uint32_t kIfWifi = 71u;
    constexpr uint32_t kIfGigabitEther = 117u;
    if (ifType == kIfWifi) {
        return LocalInterfaceTransport::Wifi;
    }
    if (ifType == kIfEthernet || ifType == kIfFastEther || ifType == kIfFastEtherFx || ifType == kIfGigabitEther ||
        IsLinkLocalIPv4(localIpHostOrder)) {
        return LocalInterfaceTransport::Wired;
    }
    return LocalInterfaceTransport::Unknown;
}

// 查询本机 IPv4（主机字节序）所在的 UP 适配器介质；Windows 走 GetAdaptersAddresses，其他平台仅按 Link-Local 推断
LocalInterfaceTransport ProbeLocalInterfaceTransport(uint32_t localIpHostOrder);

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
