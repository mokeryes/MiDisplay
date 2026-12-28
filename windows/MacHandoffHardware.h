#pragma once

#include "Adb.h"
#include "BleHandoff.h"
#include <chrono>
#include <string_view>
#include <thread>

// Called only on the handoff worker. The authenticated BLE session and any
// fallback ADB serial are bound locally before the worker starts.
// Source readback confirms the input selector only. Mac enumeration must be
// verified separately before declaring the handoff successful.
namespace MacHandoffHardware
{
    struct Target
    {
        std::wstring address;
        BleProtocol::HandoffTransport ble{};
        enum class Channel { None, Bluetooth, Adb };
        mutable Channel lease{ Channel::None };

        bool Available() const { return ble || !address.empty(); }
    };

    namespace Detail
    {
        using Clock = std::chrono::steady_clock;
        using Ms = std::chrono::milliseconds;
        inline constexpr Ms Budget{ 5000 };
        inline constexpr wchar_t SourceQuery[] = L"settings get global mitv.tvplayer.hdmi.last.source";

        inline std::optional<int> ParseSource(std::optional<std::wstring> const& text)
        {
            if (text)
            {
                for (int source : BleProtocol::kValidSourceIds)
                    if (*text == std::to_wstring(source)) return source;
            }
            return std::nullopt;
        }

        enum class Op { Hold, Release, Pulse };

        // TvService can return a successful binder response even if the tool is
        // missing. Require a *new* timestamped record from the already provisioned
        // HpdDirectTool. Never clear Android logs or read unrelated tags.
        inline constexpr wchar_t HpdLog[] =
            L"logcat -d -v threadtime -s HpdDirectTool:I | tail -n 24";

        inline bool Acknowledged(std::wstring_view before, std::wstring_view after,
                                 Op op, std::wstring const& mode, int duration)
        {
            bool accepted = false;
            while (!after.empty())
            {
                auto line = after.substr(0, after.find(L'\n'));
                after.remove_prefix(line.size() + (line.size() < after.size() ? 1 : 0));
                if (!line.empty() && line.back() == L'\r') line.remove_suffix(1);
                if (line.empty() || before.find(line) != before.npos) continue;
                auto tag = line.find(L"HpdDirectTool:");
                if (tag == line.npos) continue;
                auto body = line.substr(tag + std::wstring_view(L"HpdDirectTool:").size());
                while (!body.empty() && body.front() == L' ') body.remove_prefix(1);
                if (body.starts_with(L"FAIL(") || body.starts_with(L"failed to restore ")
                    || body.starts_with(L"origFile corrupt")) return false;
                if (op == Op::Release)
                {
                    if (body.starts_with(L"restored mode=" + mode + L" ")
                        || body.starts_with(L"release directly restored mode=" + mode + L" ")
                        || body == L"release completed via active hold process for " + mode
                        || body == L"release noop (no active lease) for " + mode)
                        accepted = true;
                }
                else if (body.starts_with(L"hold engaged mode=" + mode + L" ")
                         && body.ends_with(L" durationMs=" + std::to_wstring(duration)))
                {
                    accepted = true;
                }
                else if (op == Op::Hold && body.starts_with(L"restored mode=" + mode + L" "))
                {
                    accepted = false;
                }
            }
            return accepted;
        }

