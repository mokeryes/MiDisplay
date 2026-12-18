#pragma once

// MiDisplay 系统输入服务（MiDisplayInputService）Named Pipe 异步客户端与运维管理器：
// - 连接 \\.\pipe\MiDisplayInputService_S<currentSessionId>（重叠 I/O，零空耗重连）
// - 未安装服务时零轮询休眠，仅事件驱动唤醒；已安装服务采用 200ms -> 500ms -> 1s -> 3s 退避重连
// - 握手校验协议版本、1s Ping/Pong 心跳保活（1s 超时秒级判定断开并通知无缝降级）
// - 低延迟同步 SubmitInjectBatch（40ms 超时即回落本机 SendInput）与异步策略/钩子中继回调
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

        // 受控端低延迟注入热路径（由 injectThread 调用；离线/断连/超时返回 false 立即回落本机 SendInput）
        bool SubmitInjectBatch(
            InjectBatchPayload const& batch,
            InjectAckPayload& outAck,
            uint32_t timeoutMs = 40);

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
