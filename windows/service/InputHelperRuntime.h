#pragma once

#include "InputServiceProtocol.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace MiDisplay::InputService
{
    inline constexpr wchar_t kServiceName[] = L"MiDisplayInputService";
    inline constexpr wchar_t kServiceDisplayName[] = L"MiDisplay Input Service";
    inline constexpr wchar_t kRegistrySubKey[] = L"SOFTWARE\\MiDisplay\\InputService";
    inline constexpr wchar_t kRegValTrustedClientExe[] = L"TrustedClientExe";
    inline constexpr wchar_t kRegValInstalledExePath[] = L"InstalledExePath";
    inline constexpr wchar_t kRegValInstalledSha256[] = L"InstalledSha256";
    inline constexpr wchar_t kRegValProtocolVersion[] = L"ProtocolVersion";

    std::wstring BuildHelperPipeName(uint32_t sessionId);
    std::wstring BuildHelperStopEventName(uint32_t sessionId);
    std::string WideToUtf8(std::wstring_view wide);
    std::wstring Utf8ToWide(std::string_view utf8);
    bool ReadRegistryStringValue(wchar_t const* valueName, std::wstring& outValue);
    bool ComputeFileSha256Hex(std::wstring const& filePath, std::string& outHex64);

    // 固定容量 SPSC 无锁环形队列（生产者 = HookThread，消费者 = PipeIoThread）。
    // 队列接近满时优先丢弃鼠标移动事件，为按键 / 按钮 / Toggle / 3xEsc 保留 64 槽位；
    // 彻底零锁、零阻塞、零动态分配。
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4324)
#endif
    class HookEventRingBuffer
    {
    public:
        static constexpr uint32_t kCapacity = 1024u;
        static constexpr uint32_t kMask = kCapacity - 1u;
        static constexpr uint32_t kMoveDropThreshold = kCapacity - 64u;

        bool TryPush(HookEvent const& ev) noexcept
        {
            uint32_t const tail = tail_.load(std::memory_order_relaxed);
            uint32_t const head = head_.load(std::memory_order_acquire);
            uint32_t const used = tail - head;
            bool const isMove = (ev.kind == HookEventKind::MouseMoveAbs
                || ev.kind == HookEventKind::MouseMoveRel);
            if (used >= kCapacity || (isMove && used >= kMoveDropThreshold))
            {
                dropped_.fetch_add(1u, std::memory_order_relaxed);
                return false;
            }
            buffer_[tail & kMask] = ev;
            tail_.store(tail + 1u, std::memory_order_release);
            return true;
        }

        uint32_t PopBatch(HookEvent* outEvents, uint32_t maxCount) noexcept
        {
            if (outEvents == nullptr || maxCount == 0u)
            {
                return 0u;
            }
            uint32_t const head = head_.load(std::memory_order_relaxed);
            uint32_t const tail = tail_.load(std::memory_order_acquire);
            uint32_t const avail = tail - head;
            uint32_t const count = (avail < maxCount) ? avail : maxCount;
            for (uint32_t i = 0; i < count; ++i)
            {
                outEvents[i] = buffer_[(head + i) & kMask];
            }
            if (count > 0u)
            {
                head_.store(head + count, std::memory_order_release);
            }
            return count;
        }

        void DrainConsumer() noexcept
        {
            uint32_t const tail = tail_.load(std::memory_order_acquire);
            head_.store(tail, std::memory_order_release);
        }

        uint64_t DroppedCount() const noexcept
        {
            return dropped_.load(std::memory_order_relaxed);
        }

    private:
        alignas(64) std::atomic<uint32_t> head_{ 0u };
        alignas(64) std::atomic<uint32_t> tail_{ 0u };
        alignas(64) std::atomic<uint64_t> dropped_{ 0u };
        std::array<HookEvent, kCapacity> buffer_{};
    };
