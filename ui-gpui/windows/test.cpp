#include "snapshot.hpp"
#include <cassert>
int main()
{
    using namespace TrayProtocol;
    static Snapshot s{};
    auto read = [] { return brightness(SnapshotId, &s, sizeof s); };
    assert(!brightness(SnapshotId, nullptr, sizeof s));
    assert(!brightness(SnapshotId, &s, sizeof s - 1));
    assert(!brightness(SnapshotId, &s, sizeof s + 1));
    assert(!brightness(PeerConnectIpId, &s, sizeof s));
    for (int value : {0, 63, 100})
    {
        s.backlight = value;
        assert(read() == static_cast<unsigned>(value));
    }
    s.backlight = -1;
    assert(!read());
    s.backlight = 101;
    assert(!read());
    s.backlight = 50;
    s.monitorCount = MaxMonitors + 1;
    assert(!read());
    s.monitorCount = -1;
    assert(!read());
}
