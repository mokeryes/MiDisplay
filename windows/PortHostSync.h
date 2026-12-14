#pragma once

// 跨平台纯 C++20 端口-主机操作系统租约同步编解码器与 Choice B 粘性归属引擎。
// 1:1 对齐 Android (MiDisplayBLE.apk) 与 macOS 线协议及 Settings.Global 兜底格式。
// 零 Win32 依赖，可在 macOS (clang++ -std=c++20) 与 Windows (MSVC) 上直接编译和单元测试。

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "BleProtocol.h"
#include "SystemDisplay.h"

namespace PortHostSync
{
    inline constexpr std::string_view kSettingsGlobalKey = "midisplay_port_hosts";
    inline constexpr int64_t kLeaseTtlSeconds = 45;
    inline constexpr std::string_view kEmptyValue = "none";

    struct PortHostLease
    {
        int source{ 0 };
        BleProtocol::ConnectedHostOS os{ BleProtocol::ConnectedHostOS::None };
        std::string hostId;
        int64_t uptimeSec{ 0 };

        bool operator==(PortHostLease const& other) const = default;
    };

    namespace Detail
    {
        inline std::optional<int64_t> ParseNonNegativeInt64(std::string_view text) noexcept
        {
            auto trimmed = BleProtocol::Detail::TrimAscii(text);
            if (trimmed.empty() || trimmed.size() > 18) return std::nullopt;
            int64_t acc = 0;
            for (char ch : trimmed)
            {
                if (ch < '0' || ch > '9') return std::nullopt;
                acc = acc * 10 + (ch - '0');
            }
            return acc;
        }
    } // namespace Detail

    // 解析显示器 /proc/uptime 输出（如 "12345.67 45678.90\n" -> 12345）
    inline std::optional<int64_t> ParseUptimeSeconds(std::string_view procUptimeOutput) noexcept
    {
        auto trimmed = BleProtocol::Detail::TrimAscii(procUptimeOutput);
        if (trimmed.empty()) return std::nullopt;
        size_t end = 0;
        while (end < trimmed.size() && trimmed[end] >= '0' && trimmed[end] <= '9')
        {
            ++end;
        }
        if (end == 0) return std::nullopt;
        if (end < trimmed.size() && trimmed[end] != '.' && !BleProtocol::Detail::IsAsciiSpace(trimmed[end]))
        {
            return std::nullopt;
        }
        return Detail::ParseNonNegativeInt64(trimmed.substr(0, end));
    }

    inline bool IsLeaseLive(int64_t leaseUptimeSec, int64_t nowUptimeSec) noexcept
    {
        return leaseUptimeSec >= 0
            && nowUptimeSec >= leaseUptimeSec
            && (nowUptimeSec - leaseUptimeSec) <= kLeaseTtlSeconds;
    }

