#pragma once

// MiDisplay 系统输入服务（MiDisplayInputService）Named Pipe 异步客户端与运维管理器：
// - 连接 \\.\pipe\MiDisplayInputService_S<currentSessionId>（重叠 I/O，零空耗重连）
// - 未安装服务时零轮询休眠，仅事件驱动唤醒；已安装服务采用 200ms -> 500ms -> 1s -> 3s 退避重连
// - 握手校验协议版本、1s Ping/Pong 心跳保活（1s 超时秒级判定断开并通知无缝降级）
// - 纯相对移动有界流水线，其余操作同步确认。超时表示执行结果未知，不能盲目重放
// - 静态 SCM/注册表/BCrypt SHA-256 状态查询与单次 UAC 安装/更新/卸载运维接口

#include "InputServiceProtocol.h"
#include "SoftKvmEngine.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace MiDisplay::InputService
{
    struct InputServiceClientCallbacks
    {
        std::function<void(HookEventBatchPayload const&)> onHookEvents;
        std::function<void(HookEventBatchPayload const&, uint16_t /*frameFlags*/)> onHookEventsEx;
        std::function<void(DesktopChangedPayload const&)> onDesktopChanged;
        std::function<void(SoftKvm::InputServiceStatus const&)> onStatusChanged;
        std::function<void(InjectAckPayload const&)> onLateInjectAck;
    };

    class InputServiceClient
    {
    public:
        InputServiceClient();
        ~InputServiceClient();

        InputServiceClient(InputServiceClient const&) = delete;
        InputServiceClient& operator=(InputServiceClient const&) = delete;

        void Start(InputServiceClientCallbacks callbacks);
        void Stop();

        // 触发 IO 线程立即重探测 SCM 状态、重连或断开并同步最新 InputServiceStatus
        void RefreshConnection();

        bool IsConnected() const noexcept;
        uint32_t CapabilityFlags() const noexcept;
        SoftKvm::InputServiceStatus GetStatus() const;
        void SetUipiBlockedHint(bool blocked);

        // All submissions come from the single inject thread. On false,
        // outAck.seq != 0 means the batch was submitted but is unconfirmed.
        bool SubmitInjectBatch(
            InjectBatchPayload const& batch,
            InjectAckPayload& outAck,
            uint32_t timeoutMs = 40,
            bool trace = false);

        // True transfers ownership to the pipe. False never enqueues; submit
        // synchronously instead. Completion runs without locks on the I/O or
        // cancellation thread and must not block, wait or resubmit.
        bool TrySubmitRelativeAsync(
            InjectBatchPayload const& batch,
            std::function<void(InjectAckPayload const&, bool confirmed)> completion,
            bool trace = false);
        bool WaitForPendingMoves(uint32_t timeoutMs = 100);

        // 异步策略与安全指令发送（frameFlags 透传 kPolicyFlagSwallowLocalKeysForMerge / kPolicyFlagSwallowLocalMouseForPeerLease）
        bool SendCapturePolicy(UpdateCapturePolicyPayload const& policy, uint16_t policyFlags = 0u);
        bool SendEmergencyUnlock(uint32_t sessionId = 0);
        bool SendKeyUpSweep(uint32_t sessionId = 0);

        // 静态运维与状态查询（独立于客户端实例生命周期）
        static bool IsServiceInstalled();
        static bool IsServiceRunning();
        static SoftKvm::InputServiceStatus QueryInputServiceStatus();
        static bool InstallOrUpdateInputService(std::wstring* outError = nullptr);
        static bool UninstallInputService(std::wstring* outError = nullptr);
        static bool IsFirewallRulesAllowed();
        static bool AllowFirewallRules(std::wstring* outError = nullptr);
        static bool InstallInputServiceAndAllowFirewall(std::wstring* outError = nullptr, bool* outCancelled = nullptr);

    private:
        struct Impl;
        std::unique_ptr<Impl> m_impl;
    };
} // namespace MiDisplay::InputService
