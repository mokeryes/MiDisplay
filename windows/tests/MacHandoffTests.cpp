// clang++ -std=c++20 -pthread windows/tests/MacHandoffTests.cpp -o /tmp/mac-handoff-test
// No device, user profile, PeerLink or shell dependencies.
#include "../MacHandoffSession.h"
#include "../MacHandoffBinding.h"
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

    struct ProxyDriver : Driver
    {
        std::vector<Step> commands{ Step::Wake, Step::Release, Step::Finish };
        size_t next{};
        bool loseHolder{};
        bool Delay(int) { Check(false, "no independent Windows rebuild timing"); return false; }
        Step Advance(std::string_view ack)
        {
            events.emplace_back(ack);
            if (ack == "released" && loseHolder) ++second;
            return next < commands.size() ? commands[next++] : Step::None;
        }
    };
}

int main()
{
    {
        struct Profile
        {
            std::string bleDeviceId, bleAddress;
            std::wstring adb;
            bool HasValidBle() const { return !bleDeviceId.empty(); }
            bool HasValidAdb() const { return !adb.empty(); }
            std::optional<std::wstring> NormalizedAdbAddress() const { return adb; }
        };
        Profile portrait{ "A1-B2-C3-D4", "aa:bb:cc:dd:ee:01", {} };
        Profile landscape{ "00000001", "AA:BB:CC:DD:EE:02", L"192.0.2.12:5555" };
        Check(Reachable(portrait, true, false).Online(), "BLE alone controls an unmerged target");
        Check(!Reachable(portrait, false, true).Online(), "ignore stale ADB health without a profile");
        Check(Reachable(landscape, true, false).Online(), "BLE stays available when configured ADB is offline");
        Check(Reachable(landscape, false, true).Online(), "holder can use a different transport");
        Check(!Reachable(landscape, false, false).Online(), "no link means no hardware operation");
        Check(!Identity(portrait).Overlaps(Identity(landscape)), "separate identities");
        landscape.adb.clear();
        Check(!Identity(portrait).Overlaps(Identity(landscape)), "empty ADB addresses are not a collision");
        auto other = landscape;
        other.bleDeviceId = "a1b2c3d4";
        Check(Identity(portrait).Overlaps(Identity(other)), "same normalized Bluetooth ID");
        other = landscape;
        other.bleAddress = "AA:BB:CC:DD:EE:01";
        Check(Identity(portrait).Overlaps(Identity(other)), "same Bluetooth address");
        portrait.adb = landscape.adb = L"192.0.2.12:5555";
        Check(Identity(portrait).Overlaps(Identity(landscape)), "conflicting fallback identity");
    }
    Check(SourceForPort("hdmi", "HDMI", true, true) == 0, "never guess the HDMI index");
    Check(SourceForPort("hdmi", "HDMI", true, true, 24) == 24, "explicit known source");
    Check(SourceForPort("hdmi", "hdmi-1", true, true, 24) == 23, "explicit label wins");
    Check(SourceForPort("hdmi", "HDMI 2", true, false) == 0, "unsupported port denied");
    Check(SourceForPort("hdmi", "HDMI", true, false) == 23, "unique HDMI index");
    Check(SourceForPort("dp", "DP", true, true) == 29, "DP");
    Check(SourceForPort("usbc", "USB-C", true, true) == 30, "USB-C");
    Plan const proxy{ 29, true, 0, "", "landscape", 23, 24 };
    {
        PeerProtocol::PhysicalTopologyConfig config;
        auto resolve = [&](bool target) {
            return MacEndpoint(config, "win", target ? "portrait-win" : "landscape-win", "mac",
                BleProtocol::kDefaultSupportedInputsMask, proxy, target);
        };
        Check(!resolve(false) && resolve(true) == "", "unmerged target allowed, unmerged holder rejected");
        PeerProtocol::PhysicalMergedGroup group;
        group.endpointKeys = { "win|LANDSCAPE-WIN", "mac|Landscape" };
        group.ports = { { "a", "hdmi", "HDMI", "mac", "mac|Landscape", true, true },
                        { "b", "dp", "DP", "win", "win|landscape-win", true, true } };
        config.mergedGroups = {group};
        Check(resolve(false) == "landscape", "confirmed generic HDMI with exact requested index");
        config.mergedGroups.front().ports.front().label = "HDMI 2";
        Check(!resolve(false), "explicit HDMI index mismatch");
        config.mergedGroups = {group, group};
        Check(!resolve(false), "ambiguous group");
        config.mergedGroups = {group};
        config.mergedGroups.front().ports.front().confirmed = false;
        Check(!resolve(false), "unconfirmed endpoint");
        config.mergedGroups = {group};
        config.mergedGroups.front().ports.back().confirmed = false;
        Check(!resolve(false), "unconfirmed Windows endpoint");
        config.mergedGroups = {group};
        config.mergedGroups.front().ports.front().endpointKey = "mac|Unrelated";
        Check(!resolve(false), "endpoint must belong to confirmed group");
        config.mergedGroups = {group};
        config.mergedGroups.front().ports.front().hostId = "different-peer";
        Check(!resolve(false), "holder on another host");
        config.mergedGroups = {group};
        config.mergedGroups.front().ports.push_back(group.ports.front());
        Check(!resolve(false), "duplicate Mac endpoint");
        group.endpointKeys[0] = "win|portrait-win";
        config.mergedGroups = {group};
        Check(!resolve(true), "known target on a conflicting input is not unmerged");
    }
    {
        ProxyDriver d;
        Check(Run<true>(d, proxy) == Result::Done && d.saved == 24, "unmerged target via manual proxy");
        Check(d.events == std::vector<std::string>{"hold","held","switch29","awake","release","released"},
              "no target write before wake; no unsolicited pulse");
    }
    {
        ProxyDriver d;
        d.commands = { Step::Wake, Step::Pulse, Step::Release, Step::Finish };
        Check(Run<true>(d, proxy) == Result::Done, "Mac explicitly requests one pulse");
        Check(d.events == std::vector<std::string>{"hold","held","switch29","awake","pulse","pulsed","release","released"},
              "ACK each operation after success");
    }
    {
        ProxyDriver d;
        d.samples = {dp, dp, both, both, both, both};
        d.now = 29;
        d.second = 29;
        Check(Run<true>(d, Plan{ 23, true, 0, "landscape", "portrait", 29, 29 }) == Result::Done,
              "reverse family");
    }
    for (int test = 0; test < 12; ++test)
    {
        ProxyDriver d;
        auto p = proxy;
        switch (test)
        {
        case 0: d.second = 24; break;
        case 1: p.heldKey = "not-the-holder"; break;
        case 2: p.heldKey.clear(); break;
        case 3: p.targetKey = p.heldKey; break;
        case 4: d.samples = {both, both}; break;
        case 5: d.samples = {dp, dp}; break;
        case 6: d.samples = {Observation{}, Observation{}}; break;
        case 7: d.now = p.catalogSource = 29; break;
        case 8: p.holderSource = 30; break;
        case 9: p.toMac = false; break;
        case 10: d.changedBeforeHold = true; break;
        case 11: d.now = 23; break; // input changed after the user selected the panel
        }
        Check(Run<true>(d, p) == Result::Failed && d.events.empty(), "unsafe preflight issues no hardware writes");
    }
    {
        ProxyDriver d;
        d.samples[0].builtin = d.samples[1].builtin = false;
        Check(Run<true>(d, proxy) == Result::Done, "clamshell mode proxy rebuild succeeds");
    }
    {
        ProxyDriver d;
        d.commands.clear();
        Check(Run<true>(d, proxy) == Result::Failed && d.events == std::vector<std::string>{"hold","held","release"},
              "lost wake releases without target write");
    }
    {
        ProxyDriver d;
        d.now = 29;
        auto p = proxy;
        p.rescue = 24;
        p.catalogSource = 29;
        d.commands.clear();
        Check(Run<true>(d, p) == Result::Restored && d.now == 24 && d.releaseCalls == 1,
              "cancelled retry on black input restores previous verified source");
    }
    {
        ProxyDriver d;
        d.now = 29;
        auto p = proxy;
        p.rescue = 23;
        p.catalogSource = 29;
        Check(Run<true>(d, p) == Result::Done && d.now == 29 && d.releaseCalls == 1,
              "proxy rebuild wakes dark DP target already on DP when rescue input is known");
    }
    for (int test = 0; test < 7; ++test)
    {
        ProxyDriver d;
        auto p = proxy;
        switch (test)
        {
        case 0: d.commands = {Step::Wake}; break;
        case 1: d.commands.pop_back(); break;
        case 2: d.commands = {Step::Wake, Step::Pulse, Step::Pulse}; break;
        case 3: d.releaseFails = 1; break;
        case 4: d.ack = false; break;
        case 5: d.stale = true; break;
        case 6: d.commit = false; break;
        }
        Check(Run<true>(d, p) == Result::Restored && d.now == 24 && d.releaseCalls && d.events.back() == "switch24",
              "proxy failure before Mac finish releases HPD and restores");
    }
    {
        // Once Mac's TopologyRebuildCoordinator confirmed dual-screen convergence and sent Finish,
        // a late telemetry jitter must not revert a working screen back to Windows.
        ProxyDriver d;
        d.samples.resize(2);
        Check(Run<true>(d, proxy) == Result::Done && d.now == 29 && d.releaseCalls == 1,
              "proxy commits cleanly after Mac Finish without redundant revert");
    }
    {
        ProxyDriver d;
        d.commands = {Step::Wake};
        d.restoreFails = 2;
        Check(Run<true>(d, proxy) == Result::Uncertain, "failed proxy rollback cannot report success");
    }
    {
        Watch w(true);
        Check(!w.Submit("wake") && !w.Ready(), "premature command aborts a transfer");
    }
    {
        Watch w(true);
        Check(w.Arm("held") && w.Submit("wake") && !w.Submit("wake")
              && w.WaitCommand() == Step::None, "duplicate command cannot issue two writes");
    }
    {
        Watch w(true);
        Check(w.StartLease(15000) && w.Arm("held") && w.Submit("wake") && w.WaitCommand() == Step::Wake,
              "one wake authorized by a hold ACK");
        Check(w.Arm("awake") && w.Submit("pulse") && w.WaitCommand() == Step::Pulse,
              "optional pulse authorized after verified wake");
        Check(w.Arm("pulsed") && !w.Submit("pulse") && !w.Ready(), "no second pulse");
    }
    {
        Watch w(true);
        Check(w.StartLease(5) && w.Arm("held") && w.WaitCommand() == Step::None
              && !w.Ready() && !w.Submit("wake"), "lease expires even on a live link");
    }
    {
        Watch w(true);
        Check(w.Arm("released") && w.Submit("finish") && w.WaitCommand() == Step::Finish
              && w.Commit() && !w.Submit("finish"), "terminal command is single-use");
    }
    {
        Watch w(true);
        std::thread stop([&] { std::this_thread::sleep_for(std::chrono::milliseconds(5)); w.Cancel(); });
        Check(w.WaitCommand() == Step::None, "link loss interrupts a pending command");
        stop.join();
    }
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
        Watch w(true, 200);
        w.Observe(hdmi);
        Check(!w.Fresh(500, 1, [](auto const&) { return true; }) && !w.Ready(),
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
