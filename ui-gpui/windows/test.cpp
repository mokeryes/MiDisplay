#include "g3.hpp"
#include "ipc_protocol.hpp"
#include "snapshot.hpp"
#include <cassert>
int main()
{
    using namespace TrayProtocol;
    static_assert(GpuiSnapshotJsonId == MiDisplay::GpuiIpc::kGpuiSnapshotJsonId);
    static_assert(GpuiCommandJsonId == MiDisplay::GpuiIpc::kGpuiCommandJsonId);
    static_assert(kMaxGpuiSnapshotJsonBytes == MiDisplay::GpuiIpc::kMaxGpuiSnapshotJsonBytes);
    static_assert(kMaxGpuiCommandJsonBytes == MiDisplay::GpuiIpc::kMaxGpuiCommandJsonBytes);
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
    s.monitorCount = 1;
    s.monitors[0].online = true;
    s.physicalDisplayCount = 1;
    assert(!G3::allowed({1, 1, 1, G3::Power, 0}, s));
    s.physicalDisplayCount = 2;
    assert(G3::allowed({1, 1, 1, G3::Power, 0}, s));
    assert(!G3::allowed({1, 1, 1, G3::Light, 101}, s));
    assert(!G3::allowed({1, 2, 1, G3::Light, 50}, s));
    assert(G3::allowed({1, 1, 1, G3::Light, 50}, s));
}
