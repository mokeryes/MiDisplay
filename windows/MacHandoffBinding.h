#pragma once

#include "BleProtocol.h"
#include "MacHandoff.h"
#include "PhysicalTopology.h"

namespace MacHandoff
{
    // Compare configured identities, not just the transport that happens to be
    // online. A fallback must never end up addressing the other display.
    struct ControlIdentity
    {
        std::string bleId, bleAddress;
        std::wstring adbAddress;

        bool operator==(ControlIdentity const&) const = default;
        bool Overlaps(ControlIdentity const& other) const
        {
            return (!bleId.empty() && bleId == other.bleId)
                || (!bleAddress.empty() && bleAddress == other.bleAddress)
                || (!adbAddress.empty() && adbAddress == other.adbAddress);
        }
    };

    struct ControlLinks
    {
        bool bluetooth{}, adb{};
        bool Online() const { return bluetooth || adb; }
    };

    // Shared by the advertised catalog and both sides of a handoff. A BLE
    // profile must be authenticated, not merely enabled or still connecting.
    template<class Profile>
    ControlLinks Reachable(Profile const& profile, bool bleReady, bool adbOnline)
    {
        return { bleReady && profile.HasValidBle(), adbOnline && profile.HasValidAdb() };
    }

    template<class Profile>
    ControlIdentity Identity(Profile const& profile)
    {
        ControlIdentity id;
        if (profile.HasValidBle())
        {
            id.bleId = BleProtocol::NormalizeDeviceId(profile.bleDeviceId).value_or("");
            id.bleAddress = BleProtocol::NormalizeBluetoothAddress(profile.bleAddress);
        }
        if (profile.HasValidAdb()) id.adbAddress = *profile.NormalizedAdbAddress();
        return id;
    }

    inline bool HasHandoffEndpoint(std::vector<std::string> const& endpoints,
                                   std::string const& hostId, std::string const& displayKey)
    {
        if (displayKey.empty() || hostId.empty()) return false;
        auto const key = PhysicalTopology::Detail::ToAsciiLower(displayKey);
        return std::any_of(endpoints.begin(), endpoints.end(), [&](auto const& raw) {
            auto const ep = PhysicalTopology::ParseEndpointKey(raw);
            return ep && ep->first == hostId && PhysicalTopology::Detail::ToAsciiLower(ep->second) == key;
        });
    }

    inline int HandoffInput(std::string_view kind, std::string_view label, uint8_t mask, int known = 0)
    {
        return SourceForPort(kind, label, BleProtocol::IsSourceSupportedByMask(23, mask),
                             BleProtocol::IsSourceSupportedByMask(24, mask), known);
    }

    // Missing binding (empty string) is allowed for an explicitly selected
    // unmerged target, never for the screen whose working input is to be held.
    // Ambiguous or conflicting evidence (nullopt) always aborts preflight.
    inline std::optional<std::string> MacEndpoint(
        PeerProtocol::PhysicalTopologyConfig const& config, std::string const& localHost,
        std::string const& localKey, std::string const& peer, uint8_t mask, Plan const& plan, bool target)
    {
        PeerProtocol::PhysicalMergedGroup const* group = nullptr;
        for (auto const& g : config.mergedGroups)
        {
            if (!HasHandoffEndpoint(g.endpointKeys, localHost, localKey)) continue;
            if (group) return std::nullopt;
            group = &g;
        }
        bool const proxy = plan.holderSource != 0;
        int const input = target ? plan.target : plan.holderSource;
        if (proxy && (localKey.empty() || peer.empty() || localHost.empty() || localHost == peer
            || !BleProtocol::IsSourceSupportedByMask(input, mask) || (!target && !group))) return std::nullopt;
        if (!group) return std::string{};
        if (proxy && !target)
        {
            // Both sides of the working screen must be confirmed. A matching
            // name, half-persisted pair or old standalone port is insufficient.
            if (group->endpointKeys.size() != 2 || !std::any_of(group->ports.begin(), group->ports.end(),
                    [&](auto const& p) {
                        if (!p.confirmed || p.hostId != localHost || !p.endpointKey) return false;
                        auto ep = PhysicalTopology::ParseEndpointKey(*p.endpointKey);
                        return ep && ep->first == localHost && PhysicalTopology::Detail::ToAsciiLower(ep->second)
                            == PhysicalTopology::Detail::ToAsciiLower(localKey);
                    })) return std::nullopt;
        }

        bool const wantDp = IsDp(plan.target) == target;
        std::string resolved;
        for (auto const& port : group->ports)
        {
            if (!port.confirmed || port.hostId != peer) continue;
            auto ep = port.endpointKey ? PhysicalTopology::ParseEndpointKey(*port.endpointKey) : std::nullopt;
            if (!ep || ep->first != peer || ep->second.empty()
                || (wantDp ? (port.kind != "dp" && port.kind != "usbc") : port.kind != "hdmi"))
            {
                if (proxy) return std::nullopt;
                continue;
            }
            if (!resolved.empty()) return std::nullopt;
            if (proxy && (!HasHandoffEndpoint(group->endpointKeys, peer, ep->second)
                || HandoffInput(port.kind, port.label, mask, input) != input)) return std::nullopt;
            resolved = PhysicalTopology::Detail::ToAsciiLower(ep->second);
        }
        if (proxy && resolved.empty()) return std::nullopt;
        return resolved;
    }
}
