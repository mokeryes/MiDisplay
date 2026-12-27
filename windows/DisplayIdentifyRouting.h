#pragma once

#include "PhysicalTopology.h"

namespace DisplayIdentify
{
    using PhysicalTopology::ResolvedPhysicalMonitor;
    using PhysicalTopology::ResolvedPhysicalTopology;
    using PeerProtocol::PeerHostTopology;

    inline bool Participates(ResolvedPhysicalMonitor const& monitor, std::string const& host)
    {
        if (host.empty()) return false;
        for (auto const& key : monitor.endpointKeys)
            if (auto ep = PhysicalTopology::ParseEndpointKey(key); ep && ep->first == host) return true;
        for (auto const& port : monitor.ports)
            if (port.confirmed && port.hostId == host) return true;
        return false;
    }

    // An inactive sender can still be wired to the display. Only a single active
    // external destination on the receiving host proves where to draw the HUD.
    inline std::optional<std::string> Destination(
        ResolvedPhysicalMonitor const& monitor, std::string const& sender, PeerHostTopology const& receiver)
    {
        if (monitor.builtin || receiver.hostId.empty() || sender == receiver.hostId
            || !Participates(monitor, sender)) return std::nullopt;
        std::unordered_set<std::string> keys;
        auto add = [&](std::string const& key) {
            if (auto ep = PhysicalTopology::ParseEndpointKey(key); ep && ep->first == receiver.hostId)
                keys.insert(ep->second);
        };
        for (auto const& key : monitor.endpointKeys) add(key);
        for (auto const& port : monitor.ports)
            if (port.confirmed && port.hostId == receiver.hostId && port.endpointKey) add(*port.endpointKey);
        std::optional<std::string> match;
        for (auto const& display : receiver.displays)
        {
            if (!display.isActive || display.isBuiltin || !keys.contains(display.displayKey)) continue;
            if (match) return std::nullopt;
            match = display.displayKey;
        }
        if (match && std::count_if(receiver.displays.begin(), receiver.displays.end(),
            [&](auto const& display) { return display.displayKey == *match; }) != 1) return std::nullopt;
        return match;
    }

    struct Selection
    {
        std::string monitorKey; // Physical topology identity; may lack an active local display.
        std::string screenKey;  // Local OS display key when known.
        bool builtin{};
        uint32_t number{};
        std::string name;
    };

    struct Batch
    {
        std::vector<Target> local;
        std::vector<Target> remote;
        bool peerRequired{};
        bool missingPeerTarget{};

        std::string Result(bool shown, bool sent) const
        {
            if (missingPeerTarget || (peerRequired && !sent)) return "identifyPeerUnavailable";
            return shown || sent ? "ok" : "denied";
        }
    };

    inline Batch Outgoing(std::vector<Selection> const& labels, ResolvedPhysicalTopology const& resolved,
        PeerHostTopology const& local, PeerHostTopology const* peer)
    {
        Batch result;
        std::unordered_set<uint32_t> used;
        for (auto const& label : labels)
        {
            used.insert(label.number);
            auto const& monitors = resolved.monitors;
            auto monitor = std::find_if(monitors.begin(), monitors.end(), [&](auto const& candidate) {
                return !label.monitorKey.empty() && candidate.stableKey == label.monitorKey;
            });
            if (!label.monitorKey.empty() && (monitor == monitors.end() || !Participates(*monitor, local.hostId)))
                continue;
            auto key = label.screenKey;
            if (monitor != monitors.end())
            {
                if (!key.empty() && key != monitor->localDisplayKey) continue;
                key = monitor->localDisplayKey;
                // Relaying an uncertain source is best-effort. Warn only when a
                // known active input needs this particular card on the peer.
                auto const activePeer = std::find_if(monitor->ports.begin(), monitor->ports.end(), [&](auto const& port) {
                    return !monitor->builtin && port.active && port.hostId && !port.hostId->empty()
                        && *port.hostId != local.hostId;
                });
                bool const required = activePeer != monitor->ports.end();
                std::optional<std::string> dest;
                if (peer && peer->supportsDisplayIdentify && (!required || activePeer->hostId == peer->hostId))
                    dest = Destination(*monitor, local.hostId, *peer);
                if (dest) result.remote.push_back({*dest, label.number, label.name});
                if (required) result.peerRequired = true;
                if (required && !dest) result.missingPeerTarget = true;
            }
            if (key.empty() && label.monitorKey.empty() && label.builtin)
            {
                for (auto const& display : local.displays)
                {
                    if (!display.isBuiltin || !display.isActive) continue;
                    if (!key.empty()) { key.clear(); break; }
                    key = display.displayKey;
                }
            }
            if (key.empty()) continue;
            for (auto const& display : local.displays)
            {
                if (display.displayKey == key && display.isActive)
                    result.local.push_back({key, label.number, label.name});
            }
        }
        // A just-attached screen may not yet have a GPUI/topology handle.
        // It gets a free local number only, never a guessed remote match.
        for (auto const& display : local.displays)
        {
            if (!display.isActive || !ValidText(display.displayKey, 512u)
                || std::any_of(result.local.begin(), result.local.end(), [&](auto const& target) {
                    return target.displayKey == display.displayKey;
                })) continue;
            uint32_t number = 1;
            while (number <= kMaxTargets && used.contains(number)) ++number;
            if (number > kMaxTargets) break;
            used.insert(number);
            result.local.push_back({display.displayKey, number, ValidText(display.name, 256u) ? display.name : "显示器"});
        }
        if (!PeerProtocol::ValidDisplayIdentify(result.local)) result.local.clear();
        if (!PeerProtocol::ValidDisplayIdentify(result.remote)) result.remote.clear();
        return result;
    }

    inline std::vector<Target> Incoming(std::vector<Target> const& targets, ResolvedPhysicalTopology const& resolved,
        std::string const& sender, PeerHostTopology const& local)
    {
        std::unordered_map<std::string, unsigned> matches;
        for (auto const& monitor : resolved.monitors)
            if (auto key = Destination(monitor, sender, local)) ++matches[*key];
        std::vector<Target> result;
        for (auto const& target : targets)
            if (matches[target.displayKey] == 1u) result.push_back(target);
        return result;
    }
}