#ifdef _MSC_VER
#pragma warning(pop)
#endif

    // Session-N SYSTEM + TokenUIAccess=1 无界面三线程助手运行时：
    // 1. PipeIoThread：异步 OVERLAPPED Named Pipe 服务 + 进程/会话/白名单路径鉴权 + 断连自愈
    // 2. InjectThread (THREAD_PRIORITY_HIGHEST)：严格零窗口零钩子，安全 SetThreadDesktop + 批量 SendInput + 同桌面 GetCursorPos
    // 3. DesktopWatcher + 动态重建 HookThread (THREAD_PRIORITY_TIME_CRITICAL)：客户端连接后按需桌面切换探测 + 零阻塞无锁低级钩子中继
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4324)
#endif
    class InputHelperRuntime
    {
    public:
        explicit InputHelperRuntime(uint32_t sessionId, uint32_t parentPid = 0u);
        ~InputHelperRuntime();

        InputHelperRuntime(InputHelperRuntime const&) = delete;
        InputHelperRuntime& operator=(InputHelperRuntime const&) = delete;

        // 阻塞运行直到收到外部停止事件（Global\MiDisplayInputHelperStop_S<sessionId>）或父服务退出。
        int Run();

        // 触发内部优雅停止。
        void RequestStop() noexcept;

    private:
        struct InjectRequest
        {
            uint32_t seq{ 0u };
            uint64_t connection{};
            uint64_t receivedUs{};
            uint64_t moveEpoch{};
            bool isRecoveryUnclipAndSweep{ false };
            bool isExplicitUnclipOnly{ false };
            bool expectAck{ false };
            InjectBatchPayload batch{};
        };

        // 线程入口
        void PipeIoThreadMain();
        void InjectThreadMain();
        void DesktopWatcherThreadMain();
        void HookThreadMain(HANDLE startedEvent);

        // Pipe 安全创建与鉴权
        HANDLE CreateSecuredPipeInstance(std::wstring& outBoundUserSid);
        bool VerifyConnectedClient(HANDLE hPipe) const;

        // 协议帧分发与断连自愈
        bool HandleClientFrame(
            FrameHeader const& hdr,
            std::span<const uint8_t> payload,
            std::deque<std::vector<uint8_t>>& outboundFrames);
        void EnqueueOutboundFrame(
            std::deque<std::vector<uint8_t>>& outboundFrames,
            MessageType type,
            uint32_t seq,
            std::span<const uint8_t> payload);
        void OnClientDisconnected();

        // InjectThread 桌面附着与输入翻译
        bool AttachInjectThreadToCurrentInputDesktop(
            HDESK& attachedDesk,
            std::string& attachedDeskName,
            DesktopKind& attachedKind,
            bool& isAttached);
        void ExecuteKeyUpSweep(
            std::array<bool, 256>& pressedHidKeys,
            std::array<bool, 6>& pressedMouseButtons,
            uint32_t& sendOkCount,
            uint32_t& sendFailCount,
            uint32_t& maxSendUs,
            InjectTiming* timing = nullptr) noexcept;

        // HookThread 生命周期与低级钩子回调（仅 DesktopWatcher 负责启停）
        void StartHookThreadLocked(std::string const& expectedDesktopName);
        void StopHookThreadLocked();
        void ApplyLatestPolicyOnHookThread();
        void ShowHookShieldAtOnHookThread(int32_t cx, int32_t cy) noexcept;
        void HideHookShieldOnHookThread() noexcept;
        void DestroyHookShieldOnHookThread() noexcept;

        static LRESULT CALLBACK HookCursorShieldWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept;
        static LRESULT CALLBACK LowLevelKeyboardProc(int code, WPARAM wParam, LPARAM lParam);
        static LRESULT CALLBACK LowLevelMouseProc(int code, WPARAM wParam, LPARAM lParam);
        LRESULT HandleKeyboardHook(int code, WPARAM wParam, LPARAM lParam) noexcept;
        LRESULT HandleMouseHook(int code, WPARAM wParam, LPARAM lParam) noexcept;

        // 辅助探测
        static bool QueryCurrentTokenUiAccess() noexcept;
        static bool QuerySessionLocked(uint32_t sessionId) noexcept;
        static std::wstring QueryConsoleUserSidString(uint32_t sessionId);
        static bool ProbeInputDesktopName(std::string& outNameUtf8, DesktopKind& outKind) noexcept;

        uint32_t const sessionId_;
        uint32_t const parentPid_;
        bool uiAccessActive_{ false };
        std::string serviceSha256_;
        int64_t qpcFreq_{ 1 };

        // 停止与同步事件
        HANDLE hInternalStopEvent_{ nullptr };
        HANDLE hInjectWorkEvent_{ nullptr };
        HANDLE hInjectAckReadyEvent_{ nullptr };
        HANDLE hHookEventReadyEvent_{ nullptr };
        HANDLE hDesktopChangedReadyEvent_{ nullptr };
        HANDLE hHookControlEvent_{ nullptr };

        std::atomic<bool> stopRequested_{ false };
        std::atomic<bool> clientConnected_{ false };
        std::atomic<bool> desiredHookRelayEnabled_{ false };
        std::atomic<bool> emergencyUnlockPending_{ false };
        std::atomic<bool> injectDesktopDirty_{ true };
        std::atomic<uint8_t> currentDesktopKind_{ static_cast<uint8_t>(DesktopKind::Unknown) };
        std::atomic<bool> currentDesktopAttached_{ false };

        // Inject 队列与 Ack 队列
        std::mutex injectMutex_;
        std::deque<InjectRequest> injectQueue_;

        std::mutex injectAckMutex_;
        std::deque<InjectAckPayload> injectAckQueue_;
        // Pipe I/O increments on disconnect. A previous client's last
        // in-flight injection must not acknowledge the new client's sequence.
        std::atomic<uint64_t> connection_{ 1u };
        std::atomic<uint64_t> moveEpoch_{ 1u };

        // DesktopChanged 队列
        std::mutex desktopChangedMutex_;
        std::deque<DesktopChangedPayload> desktopChangedQueue_;

        // 主控策略共享状态（PipeIoThread 写入，HookThread 原子检查 + 按需读取）
        std::mutex policyMutex_;
        UpdateCapturePolicyPayload latestPolicy_{};
        uint16_t latestPolicyFlags_{ 0u };
        std::atomic<uint64_t> latestPolicyGen_{ 0u };

        // 跨线程 ClipCursor 桌面互斥叶子锁（严禁与 policyMutex_ 嵌套加锁！）
        std::mutex clipDesktopMutex_;

        // HookThread 状态（仅 DesktopWatcher 持有启停权）
        std::thread hookThread_;
        std::atomic<DWORD> hookThreadId_{ 0u };
        std::string hookAttachedDesktopName_;
        HDESK hookPendingCloseDesk_{ nullptr };

        // HookThread 独占运行态（严禁跨线程访问）
        ControllerHookPolicyEngine hookPolicyEngine_{};
        uint64_t hookAppliedPolicyGen_{ 0u };
        bool hookClipActive_{ false };
        bool applyingPolicyOnHookThread_{ false };
        HWND hookShieldHwnd_{ nullptr };
        bool hookShieldVisible_{ false };

        // HookThread -> PipeIoThread 无锁 SPSC 队列
        HookEventRingBuffer hookRing_{};

        // 三大常驻工作线程
        std::thread pipeIoThread_;
        std::thread injectThread_;
        std::thread desktopWatcherThread_;
    };
#ifdef _MSC_VER
#pragma warning(pop)
#endif
} // namespace MiDisplay::InputService
