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
    Check(remaining > std::chrono::milliseconds{0} && remaining <= std::chrono::seconds{3}, "bounded device turn");
    ++turns;
    return operation([](std::wstring const& command, int timeout) -> Text {
        if (staleSource && command == MacHandoffHardware::Detail::SourceQuery)
            return L"23";
        Check(timeout > 0 && timeout <= 2800, "bounded ADB call");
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
    Check(Detail::Clock::now() - began < std::chrono::seconds{4}, "bounded stale readback timeout");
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
    std::cout << "MacHandoffHardware: " << checks << " checks passed in " << turns << " simulated turns.\n";
}
