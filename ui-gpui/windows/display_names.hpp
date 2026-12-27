#pragma once

#include "../../windows/DisplayIdentifyRouting.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace MiDisplay::GpuiIpc
{
inline constexpr size_t kDisplayNameMaxCodePoints = 16u;
inline constexpr uint32_t kTopologyRenameFlag = 0x80000000u;

// Both the Win32 prompt and the tray receive UTF-8. Count scalar values, not
// UTF-16 edit-control units, so supplementary characters fit on either path.
inline std::optional<std::string> NormalizeDisplayName(std::string_view text)
{
    constexpr std::string_view spaces = " \t\r\n";
    auto const first = text.find_first_not_of(spaces);
    if (first == text.npos) return std::nullopt;
    text = text.substr(first, text.find_last_not_of(spaces) - first + 1u);
    if (!DisplayIdentify::ValidText(text, kDisplayNameMaxCodePoints * 4u) || text.find_first_of("<>&\"'") != text.npos)
        return std::nullopt;
    size_t count = 0u;
    for (unsigned char ch : text)
    {
        if ((ch & 0xc0u) != 0x80u && ++count > kDisplayNameMaxCodePoints) return std::nullopt;
    }
    return std::string(text);
}

// The OS can temporarily drop the local handle when the peer owns the input.
// A confirmed cable proves participation but does not, by itself, identify a
// local hardware key. Never infer one from a model name or a peer display key.
inline std::string SingleLocalDisplayKey(
    PhysicalTopology::ResolvedPhysicalMonitor const& monitor, std::string const& host)
{
    std::string key = monitor.localDisplayKey;
    bool ambiguous = false;
    auto check = [&](std::string const& endpoint) {
        auto parsed = PhysicalTopology::ParseEndpointKey(endpoint);
        if (!parsed || parsed->first != host) return;
        if (key.empty()) key = parsed->second;
        else if (PhysicalTopology::Detail::ToAsciiLower(key) != PhysicalTopology::Detail::ToAsciiLower(parsed->second))
            ambiguous = true;
    };
    for (auto const& endpoint : monitor.endpointKeys) check(endpoint);
    for (auto const& port : monitor.ports)
        if (port.confirmed && port.hostId == host && port.endpointKey) check(*port.endpointKey);
    return ambiguous ? std::string{} : key;
}

struct DisplayAliasTarget
{
    std::string topologyKey;
    std::string localKey;

    void Set(std::unordered_map<std::string, std::string>& aliases, std::string const& name) const
    {
        if (!topologyKey.empty()) aliases.erase(topologyKey);
        if (localKey.empty())
        {
            if (!topologyKey.empty()) aliases[topologyKey] = name;
            return;
        }
        // Windows display paths are case insensitive. Do not leave a previous
        // spelling in the alias map where hash iteration could select it again.
        auto const folded = PhysicalTopology::Detail::ToAsciiLower(localKey);
        std::erase_if(aliases, [&](auto const& item) {
            return !item.first.starts_with("topology:") && PhysicalTopology::Detail::ToAsciiLower(item.first) == folded;
        });
        aliases[localKey] = name;
    }
};

inline std::optional<DisplayAliasTarget> DetachedRenameTarget(
    uint32_t handle, std::unordered_map<uint32_t, std::string> const& monitorKeys,
    std::unordered_map<uint32_t, uint32_t> const& screenKeys,
    PhysicalTopology::ResolvedPhysicalTopology const& resolved, std::string const& host)
{
    auto const id = handle & ~kTopologyRenameFlag;
    auto const key = monitorKeys.find(id);
    auto const screen = screenKeys.find(id);
    if (!(handle & kTopologyRenameFlag) || !id || key == monitorKeys.end() || key->second.empty()
        || screen == screenKeys.end() || screen->second != 0u) return std::nullopt;
    PhysicalTopology::ResolvedPhysicalMonitor const* match = nullptr;
    for (auto const& monitor : resolved.monitors)
    {
        if (monitor.stableKey != key->second) continue;
        if (match || monitor.builtin || !DisplayIdentify::Participates(monitor, host)) return std::nullopt;
        match = &monitor;
    }
    if (!match) return std::nullopt;
    auto localKey = SingleLocalDisplayKey(*match, host);
    auto const folded = PhysicalTopology::Detail::ToAsciiLower(localKey);
    if (folded == "builtin" || folded.starts_with("topology:")) return std::nullopt;
    if (!localKey.empty())
    {
        for (auto const& other : resolved.monitors)
        {
            if (&other != match && PhysicalTopology::Detail::ToAsciiLower(SingleLocalDisplayKey(other, host)) == folded)
                return std::nullopt;
        }
    }
    return DisplayAliasTarget{"topology:" + key->second, localKey};
}

// Per-snapshot display labels. Never write labels back to physical identity,
// peer descriptors, or the geometry history maintained by ArrangementController.
class DisplayNameOverrides
{
public:
    explicit DisplayNameOverrides(std::string const& localHostId) : host_(localHostId), localPrefix_(localHostId + "|") {}

    void Add(std::string const& displayKey, std::string const& name)
    {
        if (displayKey.empty() || name.empty()) return;
        if (displayKey.starts_with("topology:")) topology_.try_emplace(displayKey, name);
        else local_.try_emplace(FoldKey(displayKey), name);
    }

    void Bind(PhysicalTopology::ResolvedPhysicalMonitor const& monitor)
    {
        if (monitor.builtin || (local_.empty() && topology_.empty())
            || !DisplayIdentify::Participates(monitor, host_)) return;
        std::string label;
        if (auto fallback = topology_.find("topology:" + monitor.stableKey); fallback != topology_.end())
            label = fallback->second;
        else if (auto it = local_.find(FoldKey(SingleLocalDisplayKey(monitor, host_))); it != local_.end())
            label = it->second;
        if (label.empty()) return;
        for (auto const& endpoint : monitor.endpointKeys) labels_[endpoint] = label;
        if (!monitor.localDisplayKey.empty()) local_[FoldKey(monitor.localDisplayKey)] = label;
    }

    std::string const* FindLocal(std::string const& key) const
    {
        auto it = local_.find(FoldKey(key));
        return it == local_.end() ? nullptr : &it->second;
    }

    std::string MonitorName(std::vector<std::string> const& endpoints, bool builtin, std::string const& canonical)
    {
        if (local_.empty() && labels_.empty()) return canonical;
        for (auto const& endpoint : endpoints)
        {
            std::string name;
            if (auto it = labels_.find(endpoint); it != labels_.end()) name = it->second;
            else if (endpoint.starts_with(localPrefix_))
            {
                auto const key = builtin ? "builtin" : endpoint.substr(localPrefix_.size());
                auto alias = FindLocal(key);
                // TrayProtocol slots store at most 95 ASCII key bytes.
                if (!alias && key.size() > 95u) alias = FindLocal(key.substr(0u, 95u));
                if (alias) name = *alias;
            }
            if (name.empty()) continue;
            // Preserve the topology's deterministic duplicate ordinal, if any.
            bool const numbered = PhysicalTopology::StripOsDuplicateOrdinalSuffix(canonical) == name;
            auto const& label = numbered ? canonical : name;
            for (auto const& member : endpoints) labels_[member] = label;
            return label;
        }
        return canonical;
    }

    void ApplyToTile(std::string const& endpoint, std::string& name) const
    {
        if (auto it = labels_.find(endpoint); it != labels_.end()) name = it->second;
        else if (!local_.empty() && endpoint.starts_with(localPrefix_))
        {
            // A layout can arrive before its physical topology.
            auto const alias = local_.find(FoldKey(endpoint.substr(localPrefix_.size())));
            if (alias != local_.end()) name = alias->second;
        }
    }

private:
    static std::string FoldKey(std::string_view key)
    {
        return PhysicalTopology::Detail::ToAsciiLower(key);
    }

    std::string host_;
    std::string localPrefix_;
    std::unordered_map<std::string, std::string> topology_;
    std::unordered_map<std::string, std::string> local_;
    std::unordered_map<std::string, std::string> labels_;
};
} // namespace MiDisplay::GpuiIpc
