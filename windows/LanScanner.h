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
    uint32_t ifIndex{ 0 }; // IPv4 IfIndex（用于 IP_UNICAST_IF 绑定物理出口；便携测试可忽略）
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

// ───────────────────────── IPv4 / IPv6 地址工具（纯 C++20 便携，零 Win32 依赖）─────────────────────────

struct ScopedIP {
    std::string address; // 不含 "%scope" 的裸地址
    std::string scope;   // "%" 之后的 scope（可空）

    bool operator==(ScopedIP const&) const = default;
};

namespace Detail {

inline bool IsAsciiSpace(char ch) noexcept {
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '\f' || ch == '\v';
}

inline int HexValue(char ch) noexcept {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

// 严格解析不含 scope 的 IPv6 字面量为 8 个 16 位组（支持 "::" 压缩与末尾内嵌 IPv4）
inline bool ParseIPv6Groups(std::string_view text, uint16_t (&out)[8]) noexcept {
    for (auto& g : out) g = 0;
    if (text.size() < 2 || text.size() > 45) return false;

    uint16_t head[8] = {};
    uint16_t tail[8] = {};
    size_t headCount = 0;
    size_t tailCount = 0;
    bool seenCompress = false;
    size_t pos = 0;

    if (text[0] == ':') {
        if (text.size() < 2 || text[1] != ':') return false;
        seenCompress = true;
        pos = 2;
    }

    while (pos < text.size()) {
        size_t end = text.find(':', pos);
        std::string_view part = text.substr(pos, end == std::string_view::npos ? std::string_view::npos : end - pos);
        bool isLastPart = (end == std::string_view::npos);

        if (part.empty()) {
            // 出现 "::"（或位于末尾的单冒号，后者非法）
            if (seenCompress || isLastPart) return false;
            seenCompress = true;
            pos = end + 1;
            continue;
        }

        auto emit = [&](uint16_t value) -> bool {
            size_t& count = seenCompress ? tailCount : headCount;
            uint16_t* dst = seenCompress ? tail : head;
            if (count >= 8) return false;
            dst[count++] = value;
            return true;
        };

        if (part.find('.') != std::string_view::npos) {
            // 内嵌 IPv4 仅允许出现在末尾
            if (!isLastPart) return false;
            auto v4 = ParseIPv4(part);
            if (!v4) return false;
            if (!emit(static_cast<uint16_t>(*v4 >> 16)) || !emit(static_cast<uint16_t>(*v4 & 0xFFFFu))) return false;
            pos = text.size();
            break;
        }

        if (part.size() > 4) return false;
        uint32_t value = 0;
        for (char ch : part) {
            int hv = HexValue(ch);
            if (hv < 0) return false;
            value = value * 16u + static_cast<uint32_t>(hv);
        }
        if (!emit(static_cast<uint16_t>(value))) return false;
        if (isLastPart) {
            pos = text.size();
        } else {
            pos = end + 1;
            if (pos == text.size()) return false; // 以单冒号结尾
        }
    }

    size_t total = headCount + tailCount;
    if (seenCompress) {
        if (total > 7) return false; // "::" 至少代表一个 0 组
    } else if (total != 8) {
        return false;
    }
    for (size_t i = 0; i < headCount; ++i) out[i] = head[i];
    for (size_t i = 0; i < tailCount; ++i) out[8 - tailCount + i] = tail[i];
    return true;
}

} // namespace Detail

// 拆分 "addr%scope"：scope 缺失时为空串
inline ScopedIP SplitScopedIP(std::string_view raw) {
    size_t begin = 0;
    size_t end = raw.size();
    while (begin < end && Detail::IsAsciiSpace(raw[begin])) ++begin;
    while (end > begin && Detail::IsAsciiSpace(raw[end - 1])) --end;
    raw = raw.substr(begin, end - begin);

    ScopedIP out;
    size_t pct = raw.find('%');
    if (pct == std::string_view::npos) {
        out.address = std::string(raw);
    } else {
        out.address = std::string(raw.substr(0, pct));
        out.scope = std::string(raw.substr(pct + 1));
    }
    return out;
}

// "::ffff:192.168.3.64" / "::ffff:c0a8:0340" -> "192.168.3.64"；其它输入（含 scope）原样返回
inline std::string StripIPv4MappedPrefix(std::string_view raw) {
    ScopedIP split = SplitScopedIP(raw);
    uint16_t g[8] = {};
    if (split.address.find(':') != std::string::npos && Detail::ParseIPv6Groups(split.address, g)) {
        if (g[0] == 0 && g[1] == 0 && g[2] == 0 && g[3] == 0 && g[4] == 0 && g[5] == 0xFFFFu) {
            uint32_t v4 = (static_cast<uint32_t>(g[6]) << 16) | g[7];
            return FormatIPv4(v4);
        }
    }
    return std::string(raw);
}

// 合法 IPv6 字面量（可带 "%scope"）
inline bool IsValidIPv6Address(std::string_view raw) noexcept {
    size_t pct = raw.find('%');
    std::string_view addr = (pct == std::string_view::npos) ? raw : raw.substr(0, pct);
    if (pct != std::string_view::npos) {
        std::string_view scope = raw.substr(pct + 1);
        if (scope.empty() || scope.size() > 64) return false;
        for (char ch : scope) {
            if (!(Detail::IsAsciiAlnum(ch) || ch == '_' || ch == '-' || ch == '.' || ch == '{' || ch == '}')) return false;
        }
    }
    uint16_t g[8];
    return Detail::ParseIPv6Groups(addr, g);
}

// 精确识别 fe80::/10（大小写不敏感，允许含 "%scope"）
inline bool IsIPv6LinkLocal(std::string_view raw) noexcept {
    if (!IsValidIPv6Address(raw)) return false;
    size_t pct = raw.find('%');
    std::string_view addr = (pct == std::string_view::npos) ? raw : raw.substr(0, pct);
    uint16_t g[8];
    if (!Detail::ParseIPv6Groups(addr, g)) return false;
    return (g[0] & 0xFFC0u) == 0xFE80u;
}

// 同时识别 IPv4 169.254.0.0/16 与 IPv6 fe80::/10（自动剥离 "::ffff:" 映射前缀与 "%scope"）
inline bool IsLinkLocalAddress(std::string_view raw) {
    std::string unmapped = StripIPv4MappedPrefix(raw);
    ScopedIP split = SplitScopedIP(unmapped);
    if (split.address.find(':') != std::string::npos) {
        return IsIPv6LinkLocal(unmapped);
    }
    auto v4 = ParseIPv4(split.address);
    if (!v4) return false;
    return (*v4 & 0xFFFF0000u) == 0xA9FE0000u;
}

// 合法 IPv4 或 IPv6（IPv6 可带 "%scope"；首尾空白视为非法，调用方应先 Trim）
inline bool IsValidHostAddress(std::string_view raw) noexcept {
    if (raw.empty()) return false;
    for (char ch : raw) {
        if (Detail::IsAsciiSpace(ch)) return false;
    }
    if (raw.find(':') != std::string_view::npos) {
        return IsValidIPv6Address(raw);
    }
    return ParseIPv4(raw).has_value();
}

// UI 紧凑展示：剥离 "::ffff:" 与 "%scope"；IPv4 原样；长 IPv6 缩略为 "fe80::...e673"
inline std::string FormatCompactDisplayAddress(std::string_view raw) {
    std::string unmapped = StripIPv4MappedPrefix(raw);
    std::string addr = SplitScopedIP(unmapped).address;
    if (addr.find(':') == std::string::npos) {
        return addr;
    }
    constexpr size_t kMaxIPv6DisplayChars = 18;
    if (addr.size() <= kMaxIPv6DisplayChars) {
        return addr;
    }
    size_t firstColon = addr.find(':');
    size_t lastColon = addr.rfind(':');
    if (firstColon == std::string::npos || lastColon == std::string::npos || lastColon + 1 >= addr.size()) {
        return addr;
    }
    std::string head = addr.substr(0, firstColon);
    std::string tail = addr.substr(lastColon + 1);
    if (head.empty()) head = ":";
    return head + "::..." + tail;
}

// 本机活跃物理网卡端点（有线 / Wi-Fi，IPv4 单播与 IPv6 fe80:: Link-Local），用于 TopologyHello 带内交换
struct ActivePhysicalEndpoint {
    std::string ip;          // 裸 IP（无 "%scope"）
    std::string family;      // "ipv4" | "ipv6"
    bool isWired{ false };
    bool isLinkLocal{ false };
    uint32_t ipv4IfIndex{ 0 };
    uint32_t ipv6IfIndex{ 0 };
    std::string name;        // 适配器友好名（仅日志用）