    // 解析 Settings.Global `midisplay_port_hosts`："<source>:<os>:<hostId>:<uptimeSec>,..." 或 "none"。
    // 若传入 nowUptimeSec，自动按 45s TTL 过滤过期租约（严格满足 nowUptime >= ts && (nowUptime - ts) <= 45）。
    inline std::vector<PortHostLease> ParseSettingsGlobal(
        std::string_view raw,
        std::optional<int64_t> nowUptimeSec = std::nullopt)
    {
        auto trimmed = BleProtocol::Detail::TrimAscii(raw);
        if (trimmed.empty() || trimmed == kEmptyValue || trimmed == "null")
        {
            return {};
        }

        std::unordered_map<int, PortHostLease> bySource;
        size_t start = 0;
        while (start <= trimmed.size())
        {
            auto comma = trimmed.find(',', start);
            std::string_view token = (comma == std::string_view::npos)
                ? trimmed.substr(start)
                : trimmed.substr(start, comma - start);
            token = BleProtocol::Detail::TrimAscii(token);

            if (!token.empty())
            {
                auto c1 = token.find(':');
                auto c2 = (c1 == std::string_view::npos) ? std::string_view::npos : token.find(':', c1 + 1);
                auto c3 = (c2 == std::string_view::npos) ? std::string_view::npos : token.find(':', c2 + 1);
                auto c4 = (c3 == std::string_view::npos) ? std::string_view::npos : token.find(':', c3 + 1);

                if (c1 != std::string_view::npos && c2 != std::string_view::npos
                    && c3 != std::string_view::npos && c4 == std::string_view::npos)
                {
                    auto srcStr = token.substr(0, c1);
                    auto osStr = token.substr(c1 + 1, c2 - c1 - 1);
                    auto hostIdStr = token.substr(c2 + 1, c3 - c2 - 1);
                    auto tsStr = token.substr(c3 + 1);

                    auto srcOpt = BleProtocol::Detail::ParseDecimalInt(srcStr, 0, 999);
                    auto osOpt = BleProtocol::ParseHostOs(osStr);
                    auto normHostOpt = BleProtocol::NormalizeHostId(hostIdStr);
                    auto tsOpt = Detail::ParseNonNegativeInt64(tsStr);

                    if (srcOpt && BleProtocol::IsValidSourceId(*srcOpt)
                        && osOpt && *osOpt != BleProtocol::ConnectedHostOS::None
                        && normHostOpt
                        && tsOpt)
                    {
                        if (!nowUptimeSec || IsLeaseLive(*tsOpt, *nowUptimeSec))
                        {
                            PortHostLease lease{ *srcOpt, *osOpt, std::move(*normHostOpt), *tsOpt };
                            auto it = bySource.find(*srcOpt);
                            if (it == bySource.end() || lease.uptimeSec >= it->second.uptimeSec)
                            {
                                bySource[*srcOpt] = std::move(lease);
                            }
                        }
                    }
                }
            }

            if (comma == std::string_view::npos) break;
            start = comma + 1;
        }

        std::vector<PortHostLease> result;
        result.reserve(bySource.size());
        for (auto& kv : bySource)
        {
            result.push_back(std::move(kv.second));
        }
        std::sort(result.begin(), result.end(), [](PortHostLease const& a, PortHostLease const& b) {
            return a.source < b.source;
        });
        return result;
    }

    // 序列化为 Settings.Global `midisplay_port_hosts` 规范字符串（按 source 升序；空列表输出 "none"）
    inline std::string SerializeSettingsGlobal(std::vector<PortHostLease> const& leases)
    {
        std::unordered_map<int, PortHostLease> bySource;
        for (auto const& l : leases)
        {
            if (!BleProtocol::IsValidSourceId(l.source)) continue;
            if (l.os == BleProtocol::ConnectedHostOS::None) continue;
            auto normHost = BleProtocol::NormalizeHostId(l.hostId);
            if (!normHost) continue;
            if (l.uptimeSec < 0) continue;
            PortHostLease normalized{ l.source, l.os, std::move(*normHost), l.uptimeSec };
            auto it = bySource.find(l.source);
            if (it == bySource.end() || normalized.uptimeSec >= it->second.uptimeSec)
            {
                bySource[l.source] = std::move(normalized);
            }
        }

        if (bySource.empty())
        {
            return std::string(kEmptyValue);
        }

        std::vector<PortHostLease> sorted;
        sorted.reserve(bySource.size());
        for (auto& kv : bySource)
        {
            sorted.push_back(std::move(kv.second));
        }
        std::sort(sorted.begin(), sorted.end(), [](PortHostLease const& a, PortHostLease const& b) {
            return a.source < b.source;
        });

        std::string out;
        for (size_t i = 0; i < sorted.size(); ++i)
        {
            if (i > 0) out.push_back(',');
            auto const& l = sorted[i];
            out += std::to_string(l.source);
            out.push_back(':');
            out += BleProtocol::HostOsToString(l.os);
            out.push_back(':');
            out += l.hostId;
            out.push_back(':');
            out += std::to_string(l.uptimeSec);
        }
        return out;
    }

