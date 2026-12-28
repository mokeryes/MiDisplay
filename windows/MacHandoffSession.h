#pragma once

#include "MacHandoff.h"
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <utility>

namespace MacHandoff
{
    // The worker owns its deadline independently of the tray event loop. Loss of
    // telemetry, cancellation and commit serialize on one mutex; no ADB call
    // holds that mutex. The network callback cannot wake an unrelated transfer.
    class Watch
    {
        using Clock = std::chrono::steady_clock;
        using Millis = std::chrono::milliseconds;
        std::mutex mutex;
        std::condition_variable changed;
        Clock::time_point const deadline;
        Clock::time_point heartbeat;
        bool cancelled{}, committed{};
        uint64_t sequence{};
        Observation latest;
        bool const remote;
        bool Alive() const
        {
            auto const now = Clock::now();
            return !cancelled && now < deadline && (!remote || now < heartbeat);
        }
    public:
        explicit Watch(bool needsPeer)
            : deadline(Clock::now() + Millis(34000)), heartbeat(Clock::now() + Millis(4200)), remote(needsPeer) {}
        bool Ready()
        {
            std::lock_guard lock(mutex);
            return Alive();
        }
        bool Cancel()
        {
            std::lock_guard lock(mutex);
            if (committed) return false;
            cancelled = true;
            changed.notify_all();
            return true;
        }
        bool Commit()
        {
            std::lock_guard lock(mutex);
            committed = Alive();
            return committed;
        }
        void Observe(Observation value)
        {
            std::lock_guard lock(mutex);
            if (!Alive() || committed) return;
            latest = std::move(value);
            heartbeat = Clock::now() + Millis(2800);
            ++sequence;
            changed.notify_all();
        }
        bool Delay(int ms)
        {
            std::unique_lock lock(mutex);
            changed.wait_for(lock, Millis(ms), [this] { return !Alive(); });
            return Alive();
        }
        template<class Predicate>
        std::optional<Observation> Fresh(int ms, int required, Predicate matches)
        {
            std::unique_lock lock(mutex);
            auto const until = (std::min)(Clock::now() + Millis(ms), deadline);
            int stable = 0;
            auto seq = sequence;
            while (Alive() && Clock::now() < until)
            {
                changed.wait_until(lock, (std::min)(until, heartbeat),
                    [&] { return cancelled || sequence != seq; });
                if (seq == sequence || !Alive()) break;
                seq = sequence;
                stable = matches(latest) ? stable + 1 : 0;
                if (stable >= required) return latest;
            }
            return std::nullopt;
        }
    };
}
