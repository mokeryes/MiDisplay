#pragma once

#include "InputServiceProtocol.h"

#include <array>
#include <functional>
#include <utility>

namespace MiDisplay::InputService
{
    // One producer and one reader under the client's ACK lock. A slot never
    // evicts an unconfirmed move. Full or unhealthy windows use the synchronous
    // FIFO path for backpressure. Only a confirmed synchronous fence reopens it.
    class MoveAckWindow
    {
    public:
        using Completion = std::function<void(InjectAckPayload const&, bool)>;
        static constexpr size_t kCapacity = 4;
        static constexpr uint64_t kTimeoutMs = 100;

        struct Slot
        {
            uint32_t seq{};
            uint64_t deadlineMs{};
            Completion completion;
        };

        bool TryReserve(uint32_t seq, uint32_t session, uint64_t nowMs, Completion&& completion)
        {
            if (!seq || !session || paused_ || (count_ && session != session_)) return false;
            for (auto& slot : slots_)
            {
                if (slot.seq) continue;
                slot = { seq, nowMs + kTimeoutMs, std::move(completion) };
                ++count_;
                session_ = session;
                return true;
            }
            return false;
        }

        Slot Take(uint32_t seq)
        {
            for (auto& slot : slots_)
            {
                if (seq && seq == slot.seq)
                {
                    --count_;
                    return std::exchange(slot, {});
                }
            }
            return {};
        }

        // A timed-out slot is retired from scheduling but its sequence is
        // retained for late ACKs. Any later synchronous response from this
        // FIFO proves that prior requests have left the helper's worker.
        void MarkUnknown(uint32_t seq)
        {
            paused_ = true;
            if (!seq) return;
            unknown_[nextUnknown_++ % unknown_.size()] = seq;
            // A short scheduling stall can expire several reused slots
            // together. Retain the newest sequence, including a uint32 wrap.
            if (!fence_ || (seq - fence_) < 0x80000000u) fence_ = seq;
        }

        bool TakeLate(uint32_t seq)
        {
            if (!seq) return false;
            for (auto& id : unknown_)
            {
                if (id != seq) continue;
                id = 0;
                if (seq == fence_) fence_ = 0;
                return true;
            }
            return false;
        }

        void OnAck(bool synchronous, bool success)
        {
            if (synchronous) fence_ = 0;
            if (synchronous || !success) paused_ = !success;
        }

        uint64_t NextDeadline() const
        {
            uint64_t deadline = 0;
            for (auto const& slot : slots_)
                if (slot.seq && (!deadline || slot.deadlineMs < deadline)) deadline = slot.deadlineMs;
            return deadline;
        }

        Slot ExpireOne(uint64_t nowMs)
        {
            for (auto const& slot : slots_)
            {
                if (slot.seq && slot.deadlineMs <= nowMs)
                {
                    MarkUnknown(slot.seq);
                    return Take(slot.seq);
                }
            }
            return {};
        }

        bool Empty() const { return !count_ && !fence_; }
        std::array<Slot, kCapacity> Cancel()
        {
            auto slots = std::move(slots_);
            *this = {};
            return slots;
        }

    private:
        std::array<Slot, kCapacity> slots_{};
        size_t count_{};
        uint32_t session_{};
        bool paused_{};
        std::array<uint32_t, 64> unknown_{};
        size_t nextUnknown_{};
        uint32_t fence_{};
    };
}
