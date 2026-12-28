#include "DisplayIdentifyRouting.h"
#include "PeerLayout.h"

#include <cassert>
#include <cstdio>

namespace
{
using namespace PhysicalTopology;
using PeerProtocol::PeerDisplayDescriptor;
using PeerProtocol::PeerHostTopology;
using PeerProtocol::PhysicalTopologyConfig;

PeerDisplayDescriptor Panel(std::string key, std::string transport)
{
    PeerDisplayDescriptor d;
    d.displayKey = key;
    d.name = "Mi Monitor";
    d.pnpId = "XMI27B3";
    d.manufactureYear = 2025;
    d.manufactureWeek = 19;
    d.transportFamily = transport;
    d.orientedWidthMm = 597;
    d.orientedHeightMm = 336;
    d.anchoredVcp60 = transport == "hdmi" ? 0x11 : 0x0f;
    d.isActive = transport == "hdmi";
    return d;
}

PeerHostTopology Host(std::string id, std::vector<PeerDisplayDescriptor> panels)
{
    PeerHostTopology h;
    h.hostId = h.hostName = id;
    h.os = id == "mac" ? "macos" : "windows";
    h.activeDisplayCount = static_cast<int>(std::count_if(panels.begin(), panels.end(),
        [](auto const& d) { return d.isActive; }));
    h.displays = std::move(panels);
    return h;
}

auto const win = Host("win", {Panel("b", "hdmi")});
auto const mac = Host("mac", {Panel("a", "hdmi")});
auto const winBoth = Host("win", {Panel("b", "hdmi"), Panel("a", "dp")});
auto const macBoth = Host("mac", {Panel("a", "hdmi"), Panel("b", "dp")});

ResolvedPhysicalTopology Resolve(PhysicalTopologyConfig const& cfg,
                                 PeerHostTopology const& local = win, PeerHostTopology const& peer = mac)
{
    return ResolvePhysicalTopology(local, peer, local.hostId, local.hostName,
                                   peer.hostId, peer.hostName, peer.os, true, cfg, local.os);
}

ResolvedPhysicalMonitor const& Find(ResolvedPhysicalTopology const& r, std::string const& key)
{
    auto it = std::find_if(r.monitors.begin(), r.monitors.end(), [&](auto const& m) { return m.stableKey == key; });
    assert(it != r.monitors.end());
    return *it;
}

// Two identical panels, one per host on HDMI. The other DP endpoints
// disappear after the original merge and before the user clicks split.
PhysicalTopologyConfig SplitBoth()
{
    PhysicalTopologyConfig cfg;
    for (std::string const key : {"a", "b"})
    {
        auto full = Resolve(cfg, winBoth, macBoth);
        auto const prompt = Find(full, "ep:win|" + key).suspectGroup;
        assert(prompt && prompt == Find(full, "ep:mac|" + key).suspectGroup);
        cfg = MergeSuspectGroup(prompt, cfg, full, "win", 10).value();
        auto& g = cfg.mergedGroups.back();
        g.groupId = "grp-" + key;
        g.sharedName = "RedMi " + key;
        g.sharedNameUpdatedAtMs = 20;
        for (auto const& port : g.ports)
            if (port.kind == "dp") g.activePortId = port.portId;
        g.ports.push_back({"manual", "usbc", "USB-C", {}, {}, false, false});
    }
    for (std::string const key : {"a", "b"})
    {
        auto const before = cfg;
        cfg = SplitGroup("grp:grp-" + key, before, Resolve(before), "win", 30).value();
        assert(ChangedActivePortGroups(before, cfg).empty());
        if (key == "a") assert(cfg.mergedGroups.size() == 1 && cfg.mergedGroups.front() == before.mergedGroups.back());
    }
    assert(cfg.mergedGroups.empty() && cfg.splitPairs.empty());
    assert(cfg.pendingSplitGroups.size() == 2 && cfg.standaloneOverrides.size() == 4);
    for (auto const& g : cfg.pendingSplitGroups)
    {
        assert(!g.activePortId && g.ports.size() == 2);
        for (size_t i = 0; i < 2; ++i)
            assert(g.ports[i].detected && g.ports[i].endpointKey == g.endpointKeys[i]);
    }
    for (auto const& o : cfg.standaloneOverrides)
        assert(!o.activePortId && o.ports.size() == 1 && o.ports[0].endpointKey == o.endpointKey);
    return cfg;
}

void TestRestartAndConfirmation()
{
    auto const legacy = PeerProtocol::ParsePhysicalTopologyConfig(R"({"revision":2})").value();
    assert(legacy.pendingSplitGroups.empty());
    assert(PeerProtocol::SerializePhysicalTopologyConfig(legacy).find("pendingSplitGroups") == std::string::npos);
    PeerProtocol::PeerLinkConfig saved;
    saved.localHostId = "win";
    saved.physicalTopology = SplitBoth();
    auto const restored = PeerProtocol::ParsePeerLinkConfig(PeerProtocol::SerializePeerLinkConfig(saved));
    assert(restored && restored->physicalTopology == saved.physicalTopology);
    PeerProtocol::UnifiedWorkspaceLayout wire;
    wire.physicalTopology = restored->physicalTopology;
    auto const received = PeerProtocol::ParseUnifiedWorkspaceLayout(PeerProtocol::SerializeUnifiedWorkspaceLayout(wire));
    assert(received && !received->applyToSystem && received->physicalTopology == saved.physicalTopology);
    auto const& cfg = *received->physicalTopology;

    auto rows = Resolve(cfg);
    assert(rows.suspectCount == 2 && rows.monitors.size() == 2);
    auto const& a = Find(rows, "ep:mac|a");
    auto const& b = Find(rows, "ep:win|b");
    assert(!MergeEndpoints(a.stableKey, b.stableKey, cfg, rows, "win", 35));
    assert(a.suspectGroup == 0x61a967deu && b.suspectGroup == 0x60a9664bu);
    assert(a.suspectHint == "上次连接 · win · DP 1（当前未上报）");
    assert(!DisplayIdentify::Participates(a, "win") && !DisplayIdentify::Participates(b, "mac"));
    for (auto const& row : rows.monitors)
    {
        assert(!row.merged && !row.sharedName && row.ports.size() == 1);
        assert(row.ports[0].kind == "hdmi" && !row.ports[0].canActivate);
        assert(!WithSharedDisplayName(cfg, row, "Desk", "win", 40));
    }
    auto const updated = SetPortLabel(a.stableKey, a.ports.front().portId, "HDMI A", cfg, rows, "win", 42).value();
    auto const next = MergeSuspectGroup(a.suspectGroup, updated, Resolve(updated), "win", 43).value();
    assert(next.pendingSplitGroups.size() == 1 && next.standaloneOverrides.size() == 2);
    assert(next.mergedGroups.size() == 1 && next.mergedGroups.front().groupId != "grp-a");
    auto const& g = next.mergedGroups.front();
    assert(!g.activePortId && g.sharedName == "RedMi a" && g.sharedNameUpdatedAtMs == 20);
    assert(g.ports.size() == 2 && g.ports[0].label == "HDMI A" && g.ports[1].label == "DP 1");
    assert(ChangedActivePortGroups(updated, next).empty());
    assert(ComputeActivePortOsActions(updated, next, "mac", mac).IsEmpty());
    assert(ComputeActivePortOsActions(updated, next, "win", win).IsEmpty());
    assert(!MergeSuspectGroup(a.suspectGroup, next, rows, "win", 44));
    auto const reverse = Resolve(next, mac, win);
    assert(reverse.suspectCount == 1 && Find(reverse, "ep:win|b").suspectGroup == b.suspectGroup);
    auto const separated = SeparateSuspectGroup(b.suspectGroup, next, reverse, "mac", 50).value();
    assert(separated.pendingSplitGroups.empty() && separated.mergedGroups == next.mergedGroups);
    assert(separated.splitPairs.size() == 1 && ContainsSplitPair(separated, "win|b", "mac|b"));
    assert(Resolve(separated, winBoth, macBoth).suspectCount == 0);
    assert(!SeparateSuspectGroup(b.suspectGroup, separated, reverse, "mac", 51));
}

void TestEndpointIdentity()
{
    auto const cfg = SplitBoth();
    auto const none = Resolve(cfg, Host("win", {}), Host("mac", {}));
    assert(none.monitors.empty() && !none.suspectCount);
    auto const full = Resolve(cfg, winBoth, macBoth);
    assert(full.monitors.size() == 4 && full.suspectCount == 2);
    auto const& row = Find(full, "ep:mac|a");
    assert(row.suspectGroup == Find(full, "ep:win|a").suspectGroup);
    assert(row.suspectHint == "此前已合并，拆分后请重新确认");
    auto remerged = MergeSuspectGroup(row.suspectGroup, cfg, full, "win", 60).value();
    assert(remerged.mergedGroups.front().sharedName == "RedMi a");
    assert(!remerged.mergedGroups.front().activePortId);
    assert(ChangedActivePortGroups(cfg, remerged).empty());
    auto const& dp = Find(full, "ep:win|a");
    auto const& id = dp.ports.front().portId;
    auto const renamed = SetPortLabel(dp.stableKey, id, "DP-A", cfg, full, "win", 61).value();
    auto const partial = Resolve(renamed);
    assert(Find(partial, "ep:mac|a").suspectHint.find("DP-A") != std::string::npos);
    auto const restored = MergeSuspectGroup(row.suspectGroup, renamed, partial, "win", 62).value();
    auto const& ports = restored.mergedGroups.front().ports;
    assert(std::any_of(ports.begin(), ports.end(), [&](auto const& p) { return p.portId == id && p.label == "DP-A"; }));
    for (auto const host : {1u, kUnwireHostValue})
    {
        auto const edited = WirePort(dp.stableKey, id, host, cfg, full, "win", 63).value();
        assert(edited.pendingSplitGroups.size() == 1 && edited.pendingSplitGroups.front().groupId == "grp-b");
        assert(Resolve(edited).suspectCount == 1);
    }

    // A new, equally plausible DP endpoint cannot inherit the old label.
    auto const other = Resolve(cfg, Host("win", {Panel("new", "dp")}), mac);
    assert(other.suspectCount == 1 && Find(other, "ep:win|new").suspectGroup == 0);
    auto different = MergeEndpoints("ep:win|new", "ep:mac|a", cfg, other, "win", 70).value();
    assert(different.pendingSplitGroups.size() == 1 && different.pendingSplitGroups[0].groupId == "grp-b");
    assert(!different.mergedGroups.front().sharedName);

    // A stronger current hardware match wins over an old suggestion.
    auto left = win, right = mac;
    left.displays[0].serialNumber = right.displays[0].serialNumber = 777;
    auto const hard = Resolve(cfg, left, right);
    assert(hard.monitors.size() == 1 && hard.monitors[0].isHardMatch && !hard.suspectCount);
    auto const split = SplitGroup(hard.monitors[0].stableKey, cfg, hard, "win", 80).value();
    assert(split.pendingSplitGroups.empty() && ContainsSplitPair(split, "win|b", "mac|a"));
}

void TestGuards()
{
    auto const cfg = SplitBoth();
    auto foreign = mac;
    foreign.hostId = "other";
    assert(!Resolve(cfg, win, foreign).suspectCount);
    auto builtin = mac;
    builtin.displays[0].isBuiltin = true;
    assert(Resolve(cfg, win, builtin).suspectCount == 1);
    auto const live = Resolve(cfg);
    auto const id = Find(live, "ep:mac|a").suspectGroup;
    auto reject = [&](PhysicalTopologyConfig const& unsafe) {
        assert(Resolve(unsafe).suspectCount == 1);
        assert(!MergeSuspectGroup(id, unsafe, live, "win", 80));
        assert(!SeparateSuspectGroup(id, unsafe, live, "win", 80));
    };
    auto bad = cfg;
    bad.pendingSplitGroups[0].ports[0].hostId = "other";
    reject(bad);
    bad = cfg;
    bad.pendingSplitGroups[0].ports[0].detected = false;
    reject(bad);
    bad = cfg;
    bad.pendingSplitGroups[0].ports[0].portId = bad.pendingSplitGroups[0].ports[1].portId;
    reject(bad);
    bad = cfg;
    bad.splitPairs = {CanonicalSplitPairKey("win|a", "mac|a")};
    reject(bad);
    bad = cfg;
    bad.pendingSplitGroups.push_back(cfg.pendingSplitGroups.front());
    bad.pendingSplitGroups.back().groupId = "overlap";
    reject(bad);
    bad = cfg;
    bad.pendingSplitGroups.back().groupId = "grp-a";
    assert(Resolve(bad).suspectCount == 0);
    bad = cfg;
    bad.mergedGroups.push_back(cfg.pendingSplitGroups.front());
    reject(bad);
    bad = cfg;
    bad.pendingSplitGroups.resize(20, cfg.pendingSplitGroups.front());
    auto const restored = PeerProtocol::ParsePhysicalTopologyConfig(PeerProtocol::SerializePhysicalTopologyConfig(bad));
    assert(restored && restored->pendingSplitGroups.size() == 16);
}

void TestInactiveEvidence()
{
    auto d = Panel("a", "dp");
    assert(HasInactiveInputEvidence(d));
    d.manufactureWeek = 0;
    assert(!HasInactiveInputEvidence(d));
    d = Panel("a", "dp");
    d.isBuiltin = true;
    assert(!HasInactiveInputEvidence(d));
    d = Panel("a", "dp");
    d.transportFamily.clear();
    assert(!HasInactiveInputEvidence(d));
    d = Panel("a", "dp");
    d.orientedWidthMm = 0;
    assert(!HasInactiveInputEvidence(d));
    auto const layout = PeerLayout::SynthesizeOrMergeUnifiedLayout(
        std::nullopt, winBoth, macBoth, 100, true, nullptr, nullptr);
    assert(std::none_of(layout.displays.begin(), layout.displays.end(), [](auto const& item) {
        return (item.hostId == "win" && item.displayKey == "a") || (item.hostId == "mac" && item.displayKey == "b");
    }));
}
} // namespace

int main()
{
    TestRestartAndConfirmation();
    TestEndpointIdentity();
    TestGuards();
    TestInactiveEvidence();
    std::puts("test_wave1_pending_split: all 4 suites passed");
}