    bool operator==(ActivePhysicalEndpoint const&) const = default;
};

// 排序：有线 IPv6 fe80:: > 有线 IPv6 > 有线 IPv4 Link-Local > 有线 IPv4 > 其余（Wi-Fi，IPv6 在前）；稳定排序保持输入相对顺序
inline int PhysicalEndpointRank(ActivePhysicalEndpoint const& ep) noexcept {
    bool v6 = (ep.family == "ipv6");
    if (ep.isWired) {
        if (v6 && ep.isLinkLocal) return 0;
        if (v6) return 1;
        if (ep.isLinkLocal) return 2;
        return 3;
    }
    return v6 ? 4 : 5;
}

inline void SortPhysicalEndpoints(std::vector<ActivePhysicalEndpoint>& endpoints) {
    std::stable_sort(endpoints.begin(), endpoints.end(), [](ActivePhysicalEndpoint const& a, ActivePhysicalEndpoint const& b) {
        return PhysicalEndpointRank(a) < PhysicalEndpointRank(b);
    });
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

// 按适配器 IfIndex（IPv4 IfIndex 或 IPv6 Ipv6IfIndex 均可）反查介质；用于 AF_INET6 getsockname() 的 sin6_scope_id 判定
LocalInterfaceTransport ClassifyInterfaceByIfIndex(uint32_t ifIndex);

// 枚举全部 IfOperStatusUp 的物理有线 / Wi-Fi 适配器的 IPv4 单播与 IPv6 fe80:: 地址（严格过滤虚拟 / VPN / Tunnel / Loopback），已按有线优先排序
std::vector<ActivePhysicalEndpoint> ActivePeerEndpoints();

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
