// Windows physical-mouse comparison. No MiDisplay, keyboard, hooks or input injection.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <cwchar>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <thread>

namespace {
namespace fs = std::filesystem;
using namespace std::chrono;

uint64_t nowUs() noexcept {
    // Use the same QPC-backed monotonic timebase as SoftKvmEngine on MSVC.
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

// MGT1, little endian. Direct events have only a local sequence, no wire flags.
struct Row {
    char magic[4] = {'M','G','T','1'};
    uint16_t stage = 9, flags = 0;
    uint32_t session = 0, seq = 0, lastSeq = 0, count = 1;
    int32_t dx = 0, dy = 0;
    uint64_t monoUs = 0;
    int64_t unifiedUs = 0, auxUs = 0;
    uint32_t epsilonUs = 0, reserved = 0;
};
static_assert(sizeof(Row) == 64 && offsetof(Row, monoUs) == 32);
static_assert(std::endian::native == std::endian::little);

Row marker(uint16_t stage, uint64_t time, uint32_t count = 1) noexcept {
    Row row;
    row.stage = stage;
    row.monoUs = time;
    row.count = count;
    return row;
}

// One message pump produces events, one worker drains contiguous spans to disk.
// A full queue drops new events. A gap marker precedes the next successful event.
class Trace {
public:
    static constexpr uint32_t capacity = 16384;
    std::atomic<bool> failed{false};
    uint32_t events = 0, lost = 0, absolute = 0;

    void start() { push(marker(90, nowUs())); }

    void drop() noexcept {
        ++pendingLost;
        ++lost;
    }

    void input(RAWMOUSE const& m, uint64_t time) noexcept {
        if (m.usFlags & MOUSE_MOVE_ABSOLUTE) {
            ++absolute;
            return;
        }
        if (m.lLastX || m.lLastY) event(time, m.lLastX, m.lLastY, 0);
        // Raw Input's five down/up flag pairs match KVM left, right, middle, back, forward.
        auto bits = m.usButtonFlags & 0x03ffu;
        for (int i = 0; bits; ++i, bits >>= 1) {
            if (bits & 1) event(time, i/2 + 1, 0, (i & 1) ? 8 : 24);
        }
    }

    void writeLoop(HANDLE file, std::stop_token stop) noexcept {
        for (;;) {
            // A stop request follows the final push. Acquire it before the last drain.
            bool const done = stop.stop_requested();
            if (!drain(file)) { failed = true; return; }
            if (done) break;
            std::this_thread::sleep_for(milliseconds(20));
        }
        if (pendingLost && !writeOne(file, marker(92, nowUs(), pendingLost))) failed = true;
        if (!failed && (!writeOne(file, marker(91, nowUs())) || !FlushFileBuffers(file))) failed = true;
    }

private:
    std::unique_ptr<Row[]> rows = std::make_unique<Row[]>(capacity);
    std::atomic<uint32_t> head{0}, tail{0};
    uint32_t pendingLost = 0;

    bool push(Row const& row) noexcept {
        auto n = head.load(std::memory_order_relaxed);
        if (n - tail.load(std::memory_order_acquire) >= capacity) return false;
        rows[n % capacity] = row;
        head.store(n + 1, std::memory_order_release);
        return true;
    }

    void event(uint64_t time, int32_t x, int32_t y, uint16_t flags) noexcept {
        Row row;
        row.seq = row.lastSeq = ++events;
        row.monoUs = time;
        row.dx = x;
        row.dy = y;
        row.flags = flags;
        if (pendingLost && push(marker(92, time, pendingLost))) pendingLost = 0;
        if (!push(row)) drop();
    }

    static bool writeOne(HANDLE file, Row const& row) noexcept {
        DWORD written{};
        return WriteFile(file, &row, sizeof(row), &written, nullptr) && written == sizeof(row);
    }

    bool drain(HANDLE file) noexcept {
        auto n = tail.load(std::memory_order_relaxed);
        auto const limit = head.load(std::memory_order_acquire);
        while (n != limit) {
            uint32_t const count = std::min(limit - n, capacity - n % capacity);
            DWORD const bytes = count * sizeof(Row);
            DWORD written{};
            if (!WriteFile(file, rows.get() + n % capacity, bytes, &written, nullptr) || written != bytes) return false;
            n += count;
            tail.store(n, std::memory_order_release);
        }
        return true;
    }
};

std::atomic<bool> interrupted{false};
BOOL WINAPI consoleStop(DWORD type) {
    if (type != CTRL_C_EVENT && type != CTRL_BREAK_EVENT) return FALSE;
    interrupted = true;
    return TRUE;
}

bool collect(HANDLE file, unsigned secondsToRun) {
    Trace trace;
    if (!SetConsoleCtrlHandler(consoleStop, TRUE)) return false;
    HWND sink = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0,
                                HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!sink) return false;
    RAWINPUTDEVICE mouse{0x01, 0x02, RIDEV_INPUTSINK, sink};
    if (!RegisterRawInputDevices(&mouse, 1, sizeof(mouse))) {
        DestroyWindow(sink);
        return false;
    }

    trace.start();
    std::jthread writer([&](std::stop_token stop) { trace.writeLoop(file, stop); });
    auto deadline = steady_clock::now() + seconds(secondsToRun);
    bool ok = true;
    while (!interrupted && !trace.failed && steady_clock::now() < deadline) {
        // Bounded runs also terminate under a constant flow of messages.
        if (MsgWaitForMultipleObjectsEx(0, nullptr, 50, QS_ALLINPUT, MWMO_INPUTAVAILABLE) == WAIT_FAILED) {
            ok = false;
            break;
        }
        MSG message{};
        for (int i = 0; i < 64 && PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE); ++i) {
            if (message.message == WM_INPUT && message.hwnd == sink) {
                uint64_t const time = nowUs();
                RAWINPUT raw{};
                UINT size = sizeof(raw);
                UINT copied = GetRawInputData(reinterpret_cast<HRAWINPUT>(message.lParam), RID_INPUT,
                                              &raw, &size, sizeof(RAWINPUTHEADER));
                if (copied == UINT(-1) || copied < sizeof(RAWINPUTHEADER) + sizeof(RAWMOUSE)) trace.drop();
                else if (raw.header.dwType == RIM_TYPEMOUSE) trace.input(raw.data.mouse, time);
            }
            DispatchMessageW(&message);
        }
    }
    mouse.dwFlags = RIDEV_REMOVE;
    mouse.hwndTarget = nullptr;
    RegisterRawInputDevices(&mouse, 1, sizeof(mouse));
    DestroyWindow(sink);
    writer.request_stop();
    writer.join();
    SetConsoleCtrlHandler(consoleStop, FALSE);
    std::wprintf(L"Events: %u  Lost or unreadable: %u  Ignored absolute reports: %u\n",
                 trace.events, trace.lost, trace.absolute);
    return ok && !trace.failed;
}

