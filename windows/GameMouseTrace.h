#pragma once

// Local diagnostics only. These records never enter a KVM or helper packet.
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>

namespace SoftKvm::GameMouse
{
    enum Stage : uint16_t
    {
        Received = 5, Queued = 6, Submit = 7, Complete = 8, NetZero = 10,
        HelperBatch = 11, LateAck = 12, Start = 90, Stop = 91, Lost = 92
    };
    enum Flags : uint16_t
    {
        Sequence = 1, Synced = 2, Failed = 4, Button = 8, Down = 16, RawMove = 32, Unconfirmed = 64
    };

    struct Record
    {
        char magic[4]{ 'M', 'G', 'T', '1' };
        uint16_t stage{}, flags{};
        uint32_t session{}, seq{}, lastSeq{}, count{ 1 };
        int32_t dx{}, dy{};
        uint64_t monoUs{};
        int64_t unifiedUs{}, auxUs{};
        uint32_t epsilonUs{}, reserved{};
    };
    static_assert(sizeof(Record) == 64 && std::is_trivially_copyable_v<Record>);
    static_assert(std::endian::native == std::endian::little);

    // Preserve the clock estimate from reception. Later stages must not acquire
    // stateMutex again, or see a different offset after a clock update.
    struct Tag
    {
        uint64_t run{};
        int64_t offsetUs{};
        uint32_t seq{}, lastSeq{}, count{}, epsilonUs{};
        uint16_t flags{};

        bool operator==(Tag const&) const = default;

        void Merge(Tag const& next) noexcept
        {
            if (run != next.run || ((flags ^ next.flags) & Sequence) != 0)
            {
                // A coalesced move straddling the recording boundary has no
                // unambiguous source range. Never change input to split it.
                *this = {};
                return;
            }
            if (!run) return;
            lastSeq = next.lastSeq;
            count += next.count;
            epsilonUs = (std::max)(epsilonUs, next.epsilonUs);
            if (!(next.flags & Synced)) flags &= ~Synced;
        }

        Record At(Stage stage, uint32_t session, int32_t dx, int32_t dy, uint64_t monoUs,
                  int64_t auxUs = 0, bool failed = false) const noexcept
        {
            Record result;
            result.stage = stage;
            result.flags = flags | (failed ? Failed : 0);
            result.session = session;
            result.seq = seq;
            result.lastSeq = lastSeq;
            result.count = count;
            result.dx = dx;
            result.dy = dy;
            result.monoUs = monoUs;
            result.unifiedUs = (flags & Synced) ? static_cast<int64_t>(monoUs) + offsetUs : 0;
            result.auxUs = auxUs;
            result.epsilonUs = (flags & Synced) ? epsilonUs : 0;
            return result;
        }
    };

    inline uint64_t ParseRun(std::string_view text, uint64_t nowSec) noexcept
    {
        if (text.ends_with("\r\n")) text.remove_suffix(2);
        else if (text.ends_with('\n')) text.remove_suffix(1);
        if (text.empty() || text.front() == '0') return 0;
        uint64_t run = 0;
        auto const end = text.data() + text.size();
        auto const parsed = std::from_chars(text.data(), end, run);
        return parsed.ec == std::errc{} && parsed.ptr == end && run > nowSec ? run : 0;
    }

    // Producers never wait for the writer or touch the filesystem. Buffer
    // allocation only happens when recording starts, outside the queue lock.
    class Buffer
    {
    public:
        static constexpr size_t capacity = 8192;
        struct Block
        {
            std::array<Record, capacity> records;
            size_t used{};
        };

        uint64_t ActiveRun() const noexcept { return active.load(std::memory_order_acquire); }

        void Push(uint64_t run, Record const& record) noexcept
        {
            if (!run || run != ActiveRun()) return;
            std::unique_lock lock(gate, std::try_to_lock);
            if (!lock)
            {
                lost.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            if (run != ActiveRun()) return;
            if (pending->used < capacity) pending->records[pending->used++] = record;
            else lost.fetch_add(1, std::memory_order_relaxed);
        }

        void Begin(uint64_t run)
        {
            auto block = std::make_unique<Block>();
            std::lock_guard lock(gate);
            pending = std::move(block);
            lost.store(0, std::memory_order_relaxed);
            active.store(run, std::memory_order_release);
        }

        uint32_t Drain(std::unique_ptr<Block>& target, bool closing)
        {
            std::lock_guard lock(gate);
            if (closing) active.store(0, std::memory_order_release);
            target.swap(pending);
            if (closing) pending.reset();
            else pending->used = 0;
            return lost.exchange(0, std::memory_order_relaxed);
        }

    private:
        std::atomic<uint64_t> active{};
        std::atomic<uint32_t> lost{};
        std::mutex gate;
        std::unique_ptr<Block> pending;
    };

