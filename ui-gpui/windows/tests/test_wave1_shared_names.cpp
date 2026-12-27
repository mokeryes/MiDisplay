#include "SharedDisplayNames.h"

#include <cassert>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <utility>

namespace
{
using PeerProtocol::PhysicalMergedGroup;
using PeerProtocol::PhysicalTopologyConfig;
using PhysicalTopology::ImportLegacyDisplayNames;
using Aliases = std::unordered_map<std::string, std::string>;

PhysicalMergedGroup Panel(std::string const& id, std::string const& local, std::string const& remote)
{
    PhysicalMergedGroup group;
    group.groupId = id;
    group.endpointKeys = {"win|" + local, "mac|" + remote};
    group.ports = {
        {"pc", "dp", "DP", "win", group.endpointKeys[0], true, true},
        {"laptop", "hdmi", "HDMI", "mac", group.endpointKeys[1], true, true},
    };
    group.activePortId = "laptop";
    return group;
}

PhysicalTopologyConfig PairedPanels()
{
    PhysicalTopologyConfig cfg;
    cfg.revision = 11;
    cfg.updatedAtMs = 100;
    cfg.originHostId = "mac";
    cfg.manualAttributionOnly = true;
    cfg.mergedGroups = {
        Panel("horizontal", "XMI27B3#UID4352", "D1"),
        Panel("vertical", "XMI27B3#UID4354", "D2"),
    };
    cfg.mergedGroups[1].activePortId = "pc";
    std::swap(cfg.mergedGroups[1].endpointKeys[0], cfg.mergedGroups[1].endpointKeys[1]);
    return cfg;
}

void TestBatchImportAndReload()
{
    auto const before = PairedPanels();
    Aliases const aliases{
        {"topology:grp:horizontal", " 横屏 "},
        {"XMI27B3#UID4352", "Older label"},
        {"xmi27b3#uid4354", "竖屏"},
        {"builtin", "Laptop"},
    };
    auto const next = ImportLegacyDisplayNames(before, aliases, "win", "mac");
    assert(next);
    auto expected = before;
    expected.mergedGroups[0].sharedName = "横屏";
    expected.mergedGroups[1].sharedName = "竖屏";
    expected.mergedGroups[0].sharedNameUpdatedAtMs = 1;
    expected.mergedGroups[1].sharedNameUpdatedAtMs = 1;
    assert(*next == expected);

    PeerProtocol::PeerLinkConfig saved;
    saved.localHostId = "win";
    saved.physicalTopology = *next;
    saved.unifiedLayout.updatedAtMs = 105;
    saved.unifiedLayout.updatedByHostId = "win";
    saved.unifiedLayout.physicalTopology = *next;
    auto reloaded = PeerProtocol::ParsePeerLinkConfig(PeerProtocol::SerializePeerLinkConfig(saved));
    assert(reloaded && reloaded->physicalTopology == next);
    assert(!ImportLegacyDisplayNames(*reloaded->physicalTopology, aliases, "win", "mac"));

    static_assert(static_cast<unsigned>(PeerProtocol::PeerMessageType::SharedLayoutSync) == 0x11);
    auto payload = PeerProtocol::SerializeUnifiedWorkspaceLayout(reloaded->unifiedLayout);
    auto received = PeerProtocol::ParseUnifiedWorkspaceLayout(payload);
    assert(received && !received->applyToSystem && received->physicalTopology == next);

    auto partial = before;
    partial.mergedGroups[0].sharedName = "Already shared";
    auto merged = ImportLegacyDisplayNames(partial, aliases, "win", "mac");
    assert(merged && merged->revision == 11 && merged->updatedAtMs == 100);
    assert(merged->mergedGroups[0].sharedName == "Already shared");
    assert(merged->mergedGroups[1].sharedName == "竖屏");
}

void TestImportGuards()
{
    auto single = PairedPanels();
    single.mergedGroups.resize(1);
    Aliases const valid{{"XMI27B3#UID4352", "Desk"}};
    auto tryImport = [](PhysicalTopologyConfig const& cfg, Aliases const& aliases) {
        return ImportLegacyDisplayNames(cfg, aliases, "win", "mac");
    };
    assert(tryImport(single, valid));
    assert(!ImportLegacyDisplayNames(single, valid, "win", "different-mac"));
    assert(!ImportLegacyDisplayNames(single, valid, "win", ""));
    assert(!ImportLegacyDisplayNames(single, valid, "win", "win"));
    assert(!tryImport(single, {{"builtin", "Laptop"}, {"D1", "Peer key"}}));
    assert(!tryImport(single, {{"topology:grp:horizontal", "invalid&name"}}));
    assert(!tryImport(single, {{"XMI27B3#UID4352", "12345678901234567"}}));
    assert(!tryImport(single, {{"XMI27B3#UID4352", "Desk"}, {"xmi27b3#uid4352", "Other"}}));
    auto builtin = single;
    builtin.mergedGroups[0] = Panel("horizontal", "builtin", "D1");
    assert(!tryImport(builtin, {{"builtin", "Laptop"}}));
    builtin.mergedGroups[0] = Panel("horizontal", "XMI27B3#UID4352", "builtin");
    assert(!tryImport(builtin, valid));
    auto duplicateName = PairedPanels();
    duplicateName.mergedGroups[1].sharedName = "Desk";
    assert(!tryImport(duplicateName, valid));

    auto ambiguous = single;
    ambiguous.mergedGroups[0].endpointKeys.push_back("win|another-panel");
    assert(!tryImport(ambiguous, valid));
    ambiguous = single;
    ambiguous.mergedGroups.push_back(Panel("horizontal", "other", "D2"));
    assert(!tryImport(ambiguous, valid));
    ambiguous = single;
    ambiguous.mergedGroups.push_back(Panel("second", "XMI27B3#UID4352", "D2"));
    assert(!tryImport(ambiguous, valid));
    ambiguous = single;
    ambiguous.mergedGroups.push_back(Panel("second", "xmi27b3#uid4352", "D2"));
    assert(!tryImport(ambiguous, valid));
    ambiguous = single;
    ambiguous.mergedGroups.push_back(Panel("second", "other", "D1"));
    assert(!tryImport(ambiguous, valid));
}

void TestNamesOnlyMessage()
{
    auto const before = PairedPanels();
    auto edited = before;
    edited.mergedGroups[0].sharedName = "Desk";
    edited.mergedGroups[0].sharedNameUpdatedAtMs = 1000;
    // Even if the sender has changed ports while offline, a rename must
    // only update the names and must not compete with real wiring changes.
    auto sender = edited;
    sender.revision++;
    sender.mergedGroups[0].activePortId = "pc";
    auto const wire = PhysicalTopology::NamesOnlyMessage(sender, "win");
    auto const received = PeerProtocol::ParseUnifiedWorkspaceLayout(
        PeerProtocol::SerializeUnifiedWorkspaceLayout(wire));
    assert(received && received->sharedNamesOnly && received->physicalTopology);
    assert(!received->applyToSystem && received->updatedAtMs == 0 && received->displays.empty());
    auto result = before;
    assert(PhysicalTopology::PreserveSharedDisplayNames(*received->physicalTopology, result));
    assert(result == edited);
    assert(!PhysicalTopology::PreserveSharedDisplayNames(*received->physicalTopology, result));
    auto const legacy = PeerProtocol::ParseUnifiedWorkspaceLayout(R"({"displays":[]})");
    assert(legacy && !legacy->sharedNamesOnly);
}
} // namespace

int main()
{
    TestBatchImportAndReload();
    TestImportGuards();
    TestNamesOnlyMessage();
    std::puts("test_wave1_shared_names: all 3 suites passed");
    return 0;
}