        inline bool RunHpdAdb(Target const& target, int source, Op op, int duration, Clock::time_point deadline)
        {
            if (target.address.empty() || Clock::now() >= deadline) return false;
            std::wstring const mode = (source == 23 || source == 24) ? L"hdmi" : L"dp";
            std::vector<std::wstring> args{
                L"CLASSPATH=/data/data/mitv.service/cache/HpdDirectTool.jar",
                L"/system/bin/app_process", L"/data/data/mitv.service/cache", L"HpdDirectTool",
                op == Op::Hold ? L"hold" : op == Op::Pulse ? L"pulse" : L"release", mode
            };
            if (op != Op::Release) args.push_back(std::to_wstring(duration));
            return Adb::WithDeviceShell(target.address, deadline, [&](Adb::ShellCall const& shell) {
                auto const before = shell(HpdLog, 900);
                // Always attempt release, even if logging is unavailable.
                if (op != Op::Release && (!before || Clock::now() + Ms{ 500 } >= deadline)) return false;
                // Some firmware waits on the remote hold. Limit the local wait
                // and look for the actual register-write acknowledgement.
                shell(Adb::TvServiceCommand(args), 1200);
                if (!before) return false;
                while (Clock::now() < deadline)
                {
                    auto const after = shell(HpdLog, 800);
                    if (after && Acknowledged(*before, *after, op, mode, duration)) return true;
                    if (Clock::now() + Ms{ 110 } >= deadline) break;
                    std::this_thread::sleep_for(Ms{ 110 });
                }
                return false;
            });
        }
        inline bool Accepted(BleProtocol::HandoffReply const& result, BleProtocol::CommandName expected)
        {
            return result.started && result.response && result.response->cmd == expected && result.response->ok;
        }

        inline bool CanRetryWrite(BleProtocol::HandoffReply const& result, BleProtocol::CommandName expected)
        {
            if (!result.started) return true;
            if (!result.response || result.response->ok || result.response->cmd != expected) return false;
            // Only fall back if the monitor explicitly declined to dispatch.
            // "not_applied" may be a delayed switch, not a safe second write.
            auto const& error = result.response->err;
            return BleProtocol::IsUnknownCommandError(error) || error == "unsupported" || error == "unavailable";
        }

        inline bool RunHpd(Target const& target, int source, Op op, int duration)
        {
            using Command = BleProtocol::Command;
            using Channel = Target::Channel;
            if (!BleProtocol::IsValidSourceId(source)) return false;
            auto const command = op == Op::Hold ? Command::HpdHold(source, duration) :
                op == Op::Pulse ? Command::HpdPulse(source, duration) : Command::HpdRelease(source);
            if (!command.Encode()) return false;
            auto const deadline = Clock::now() + Budget;
            bool const adbFirst = op == Op::Release && target.lease == Channel::Adb;
            if (adbFirst && RunHpdAdb(target, source, op, duration, target.ble ? deadline - Ms{650} : deadline))
                return true;
            if (target.ble)
            {
                // Android dispatches hold/pulse asynchronously. The ACK
                // only signals acceptance. Mac scanout checks remain mandatory.
                if (op == Op::Hold) target.lease = Channel::Bluetooth;
                auto const result = target.ble(command, op == Op::Release && !target.address.empty() && !adbFirst
                                               ? deadline - Ms{1400} : deadline);
                if (Accepted(result, command.name)) return true;
                // Only release is idempotent if the original ACK was lost.
                if (op != Op::Release && !CanRetryWrite(result, command.name)) return false;
            }
            if (adbFirst || target.address.empty()) return false;
            if (op == Op::Hold) target.lease = Channel::Adb;
            return RunHpdAdb(target, source, op, duration, deadline);
        }
    }

    inline std::optional<int> ReadSource(Target const& target,
                                         Detail::Clock::time_point deadline = Detail::Clock::now() + Detail::Ms{2500})
    {
        if (target.ble && Detail::Clock::now() < deadline)
        {
            auto const until = target.address.empty()
                ? deadline
                : (std::min)(deadline, Detail::Clock::now() + Detail::Ms{1200});
            auto const state = target.ble(BleProtocol::Command::State(), until);
            if (Detail::Accepted(state, BleProtocol::CommandName::State)
                && BleProtocol::IsValidSourceId(state.response->source.value_or(0)))
                return state.response->source;
        }
        if (target.address.empty() || Detail::Clock::now() >= deadline) return std::nullopt;
        std::optional<int> result;
        Adb::WithDeviceShell(target.address, deadline,
            [&](Adb::ShellCall const& shell) {
                result = Detail::ParseSource(shell(Detail::SourceQuery, 1500));
                return result.has_value();
            });
        return result;
    }