    inline std::vector<PortHostLease> ApplyClaimToLeases(
        std::vector<PortHostLease> const& existing,
        int source,
        BleProtocol::ConnectedHostOS os,
        std::string_view hostId,
        int64_t nowUptimeSec)
    {
        auto normHost = BleProtocol::NormalizeHostId(hostId);
        std::vector<PortHostLease> next;
        next.reserve(existing.size() + 1);
        for (auto const& l : existing)
        {
            if (!IsLeaseLive(l.uptimeSec, nowUptimeSec)) continue;
            auto existingHost = BleProtocol::NormalizeHostId(l.hostId);
            if (!existingHost) continue;
            if ((normHost && *existingHost == *normHost) || l.source == source) continue;
            next.push_back(PortHostLease{ l.source, l.os, std::move(*existingHost), l.uptimeSec });
        }
        if (BleProtocol::IsValidSourceId(source)
            && os != BleProtocol::ConnectedHostOS::None
            && normHost
            && nowUptimeSec >= 0)
        {
            next.push_back(PortHostLease{ source, os, std::move(*normHost), nowUptimeSec });
        }
        std::sort(next.begin(), next.end(), [](PortHostLease const& a, PortHostLease const& b) {
            return a.source < b.source;
        });
        return next;
    }

    inline std::vector<PortHostLease> ApplyClearToLeases(
        std::vector<PortHostLease> const& existing,
        int source,
        std::string_view hostId,
        int64_t nowUptimeSec)
    {
        auto normHost = BleProtocol::NormalizeHostId(hostId);
        std::vector<PortHostLease> next;
        next.reserve(existing.size());
        for (auto const& l : existing)
        {
            if (!IsLeaseLive(l.uptimeSec, nowUptimeSec)) continue;
            auto existingHost = BleProtocol::NormalizeHostId(l.hostId);
            if (!existingHost) continue;
            if (normHost && *existingHost == *normHost && (source == 0 || l.source == source)) continue;
            next.push_back(PortHostLease{ l.source, l.os, std::move(*existingHost), l.uptimeSec });
        }
        std::sort(next.begin(), next.end(), [](PortHostLease const& a, PortHostLease const& b) {
            return a.source < b.source;
        });
        return next;
    }

    // 仅 23 (HDMI 1), 24 (HDMI 2), 29 (DP) 具备 dumpsys tv_input 硬件插拔状态；30 (USB-C) 不受 plugged 过滤误伤
    inline bool IsPluggedTrackedPort(int source) noexcept
    {
        return source == 23 || source == 24 || source == 29;
    }

    inline bool IsHardwareUnplugged(
        int source,
        std::optional<std::vector<int>> const& pluggedPorts) noexcept
    {
        if (!pluggedPorts.has_value() || !IsPluggedTrackedPort(source))
        {
            return false;
        }
        return std::find(pluggedPorts->begin(), pluggedPorts->end(), source) == pluggedPorts->end();
    }

    inline std::unordered_map<int, BleProtocol::ConnectedHostOS> FilterPortHostsByPlugged(
        std::unordered_map<int, BleProtocol::ConnectedHostOS> const& raw,
        std::optional<std::vector<int>> const& pluggedPorts)
    {
        std::unordered_map<int, BleProtocol::ConnectedHostOS> out;
        for (auto const& kv : raw)
        {
            if (!BleProtocol::IsValidSourceId(kv.first)) continue;
            if (kv.second == BleProtocol::ConnectedHostOS::None) continue;
            if (IsHardwareUnplugged(kv.first, pluggedPorts)) continue;
            out.emplace(kv.first, kv.second);
        }
        return out;
    }

