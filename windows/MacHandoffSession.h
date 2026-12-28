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
        Clock::time_point leaseUntil;
        Millis const heartbeatWindow;
        Step expected{}, pending{};
        bool optionalPulse{};
        bool cancelled{}, committed{};
        uint64_t sequence{};
        Observation latest;
        bool const remote;
        bool Alive() const
        {
            auto const now = Clock::now();
            return !cancelled && now < leaseUntil && (!remote || now < heartbeat);
        }
    public:
        explicit Watch(bool needsPeer, int heartbeatMs = 8000)
            : deadline(Clock::now() + Millis(45000)),
              heartbeat(Clock::now() + Millis((std::max)(heartbeatMs, 100))),
              leaseUntil(deadline),
              heartbeatWindow(Millis((std::max)(heartbeatMs, 100))),
              remote(needsPeer) {}
        bool StartLease(int ms)
        {
            std::lock_guard lock(mutex);
            if (!Alive() || committed || ms <= 0 || ms > 15000) return false;
            leaseUntil = (std::min)(leaseUntil, Clock::now() + Millis(ms));
            return true;
        }
        // Called on the tray thread immediately before sending an ACK. Do
        // not queue commands received before a lease or a successful write.
        bool Arm(std::string_view ack)
        {
            std::lock_guard lock(mutex);
            if (!Alive() || committed || expected != Step::None || pending != Step::None) return false;
            optionalPulse = ack == "awake";
            if (ack == "held") expected = Step::Wake;
            else if (optionalPulse || ack == "pulsed") expected = Step::Release;
            else if (ack == "released")
            {
                leaseUntil = deadline;
                expected = Step::Finish;
            }
            else return false;
            return true;
        }
        bool Submit(std::string_view command)
        {
            std::lock_guard lock(mutex);
            if (!Alive() || committed) return false;
            if (expected == Step::Wake && command == "wake") pending = Step::Wake;
            else if (expected == Step::Release && command == "pulse" && optionalPulse) pending = Step::Pulse;
            else if (expected == Step::Release && command == "release") pending = Step::Release;
            else if (expected == Step::Finish && command == "finish") pending = Step::Finish;
            else cancelled = true; // duplicate, premature or skipped step
            expected = Step::None;
            changed.notify_all();
            return !cancelled;
        }
        Step WaitCommand()
        {
            std::unique_lock lock(mutex);
            while (Alive() && pending == Step::None)
            {
                auto const until = remote ? (std::min)(leaseUntil, heartbeat) : leaseUntil;
                changed.wait_until(lock, until);
            }
            return Alive() ? std::exchange(pending, Step::None) : Step::None;
        }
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
            heartbeat = Clock::now() + heartbeatWindow;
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
