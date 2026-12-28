#include "../transfer_history.hpp"

#include <cassert>
#include <memory>

int main()
{
    auto snapshot = std::make_unique<TrayProtocol::Snapshot>();
    auto& snap = *snapshot;
    MiDisplay::GpuiIpc::TransferHistoryScope scope;
    snap.clipboardSyncEnabled = true;
    assert(!scope.MayArchive(1));
    assert(scope.Observe("A", snap));
    auto const first = scope.Generation();
    snap.transferCount = 2;
    snap.transfers[0].slotId = 8;
    snap.transfers[0].phase = 1; // Running before a peer change.
    snap.transfers[1].slotId = 7;
    snap.transfers[1].phase = 2; // Completed, still visible in the tracker.
    assert(!scope.Observe("A", snap));
    assert(scope.Generation() == first && scope.MayArchive(7));

    assert(scope.Observe("B", snap));
    assert(scope.Generation() != first && !scope.MayArchive(7));
    snap.transfers[0].phase = 3; // The previous transfer fails after the change.
    assert(!scope.Observe("B", snap));
    assert(!scope.MayArchive(8));
    snap.transfers[0].slotId = 9;
    snap.transfers[0].phase = 2;
    assert(!scope.Observe("B", snap));
    assert(scope.MayArchive(9));
    assert(scope.Observe("A", snap));
    assert(scope.Generation() != first && !scope.MayArchive(9));

    // An off/on pair can occur entirely between two GPUI publications.
    auto const previous = scope.Generation();
    snap.clipboardSyncEnabled = false;
    assert(scope.Observe("A", snap));
    assert(!scope.MayArchive(10));
    snap.transfers[0].slotId = 10;
    snap.clipboardSyncEnabled = true;
    assert(scope.Observe("A", snap));
    assert(scope.Generation() != previous && !scope.MayArchive(10));
    assert(!scope.Observe("A", snap));
    assert(scope.MayArchive(11));

    // An older completion may emerge after the eight visible slots rotate.
    snap.transferCount = TrayProtocol::MaxTransferSlots;
    for (int i = 0; i < snap.transferCount; ++i)
        snap.transfers[i].slotId = 11u + static_cast<uint32_t>(i);
    assert(scope.Observe("B", snap));
    snap.transferCount = 1;
    snap.transfers[0].slotId = 19;
    assert(!scope.Observe("B", snap));
    assert(!scope.MayArchive(19) && scope.MayArchive(20));
    // Keep every slot occupied across an owner change. The first genuinely
    // new live ID must still be eligible for archiving, but any hidden old
    // completion that surfaces in its wake must not be.
    snap.transferCount = TrayProtocol::MaxTransferSlots;
    for (int i = 0; i < snap.transferCount; ++i)
    {
        snap.transfers[i].slotId = 20u + static_cast<uint32_t>(i);
        snap.transfers[i].phase = 2;
    }
    assert(scope.Observe("C", snap));
    snap.transfers[0].slotId = 30;
    snap.transfers[0].phase = 1;
    snap.transfers[1].slotId = 29;
    snap.transfers[1].phase = 5;
    assert(!scope.Observe("C", snap));
    assert(scope.MayArchive(29) && scope.MayArchive(30));
    snap.transfers[0].phase = 2;
    snap.transfers[1].phase = 2;
    snap.transfers[2].slotId = 28;
    assert(!scope.Observe("C", snap));
    assert(!scope.MayArchive(28) && scope.MayArchive(29) && scope.MayArchive(30));
    assert(scope.Observe({}, snap));
    assert(!scope.MayArchive(31));
}
