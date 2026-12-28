// Standalone C++20 tests. Do not link Adb.cpp. This fake never spawns a process.
#include "../MacHandoffHardware.h"
#include <cstdlib>
#include <iostream>

namespace
{
    using namespace MacHandoffHardware;
    using Text = std::optional<std::wstring>;
    Target const panel{ L"192.0.2.5:5555" };
    int checks = 0;
    int turns = 0;
    bool staleSource = false;
    std::vector<std::wstring> commands;
    std::vector<Text> replies;

    void Check(bool condition, char const* message)
    {
        if (!condition)
        {
            std::cerr << "FAILED: " << message << "\n";
            std::exit(1);
        }
        ++checks;
    }

    void Prepare(std::vector<Text> sequence)
    {
        commands.clear();
        replies = std::move(sequence);
    }
}

bool Adb::WithDeviceShell(std::wstring const& address, std::chrono::steady_clock::time_point deadline,
                          std::function<bool(ShellCall const&)> const& operation)
{
    Check(address == panel.address, "serial selected from profile");
    auto remaining = deadline - std::chrono::steady_clock::now();
    Check(remaining > std::chrono::milliseconds{0} && remaining <= std::chrono::seconds{6}, "bounded device turn");
    ++turns;
    return operation([](std::wstring const& command, int timeout) -> Text {
        if (staleSource && command == MacHandoffHardware::Detail::SourceQuery)
            return L"23";
        Check(timeout > 0 && timeout <= 5000, "bounded ADB call");
        Check(!replies.empty(), "unexpected ADB call");
        commands.push_back(command);
        Text reply = replies.front();
        replies.erase(replies.begin());
        return reply;
    });
}