    inline std::unordered_map<int, BleProtocol::ConnectedHostOS> ToPortOsMap(
        std::vector<PortHostLease> const& leases,
        std::optional<std::vector<int>> const& pluggedPorts = std::nullopt)
    {
        std::unordered_map<int, BleProtocol::ConnectedHostOS> raw;
        for (auto const& l : leases)
        {
            if (BleProtocol::IsValidSourceId(l.source) && l.os != BleProtocol::ConnectedHostOS::None)
            {
                raw[l.source] = l.os;
            }
        }
        return FilterPortHostsByPlugged(raw, pluggedPorts);
    }

    // 解析 `dumpsys tv_input` 片段，提取已接通硬件线缆的端口集合（subset of {23, 24, 29}）：
    // - HDMIInputService/HW5 -> 23（state: 0 视为已插线）
    // - HDMIInputService/HW6 -> 24（state: 0 视为已插线）
    // - DpInputService/HW9   -> 29（state: 0 视为已插线，state: 2 视为已拔线）
    // 支持单行与多行格式；若未命中任何已知 HW 条目返回 nullopt（表示插拔状态未知）。
    inline std::optional<std::vector<int>> ParseDumpsysTvInput(std::string_view dumpsysOutput)
    {
        std::unordered_map<int, bool> stateBySource;
        int currentSource = 0;

        auto extractStateValue = [](std::string_view line) -> std::optional<int> {
            size_t pos = 0;
            while (pos < line.size())
            {
                auto found = line.find("state", pos);
                if (found == std::string_view::npos) return std::nullopt;
                // 避免误匹配其他单词内部（如 "inputState"）
                if (found > 0)
                {
                    char prev = line[found - 1];
                    bool wordChar = (prev >= 'a' && prev <= 'z')
                        || (prev >= 'A' && prev <= 'Z')
                        || (prev >= '0' && prev <= '9')
                        || prev == '_';
                    if (wordChar)
                    {
                        pos = found + 5;
                        continue;
                    }
                }
                size_t p = found + 5;
                while (p < line.size() && (line[p] == ' ' || line[p] == '\t')) ++p;
                if (p < line.size() && (line[p] == ':' || line[p] == '='))
                {
                    ++p;
                    while (p < line.size() && (line[p] == ' ' || line[p] == '\t')) ++p;
                    size_t numStart = p;
                    if (p < line.size() && line[p] == '-') ++p;
                    while (p < line.size() && line[p] >= '0' && line[p] <= '9') ++p;
                    if (p > numStart)
                    {
                        if (auto parsed = BleProtocol::Detail::ParseDecimalInt(line.substr(numStart, p - numStart), -100, 100))
                        {
                            return parsed;
                        }
                    }
                }
                pos = found + 5;
            }
            return std::nullopt;
        };

        size_t lineStart = 0;
        while (lineStart <= dumpsysOutput.size())
        {
            auto nl = dumpsysOutput.find('\n', lineStart);
            std::string_view line = (nl == std::string_view::npos)
                ? dumpsysOutput.substr(lineStart)
                : dumpsysOutput.substr(lineStart, nl - lineStart);
            if (!line.empty() && line.back() == '\r') line.remove_suffix(1);

            if (line.find("HDMIInputService/HW5") != std::string_view::npos)
            {
                currentSource = 23;
            }
            else if (line.find("HDMIInputService/HW6") != std::string_view::npos)
            {
                currentSource = 24;
            }
            else if (line.find("DpInputService/HW9") != std::string_view::npos)
            {
                currentSource = 29;
            }
            else if (line.find("/HW") != std::string_view::npos)
            {
                currentSource = 0;
            }
            else if (!line.empty() && line[0] != ' ' && line[0] != '\t' && line.back() == ':')
            {
                currentSource = 0;
            }

            if (currentSource != 0)
            {
                if (auto st = extractStateValue(line))
                {
                    stateBySource[currentSource] = (*st == 0);
                    currentSource = 0;
                }
            }

            if (nl == std::string_view::npos) break;
            lineStart = nl + 1;
        }

        if (stateBySource.empty())
        {
            return std::nullopt;
        }

        std::vector<int> plugged;
        for (int src : { 23, 24, 29 })
        {
            auto it = stateBySource.find(src);
            if (it != stateBySource.end() && it->second)
            {
                plugged.push_back(src);
            }
        }
        return plugged;
    }