// The test never calls RegisterRawInputDevices. Force saturation without a reader,
// then verify the exact on-disk sequence and the final loss marker.
bool selfTest() {
    auto path = L"MouseBaseline-selftest-" + std::to_wstring(GetCurrentProcessId()) + L".mgt";
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                              CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    Trace trace;
    trace.start();
    RAWMOUSE sample{};
    sample.usFlags = MOUSE_MOVE_ABSOLUTE;
    sample.lLastX = 9;
    sample.lLastY = -3;
    trace.input(sample, nowUs());
    sample.usFlags = 0;
    sample.usButtonFlags = RI_MOUSE_RIGHT_BUTTON_DOWN | RI_MOUSE_RIGHT_BUTTON_UP;
    trace.input(sample, nowUs());
    sample.usButtonFlags = 0;
    for (unsigned i = 0; i < Trace::capacity; ++i) trace.input(sample, nowUs());
    std::jthread writer([&](std::stop_token stop) { trace.writeLoop(file, stop); });
    writer.request_stop();
    writer.join();
    LARGE_INTEGER zero{};
    auto rows = std::make_unique<Row[]>(Trace::capacity + 2);
    DWORD bytes = 0;
    bool ok = !trace.failed && trace.absolute == 1 && trace.lost == 4 &&
        SetFilePointerEx(file, zero, nullptr, FILE_BEGIN) &&
        ReadFile(file, rows.get(), sizeof(Row) * (Trace::capacity + 2), &bytes, nullptr) &&
        bytes == sizeof(Row) * (Trace::capacity + 2) && rows[0].stage == 90 &&
        rows[1].stage == 9 && rows[1].dx == 9 && rows[1].dy == -3 && rows[1].seq == 1 &&
        rows[2].flags == 24 && rows[2].dx == 2 && rows[3].flags == 8 && rows[3].dx == 2 &&
        rows[Trace::capacity].stage == 92 && rows[Trace::capacity].count == 4 &&
        rows[Trace::capacity + 1].stage == 91;
    CloseHandle(file);
    return ok;
}
} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc == 2 && std::wstring_view(argv[1]) == L"--self-test") {
        bool ok = selfTest();
        std::wprintf(L"Synthetic MGT1 self-test: %ls\n", ok ? L"passed" : L"failed");
        return ok ? 0 : 1;
    }
    unsigned long durationSec = 0;
    if (argc == 3 && std::wstring_view(argv[1]) == L"--seconds" &&
        std::wstring_view(argv[2]).find_first_not_of(L"0123456789") == std::wstring_view::npos) {
        durationSec = std::wcstoul(argv[2], nullptr, 10);
    }
    if (!durationSec || durationSec > 3600) {
        std::fwprintf(stderr, L"Usage: MouseBaseline.exe --seconds 1..3600 | --self-test\n");
        return 2;
    }

    wchar_t local[32768];
    auto length = GetEnvironmentVariableW(L"LOCALAPPDATA", local, _countof(local));
    if (!length || length >= _countof(local)) return 1;
    auto dir = fs::path(local) / L"MiDisplay" / L"Logs" / L"GameMouse";
    std::error_code error;
    fs::create_directories(dir, error);
    if (error) { std::fwprintf(stderr, L"Cannot create trace directory.\n"); return 1; }
    auto path = dir / (L"direct-" + std::to_wstring(std::time(nullptr) + durationSec) + L".mgt");
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                              CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        std::fwprintf(stderr, L"Cannot create trace (Windows error %lu).\n", GetLastError());
        return 1;
    }
    std::wprintf(L"Recording direct mouse events for %lu s. Ctrl+C to stop.\n%ls\n",
                 durationSec, path.c_str());
    bool success = collect(file, durationSec);
    if (!CloseHandle(file) || !success) {
        std::fwprintf(stderr, L"Capture incomplete. Check Raw Input availability and free space.\n");
        return 1;
    }
    return 0;
}
