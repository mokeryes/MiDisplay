#pragma once

#include "BleProtocol.h"
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>

namespace BleProtocol
{
    // A missing response after dispatch is different from a command that
    // never reached GATT. In particular, never issue a second HPD hold on
    // another transport when the first one may already be running.
    struct HandoffReply
    {
        bool started{};
        std::optional<Response> response;
    };

    using HandoffClock = std::chrono::steady_clock;
    using HandoffTransport = std::function<HandoffReply(Command const&, HandoffClock::time_point)>;

    // Only the handoff worker waits. The BLE worker must claim the command
    // before sending any bytes. Timeout and claim use the same lock so that
    // a stale queue entry cannot switch inputs after a rollback.
    class HandoffTicket
    {
        std::mutex mutex;
        std::condition_variable changed;
        HandoffReply reply;
        bool finished{};
        HandoffClock::time_point const startBefore;

    public:
        HandoffClock::time_point const deadline;
        explicit HandoffTicket(HandoffClock::time_point until)
            : startBefore((std::min)(until, HandoffClock::now() + std::chrono::milliseconds(1500))),
              deadline(until) {}

        bool Begin()
        {
            std::lock_guard lock(mutex);
            if (finished || reply.started || HandoffClock::now() >= startBefore) return false;
            reply.started = true;
            changed.notify_one();
            return true;
        }

        void Complete(std::optional<Response> value)
        {
            std::lock_guard lock(mutex);
            if (finished) return;
            if (reply.started && HandoffClock::now() < deadline) reply.response = std::move(value);
            finished = true;
            changed.notify_one();
        }

        HandoffReply Wait()
        {
            std::unique_lock lock(mutex);
            changed.wait_until(lock, startBefore, [this] { return reply.started || finished; });
            if (reply.started)
                changed.wait_until(lock, deadline, [this] { return finished; });
            finished = true;
            return std::move(reply);
        }
    };
}
