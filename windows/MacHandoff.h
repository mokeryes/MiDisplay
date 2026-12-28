#pragma once

// No Win32/ADB dependencies. This procedure also runs against deterministic fakes.
// The sender owns both the HPD lease and the rollback. It must not depend on a
// reply (or on either OS still enumerating the target) to release/restore them.
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace MacHandoff
{
    enum class Result { Failed, Done, Restored, Uncertain };
    enum class Step { None, Wake, Pulse, Release, Finish };

    inline const char* WireResult(Result result)
    {
        switch (result)
        {
        case Result::Done: return "done";
        case Result::Restored: return "restored";
        case Result::Uncertain: return "uncertain";
        default: return "failed";
        }
    }

    inline bool IsDp(int source) { return source == 29 || source == 30; }
    inline bool IsHdmi(int source) { return source == 23 || source == 24; }
    inline bool Valid(int source) { return IsDp(source) || IsHdmi(source); }

    // A generic "HDMI" on a dual-input monitor is not evidence of HDMI 1.
    // An explicitly chosen hardware input is always an exact code.
    inline int SourceForPort(std::string_view kind, std::string_view label,
                             bool hdmi1, bool hdmi2, int confirmed = 0)
    {
        if (kind == "dp") return 29;
        if (kind == "usbc") return 30;
        if (kind != "hdmi") return 0;
        std::string name;
        for (auto ch : label)
            if (ch != ' ' && ch != '\t' && ch != '-')
                name.push_back(ch >= 'a' && ch <= 'z' ? static_cast<char>(ch - 'a' + 'A') : ch);
        if (name == "HDMI1") return hdmi1 ? 23 : 0;
        if (name == "HDMI2") return hdmi2 ? 24 : 0;
        if (hdmi1 && confirmed == 23) return 23;
        if (hdmi2 && confirmed == 24) return 24;
        return hdmi1 != hdmi2 ? (hdmi1 ? 23 : 24) : 0;
    }

    struct Observation
    {
        unsigned hdmi{}, dp{}, external{};
        bool builtin{};
        std::string hdmiKey, dpKey;
        bool operator==(Observation const&) const = default;
    };

    struct Plan
    {
        int target{};
        bool toMac{};
        // Only a verified prior input can rescue a retry on an already-black DP.
        int rescue{};
        std::string targetKey; // Mac endpoint, if confirmed
        std::string heldKey;   // Mac endpoint of an independently identified second screen
        int holderSource{};    // Nonzero only for a Mac-coordinated manual rebuild
        int catalogSource{};   // Last target source advertised with this proxy handle
    };

    inline bool TargetActive(Observation const& sample, Plan const& plan)
    {
        bool const dp = IsDp(plan.target);
        auto const& key = dp ? sample.dpKey : sample.hdmiKey;
        return sample.external && (dp ? sample.dp : sample.hdmi) == 1
            && !key.empty() && (plan.targetKey.empty() || plan.targetKey == key);
    }

    inline bool Converged(Observation const& sample, Observation const& start, Plan const& plan)
    {
        if (!TargetActive(sample, plan) || (start.builtin && !sample.builtin)) return false;
        if (sample.external < start.external) return false;
        if (!start.external) return true;
        bool const dp = IsDp(plan.target);
        auto const& previous = dp ? start.hdmiKey : start.dpKey;
        if (previous.empty()) return start.external == 1 && TargetActive(start, plan);
        return sample.hdmi == 1 && sample.dp == 1 && sample.external >= 2
            && previous == (dp ? sample.hdmiKey : sample.dpKey)
            && sample.dpKey != sample.hdmiKey;
    }

    // A new set of consecutive observations is required after each physical
    // change. An old "DP active" heartbeat cannot complete a new operation.
    template<bool Proxy = false, class Driver>
    Result Run(Driver& d, Plan const& plan) noexcept
    {
        bool releaseDue = false, restoreDue = false;
        int original = 0, held = 0;
        auto release = [&]() noexcept {
            if (!releaseDue) return true;
            try
            {
                if (d.Release(held)) releaseDue = false;
            }
            catch (...) {}
            return !releaseDue;
        };
        auto unwind = [&]() noexcept {
            if (!release()) release();
            if (!restoreDue || original == plan.target)
                return releaseDue || restoreDue ? Result::Uncertain : Result::Failed;
            for (int attempt = 0; attempt != 2; ++attempt)
            {
                try
                {
                    if (d.SwitchVerified(original))
                        return releaseDue ? Result::Uncertain : Result::Restored;
                }
                catch (...) {}
            }
            return Result::Uncertain;
        };

        try
        {
            if (!Valid(plan.target) || !d.Ready() || Proxy != (plan.holderSource != 0)) return Result::Failed;
            if constexpr (Proxy)
            {
                if (!plan.toMac || !Valid(plan.holderSource) || IsDp(plan.holderSource) == IsDp(plan.target)
                    || plan.heldKey.empty() || plan.heldKey == plan.targetKey) return Result::Failed;
            }
            auto const before = d.ReadSource(false);
            if (!before || !Valid(*before) || !d.Ready()) return Result::Failed;
            if constexpr (Proxy)
                if (*before != plan.catalogSource) return Result::Failed;
            original = *before;
            if (!plan.toMac)
            {
                // An independent hardware override must never dispatch a group
                // switch or require a video heartbeat to return to Windows.
                d.SaveOriginal(original);
                restoreDue = true;
                return d.SwitchVerified(plan.target) ? Result::Done : unwind();
            }

            if (original == plan.target && Valid(plan.rescue)
                && IsDp(plan.rescue) != IsDp(plan.target))
            {
                original = plan.rescue;
            }
            d.SaveOriginal(original);
            std::optional<Observation> previous;
            auto const first = d.Fresh(2600, 1, [&](Observation const& sample) {
                bool const stable = previous == sample;
                previous = sample;
                return stable;
            });
            if (!first || !d.Ready()) return unwind();
            bool const wantDp = IsDp(plan.target);
            bool const onOtherInput = (wantDp ? first->hdmi : first->dp) != 0;
            bool const onTargetFamily = (wantDp ? first->dp : first->hdmi) != 0;
            if constexpr (Proxy)
            {
                // A rebuild interrupts the sole, positively identified external
                // display so Mac's TopologyRebuildCoordinator can wake the second one
                // (works both with built-in open and in clamshell mode, matching main).
                if (first->external != 1 || !onOtherInput || onTargetFamily)
                    return Result::Failed;
            }
            if (onTargetFamily && (plan.targetKey.empty() || !TargetActive(*first, plan)))
            {
                // A different live DP must not be mistaken for the requested panel.
                return Result::Failed;
            }
            if (first->external && !onOtherInput && !onTargetFamily) return Result::Failed;
            if (onTargetFamily && *before == plan.target)
            {
                // Do not reconfigure a known-good screen or revert a healthy
                // handoff just because a previous source is still remembered.
                auto stable = d.Fresh(1600, 3, [&](Observation const& s) {
                    return Converged(s, *first, plan);
                });
                return stable && d.Commit() ? Result::Done : Result::Failed;
            }
            // Already on a black input with no known way back. An independent
            // manual selection is still available, but do not release another
            // working screen or pulse the target on a guess.
            if (original == plan.target) return Result::Failed;
            restoreDue = !Proxy && *before == plan.target && original != plan.target;
            if (onOtherInput && !onTargetFamily)
            {
                auto const& activeKey = wantDp ? first->hdmiKey : first->dpKey;
                if (first->external != 1 || activeKey.empty() || plan.heldKey != activeKey
                    || plan.targetKey == activeKey) return unwind();
                auto const current = d.ReadSource(true);
                if (!current || !(wantDp ? IsHdmi(*current) : IsDp(*current)) || !d.Ready())
                    return unwind();
                if constexpr (Proxy)
                    if (*current != plan.holderSource) return unwind();
                // The remote may have changed inputs during transport checks.
                if (d.ReadSource(false) != before) return Result::Failed;
                if (!d.Ready()) return unwind();
                held = *current;
                if constexpr (Proxy) restoreDue = *before == plan.target;
                // A lost acknowledgement can hide a real hold. Arm cleanup first.
                releaseDue = true;
                if (!d.Hold(held, 15000) || !d.Ready()) return unwind();
                if constexpr (Proxy)
                {
                    // All lead/settle delays and pulse decisions belong to
                    // TopologyRebuildCoordinator.run on the Mac.
                    if (d.Advance("held") != Step::Wake || !d.Ready()
                        || d.ReadSource(false) != before) return unwind();
                }
                else if (!d.Delay(600)) return unwind();
            }
            if (!d.Ready()) return unwind();
            restoreDue = true;
            if (!d.SwitchVerified(plan.target) || !d.Ready()) return unwind();
            std::optional<Observation> target;
            if constexpr (Proxy)
            {
                auto step = d.Advance("awake");
                if (step == Step::Pulse)
                {
                    if (!d.Ready() || !d.Pulse(plan.target, 800) || !d.Ready()) return unwind();
                    step = d.Advance("pulsed");
                }
                if (step != Step::Release || !d.Ready() || !release()
                    || d.Advance("released") != Step::Finish || !d.Ready()) return unwind();
                // Mac's TopologyRebuildCoordinator already verified dual-screen
                // convergence (3 consecutive ticks with externalCount >= 2) before
                // sending Finish. Never revert a working rebuild on a late readback stall.
                return d.Commit() ? Result::Done : unwind();
            }
            else
            {
                auto active = [&](Observation const& s) { return TargetActive(s, plan); };
                target = d.Fresh(2200, 2, active);
                if (!target && d.Ready())
                {
                    if (!d.Pulse(plan.target, 800)) return unwind();
                    target = d.Fresh(5000, 2, active);
                }
                if (!target || !d.Ready() || !release() || !d.Delay(900)) return unwind();
            }
            auto converged = [&](Observation const& s) {
                if (!Converged(s, *first, plan) || (Proxy && s.external != 2)) return false;
                if (!target) target = s;
                return wantDp ? s.dpKey == target->dpKey : s.hdmiKey == target->hdmiKey;
            };
            auto const end = d.Fresh(Proxy ? 2200 : 8000, 3, converged);
            if (!end || !d.Ready() || d.ReadSource(false) != plan.target
                || !d.Fresh(1200, 1, converged) || !d.Commit())
                return unwind();
            return Result::Done;
        }
        catch (...) { return unwind(); }
    }
}
