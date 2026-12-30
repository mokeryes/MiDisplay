#pragma once

// MiDisplay Wave 4 Win32 Soft KVM 运行时引擎（纯 Toggle 跨屏模式 + 三档自适应回报率 + 1000Hz 无锁快路径）：
// - 专用低延迟输入/钩子线程（WH_KEYBOARD_LL + WH_MOUSE_LL + CursorPortalOverlay 窄带辉光/Liquid Glass 胶囊 + 动态回报率合并 + 100ms 保活 + 1500ms 看门狗）
// - 自注入回环免疫：所有 SendInput 严格标记 dwExtraInfo = 0x4D494453 ("MIDS")，低级钩子无条件忽略
// - ClipCursor 锚定锁与退出/崩溃/锁屏/休眠零残余解锁保障（EmergencyUnlockCursorAtomic）
// - 管理员窗口操控增强（TokenElevation 查询 + 系统输入服务 MiDisplayInputService 与原生 COM 防火墙规则查询/放行）

#include "ClipboardSyncProtocol.h"
#include "CursorPortalOverlay.h"
#include "PeerProtocol.h"
#include "RustSynergyBridge.h"
#include "ScreenCalibrationOverlay.h"
#include "SoftKvmProtocol.h"

#include <cstdint>
#include <filesystem>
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

    // 历史提权计划任务兼容无操作桩（已由 MiDisplayInputService 系统输入服务取代，统一返回 false）
    bool IsElevatedStartupTaskInstalled() noexcept;
    bool SetElevatedStartupTaskEnabled(bool enabled) noexcept;
    bool RelaunchSelfElevatedIfTaskInstalled() noexcept;

    struct InputServiceStatus
    {
        bool installed = false;
        bool running = false;
        bool connected = false;
        bool uiAccessActive = false;
        uint8_t updateState = 0; // static_cast<uint8_t>(MiDisplay::InputService::ServiceUpdateState)
        uint8_t desktopKind = 0; // static_cast<uint8_t>(MiDisplay::InputService::DesktopKind)
        bool desktopAttached = false;
        bool uipiBlockedHint = false;
    };

    bool IsInputServiceInstalled();
    bool IsInputServiceRunning();
    InputServiceStatus QueryInputServiceStatus();
    bool InstallOrUpdateInputService(std::wstring* outError = nullptr);
    bool UninstallInputService(std::wstring* outError = nullptr);
    bool IsFirewallRulesAllowed();
    bool AllowFirewallRules(std::wstring* outError = nullptr);
    bool InstallInputServiceAndAllowFirewall(std::wstring* outError = nullptr, bool* outCancelled = nullptr);

    // 便携虚拟键码常量（供跨平台热键匹配与单测，零 <windows.h> 依赖）
    inline constexpr uint32_t kVkF14 = 0x7Du;
    inline constexpr uint32_t kVkF15 = 0x7Eu;

    // PooledRemoteFocus 下需要本地拦截并转为 0x16 DisplayBrightnessStep 转发的亮度热键配置
    // upMods / downMods 使用 SoftKvm::kTriggerMod* 位掩码（kTriggerModCtrl/Alt/Shift/Win）
    struct BrightnessHotkeyMatcher
    {
        bool enabled{ false };
        uint32_t upVk{ 0u };
        uint32_t upMods{ 0u };
        uint32_t downVk{ 0u };
        uint32_t downMods{ 0u };
        bool defaultF14F15{ true };

        bool operator==(BrightnessHotkeyMatcher const&) const = default;
    };

    // 纯判定函数：返回 +1（加亮）、-1（减亮）或 0（不匹配）。
    // 严格精确匹配修饰键掩码（例如 Ctrl+F14 绝不误触裸 F14）。
    inline constexpr int MatchRemoteBrightnessHotkey(
        BrightnessHotkeyMatcher const& matcher,
        uint32_t vk,
        uint32_t currentMods) noexcept
    {
        if (!matcher.enabled || vk == 0u)
        {
            return 0;
        }
        uint32_t const normMods = currentMods & kTriggerModMask;
        bool const hasCustomUp = (matcher.upVk != 0u);
        bool const hasCustomDown = (matcher.downVk != 0u);
        if (hasCustomUp && vk == matcher.upVk && normMods == (matcher.upMods & kTriggerModMask))
        {
            return 1;
        }
        if (hasCustomDown && vk == matcher.downVk && normMods == (matcher.downMods & kTriggerModMask))
        {
            return -1;
        }
        if (!hasCustomUp && !hasCustomDown && matcher.defaultF14F15 && normMods == 0u)
        {
            if (vk == kVkF15) return 1;
            if (vk == kVkF14) return -1;
        }
        return 0;
    }

    struct EngineCallbacks
    {
        std::function<bool(PeerProtocol::PeerMessageType, uint8_t const*, size_t)> sendControlBinary;
        std::function<bool(PeerProtocol::PeerMessageType, std::string_view)> sendControlJson;
        std::function<void(KvmState)> onStateChanged;
        // Toggle 跨屏激活态或光标锁定被控端状态变化回调（无锁上下文）：AppState/TrayHost 据此更新托盘 ↔ 图标、Tooltip 与菜单
        std::function<void(bool /*crossingActive*/, bool /*cursorLockedOnPeer*/)> onCrossingModeChanged;
        // 对端 0x34 role_sync 经 LWW 裁决改变本机角色后回调（无锁上下文）：AppState 据此持久化配置并刷新设置页
        std::function<void(KvmRole, std::string const&, int64_t)> onRoleSynced;

        // 方案 #1 实屏校准回调（均在钩子与状态锁之外异步触发，getCalibrationDonePillRect / hitTestCalibrationDoneButton 须为零锁原子读取）
        std::function<Calibration::ScreenRectPx()> getCalibrationDonePillRect;
        std::function<bool(int /*x*/, int /*y*/)> hitTestCalibrationDoneButton;
        std::function<void(int /*cursorX*/, int /*cursorY*/, bool /*dragging*/)> onCalibrationCursorMoved;
        std::function<void(std::string const& /*hoveredSeamId*/)> onCalibrationHoverChanged;
        std::function<void(std::string const& /*seamId*/, double /*deltaMm*/)> onCalibrationSeamDragUpdate;
        std::function<void(std::string const& /*seamId*/, double /*finalDeltaMm*/)> onCalibrationSeamDragEnd;
        std::function<void()> onCalibrationFinishRequested;
        std::function<void()> onCalibrationEscExitRequested;
        std::function<void(std::string const& /*reason*/)> onCalibrationAbortRequested;

        // 方案 #2/#4 跨设备文件拖拽回调（均在释放 stateMutex 后触发，绝不阻塞钩子）
        std::function<void(
            std::string const& /*token*/,
            std::string const& /*dragId*/,
            std::vector<std::filesystem::path> const& /*paths*/)> onAuthorizeDragToken;
        std::function<void(std::string const& /*dragId*/)> onRevokeDragToken;
        std::function<void()> onClearRemoteDragSession;
        // 对称主控端接收对端反向拖拽 Path C 投放回调（交由 ClipboardAndFileSync 解析落点目录并拉流）
        std::function<void(
            ClipboardSync::DragSessionSyncPayload const& /*drag*/,
            int /*dropX*/,
            int /*dropY*/)> onCommitReverseInboundDrag;

        // 系统输入服务状态变更回调（无锁上下文）：AppState/SettingsWindow 据此刷新「运行中 · SYSTEM / 需更新 / 未启用」与 UIPI 提示
        std::function<void(const InputServiceStatus&)> onInputServiceStatusChanged;

        // Symmetric KVM v2 时钟同步与合体态采样节奏回调（可选，默认空，不破坏旧聚合初始化）
        std::function<PeerProtocol::PeerClockSync()> getClockSyncSnapshot;
        std::function<bool()> getPeerSupportsSymmetricV2;
        std::function<void(bool /*pooledActive*/)> onPooledModeForClockSync;

        // PooledRemoteFocus 下拦截亮度热键后的远端转发回调（无锁上下文：direction=+1/-1，转发 0x16 DisplayBrightnessStep）
        std::function<void(int /*direction*/, bool /*isRepeat*/, bool /*released*/)> onRemoteBrightnessKey;

        // PooledRemoteFocus 或本地双盘合并窗口下拦截音量键后的回调（无锁上下文：vk=0xAD/0xAE/0xAF，isRemoteFocus 区分远端/本地目标主机）
        std::function<void(uint32_t /*vk*/, bool /*isRepeat*/, bool /*isRemoteFocus*/)> onRemoteVolumeKey;

        // 双端对齐规范时钟（毫秒，源自 PeerLink::Manager::CanonicalNowMs）；默认空回退本机墙钟
        std::function<int64_t()> canonicalNowMs;
        // Worker thread notification, only on a change of physical mouse host.
        std::function<void()> onMouseSourceChanged;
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
        void SetBrightnessHotkeyMatcher(BrightnessHotkeyMatcher const& matcher);
        void SetCaptureVolumeKeys(bool enabled);

        // 本机角色切换（用户在设置页点击 [主控 | 被控] 或本机裁决后调用）：
        // 非 Locked 时先 OnAbortOrDisconnect("role_changed") 清理粘键/解锁光标，再切换角色并重载钩子。
        void SetLocalRole(KvmRole role, std::string controllerHostId, int64_t roleUpdatedAtMs);

        // 立即向对端发送一次 0x34 role_sync（连接建立对账 / 用户手动切换角色后调用）
        void SendRoleSyncToPeer();

        // 连接/握手建立时兜底同步已知对端身份、OS 与可读主机名（用于修饰键直通判定与 Liquid Glass 通知胶囊文案）
        void SetKnownPeerInfo(std::string_view peerHostId, std::string_view peerOs, std::string_view peerName = {});
        // 同步链路质量快照（PeerLink 16 样本 RTT / 本端与对端介质 / Link-Local）至全自动三档回报率控制器
        void UpdateLinkPollingQuality(LinkPollingInput const& input);
        // 托盘菜单/快捷键触发 Toggle 跨屏开关、对称锁屏或紧急退出
        void ToggleCrossingMode();
        void ToggleCursorLock();
        void ReclaimCursorToController();
        bool IsCrossingActive() const noexcept;
        bool IsCursorLockedOnPeer() const noexcept;
        bool IsCursorLockedOnScreen() const noexcept;
        std::string ActiveFocusHostId() const;
        std::string ActiveLeaseOwnerHostId() const;
        bool IsPeerHoldingMouseLease() const noexcept;
        bool IsPeerMouseSource() const noexcept;
        void SetCrossMouseSpeedScale(double scale) noexcept;
        int EffectivePollingRateHz() const noexcept;
        bool IsPointHittingCrossDeviceSeam(double cursorX, double cursorY) const noexcept;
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
        void NotifyLocalSwitchedDisplayToPeer(
            std::string_view targetDisplayKey = {},
            bool forceHandoff = false);

        // Wave 2 方案 #1 钩子：校准模式免快捷键自由跨屏开关与完整蓝带仲裁会话控制（去角色化新重载 + 兼容旧重载）
        void SetCalibrationFreeCrossActive(bool active);
        void SetCalibrationSession(
            bool active,
            bool localIsDriver,
            Calibration::OverlayScene const& scene,
            PeerProtocol::UnifiedWorkspaceLayout const& layout,
            bool preserveActiveSession = false);
        void SetCalibrationSession(
            bool active,
            std::optional<KvmRole> runtimeRoleOverride,
            Calibration::OverlayScene const& scene,
            PeerProtocol::UnifiedWorkspaceLayout const& layout,
            bool preserveActiveSession = false);
        void UpdateCalibrationGeometry(
            Calibration::OverlayScene const& scene,
            PeerProtocol::UnifiedWorkspaceLayout const& layout);

        // 方案 #2/#4 双向跨设备文件拖拽：由 PeerLink Control 读线程直通同步处理 0x2B DragSessionSync，
        // 严格保证与 0x30 KvmCrossEnter / 0x31 KvmCrossLeave 的 FIFO 顺序。
        // 返回 true 表示已由 SoftKvm 反向拖拽通道消费；false 表示应继续派发至 ClipboardAndFileSync 处理正向入站拖拽。
        bool HandleDragSessionSync(std::vector<uint8_t> const& payload);

        // 方案 #2/#4 目标端收到 0x2B(enter/cancel) 或 0x2C 后点亮/熄灭对端光标旁 10 类 Direct2D 文件浮标
        void SetRemoteDragVisual(
            bool active,
            ClipboardSync::DragFileIconKind iconKind,
            int itemCount);

        KvmState CurrentState() const noexcept;

        InputServiceStatus GetInputServiceStatus() const;
        void RefreshInputServiceConnection();

        // Phase 3 Rust core-rs 协同后端切换（默认 RustCoreV3，可经环境变量 MIDISPLAY_KVM_BACKEND 或持久化开关回退 Legacy）
        void SetBackendPreference(bool persistedV3Enabled) noexcept;
        MiDisplay::Synergy::KvmEngineBackend ActiveBackend() const noexcept;
        MiDisplay::Synergy::RustSynergyBridge* SynergyBridge() noexcept;
        MiDisplay::Synergy::RustSynergyBridge const* SynergyBridge() const noexcept;
        void SetRustDdcExecuteCallback(MiDisplay::Synergy::RustSynergyBridge::DdcExecuteFn cb);

    private:
        struct Impl;
        std::unique_ptr<Impl> m_impl;
    };
} // namespace SoftKvm
