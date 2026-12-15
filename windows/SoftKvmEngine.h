#pragma once

// MiDisplay Wave 4 Win32 Soft KVM 运行时引擎：
// - 专用低延迟输入/钩子线程（WH_KEYBOARD_LL + WH_MOUSE_LL + CursorPortalOverlay + 2.5ms 合并 + 150ms 保活 + 450ms 看门狗）
// - 自注入回环免疫：所有 SendInput 严格标记 dwExtraInfo = 0x4D494453 ("MIDS")，低级钩子无条件忽略
// - ClipCursor 锚定锁与退出/崩溃/锁屏/休眠零残余解锁保障（EmergencyUnlockCursorAtomic）
// - 管理员窗口操控增强（TokenElevation 查询 + schtasks.exe "MiDisplayElevated" ONLOGON /RL HIGHEST 免 UAC 计划任务）

#include "CursorPortalOverlay.h"
#include "PeerProtocol.h"
#include "SoftKvmProtocol.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace SoftKvm
{
    // 查询当前进程是否以管理员权限（TokenElevation）运行
    bool IsCurrentProcessElevated() noexcept;

    // 查询 "MiDisplayElevated" 计划任务是否已安装（CREATE_NO_WINDOW 执行 schtasks.exe /Query）
    bool IsElevatedStartupTaskInstalled() noexcept;

    // 开启/关闭 "MiDisplayElevated" (ONLOGON /RL HIGHEST) 计划任务；
    // 启用时会通过 schtasks.exe /Create 写入，并与 HKCU Run 自启协调避免重复拉起。
    bool SetElevatedStartupTaskEnabled(bool enabled) noexcept;

    struct EngineCallbacks
    {
        std::function<bool(PeerProtocol::PeerMessageType, uint8_t const*, size_t)> sendControlBinary;
        std::function<bool(PeerProtocol::PeerMessageType, std::string_view)> sendControlJson;
        std::function<void(KvmState)> onStateChanged;
    };

    class Engine
    {
    public:
        Engine();
        ~Engine();

        Engine(Engine const&) = delete;
        Engine& operator=(Engine const&) = delete;

        // 崩溃 / 异常退出原子级应急光标解锁（零堆分配、零互斥锁）
        static void EmergencyUnlockCursorAtomic() noexcept;

        bool Start(
            SoftKvmConfig const& config,
            std::string localHostId,
            EngineCallbacks callbacks);
        void Stop();

        void UpdateConfig(SoftKvmConfig const& config);
        void UpdateTopologyContext(
            bool peerConnected,
            PeerProtocol::PeerHostTopology const& localTopology,
            std::optional<PeerProtocol::PeerHostTopology> const& peerTopology,
            PeerProtocol::SharedPeerLayout const& sharedLayout);
        void UpdateUnifiedTopologyContext(
            bool peerConnected,
            PeerProtocol::PeerHostTopology const& localTopology,
            std::optional<PeerProtocol::PeerHostTopology> const& peerTopology,
            PeerProtocol::UnifiedWorkspaceLayout const& unifiedLayout);

        // 线程安全：可直接从 PeerLink Control 读线程调用（0x32 毫秒级直通零队列抖动）
        void HandleControlMessage(
            PeerProtocol::PeerMessageType msgType,
            std::vector<uint8_t> const& payload);

        // 系统休眠/锁屏或热键切源跟随通知
        void HandleSystemSuspendOrLock();
        void NotifyLocalSwitchedDisplayToPeer();

        KvmState CurrentState() const noexcept;

    private:
        struct Impl;
        std::unique_ptr<Impl> m_impl;
    };
} // namespace SoftKvm