    inline std::vector<int> CandidatesForTransport(SystemDisplay::DisplayTransportFamily family)
    {
        switch (family)
        {
        case SystemDisplay::DisplayTransportFamily::Hdmi:
            return { 23, 24 };
        case SystemDisplay::DisplayTransportFamily::Dp:
            return { 29, 30 };
        case SystemDisplay::DisplayTransportFamily::Unknown:
        default:
            return { 29, 23, 24, 30 };
        }
    }

    // 将 BLE STATE 应答中带 hostId 的 `portLeaseDetails` 转换为租约列表（uptimeSec 由调用方给定的当前时间戳填充，
    // 表示“刚刚由显示器上报仍活跃”；缺 hostId 的条目无法区分主机，跳过）。
    inline std::vector<PortHostLease> LeasesFromBleResponse(
        BleProtocol::Response const& resp,
        int64_t nowUptimeSec = 0)
    {
        std::vector<PortHostLease> leases;
        if (!resp.portLeaseDetails.has_value()) return leases;
        for (auto const& kv : *resp.portLeaseDetails)
        {
            if (!BleProtocol::IsValidSourceId(kv.first)) continue;
            if (kv.second.os == BleProtocol::ConnectedHostOS::None) continue;
            auto normHost = BleProtocol::NormalizeHostId(kv.second.hostId);
            if (!normHost) continue;
            leases.push_back(PortHostLease{ kv.first, kv.second.os, std::move(*normHost), nowUptimeSec });
        }
        std::sort(leases.begin(), leases.end(), [](PortHostLease const& a, PortHostLease const& b) {
            return a.source < b.source;
        });
        return leases;
    }

    inline bool MatchesTransportFamily(int source, SystemDisplay::DisplayTransportFamily family) noexcept
    {
        switch (family)
        {
        case SystemDisplay::DisplayTransportFamily::Hdmi:
            return source == 23 || source == 24;
        case SystemDisplay::DisplayTransportFamily::Dp:
            return source == 29 || source == 30;
        case SystemDisplay::DisplayTransportFamily::Unknown:
        default:
            return BleProtocol::IsValidSourceId(source);
        }
    }

    // Choice B 粘性端口归属引擎（1:1 对齐 macOS）：
    // 1. 本机未物理连接该显示器（localPhysicalLink == nullopt）：清除 lockedLocalPort，若曾持有租约或远端仍存本机 hostId 则 emit Clear(0, localHostId)，仅展示远端租约；
    // 2. 本机已物理连接且 lockedLocalPort == P 仍匹配 transportFamily 且未硬件拔线：即使 currentSource 切到其他机器的端口 Q != P，仍粘性保持 P 并续租 Claim(P, localOs, localHostId)；
    // 3. 本机已物理连接且 lockedLocalPort == nullopt：按 transportFamily + pluggedPorts(23/24/29) 筛选，排除其他活跃 hostId 占用的端口；
    //    (3a) 若 currentSource 在剩余候选中 -> 锁定 currentSource；
    //    (3b) 否则若剩余候选唯一（size == 1）-> 立即锁定唯一候选。
    class PortHostAttributionEngine
    {
    public:
        enum class ActionKind
        {
            None = 0,
            Claim = 1,
            Clear = 2,
        };

