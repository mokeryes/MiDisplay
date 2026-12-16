#include "LanScanner.h"

#include <algorithm>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void Expect(bool condition, std::string const& message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

template <typename T>
void ExpectEqual(T const& actual, T const& expected, std::string const& message = {}) {
    if (!(actual == expected)) {
        std::ostringstream oss;
        if (!message.empty()) {
            oss << message << ": ";
        }
        oss << "expected " << expected << ", got " << actual;
        throw std::runtime_error(oss.str());
    }
}

bool Contains(std::vector<std::string> const& list, std::string const& value) {
    return std::find(list.begin(), list.end(), value) != list.end();
}

} // namespace

int main() {
    int total = 0;
    int failed = 0;

    auto check = [&](std::string const& name, auto&& body) {
        ++total;
        try {
            body();
            std::cout << "  ✓ " << name << "\n";
        } catch (std::exception const& ex) {
            ++failed;
            std::cerr << "  ✗ " << name << ": " << ex.what() << "\n";
        }
    };

    std::cout << "LanScanner:\n";

    check("ParseIPv4 & FormatIPv4：合法地址解析、裁剪空白与格式化还原", [] {
        auto ip1 = LanScanner::ParseIPv4("192.168.3.160");
        Expect(ip1.has_value(), "192.168.3.160 应解析成功");
        ExpectEqual(*ip1, 0xC0A803A0u);
        ExpectEqual(LanScanner::FormatIPv4(*ip1), std::string("192.168.3.160"));

        auto ipTrimmed = LanScanner::ParseIPv4("  10.0.0.1\r\n");
        Expect(ipTrimmed.has_value(), "带首尾空白的 IPv4 应解析成功");
        ExpectEqual(LanScanner::FormatIPv4(*ipTrimmed), std::string("10.0.0.1"));

        auto ipZero = LanScanner::ParseIPv4("0.0.0.0");
        Expect(ipZero.has_value() && *ipZero == 0u, "0.0.0.0 应解析为 0");

        auto ipMax = LanScanner::ParseIPv4("255.255.255.255");
        Expect(ipMax.has_value() && *ipMax == 0xFFFFFFFFu, "255.255.255.255 应解析为 0xFFFFFFFF");

        std::vector<std::string> invalidInputs = {
            "", "   ", "192.168.1", "192.168.1.2.3", "192.168.1.",
            ".192.168.1.1", "192.168..1", "192.168.1.256", "192.168.01.5",
            "192.168.00.5", "192.168.1.5:5555", "192.168.1.-1", "192.168.1.+1",
            "192.168.1.a", "192. 168.1.1"
        };
        for (auto const& raw : invalidInputs) {
            Expect(!LanScanner::ParseIPv4(raw).has_value(), "应拒绝非法 IPv4: " + raw);
        }
    });

    check("IsPrivateIPv4 & IsValidNetmask：RFC 1918 私有网段与连续前缀掩码校验", [] {
        Expect(LanScanner::IsPrivateIPv4(*LanScanner::ParseIPv4("10.0.0.1")), "10/8 应为私有");
        Expect(LanScanner::IsPrivateIPv4(*LanScanner::ParseIPv4("10.255.255.254")), "10/8 上界应为私有");
        Expect(LanScanner::IsPrivateIPv4(*LanScanner::ParseIPv4("172.16.0.1")), "172.16/12 下界应为私有");
        Expect(LanScanner::IsPrivateIPv4(*LanScanner::ParseIPv4("172.31.255.254")), "172.16/12 上界应为私有");
        Expect(LanScanner::IsPrivateIPv4(*LanScanner::ParseIPv4("192.168.0.1")), "192.168/16 应为私有");

        Expect(!LanScanner::IsPrivateIPv4(*LanScanner::ParseIPv4("127.0.0.1")), "回环非私有");
        Expect(!LanScanner::IsPrivateIPv4(*LanScanner::ParseIPv4("169.254.12.34")), "链路本地非私有");
        Expect(!LanScanner::IsPrivateIPv4(*LanScanner::ParseIPv4("172.15.255.255")), "172.15 非私有");
        Expect(!LanScanner::IsPrivateIPv4(*LanScanner::ParseIPv4("172.32.0.1")), "172.32 非私有");
        Expect(!LanScanner::IsPrivateIPv4(*LanScanner::ParseIPv4("100.64.0.1")), "CGNAT 非私有");
        Expect(!LanScanner::IsPrivateIPv4(*LanScanner::ParseIPv4("8.8.8.8")), "公网非私有");

        Expect(LanScanner::IsValidNetmask(*LanScanner::ParseIPv4("255.255.255.0")), "/24 合法");
        Expect(LanScanner::IsValidNetmask(*LanScanner::ParseIPv4("255.255.0.0")), "/16 合法");
        Expect(LanScanner::IsValidNetmask(*LanScanner::ParseIPv4("255.0.0.0")), "/8 合法");
        Expect(LanScanner::IsValidNetmask(*LanScanner::ParseIPv4("255.255.255.248")), "/29 合法");
        Expect(LanScanner::IsValidNetmask(*LanScanner::ParseIPv4("255.255.255.255")), "/32 合法连续掩码");
        Expect(!LanScanner::IsValidNetmask(0u), "0.0.0.0 非法");
        Expect(!LanScanner::IsValidNetmask(*LanScanner::ParseIPv4("255.0.255.0")), "非连续掩码非法");
        Expect(!LanScanner::IsValidNetmask(*LanScanner::ParseIPv4("255.255.255.3")), "低位为1的非连续掩码非法");
    });

    check("CandidateHosts：标准 /24 私有 IPv4 网段生成 253 个升序主机并排除本机 IP", [] {
        auto c192 = LanScanner::CandidateHosts("192.168.3.160", "255.255.255.0");
        ExpectEqual(c192.size(), static_cast<size_t>(253));
        ExpectEqual(c192.front(), std::string("192.168.3.1"));
        ExpectEqual(c192.back(), std::string("192.168.3.254"));
        Expect(!Contains(c192, "192.168.3.160"), "应排除本机自身 IP");
        Expect(!Contains(c192, "192.168.3.0"), "应排除网络地址");
        Expect(!Contains(c192, "192.168.3.255"), "应排除广播地址");

        auto c10 = LanScanner::CandidateHosts("10.0.8.1", "255.255.255.0");
        ExpectEqual(c10.size(), static_cast<size_t>(253));
        ExpectEqual(c10.front(), std::string("10.0.8.2"));
        ExpectEqual(c10.back(), std::string("10.0.8.254"));

        auto c172Start = LanScanner::CandidateHosts("172.16.0.254", "255.255.255.0");
        ExpectEqual(c172Start.size(), static_cast<size_t>(253));
        ExpectEqual(c172Start.front(), std::string("172.16.0.1"));
        ExpectEqual(c172Start.back(), std::string("172.16.0.253"));

        auto c172End = LanScanner::CandidateHosts("172.31.255.99", "255.255.255.0");
        ExpectEqual(c172End.size(), static_cast<size_t>(253));
        Expect(!Contains(c172End, "172.31.255.99"), "应排除 172.31 段本机 IP");
    });

    check("CandidateHosts：宽掩码 /16 与 /8 收敛到 /24，窄掩码 /25 与 /29 按实际子网计算", [] {
        auto slash16 = LanScanner::CandidateHosts("10.20.30.40", "255.255.0.0");
        ExpectEqual(slash16.size(), static_cast<size_t>(253));
        ExpectEqual(slash16.front(), std::string("10.20.30.1"));
        ExpectEqual(slash16.back(), std::string("10.20.30.254"));
        Expect(!Contains(slash16, "10.20.30.40"), "宽掩码截断后仍排除本机 IP");

        auto slash8 = LanScanner::CandidateHosts("10.1.2.3", "255.0.0.0");
        ExpectEqual(slash8.size(), static_cast<size_t>(253));
        ExpectEqual(slash8.front(), std::string("10.1.2.1"));
        ExpectEqual(slash8.back(), std::string("10.1.2.254"));

        auto slash25 = LanScanner::CandidateHosts("192.168.1.200", "255.255.255.128");
        ExpectEqual(slash25.size(), static_cast<size_t>(125));
        ExpectEqual(slash25.front(), std::string("192.168.1.129"));
        ExpectEqual(slash25.back(), std::string("192.168.1.254"));
        Expect(!Contains(slash25, "192.168.1.200"), "应排除本机 IP");

        // /29 = 255.255.255.248 -> 192.168.5.8..15, 可用主机 .9..14 (6个), 排除自身 .10 -> 5个
        auto slash29 = LanScanner::CandidateHosts("192.168.5.10", "255.255.255.248");
        ExpectEqual(slash29.size(), static_cast<size_t>(5));
        ExpectEqual(slash29.front(), std::string("192.168.5.9"));
        ExpectEqual(slash29.back(), std::string("192.168.5.14"));
        Expect(!Contains(slash29, "192.168.5.10"), "应排除 /29 本机 IP");
        Expect(!Contains(slash29, "192.168.5.8"), "应排除 /29 网络地址");
        Expect(!Contains(slash29, "192.168.5.15"), "应排除 /29 广播地址");

        Expect(LanScanner::CandidateHosts("192.168.1.10", "255.255.255.254").empty(), "/31 无邻居主机");
        Expect(LanScanner::CandidateHosts("192.168.1.10", "255.255.255.255").empty(), "/32 无邻居主机");
    });

    check("CandidateHosts：严格过滤回环、链路本地、公网、172 越界与非法格式/掩码", [] {
        std::vector<std::pair<std::string, std::string>> rejected = {
            {"127.0.0.1", "255.0.0.0"},
            {"169.254.12.34", "255.255.0.0"},
            {"172.15.255.10", "255.255.255.0"},
            {"172.32.0.10", "255.255.255.0"},
            {"100.64.0.8", "255.255.255.0"},
            {"8.8.8.8", "255.255.255.0"},
            {"192.169.1.5", "255.255.255.0"},
            {"0.0.0.0", "255.255.255.0"},
            {"", "255.255.255.0"},
            {"192.168.1", "255.255.255.0"},
            {"192.168.1.256", "255.255.255.0"},
            {"192.168.01.5", "255.255.255.0"},
            {"192.168.1.5:5555", "255.255.255.0"},
            {"192.168.1.5", "0.0.0.0"},
            {"192.168.1.5", "255.0.255.0"},
            {"192.168.1.5", "255.255.255.3"},
            {"192.168.1.5", "invalid"},
        };
        for (auto const& [ip, mask] : rejected) {
            Expect(
                LanScanner::CandidateHosts(ip, mask).empty(),
                "应拒绝 (" + ip + ", " + mask + ")");
        }
    });

    check("CollectScanTargets：彻底剔除 sing-box/WSL/Docker 虚拟网段，存在物理网关网卡时不外溢次级网段", [] {
        std::vector<LanScanner::InterfaceAddress> interfaces = {
            {"singbox_tun", "172.19.0.1", "255.255.255.252", false},             // sing-box TUN 必须彻底剔除
            {"vEthernet (WSL)", "172.24.0.1", "255.255.255.248", false},         // WSL 虚拟交换机必须彻底剔除
            {"vEthernet (Docker)", "172.25.0.1", "255.255.255.248", false},      // Docker 虚拟网卡必须彻底剔除
            {"Ethernet 3", "172.18.0.1", "255.255.255.248", false},              // 无网关次级网卡，在有 preferred 网卡时不外溢扫描
            {"Wi-Fi", "192.168.10.20", "255.255.255.248", true},                 // 物理 1: 192.168.10.17..22
            {"Ethernet", "192.168.10.21", "255.255.255.248", true},              // 同 /24 重复子网，应去重且排除 .21
            {"Ethernet 2", "10.0.5.10", "255.255.255.248", true},                // 物理 2: 10.0.5.9..14
            {"Public", "8.8.8.8", "255.255.255.0", true},                        // 公网应忽略
        };

        auto targets = LanScanner::CollectScanTargets(interfaces, 3);
        // 仅扫描物理 1 (4个) + 物理 2 (5个) = 9 个，绝不扫出任何 172.x 虚拟/次级网段
        ExpectEqual(targets.size(), static_cast<size_t>(9));
        ExpectEqual(targets[0], std::string("192.168.10.17"), "物理网卡子网应排在最前");
        Expect(!Contains(targets, "192.168.10.20"), "应排除 Wi-Fi 本机 IP");
        Expect(!Contains(targets, "192.168.10.21"), "应排除同网段另一网卡本机 IP");
        Expect(Contains(targets, "10.0.5.9"), "应包含第二张物理网卡子网");
        Expect(!Contains(targets, "172.19.0.2"), "绝不扫描 sing-box TUN 网段");
        Expect(!Contains(targets, "172.24.0.2"), "绝不扫描 WSL 虚拟网段");
        Expect(!Contains(targets, "172.18.0.2"), "存在有网关物理局域网时不扫描无网关次级网口");

        // 若主机仅有无网关直连物理网口（全部 preferredPhysical == false），仍可正常兜底扫描（虚拟网卡依然排除）
        std::vector<LanScanner::InterfaceAddress> directOnly = {
            {"Wintun Userspace Tunnel", "172.19.0.1", "255.255.255.0", false},
            {"Ethernet Direct", "192.168.50.1", "255.255.255.248", false},
        };
        auto directTargets = LanScanner::CollectScanTargets(directOnly, 3);
        ExpectEqual(directTargets.size(), static_cast<size_t>(5));
        ExpectEqual(directTargets.front(), std::string("192.168.50.2"));

        // 显式测试 maxSubnets = 1 与 0
        auto oneSubnet = LanScanner::CollectScanTargets(interfaces, 1);
        ExpectEqual(oneSubnet.size(), static_cast<size_t>(4));
    });

    check("CollectScanTargets：有网关 Wi-Fi 与无网关物理有线直连网口（10.10.10.2/24）同时被纳入扫描", [] {
        // ActivePeerInterfaces 已将物理有线网口标记为 preferredPhysical=true（无需网关）
        std::vector<LanScanner::InterfaceAddress> interfaces = {
            {"Wi-Fi", "192.168.1.20", "255.255.255.0", true, false, false},
            {"Ethernet", "10.10.10.2", "255.255.255.0", true, true, false},
            {"vEthernet (WSL)", "172.24.0.1", "255.255.255.0", true, true, false},
        };
        auto filtered = LanScanner::FilterPeerInterfaces(interfaces);
        ExpectEqual(filtered.size(), static_cast<size_t>(2), "虚拟网卡应被过滤");
        auto targets = LanScanner::CollectScanTargets(filtered, 3);
        Expect(Contains(targets, "192.168.1.1"), "应覆盖 Wi-Fi 网段");
        Expect(Contains(targets, "10.10.10.1"), "应覆盖有线直连网段 10.10.10.x");
        Expect(Contains(targets, "10.10.10.254"), "应覆盖有线直连网段末尾");
        Expect(!Contains(targets, "10.10.10.2"), "应排除本机有线 IP");
        Expect(!Contains(targets, "172.24.0.2"), "绝不扫描虚拟网段");
    });

    check("ClassifyLocalInterfaceTransport：按 IfType 与 Link-Local 推断介质", [] {
        using T = LanScanner::LocalInterfaceTransport;
        auto ip = [](char const* s) { return *LanScanner::ParseIPv4(s); };
        ExpectEqual(static_cast<int>(LanScanner::ClassifyLocalInterfaceTransport(71, ip("192.168.1.5"))), static_cast<int>(T::Wifi));
        ExpectEqual(static_cast<int>(LanScanner::ClassifyLocalInterfaceTransport(6, ip("10.10.10.2"))), static_cast<int>(T::Wired));
        ExpectEqual(static_cast<int>(LanScanner::ClassifyLocalInterfaceTransport(62, ip("10.10.10.2"))), static_cast<int>(T::Wired));
        ExpectEqual(static_cast<int>(LanScanner::ClassifyLocalInterfaceTransport(69, ip("10.10.10.2"))), static_cast<int>(T::Wired));
        ExpectEqual(static_cast<int>(LanScanner::ClassifyLocalInterfaceTransport(117, ip("10.10.10.2"))), static_cast<int>(T::Wired));
        ExpectEqual(static_cast<int>(LanScanner::ClassifyLocalInterfaceTransport(131, ip("10.0.0.2"))), static_cast<int>(T::Unknown));
        ExpectEqual(static_cast<int>(LanScanner::ClassifyLocalInterfaceTransport(131, ip("169.254.10.2"))), static_cast<int>(T::Wired));
    });

    check("IsVirtualOrTunnelAdapterName：精准识别 sing-box/Wintun/Clash/WSL 且不误伤真实网卡", [] {
        std::vector<std::string> virtualAdapters = {
            "singbox_tun",
            "sing-box Tunnel",
            "Wintun Userspace Tunnel",
            "Clash Meta Tun",
            "Mihomo Tun Adapter",
            "tun0",
            "utun4",
            "TAP-Windows Adapter V9",
            "WireGuard Tunnel",
            "Tailscale",
            "ZeroTier One",
            "vEthernet (WSL (Hyper-V firewall))",
            "Hyper-V Virtual Ethernet Adapter",
            "VMware Network Adapter VMnet8",
            "VirtualBox Host-Only Ethernet Adapter",
            "Bluetooth Device (Personal Area Network)",
            "Microsoft Wi-Fi Direct Virtual Adapter #2",
        };
        for (auto const& name : virtualAdapters) {
            Expect(LanScanner::IsVirtualOrTunnelAdapterName(name), "应识别为虚拟/代理网卡: " + name);
        }

        std::vector<std::string> physicalAdapters = {
            "Wi-Fi",
            "Ethernet",
            "以太网",
            "WLAN",
            "Intel(R) Wi-Fi 6E AX211 160MHz",
            "Realtek PCIe 2.5GbE Family Controller",
            "MediaTek Wi-Fi 7 MT7925 Wireless LAN Card",
            "Fortune Gigabit Controller", // 含 tun 子串但非词边界，不应误判
        };
        for (auto const& name : physicalAdapters) {
            Expect(!LanScanner::IsVirtualOrTunnelAdapterName(name), "不应误判真实物理网卡: " + name);
        }
    });

    check("ADB Wire-Protocol CNXN 握手帧构造与响应头真伪校验（拦截 sing-box mixed 伪造连接）", [] {
        auto pkt = LanScanner::BuildAdbCnxnPacket();
        ExpectEqual(pkt.size(), LanScanner::kAdbCnxnProbeSize);
        // CNXN 本身也应是合法 ADB 帧头
        Expect(LanScanner::IsValidAdbPacketHeader(pkt.data(), pkt.size()), "CNXN 请求包头应合法");
        ExpectEqual(LanScanner::Detail::ReadLe32(pkt.data() + 0), LanScanner::kAdbCmdCnxn);
        ExpectEqual(LanScanner::Detail::ReadLe32(pkt.data() + 12), 7u, "host::\\0 长度应为 7");
        ExpectEqual(LanScanner::Detail::ReadLe32(pkt.data() + 16), 562u, "host::\\0 字节累加校验和应为 562");
        ExpectEqual(LanScanner::Detail::ReadLe32(pkt.data() + 20), LanScanner::kAdbCmdCnxn ^ 0xFFFFFFFFu);

        // 模拟真实显示器 adbd 未授权时回复的 24B AUTH (ADB_AUTH_TOKEN=1, len=20)
        std::vector<uint8_t> authReply(24, 0);
        LanScanner::Detail::WriteLe32(authReply.data() + 0, LanScanner::kAdbCmdAuth);
        LanScanner::Detail::WriteLe32(authReply.data() + 4, 1u);
        LanScanner::Detail::WriteLe32(authReply.data() + 12, 20u);
        LanScanner::Detail::WriteLe32(authReply.data() + 20, LanScanner::kAdbCmdAuth ^ 0xFFFFFFFFu);
        Expect(LanScanner::IsValidAdbPacketHeader(authReply.data(), authReply.size()), "adbd AUTH 回复应通过校验");

        // 模拟 STLS 回复
        std::vector<uint8_t> stlsReply(24, 0);
        LanScanner::Detail::WriteLe32(stlsReply.data() + 0, LanScanner::kAdbCmdStls);
        LanScanner::Detail::WriteLe32(stlsReply.data() + 20, LanScanner::kAdbCmdStls ^ 0xFFFFFFFFu);
        Expect(LanScanner::IsValidAdbPacketHeader(stlsReply.data(), stlsReply.size()), "adbd STLS 回复应通过校验");

        // 模拟非 ADB 响应：空包、半包、HTTP 400、magic 不匹配、超大 payload 长度
        Expect(!LanScanner::IsValidAdbPacketHeader(nullptr, 0), "空指针应拒绝");
        Expect(!LanScanner::IsValidAdbPacketHeader(authReply.data(), 23), "不足 24B 应拒绝");
        std::string httpResp = "HTTP/1.1 400 Bad Request\r\n";
        Expect(!LanScanner::IsValidAdbPacketHeader(
            reinterpret_cast<uint8_t const*>(httpResp.data()), httpResp.size()), "HTTP 响应应拒绝");

        auto badMagic = authReply;
        badMagic[20] ^= 0x01;
        Expect(!LanScanner::IsValidAdbPacketHeader(badMagic.data(), badMagic.size()), "magic 损坏应拒绝");

        std::vector<uint8_t> fakeCmd(24, 0);
        LanScanner::Detail::WriteLe32(fakeCmd.data() + 0, 0x12345678u);
        LanScanner::Detail::WriteLe32(fakeCmd.data() + 20, 0x12345678u ^ 0xFFFFFFFFu);
        Expect(!LanScanner::IsValidAdbPacketHeader(fakeCmd.data(), fakeCmd.size()), "未知命令字应拒绝");
    });

    check("IPv6 地址工具：StripIPv4MappedPrefix / SplitScopedIP / IsIPv6LinkLocal / IsLinkLocalAddress", [] {
        ExpectEqual(LanScanner::StripIPv4MappedPrefix("::ffff:192.168.3.64"), std::string("192.168.3.64"));
        ExpectEqual(LanScanner::StripIPv4MappedPrefix("::FFFF:10.10.10.1"), std::string("10.10.10.1"));
        ExpectEqual(LanScanner::StripIPv4MappedPrefix("::ffff:c0a8:0340"), std::string("192.168.3.64"));
        ExpectEqual(LanScanner::StripIPv4MappedPrefix("192.168.3.64"), std::string("192.168.3.64"));
        ExpectEqual(LanScanner::StripIPv4MappedPrefix("fe80::1"), std::string("fe80::1"));

        auto scoped = LanScanner::SplitScopedIP("fe80::cd7:3884:9aec:e673%12");
        ExpectEqual(scoped.address, std::string("fe80::cd7:3884:9aec:e673"));
        ExpectEqual(scoped.scope, std::string("12"));
        auto plain = LanScanner::SplitScopedIP("169.254.1.2");
        ExpectEqual(plain.address, std::string("169.254.1.2"));
        Expect(plain.scope.empty(), "无 scope 时应为空");

        Expect(LanScanner::IsIPv6LinkLocal("fe80::1"), "fe80::1");
        Expect(LanScanner::IsIPv6LinkLocal("FE80::ABCD%en7"), "大小写不敏感且允许 scope");
        Expect(LanScanner::IsIPv6LinkLocal("febf::1"), "febf::/16 仍属 fe80::/10");
        Expect(!LanScanner::IsIPv6LinkLocal("fec0::1"), "fec0::/10 不是 link-local");
        Expect(!LanScanner::IsIPv6LinkLocal("2408:8207::1"), "全局单播");
        Expect(!LanScanner::IsIPv6LinkLocal("fe80"), "非法字面量");
        Expect(!LanScanner::IsIPv6LinkLocal("::1"), "环回");

        Expect(LanScanner::IsLinkLocalAddress("169.254.1.2"), "IPv4 APIPA");
        Expect(LanScanner::IsLinkLocalAddress("fe80::cd7:3884:9aec:e673%5"), "IPv6 LL");
        Expect(LanScanner::IsLinkLocalAddress("::ffff:169.254.7.7"), "映射 APIPA");
        Expect(!LanScanner::IsLinkLocalAddress("192.168.3.53"), "私有地址非 LL");
        Expect(!LanScanner::IsLinkLocalAddress("10.10.10.1"), "静态直连地址非 LL");
        Expect(!LanScanner::IsLinkLocalAddress(""), "空串");
    });

    check("IsValidHostAddress / FormatCompactDisplayAddress：手动 IP 校验与紧凑展示", [] {
        Expect(LanScanner::IsValidHostAddress("192.168.3.53"), "IPv4");
        Expect(LanScanner::IsValidHostAddress("169.254.1.2"), "APIPA");
        Expect(LanScanner::IsValidHostAddress("fe80::cd7:3884:9aec:e673"), "IPv6 LL");
        Expect(LanScanner::IsValidHostAddress("fe80::1%12"), "IPv6 + scope");
        Expect(LanScanner::IsValidHostAddress("::1"), "::1");
        Expect(LanScanner::IsValidHostAddress("2001:db8:0:0:0:0:0:1"), "完整 8 组");
        Expect(LanScanner::IsValidHostAddress("::ffff:1.2.3.4"), "内嵌 IPv4");
        Expect(!LanScanner::IsValidHostAddress(""), "空串");
        Expect(!LanScanner::IsValidHostAddress("192.168.3"), "不足 4 段");
        Expect(!LanScanner::IsValidHostAddress("192.168.3.256"), "越界");
        Expect(!LanScanner::IsValidHostAddress("192.168.3.5%1"), "IPv4 不允许 scope");
        Expect(!LanScanner::IsValidHostAddress("fe80::1::2"), "双压缩");
        Expect(!LanScanner::IsValidHostAddress("fe80:::1"), "三冒号");
        Expect(!LanScanner::IsValidHostAddress("1:2:3:4:5:6:7:8:9"), "9 组");
        Expect(!LanScanner::IsValidHostAddress("1:2:3:4:5:6:7"), "7 组且无压缩");
        Expect(!LanScanner::IsValidHostAddress("g::1"), "非十六进制");
        Expect(!LanScanner::IsValidHostAddress("fe80::1%"), "空 scope");
        Expect(!LanScanner::IsValidHostAddress(" 192.168.3.53"), "含空白");
        Expect(!LanScanner::IsValidHostAddress("example.com"), "域名不属于字面量地址");

        ExpectEqual(LanScanner::FormatCompactDisplayAddress("::ffff:192.168.3.64"), std::string("192.168.3.64"));
        ExpectEqual(LanScanner::FormatCompactDisplayAddress("169.254.1.2"), std::string("169.254.1.2"));
        ExpectEqual(LanScanner::FormatCompactDisplayAddress("fe80::1%12"), std::string("fe80::1"));
        ExpectEqual(
            LanScanner::FormatCompactDisplayAddress("fe80::cd7:3884:9aec:e673%12"),
            std::string("fe80::...e673"));
    });

    check("物理端点排序：有线 fe80:: 优先于有线 IPv4 优先于 Wi-Fi，稳定排序", [] {
        using EP = LanScanner::ActivePhysicalEndpoint;
        std::vector<EP> eps = {
            EP{ "192.168.3.53", "ipv4", false, false, 9, 0, "Wi-Fi" },
            EP{ "fe80::aaaa", "ipv6", false, true, 9, 9, "Wi-Fi" },
            EP{ "169.254.1.2", "ipv4", true, true, 7, 0, "Ethernet" },
            EP{ "10.10.10.2", "ipv4", true, false, 7, 0, "Ethernet" },
            EP{ "fe80::bbbb", "ipv6", true, true, 0, 7, "Ethernet" },
        };
        LanScanner::SortPhysicalEndpoints(eps);
        ExpectEqual(eps[0].ip, std::string("fe80::bbbb"));
        ExpectEqual(eps[1].ip, std::string("169.254.1.2"));
        ExpectEqual(eps[2].ip, std::string("10.10.10.2"));
        ExpectEqual(eps[3].ip, std::string("fe80::aaaa"));
        ExpectEqual(eps[4].ip, std::string("192.168.3.53"));
    });

    if (failed == 0) {
        std::cout << "✅ 全部 " << total << " 项 LanScanner 单元测试通过\n";
        return 0;
    }
    std::cerr << "❌ " << failed << "/" << total << " 项 LanScanner 测试失败\n";
    return 1;
}
