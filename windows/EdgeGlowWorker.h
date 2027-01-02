#pragma once

#include "CursorPortalOverlay.h"
#include "EdgeGlowPreview.h"

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

namespace SoftKvm::Glow
{
    // One latest sample in each direction. Nothing here owns input, changes
    // focus or waits for an acknowledgement. The layered windows and their
    // fade timers live entirely on this worker's Win32 message loop.
    class Worker
    {
        using Geometry = std::vector<ResolvedCrossingGeometry>;
        using Send = std::function<bool(PeerProtocol::PeerMessageType, uint8_t const*, size_t)>;
        static constexpr uint64_t kNoPoint = 0x8000000080000000ull;
        static constexpr uint64_t kLeftZone = kNoPoint + 1;
        static constexpr uint64_t kNever = UINT64_MAX;
        static constexpr uint64_t kFrameMs = 8;
        HANDLE const wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        std::thread thread;
        std::atomic<bool> stopping{ false };
        std::atomic<Mode> mode{ Mode::Off };
        std::atomic<uint64_t> focusGeneration{ 0 };
        enum class Change { None, Clear, Depart, Arrive };
        std::atomic<Change> pending{ Change::None };
        std::atomic<uint64_t> entry{ kNoPoint };
        std::atomic<uint64_t> point{ kNoPoint };
        std::atomic<bool> dirty{ false };
        std::mutex inbox;
        std::shared_ptr<Geometry const> geometry = std::make_shared<Geometry>();
        std::vector<uint8_t> remote;
        uint64_t receivedAt = 0, receivedGeneration = 0;

        static uint64_t Now() noexcept { return PeerProtocol::MonotonicNowUs() / 1000; }

        static uint64_t Pack(int32_t x, int32_t y) noexcept
        {
            return (uint64_t(uint32_t(x)) << 32) | uint32_t(y);
        }

        void Publish(uint64_t value) noexcept
        {
            if (point.exchange(value) != value && !dirty.exchange(true) && wake) SetEvent(wake);
        }

    public:
        Worker() = default;
        ~Worker()
        {
            Stop();
            if (wake) CloseHandle(wake);
        }

        void Start(Send send)
        {
            if (!wake) return;
            stopping = false;
            try { thread = std::thread([this, send = std::move(send)] { Run(send); }); }
            catch (std::system_error const&) { /* KVM works without the visual effect. */ }
        }

        void Stop()
        {
            if (!thread.joinable()) return;
            stopping = true;
            SetEvent(wake);
            thread.join();
        }

        void SetGeometry(Geometry const& seams)
        {
            auto copy = std::make_shared<Geometry const>(seams);
            {
                std::lock_guard lock(inbox);
                geometry = std::move(copy);
            }
            if (mode != Mode::Off && !dirty.exchange(true) && wake) SetEvent(wake);
        }

        void SetMode(Mode next, StateMachineEffects const* effects = nullptr) noexcept
        {
            auto const previous = mode.load();
            if (previous == next) return;
            auto change = Change::Clear;
            if (previous == Mode::Local && next == Mode::Peer && effects && effects->crossedSeam)
                change = Change::Depart;
            if (previous == Mode::Peer && next == Mode::Local && effects && effects->crossedSeam && effects->warpLocalCursor)
            {
                auto const [x, y] = *effects->warpLocalCursor;
                entry = Pack(std::lround(x), std::lround(y));
                change = Change::Arrive;
            }
            point = kNoPoint;
            ++focusGeneration;
            mode = next;
            pending = change;
            if (wake) SetEvent(wake);
        }

        // Both the service relay and direct hooks publish absolute pixels.
        // No allocations, geometry walks, socket calls or rendering on either.
        void Move(int32_t x, int32_t y) noexcept
        {
            if (mode == Mode::Local)
                Publish(Pack(x, y));
        }
        void Leave() noexcept { if (mode == Mode::Local) Publish(kLeftZone); }

        void Receive(std::vector<uint8_t> const& payload)
        {
            auto const generation = focusGeneration.load();
            if (mode != Mode::Peer || payload.size() < kHeaderBytes || payload.size() > kMaxBytes) return;
            {
                std::lock_guard lock(inbox);
                remote = payload;
                receivedAt = Now();
                receivedGeneration = generation;
            }
            if (!dirty.exchange(true) && wake) SetEvent(wake);
        }