    // One compact timing row per helper batch, linked to all its S8 rows by
    // reserved=ACK sequence. No control payload or keyboard data is recorded.
    template <class Ack>
    inline void RecordHelperBatch(Buffer& buffer, uint64_t run, uint32_t session, uint64_t beginUs,
                                  uint64_t endUs, Ack const& ack) noexcept
    {
        auto const& t = ack.timing;
        if (!run || !ack.seq || !beginUs || t.receivedUs < beginUs || t.dequeuedUs < t.receivedUs
            || t.sendBeginUs < t.dequeuedUs || t.sendEndUs < t.sendBeginUs || t.replyUs < t.sendEndUs
            || endUs < t.replyUs || endUs - beginUs > INT32_MAX || t.desktopUs > INT32_MAX) return;
        Record r{};
        r.stage = HelperBatch;
        r.session = session;
        r.reserved = ack.seq;
        r.monoUs = t.receivedUs;
        r.auxUs = static_cast<int64_t>(beginUs);
        r.dx = static_cast<int32_t>(t.dequeuedUs - t.receivedUs);
        r.dy = static_cast<int32_t>(t.desktopUs);
        r.seq = static_cast<uint32_t>(t.sendBeginUs - t.dequeuedUs);
        r.lastSeq = static_cast<uint32_t>(t.sendEndUs - t.sendBeginUs);
        r.count = static_cast<uint32_t>(t.replyUs - t.sendEndUs);
        r.epsilonUs = static_cast<uint32_t>(endUs - t.replyUs);
        buffer.Push(run, r);
    }

    class Recorder
    {
    public:
        Buffer buffer;
        ~Recorder() { Shutdown(); }

        void Launch(std::filesystem::path const& directory)
        {
            worker = std::thread([this, directory] {
                try
                {
                    auto nextCheck = std::chrono::steady_clock::now();
                    for (;;)
                    {
                        auto const now = std::chrono::steady_clock::now();
                        if (now >= nextCheck)
                        {
                            Poll(directory, static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                std::chrono::system_clock::now().time_since_epoch()).count()));
                            nextCheck = now + std::chrono::seconds(1);
                        }
                        if (buffer.ActiveRun()) Flush(false);
                        std::unique_lock lock(waitMutex);
                        auto const wake = buffer.ActiveRun() ? (std::min)(nextCheck, now + std::chrono::milliseconds(200)) : nextCheck;
                        if (wakeUp.wait_until(lock, wake, [this] { return stopping; })) break;
                    }
                }
                catch (...) { /* Diagnostics must not interfere with input. */ }
                if (buffer.ActiveRun()) Flush(true);
            });
        }

        void Shutdown()
        {
            if (!worker.joinable()) return;
            {
                std::lock_guard lock(waitMutex);
                stopping = true;
            }
            wakeUp.notify_one();
            worker.join();
            stopping = false;
        }

        // Writer thread only. Also used by deterministic tests with a fake clock.
        void Poll(std::filesystem::path const& directory, uint64_t nowSec)
        {
            std::ifstream command(directory / "active.txt", std::ios::binary);
            char data[32]{};
            command.read(data, sizeof(data));
            uint64_t const run = command.eof() && !command.bad()
                ? ParseRun({ data, static_cast<size_t>(command.gcount()) }, nowSec) : 0;
            if (buffer.ActiveRun() == run) return;
            if (buffer.ActiveRun()) Flush(true);
            if (!run) return;
            auto const file = directory / ("win-" + std::to_string(run) + ".mgt");
            std::error_code ec;
            if (std::filesystem::exists(file, ec) && std::filesystem::file_size(file, ec) % sizeof(Record)) return;
            if (ec) return;
            output.open(file, std::ios::binary | std::ios::app);
            if (!output) return;
            spare = std::make_unique<Buffer::Block>();
            Marker(Start);
            output.flush();
            if (output) buffer.Begin(run);
            else output.close();
        }

        void Flush(bool closing)
        {
            auto const lost = buffer.Drain(spare, closing);
            if (spare->used)
                output.write(reinterpret_cast<char const*>(spare->records.data()),
                    static_cast<std::streamsize>(spare->used * sizeof(Record)));
            if (lost) Marker(Lost, lost);
            if (closing) Marker(Stop);
            output.flush();
            if (!output && !closing)
            {
                // Disable on a write error; the next command poll can reopen.
                buffer.Drain(spare, true);
                closing = true;
            }
            if (closing)
            {
                output.close();
                spare.reset();
            }
        }

    private:
        void Marker(Stage stage, uint32_t count = 1)
        {
            Record marker;
            marker.stage = stage;
            marker.count = count;
            marker.monoUs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
            output.write(reinterpret_cast<char const*>(&marker), sizeof(marker));
        }

        std::unique_ptr<Buffer::Block> spare;
        std::ofstream output;
        std::thread worker;
        std::condition_variable wakeUp;
        std::mutex waitMutex;
        bool stopping{};
    };
}
