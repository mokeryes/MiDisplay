#include "../DisplayHandoff.h"
#include <cassert>
#include <iostream>

int main()
{
    using namespace DisplayHandoff;
    PeerProtocol::PeerHostTopology hello{};
    hello.hostId = "win-host";
    hello.hostName = "PC";
    hello.os = "windows";
    auto const legacy = PeerProtocol::SerializePeerHostTopology(hello);
    assert(legacy.find("supportsDisplayHandoff") == std::string::npos);
    assert(!PeerProtocol::ParsePeerHostTopology(legacy).value().supportsDisplayHandoff);
    hello.supportsDisplayIdentify = hello.supportsDisplayHandoff = true;
    auto const current = PeerProtocol::ParsePeerHostTopology(PeerProtocol::SerializePeerHostTopology(hello));
    assert(current && current->supportsDisplayIdentify && current->supportsDisplayHandoff);
    const std::string id(32, 'a');
    const std::string observation = R"({"v":1,"kind":"state","id":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","external":2,"hdmi":1,"dp":1,"builtin":true,"hdmiKey":"horizontal","dpKey":"portrait"})";
    auto f = Decode(observation);
    assert(f && f->hdmi == 1 && f->dp == 1 && f->builtin && f->external == 2);
    assert(f->hdmiKey == "horizontal" && f->dpKey == "portrait" && f->id == id);
    assert(Decode(Encode(*f).value()) == f);
    f->external = 1;
    assert(!Encode(*f));
    f->external = 2;
    f->dpKey = f->hdmiKey;
    assert(!Encode(*f));
    Frame catalog{};
    catalog.kind = "catalog";
    catalog.panels.push_back({123, "竖屏", 24, {23,24,29}, true, "screen-2", 24});
    assert(Decode(Encode(catalog).value()) == catalog);
    catalog.panels.push_back(catalog.panels[0]);
    assert(!Encode(catalog));
    catalog.panels.pop_back();
    catalog.panels[0].inputs = {29,29};
    assert(!Encode(catalog));
    Frame command{};
    command.id = id;
    for (auto kind : {"done", "failed", "restored", "uncertain", "cancel"})
    {
        command.kind = kind;
        assert(Decode(Encode(command).value()) == command);
    }
    command.key = 123;
    command.source = 29;
    for (auto kind : {"request", "begin"})
    {
        command.kind = kind;
        assert(Decode(Encode(command).value()) == command);
    }
    command.key = 0;
    assert(!Encode(command));
    command.key = 123;
    command.source = 33;
    assert(!Encode(command));
    command.source = 23;
    command.id = "truncated";
    assert(!Encode(command));
    assert(!Decode(R"({"v":1,"kind":"list","kind":"request"})"));
    assert(!Decode(R"({"v":1,"kind":"list","host":"any"})"));
    assert(!Decode(R"({"v":1,"kind":"state","id":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"})"));
    assert(!Decode(R"({"v":1,"kind":"command"})"));
    assert(!Decode(R"({"v":2,"kind":"list"})"));
    assert(!Decode(std::string(kMaxPayload+1,'x')));
    std::cout << "DisplayHandoff wire tests passed\n";
}
