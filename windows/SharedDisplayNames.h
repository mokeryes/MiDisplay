#pragma once

#include "PhysicalTopology.h"

namespace PhysicalTopology
{
    // Upgrade Windows aliases only for an unambiguous, already paired panel.
    // Leave the original alias map intact for standalone displays and rollback.
    inline std::optional<PeerProtocol::PhysicalTopologyConfig> ImportLegacyDisplayNames(
        PeerProtocol::PhysicalTopologyConfig const& cfg,
        std::unordered_map<std::string, std::string> const& aliases,
        std::string const& localHostId, std::string const& peerHostId)
    {
        if (aliases.empty() || localHostId.empty() || peerHostId.empty() || localHostId == peerHostId)
            return std::nullopt;
        auto next = cfg;
        bool changed = false;
        for (auto& group : next.mergedGroups)
        {
            if (group.sharedName || group.endpointKeys.size() != 2
                || !Detail::UniqueSharedGroup(cfg, group.groupId, group.endpointKeys)) continue;
            auto local = ParseEndpointKey(group.endpointKeys[0]);
            auto peer = ParseEndpointKey(group.endpointKeys[1]);
            if (!local || !peer) continue;
            if (peer->first == localHostId) std::swap(local, peer);
            if (local->first != localHostId || peer->first != peerHostId) continue;
            auto const key = Detail::ToAsciiLower(local->second);
            if (key == "builtin" || key.starts_with("topology:")
                || Detail::ToAsciiLower(peer->second) == "builtin") continue;

            // Two Windows paths that differ only by case identify the same output.
            size_t matches = 0;
            for (auto const& candidate : cfg.mergedGroups)
                for (auto const& endpoint : candidate.endpointKeys)
                    if (auto ep = ParseEndpointKey(endpoint); ep && ep->first == localHostId
                        && Detail::ToAsciiLower(ep->second) == key) ++matches;
            if (matches != 1) continue;

            auto alias = aliases.find("topology:grp:" + group.groupId);
            if (alias == aliases.end())
            {
                for (auto it = aliases.begin(); it != aliases.end(); ++it)
                {
                    if (Detail::ToAsciiLower(it->first) != key) continue;
                    if (alias != aliases.end() && alias->second != it->second)
                    {
                        alias = aliases.end();
                        break;
                    }
                    alias = it;
                }
            }
            if (alias == aliases.end()) continue;
            auto const name = PeerProtocol::NormalizeSharedDisplayName(alias->second);
            if (!name || std::any_of(next.mergedGroups.begin(), next.mergedGroups.end(),
                [&](auto const& other) { return other.sharedName == name; })) continue;
            group.sharedName = name;
            // Imported labels must lose to any deliberate rename on either peer.
            group.sharedNameUpdatedAtMs = 1;
            changed = true;
        }
        if (!changed) return std::nullopt;
        return next;
    }

    inline PeerProtocol::UnifiedWorkspaceLayout NamesOnlyMessage(
        PeerProtocol::PhysicalTopologyConfig const& cfg, std::string const& localHostId)
    {
        PeerProtocol::UnifiedWorkspaceLayout wire;
        wire.updatedByHostId = localHostId;
        wire.sharedNamesOnly = true;
        wire.physicalTopology = cfg;
        return wire;
    }
}
