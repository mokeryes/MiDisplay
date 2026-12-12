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

    check("CollectScanTargets：preferredPhysical 优先、同网段去重、排除所有本机 IP 与最多 3 子网限制", [] {
        std::vector<LanScanner::InterfaceAddress> interfaces = {
            {"vEthernet (WSL)", "172.24.0.1", "255.255.255.248", false},        // 非物理，排在物理之后
            {"vEthernet (Docker)", "172.25.0.1", "255.255.255.248", false},     // 超出 3 子网应被截断
            {"Wi-Fi", "192.168.10.20", "255.255.255.248", true},                // 物理 1: 192.168.10.17..22
            {"Ethernet", "192.168.10.21", "255.255.255.248", true},             // 同 /24 重复子网，应去重且其 IP .21 也应被排除
            {"Ethernet 2", "10.0.5.10", "255.255.255.248", true},               // 物理 2: 10.0.5.9..14
            {"Public", "8.8.8.8", "255.255.255.0", true},                       // 公网应忽略
        };

        auto targets = LanScanner::CollectScanTargets(interfaces, 3);
        // 子网 1 (Wi-Fi 192.168.10.16/29): .17, .18, .19, .22 (排除 .20 和 .21) -> 4 个
        // 子网 2 (Ethernet 2 10.0.5.8/29): .9, .11, .12, .13, .14 (排除 .10) -> 5 个
        // 子网 3 (WSL 172.24.0.0/29): .2, .3, .4, .5, .6 (排除 .1) -> 5 个
        // 子网 4 (Docker 172.25.0.0/29): 被 maxSubnets = 3 截断
        ExpectEqual(targets.size(), static_cast<size_t>(14));
        ExpectEqual(targets[0], std::string("192.168.10.17"), "物理网卡子网应排在最前");
        Expect(!Contains(targets, "192.168.10.20"), "应排除 Wi-Fi 本机 IP");
        Expect(!Contains(targets, "192.168.10.21"), "应排除同网段另一网卡本机 IP");
        Expect(Contains(targets, "10.0.5.9"), "应包含第二张物理网卡子网");
        Expect(Contains(targets, "172.24.0.2"), "第 3 个子网名额应包含首个非物理网卡");
        Expect(!Contains(targets, "172.25.0.2"), "超出 3 个子网限制的网段不应纳入");

        // 显式测试 maxSubnets = 1 与 0
        auto oneSubnet = LanScanner::CollectScanTargets(interfaces, 1);
        ExpectEqual(oneSubnet.size(), static_cast<size_t>(4));
        Expect(LanScanner::CollectScanTargets(interfaces, 0).empty(), "maxSubnets=0 应返回空");
    });

    if (failed == 0) {
        std::cout << "✅ 全部 " << total << " 项 LanScanner 单元测试通过\n";
        return 0;
    }
    std::cerr << "❌ " << failed << "/" << total << " 项 LanScanner 测试失败\n";
    return 1;
}