        struct Input
        {
            BleProtocol::ConnectedHostOS localOs{ BleProtocol::ConnectedHostOS::Win };
            std::string localHostId;
            std::optional<SystemDisplay::DisplayTransportFamily> localPhysicalLink;
            std::optional<int> currentSource;
            std::optional<std::vector<int>> pluggedPorts;
            std::vector<PortHostLease> existingLeases;
            std::optional<std::unordered_map<int, BleProtocol::ConnectedHostOS>> reportedPortHosts;
            std::optional<int> previousLockedLocalPort;
            bool previouslyPublishedLease{ false };
            // 当前显示器真正存在的物理输入端口（默认 DP/HDMI1/HDMI2，不含幽灵 USB-C 30）
            std::vector<int> supportedPorts{ 29, 23, 24 };
        };

        struct Decision
        {
            ActionKind action{ ActionKind::None };
            int actionSource{ 0 };
            std::optional<int> clearPreviousPort;
            std::optional<int> lockedLocalPort;
            std::unordered_map<int, BleProtocol::ConnectedHostOS> displayPortHosts;

            bool operator==(Decision const& other) const = default;
        };

        static Decision Evaluate(Input const& in)
        {
            Decision decision;

            bool hasOwnExistingLease = false;
            std::unordered_set<int> otherHostLeasedPorts;
            std::unordered_map<int, BleProtocol::ConnectedHostOS> baseRemoteMap;

            auto isSupported = [&](int port) {
                return std::find(in.supportedPorts.begin(), in.supportedPorts.end(), port) != in.supportedPorts.end();
            };

            auto normLocalHost = BleProtocol::NormalizeHostId(in.localHostId);
            if (!in.existingLeases.empty())
            {
                for (auto const& l : in.existingLeases)
                {
                    if (!BleProtocol::IsValidSourceId(l.source) || l.os == BleProtocol::ConnectedHostOS::None)
                    {
                        continue;
                    }
                    auto normLeaseHost = BleProtocol::NormalizeHostId(l.hostId);
                    // 本机自身租约（hostId 与 localHostId 相同）绝不当作对端占用，防 45s TTL 重启后自锁
                    bool isOwnLease = !l.hostId.empty() && l.hostId == in.localHostId;
                    if (isOwnLease || (normLocalHost && normLeaseHost && *normLeaseHost == *normLocalHost))
                    {
                        hasOwnExistingLease = true;
                    }
                    else
                    {
                        otherHostLeasedPorts.insert(l.source);
                        baseRemoteMap[l.source] = l.os;
                    }
                }
            }
            else if (in.reportedPortHosts.has_value())
            {
                for (auto const& kv : *in.reportedPortHosts)
                {
                    if (!BleProtocol::IsValidSourceId(kv.first) || kv.second == BleProtocol::ConnectedHostOS::None)
                    {
                        continue;
                    }
                    // BLE 侧仅上报 source -> os：若该端口不是本机上次锁定的端口，则视为远端占用
                    bool isOwnPrevious = in.previousLockedLocalPort.has_value()
                        && *in.previousLockedLocalPort == kv.first
                        && kv.second == in.localOs;
                    if (!isOwnPrevious)
                    {
                        baseRemoteMap[kv.first] = kv.second;
                        if (kv.second != in.localOs)
                        {
                            otherHostLeasedPorts.insert(kv.first);
                        }
                    }
                }
            }

            // 规则 1：本机未物理连接该显示器 -> 清空本地锁定，必要时向显示器广播 Clear(0, localHostId)
            if (!in.localPhysicalLink.has_value())
            {
                decision.lockedLocalPort = std::nullopt;
                if (in.previousLockedLocalPort.has_value() || in.previouslyPublishedLease || hasOwnExistingLease)
                {
                    decision.action = ActionKind::Clear;
                    decision.actionSource = 0;
                }
                decision.displayPortHosts = FilterPortHostsByPlugged(baseRemoteMap, in.pluggedPorts);
                return decision;
            }

            SystemDisplay::DisplayTransportFamily const family = *in.localPhysicalLink;

            // 规则 2：已锁定端口 P 仍满足传输协议族且未硬件拔线 -> 粘性保持 P（哪怕显示器切到了别的机器端口 Q != P）
            std::optional<int> invalidatedPrevious;
            if (in.previousLockedLocalPort.has_value())
            {
                int locked = *in.previousLockedLocalPort;
                // DP 族经 USB-C/DP 转 HDMI 线接入时，粘性保持此前回退锁定的 HDMI 端口（23/24），前提是未被对端显式抢占
                bool dpFallbackLock = family == SystemDisplay::DisplayTransportFamily::Dp
                    && (locked == 23 || locked == 24)
                    && !otherHostLeasedPorts.contains(locked);
                if (BleProtocol::IsValidSourceId(locked)
                    && isSupported(locked)
                    && (MatchesTransportFamily(locked, family) || dpFallbackLock)
                    && !IsHardwareUnplugged(locked, in.pluggedPorts))
                {
                    decision.lockedLocalPort = locked;
                    decision.action = ActionKind::Claim;
                    decision.actionSource = locked;
                    auto displayMap = baseRemoteMap;
                    displayMap[locked] = in.localOs;
                    decision.displayPortHosts = FilterPortHostsByPlugged(displayMap, in.pluggedPorts);
                    return decision;
                }
                invalidatedPrevious = locked;
            }

            // 规则 3：尚未锁定（或旧锁定已因换线/拔线失效）-> 按协议族、插拔状态、排除其他主机租约筛选候选端口
            auto collectRemaining = [&](std::vector<int> const& base) {
                std::vector<int> out;
                for (int candidate : base)
                {
                    if (!isSupported(candidate)) continue;
                    if (IsHardwareUnplugged(candidate, in.pluggedPorts)) continue;
                    if (otherHostLeasedPorts.contains(candidate)) continue;
                    out.push_back(candidate);
                }
                return out;
            };
            std::vector<int> remaining = collectRemaining(CandidatesForTransport(family));
            // #02：显卡上报 DP 但实际经 Type-C/DP 转 HDMI 线接入显示器 HDMI 口时，
            // 严格 DP 候选（29/30）被占用或未插线 -> 回退放宽到 HDMI 1/2（23/24）
            if (remaining.empty() && family == SystemDisplay::DisplayTransportFamily::Dp)
            {
                remaining = collectRemaining({ 23, 24 });
            }

            std::optional<int> chosen;
            // (3a) 当前激活信号源落在剩余候选中 -> 立即锁定 currentSource
            if (in.currentSource.has_value()
                && std::find(remaining.begin(), remaining.end(), *in.currentSource) != remaining.end())
            {
                chosen = *in.currentSource;
            }
            // (3b) 剩余候选唯一 -> 立即锁定唯一端口（哪怕当前画面在另一台主机上）
            else if (remaining.size() == 1)
            {
                chosen = remaining.front();
            }

            if (chosen.has_value())
            {
                decision.lockedLocalPort = *chosen;
                decision.action = ActionKind::Claim;
                decision.actionSource = *chosen;
                if (invalidatedPrevious.has_value() && *invalidatedPrevious != *chosen)
                {
                    decision.clearPreviousPort = *invalidatedPrevious;
                }
                auto displayMap = baseRemoteMap;
                displayMap[*chosen] = in.localOs;
                decision.displayPortHosts = FilterPortHostsByPlugged(displayMap, in.pluggedPorts);
                return decision;
            }

            // 候选仍不唯一且当前源未命中 -> 暂不抢占；若旧锁定失效或远端残留本机租约，先清理旧租约
            decision.lockedLocalPort = std::nullopt;
            if (invalidatedPrevious.has_value() || in.previouslyPublishedLease || hasOwnExistingLease)
            {
                decision.action = ActionKind::Clear;
                decision.actionSource = invalidatedPrevious.value_or(0);
            }
            decision.displayPortHosts = FilterPortHostsByPlugged(baseRemoteMap, in.pluggedPorts);
            return decision;
        }
    };
} // namespace PortHostSync
