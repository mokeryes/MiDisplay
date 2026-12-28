#pragma once

// MiDisplay 跨平台物理连接拓扑引擎（100% 便携式 C++20，零 Win32 依赖）。
// 与 macOS `macos/Sources/Core/Peer/PhysicalTopology.swift` 及 `CONTRACT.md` 保持算法、字段、排序与 LWW 规则 100% 一致。

#include "PeerProtocol.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace PhysicalTopology
{
    inline constexpr size_t kMaxMonitors = 32;
    inline constexpr size_t kMaxPortsPerMonitor = 8;
    inline constexpr size_t kMaxHosts = 4;
    inline constexpr uint32_t kUnwireHostValue = 0xFFFFu;

    // =========================================================================
    // 1. Canonical Keys & LWW Rules (CONTRACT.md §2)
    // =========================================================================

    inline std::string MakeEndpointKey(std::string_view hostId, std::string_view displayKey)
    {
        std::string key;
        key.reserve(hostId.size() + 1 + displayKey.size());
        key.append(hostId);
        key.push_back('|');
        key.append(displayKey);
        return key;
    }

    inline std::optional<std::pair<std::string, std::string>> ParseEndpointKey(std::string_view key)
    {
        size_t const sep = key.find('|');
        if (sep == std::string_view::npos || sep == 0 || sep + 1 >= key.size())
        {
            return std::nullopt;
        }
        return std::make_pair(std::string(key.substr(0, sep)), std::string(key.substr(sep + 1)));
    }

    inline std::string CanonicalSplitPairKey(std::string_view a, std::string_view b)
    {
        if (a <= b)
        {
            std::string out;
            out.reserve(a.size() + 1 + b.size());
            out.append(a);
            out.push_back('+');
            out.append(b);
            return out;
        }
        std::string out;
        out.reserve(b.size() + 1 + a.size());
        out.append(b);
        out.push_back('+');
        out.append(a);
        return out;
    }

    inline bool ShouldAcceptPhysicalTopology(
        PeerProtocol::PhysicalTopologyConfig const& incoming,
        PeerProtocol::PhysicalTopologyConfig const& current) noexcept
    {
        if (incoming.revision != current.revision)
        {
            return incoming.revision > current.revision;
        }
        if (incoming.updatedAtMs != current.updatedAtMs)
        {
            return incoming.updatedAtMs > current.updatedAtMs;
        }
        return current.originHostId < incoming.originHostId;
    }

    inline bool ContainsSplitPair(
        PeerProtocol::PhysicalTopologyConfig const& cfg,
        std::string_view epA,
        std::string_view epB)
    {
        std::string const key = CanonicalSplitPairKey(epA, epB);
        return std::find(cfg.splitPairs.begin(), cfg.splitPairs.end(), key) != cfg.splitPairs.end();
    }

    // Called only for a target that CCD currently reports as available.
    // Never recover an input solely from a saved name or an old active path.
    inline bool HasInactiveInputEvidence(PeerProtocol::PeerDisplayDescriptor const& d)
    {
        return !d.isActive && !d.isBuiltin && !d.displayKey.empty()
            && (d.transportFamily == "dp" || d.transportFamily == "hdmi") && d.pnpId.size() == 7
            && d.manufactureWeek >= 1 && d.manufactureWeek <= 54
            && d.manufactureYear >= 1990 && d.manufactureYear <= 2245
            && d.orientedWidthMm > 0 && d.orientedHeightMm > 0;
    }

    inline PeerProtocol::PhysicalMergedGroup const* FindMergedGroupContainingBoth(
        PeerProtocol::PhysicalTopologyConfig const& cfg,
        std::string_view epA,
        std::string_view epB)
    {
        for (auto const& group : cfg.mergedGroups)
        {
            bool hasA = false;
            bool hasB = false;
            for (auto const& ep : group.endpointKeys)
            {
                if (ep == epA) hasA = true;
                if (ep == epB) hasB = true;
            }
            if (hasA && hasB)
            {
                return &group;
            }
        }
        return nullptr;
    }

    inline PeerProtocol::PhysicalMergedGroup const* FindMergedGroupContaining(
        PeerProtocol::PhysicalTopologyConfig const& cfg,
        std::string_view ep)
    {
        for (auto const& group : cfg.mergedGroups)
        {
            if (std::find(group.endpointKeys.begin(), group.endpointKeys.end(), ep) != group.endpointKeys.end())
            {
                return &group;
            }
        }
        return nullptr;
    }

    inline std::optional<std::string> PresetPortLabel(uint32_t value)
    {
        switch (value)
        {
        case 1u: return std::string("DP");
        case 2u: return std::string("HDMI");
        case 3u: return std::string("USB-C");
        case 4u: return std::string("HDMI 1");
        case 5u: return std::string("HDMI 2");
        case 6u: return std::string("DP 1");
        case 7u: return std::string("DP 2");
        default: return std::nullopt;
        }
    }

    inline std::optional<std::pair<std::string, std::string>> ManualPortSpec(uint32_t kindCode)
    {
        switch (kindCode)
        {
        case 1u: return std::make_pair(std::string("dp"), std::string("DP"));
        case 2u: return std::make_pair(std::string("hdmi"), std::string("HDMI"));
        case 3u: return std::make_pair(std::string("usbc"), std::string("USB-C"));
        default: return std::nullopt;
        }
    }

    // 剥离 OS 自动附加的孤立重复序号后缀（如 "Mi Monitor (2)" -> "Mi Monitor"），与 macOS PhysicalTopology.swift 逐条对称。
    // 严格限定 1..99 且括号前至少一个空格；保留 (0)、(01)、4 位年份 (2025)、接口名 (HDMI) 以及孤立 " (2)"。
    inline std::string StripOsDuplicateOrdinalSuffix(std::string_view raw)
    {
        auto isAsciiWs = [](char c) noexcept -> bool {
            return c == ' ' || c == '\t' || c == '\r' || c == '\n';
        };
        size_t start = 0u;
        while (start < raw.size() && isAsciiWs(raw[start]))
        {
            ++start;
        }
        size_t end = raw.size();
        while (end > start && isAsciiWs(raw[end - 1u]))
        {
            --end;
        }
        std::string_view const trimmed = raw.substr(start, end - start);
        if (trimmed.size() >= 5u && trimmed.back() == ')')
        {
            size_t const openPos = trimmed.rfind('(');
            if (openPos != std::string_view::npos
                && openPos > 0u
                && trimmed[openPos - 1u] == ' ')
            {
                std::string_view const digits = trimmed.substr(openPos + 1u, trimmed.size() - openPos - 2u);
                bool digitsValid = (digits.size() == 1u || digits.size() == 2u)
                    && (digits[0] >= '1' && digits[0] <= '9');
                if (digitsValid)
                {
                    for (char ch : digits)
                    {
                        if (ch < '0' || ch > '9')
                        {
                            digitsValid = false;
                            break;
                        }
                    }
                }
                if (digitsValid)
                {
                    std::string_view prefix = trimmed.substr(0u, openPos);
                    while (!prefix.empty() && (prefix.back() == ' ' || prefix.back() == '\t'))
                    {
                        prefix.remove_suffix(1u);
                    }
                    if (!prefix.empty())
                    {
                        return std::string(prefix);
                    }
                }
            }
        }
        return std::string(trimmed);
    }

    // =========================================================================
    // 2. Resolved View-Model & OS Action Types
    // =========================================================================

    enum class HardwareSwitchKind : uint8_t
    {
        None = 0,
        Smart = 1,
        Ddc = 2,
        PeerDdc = 3,
    };

    inline std::string_view HardwareSwitchKindToString(HardwareSwitchKind kind) noexcept
    {
        switch (kind)
        {
        case HardwareSwitchKind::Smart: return "smart";
        case HardwareSwitchKind::Ddc: return "ddc";
        case HardwareSwitchKind::PeerDdc: return "peerDdc";
        case HardwareSwitchKind::None:
        default: return "none";
        }
    }

    inline HardwareSwitchKind ParseHardwareSwitchKind(std::string_view raw) noexcept
    {
        if (raw == "smart") return HardwareSwitchKind::Smart;
        if (raw == "ddc") return HardwareSwitchKind::Ddc;
        if (raw == "peerDdc") return HardwareSwitchKind::PeerDdc;
        return HardwareSwitchKind::None;
    }

    inline std::optional<std::string> AnchoredVcp60DefaultPortLabel(int anchoredVcp60)
    {
        switch (anchoredVcp60)
        {
        case 0x0F: return std::string("DP 1");
        case 0x10: return std::string("DP 2");
        case 0x11: return std::string("HDMI 1");
        case 0x12: return std::string("HDMI 2");
        case 0x1B: return std::string("USB-C");
        default: return std::nullopt;
        }
    }

    inline std::string AnchoredVcp60PortKind(int anchoredVcp60, std::string const& fallbackKind)
    {
        switch (anchoredVcp60)
        {
        case 0x0F:
        case 0x10:
            return "dp";
        case 0x11:
        case 0x12:
            return "hdmi";
        case 0x1B:
            return "usbc";
        default:
            return fallbackKind;
        }
    }

    struct ResolvedPhysicalHost
    {
        uint32_t id{ 0u }; // 0 = Windows, 1 = Mac
        std::string hostId;
        std::string name;
        bool local{ false };
        bool online{ false };

        bool operator==(ResolvedPhysicalHost const&) const = default;
    };

    struct ResolvedPhysicalPort
    {
        std::string portId;
        std::string monitorKey;
        std::string label;
        std::string kind{ "other" }; // "dp" | "hdmi" | "usbc" | "other"
        int32_t host{ -1 };          // -1 = unwired, 0 = Windows, 1 = Mac
        std::optional<std::string> hostId;
        std::optional<std::string> endpointKey;
        bool confirmed{ false };
        bool active{ false };
        bool detected{ false };
        bool canActivate{ false };

        bool operator==(ResolvedPhysicalPort const&) const = default;
    };

    struct ResolvedPhysicalMonitor
    {
        std::string stableKey;
        std::optional<std::string> groupId;
        std::vector<std::string> endpointKeys;
        std::string name;
        std::string pnp;
        uint32_t week{ 0u };
        uint32_t year{ 0u };
        uint32_t mmW{ 0u };
        uint32_t mmH{ 0u };
        uint32_t pxW{ 0u };
        uint32_t pxH{ 0u };
        bool portrait{ false };
        bool builtin{ false };
        bool merged{ false };
        bool isHardMatch{ false };
        bool needsActiveChoice{ false };
        uint32_t suspectGroup{ 0u };
        std::string suspectHint;
        std::vector<ResolvedPhysicalPort> ports;
        uint32_t hz{ 0 };
        std::string localDisplayKey{};
        bool off{ false };
        bool offline{ false };
        bool activeOnLocal{ false };
        HardwareSwitchKind hardwareSwitchKind{ HardwareSwitchKind::None };
        bool needsSmartPairing{ false };
        int remoteLight{ -1 };
        std::optional<std::string> sharedName;

        bool operator==(ResolvedPhysicalMonitor const&) const = default;
    };

    struct ResolvedPhysicalTopology
    {
        std::vector<ResolvedPhysicalMonitor> monitors;
        std::vector<ResolvedPhysicalHost> hosts;
        uint32_t suspectCount{ 0u };

        bool operator==(ResolvedPhysicalTopology const&) const = default;
    };

    struct ActivatePortResult
    {
        PeerProtocol::PhysicalTopologyConfig config;
        std::optional<PeerProtocol::PhysicalMergedGroup> materializedGroup;
        std::optional<std::string> targetStandaloneEndpointKey;
    };

    struct ActivePortOsActions
    {
        std::vector<std::string> reconnectDisplayKeys;
        std::vector<std::string> disconnectDisplayKeys;

        bool IsEmpty() const noexcept
        {
            return reconnectDisplayKeys.empty() && disconnectDisplayKeys.empty();
        }

        bool operator==(ActivePortOsActions const&) const = default;
    };

    struct ManualDisplayToggleSyncResult
    {
        PeerProtocol::PhysicalTopologyConfig config;
        std::vector<PeerProtocol::PhysicalMergedGroup> changedGroups;
    };

    // =========================================================================
    // 3. Internal Helpers
    // =========================================================================

    namespace Detail
    {
        // The same model, or the same group id after rewiring, is insufficient.
        // An active input change or a different endpoint order is harmless.
        inline std::optional<size_t> UniqueSharedGroup(
            PeerProtocol::PhysicalTopologyConfig const& cfg,
            std::string const& groupId, std::vector<std::string> const& keys)
        {
            if (groupId.empty() || keys.empty()) return std::nullopt;
            std::unordered_set<std::string> const endpoints(keys.begin(), keys.end());
            if (endpoints.size() != keys.size() || std::any_of(keys.begin(), keys.end(),
                [](auto const& key) { return !ParseEndpointKey(key); })) return std::nullopt;
            std::optional<size_t> result;
            for (size_t i = 0; i < cfg.mergedGroups.size(); ++i)
            {
                auto const& group = cfg.mergedGroups[i];
                if (group.groupId == groupId)
                {
                    if (result || !std::is_permutation(keys.begin(), keys.end(),
                        group.endpointKeys.begin(), group.endpointKeys.end())) return std::nullopt;
                    result = i;
                }
                else if (std::any_of(group.endpointKeys.begin(), group.endpointKeys.end(),
                    [&](auto const& key) { return endpoints.contains(key); })) return std::nullopt;
            }
            return result;
        }
    }

    namespace Detail
    {
        inline std::string ToAsciiUpperTrimmed(std::string_view raw)
        {
            auto trimmed = BleProtocol::Detail::TrimAscii(raw);
            std::string out;
            out.reserve(trimmed.size());
            for (char ch : trimmed)
            {
                out.push_back((ch >= 'a' && ch <= 'z') ? static_cast<char>(ch - 'a' + 'A') : ch);
            }
            return out;
        }

        inline std::string ToAsciiLower(std::string_view raw)
        {
            std::string out;
            out.reserve(raw.size());
            for (char ch : raw)
            {
                out.push_back((ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch);
            }
            return out;
        }

        inline uint32_t PendingSuspectId(std::string_view groupId) noexcept
        {
            uint32_t hash = 2166136261u;
            for (unsigned char byte : groupId) hash = (hash ^ byte) * 16777619u;
            return (hash & 0x3fffffffu) | 0x40000000u;
        }

        inline bool Overlaps(PeerProtocol::PhysicalMergedGroup const& group,
                             std::vector<std::string> const& keys)
        {
            return std::any_of(group.endpointKeys.begin(), group.endpointKeys.end(),
                [&](auto const& key) { return std::find(keys.begin(), keys.end(), key) != keys.end(); });
        }

        inline void ForgetPending(PeerProtocol::PhysicalTopologyConfig& cfg,
                                  std::vector<std::string> const& keys)
        {
            std::erase_if(cfg.pendingSplitGroups, [&](auto const& group) { return Overlaps(group, keys); });
        }

        inline bool CanRestoreSplit(PeerProtocol::PhysicalMergedGroup const& group)
        {
            if (group.groupId.empty() || group.endpointKeys.size() != 2 || group.ports.size() != 2
                || group.endpointKeys[0] == group.endpointKeys[1]
                || group.ports[0].hostId == group.ports[1].hostId
                || group.ports[0].portId == group.ports[1].portId) return false;
            for (auto const& key : group.endpointKeys)
            {
                auto const ep = ParseEndpointKey(key);
                if (!ep || ToAsciiLower(ep->second) == "builtin"
                    || std::none_of(group.ports.begin(), group.ports.end(), [&](auto const& port) {
                        return port.detected && !port.portId.empty() && port.hostId == ep->first
                            && port.endpointKey == key;
                    })) return false;
            }
            return true;
        }

        // The UI sends a short-lived numeric action key. Resolve it back to one
        // exact pair only, failing closed on collisions and competing records.
        inline bool EligiblePending(PeerProtocol::PhysicalMergedGroup const& group,
                                    PeerProtocol::PhysicalTopologyConfig const& cfg,
                                    std::vector<ResolvedPhysicalHost> const& hosts)
        {
            auto const& keys = group.endpointKeys;
            if (hosts.size() != 2 || !CanRestoreSplit(group)
                || ContainsSplitPair(cfg, keys[0], keys[1])) return false;
            for (auto const& port : group.ports)
                if (port.hostId != hosts[0].hostId && port.hostId != hosts[1].hostId) return false;
            for (auto const& other : cfg.mergedGroups)
                if (other.groupId == group.groupId || Overlaps(other, keys)) return false;
            auto const id = PendingSuspectId(group.groupId);
            for (auto const& other : cfg.pendingSplitGroups)
                if (&other != &group && (PendingSuspectId(other.groupId) == id || Overlaps(other, keys))) return false;
            return true;
        }

        inline bool IsMacOsTag(std::string_view osTag)
        {
            auto lower = ToAsciiLower(BleProtocol::Detail::TrimAscii(osTag));
            return lower == "mac" || lower == "macos" || lower == "darwin";
        }

        inline bool IsGenericPhysicalPortLabel(std::string_view rawLabel)
        {
            auto trimmed = BleProtocol::Detail::TrimAscii(rawLabel);
            if (trimmed.empty()) return true;
            if (trimmed == "\xE4\xBF\xA1\xE5\x8F\xB7\xE5\x8F\xA3") return true; // 信号口
            auto lower = ToAsciiLower(trimmed);
            return lower == "hdmi" || lower == "dp" || lower == "displayport";
        }

        inline std::string GenerateShortId(std::string_view prefix, uint64_t revision, int64_t nowMs, std::string_view seed)
        {
            static std::atomic<uint64_t> counter{ 1u };
            uint64_t const seq = counter.fetch_add(1u, std::memory_order_relaxed);
            uint64_t h = 14695981039346656037ULL;
            auto mix = [&](uint64_t v) noexcept {
                h ^= v;
                h *= 1099511628211ULL;
            };
            mix(revision);
            mix(static_cast<uint64_t>(nowMs));
            mix(seq);
            for (unsigned char ch : seed)
            {
                mix(static_cast<uint64_t>(ch));
            }
            uint32_t const shortVal = static_cast<uint32_t>((h >> 32) ^ (h & 0xFFFFFFFFu));
            static constexpr char kHex[] = "0123456789abcdef";
            std::string out;
            out.reserve(prefix.size() + 8u);
            out.append(prefix);
            for (int shift = 28; shift >= 0; shift -= 4)
            {
                out.push_back(kHex[(shortVal >> shift) & 0xFu]);
            }
            return out;
        }

        struct LiveEndpoint
        {
            std::string endpointKey;
            std::string hostId;
            int32_t hostUiId{ -1 };
            bool isLocal{ false };
            PeerProtocol::PeerDisplayDescriptor descriptor{};
            std::string normalizedPnp;
            int manufactureYear{ 0 };
            int manufactureWeek{ 0 };
            std::string transport; // "dp" | "hdmi" | ""
            bool isPortrait{ false };
        };

        inline bool IsHardConfirmedMatch(LiveEndpoint const& a, LiveEndpoint const& b)
        {
            auto idA = BleProtocol::NormalizeDeviceId(a.descriptor.smartMonitorId);
            auto idB = BleProtocol::NormalizeDeviceId(b.descriptor.smartMonitorId);
            if (idA.has_value() && idB.has_value() && *idA == *idB)
            {
                return true;
            }
            if (a.normalizedPnp.size() == 7u
                && a.normalizedPnp == b.normalizedPnp
                && a.descriptor.serialNumber != 0u
                && a.descriptor.serialNumber == b.descriptor.serialNumber)
            {
                return true;
            }
            return false;
        }

        inline PeerProtocol::PhysicalTopologyConfig BumpRevision(
            PeerProtocol::PhysicalTopologyConfig cfg,
            std::string const& localHostId,
            int64_t nowMs,
            bool manualAttributionOnly = false)
        {
            cfg.revision = cfg.revision + 1ULL;
            cfg.updatedAtMs = (std::max)(nowMs, cfg.updatedAtMs + 1);
            cfg.originHostId = localHostId;
            cfg.manualAttributionOnly = manualAttributionOnly;
            return cfg;
        }

        inline PeerProtocol::PhysicalPortEntry MaterializePort(ResolvedPhysicalPort const& p)
        {
            PeerProtocol::PhysicalPortEntry entry{};
            entry.portId = p.portId;
            entry.kind = PeerProtocol::NormalizePhysicalPortKind(p.kind);
            entry.label = PeerProtocol::TruncateUtf8CodePointsStrict(p.label, 32);
            entry.hostId = PeerProtocol::NormalizeOptionalTrimmedString(p.hostId);
            entry.endpointKey = PeerProtocol::NormalizeOptionalTrimmedString(p.endpointKey);
            entry.confirmed = p.confirmed;
            entry.detected = p.detected;
            return entry;
        }

        template <typename Fn>
        inline bool MutateMonitorPorts(
            ResolvedPhysicalMonitor const& mon,
            PeerProtocol::PhysicalTopologyConfig& cfg,
            int64_t nowMs,
            Fn&& body)
        {
            if (mon.merged)
            {
                size_t groupIdx = cfg.mergedGroups.size();
                for (size_t i = 0; i < cfg.mergedGroups.size(); ++i)
                {
                    auto const& g = cfg.mergedGroups[i];
                    bool match = (mon.groupId.has_value() && g.groupId == *mon.groupId);
                    if (!match)
                    {
                        for (auto const& ep : g.endpointKeys)
                        {
                            if (std::find(mon.endpointKeys.begin(), mon.endpointKeys.end(), ep) != mon.endpointKeys.end())
                            {
                                match = true;
                                break;
                            }
                        }
                    }
                    if (match)
                    {
                        groupIdx = i;
                        break;
                    }
                }

                if (groupIdx < cfg.mergedGroups.size())
                {
                    auto& mergedPorts = cfg.mergedGroups[groupIdx].ports;
                    std::unordered_set<std::string> existingIds;
                    existingIds.reserve(mergedPorts.size());
                    for (auto const& p : mergedPorts) existingIds.insert(p.portId);
                    for (auto const& p : mon.ports)
                    {
                        if (existingIds.insert(p.portId).second && mergedPorts.size() < kMaxPortsPerMonitor)
                        {
                            mergedPorts.push_back(MaterializePort(p));
                        }
                    }
                }
                else
                {
                    PeerProtocol::PhysicalMergedGroup newGroup{};
                    newGroup.groupId = mon.groupId.value_or(GenerateShortId("grp-", cfg.revision, nowMs, mon.stableKey));
                    newGroup.endpointKeys = mon.endpointKeys;
                    size_t activeCount = 0;
                    std::optional<std::string> singleActivePortId;
                    for (auto const& p : mon.ports)
                    {
                        if (newGroup.ports.size() >= kMaxPortsPerMonitor) break;
                        if (p.active)
                        {
                            ++activeCount;
                            singleActivePortId = p.portId;
                        }
                        newGroup.ports.push_back(MaterializePort(p));
                    }
                    if (activeCount == 1u)
                    {
                        newGroup.activePortId = std::move(singleActivePortId);
                    }
                    cfg.mergedGroups.push_back(std::move(newGroup));
                    groupIdx = cfg.mergedGroups.size() - 1;
                }

                auto ports = cfg.mergedGroups[groupIdx].ports;
                auto activePortId = cfg.mergedGroups[groupIdx].activePortId;
                if (!body(ports, activePortId)) return false;
                if (ports.size() > kMaxPortsPerMonitor) ports.resize(kMaxPortsPerMonitor);
                cfg.mergedGroups[groupIdx].ports = std::move(ports);
                cfg.mergedGroups[groupIdx].activePortId = PeerProtocol::NormalizeOptionalTrimmedString(activePortId);
                return true;
            }
            else
            {
                if (mon.endpointKeys.empty()) return false;
                std::string const& epKey = mon.endpointKeys.front();
                size_t ovIdx = cfg.standaloneOverrides.size();
                for (size_t i = 0; i < cfg.standaloneOverrides.size(); ++i)
                {
                    if (cfg.standaloneOverrides[i].endpointKey == epKey)
                    {
                        ovIdx = i;
                        break;
                    }
                }
                if (ovIdx < cfg.standaloneOverrides.size())
                {
                    auto& existingPorts = cfg.standaloneOverrides[ovIdx].ports;
                    std::unordered_set<std::string> existingIds;
                    existingIds.reserve(existingPorts.size());
                    for (auto const& p : existingPorts) existingIds.insert(p.portId);
                    for (auto const& p : mon.ports)
                    {
                        if (existingIds.insert(p.portId).second && existingPorts.size() < kMaxPortsPerMonitor)
                        {
                            existingPorts.push_back(MaterializePort(p));
                        }
                    }
                }
                else
                {
                    PeerProtocol::PhysicalStandaloneOverride ov{};
                    ov.endpointKey = epKey;
                    size_t activeCount = 0;
                    std::optional<std::string> singleActivePortId;
                    for (auto const& p : mon.ports)
                    {
                        if (ov.ports.size() >= kMaxPortsPerMonitor) break;
                        if (p.active)
                        {
                            ++activeCount;
                            singleActivePortId = p.portId;
                        }
                        ov.ports.push_back(MaterializePort(p));
                    }
                    if (activeCount == 1u)
                    {
                        ov.activePortId = std::move(singleActivePortId);
                    }
                    cfg.standaloneOverrides.push_back(std::move(ov));
                    ovIdx = cfg.standaloneOverrides.size() - 1;
                }

                auto ports = cfg.standaloneOverrides[ovIdx].ports;
                auto activePortId = cfg.standaloneOverrides[ovIdx].activePortId;
                if (!body(ports, activePortId)) return false;
                if (ports.size() > kMaxPortsPerMonitor) ports.resize(kMaxPortsPerMonitor);
                // Carry label edits forward, but never restore a removed or
                // reassigned input from the original split.
                for (auto it = cfg.pendingSplitGroups.begin(); it != cfg.pendingSplitGroups.end();)
                {
                    auto saved = std::find_if(it->ports.begin(), it->ports.end(),
                        [&](auto const& p) { return p.endpointKey == epKey; });
                    if (saved == it->ports.end()) { ++it; continue; }
                    auto const live = std::find_if(ports.begin(), ports.end(), [&](auto const& p) {
                        return p.endpointKey == epKey && p.portId == saved->portId
                            && p.detected && p.hostId == saved->hostId;
                    });
                    if (live == ports.end()) { it = cfg.pendingSplitGroups.erase(it); continue; }
                    *saved = *live;
                    ++it;
                }
                cfg.standaloneOverrides[ovIdx].ports = std::move(ports);
                cfg.standaloneOverrides[ovIdx].activePortId = PeerProtocol::NormalizeOptionalTrimmedString(activePortId);
                return true;
            }
        }
    } // namespace Detail

    // =========================================================================
    // 4. Deterministic Resolution Engine (CONTRACT.md §2 & §3)
    // =========================================================================

    inline ResolvedPhysicalTopology ResolvePhysicalTopology(
        std::optional<PeerProtocol::PeerHostTopology> const& localTopology,
        std::optional<PeerProtocol::PeerHostTopology> const& peerTopology,
        std::string const& localHostId,
        std::string const& localHostName,
        std::optional<std::string> const& peerHostId,
        std::optional<std::string> const& peerHostName,
        std::string const& peerOs,
        bool peerOnline,
        PeerProtocol::PhysicalTopologyConfig const& config,
        std::string const& localOs = "windows",
        std::unordered_set<std::string> const& pairedSmartMonitorIds = {},
        std::unordered_set<std::string> const& pairedSmartLocalDisplayKeys = {})
    {
        std::unordered_set<std::string> normalizedPairedSmartIds;
        normalizedPairedSmartIds.reserve(pairedSmartMonitorIds.size());
        for (auto const& rawId : pairedSmartMonitorIds)
        {
            if (auto norm = BleProtocol::NormalizeDeviceId(rawId))
            {
                normalizedPairedSmartIds.insert(std::move(*norm));
            }
        }

        std::unordered_set<std::string> normalizedPairedLocalDisplayKeys;
        normalizedPairedLocalDisplayKeys.reserve(pairedSmartLocalDisplayKeys.size());
        for (auto const& rawKey : pairedSmartLocalDisplayKeys)
        {
            std::string normKey = Detail::ToAsciiLower(BleProtocol::Detail::TrimAscii(rawKey));
            if (!normKey.empty())
            {
                normalizedPairedLocalDisplayKeys.insert(std::move(normKey));
            }
        }

        std::unordered_set<std::string> peerClaimedSmartIds;
        if (peerOnline && peerTopology.has_value())
        {
            peerClaimedSmartIds.reserve(peerTopology->smartPortClaims.size());
            for (auto const& claim : peerTopology->smartPortClaims)
            {
                if (auto norm = BleProtocol::NormalizeDeviceId(claim.smartMonitorId))
                {
                    peerClaimedSmartIds.insert(std::move(*norm));
                }
            }
        }

        auto evaluateHardwareSwitchCapability = [&](
            std::vector<Detail::LiveEndpoint const*> const& eps,
            bool isBuiltin,
            bool activeOnLocal) -> std::pair<HardwareSwitchKind, bool>
        {
            if (isBuiltin)
            {
                return { HardwareSwitchKind::None, false };
            }
            bool anySmartMonitor = false;
            bool hasPairedSmart = false;
            bool hasLocalActiveDdc = false;
            bool hasPeerActiveDdc = false;

            for (auto const* ep : eps)
            {
                if (ep->descriptor.isSmartMonitor)
                {
                    anySmartMonitor = true;
                }
                if (auto normSmartId = BleProtocol::NormalizeDeviceId(ep->descriptor.smartMonitorId))
                {
                    if (normalizedPairedSmartIds.contains(*normSmartId)
                        || (peerOnline && peerClaimedSmartIds.contains(*normSmartId)))
                    {
                        hasPairedSmart = true;
                    }
                }
                if (!hasPairedSmart && ep->isLocal && !ep->descriptor.displayKey.empty())
                {
                    std::string const lowerDispKey = Detail::ToAsciiLower(
                        BleProtocol::Detail::TrimAscii(ep->descriptor.displayKey));
                    if (normalizedPairedLocalDisplayKeys.contains(lowerDispKey))
                    {
                        hasPairedSmart = true;
                    }
                }
                if (!ep->descriptor.isSmartMonitor && ep->descriptor.supportsDdcInput && ep->descriptor.isActive)
                {
                    if (ep->isLocal)
                    {
                        hasLocalActiveDdc = true;
                    }
                    else if (peerOnline)
                    {
                        hasPeerActiveDdc = true;
                    }
                }
            }

            if (hasPairedSmart)
            {
                return { HardwareSwitchKind::Smart, false };
            }
            if (anySmartMonitor)
            {
                return { HardwareSwitchKind::None, true };
            }
            if (activeOnLocal)
            {
                if (hasLocalActiveDdc) return { HardwareSwitchKind::Ddc, false };
                if (hasPeerActiveDdc) return { HardwareSwitchKind::PeerDdc, false };
            }
            else
            {
                if (hasPeerActiveDdc) return { HardwareSwitchKind::PeerDdc, false };
                if (hasLocalActiveDdc) return { HardwareSwitchKind::Ddc, false };
            }
            return { HardwareSwitchKind::None, false };
        };
        std::optional<std::string> resolvedPeerHostId;
        if (peerTopology.has_value() && !peerTopology->hostId.empty())
        {
            resolvedPeerHostId = peerTopology->hostId;
        }
        else if (peerHostId.has_value() && !peerHostId->empty())
        {
            resolvedPeerHostId = *peerHostId;
        }

        std::string const effectiveLocalOs = (localTopology.has_value() && !localTopology->os.empty())
            ? localTopology->os
            : localOs;
        int32_t const localUiHostId = Detail::IsMacOsTag(effectiveLocalOs) ? 1 : 0;
        int32_t const peerUiHostId = (localUiHostId == 0) ? 1 : 0;

        ResolvedPhysicalTopology out{};

        // Hosts list: sorted by id (0 = Windows, 1 = Mac), <= kMaxHosts
        {
            std::string lName = PeerProtocol::TruncateUtf8CodePointsStrict(
                localHostName.empty() ? (localUiHostId == 1 ? "Mac" : "Windows") : localHostName, 64);
            out.hosts.push_back(ResolvedPhysicalHost{
                static_cast<uint32_t>(localUiHostId),
                localHostId,
                std::move(lName),
                true,
                true
            });

            if (resolvedPeerHostId.has_value())
            {
                std::string rawPeerName;
                if (peerTopology.has_value() && !peerTopology->hostName.empty())
                {
                    rawPeerName = peerTopology->hostName;
                }
                else if (peerHostName.has_value() && !peerHostName->empty())
                {
                    rawPeerName = *peerHostName;
                }
                else
                {
                    rawPeerName = Detail::IsMacOsTag(peerTopology.has_value() ? peerTopology->os : peerOs)
                        ? "Mac"
                        : "Windows";
                }
                out.hosts.push_back(ResolvedPhysicalHost{
                    static_cast<uint32_t>(peerUiHostId),
                    *resolvedPeerHostId,
                    PeerProtocol::TruncateUtf8CodePointsStrict(rawPeerName, 64),
                    false,
                    peerOnline
                });
            }

            std::sort(out.hosts.begin(), out.hosts.end(), [](ResolvedPhysicalHost const& a, ResolvedPhysicalHost const& b) {
                return a.id < b.id;
            });
            if (out.hosts.size() > kMaxHosts)
            {
                out.hosts.resize(kMaxHosts);
            }
        }

        auto uiHostIdFor = [&](std::optional<std::string> const& hostIdOpt) -> int32_t {
            if (!hostIdOpt.has_value() || hostIdOpt->empty()) return -1;
            if (*hostIdOpt == localHostId) return localUiHostId;
            if (resolvedPeerHostId.has_value() && *hostIdOpt == *resolvedPeerHostId) return peerUiHostId;
            return -1;
        };

        // Collect live endpoints across local + peer topologies
        std::unordered_map<std::string, size_t> endpointIndexByKey;
        std::vector<Detail::LiveEndpoint> orderedEndpoints;

        auto appendTopology = [&](std::optional<PeerProtocol::PeerHostTopology> const& topoOpt, bool isLocal) {
            if (!topoOpt.has_value()) return;
            auto const& topo = *topoOpt;
            int32_t const hUi = isLocal ? localUiHostId : peerUiHostId;
            for (auto const& desc : topo.displays)
            {
                if (desc.displayKey.empty()) continue;
                std::string epKey = MakeEndpointKey(topo.hostId, desc.displayKey);
                if (endpointIndexByKey.contains(epKey)) continue;

                Detail::LiveEndpoint ep{};
                ep.endpointKey = epKey;
                ep.hostId = topo.hostId;
                ep.hostUiId = hUi;
                ep.isLocal = isLocal;
                ep.descriptor = desc;
                ep.normalizedPnp = Detail::ToAsciiUpperTrimmed(desc.pnpId);
                ep.manufactureYear = (desc.manufactureYear >= 1990 && desc.manufactureYear <= 2245)
                    ? desc.manufactureYear : 0;
                ep.manufactureWeek = (desc.manufactureWeek >= 1 && desc.manufactureWeek <= 54)
                    ? desc.manufactureWeek : 0;
                ep.transport = PeerProtocol::NormalizeDisplayTransportFamily(desc.transportFamily);
                ep.isPortrait = !desc.isBuiltin && (
                    desc.rotationDegrees == 90 || desc.rotationDegrees == 270
                    || (desc.pixelWidth > 0 && desc.pixelHeight > desc.pixelWidth)
                    || (desc.orientedHeightMm > desc.orientedWidthMm + 1.0));

                endpointIndexByKey[epKey] = orderedEndpoints.size();
                orderedEndpoints.push_back(std::move(ep));
            }
        };

        appendTopology(localTopology, true);
        appendTopology(peerTopology, false);

        auto findLiveEndpoint = [&](std::string const& epKey) -> Detail::LiveEndpoint const* {
            auto it = endpointIndexByKey.find(epKey);
            if (it == endpointIndexByKey.end()) return nullptr;
            return &orderedEndpoints[it->second];
        };

        std::unordered_set<std::string> splitPairSet(config.splitPairs.begin(), config.splitPairs.end());
        std::unordered_set<std::string> assignedEndpoints;

        auto buildMergedMonitor = [&](
            std::string const& stableKey,
            std::string const& groupId,
            std::vector<std::string> const& endpointKeys,
            std::vector<PeerProtocol::PhysicalPortEntry> const& persistedPorts,
            std::optional<std::string> const& activePortId,
            bool defaultConfirmed) -> std::optional<ResolvedPhysicalMonitor>
        {
            std::vector<Detail::LiveEndpoint const*> liveEps;
            for (auto const& epKey : endpointKeys)
            {
                if (auto const* ep = findLiveEndpoint(epKey))
                {
                    liveEps.push_back(ep);
                }
            }
            if (liveEps.empty()) return std::nullopt;

            // Representative display: prefer active local -> any active -> local -> first
            Detail::LiveEndpoint const* rep = nullptr;
            for (auto const* ep : liveEps)
            {
                if (ep->isLocal && ep->descriptor.isActive) { rep = ep; break; }
            }
            if (!rep)
            {
                for (auto const* ep : liveEps)
                {
                    if (ep->descriptor.isActive) { rep = ep; break; }
                }
            }
            if (!rep)
            {
                for (auto const* ep : liveEps)
                {
                    if (ep->isLocal) { rep = ep; break; }
                }
            }
            if (!rep) rep = liveEps.front();

            std::vector<PeerProtocol::PhysicalPortEntry> workingPorts;
            std::unordered_set<std::string> seenEpKeys;
            for (auto port : persistedPorts)
            {
                if (port.endpointKey.has_value())
                {
                    seenEpKeys.insert(*port.endpointKey);
                    if (auto const* liveEp = findLiveEndpoint(*port.endpointKey))
                    {
                        port.detected = true;
                        if (!port.confirmed
                            && !liveEp->descriptor.isBuiltin
                            && port.portId == ("det:" + *port.endpointKey)
                            && Detail::IsGenericPhysicalPortLabel(port.label))
                        {
                            if (auto anchoredLabel = AnchoredVcp60DefaultPortLabel(liveEp->descriptor.anchoredVcp60))
                            {
                                port.label = std::move(*anchoredLabel);
                                if (port.kind == "other" || liveEp->descriptor.anchoredVcp60 == 0x1B)
                                {
                                    port.kind = AnchoredVcp60PortKind(liveEp->descriptor.anchoredVcp60, port.kind);
                                }
                            }
                        }
                    }
                }
                workingPorts.push_back(std::move(port));
            }
            for (auto const* ep : liveEps)
            {
                if (seenEpKeys.contains(ep->endpointKey)) continue;
                std::string kind = ep->transport.empty() ? "other" : ep->transport;
                std::string label = PeerProtocol::DefaultPhysicalPortLabel(kind);
                if (!ep->descriptor.isBuiltin)
                {
                    if (auto anchoredLabel = AnchoredVcp60DefaultPortLabel(ep->descriptor.anchoredVcp60))
                    {
                        label = std::move(*anchoredLabel);
                        if (kind == "other" || ep->descriptor.anchoredVcp60 == 0x1B)
                        {
                            kind = AnchoredVcp60PortKind(ep->descriptor.anchoredVcp60, kind);
                        }
                    }
                }
                PeerProtocol::PhysicalPortEntry synth{};
                synth.portId = "det:" + ep->endpointKey;
                synth.kind = std::move(kind);
                synth.label = std::move(label);
                synth.hostId = ep->hostId;
                synth.endpointKey = ep->endpointKey;
                synth.confirmed = defaultConfirmed;
                synth.detected = true;
                workingPorts.push_back(std::move(synth));
                seenEpKeys.insert(ep->endpointKey);
            }
            if (workingPorts.size() > kMaxPortsPerMonitor)
            {
                workingPorts.resize(kMaxPortsPerMonitor);
            }

            size_t liveActiveCount = 0;
            for (auto const& port : workingPorts)
            {
                if (port.endpointKey.has_value() && !port.endpointKey->empty())
                {
                    if (auto const* ep = findLiveEndpoint(*port.endpointKey); ep && ep->descriptor.isActive)
                    {
                        ++liveActiveCount;
                    }
                }
            }

            bool hasValidActiveChoice = false;
            if (activePortId.has_value() && !activePortId->empty())
            {
                for (auto const& ap : workingPorts)
                {
                    if (ap.portId != *activePortId) continue;
                    int32_t const apHostUi = uiHostIdFor(ap.hostId);
                    if (apHostUi < 0) break;
                    if (liveActiveCount > 1u)
                    {
                        Detail::LiveEndpoint const* apEp = (ap.endpointKey.has_value() && !ap.endpointKey->empty())
                            ? findLiveEndpoint(*ap.endpointKey)
                            : nullptr;
                        hasValidActiveChoice = (apEp != nullptr && apEp->descriptor.isActive);
                    }
                    else
                    {
                        hasValidActiveChoice = true;
                    }
                    break;
                }
            }
            bool const needsActiveChoice = (liveActiveCount > 1u && !hasValidActiveChoice);

            std::vector<ResolvedPhysicalPort> resolvedPorts;
            resolvedPorts.reserve(workingPorts.size());
            for (auto const& port : workingPorts)
            {
                int32_t const hostUi = uiHostIdFor(port.hostId);
                Detail::LiveEndpoint const* ep = (port.endpointKey.has_value() && !port.endpointKey->empty())
                    ? findLiveEndpoint(*port.endpointKey)
                    : nullptr;
                bool active = false;
                if (ep != nullptr && !ep->descriptor.isActive)
                {
                    active = false;
                }
                else if (liveActiveCount > 1u)
                {
                    if (hasValidActiveChoice)
                    {
                        active = (port.portId == *activePortId);
                    }
                    else
                    {
                        active = false;
                    }
                }
                else if (liveActiveCount == 1u)
                {
                    active = (ep != nullptr && ep->descriptor.isActive);
                }
                else
                {
                    active = false;
                }
                bool const hasBoundEndpoint = port.endpointKey.has_value() && !port.endpointKey->empty();
                bool const canActivate = (hostUi >= 0) && hasBoundEndpoint;
                resolvedPorts.push_back(ResolvedPhysicalPort{
                    port.portId,
                    stableKey,
                    PeerProtocol::TruncateUtf8CodePointsStrict(port.label, 32),
                    PeerProtocol::NormalizePhysicalPortKind(port.kind),
                    hostUi,
                    port.hostId,
                    port.endpointKey,
                    port.confirmed,
                    active,
                    port.detected,
                    canActivate
                });
            }

            std::string repPnp = rep->normalizedPnp;
            for (auto const* ep : liveEps)
            {
                if (!ep->normalizedPnp.empty()) { repPnp = ep->normalizedPnp; break; }
            }
            int repWeek = 0;
            for (auto const* ep : liveEps)
            {
                if (ep->manufactureWeek > 0) { repWeek = ep->manufactureWeek; break; }
            }
            int repYear = 0;
            for (auto const* ep : liveEps)
            {
                if (ep->manufactureYear > 0) { repYear = ep->manufactureYear; break; }
            }

            bool isHardMatch = (stableKey.rfind("hard:", 0) == 0);
            if (!isHardMatch)
            {
                for (size_t i = 0; i < liveEps.size() && !isHardMatch; ++i)
                {
                    for (size_t j = i + 1; j < liveEps.size(); ++j)
                    {
                        if (liveEps[i]->hostId != liveEps[j]->hostId
                            && Detail::IsHardConfirmedMatch(*liveEps[i], *liveEps[j]))
                        {
                            isHardMatch = true;
                            break;
                        }
                    }
                }
            }

            int repHz = (rep->descriptor.refreshRateHz > 0) ? rep->descriptor.refreshRateHz : 0;
            if (repHz == 0)
            {
                for (auto const* ep : liveEps)
                {
                    if (ep->descriptor.refreshRateHz > 0)
                    {
                        repHz = ep->descriptor.refreshRateHz;
                        break;
                    }
                }
            }

            Detail::LiveEndpoint const* localEp = nullptr;
            bool anyEndpointActive = false;
            bool hasOnlineEndpoint = false;
            for (auto const* ep : liveEps)
            {
                if (ep->isLocal && localEp == nullptr)
                {
                    localEp = ep;
                }
                if (ep->descriptor.isActive)
                {
                    anyEndpointActive = true;
                }
                if (ep->isLocal || peerOnline)
                {
                    hasOnlineEndpoint = true;
                }
            }
            bool const localSoftDisconnected = (localEp != nullptr && !localEp->descriptor.isActive);

            bool activeOnLocal = false;
            bool hasActivePort = false;
            for (auto const& p : resolvedPorts)
            {
                if (p.active)
                {
                    hasActivePort = true;
                    if (p.hostId.has_value() && *p.hostId == localHostId)
                    {
                        activeOnLocal = true;
                    }
                }
            }
            if (!hasActivePort && needsActiveChoice)
            {
                activeOnLocal = (localEp != nullptr && localEp->descriptor.isActive);
            }

            // 主机无关的规范代表名（与 macOS PhysicalTopology.swift 逐条对称，不依赖 isLocal 顺序）
            auto trimAsciiCopy = [](std::string_view s) -> std::string {
                size_t a = 0u;
                while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
                size_t b = s.size();
                while (b > a && (s[b - 1u] == ' ' || s[b - 1u] == '\t' || s[b - 1u] == '\r' || s[b - 1u] == '\n')) --b;
                return std::string(s.substr(a, b - a));
            };
            std::vector<Detail::LiveEndpoint const*> namedEps;
            namedEps.reserve(liveEps.size());
            for (auto const* ep : liveEps)
            {
                if (!trimAsciiCopy(ep->descriptor.name).empty())
                {
                    namedEps.push_back(ep);
                }
            }
            std::sort(namedEps.begin(), namedEps.end(),
                [](Detail::LiveEndpoint const* a, Detail::LiveEndpoint const* b) {
                    return a->endpointKey < b->endpointKey;
                });

            std::string chosenName;
            if (!namedEps.empty())
            {
                struct EpNameParts
                {
                    std::string raw;
                    std::string base;
                    std::string baseLower;
                };
                std::vector<EpNameParts> parts;
                parts.reserve(namedEps.size());
                for (auto const* ep : namedEps)
                {
                    EpNameParts np{};
                    np.raw = trimAsciiCopy(ep->descriptor.name);
                    np.base = StripOsDuplicateOrdinalSuffix(np.raw);
                    np.baseLower = Detail::ToAsciiLower(np.base);
                    parts.push_back(std::move(np));
                }

                bool allSameBase = true;
                for (size_t idx = 1u; idx < parts.size(); ++idx)
                {
                    if (parts[idx].baseLower != parts[0].baseLower)
                    {
                        allSameBase = false;
                        break;
                    }
                }

                if (allSameBase)
                {
                    // 分支 A：全部非空端点共享同一个 baseLower -> 优先取首个 raw == base 的干净原名，否则取首个 base
                    for (auto const& np : parts)
                    {
                        if (np.raw == np.base)
                        {
                            chosenName = np.raw;
                            break;
                        }
                    }
                    if (chosenName.empty())
                    {
                        chosenName = parts.front().base;
                    }
                }
                else
                {
                    // 分支 B：各端点 baseLower 不相同 -> 优先活跃端口绑定端点，否则按 endpointKey 升序首个端点
                    for (auto const& p : resolvedPorts)
                    {
                        if (!p.active || !p.endpointKey.has_value() || p.endpointKey->empty()) continue;
                        if (auto const* activeEp = findLiveEndpoint(*p.endpointKey))
                        {
                            std::string const activeRaw = trimAsciiCopy(activeEp->descriptor.name);
                            if (!activeRaw.empty())
                            {
                                chosenName = StripOsDuplicateOrdinalSuffix(activeRaw);
                                break;
                            }
                        }
                    }
                    if (chosenName.empty())
                    {
                        chosenName = parts.front().base;
                    }
                }
            }
            else
            {
                chosenName = rep->descriptor.name;
            }

            ResolvedPhysicalMonitor mon{};
            mon.stableKey = stableKey;
            mon.groupId = groupId;
            mon.endpointKeys = endpointKeys;
            mon.name = PeerProtocol::TruncateUtf8CodePointsStrict(chosenName, 64);
            mon.pnp = PeerProtocol::TruncateUtf8CodePointsStrict(repPnp, 16);
            mon.week = static_cast<uint32_t>((std::max)(0, repWeek));
            mon.year = static_cast<uint32_t>((std::max)(0, repYear));
            mon.mmW = static_cast<uint32_t>((std::max)(0L, std::lround(rep->descriptor.orientedWidthMm)));
            mon.mmH = static_cast<uint32_t>((std::max)(0L, std::lround(rep->descriptor.orientedHeightMm)));
            mon.pxW = static_cast<uint32_t>((std::max)(0, rep->descriptor.pixelWidth));
            mon.pxH = static_cast<uint32_t>((std::max)(0, rep->descriptor.pixelHeight));
            mon.portrait = rep->isPortrait;
            mon.builtin = rep->descriptor.isBuiltin;
            mon.merged = true;
            mon.isHardMatch = isHardMatch;
            mon.needsActiveChoice = needsActiveChoice;
            mon.suspectGroup = 0u;
            mon.suspectHint.clear();
            mon.ports = std::move(resolvedPorts);
            mon.hz = static_cast<uint32_t>((std::max)(0, repHz));
            mon.localDisplayKey = (localEp != nullptr) ? localEp->descriptor.displayKey : std::string{};
            mon.off = !anyEndpointActive && localSoftDisconnected;
            mon.offline = !hasOnlineEndpoint;
            mon.activeOnLocal = activeOnLocal;
            auto const [hwKind, needsPairing] = evaluateHardwareSwitchCapability(liveEps, rep->descriptor.isBuiltin, activeOnLocal);
            mon.hardwareSwitchKind = hwKind;
            mon.needsSmartPairing = needsPairing;
            mon.remoteLight = -1;
            if (!activeOnLocal && peerOnline)
            {
                // 优先取当前活跃端口绑定的对端端点亮度，否则取任一对端活跃端点亮度
                for (auto const& p : mon.ports)
                {
                    if (!p.active || !p.endpointKey.has_value() || p.endpointKey->empty()) continue;
                    if (auto const* apEp = findLiveEndpoint(*p.endpointKey);
                        apEp && !apEp->isLocal && apEp->descriptor.isActive
                        && apEp->descriptor.brightnessPercent >= 0 && apEp->descriptor.brightnessPercent <= 100)
                    {
                        mon.remoteLight = apEp->descriptor.brightnessPercent;
                        break;
                    }
                }
                if (mon.remoteLight < 0)
                {
                    for (auto const* ep : liveEps)
                    {
                        if (!ep->isLocal && ep->descriptor.isActive
                            && ep->descriptor.brightnessPercent >= 0 && ep->descriptor.brightnessPercent <= 100)
                        {
                            mon.remoteLight = ep->descriptor.brightnessPercent;
                            break;
                        }
                    }
                }
            }
            return mon;
        };

        // 1. Authoritative persisted mergedGroups
        for (auto const& group : config.mergedGroups)
        {
            bool hasUnassignedLive = false;
            for (auto const& epKey : group.endpointKeys)
            {
                if (findLiveEndpoint(epKey) != nullptr && !assignedEndpoints.contains(epKey))
                {
                    hasUnassignedLive = true;
                    break;
                }
            }
            if (!hasUnassignedLive) continue;
            std::string const stableKey = "grp:" + group.groupId;
            if (auto mon = buildMergedMonitor(
                    stableKey,
                    group.groupId,
                    group.endpointKeys,
                    group.ports,
                    group.activePortId,
                    true))
            {
                if (!mon->builtin && group.sharedName
                    && Detail::UniqueSharedGroup(config, group.groupId, mon->endpointKeys))
                {
                    mon->sharedName = PeerProtocol::NormalizeSharedDisplayName(*group.sharedName);
                    if (mon->sharedName) mon->name = *mon->sharedName;
                }
                out.monitors.push_back(std::move(*mon));
                for (auto const& epKey : group.endpointKeys)
                {
                    assignedEndpoints.insert(epKey);
                }
            }
        }

        // 2. Hard Confirmed Match (same smartMonitorId, OR same 7-char pnpId + serialNumber != 0, not in splitPairs)
        std::vector<Detail::LiveEndpoint const*> remainingAfterExplicit;
        for (auto const& ep : orderedEndpoints)
        {
            if (!assignedEndpoints.contains(ep.endpointKey) && !ep.descriptor.isBuiltin)
            {
                remainingAfterExplicit.push_back(&ep);
            }
        }
        std::sort(remainingAfterExplicit.begin(), remainingAfterExplicit.end(),
            [](Detail::LiveEndpoint const* a, Detail::LiveEndpoint const* b) {
                return a->endpointKey < b->endpointKey;
            });

        struct HardCandidate
        {
            Detail::LiveEndpoint const* a{ nullptr };
            Detail::LiveEndpoint const* b{ nullptr };
            std::string pairKey;
        };
        std::vector<HardCandidate> hardCandidates;
        for (size_t i = 0; i < remainingAfterExplicit.size(); ++i)
        {
            auto const* a = remainingAfterExplicit[i];
            for (size_t j = i + 1; j < remainingAfterExplicit.size(); ++j)
            {
                auto const* b = remainingAfterExplicit[j];
                if (a->hostId == b->hostId) continue;
                std::string pairKey = CanonicalSplitPairKey(a->endpointKey, b->endpointKey);
                if (splitPairSet.contains(pairKey)) continue;
                if (Detail::IsHardConfirmedMatch(*a, *b))
                {
                    hardCandidates.push_back(HardCandidate{ a, b, std::move(pairKey) });
                }
            }
        }
        std::sort(hardCandidates.begin(), hardCandidates.end(),
            [](HardCandidate const& lhs, HardCandidate const& rhs) {
                return lhs.pairKey < rhs.pairKey;
            });
        for (auto const& cand : hardCandidates)
        {
            if (assignedEndpoints.contains(cand.a->endpointKey)
                || assignedEndpoints.contains(cand.b->endpointKey))
            {
                continue;
            }
            std::string const stableKey = "hard:" + cand.pairKey;
            std::vector<std::string> eps = { cand.a->endpointKey, cand.b->endpointKey };
            std::sort(eps.begin(), eps.end());
            if (auto mon = buildMergedMonitor(stableKey, stableKey, eps, {}, std::nullopt, true))
            {
                out.monitors.push_back(std::move(*mon));
                assignedEndpoints.insert(cand.a->endpointKey);
                assignedEndpoints.insert(cand.b->endpointKey);
            }
        }

        // 3. Prioritize the exact endpoints of a split over heuristic matching.
        // Never manufacture an endpoint for the missing input: the surviving
        // row can ask for confirmation without gaining any device controls.
        std::unordered_map<std::string, std::pair<uint32_t, std::string>> suspectGroupByEndpoint;
        for (auto const& group : config.pendingSplitGroups)
        {
            if (!Detail::EligiblePending(group, config, out.hosts)) continue;
            auto const& keys = group.endpointKeys;
            if (assignedEndpoints.contains(keys[0]) || assignedEndpoints.contains(keys[1])) continue;
            auto const* a = findLiveEndpoint(keys[0]);
            auto const* b = findLiveEndpoint(keys[1]);
            if ((!a && !b) || (a && a->descriptor.isBuiltin) || (b && b->descriptor.isBuiltin)) continue;
            std::string hint = "此前已合并，拆分后请重新确认";
            if (!a || !b)
            {
                auto const& missing = keys[a ? 1 : 0];
                auto const port = std::find_if(group.ports.begin(), group.ports.end(),
                    [&](auto const& p) { return p.detected && p.endpointKey == missing; });
                if (port == group.ports.end()) continue;
                auto const& host = out.hosts[out.hosts[0].hostId == port->hostId ? 0 : 1];
                hint = "上次连接 · " + PeerProtocol::TruncateUtf8CodePointsStrict(host.name, 18)
                    + " · " + PeerProtocol::TruncateUtf8CodePointsStrict(port->label, 29) + "（当前未上报）";
            }
            auto const id = Detail::PendingSuspectId(group.groupId);
            if (a) suspectGroupByEndpoint[keys[0]] = { id, hint };
            if (b) suspectGroupByEndpoint[keys[1]] = { id, hint };
            ++out.suspectCount;
        }

        // Deterministic 1-to-1 greedy matching for the remaining live endpoints.
        std::vector<Detail::LiveEndpoint const*> remainingForSuspect;
        for (auto const& ep : orderedEndpoints)
        {
            if (!assignedEndpoints.contains(ep.endpointKey) && !ep.descriptor.isBuiltin
                && !suspectGroupByEndpoint.contains(ep.endpointKey))
            {
                remainingForSuspect.push_back(&ep);
            }
        }
        std::sort(remainingForSuspect.begin(), remainingForSuspect.end(),
            [](Detail::LiveEndpoint const* a, Detail::LiveEndpoint const* b) {
                return a->endpointKey < b->endpointKey;
            });

        struct SuspectCandidate
        {
            Detail::LiveEndpoint const* a{ nullptr };
            Detail::LiveEndpoint const* b{ nullptr };
            bool sameOrientation{ false };
            double mmDiff{ 0.0 };
            std::string minEp;
            std::string maxEp;
        };

        std::vector<SuspectCandidate> suspectCandidates;
        for (size_t i = 0; i < remainingForSuspect.size(); ++i)
        {
            auto const* a = remainingForSuspect[i];
            for (size_t j = i + 1; j < remainingForSuspect.size(); ++j)
            {
                auto const* b = remainingForSuspect[j];
                if (a->hostId == b->hostId) continue;
                std::string pairKey = CanonicalSplitPairKey(a->endpointKey, b->endpointKey);
                if (splitPairSet.contains(pairKey)) continue;
                if (a->normalizedPnp.size() != 7u || a->normalizedPnp != b->normalizedPnp) continue;
                if (a->manufactureYear < 1990 || a->manufactureYear > 2245
                    || a->manufactureYear != b->manufactureYear) continue;
                if (a->manufactureWeek < 1 || a->manufactureWeek > 54
                    || a->manufactureWeek != b->manufactureWeek) continue;
                bool const complementary = (a->transport == "dp" && b->transport == "hdmi")
                    || (a->transport == "hdmi" && b->transport == "dp");
                if (!complementary) continue;

                bool const sameOrientation = (a->isPortrait == b->isPortrait);
                double const mmDiff = std::fabs(a->descriptor.orientedWidthMm - b->descriptor.orientedWidthMm)
                    + std::fabs(a->descriptor.orientedHeightMm - b->descriptor.orientedHeightMm);
                std::string const minEp = (a->endpointKey < b->endpointKey) ? a->endpointKey : b->endpointKey;
                std::string const maxEp = (minEp == a->endpointKey) ? b->endpointKey : a->endpointKey;
                suspectCandidates.push_back(SuspectCandidate{
                    a, b, sameOrientation, mmDiff, minEp, maxEp
                });
            }
        }

        std::sort(suspectCandidates.begin(), suspectCandidates.end(),
            [](SuspectCandidate const& lhs, SuspectCandidate const& rhs) {
                if (lhs.sameOrientation != rhs.sameOrientation)
                {
                    return lhs.sameOrientation && !rhs.sameOrientation;
                }
                if (std::fabs(lhs.mmDiff - rhs.mmDiff) > 1e-6)
                {
                    return lhs.mmDiff < rhs.mmDiff;
                }
                if (lhs.minEp != rhs.minEp)
                {
                    return lhs.minEp < rhs.minEp;
                }
                return lhs.maxEp < rhs.maxEp;
            });

        uint32_t nextSuspectGroup = 1u;
        std::unordered_set<std::string> matchedSuspectEndpoints;
        for (auto const& cand : suspectCandidates)
        {
            if (matchedSuspectEndpoints.contains(cand.a->endpointKey)
                || matchedSuspectEndpoints.contains(cand.b->endpointKey))
            {
                continue;
            }
            // "同型号 · <year>W<week> · DP/HDMI"
            std::string hint = "\xE5\x90\x8C\xE5\x9E\x8B\xE5\x8F\xB7 \xC2\xB7 "
                + std::to_string(cand.a->manufactureYear) + "W" + std::to_string(cand.a->manufactureWeek)
                + " \xC2\xB7 DP/HDMI";
            suspectGroupByEndpoint[cand.a->endpointKey] = { nextSuspectGroup, hint };
            suspectGroupByEndpoint[cand.b->endpointKey] = { nextSuspectGroup, hint };
            matchedSuspectEndpoints.insert(cand.a->endpointKey);
            matchedSuspectEndpoints.insert(cand.b->endpointKey);
            ++nextSuspectGroup;
        }
        out.suspectCount += nextSuspectGroup - 1u;

        // 4. Standalone monitors (remaining unassigned endpoints, including builtin & suspected)
        std::unordered_map<std::string, PeerProtocol::PhysicalStandaloneOverride const*> overrideByEp;
        for (auto const& ov : config.standaloneOverrides)
        {
            if (!overrideByEp.contains(ov.endpointKey))
            {
                overrideByEp[ov.endpointKey] = &ov;
            }
        }

        for (auto const& ep : orderedEndpoints)
        {
            if (assignedEndpoints.contains(ep.endpointKey)) continue;
            std::string const stableKey = "ep:" + ep.endpointKey;
            PeerProtocol::PhysicalStandaloneOverride const* ov = nullptr;
            if (auto it = overrideByEp.find(ep.endpointKey); it != overrideByEp.end())
            {
                ov = it->second;
            }

            std::vector<PeerProtocol::PhysicalPortEntry> workingPorts;
            bool hasDetected = false;
            if (ov != nullptr)
            {
                for (auto port : ov->ports)
                {
                    if (port.endpointKey.has_value() && *port.endpointKey == ep.endpointKey)
                    {
                        hasDetected = true;
                        port.detected = true;
                        if (!port.confirmed
                            && !ep.descriptor.isBuiltin
                            && port.portId == ("det:" + ep.endpointKey)
                            && Detail::IsGenericPhysicalPortLabel(port.label))
                        {
                            if (auto anchoredLabel = AnchoredVcp60DefaultPortLabel(ep.descriptor.anchoredVcp60))
                            {
                                port.label = std::move(*anchoredLabel);
                                if (port.kind == "other" || ep.descriptor.anchoredVcp60 == 0x1B)
                                {
                                    port.kind = AnchoredVcp60PortKind(ep.descriptor.anchoredVcp60, port.kind);
                                }
                            }
                        }
                    }
                    workingPorts.push_back(std::move(port));
                }
            }
            if (!hasDetected)
            {
                std::string kind = ep.descriptor.isBuiltin
                    ? "other"
                    : (ep.transport.empty() ? "other" : ep.transport);
                std::string defaultLabel;
                if (ep.descriptor.isBuiltin)
                {
                    defaultLabel = "\xE5\x86\x85\xE7\xBD\xAE"; // 内置
                }
                else if (auto anchoredLabel = AnchoredVcp60DefaultPortLabel(ep.descriptor.anchoredVcp60))
                {
                    defaultLabel = std::move(*anchoredLabel);
                    if (kind == "other" || ep.descriptor.anchoredVcp60 == 0x1B)
                    {
                        kind = AnchoredVcp60PortKind(ep.descriptor.anchoredVcp60, kind);
                    }
                }
                else
                {
                    defaultLabel = PeerProtocol::DefaultPhysicalPortLabel(kind);
                }
                PeerProtocol::PhysicalPortEntry synth{};
                synth.portId = "det:" + ep.endpointKey;
                synth.kind = std::move(kind);
                synth.label = std::move(defaultLabel);
                synth.hostId = ep.hostId;
                synth.endpointKey = ep.endpointKey;
                synth.confirmed = false;
                synth.detected = true;
                workingPorts.insert(workingPorts.begin(), std::move(synth));
            }
            if (workingPorts.size() > kMaxPortsPerMonitor)
            {
                workingPorts.resize(kMaxPortsPerMonitor);
            }

            std::vector<ResolvedPhysicalPort> resolvedPorts;
            resolvedPorts.reserve(workingPorts.size());
            for (auto const& port : workingPorts)
            {
                int32_t const hostUi = uiHostIdFor(port.hostId);
                bool const hasBoundEndpoint = port.endpointKey.has_value() && !port.endpointKey->empty();
                bool active = false;
                if (port.endpointKey.has_value() && *port.endpointKey == ep.endpointKey)
                {
                    active = ep.descriptor.isActive;
                }
                bool const canActivate = (hostUi >= 0) && hasBoundEndpoint && (workingPorts.size() >= 2u || !active);
                resolvedPorts.push_back(ResolvedPhysicalPort{
                    port.portId,
                    stableKey,
                    PeerProtocol::TruncateUtf8CodePointsStrict(port.label, 32),
                    PeerProtocol::NormalizePhysicalPortKind(port.kind),
                    hostUi,
                    port.hostId,
                    port.endpointKey,
                    port.confirmed,
                    active,
                    port.detected,
                    canActivate
                });
            }

            uint32_t suspectGroup = 0u;
            std::string suspectHint;
            if (auto it = suspectGroupByEndpoint.find(ep.endpointKey); it != suspectGroupByEndpoint.end())
            {
                suspectGroup = it->second.first;
                suspectHint = PeerProtocol::TruncateUtf8CodePointsStrict(it->second.second, 64);
            }

            bool activeOnLocal = false;
            for (auto const& p : resolvedPorts)
            {
                if (p.active && p.hostId.has_value() && *p.hostId == localHostId)
                {
                    activeOnLocal = true;
                    break;
                }
            }
            bool const anyEndpointActive = ep.descriptor.isActive;
            bool const localSoftDisconnected = ep.isLocal && !ep.descriptor.isActive;
            bool const hasOnlineEndpoint = ep.isLocal || peerOnline;

            ResolvedPhysicalMonitor mon{};
            mon.stableKey = stableKey;
            mon.groupId = std::nullopt;
            mon.endpointKeys = { ep.endpointKey };
            mon.name = PeerProtocol::TruncateUtf8CodePointsStrict(ep.descriptor.name, 64);
            mon.pnp = PeerProtocol::TruncateUtf8CodePointsStrict(ep.normalizedPnp, 16);
            mon.week = static_cast<uint32_t>((std::max)(0, ep.manufactureWeek));
            mon.year = static_cast<uint32_t>((std::max)(0, ep.manufactureYear));
            mon.mmW = static_cast<uint32_t>((std::max)(0L, std::lround(ep.descriptor.orientedWidthMm)));
            mon.mmH = static_cast<uint32_t>((std::max)(0L, std::lround(ep.descriptor.orientedHeightMm)));
            mon.pxW = static_cast<uint32_t>((std::max)(0, ep.descriptor.pixelWidth));
            mon.pxH = static_cast<uint32_t>((std::max)(0, ep.descriptor.pixelHeight));
            mon.portrait = ep.isPortrait;
            mon.builtin = ep.descriptor.isBuiltin;
            mon.merged = false;
            mon.isHardMatch = false;
            mon.needsActiveChoice = false;
            mon.suspectGroup = suspectGroup;
            mon.suspectHint = std::move(suspectHint);
            mon.ports = std::move(resolvedPorts);
            mon.hz = ep.descriptor.refreshRateHz > 0 ? static_cast<uint32_t>(ep.descriptor.refreshRateHz) : 0u;
            mon.localDisplayKey = ep.isLocal ? ep.descriptor.displayKey : std::string{};
            mon.off = !anyEndpointActive && localSoftDisconnected;
            mon.offline = !hasOnlineEndpoint;
            mon.activeOnLocal = activeOnLocal;
            std::vector<Detail::LiveEndpoint const*> singleEpVec = { &ep };
            auto const [hwKind, needsPairing] = evaluateHardwareSwitchCapability(singleEpVec, ep.descriptor.isBuiltin, activeOnLocal);
            mon.hardwareSwitchKind = hwKind;
            mon.needsSmartPairing = needsPairing;
            mon.remoteLight = (!activeOnLocal && !ep.isLocal && peerOnline && ep.descriptor.isActive
                               && ep.descriptor.brightnessPercent >= 0 && ep.descriptor.brightnessPercent <= 100)
                ? ep.descriptor.brightnessPercent
                : -1;
            out.monitors.push_back(std::move(mon));
            assignedEndpoints.insert(ep.endpointKey);
        }

        // Deterministic monitor ordering:
        // 1) External merged monitors
        // 2) Suspected pairs grouped by suspectGroup
        // 3) Unmerged external monitors
        // 4) Builtin monitors
        std::sort(out.monitors.begin(), out.monitors.end(),
            [](ResolvedPhysicalMonitor const& lhs, ResolvedPhysicalMonitor const& rhs) {
                if (lhs.builtin != rhs.builtin) return !lhs.builtin && rhs.builtin;
                if (lhs.merged != rhs.merged) return lhs.merged && !rhs.merged;
                bool const lhsSuspect = (lhs.suspectGroup > 0u);
                bool const rhsSuspect = (rhs.suspectGroup > 0u);
                if (lhsSuspect != rhsSuspect) return lhsSuspect && !rhsSuspect;
                if (lhs.suspectGroup != rhs.suspectGroup) return lhs.suspectGroup < rhs.suspectGroup;
                return lhs.stableKey < rhs.stableKey;
            });
        if (out.monitors.size() > kMaxMonitors)
        {
            out.monitors.resize(kMaxMonitors);
        }

        // 拓扑级确定性规范命名与编号（在确定性排序及 kMaxMonitors 截断之后执行，与 macOS PhysicalTopology.swift 100% 对称）
        {
            auto trimAsciiCopy = [](std::string_view s) -> std::string {
                size_t a = 0u;
                while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
                size_t b = s.size();
                while (b > a && (s[b - 1u] == ' ' || s[b - 1u] == '\t' || s[b - 1u] == '\r' || s[b - 1u] == '\n')) --b;
                return std::string(s.substr(a, b - a));
            };

            std::map<std::string, std::vector<size_t>> groupIndicesByLowerBase;
            for (size_t idx = 0u; idx < out.monitors.size(); ++idx)
            {
                auto const& mon = out.monitors[idx];
                // Explicit names may contain a deliberate suffix such as "Desk (2)".
                if (mon.builtin || mon.sharedName) continue;
                std::string const raw = trimAsciiCopy(mon.name);
                if (raw.empty()) continue;
                std::string const base = StripOsDuplicateOrdinalSuffix(raw);
                std::string const key = Detail::ToAsciiLower(base);
                groupIndicesByLowerBase[key].push_back(idx);
            }

            for (auto const& [lowerKey, indices] : groupIndicesByLowerBase)
            {
                (void)lowerKey;
                if (indices.empty()) continue;

                std::string displayBase;
                for (size_t idx : indices)
                {
                    std::string const raw = trimAsciiCopy(out.monitors[idx].name);
                    std::string const base = StripOsDuplicateOrdinalSuffix(raw);
                    if (raw == base)
                    {
                        displayBase = raw;
                        break;
                    }
                }
                if (displayBase.empty())
                {
                    displayBase = StripOsDuplicateOrdinalSuffix(trimAsciiCopy(out.monitors[indices[0]].name));
                }

                if (indices.size() >= 2u)
                {
                    for (size_t k = 0u; k < indices.size(); ++k)
                    {
                        std::string const suffix = " (" + std::to_string(k + 1u) + ")";
                        size_t const maxBaseCodePoints = (64u > suffix.size()) ? (64u - suffix.size()) : 0u;
                        out.monitors[indices[k]].name =
                            PeerProtocol::TruncateUtf8CodePointsStrict(displayBase, maxBaseCodePoints) + suffix;
                    }
                }
                else
                {
                    size_t const idx = indices[0];
                    std::string const raw = trimAsciiCopy(out.monitors[idx].name);
                    std::string const base = StripOsDuplicateOrdinalSuffix(raw);
                    if (out.monitors[idx].merged || raw != base)
                    {
                        out.monitors[idx].name = PeerProtocol::TruncateUtf8CodePointsStrict(displayBase, 64);
                    }
                }
            }
        }

        return out;
    }

    // =========================================================================
    // 5. Pure Config Mutations
    // =========================================================================

    inline std::optional<PeerProtocol::PhysicalTopologyConfig> WithSharedDisplayName(
        PeerProtocol::PhysicalTopologyConfig const& cfg, ResolvedPhysicalMonitor const& mon,
        std::string const& name, std::string const& localHostId, int64_t nowMs)
    {
        if (!mon.merged || mon.builtin || !mon.groupId || localHostId.empty()
            || mon.stableKey != "grp:" + *mon.groupId) return std::nullopt;
        auto const normalized = PeerProtocol::NormalizeSharedDisplayName(name);
        if (!normalized) return std::nullopt;
        auto const index = Detail::UniqueSharedGroup(cfg, *mon.groupId, mon.endpointKeys);
        if (!index) return std::nullopt;
        bool local = false;
        for (auto const& key : mon.endpointKeys)
        {
            auto const ep = ParseEndpointKey(key);
            if (!ep) return std::nullopt;
            if (ep->first == localHostId) local = true;
        }
        // The OS may not expose a local handle while the peer owns this panel.
        if (!local && !std::any_of(mon.ports.begin(), mon.ports.end(), [&](auto const& port) {
                return port.confirmed && port.hostId == localHostId;
            })) return std::nullopt;

        if (cfg.mergedGroups[*index].sharedName == normalized) return cfg;
        // Labels have independent clocks. A rename must not win a wiring conflict.
        // Timestamp 1 is reserved for imported legacy aliases.
        auto const last = PeerProtocol::SharedNameTime(cfg.mergedGroups[*index].sharedNameUpdatedAtMs);
        if (last == PeerProtocol::kMaxSharedNameTime || nowMs > PeerProtocol::kMaxSharedNameTime)
            return std::nullopt;
        auto next = cfg;
        auto& group = next.mergedGroups[*index];
        group.sharedName = *normalized;
        group.sharedNameUpdatedAtMs = (std::max)({ int64_t{2}, nowMs, last + 1 });
        return next;
    }

    inline bool PreserveSharedDisplayNames(
        PeerProtocol::PhysicalTopologyConfig const& source, PeerProtocol::PhysicalTopologyConfig& target)
    {
        // Merge per panel even when the two peers have the same wiring revision.
        // std::string compares UTF-8 bytes, giving both peers the same tie-break.
        bool changed = false;
        for (auto& group : target.mergedGroups)
        {
            auto const index = Detail::UniqueSharedGroup(source, group.groupId, group.endpointKeys);
            if (!index || !Detail::UniqueSharedGroup(target, group.groupId, group.endpointKeys)) continue;
            auto const& other = source.mergedGroups[*index];
            if (!other.sharedName) continue;
            auto const name = PeerProtocol::NormalizeSharedDisplayName(*other.sharedName);
            if (!name) continue;
            auto const stamp = PeerProtocol::SharedNameTime(other.sharedNameUpdatedAtMs);
            auto const local = PeerProtocol::SharedNameTime(group.sharedNameUpdatedAtMs);
            if (group.sharedName && (stamp < local || (stamp == local && *name <= *group.sharedName))) continue;
            group.sharedName = *name;
            group.sharedNameUpdatedAtMs = stamp;
            changed = true;
        }
        return changed;
    }

    namespace Detail
    {
        inline PeerProtocol::PhysicalMergedGroup const* PendingSelection(
            uint32_t id, std::vector<ResolvedPhysicalMonitor const*> const& members,
            PeerProtocol::PhysicalTopologyConfig const& cfg, ResolvedPhysicalTopology const& resolved)
        {
            if (members.empty() || members.size() > 2) return nullptr;
            for (auto const& group : cfg.pendingSplitGroups)
            {
                if (PendingSuspectId(group.groupId) != id || !EligiblePending(group, cfg, resolved.hosts)) continue;
                for (auto const* m : members)
                    if (m->endpointKeys.size() != 1 || !Overlaps(group, m->endpointKeys)) return nullptr;
                for (auto const& m : resolved.monitors)
                    if (Overlaps(group, m.endpointKeys) && m.suspectGroup != id) return nullptr;
                return &group;
            }
            return nullptr;
        }

        inline PeerProtocol::PhysicalTopologyConfig FinishMerge(
            std::vector<std::string> endpointKeys, std::vector<PeerProtocol::PhysicalPortEntry> ports,
            std::optional<std::string> activePortId, PeerProtocol::PhysicalTopologyConfig const& config,
            ResolvedPhysicalTopology const& resolved, std::string const& localHostId, int64_t nowMs)
        {
            std::unordered_set<std::string> const epSet(endpointKeys.begin(), endpointKeys.end());
            PeerProtocol::PhysicalTopologyConfig next = config;
            ForgetPending(next, endpointKeys);
            next.standaloneOverrides.erase(
                std::remove_if(next.standaloneOverrides.begin(), next.standaloneOverrides.end(),
                    [&](PeerProtocol::PhysicalStandaloneOverride const& ov) {
                        return epSet.contains(ov.endpointKey);
                    }),
                next.standaloneOverrides.end());
            next.mergedGroups.erase(
                std::remove_if(next.mergedGroups.begin(), next.mergedGroups.end(),
                    [&](PeerProtocol::PhysicalMergedGroup const& g) {
                        for (auto const& ep : g.endpointKeys)
                        {
                            if (epSet.contains(ep)) return true;
                        }
                        return false;
                    }),
                next.mergedGroups.end());

            std::unordered_set<std::string> pairKeysToRemove;
            for (size_t i = 0; i < endpointKeys.size(); ++i)
            {
                for (size_t j = i + 1; j < endpointKeys.size(); ++j)
                {
                    pairKeysToRemove.insert(CanonicalSplitPairKey(endpointKeys[i], endpointKeys[j]));
                }
            }
            next.splitPairs.erase(
                std::remove_if(next.splitPairs.begin(), next.splitPairs.end(),
                    [&](std::string const& sp) { return pairKeysToRemove.contains(sp); }),
                next.splitPairs.end());

            PeerProtocol::PhysicalMergedGroup grp{};
            for (auto const& group : config.pendingSplitGroups)
            {
                if (std::is_permutation(endpointKeys.begin(), endpointKeys.end(),
                                        group.endpointKeys.begin(), group.endpointKeys.end())
                    && EligiblePending(group, config, resolved.hosts))
                {
                    grp.sharedName = group.sharedName;
                    grp.sharedNameUpdatedAtMs = group.sharedNameUpdatedAtMs;
                    // Reconfirming the pair is not an input/OS activation request.
                    activePortId.reset();
                    break;
                }
            }
            grp.groupId = GenerateShortId("grp-", config.revision, nowMs, endpointKeys.front() + "+" + endpointKeys.back());
            grp.endpointKeys = std::move(endpointKeys);
            grp.activePortId = std::move(activePortId);
            grp.ports = std::move(ports);
            next.mergedGroups.push_back(std::move(grp));
            return BumpRevision(std::move(next), localHostId, nowMs);
        }
    }

    inline std::optional<PeerProtocol::PhysicalTopologyConfig> MergeEndpoints(
        std::string const& monitorKeyA,
        std::string const& monitorKeyB,
        PeerProtocol::PhysicalTopologyConfig const& config,
        ResolvedPhysicalTopology const& resolved,
        std::string const& localHostId,
        int64_t nowMs)
    {
        if (monitorKeyA == monitorKeyB) return std::nullopt;
        ResolvedPhysicalMonitor const* monA = nullptr;
        ResolvedPhysicalMonitor const* monB = nullptr;
        for (auto const& m : resolved.monitors)
        {
            if (m.stableKey == monitorKeyA) monA = &m;
            if (m.stableKey == monitorKeyB) monB = &m;
        }
        if (!monA || !monB || monA->merged || monB->merged || monA->builtin || monB->builtin)
        {
            return std::nullopt;
        }
        if ((monA->suspectGroup & monB->suspectGroup & 0x40000000u)
            && monA->suspectGroup != monB->suspectGroup) return std::nullopt;

        std::set<std::string> epSet;
        for (auto const& ep : monA->endpointKeys) epSet.insert(ep);
        for (auto const& ep : monB->endpointKeys) epSet.insert(ep);
        if (epSet.size() < 2u) return std::nullopt;
        std::vector<std::string> endpointKeys(epSet.begin(), epSet.end());

        std::vector<PeerProtocol::PhysicalPortEntry> ports;
        std::unordered_set<std::string> seenPortIds;
        size_t liveActiveCount = 0;
        std::optional<std::string> singleActivePortId;
        auto appendPorts = [&](ResolvedPhysicalMonitor const& m) {
            for (auto const& p : m.ports)
            {
                if (!seenPortIds.insert(p.portId).second) continue;
                if (ports.size() >= kMaxPortsPerMonitor) break;
                if (p.active)
                {
                    ++liveActiveCount;
                    singleActivePortId = p.portId;
                }
                auto entry = Detail::MaterializePort(p);
                entry.confirmed = p.detected ? true : p.confirmed;
                ports.push_back(std::move(entry));
            }
        };
        appendPorts(*monA);
        appendPorts(*monB);

        std::optional<std::string> activePortId;
        if (liveActiveCount == 1u)
        {
            activePortId = std::move(singleActivePortId);
        }

        return Detail::FinishMerge(std::move(endpointKeys), std::move(ports), std::move(activePortId),
                                   config, resolved, localHostId, nowMs);
    }

    inline std::optional<PeerProtocol::PhysicalTopologyConfig> MergeSuspectGroup(
        uint32_t suspectGroupId,
        PeerProtocol::PhysicalTopologyConfig const& config,
        ResolvedPhysicalTopology const& resolved,
        std::string const& localHostId,
        int64_t nowMs)
    {
        if (suspectGroupId == 0u) return std::nullopt;
        std::vector<ResolvedPhysicalMonitor const*> pair;
        for (auto const& m : resolved.monitors)
        {
            if (m.suspectGroup == suspectGroupId && !m.merged && !m.builtin)
            {
                pair.push_back(&m);
            }
        }
        if (suspectGroupId & 0x40000000u)
        {
            auto const* previous = Detail::PendingSelection(suspectGroupId, pair, config, resolved);
            if (!previous) return std::nullopt;
            if (pair.size() == 1u)
            {
                // Reuse only the known pair. An absent endpoint never issues a
                // display activation, even if it used to be the active input.
                auto ports = previous->ports;
                auto const* row = pair.front();
                auto const& liveKey = row->endpointKeys.front();
                auto const live = std::find_if(row->ports.begin(), row->ports.end(),
                    [&](auto const& p) { return p.detected && p.endpointKey == liveKey; });
                auto const saved = std::find_if(ports.begin(), ports.end(),
                    [&](auto const& p) { return p.endpointKey == liveKey; });
                if (live == row->ports.end() || saved == ports.end() || live->hostId != saved->hostId)
                    return std::nullopt;
                saved->label = live->label;
                saved->kind = live->kind;
                return Detail::FinishMerge(previous->endpointKeys, std::move(ports), std::nullopt,
                                           config, resolved, localHostId, nowMs);
            }
        }
        if (pair.size() != 2u) return std::nullopt;
        return MergeEndpoints(pair[0]->stableKey, pair[1]->stableKey, config, resolved, localHostId, nowMs);
    }

    inline std::optional<PeerProtocol::PhysicalTopologyConfig> SplitGroup(
        std::string const& monitorKey,
        PeerProtocol::PhysicalTopologyConfig const& config,
        ResolvedPhysicalTopology const& resolved,
        std::string const& localHostId,
        int64_t nowMs)
    {
        ResolvedPhysicalMonitor const* mon = nullptr;
        for (auto const& m : resolved.monitors)
        {
            if (m.stableKey == monitorKey) { mon = &m; break; }
        }
        if (!mon || !mon->merged || mon->endpointKeys.size() < 2u) return std::nullopt;

        PeerProtocol::PhysicalTopologyConfig next = config;
        std::unordered_set<std::string> epSet(mon->endpointKeys.begin(), mon->endpointKeys.end());
        Detail::ForgetPending(next, mon->endpointKeys);
        if (!mon->isHardMatch && !mon->builtin && mon->groupId && mon->stableKey == "grp:" + *mon->groupId)
        {
            if (auto index = Detail::UniqueSharedGroup(config, *mon->groupId, mon->endpointKeys))
            {
                auto record = config.mergedGroups[*index];
                record.activePortId.reset();
                record.ports.clear();
                for (auto const& key : record.endpointKeys)
                {
                    for (auto const& port : mon->ports)
                        if (port.detected && port.endpointKey == key)
                            record.ports.push_back(Detail::MaterializePort(port));
                }
                if (Detail::CanRestoreSplit(record))
                {
                    // Preserve each endpoint independently. These overrides
                    // cannot control the other host's input while split.
                    std::erase_if(next.standaloneOverrides,
                        [&](auto const& ov) { return epSet.contains(ov.endpointKey); });
                    for (auto const& port : record.ports)
                        next.standaloneOverrides.push_back({ *port.endpointKey, std::nullopt, { port } });
                    next.pendingSplitGroups.push_back(std::move(record));
                    if (next.pendingSplitGroups.size() > PeerProtocol::kMaxPendingSplitGroups)
                        next.pendingSplitGroups.erase(next.pendingSplitGroups.begin(),
                            next.pendingSplitGroups.end() - PeerProtocol::kMaxPendingSplitGroups);
                }
            }
        }
        next.mergedGroups.erase(
            std::remove_if(next.mergedGroups.begin(), next.mergedGroups.end(),
                [&](PeerProtocol::PhysicalMergedGroup const& g) {
                    if (mon->groupId.has_value() && g.groupId == *mon->groupId) return true;
                    for (auto const& ep : g.endpointKeys)
                    {
                        if (epSet.contains(ep)) return true;
                    }
                    return false;
                }),
            next.mergedGroups.end());

        if (mon->isHardMatch)
        {
            auto pairs = next.splitPairs;
            for (size_t i = 0; i < mon->endpointKeys.size(); ++i)
            {
                for (size_t j = i + 1; j < mon->endpointKeys.size(); ++j)
                {
                    pairs.push_back(CanonicalSplitPairKey(mon->endpointKeys[i], mon->endpointKeys[j]));
                }
            }
            next.splitPairs = PeerProtocol::CanonicalizePhysicalSplitPairs(pairs);
        }
        else
        {
            std::unordered_set<std::string> pairKeysToRemove;
            for (size_t i = 0; i < mon->endpointKeys.size(); ++i)
            {
                for (size_t j = i + 1; j < mon->endpointKeys.size(); ++j)
                {
                    pairKeysToRemove.insert(CanonicalSplitPairKey(mon->endpointKeys[i], mon->endpointKeys[j]));
                }
            }
            next.splitPairs.erase(
                std::remove_if(next.splitPairs.begin(), next.splitPairs.end(),
                    [&](std::string const& sp) { return pairKeysToRemove.contains(sp); }),
                next.splitPairs.end());
        }
        return Detail::BumpRevision(std::move(next), localHostId, nowMs);
    }

    inline std::optional<PeerProtocol::PhysicalTopologyConfig> SeparateSuspectGroup(
        uint32_t suspectGroupId,
        PeerProtocol::PhysicalTopologyConfig const& config,
        ResolvedPhysicalTopology const& resolved,
        std::string const& localHostId,
        int64_t nowMs)
    {
        if (suspectGroupId == 0u) return std::nullopt;
        std::vector<ResolvedPhysicalMonitor const*> pair;
        for (auto const& m : resolved.monitors)
        {
            if (m.suspectGroup == suspectGroupId && !m.merged && !m.builtin)
            {
                pair.push_back(&m);
            }
        }
        std::vector<std::string> endpointKeys;
        if (suspectGroupId & 0x40000000u)
        {
            auto const* previous = Detail::PendingSelection(suspectGroupId, pair, config, resolved);
            if (!previous) return std::nullopt;
            endpointKeys = previous->endpointKeys;
        }
        else
        {
            if (pair.size() != 2u) return std::nullopt;
            std::set<std::string> epSet;
            for (auto const* m : pair) epSet.insert(m->endpointKeys.begin(), m->endpointKeys.end());
            if (epSet.size() < 2u) return std::nullopt;
            endpointKeys.assign(epSet.begin(), epSet.end());
        }

        PeerProtocol::PhysicalTopologyConfig next = config;
        Detail::ForgetPending(next, endpointKeys);
        auto pairs = next.splitPairs;
        for (size_t i = 0; i < endpointKeys.size(); ++i)
        {
            for (size_t j = i + 1; j < endpointKeys.size(); ++j)
            {
                pairs.push_back(CanonicalSplitPairKey(endpointKeys[i], endpointKeys[j]));
            }
        }
        next.splitPairs = PeerProtocol::CanonicalizePhysicalSplitPairs(pairs);
        return Detail::BumpRevision(std::move(next), localHostId, nowMs);
    }

    inline std::optional<PeerProtocol::PhysicalTopologyConfig> WirePort(
        std::string const& monitorKey,
        std::string const& portId,
        uint32_t targetHostUiId,
        PeerProtocol::PhysicalTopologyConfig const& config,
        ResolvedPhysicalTopology const& resolved,
        std::string const& localHostId,
        int64_t nowMs)
    {
        ResolvedPhysicalMonitor const* mon = nullptr;
        for (auto const& m : resolved.monitors)
        {
            if (m.stableKey == monitorKey) { mon = &m; break; }
        }
        if (!mon) return std::nullopt;
        bool hasPort = false;
        for (auto const& p : mon->ports)
        {
            if (p.portId == portId) { hasPort = true; break; }
        }
        if (!hasPort) return std::nullopt;

        std::optional<std::string> newHostId;
        bool newConfirmed = false;
        if (targetHostUiId == kUnwireHostValue)
        {
            newHostId = std::nullopt;
            newConfirmed = false;
        }
        else
        {
            ResolvedPhysicalHost const* targetHost = nullptr;
            for (auto const& h : resolved.hosts)
            {
                if (h.id == targetHostUiId) { targetHost = &h; break; }
            }
            if (!targetHost) return std::nullopt;
            newHostId = targetHost->hostId;
            newConfirmed = true;
        }

        PeerProtocol::PhysicalTopologyConfig next = config;
        bool const ok = Detail::MutateMonitorPorts(*mon, next, nowMs,
            [&](std::vector<PeerProtocol::PhysicalPortEntry>& ports, std::optional<std::string>& activePortId) -> bool {
                for (auto& p : ports)
                {
                    if (p.portId == portId)
                    {
                        p.hostId = newHostId;
                        p.confirmed = newConfirmed;
                        if (!newHostId.has_value() && activePortId.has_value() && *activePortId == portId)
                        {
                            activePortId.reset();
                        }
                        return true;
                    }
                }
                return false;
            });
        if (!ok) return std::nullopt;
        return Detail::BumpRevision(std::move(next), localHostId, nowMs);
    }

    inline std::optional<ActivatePortResult> ActivatePort(
        std::string const& monitorKey,
        std::string const& portId,
        PeerProtocol::PhysicalTopologyConfig const& config,
        ResolvedPhysicalTopology const& resolved,
        std::string const& localHostId,
        int64_t nowMs,
        bool manualAttributionOnly = false)
    {
        ResolvedPhysicalMonitor const* mon = nullptr;
        ResolvedPhysicalPort const* port = nullptr;
        for (auto const& m : resolved.monitors)
        {
            if (m.stableKey == monitorKey)
            {
                mon = &m;
                for (auto const& p : m.ports)
                {
                    if (p.portId == portId) { port = &p; break; }
                }
                break;
            }
        }
        if (!mon || !port || port->host < 0 || !port->hostId.has_value()
            || !port->endpointKey.has_value() || port->endpointKey->empty() || !port->canActivate)
        {
            return std::nullopt;
        }

        PeerProtocol::PhysicalTopologyConfig next = config;
        bool const ok = Detail::MutateMonitorPorts(*mon, next, nowMs,
            [&](std::vector<PeerProtocol::PhysicalPortEntry>&, std::optional<std::string>& activePortId) -> bool {
                activePortId = portId;
                return true;
            });
        if (!ok) return std::nullopt;

        ActivatePortResult res{};
        if (mon->merged)
        {
            for (auto const& g : next.mergedGroups)
            {
                bool match = (mon->groupId.has_value() && g.groupId == *mon->groupId);
                if (!match)
                {
                    for (auto const& ep : g.endpointKeys)
                    {
                        if (std::find(mon->endpointKeys.begin(), mon->endpointKeys.end(), ep) != mon->endpointKeys.end())
                        {
                            match = true;
                            break;
                        }
                    }
                }
                if (match)
                {
                    res.materializedGroup = g;
                    break;
                }
            }
        }
        else
        {
            if (port->endpointKey.has_value())
            {
                res.targetStandaloneEndpointKey = *port->endpointKey;
            }
            else if (!mon->endpointKeys.empty())
            {
                res.targetStandaloneEndpointKey = mon->endpointKeys.front();
            }
        }

        res.config = Detail::BumpRevision(std::move(next), localHostId, nowMs, manualAttributionOnly);
        return res;
    }

    inline std::optional<PeerProtocol::PhysicalTopologyConfig> SetPortLabel(
        std::string const& monitorKey,
        std::string const& portId,
        std::string_view label,
        PeerProtocol::PhysicalTopologyConfig const& config,
        ResolvedPhysicalTopology const& resolved,
        std::string const& localHostId,
        int64_t nowMs)
    {
        std::string const trimmed = PeerProtocol::TruncateUtf8CodePointsStrict(
            BleProtocol::Detail::TrimAscii(label), 32);
        if (trimmed.empty()) return std::nullopt;

        ResolvedPhysicalMonitor const* mon = nullptr;
        for (auto const& m : resolved.monitors)
        {
            if (m.stableKey == monitorKey) { mon = &m; break; }
        }
        if (!mon) return std::nullopt;
        bool hasPort = false;
        for (auto const& p : mon->ports)
        {
            if (p.portId == portId) { hasPort = true; break; }
        }
        if (!hasPort) return std::nullopt;

        PeerProtocol::PhysicalTopologyConfig next = config;
        bool const ok = Detail::MutateMonitorPorts(*mon, next, nowMs,
            [&](std::vector<PeerProtocol::PhysicalPortEntry>& ports, std::optional<std::string>&) -> bool {
                for (auto& p : ports)
                {
                    if (p.portId == portId)
                    {
                        p.label = trimmed;
                        return true;
                    }
                }
                return false;
            });
        if (!ok) return std::nullopt;
        return Detail::BumpRevision(std::move(next), localHostId, nowMs);
    }

    inline std::optional<PeerProtocol::PhysicalTopologyConfig> AddManualPort(
        std::string const& monitorKey,
        uint32_t kindCode,
        PeerProtocol::PhysicalTopologyConfig const& config,
        ResolvedPhysicalTopology const& resolved,
        std::string const& localHostId,
        int64_t nowMs)
    {
        auto spec = ManualPortSpec(kindCode);
        if (!spec.has_value()) return std::nullopt;
        ResolvedPhysicalMonitor const* mon = nullptr;
        for (auto const& m : resolved.monitors)
        {
            if (m.stableKey == monitorKey) { mon = &m; break; }
        }
        if (!mon || mon->builtin || mon->ports.size() >= kMaxPortsPerMonitor) return std::nullopt;

        PeerProtocol::PhysicalTopologyConfig next = config;
        bool const ok = Detail::MutateMonitorPorts(*mon, next, nowMs,
            [&](std::vector<PeerProtocol::PhysicalPortEntry>& ports, std::optional<std::string>&) -> bool {
                if (ports.size() >= kMaxPortsPerMonitor) return false;
                PeerProtocol::PhysicalPortEntry entry{};
                entry.portId = Detail::GenerateShortId("man-", config.revision, nowMs, monitorKey + ":" + spec->first);
                entry.kind = spec->first;
                entry.label = spec->second;
                entry.hostId = std::nullopt;
                entry.endpointKey = std::nullopt;
                entry.confirmed = false;
                entry.detected = false;
                ports.push_back(std::move(entry));
                return true;
            });
        if (!ok) return std::nullopt;
        return Detail::BumpRevision(std::move(next), localHostId, nowMs);
    }

    inline std::optional<PeerProtocol::PhysicalTopologyConfig> RemoveManualPort(
        std::string const& monitorKey,
        std::string const& portId,
        PeerProtocol::PhysicalTopologyConfig const& config,
        ResolvedPhysicalTopology const& resolved,
        std::string const& localHostId,
        int64_t nowMs)
    {
        ResolvedPhysicalMonitor const* mon = nullptr;
        ResolvedPhysicalPort const* target = nullptr;
        for (auto const& m : resolved.monitors)
        {
            if (m.stableKey == monitorKey)
            {
                mon = &m;
                for (auto const& p : m.ports)
                {
                    if (p.portId == portId) { target = &p; break; }
                }
                break;
            }
        }
        if (!mon || !target || target->detected) return std::nullopt;

        PeerProtocol::PhysicalTopologyConfig next = config;
        bool const ok = Detail::MutateMonitorPorts(*mon, next, nowMs,
            [&](std::vector<PeerProtocol::PhysicalPortEntry>& ports, std::optional<std::string>& activePortId) -> bool {
                for (auto it = ports.begin(); it != ports.end(); ++it)
                {
                    if (it->portId == portId)
                    {
                        if (it->detected) return false;
                        ports.erase(it);
                        if (activePortId.has_value() && *activePortId == portId)
                        {
                            activePortId.reset();
                        }
                        return true;
                    }
                }
                return false;
            });
        if (!ok) return std::nullopt;
        return Detail::BumpRevision(std::move(next), localHostId, nowMs);
    }

    // =========================================================================
    // 6. Active-Port OS Soft-Disconnect Closed Loop
    // =========================================================================

    inline std::vector<PeerProtocol::PhysicalMergedGroup> ChangedActivePortGroups(
        PeerProtocol::PhysicalTopologyConfig const& prevConfig,
        PeerProtocol::PhysicalTopologyConfig const& nextConfig)
    {
        std::unordered_map<std::string, std::optional<std::string>> oldByGroupId;
        std::map<std::set<std::string>, std::optional<std::string>> oldByEpSet;
        for (auto const& g : prevConfig.mergedGroups)
        {
            oldByGroupId[g.groupId] = g.activePortId;
            oldByEpSet[std::set<std::string>(g.endpointKeys.begin(), g.endpointKeys.end())] = g.activePortId;
        }

        std::vector<PeerProtocol::PhysicalMergedGroup> changed;
        for (auto const& g : nextConfig.mergedGroups)
        {
            if (!g.activePortId.has_value() || g.activePortId->empty()) continue;
            std::optional<std::string> prev;
            if (auto it = oldByGroupId.find(g.groupId); it != oldByGroupId.end())
            {
                prev = it->second;
            }
            else if (auto it2 = oldByEpSet.find(std::set<std::string>(g.endpointKeys.begin(), g.endpointKeys.end()));
                     it2 != oldByEpSet.end())
            {
                prev = it2->second;
            }
            if (prev != g.activePortId)
            {
                changed.push_back(g);
            }
        }
        return changed;
    }

    inline ActivePortOsActions ComputeActivePortOsActions(
        PeerProtocol::PhysicalTopologyConfig const& prevConfig,
        PeerProtocol::PhysicalTopologyConfig const& nextConfig,
        std::string const& localHostId,
        PeerProtocol::PeerHostTopology const& localTopology,
        std::optional<std::string> const& forceGroupId = std::nullopt,
        std::optional<std::string> const& targetStandaloneEndpointKey = std::nullopt)
    {
        std::vector<PeerProtocol::PhysicalMergedGroup> targetGroups;
        if (forceGroupId.has_value() && !forceGroupId->empty())
        {
            for (auto const& g : nextConfig.mergedGroups)
            {
                if (g.groupId == *forceGroupId)
                {
                    targetGroups.push_back(g);
                    break;
                }
            }
        }
        else
        {
            targetGroups = ChangedActivePortGroups(prevConfig, nextConfig);
        }

        std::unordered_map<std::string, PeerProtocol::PeerDisplayDescriptor const*> dispByKey;
        std::unordered_map<std::string, PeerProtocol::PeerDisplayDescriptor const*> dispByLowerKey;
        for (auto const& d : localTopology.displays)
        {
            if (d.displayKey.empty()) continue;
            dispByKey.emplace(d.displayKey, &d);
            dispByLowerKey.emplace(Detail::ToAsciiLower(d.displayKey), &d);
        }

        auto findLocalDisplay = [&](std::string const& key) -> PeerProtocol::PeerDisplayDescriptor const* {
            if (auto it = dispByKey.find(key); it != dispByKey.end()) return it->second;
            if (auto it = dispByLowerKey.find(Detail::ToAsciiLower(key)); it != dispByLowerKey.end()) return it->second;
            return nullptr;
        };

        ActivePortOsActions actions{};
        std::unordered_set<std::string> seenReconnect;
        std::unordered_set<std::string> seenDisconnect;

        for (auto const& group : targetGroups)
        {
            if (!group.activePortId.has_value() || group.activePortId->empty()) continue;
            PeerProtocol::PhysicalPortEntry const* activePort = nullptr;
            for (auto const& p : group.ports)
            {
                if (p.portId == *group.activePortId)
                {
                    activePort = &p;
                    break;
                }
            }
            if (!activePort || !activePort->hostId.has_value() || activePort->hostId->empty()) continue;

            std::set<std::string> localEndpoints;
            for (auto const& ep : group.endpointKeys)
            {
                if (auto parsed = ParseEndpointKey(ep); parsed && parsed->first == localHostId)
                {
                    localEndpoints.insert(ep);
                }
            }
            for (auto const& port : group.ports)
            {
                if (port.endpointKey.has_value())
                {
                    if (auto parsed = ParseEndpointKey(*port.endpointKey); parsed && parsed->first == localHostId)
                    {
                        localEndpoints.insert(*port.endpointKey);
                    }
                }
            }

            for (auto const& ep : localEndpoints)
            {
                auto parsed = ParseEndpointKey(ep);
                if (!parsed) continue;
                auto const* disp = findLocalDisplay(parsed->second);
                if (!disp) continue;

                bool const isTargetPort = (activePort->endpointKey.has_value() && *activePort->endpointKey == ep)
                    || (!activePort->endpointKey.has_value() && *activePort->hostId == localHostId
                        && localEndpoints.size() == 1u);

                if (isTargetPort)
                {
                    if (!disp->isActive && seenReconnect.insert(disp->displayKey).second)
                    {
                        actions.reconnectDisplayKeys.push_back(disp->displayKey);
                    }
                }
                else
                {
                    if (disp->isActive && seenDisconnect.insert(disp->displayKey).second)
                    {
                        actions.disconnectDisplayKeys.push_back(disp->displayKey);
                    }
                }
            }
        }

        if (targetStandaloneEndpointKey.has_value() && !targetStandaloneEndpointKey->empty())
        {
            if (auto parsed = ParseEndpointKey(*targetStandaloneEndpointKey); parsed && parsed->first == localHostId)
            {
                if (auto const* disp = findLocalDisplay(parsed->second); disp && !disp->isActive)
                {
                    if (seenReconnect.insert(disp->displayKey).second)
                    {
                        actions.reconnectDisplayKeys.push_back(disp->displayKey);
                    }
                }
            }
        }

        return actions;
    }

    inline std::optional<ManualDisplayToggleSyncResult> SyncManualDisplayToggle(
        std::string const& localHostId,
        std::string const& displayKey,
        bool enabled,
        PeerProtocol::PhysicalTopologyConfig const& config,
        std::optional<PeerProtocol::PeerHostTopology> const& localTopology,
        std::optional<PeerProtocol::PeerHostTopology> const& peerTopology,
        int64_t nowMs)
    {
        if (localHostId.empty() || displayKey.empty() || config.mergedGroups.empty())
        {
            return std::nullopt;
        }

        std::string const localEp = MakeEndpointKey(localHostId, displayKey);
        std::string const localDisplayKeyLower = Detail::ToAsciiLower(displayKey);

        auto endpointMatchesLocal = [&](std::string_view ep) -> bool {
            if (ep == localEp) return true;
            auto parsed = ParseEndpointKey(ep);
            if (!parsed) return false;
            return parsed->first == localHostId
                && Detail::ToAsciiLower(parsed->second) == localDisplayKeyLower;
        };

        auto isEndpointLiveActiveInTopo = [](
            std::optional<PeerProtocol::PeerHostTopology> const& topoOpt,
            std::string_view hostId,
            std::string_view displayKeyLower) -> std::optional<bool>
        {
            if (!topoOpt.has_value() || topoOpt->hostId != hostId) return std::nullopt;
            for (auto const& d : topoOpt->displays)
            {
                if (Detail::ToAsciiLower(d.displayKey) == displayKeyLower)
                {
                    return d.isActive;
                }
            }
            return std::nullopt;
        };

        auto isEndpointLiveActive = [&](std::string_view epKey) -> bool {
            auto parsed = ParseEndpointKey(epKey);
            if (!parsed) return false;
            std::string const dkLower = Detail::ToAsciiLower(parsed->second);
            if (auto res = isEndpointLiveActiveInTopo(peerTopology, parsed->first, dkLower); res.has_value())
            {
                return *res;
            }
            if (auto res = isEndpointLiveActiveInTopo(localTopology, parsed->first, dkLower); res.has_value())
            {
                return *res;
            }
            return false;
        };

        PeerProtocol::PhysicalTopologyConfig next = config;
        std::vector<PeerProtocol::PhysicalMergedGroup> changedGroups;

        for (auto& group : next.mergedGroups)
        {
            bool groupContainsLocal = false;
            for (auto const& ep : group.endpointKeys)
            {
                if (endpointMatchesLocal(ep))
                {
                    groupContainsLocal = true;
                    break;
                }
            }
            if (!groupContainsLocal)
            {
                for (auto const& p : group.ports)
                {
                    if (p.endpointKey.has_value() && endpointMatchesLocal(*p.endpointKey))
                    {
                        groupContainsLocal = true;
                        break;
                    }
                }
            }
            if (!groupContainsLocal) continue;

            PeerProtocol::PhysicalPortEntry const* localPort = nullptr;
            for (auto const& p : group.ports)
            {
                if (p.endpointKey.has_value() && endpointMatchesLocal(*p.endpointKey))
                {
                    localPort = &p;
                    break;
                }
            }
            if (!localPort)
            {
                PeerProtocol::PhysicalPortEntry const* uniqueHostPort = nullptr;
                size_t hostPortCount = 0;
                for (auto const& p : group.ports)
                {
                    if (p.hostId.has_value() && *p.hostId == localHostId)
                    {
                        uniqueHostPort = &p;
                        ++hostPortCount;
                    }
                }
                if (hostPortCount == 1u)
                {
                    localPort = uniqueHostPort;
                }
            }
            if (!localPort) continue;

            if (enabled)
            {
                if (!group.activePortId.has_value() || *group.activePortId != localPort->portId)
                {
                    group.activePortId = localPort->portId;
                    changedGroups.push_back(group);
                }
            }
            else
            {
                bool const currentIsLocal = group.activePortId.has_value() && *group.activePortId == localPort->portId;
                bool const currentIsUnset = !group.activePortId.has_value() || group.activePortId->empty();
                if (currentIsLocal || currentIsUnset)
                {
                    std::vector<std::string> activeAltPortIds;
                    for (auto const& p : group.ports)
                    {
                        if (p.portId == localPort->portId) continue;
                        if (!p.endpointKey.has_value() || p.endpointKey->empty()) continue;
                        if (isEndpointLiveActive(*p.endpointKey))
                        {
                            activeAltPortIds.push_back(p.portId);
                        }
                    }

                    std::optional<std::string> newActive;
                    if (activeAltPortIds.size() == 1u)
                    {
                        newActive = activeAltPortIds.front();
                    }
                    else
                    {
                        newActive = std::nullopt;
                    }

                    auto const normalizedCurrent = PeerProtocol::NormalizeOptionalTrimmedString(group.activePortId);
                    if (normalizedCurrent != newActive)
                    {
                        group.activePortId = std::move(newActive);
                        changedGroups.push_back(group);
                    }
                }
            }
        }

        if (changedGroups.empty())
        {
            return std::nullopt;
        }

        next = Detail::BumpRevision(std::move(next), localHostId, nowMs);
        return ManualDisplayToggleSyncResult{ std::move(next), std::move(changedGroups) };
    }

    // =========================================================================
    // 7. Hardware Input Mapping & Anti-Headless Rollback / Anti-Ping-Pong Decisions
    // =========================================================================

    inline std::optional<int> ResolveSmartInputSourceId(
        std::string_view portKind,
        std::string_view portLabel,
        uint8_t supportedInputsMask,
        std::optional<int> knownSourceForHost = std::nullopt,
        std::optional<int> excludeSourceId = std::nullopt) noexcept
    {
        auto isSupported = [&](int id) noexcept -> bool {
            return supportedInputsMask == 0u || BleProtocol::IsSourceSupportedByMask(id, supportedInputsMask);
        };

        std::string const labelLower = Detail::ToAsciiLower(BleProtocol::Detail::TrimAscii(portLabel));
        std::string const kindLower = Detail::ToAsciiLower(BleProtocol::Detail::TrimAscii(portKind));

        auto resolveGenericHdmi = [&]() noexcept -> std::optional<int> {
            if (knownSourceForHost.has_value()
                && (*knownSourceForHost == 23 || *knownSourceForHost == 24)
                && isSupported(*knownSourceForHost)
                && (!excludeSourceId.has_value() || *knownSourceForHost != *excludeSourceId))
            {
                return *knownSourceForHost;
            }
            if (excludeSourceId.has_value())
            {
                if (*excludeSourceId == 23 && isSupported(24)) return 24;
                if (*excludeSourceId == 24 && isSupported(23)) return 23;
            }
            if (isSupported(23) && (!excludeSourceId.has_value() || *excludeSourceId != 23)) return 23;
            if (isSupported(24) && (!excludeSourceId.has_value() || *excludeSourceId != 24)) return 24;
            if (isSupported(23)) return 23;
            if (isSupported(24)) return 24;
            return std::nullopt;
        };

        // 1. 优先识别显式带编号或明确接口类型的端口标签
        if (!labelLower.empty())
        {
            if (labelLower.find("hdmi 2") != std::string::npos
                || labelLower.find("hdmi2") != std::string::npos
                || labelLower.find("hdmi-2") != std::string::npos)
            {
                return isSupported(24) ? std::optional<int>(24) : std::nullopt;
            }
            if (labelLower.find("hdmi 1") != std::string::npos
                || labelLower.find("hdmi1") != std::string::npos
                || labelLower.find("hdmi-1") != std::string::npos)
            {
                return isSupported(23) ? std::optional<int>(23) : std::nullopt;
            }
            if (labelLower.find("usb-c") != std::string::npos
                || labelLower.find("usbc") != std::string::npos
                || labelLower.find("type-c") != std::string::npos
                || labelLower.find("typec") != std::string::npos
                || labelLower.find("usb c") != std::string::npos)
            {
                return isSupported(30) ? std::optional<int>(30) : std::nullopt;
            }
            if (labelLower == "dp"
                || labelLower.rfind("dp ", 0) == 0
                || labelLower.rfind("dp1", 0) == 0
                || labelLower.rfind("dp2", 0) == 0
                || labelLower.rfind("dp-", 0) == 0
                || labelLower.find("displayport") != std::string::npos)
            {
                return isSupported(29) ? std::optional<int>(29) : std::nullopt;
            }
            if (labelLower.find("hdmi") != std::string::npos)
            {
                return resolveGenericHdmi();
            }
        }

        // 2. 按端口物理接口种类映射
        if (kindLower == "dp")
        {
            return isSupported(29) ? std::optional<int>(29) : std::nullopt;
        }
        if (kindLower == "usbc")
        {
            return isSupported(30) ? std::optional<int>(30) : std::nullopt;
        }
        if (kindLower == "hdmi")
        {
            return resolveGenericHdmi();
        }

        // 3. 兜底：若目标主机已有明确历史绑定端口且受支持（且非排除的本机自身端口），则沿用该端口
        if (knownSourceForHost.has_value()
            && isSupported(*knownSourceForHost)
            && (!excludeSourceId.has_value() || *knownSourceForHost != *excludeSourceId))
        {
            return *knownSourceForHost;
        }
        return std::nullopt;
    }

    inline std::optional<uint16_t> ResolveDdcInputCode(
        std::string_view portKind,
        std::string_view portLabel,
        std::optional<uint16_t> preferredAnchoredCode = std::nullopt,
        std::optional<uint16_t> excludeLocalCode = std::nullopt) noexcept
    {
        std::string const labelLower = Detail::ToAsciiLower(BleProtocol::Detail::TrimAscii(portLabel));
        std::string const kindLower = Detail::ToAsciiLower(BleProtocol::Detail::TrimAscii(portKind));

        auto codeMatchesKind = [](uint16_t code, std::string_view kind) noexcept -> bool {
            if (kind.empty() || kind == "other") return true;
            if (kind == "dp") return code == 0x0Fu || code == 0x10u;
            if (kind == "hdmi") return code == 0x11u || code == 0x12u || code == 0x13u;
            if (kind == "usbc") return code == 0x1Bu || code == 0x1Au || code == 0xD0u;
            return true;
        };

        // 显式编号标签优先于泛化锚点
        if (!labelLower.empty())
        {
            if (labelLower.find("hdmi 2") != std::string::npos
                || labelLower.find("hdmi2") != std::string::npos
                || labelLower.find("hdmi-2") != std::string::npos)
            {
                return uint16_t{ 0x12u };
            }
            if (labelLower.find("hdmi 1") != std::string::npos
                || labelLower.find("hdmi1") != std::string::npos
                || labelLower.find("hdmi-1") != std::string::npos)
            {
                return uint16_t{ 0x11u };
            }
            if (labelLower.find("dp 2") != std::string::npos
                || labelLower.find("dp2") != std::string::npos
                || labelLower.find("dp-2") != std::string::npos)
            {
                return uint16_t{ 0x10u };
            }
            if (labelLower.find("dp 1") != std::string::npos
                || labelLower.find("dp1") != std::string::npos
                || labelLower.find("dp-1") != std::string::npos)
            {
                return uint16_t{ 0x0Fu };
            }
            if (labelLower.find("usb-c") != std::string::npos
                || labelLower.find("usbc") != std::string::npos
                || labelLower.find("type-c") != std::string::npos
                || labelLower.find("typec") != std::string::npos)
            {
                if (preferredAnchoredCode.has_value()
                    && *preferredAnchoredCode != 0u
                    && codeMatchesKind(*preferredAnchoredCode, "usbc"))
                {
                    return *preferredAnchoredCode;
                }
                return uint16_t{ 0x1Bu };
            }
        }

        if (preferredAnchoredCode.has_value()
            && *preferredAnchoredCode != 0u
            && codeMatchesKind(*preferredAnchoredCode, kindLower)
            && (!excludeLocalCode.has_value() || *preferredAnchoredCode != *excludeLocalCode))
        {
            return *preferredAnchoredCode;
        }

        if (kindLower == "hdmi" || labelLower.find("hdmi") != std::string::npos)
        {
            if (excludeLocalCode.has_value())
            {
                if (*excludeLocalCode == 0x11u) return uint16_t{ 0x12u };
                if (*excludeLocalCode == 0x12u) return uint16_t{ 0x11u };
            }
            return uint16_t{ 0x11u };
        }
        if (kindLower == "dp"
            || labelLower == "dp"
            || labelLower.find("displayport") != std::string::npos)
        {
            if (excludeLocalCode.has_value())
            {
                if (*excludeLocalCode == 0x0Fu) return uint16_t{ 0x10u };
                if (*excludeLocalCode == 0x10u) return uint16_t{ 0x0Fu };
            }
            return uint16_t{ 0x0Fu };
        }
        if (kindLower == "usbc")
        {
            return uint16_t{ 0x1Bu };
        }
        if (preferredAnchoredCode.has_value()
            && *preferredAnchoredCode != 0u
            && (!excludeLocalCode.has_value() || *preferredAnchoredCode != *excludeLocalCode))
        {
            return *preferredAnchoredCode;
        }
        return std::nullopt;
    }

    // 预判纯 OS 软断开是否必然命中 Windows 盒盖单屏防全黑守卫（至少保留 1 块活跃屏幕且绝不断开内置屏）。
    inline bool WillOsSoftDisconnectHitAntiHeadless(
        PeerProtocol::PeerHostTopology const& localTopo,
        ActivePortOsActions const& actions)
    {
        if (actions.disconnectDisplayKeys.empty())
        {
            return false;
        }

        std::unordered_map<std::string, PeerProtocol::PeerDisplayDescriptor const*> dispByLowerKey;
        size_t activeCount = 0u;
        for (auto const& d : localTopo.displays)
        {
            if (d.displayKey.empty()) continue;
            dispByLowerKey.emplace(Detail::ToAsciiLower(d.displayKey), &d);
            if (d.isActive)
            {
                ++activeCount;
            }
        }

        size_t reconnectInactiveCount = 0u;
        std::unordered_set<std::string> seenReconnect;
        for (auto const& rk : actions.reconnectDisplayKeys)
        {
            std::string const lk = Detail::ToAsciiLower(rk);
            if (!seenReconnect.insert(lk).second) continue;
            if (auto it = dispByLowerKey.find(lk); it != dispByLowerKey.end() && !it->second->isActive)
            {
                ++reconnectInactiveCount;
            }
        }

        size_t disconnectActiveCount = 0u;
        std::unordered_set<std::string> seenDisconnect;
        for (auto const& dk : actions.disconnectDisplayKeys)
        {
            std::string const lk = Detail::ToAsciiLower(dk);
            if (!seenDisconnect.insert(lk).second) continue;
            auto it = dispByLowerKey.find(lk);
            if (it == dispByLowerKey.end()) continue;
            if (it->second->isBuiltin)
            {
                return true;
            }
            if (it->second->isActive)
            {
                ++disconnectActiveCount;
            }
        }

        if (disconnectActiveCount == 0u)
        {
            return false;
        }
        size_t const projectedActive = activeCount + reconnectInactiveCount;
        return projectedActive <= disconnectActiveCount;
    }

    // 构造防全黑回滚配置：恢复 prevConfig 活跃端口，但 revision 严格递增于 failedConfig.revision 之上，
    // 确保通过 LWW 权威覆盖对端且杜绝 0x11 乒乓循环。
    inline PeerProtocol::PhysicalTopologyConfig BuildAntiHeadlessRollbackConfig(
        PeerProtocol::PhysicalTopologyConfig const& prevConfig,
        PeerProtocol::PhysicalTopologyConfig const& failedConfig,
        std::string const& localHostId,
        int64_t nowMs)
    {
        PeerProtocol::PhysicalTopologyConfig rollback = prevConfig;
        rollback.revision = (std::max)(prevConfig.revision, failedConfig.revision) + 1ULL;
        rollback.updatedAtMs = (std::max)({ nowMs, prevConfig.updatedAtMs + 1, failedConfig.updatedAtMs + 1 });
        rollback.originHostId = localHostId;
        rollback.manualAttributionOnly = false;
        return rollback;
    }

    // 已通过 ShouldAcceptPhysicalTopology 严格 LWW 校验（重复回声包与陈旧包已被拦截）后，
    // 允许 >= 以支持双端同 revision 并发修改时由 LWW 决胜方触发活跃端口调和（与 macOS PeerLinkController 严格对称）。
    inline constexpr bool ShouldReconcileIncomingTopologyRevision(
        uint64_t incomingRevision,
        uint64_t lastReconciledRevision) noexcept
    {
        return incomingRevision >= lastReconciledRevision;
    }

    struct ActivatePortReconcileDecision
    {
        bool shouldRollback{ false };
        bool shouldReturnProtected{ false };
        uint64_t nextLastReconciledRevision{ 0u };
        std::optional<PeerProtocol::PhysicalTopologyConfig> rollbackConfig;

        bool operator==(ActivatePortReconcileDecision const&) const = default;
    };

    // 绝对红线：是否允许在物理拓扑切源调和阶段执行 OS 软断开（disable / SoftDisconnect）。
    // - 纯手动归属校正（isManualAttributionOnly == true）：永远禁止；
    // - 本机发起（isLocalInitiated == true）：仅当硬件切源已确认成功（hardwareSwitched == true）时允许；
    // - 远端发起（isLocalInitiated == false，收到 0x11 调和）：仅当 switchKind == Smart 时允许；
    //   对于 Ddc / PeerDdc / None 一律返回 false（普通 DDC 屏绝不在 0x11 内抢先软断开，
    //   必须保持活跃以接收紧随其后的 0x12，待 0x12 I2C 写完并回发 0x13(ok: true) 后再软断开）。
    inline constexpr bool CanExecuteOsSoftDisconnectForSwitch(
        bool hardwareSwitched,
        bool isLocalInitiated,
        HardwareSwitchKind switchKind,
        bool isManualAttributionOnly) noexcept
    {
        if (isManualAttributionOnly)
        {
            return false;
        }
        if (isLocalInitiated)
        {
            return hardwareSwitched;
        }
        return switchKind == HardwareSwitchKind::Smart;
    }

    // 纯函数判定：信号源切换永不因单屏防全黑保护（osSoftDisconnectProtected / anti-headless）
    // 拒绝或构造回滚配置；底层静默跳过 0-屏 OS 软断开，活跃端口与跨机归属照常生效。
    // 保留全部形参以维持源码向后兼容。
    inline ActivatePortReconcileDecision EvaluateActivatePortGuardAndRollback(
        PeerProtocol::PhysicalTopologyConfig const& prevConfig,
        PeerProtocol::PhysicalTopologyConfig const& nextConfig,
        std::string const& localHostId,
        int64_t nowMs,
        bool hardwareSwitched,
        bool osSoftDisconnectProtected,
        bool isLocalInitiated,
        uint64_t lastReconciledRevision)
    {
        (void)prevConfig;
        (void)localHostId;
        (void)nowMs;
        (void)hardwareSwitched;
        (void)osSoftDisconnectProtected;
        (void)isLocalInitiated;
        ActivatePortReconcileDecision decision{};
        decision.shouldRollback = false;
        decision.shouldReturnProtected = false;
        decision.nextLastReconciledRevision = (std::max)(lastReconciledRevision, nextConfig.revision);
        decision.rollbackConfig = std::nullopt;
        return decision;
    }
} // namespace PhysicalTopology
