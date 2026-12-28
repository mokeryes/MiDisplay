// clang++ -std=c++20 -pthread windows/tests/MacHandoffTests.cpp -o /tmp/mac-handoff-test
// No device, user profile, PeerLink or shell dependencies.
#include "../MacHandoffSession.h"
#include <cstdlib>
#include <iostream>
#include <thread>
#include <vector>

namespace
{
    using namespace MacHandoff;
    Observation const hdmi{ 1, 0, 1, true, "landscape", "" };
    Observation const dp{ 0, 1, 1, true, "", "portrait" };
    Observation const both{ 1, 1, 2, true, "landscape", "portrait" };
    Plan const plan{ 29, true, 0, "portrait", "landscape" };
    int checks = 0;

    void Check(bool condition, const char* detail)
    {
        if (!condition)
        {
            std::cerr << "FAILED: " << detail << '\n';
            std::exit(1);
        }
        ++checks;
    }

    struct Driver
    {
        int start{24}, second{23}, now{24}, saved{};
        bool success{true}, lease{true}, ack{true}, commit{true};
        int releaseCalls{}, releaseFails{}, restoreFails{};
        bool dropped{}, stale{}, badReadback{}, throwing{}, cancelOnHold{}, changedBeforeHold{};
        std::vector<std::string> events;
        std::vector<Observation> samples{ hdmi, hdmi, dp, dp, both, both, both, both };
        size_t cursor{};
        bool Ready() const { return !dropped; }
        std::optional<int> ReadSource(bool held)
        {
            if (held) return second;
            if (!start) return std::nullopt;
            if (saved && changedBeforeHold) return 23;
            return !events.empty() && badReadback ? 30 : now;
        }
        void SaveOriginal(int source) { saved = source; }
        bool Hold(int source, int leaseMs)
        {
            Check(source == second && leaseMs == 15000, "bounded hold of the verified input");
            events.push_back("hold");
            if (cancelOnHold) dropped = true;
            return lease;
        }
        bool Delay(int) { return Ready(); }
        bool SwitchVerified(int source)
        {
            now = source;
            events.push_back("switch" + std::to_string(source));
            if (events.size() > 1 && source == saved && restoreFails-- > 0) return false;
            if (source != saved)
            {
                if (throwing) throw 1;
                if (stale) dropped = true;
                return ack && success;
            }
            return true;
        }
        bool Release(int)
        {
            events.push_back("release");
            ++releaseCalls;
            return releaseCalls > releaseFails;
        }
        bool Pulse(int source, int holdMs)
        {
            Check(source == now && holdMs == 800, "pulse on target only");
            events.push_back("pulse");
            return true;
        }
        template<class Predicate>
        std::optional<Observation> Fresh(int ms, int required, Predicate pred)
        {
            int count = 0;
            for (int left = ms / 200; left > 0 && cursor < samples.size(); --left)
            {
                auto const& sample = samples[cursor++];
                count = pred(sample) ? count + 1 : 0;
                if (count == required) return sample;
            }
            return std::nullopt;
        }
        bool Commit() { return commit; }
    };
}

