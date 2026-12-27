#include "DisplayIdentifyRouting.h"
#include "bridge_arrangement.hpp"

#include <cassert>
#include <cstdio>

namespace
{
using namespace MiDisplay::GpuiIpc;
using namespace DisplayIdentify;

void TestWorkbenchCommand()
{
    CommandJson cmd{1, 2, 3, 0, 4, "layout.identify", 0};
    assert(ParseCommandJson(*BuildCommandJson(cmd))->identify.empty());
    assert(ParseCommandJson(R"({"version":1,"session":1,"generation":1,"key":0,"request":2,"op":"layout.identify","value":0,"identify":[]})"));
    assert(!ParseCommandJson(R"({"version":1,"session":1,"generation":1,"key":0,"request":2,"op":"light","value":0,"identify":[]})"));
    cmd.identify = {{27, 0, 2, "竖屏"}, {0, 12, 1, "内置"}, {1, 3, 3, "带鱼屏"}};
    assert(ParseCommandJson(*BuildCommandJson(cmd))->identify == cmd.identify);
    cmd.op = "light";
    assert(!BuildCommandJson(cmd));
    cmd.op = "layout.identify";
    cmd.identify.clear();
    for (uint32_t n = 1; n <= 32; ++n) cmd.identify.push_back({n, 0, n, std::string(256, '"')});
    auto full = BuildCommandJson(cmd);
    assert(full && full->size() > kMaxGpuiCommandJsonBytes && ParseCommandJson(*full)->identify == cmd.identify);
    cmd.identify[1].monitor = 1;
    assert(!BuildCommandJson(cmd));
    cmd.identify = {{0, 0, 1, "未连接"}};
    assert(!BuildCommandJson(cmd));
    cmd.identify = {{1, 2, 1, "A"}, {2, 2, 2, "B"}};
    assert(!BuildCommandJson(cmd));
    cmd.identify = {{1, 2, 1, "A"}, {2, 1, 1, "B"}};
    assert(!BuildCommandJson(cmd));
    cmd.identify = {{1, 2, 1, "a\nb"}};
    assert(!BuildCommandJson(cmd));

    ArrangementStateDto dto{};
    dto.topology.emplace();
    auto& monitor = dto.topology->monitors.emplace_back();
    monitor.id = 2;
    monitor.connectedLocally = true;
    JsonWriter writer;
    SerializeArrangementSection(writer, dto);
    assert(writer.Take().find(R"("connectedLocally":true)") != std::string::npos);
}

void TestPeerWire()
{
    using namespace PeerProtocol;
    static_assert(static_cast<uint8_t>(PeerMessageType::DisplayIdentify) == 0x18);
    PeerHostTopology local{};
    local.hostId = "win";
    assert(!ParsePeerHostTopology(SerializePeerHostTopology(local))->supportsDisplayIdentify);
    assert(!ParsePeerHostTopology(R"({"hostId":"mac","supportsDisplayIdentify":1})")->supportsDisplayIdentify);
    local.supportsDisplayIdentify = true;
    assert(ParsePeerHostTopology(SerializePeerHostTopology(local))->supportsDisplayIdentify);
    std::vector<Target> valid{{"\\\\?\\DISPLAY#1", 2, "竖屏一"}, {"screen-b", 32, "屏幕 B"}};
    assert(ParseDisplayIdentify(*SerializeDisplayIdentify(valid)) == valid);
    assert(ParseDisplayIdentify(R"({"targets":[{"number":2,"name":"\u5c4f","displayKey":"mac-1"}]})")->front().name == "屏");
    for (auto const* raw : {
        R"({"targets":[]})",
        R"({"targets":[{"number":0,"name":"A","displayKey":"k"}]})",
        R"({"targets":[{"number":33,"name":"A","displayKey":"k"}]})",
        R"({"targets":[{"number":true,"name":"A","displayKey":"k"}]})",
        R"({"targets":[{"number":2.5,"name":"A","displayKey":"k"}]})",
        R"({"targets":[{"number":2,"name":"A","displayKey":"k","bad":2}]})",
        R"({"targets":[{"number":2,"name":"A","name":"B","displayKey":"k"}]})",
        R"({"targets":[{"number":2,"name":"\udfff","displayKey":"k"}]})",
        R"({"targets":[{"number":2,"name":"A","displayKey":"k\u0000"}]})",
        R"({"targets":[{"number":2,"name":"\u0080","displayKey":"k"}]})",
        R"({"targets":[{"number":2,"name":"\u2029","displayKey":"k"}]})",
        R"({"targets":[{"number":2,"name":"A","displayKey":"a"},{"number":2,"name":"B","displayKey":"b"}]})",
        R"({"targets":[{"number":2,"name":"A","displayKey":"a"},{"number":3,"name":"B","displayKey":"a"}]})"
    }) assert(!ParseDisplayIdentify(raw));
    assert(!ParseDisplayIdentify(std::string(kMaxPayload + 1u, ' ')));
    assert(!ValidText("\xc0\xaf", 256u) && !ValidText("\xf4\x90\x80\x80", 256u));
    assert(ValidText("\xf0\x9f\x93\xba", 256u));
    assert(!SerializeDisplayIdentify({{"k", 1, std::string(257, 'a')}}));
    assert(!SerializeDisplayIdentify({{std::string(513, 'x'), 1, "A"}}));
    assert(!SerializeDisplayIdentify({{"", 1, "A"}}));
    assert(!SerializeDisplayIdentify({{"k", 1, ""}}));
}

void TestSharedScreenRouting()
{
    PeerHostTopology win{}, mac{};
    win.hostId = "win";
    mac.hostId = "mac";
    mac.supportsDisplayIdentify = true;
    win.displays.emplace_back().displayKey = "left";
    win.displays.emplace_back().displayKey = "laptop";
    win.displays.back().isBuiltin = true;
    mac.displays.emplace_back().displayKey = "A";
    mac.displays.emplace_back().displayKey = "B";
    mac.displays.emplace_back().displayKey = "private";
    ResolvedPhysicalTopology topology{};
    ResolvedPhysicalMonitor first{};
    first.stableKey = "desk1";
    first.localDisplayKey = "left";
    first.endpointKeys = {"win|left", "mac|A"};
    first.needsActiveChoice = true;
    ResolvedPhysicalMonitor second{};
    second.stableKey = "desk2";
    second.endpointKeys = {"win|saved", "mac|B"};
    ResolvedPhysicalMonitor localOnly{};
    localOnly.stableKey = "internal";
    localOnly.endpointKeys = {"win|laptop"};
    localOnly.localDisplayKey = "laptop";
    localOnly.builtin = true;
    ResolvedPhysicalMonitor peerOnly{};
    peerOnly.stableKey = "other";
    peerOnly.endpointKeys = {"mac|private"};
    topology.monitors = {first, second, localOnly, peerOnly};
    std::vector<Selection> labels{
        {"desk1", "", false, 2, "左屏"}, {"desk2", "", false, 1, "右屏"},
        {"internal", "", true, 3, "内置屏"}, {"other", "", false, 4, "对端专属"}
    };
    auto batch = Outgoing(labels, topology, win, &mac);
    assert((batch.local == std::vector<Target>{{"left", 2, "左屏"}, {"laptop", 3, "内置屏"}}));
    assert((batch.remote == std::vector<Target>{{"A", 2, "左屏"}, {"B", 1, "右屏"}}));
    auto packet = batch.remote;
    packet.push_back({"private", 4, "对端专属"});
    assert(Incoming(packet, topology, "win", mac) == batch.remote);
    assert(Incoming(packet, topology, "other", mac).empty());
    assert(Incoming(batch.local, topology, "mac", win).size() == 1);
    assert(Outgoing(labels, topology, win, nullptr).local == batch.local);
    mac.supportsDisplayIdentify = false;
    assert(Outgoing(labels, topology, win, &mac).remote.empty());
    assert(Outgoing(labels, topology, win, &mac).Result(true, false) == "ok");
    auto& active = topology.monitors[1].ports.emplace_back();
    active.active = true;
    active.hostId = "win";
    assert(Outgoing(labels, topology, win, nullptr).Result(true, false) == "ok");
    active.hostId = "mac";
    auto oldPeer = Outgoing(labels, topology, win, &mac);
    assert(oldPeer.local == batch.local && oldPeer.remote.empty());
    assert(oldPeer.Result(true, false) == "identifyPeerUnavailable");
    assert(Outgoing(labels, topology, win, nullptr).Result(true, false) == "identifyPeerUnavailable");
    mac.supportsDisplayIdentify = true;
    auto available = Outgoing(labels, topology, win, &mac);
    assert(available.Result(true, true) == "ok");
    assert(available.Result(true, false) == "identifyPeerUnavailable");
    mac.displays[1].isActive = false;
    auto partial = Outgoing(labels, topology, win, &mac);
    assert(partial.local == batch.local && partial.remote.size() == 1);
    assert(partial.Result(true, true) == "identifyPeerUnavailable");
    mac.displays[1].isActive = true;
    topology.monitors[1].ports.clear();
    auto fallback = Outgoing({{"", "left", false, 1, "A"}, {"", "", true, 2, "B"}}, {}, win, &mac);
    assert(fallback.local.size() == 2 && fallback.remote.empty());
    auto attached = Outgoing({{"desk1", "", false, 1, "A"}}, topology, win, &mac);
    assert(attached.local.size() == 2 && attached.local[1].number == 2 && attached.remote.size() == 1);
    second.endpointKeys = {"mac|B"};
    auto& port = second.ports.emplace_back();
    port.hostId = "win";
    assert(!Destination(second, "win", mac));
    port.confirmed = true;
    assert(Destination(second, "win", mac) == "B");
    second.endpointKeys.push_back("mac|A");
    assert(!Destination(second, "win", mac));
    mac.displays[0].isActive = false;
    assert(!Destination(first, "win", mac));
    mac.displays[0].isActive = true;
    mac.displays[0].isBuiltin = true;
    assert(!Destination(first, "win", mac));
    mac.displays[0].isBuiltin = false;
    topology.monitors.push_back(first);
    assert(Incoming(batch.remote, topology, "win", mac).size() == 1);
    mac.displays.push_back(mac.displays[0]);
    assert(!Destination(first, "win", mac));
}
}

int main()
{
    TestWorkbenchCommand();
    TestPeerWire();
    TestSharedScreenRouting();
    std::puts("test_wave1_identify: all 3 suites passed");
}