int main()
{
    using namespace MacHandoffHardware;
    Check(!Hold(panel, 23, 499) && !Hold(panel, 23, 15001) && !Hold(panel, -1, 12000), "invalid HPD lease");
    Check(!Pulse(panel, 29, 0) && !Pulse(panel, 29, 5001) && !Release(panel, 0), "invalid HPD request");
    Check(!SwitchSource(panel, 1) && !SwitchSource(panel, 99999) && !turns, "unsupported inputs denied before shell");
    for (auto source : { 23, 24, 29, 30 })
    {
        Prepare({std::to_wstring(source)});
        Check(ReadSource(panel) == source, "read exact input ID");
    }
    for (Text const& raw : std::vector<Text>{std::nullopt, L"", L"null", L"0", L"HDMI", L"29junk", L"23\n29"})
    {
        Prepare({raw});
        Check(!ReadSource(panel), "ambiguous input must block handoff");
    }

    Prepare({L"24", L"Starting: Intent", L"24", L"29"});
    Check(SwitchSource(panel, 29), "switch waits past stale readback");
    Check(commands[1].find(L"am force-stop ") == 0 && commands[1].find(L"--ei input 29 ") != std::wstring::npos,
          "select DP only");
    Prepare({L"29", L"Starting: Intent", L"24"});
    Check(SwitchSource(panel, 24) && commands[1].find(L"--ei input 24 ") != std::wstring::npos,
          "restore original HDMI 2, not guessed HDMI 1");
    Prepare({L"29", L"Starting: Intent", L"29"});
    Check(SwitchSource(panel, 29) && commands[1].starts_with(L"am start "), "reassert foreground without force-stop");
    Prepare({L"23", L"Error: unable to resolve Intent"});
    Check(!SwitchSource(panel, 29), "reject activity launch failure");
    Prepare({L"23", std::nullopt});
    Check(!SwitchSource(panel, 29), "reject missing response");
    Prepare({L"Starting: Intent"});
    staleSource = true;
    auto const began = Detail::Clock::now();
    Check(!SwitchSource(panel, 29), "activity dispatch without readback cannot commit");
    Check(Detail::Clock::now() - began < std::chrono::seconds{6}, "bounded stale readback timeout");
    staleSource = false;

    std::wstring const old = L"12-28 11:00:00.000 1 2 I HpdDirectTool: hold engaged mode=hdmi orig=3 alt=0 durationMs=15000";
    std::wstring const fresh = L"12-28 11:01:00.123 3 4 I HpdDirectTool: hold engaged mode=hdmi orig=3 alt=0 durationMs=15000";
    std::wstring const restored = L"12-28 11:01:01.999 3 4 I HpdDirectTool: restored mode=hdmi g_fusion_picture__hdmi_edid_version=3";
    using Detail::Acknowledged;
    using Detail::Op;
    Check(!Acknowledged(old, old, Op::Hold, L"hdmi", 15000), "reject replay from log buffer");
    Check(!Acknowledged(old, fresh, Op::Hold, L"dp", 15000), "reject unrelated HPD port");
    Check(!Acknowledged(old, fresh, Op::Hold, L"hdmi", 5000), "reject wrong lease duration");
    Check(!Acknowledged(old, fresh + L"\n" + restored, Op::Hold, L"hdmi", 15000), "reject already released lease");
    Check(!Acknowledged(old, L"HpdDirectTool: failed to restore hdmi\n" + restored, Op::Release, L"hdmi", 0),
          "report a restoration failure");
    Prepare({old, L"Result: Parcel", old, old + L"\r\n" + fresh});
    Check(Hold(panel, 23, 15000), "confirm a fresh remote lease");
    Check(commands[1].find(L"HpdDirectTool\\${IFS}hold\\${IFS}hdmi\\${IFS}15000") != std::wstring::npos, "hold serialisation");
    Prepare({fresh, L"Result: Parcel", restored});
    Check(Release(panel, 24), "observe restoration");
    Prepare({std::nullopt, L"Result: Parcel"});
    Check(!Release(panel, 24) && commands.size() == 2 && commands[1].find(L"release") != std::wstring::npos,
          "still issue release if no logs");
    Prepare({std::nullopt});
    Check(!Hold(panel, 23, 12000) && commands.size() == 1, "hold needs observable transport");
    Prepare({old, L"Result: Parcel", L"04-12 11:02:02.123 3 4 I HpdDirectTool: hold engaged mode=dp orig=2 alt=1 durationMs=800"});
    Check(Pulse(panel, 29, 800), "verified DP wake pulse");
    Check(commands[1].find(L"pulse\\${IFS}dp\\${IFS}800") != std::wstring::npos, "pulse serialisation");
    Check(replies.empty(), "all mock replies used");

    using BleProtocol::Command;
    using BleProtocol::Response;
    using BleProtocol::HandoffReply;
    using BleProtocol::HandoffTicket;
    using namespace std::chrono_literals;
    Check(Command::HpdHold(23, 15000).Encode() == "HPD_HOLD 23 15000\n", "BLE HDMI hold");
    Check(Command::HpdRelease(24).Encode() == "HPD_RELEASE 24\n", "BLE HDMI release");
    Check(Command::HpdPulse(29, 800).Encode() == "HPD_PULSE 29 800\n", "BLE DP pulse");
    Check(Command::HpdRelease(0).Encode() == "HPD_RELEASE 0\n", "Android current source syntax");
    Check(!Command::HpdHold(23, 499).Encode() && !Command::HpdHold(24, 15001).Encode()
          && !Command::HpdPulse(29, 299).Encode() && !Command::HpdPulse(30, 5001).Encode()
          && !Command::HpdRelease(25).Encode(), "BLE input and timing limits");
    auto const state = Response::Decode(R"({"cmd":"STATE","ok":true,"source":29})");
    auto const stale = Response::Decode(R"({"cmd":"STATE","ok":true,"source":23})");
    auto const noInput = Response::Decode(R"({"cmd":"STATE","ok":true})");
    auto const source = Response::Decode(R"({"cmd":"SOURCE","ok":true,"source":29})");
    auto const sourceNoVal = Response::Decode(R"({"cmd":"SOURCE","ok":true})");
    auto const pending = Response::Decode(R"({"cmd":"SOURCE","ok":false,"source":23,"err":"not_applied"})");
    auto const refused = Response::Decode(R"({"cmd":"SOURCE","ok":false,"err":"invalid_argument"})");
    auto const held = Response::Decode(R"({"cmd":"HPD_HOLD","ok":true})");
    auto const released = Response::Decode(R"({"cmd":"HPD_RELEASE","ok":true})");
    auto const pulsed = Response::Decode(R"({"cmd":"HPD_PULSE","ok":true})");
    auto const unsupported = Response::Decode(R"({"cmd":"HPD_HOLD","ok":false,"err":"unknown_command"})");
    Check(state && stale && noInput && source && sourceNoVal && pending && refused && held && released && pulsed && unsupported,
          "BLE decode");

    std::vector<std::string> sent;
    std::vector<HandoffReply> notifications;
    BleProtocol::HandoffTransport const ble = [&](Command const& command, Detail::Clock::time_point until) {
        auto remaining = until - Detail::Clock::now();
        Check(remaining > 0ms && remaining <= Detail::Budget, "bounded BLE command");
        Check(!notifications.empty(), "unexpected GATT command");
        sent.push_back(command.Encode().value());
        auto reply = notifications.front();
        notifications.erase(notifications.begin());
        return reply;
    };
    Target const radio{ L"", ble };
    Target const dual{ panel.address, ble };
    Check(!Target{}.Available() && panel.Available() && radio.Available() && dual.Available(), "transport eligibility");
    Check(!Hold(radio, 0, 500) && !SwitchSource(radio, 0), "no implicit ports for handoff");
    Prepare({});
    notifications = { {true, stale}, {true, held}, {true, source}, {true, pulsed}, {true, released} };
    Check(ReadSource(radio) == 23 && Hold(radio, 23, 15000) && SwitchSource(radio, 29)
          && Pulse(radio, 29, 800) && Release(radio, 23), "no ADB profile needed");
    Check(sent == std::vector<std::string>{"STATE\n", "HPD_HOLD 23 15000\n", "SOURCE 29\n",
                                         "HPD_PULSE 29 800\n", "HPD_RELEASE 23\n"}
          && notifications.empty() && commands.empty(), "verified BLE round trips in order");
    sent.clear();
    notifications = { {true, sourceNoVal}, {true, stale}, {true, noInput}, {true, state} };
    Check(SwitchSource(radio, 29) && notifications.empty()
          && sent == std::vector<std::string>{"SOURCE 29\n", "STATE\n", "STATE\n", "STATE\n"},
          "delayed STATE converges without reissuing SOURCE");
    notifications = { {true, pending}, {true, state}, {true, refused} };
    Check(SwitchSource(dual, 29) && !SwitchSource(dual, 29) && notifications.empty() && commands.empty(),
          "verify a late source change and never replay rejected arguments over ADB");
    // BLE not_applied that stays on old source falls back to Wireless ADB (matching main).
    notifications = { {true, pending}, {true, stale}, {true, stale} };
    Prepare({L"23", L"Starting: Intent", L"29"});
    Check(SwitchSource(dual, 29) && notifications.empty() && replies.empty(),
          "BLE not_applied without convergence falls back to Wireless ADB");
    // BLE SOURCE timeout falls back to Wireless ADB when ADB is configured.
    notifications = { {true, std::nullopt} };
    Prepare({L"23", L"Starting: Intent", L"29"});
    Check(SwitchSource(dual, 29) && notifications.empty() && replies.empty(),
          "BLE SOURCE timeout falls back to Wireless ADB");
    notifications = { {true, noInput}, {true, sourceNoVal} };
    for (int i = 0; i < 6; ++i) notifications.push_back({true, i % 2 ? stale : noInput});
    Check(!ReadSource(radio) && !SwitchSource(radio, 29) && notifications.empty(),
          "never infer input from missing or stale STATE after SOURCE");
    Prepare({});
    notifications = { {true, source}, {true, released}, {true, std::nullopt} };
    Check(!ReadSource(radio) && !Hold(dual, 23, 15000) && !Pulse(dual, 29, 800)
          && notifications.empty() && commands.empty(), "do not replay uncertain BLE HPD writes over ADB");
    notifications = { {true, held}, {true, released} };
    Check(Hold(dual, 23, 15000) && Release(dual, 23) && notifications.empty() && commands.empty(),
          "healthy BLE preferred even with ADB online");
    notifications = { {true, unsupported} };
    Prepare({old, L"Result: Parcel", fresh, fresh, L"Result: Parcel", restored});
    Check(Hold(dual, 23, 15000) && Release(dual, 23) && notifications.empty() && replies.empty(),
          "legacy BLE firmware falls back to ADB and releases on the same channel");
    notifications = { {true, held}, {true, std::nullopt} };
    Prepare({fresh, L"Result: Parcel", restored});
    Check(Hold(dual, 23, 15000) && Release(dual, 23) && notifications.empty() && replies.empty(),
          "if BLE drops, release idempotently over ADB");
    notifications = { {true, noInput}, {}, {true, sourceNoVal}, {true, noInput} };
    Prepare({L"23", L"23", L"Starting: Intent", L"29", L"29"});
    Check(ReadSource(dual) == 23 && SwitchSource(dual, 29) && SwitchSource(dual, 29)
          && replies.empty() && notifications.empty(), "ADB fallback for missing STATE and undispatched SOURCE");

    HandoffTicket expired(Detail::Clock::now() - 1ms);
    Check(!expired.Begin() && !expired.Wait().started, "do not dispatch after deadline");
    HandoffTicket queued(Detail::Clock::now() + 2s);
    Check(!queued.Wait().started && !queued.Begin(), "queued command cannot run after worker cancellation");
    HandoffTicket outstanding(Detail::Clock::now() + 75ms);
    Check(outstanding.Begin() && !outstanding.Begin(), "single worker owns a pending BLE command");
    auto lost = outstanding.Wait();
    outstanding.Complete(held);
    Check(lost.started && !lost.response, "late reply stays unconfirmed");
    HandoffTicket inTime(Detail::Clock::now() + 2s);
    std::thread responder([&] {
        if (inTime.Begin()) inTime.Complete(state);
    });
    auto completed = inTime.Wait();
    responder.join();
    Check(completed.started && completed.response && completed.response->source == 29, "BLE worker completion");
    std::cout << "MacHandoffHardware: " << checks << " checks passed in " << turns << " simulated turns.\n";
}
