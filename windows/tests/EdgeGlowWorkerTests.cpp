// Standalone Windows integration test. Link this file with CursorPortalOverlay.cpp,
// user32.lib and gdi32.lib. Both synthetic desktops are outside the real desktop.
// No peer, physical mouse movement, input hook, network or settings are involved.
#include "EdgeGlowWorker.h"

#include <chrono>
#include <cstdio>
#include <stdexcept>

namespace
{
    using namespace std::chrono;
    using namespace SoftKvm;

    void Check(bool ok, char const* message)
    {
        if (!ok) throw std::runtime_error(message);
    }

    struct Figures
    {
        int count{};
        int localCenter{};
        int peerCenter{};
        bool clickThrough{ true };
    };

    Figures Visible()
    {
        Figures figures;
        EnumWindows([](HWND hwnd, LPARAM data) -> BOOL {
            DWORD pid{};
            GetWindowThreadProcessId(hwnd, &pid);
            if (pid != GetCurrentProcessId() || !IsWindowVisible(hwnd)) return TRUE;
            wchar_t name[64]{};
            GetClassNameW(hwnd, name, 64);
            if (wcscmp(name, L"MiDisplayKvmEdgePortalSeam")) return TRUE;
            auto& out = *reinterpret_cast<Figures*>(data);
            RECT r{};
            if (!GetWindowRect(hwnd, &r)) return TRUE;
            auto const flags = WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_LAYERED;
            out.clickThrough &= (GetWindowLongW(hwnd, GWL_EXSTYLE) & flags) == flags;
            ++out.count;
            if (r.right - r.left > 1) // skip the 1-pixel rail
            {
                int const center = r.top + (r.bottom - r.top) / 2;
                int const split = GetSystemMetrics(SM_XVIRTUALSCREEN) - 5000;
                (r.left < split ? out.localCenter : out.peerCenter) = center;
            }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&figures));
        return figures;
    }

    template <typename Condition>
    void Await(Condition condition, char const* message)
    {
        auto const deadline = steady_clock::now() + 2s;
        do
        {
            if (condition(Visible())) return;
            std::this_thread::sleep_for(5ms);
        } while (steady_clock::now() < deadline);
        throw std::runtime_error(message);
    }

    void Exercise()
    {
        int const x = GetSystemMetrics(SM_XVIRTUALSCREEN) - 8000;
        int const y = GetSystemMetrics(SM_YVIRTUALSCREEN) - 5000;
        int const edge = x + 1920 - 1;
        ResolvedCrossingGeometry a{};
        a.valid = true;
        a.localDisplay.displayKey = "left";
        a.localDisplay.boundsX = x;
        a.localDisplay.boundsY = y;
        a.localDisplay.boundsW = 1920;
        a.localDisplay.boundsH = 1600;
        a.peerDisplay = a.localDisplay;
        a.peerDisplay.displayKey = "right";
        a.peerDisplay.boundsX = x + 4000;
        a.seam.anchorStartLogical = y + 100;
        a.seam.anchorEndLogical = y + 1300;
        a.seam.peerStartLogical = y + 300;
        a.seam.peerEndLogical = y + 1100;
        auto b = a;
        b.localIsAnchor = false;
        b.localExitEdge = PeerLayout::AdjacencyEdge::Left;
        std::swap(b.localDisplay, b.peerDisplay);

        std::atomic<bool> forward{ true };
        std::atomic<int> sent{};
        Glow::Worker peer, local;
        peer.SetGeometry({ b });
        local.SetGeometry({ a });
        peer.Start([&](PeerProtocol::PeerMessageType, uint8_t const* bytes, size_t len) {
            if (forward) local.Receive({ bytes, bytes + len });
            return true;
        });
        local.Start([&](PeerProtocol::PeerMessageType type, uint8_t const* bytes, size_t len) {
            if (type != PeerProtocol::PeerMessageType::KvmEdgeGlow) return false;
            ++sent;
            if (forward) peer.Receive({ bytes, bytes + len });
            return true;
        });
        peer.SetMode(Glow::Mode::Peer);
        local.SetMode(Glow::Mode::Local);
        local.Move(edge - 1, y + 400);
        Await([&](Figures f) {
            return f.count == 4 && f.clickThrough && f.localCenter == y + 400 && f.peerCenter == y + 500;
        }, "missing click-through surfaces or incorrect peer position");

        // The producer thread only publishes the latest point. Measure the cost
        // of Move (including the clock read), never the sleep or an entire frame.
        int constexpr events = 1000;
        // Avoid the default ~16 ms sleep granularity grouping pointer samples.
        HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
            TIMER_MODIFY_STATE | SYNCHRONIZE);
        int const before = sent;
        auto const start = steady_clock::now();
        steady_clock::duration total{};
        for (int i = 0; i < events; ++i)
        {
            auto const due = start + milliseconds(i + 1);
            LARGE_INTEGER delay{};
            delay.QuadPart = duration_cast<nanoseconds>(steady_clock::now() - due).count() / 100;
            if (delay.QuadPart < 0)
            {
                if (timer && SetWaitableTimer(timer, &delay, 0, nullptr, nullptr, FALSE))
                    WaitForSingleObject(timer, 100);
                else
                    std::this_thread::sleep_until(due);
            }
            auto const t = steady_clock::now();
            local.Move(edge - 2, y + 450 + i % 500);
            total += steady_clock::now() - t;
        }
        auto const durationMs = duration<double, std::milli>(steady_clock::now() - start).count();
        int const sends = sent - before;
        if (timer) CloseHandle(timer);
        std::printf("%d moves in %.2f ms, Move mean %.3f us, %d outbound hints\n",
            events, durationMs, duration<double, std::micro>(total).count() / events, sends);
        Check(sends > 1 && sends <= 2 + durationMs / Glow::kSendIntervalMs, "rate limit or update failure");