int main()
{
    Check(SourceForPort("hdmi", "HDMI", true, true) == 0, "never guess the HDMI index");
    Check(SourceForPort("hdmi", "HDMI", true, true, 24) == 24, "explicit known source");
    Check(SourceForPort("hdmi", "hdmi-1", true, true, 24) == 23, "explicit label wins");
    Check(SourceForPort("hdmi", "HDMI 2", true, false) == 0, "unsupported port denied");
    Check(SourceForPort("hdmi", "HDMI", true, false) == 23, "unique HDMI index");
    Check(SourceForPort("dp", "DP", true, true) == 29, "DP");
    Check(SourceForPort("usbc", "USB-C", true, true) == 30, "USB-C");
    {
        Driver d;
        Check(Run(d, plan) == Result::Done, "three screens verified");
        Check(d.events == std::vector<std::string>{"hold", "switch29", "release"}, "ordered lease / switch / release");
        Check(d.saved == 24, "preserve HDMI 2 exactly");
    }
    {
        Driver d;
        d.samples = { hdmi, hdmi };
        Check(Run(d, plan) == Result::Restored && d.now == 24, "black DP rolls back HDMI 2");
        Check(d.events == std::vector<std::string>{"hold", "switch29", "pulse", "release", "switch24"},
              "pulse once and restore input after timeout");
    }
    {
        Driver d;
        d.samples.insert(d.samples.begin() + 2, 11, hdmi);
        Check(Run(d, plan) == Result::Done && d.events[2] == "pulse", "late successful DP after one pulse");
    }
    for (int test = 0; test < 11; ++test)
    {
        Driver d;
        switch (test)
        {
        case 0: d.ack = false; break; // real switch, missing acknowledgement
        case 1: d.stale = true; break;
        case 2: d.throwing = true; break;
        case 3: d.badReadback = true; break;
        case 4: d.commit = false; break;
        case 5: d.samples[4].hdmiKey = "unrelated"; break;
        case 6: d.samples[4].builtin = false; break;
        case 7: d.samples[3].dpKey = "unrelated"; break;
        case 8: d.samples[4].external = 1; break;
        case 9: d.samples.pop_back(); break;
        case 10: d.releaseFails = 1; break;
        }
        Check(Run(d, plan) == Result::Restored && d.now == 24 && d.releaseCalls >= 1,
              "negative evidence, session loss and exception each unwind");
    }
    {
        Driver d;
        d.lease = false;
        Check(Run(d, plan) == Result::Failed && d.releaseCalls == 1 && d.now == 24, "lost HPD ACK still releases");
    }
    {
        Driver d;
        d.cancelOnHold = true;
        Check(Run(d, plan) == Result::Failed && d.releaseCalls == 1 && d.now == 24, "cancel before video switch");
    }
    {
        Driver d;
        d.ack = false;
        d.restoreFails = 2;
        Check(Run(d, plan) == Result::Uncertain, "failed rollback never reports restored");
    }
    {
        Driver d;
        d.releaseFails = 4;
        Check(Run(d, plan) == Result::Uncertain && d.now == 24, "lease release failure independent of source recovery");
    }
    {
        Driver d;
        d.start = 0;
        Check(Run(d, plan) == Result::Failed && d.events.empty(), "no original input, no hardware changes");
    }
    {
        Driver d;
        d.samples = { hdmi, hdmi };
        d.now = 29;
        auto retry = plan;
        retry.rescue = 23;
        Check(Run(d, retry) == Result::Restored && d.now == 23, "already black DP returns to previously verified HDMI 1");
    }
    {
        Driver d;
        d.samples[0].hdmiKey = d.samples[1].hdmiKey = "other";
        Check(Run(d, plan) == Result::Failed && d.events.empty(), "unrelated HDMI never interrupted");
    }
    {
        Driver d;
        d.now = 29;
        Check(Run(d, plan) == Result::Failed && d.events.empty(), "black DP with no rescue never issues hold");
    }
    {
        Driver d;
        d.now = 29;
        auto retry = plan;
        retry.rescue = 23;
        d.samples.clear();
        Check(Run(d, retry) == Result::Failed && d.events.empty(), "no telemetry, do not revert a possibly healthy display");
    }
    {
        Driver d;
        d.changedBeforeHold = true;
        Check(Run(d, plan) == Result::Failed && d.events.empty(), "manual switch during preflight");
    }
    {
        Driver d;
        d.second = 29;
        Check(Run(d, plan) == Result::Failed && d.events.empty(), "held screen no longer HDMI");
    }
    {
        Driver d;
        d.now = 29;
        d.samples.clear();
        Check(Run(d, Plan{ 24, false, 0, {}, {} }) == Result::Done && d.now == 24 && d.events.size() == 1,
              "manual Windows recovery needs no OS or peer state");
    }
    {
        Driver d;
        d.now = 29;
        d.samples = { both, both, both, both, both };
        Check(Run(d, plan) == Result::Done && d.events.empty(), "do not reset working displays");
    }
    {
        Driver d;
        d.now = 29;
        d.second = 29;
        d.samples = { dp, dp, hdmi, hdmi, both, both, both, both };
        Check(Run(d, Plan{ 23, true, 0, "landscape", "portrait" }) == Result::Done, "reverse direction");
    }
    {
        Driver d;
        d.samples = { Observation{}, Observation{}, dp, dp, dp, dp, dp, dp };
        Check(Run(d, plan) == Result::Done && !d.releaseCalls, "first external display needs no HPD");
    }
    {
        Driver d;
        auto manual = plan;
        manual.targetKey.clear();
        Check(Run(d, manual) == Result::Done, "missing vertical mapping, independent selection");
    }
    {
        Watch w(true);
        w.Observe(both);
        Check(!w.Fresh(5, 1, [](auto const&) { return true; }), "stale queued telemetry cannot finalize");
        std::thread stop([&] { std::this_thread::sleep_for(std::chrono::milliseconds(5)); w.Cancel(); });
        Check(!w.Delay(1000) && !w.Commit(), "cancellation wakes suspended worker");
        stop.join();
    }
    {
        Watch w(true);
        w.Observe(hdmi);
        Check(!w.Fresh(3500, 1, [](auto const&) { return true; }) && !w.Ready(),
              "local heartbeat timeout without a peer disconnect event");
        w.Observe(both);
        Check(!w.Commit(), "a late heartbeat cannot revive an expired transfer");
    }
    {
        Watch w(false);
        Check(w.Commit() && !w.Cancel(), "a stale cancellation cannot undo a committed switch");
    }
    std::cout << checks << " checks passed\n";
}