    inline bool SwitchSource(Target const& target, int source)
    {
        if (!BleProtocol::IsValidSourceId(source)) return false;
        auto const deadline = Detail::Clock::now() + Detail::Budget;
        if (target.ble)
        {
            auto const bleUntil = target.address.empty()
                ? deadline
                : (std::min)(deadline, Detail::Clock::now() + Detail::Ms{3000});
            auto const result = target.ble(BleProtocol::Command::Source(source), bleUntil);
            if (result.started && result.response && result.response->cmd == BleProtocol::CommandName::Source
                && !result.response->ok && result.response->err == BleProtocol::kInvalidArgumentError)
            {
                return false;
            }
            if (Detail::Accepted(result, BleProtocol::CommandName::Source))
            {
                if (result.response->source == source) return true;
                for (int i = 0; i < 6 && Detail::Clock::now() < deadline; ++i)
                {
                    if (ReadSource(target, deadline) == source) return true;
                    if (i == 5 || Detail::Clock::now() + Detail::Ms{120} >= deadline) break;
                    std::this_thread::sleep_for(Detail::Ms{120});
                }
                if (target.address.empty()) return false;
            }
            else if (result.started && result.response
                && result.response->cmd == BleProtocol::CommandName::Source
                && result.response->err == "not_applied")
            {
                // Briefly verify whether a delayed switch already landed; if not,
                // fall back to Wireless ADB just like main's SwitchSourceForEntry.
                for (int i = 0; i < 2 && Detail::Clock::now() < deadline; ++i)
                {
                    if (ReadSource(target, (std::min)(deadline, Detail::Clock::now() + Detail::Ms{600})) == source)
                        return true;
                    if (i == 1 || Detail::Clock::now() + Detail::Ms{120} >= deadline) break;
                    std::this_thread::sleep_for(Detail::Ms{120});
                }
                if (target.address.empty()) return false;
            }
            else if (target.address.empty())
            {
                return false;
            }
        }
        if (target.address.empty() || Detail::Clock::now() >= deadline) return false;
        return Adb::WithDeviceShell(target.address, deadline, [&](Adb::ShellCall const& shell) {
            auto const current = Detail::ParseSource(shell(Detail::SourceQuery, 600));
            if (Detail::Clock::now() + Detail::Ms{ 500 } >= deadline) return false;
            // A retry on the same input still needs to foreground the player.
            // Keep force-stop and restart together even if the client times out.
            std::wstring command;
            if (!current || *current != source) command = L"am force-stop com.xiaomi.mitv.tvplayer; ";
            command += L"am start -a com.xiaomi.mitv.tvplayer.EXTSRC_PLAY "
                       L"-n com.xiaomi.mitv.tvplayer/.ExternalSourceActivity --ei input ";
            command += std::to_wstring(source) + L" -f 0x10000000";
            auto const start = shell(command, 1500);
            if (!start || start->find(L"Error:") != start->npos
                || start->find(L"Exception") != start->npos) return false;
            while (Detail::Clock::now() + Detail::Ms{ 120 } < deadline)
            {
                std::this_thread::sleep_for(Detail::Ms{ 120 });
                if (Detail::ParseSource(shell(Detail::SourceQuery, 800)) == source) return true;
            }
            return false;
        });
    }

    inline bool Hold(Target const& target, int source, int leaseMs)
    {
        return Detail::RunHpd(target, source, Detail::Op::Hold, leaseMs);
    }

    inline bool Release(Target const& target, int source)
    {
        return Detail::RunHpd(target, source, Detail::Op::Release, 0);
    }

    inline bool Pulse(Target const& target, int source, int holdMs)
    {
        return Detail::RunHpd(target, source, Detail::Op::Pulse, holdMs);
    }
}