        local.Move(edge, y + 1000);
        auto atLatest = [&](Figures f) {
            return f.count == 4 && f.localCenter == y + 1000 && f.peerCenter == y + 900;
        };
        Await(atLatest, "final sample not delivered");
        std::this_thread::sleep_for(milliseconds(Glow::kExpiryMs + 100));
        Check(atLatest(Visible()), "stationary preview expired despite refresh");
        forward = false;
        peer.SetGeometry({ b });
        std::this_thread::sleep_for(60ms);
        Check(atLatest(Visible()), "refreshing unchanged geometry removed the peer preview");
        Await([&](Figures f) {
            return f.count == 2 && f.localCenter == y + 1000 && !f.peerCenter;
        }, "stale peer glow survived lost traffic");
        forward = true;
        Await(atLatest, "stationary refresh did not restore the preview");
        forward = false;
        peer.SetMode(Glow::Mode::Off);
        peer.SetMode(Glow::Mode::Peer);
        peer.SetGeometry({ b });
        Await([](Figures f) { return f.count == 2 && !f.peerCenter; }, "old focus preview not cleared");
        forward = true;
        Await(atLatest, "new focus preview did not recover");
        auto dark = [](Figures f) { return f.count == 0; };
        local.Leave();
        Await(dark, "leaving the seam did not fade both sides");
        local.Move(edge, y + 1000);
        Await(atLatest, "re-entry failed");
        StateMachineEffects depart{}, arrive{};
        depart.crossedSeam = arrive.crossedSeam = true;
        auto const entryX = static_cast<int32_t>(b.localDisplay.boundsX);
        arrive.warpLocalCursor = std::make_pair(entryX + 6, y + 900);
        peer.SetMode(Glow::Mode::Local, &arrive);
        local.SetMode(Glow::Mode::Peer, &depart);
        peer.Move(entryX + 6, y + 900);
        std::this_thread::sleep_for(40ms);
        Check(atLatest(Visible()), "crossing immediately cleared a glow, or moved it from its exit position");
        peer.Move(entryX + 12, y + 910);
        std::this_thread::sleep_for(170ms);
        Check(dark(Visible()), "glows did not fade on both screens after landing");
        peer.Move(entryX + 14, y + 920);
        std::this_thread::sleep_for(50ms);
        Check(dark(Visible()), "continuing away re-lit the landing seam");
        peer.Move(entryX + 5, y + 900);
        Await(atLatest, "return movement did not re-arm the same seam");
        arrive.warpLocalCursor = std::make_pair(edge - 6, y + 1000);
        local.SetMode(Glow::Mode::Local, &arrive);
        peer.SetMode(Glow::Mode::Peer, &depart);
        local.Move(edge - 6, y + 1000);
        std::this_thread::sleep_for(40ms);
        Check(atLatest(Visible()), "reverse crossing did not fade both glows");
        local.Move(edge - 1, y + 700);
        auto reapproached = [&](Figures f) {
            return f.count == 4 && f.localCenter == y + 700 && f.peerCenter == y + 700;
        };
        Await(reapproached, "reversal during fade missed the new position");
        std::this_thread::sleep_for(200ms);
        Check(reapproached(Visible()), "old fade timer hid a newly lit seam");
        peer.SetMode(Glow::Mode::Off);
        local.SetMode(Glow::Mode::Off);
        Await(dark, "locking left an overlay behind");
        local.Move(edge, y + 500);
        std::this_thread::sleep_for(100ms);
        Check(dark(Visible()), "locked mouse reactivated preview");
        local.Stop();
        peer.Stop();
    }
}

int main()
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    try
    {
        Exercise();
        std::puts("Placement, coalescing, expiry, two-way fade, landing, quick return and lock passed");
        return 0;
    }
    catch (std::exception const& e)
    {
        std::fprintf(stderr, "EdgeGlowWorkerTests: %s\n", e.what());
        return 1;
    }
}