    private:
        void Run(Send const& send)
        {
            CursorPortalOverlay overlay;
            // Short visual deadlines only. Never change the system timer resolution.
            std::unique_ptr<void, decltype(&CloseHandle)> timer(CreateWaitableTimerExW(nullptr, nullptr,
                CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_MODIFY_STATE | SYNCHRONIZE), CloseHandle);
            EdgeGlowEvaluation current;
            Landing landing;
            uint64_t nextFrame = 0, nextSend = 0, refresh = kNever, expiry = kNever;
            bool sending = false;
            std::vector<uint8_t> outgoing;
            auto present = [&](EdgeGlowEvaluation sample, bool immediate) {
                if (sample.alpha <= 0.001f) sample = {};
                if (immediate) overlay.HideEdgeGlowImmediately();
                else if (sample != current)
                    overlay.UpdateEdgeGlow({ sample.visible, sample.alpha, sample.seamId,
                        sample.seam, sample.centerLogical });
                current = std::move(sample);
            };
            while (!stopping)
            {
                MSG msg{};
                while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
                {
                    if (msg.message == WM_QUIT) return;
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
                uint64_t const now = Now();
                auto const change = pending.exchange(Change::None);
                bool const changed = change != Change::None;
                Mode const active = mode;
                if (changed)
                {
                    landing = {};
                    if (change != Change::Arrive)
                        present({}, change != Change::Depart);
                    refresh = expiry = kNever;
                    nextFrame = 0;
                    outgoing.clear();
                    if (sending) outgoing = Encode({}, {});
                }
                if (now >= nextFrame && (dirty.exchange(false) || changed))
                {
                    nextFrame = now + kFrameMs;
                    std::shared_ptr<Geometry const> seams;
                    std::vector<uint8_t> incoming;
                    uint64_t stamp;
                    {
                        std::lock_guard lock(inbox);
                        seams = geometry;
                        if (active == Mode::Peer && receivedGeneration == focusGeneration)
                            incoming = remote;
                        stamp = receivedAt;
                    }
                    if (active == Mode::Local)
                    {
                        if (change == Change::Arrive)
                        {
                            // Suppress only the seam we landed on. A focus
                            // transfer to the screen centre is not a crossing.
                            uint64_t const pos = entry.load();
                            auto hit = EvaluateEdgeGlow(int32_t(pos >> 32), int32_t(pos), *seams, true);
                            bool const same = hit.visible && (!current.visible || hit.seamId == current.seamId);
                            if (hit.visible) landing = { std::move(hit.seamId), hit.perpendicularDistance };
                            present({}, !same);
                        }
                        uint64_t const p = point.load();
                        auto sample = p == kNoPoint || p == kLeftZone ? EdgeGlowEvaluation{} : EvaluateEdgeGlow(
                            int32_t(p >> 32), int32_t(p), *seams, true, current.seamId);
                        if (p != kNoPoint && landing.Suppress(sample)) sample = {};
                        if (mode == active && pending == Change::None && (sample.alpha > 0.001f || current.visible))
                        {
                            present(std::move(sample), false);
                            outgoing = Encode(current, *seams);
                            if (!current.visible && !sending) outgoing.clear();
                        }
                    }
                    else if (active == Mode::Peer && !incoming.empty())
                    {
                        // Topology refresh invalidates the old mapping. Only
                        // accept a hint matching the new, reversed display pair.
                        auto sample = Decode(incoming, *seams);
                        if (mode == active && pending == Change::None)
                        {
                            if (!sample || now >= stamp + kExpiryMs) present({}, true);
                            else present(std::move(*sample), false);
                            expiry = current.visible ? stamp + kExpiryMs : kNever;
                        }
                    }
                }
                if (now >= expiry)
                {
                    present({}, true);
                    expiry = kNever;
                }
                if (send && !outgoing.empty() && now >= nextSend && pending == Change::None && mode == active)
                {
                    sending = outgoing[1] != 0;
                    send(PeerProtocol::PeerMessageType::KvmEdgeGlow, outgoing.data(), outgoing.size());
                    refresh = sending ? now + kRefreshMs : kNever;
                    nextSend = now + kSendIntervalMs;
                    outgoing.clear();
                }
                if (active == Mode::Local && now >= refresh)
                {
                    // A stationary pointer still renews the far side. Re-use
                    // the latest point without polling the OS or the hook.
                    dirty = true;
                    refresh = kNever;
                }
                uint64_t deadline = (std::min)(expiry, refresh);
                if (dirty) deadline = (std::min)(deadline, nextFrame);
                if (send && !outgoing.empty()) deadline = (std::min)(deadline, nextSend);
                uint64_t const end = Now();
                DWORD wait = deadline == kNever ? INFINITE :
                    deadline > end ? static_cast<DWORD>(deadline - end) : 0;
                HANDLE events[]{ wake, timer.get() };
                DWORD count = 1;
                if (timer && (current.visible || !outgoing.empty()) && wait && wait <= kSendIntervalMs)
                {
                    LARGE_INTEGER due{};
                    due.QuadPart = -static_cast<LONGLONG>(wait) * 10000;
                    if (SetWaitableTimer(timer.get(), &due, 0, nullptr, nullptr, FALSE))
                    {
                        count = 2;
                        wait = INFINITE;
                    }
                }
                if (MsgWaitForMultipleObjectsEx(count, events, wait, QS_ALLINPUT, MWMO_INPUTAVAILABLE) == WAIT_FAILED) break;
            }
            overlay.HideImmediately();
        }
    };
}
