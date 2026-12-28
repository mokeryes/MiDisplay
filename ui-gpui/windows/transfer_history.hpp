#pragma once

#include "../../windows/TrayProtocol.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>

namespace MiDisplay::GpuiIpc
{
// The tracker keeps completed slots visible for a while. Its slot IDs are
// monotonically allocated across peer changes. Do not re-archive those slots
// under a new peer, even when the UI process missed the intermediate snapshot.
class TransferHistoryScope
{
public:
    bool Observe(std::string_view owner, TrayProtocol::Snapshot const& snap)
    {
        if (!snap.clipboardSyncEnabled) owner = {};
        bool const changed = owner != owner_;
        if (changed)
        {
            owner_ = owner;
            ++generation_;
            captureOldSlots_ = true;
        }
        int const count = (std::min)(snap.transferCount, TrayProtocol::MaxTransferSlots);
        uint32_t firstNewSlot = 0;
        for (int i = 0; i < count; ++i)
        {
            auto const& slot = snap.transfers[i];
            highestSeen_ = (std::max)(highestSeen_, slot.slotId);
            // Running and paused tasks are always projected first and at most
            // eight can be active. A new live ID therefore belongs to this
            // scope even if old completions keep the snapshot saturated.
            if (captureOldSlots_ && !changed && (slot.phase == 1 || slot.phase == 5)
                && slot.slotId > blockedThrough_ && (!firstNewSlot || slot.slotId < firstNewSlot))
                firstNewSlot = slot.slotId;
        }
        if (captureOldSlots_)
        {
            // Unseen terminal slots may still surface until the projection
            // fits, or a fresh live slot establishes the next safe ID.
            blockedThrough_ = firstNewSlot ? firstNewSlot - 1u : highestSeen_;
            captureOldSlots_ = !firstNewSlot && count == TrayProtocol::MaxTransferSlots;
        }
        return changed;
    }

    bool MayArchive(uint32_t slotId) const noexcept
    {
        return !owner_.empty() && slotId > blockedThrough_;
    }

    uint64_t Generation() const noexcept { return generation_; }

private:
    std::string owner_;
    uint64_t generation_{ 0 };
    uint32_t highestSeen_{ 0 };
    uint32_t blockedThrough_{ 0 };
    bool captureOldSlots_{ false };
};
}
