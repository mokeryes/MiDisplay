#pragma once

#ifdef _WIN32
#include <windows.h>
#else
#include <cstdint>
#ifndef WM_APP
#define WM_APP 0x8000u
#endif
using UINT = unsigned int;
using ULONG_PTR = uintptr_t;
struct RECT { long left; long top; long right; long bottom; };
#endif

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>

// The tray is the sole owner of device state. Only fixed-size values cross
// the process boundary. Window handles below identify the current UI session.
namespace TrayProtocol
{
    constexpr UINT Ready = WM_APP + 110;
    constexpr UINT Retire = WM_APP + 111;
    constexpr UINT Present = WM_APP + 112;
    constexpr UINT StateChanged = WM_APP + 113;
    constexpr ULONG_PTR SnapshotId = 1;
    constexpr ULONG_PTR PeerConnectIpId = 2;
    constexpr ULONG_PTR PeerApplyLayoutId = 3;
    inline constexpr ULONG_PTR AudioMixerCommandId = 4;
    inline constexpr ULONG_PTR SetBrightnessByTargetId = 5;
    // P4a: 单屏安全试切 / 按稳定身份切源（绝不依赖选中序号，亦绝不触发多屏同步切源）
    inline constexpr ULONG_PTR SwitchDdcInputByTargetId = 6;
    // P4a: 新 UI 激活时将主题色板的 4 个纯视觉令牌转交托盘进程内的实屏校准浮层（零几何语义）
    inline constexpr ULONG_PTR SetOverlayThemeTokensId = 7;
    // P5: 版本化双端主题事务控制消息（严禁写入高频 Snapshot）
    inline constexpr ULONG_PTR ThemeRequestId = 8;
    inline constexpr ULONG_PTR ThemePhaseId = 9;
    inline constexpr ULONG_PTR ThemeAckId = 10;
    constexpr int MaxMonitors = 8;
    constexpr int MaxDdcInputs = 8;
    constexpr int MaxPeerDiscoveredHosts = 6;
    constexpr int MaxPeerRemoteDisplays = 8;
    constexpr int MaxUnifiedDisplays = 16;
    constexpr int MaxTransferSlots = 8;
    constexpr int MaxTrustedPeers = 6;
    inline constexpr int MaxAudioMics = 12;
    inline constexpr int MaxAudioHosts = 6;
    inline constexpr int MaxAudioOutputs = 16;
    inline constexpr size_t StableKeyCapacity = 160;

    // 规范化物理显示器稳定身份键（N1 根治）：
    // - <= 158 字符（涵盖全部 Windows SDK WCHAR monitorDevicePath[128]）原样保留，保证与旧路径零漂移；
    // - > 158 字符按小端 uint32_t 逐码元计算跨平台一致的 64-bit FNV-1a，输出 141 字符 "h64:<120>#<16hex>"。
    inline std::wstring FormatStableKey(std::wstring_view raw)
    {
        if (raw.empty())
        {
            return {};
        }
        constexpr size_t kMaxVerbatim = StableKeyCapacity - 2;
        if (raw.size() <= kMaxVerbatim)
        {
            return std::wstring(raw);
        }
        uint64_t hash = 14695981039346656037ULL;
        constexpr uint64_t kFnvPrime = 1099511628211ULL;
        using UnsignedWChar = std::make_unsigned_t<wchar_t>;
        for (wchar_t ch : raw)
        {
            uint32_t const code = static_cast<uint32_t>(static_cast<UnsignedWChar>(ch));
            for (unsigned shift = 0; shift < 32; shift += 8)
            {
                hash ^= static_cast<uint64_t>((code >> shift) & 0xFFu);
                hash *= kFnvPrime;
            }
        }
        static constexpr wchar_t kHex[] = L"0123456789abcdef";
        std::wstring suffix(16, L'0');
        for (size_t i = 0; i < 16; ++i)
        {
            unsigned const shift = static_cast<unsigned>((15 - i) * 4);
            suffix[i] = kHex[static_cast<size_t>((hash >> shift) & 0x0Fu)];
        }
        std::wstring out;
        out.reserve(4 + 120 + 1 + 16);
        out.append(L"h64:");
        out.append(raw.substr(0, 120));
        out.push_back(L'#');
        out.append(suffix);
        return out;
    }

    enum class BacklightAvailability : uint8_t
    {
        Unspecified = 0, // Legacy / default-initialized struct
        Unknown = 1,     // Display online but no valid brightness reading yet
        Known = 2,       // Valid active reading in backlight
        Unsupported = 3  // Display does not support brightness read/write
    };

    // 编解码自定义 DDC 切源命令参数：(uint32_t(vcpOpcode) << 16) | code；高 8 位为 0 时默认 0x60
    inline constexpr int EncodeDdcInputCommandParam(uint8_t vcpOpcode, uint16_t code) noexcept
    {
        uint32_t const op = (vcpOpcode == 0u || vcpOpcode == 0x60u) ? 0u : static_cast<uint32_t>(vcpOpcode);
        return static_cast<int>((op << 16) | static_cast<uint32_t>(code));
    }

    inline constexpr uint8_t DecodeDdcInputCommandOpcode(int param) noexcept
    {
        uint32_t const raw = static_cast<uint32_t>(param);
        uint8_t const op = static_cast<uint8_t>((raw >> 16) & 0xFFu);
        return op == 0u ? uint8_t(0x60u) : op;
    }

    inline constexpr uint16_t DecodeDdcInputCommandCode(int param) noexcept
    {
        return static_cast<uint16_t>(static_cast<uint32_t>(param) & 0xFFFFu);
    }

    enum class View { TogglePanel, Panel, ContextMenu, Settings, SettingsSynergy, SettingsAudio, Hud, PreviewHud };

    // 托盘跨机音频路由视图模式（与 macOS AudioRouterViewMode 一一对应）
    enum class AudioRouterViewMode : int
    {
        Tape = 0,
        Matrix = 1,
        Dial = 2,
    };

    // HUD 多模态载荷类型（音量 / 亮度 / 3 秒长按软熄屏倒计时 / 热键切源 / 屏幕识别）
    enum class HudMode : int
    {
        Volume = 0,
        Brightness = 1,
        HoldToScreenOff = 2,
        InputSwitch = 3,
        DisplayIdentify = 4,
        DisplayIdentifyAll = 5,
    };

    enum class Command : UINT
    {
        Refresh = WM_APP + 120,
        SwitchSource,
        BeginVolumeDrag,
        SetVolume,
        BeginBacklightDrag,
        SetBacklight,
        ToggleMute,
        SelectMonitor,
        DeviceChanged,
        SetCapture,
        // 新增命令必须保持在 Exit 之前：TrayHost 以 `Refresh..Exit` 闭区间判断是否为 UI 命令
        SetPictureMode,      // value: 0=标准 1=游戏 2=电影
        SetLocalDimming,     // value: 0=关 1=低 2=中 3=高
        SetSyncInputSwitch,  // value: 0/1
        RepairBleAuth,       // 通过无线 ADB 一键修复 BLE 鉴权
        SwapDisplayBindings, // 互换两台外接显示器与物理屏幕的对应关系
        IdentifyMonitor,     // value: 显示器索引（在其对应物理屏幕正中央弹出识别卡片）
        SetShowPictureControls, // value: 0/1（面板「画面模式 / 精密控光」模块）
        SetShowDisplayCard,     // value: 0/1（面板「物理屏幕」模块）
        SetHotkeysSuspended,    // value: 0/1（设置页录制热键期间暂停全局拦截）
        ReloadHotkeys,          // 设置页保存热键 / 控制目标后通知托盘重新加载
        SetDebugLogging,        // value: 0/1
        ReloadOffHostAutoDisconnect, // 设置页切换「异机分屏自动软断开拓扑」后通知托盘立即对账/恢复
        SwitchDdcInput,         // value: (uint32_t(vcpOpcode) << 16) | code（低 16 位为端口值，高 8 位为 0 时默认 0x60）
        ReprobeDdc,             // value: 显示器索引或 -1（重新探测全部外接屏 DDC/CI 能力）
        ReloadExternalDisplayPrefs, // 设置页更新非智能外接屏偏好（音量键接管 / 软件调光 / 自定义端口）后重载
        PeerScanNow,            // 触发 PeerLink 主动子网 TCP 49528 + UDP discover 扫描
        PeerConnectDiscovered,  // value: 发现列表索引 (0..MaxPeerDiscoveredHosts-1) 一键直连
        PeerRespondTrust,       // value: 1=允许首次来连, 0=拒绝
        PeerUnpair,             // 解除已配对主机并发送 0x03 PeerUnpairNotify
        PeerSyncLayout,         // 设置页更新布局后通知托盘重载同步
        PeerDdcRelayBack,       // value: 显示器索引或 -1（经由对端中继 VCP 0x60 切回本机）
        SetClipboardSyncEnabled,    // value: 0/1（剪贴板与跨机文件粘贴同步总开关）
        ReloadClipboardSyncPrefs,   // 设置页修改默认粘贴接收目录后重载
        PasteRemoteFilesToDefault,  // 主面板点击「粘贴至默认目录」触发跨机拉取
        DismissRemoteFileIndex,     // 主面板点击 × 忽略当前待粘贴跨机文件索引
        PauseFileTransfer,          // LPARAM = static_cast<LPARAM>(slotId)（0 兜底首条运行中任务）
        ResumeFileTransfer,         // LPARAM = static_cast<LPARAM>(slotId)（0 兜底首条已暂停任务）
        CancelFileTransfer,         // LPARAM = static_cast<LPARAM>(slotId)（0 兜底主任务）
        DismissTransferCapsule,     // LPARAM = static_cast<LPARAM>(slotId)（0 兜底清空终态）
        ReloadSoftKvmConfig,        // 设置页更新跨屏键鼠配置（开关/热键/互换CmdCtrl/切源跟随）后重载
        SetElevatedStartupTask,     // value: 0/1（免 UAC HighestAvailable 计划任务自启开关）
        SetScreenCalibration,       // value: 1=开启实屏校准, 0=完成并退出校准
        BeginContrastDrag,          // 开始拖动 VCP 0x12 硬件对比度滑块
        SetContrast,                // value: 0..100（VCP 0x12 硬件对比度）
        SetBuiltinBrightness,       // value: 0..100（Tier 0 笔记本内屏 WMI / LCD 亮度）
        SetForceAlphaOverlay,       // value: 0/1（当前外接屏强制启用 Tier 4 点击穿透 Alpha 遮罩）
        ToggleDisplaySoftDisconnect,// value: -1=当前选中屏, 0..99=显示器索引, >=100=物理屏索引(value-100)
        SwitchAllDisplaysInput,     // value: Smart sourceId 或编码后的 DdcInputPortSpec（全屏同步切源）
        SetAudioRoutingMode,        // value: 0=FollowActiveOutputDevice, 1=AlwaysControlCursorMonitor
        SetLocalSeamWarpEnabled,    // value: 0/1（单机异构 PPI 本地接缝重映射开关）
        PeerSwitchTrustedSlot,      // value: 0..MaxTrustedPeers-1（多信任设备快速切换槽）
        PeerRemoveTrustedSlot,      // value: 0..MaxTrustedPeers-1（移除信任设备历史槽）
        CopyDiagnosticReport,       // value: 0=复制到剪贴板, 1=导出 Markdown 文件到下载目录
        ReloadManualDisplaySizes,   // 设置页修改手动对角线英寸或 Tier 4 遮罩偏好后重载
        ToggleKvmCrossing,          // 托盘一键开关 Soft KVM Toggle 跨屏通道
        ReclaimKvmCursor,           // 兼容旧指令（对等模式下转发为安全回退）
        SetInputServiceEnabled,     // value: 0/1（系统输入服务：设备管理器 / PIN / UAC，热插拔生效）
        UpdateInputService,         // 一键更新已安装的系统输入服务
        AllowFirewallRules,         // 一键放行 Windows 防火墙协同端口（UDP 49527 / TCP 49528-49529 / UDP 49530）
        ToggleSoftKvmCursorLock,    // 托盘一键切换共享光标锁定当前焦点屏幕（PooledOpen <-> PooledCursorLocked）
        SetShowAudioMixer,          // value: 0/1（面板「音频混合器」三栏卡片模块显隐）
        SetAutoSpeakerAec,          // value: 0/1（外放时自动消除麦克风回声开关）
        ToggleAllAudioHosts,        // 一键全开/全关第 2 栏所有在线电脑音源
        SetAudioExpandedColumn,     // value: -1=none, 0=mic, 1=hosts, 2=outputs
        SetAudioRouterViewMode,     // value: 0=Tape, 1=Matrix, 2=Dial
        SetAudioMicExpanded,        // value: 0/1（托盘音频路由底部麦克风模块展开态）
        RescanVirtualMic,           // 重新检测本机虚拟麦克风驱动
        SetAudioRouterExpanded,     // value: 0/1（托盘音频路由折叠/展开态，默认 false 折叠）
        Exit
    };

    enum class TransportChannel : int
    {
        None = 0,
        Bluetooth = 1,
        Adb = 2,
        Ddc = 3,
        SoftwareGamma = 4,
        BuiltinWmi = 5,
        AlphaOverlay = 6,
    };

    // 五级显示控制能力分层（与 SystemDisplay::DisplayControlTier 对齐，POD 传输）
    enum class DisplayControlTier : int
    {
        Tier0BuiltinWmi = 0,
        Tier1Smart = 1,
        Tier2Ddc = 2,
        Tier3SoftwareGamma = 3,
        Tier4AlphaOverlay = 4,
    };

    // 智能音频输出路由策略（与 AudioVolumeRoutingMode 对齐，POD 传输）
    enum class AudioRoutingMode : int
    {
        FollowActiveOutputDevice = 0,
        AlwaysControlCursorMonitor = 1,
    };

    // 当前系统默认音频输出类别（与 AudioOutputCategory 对齐，POD 传输）
    enum class AudioOutputKind : int
    {
        Unknown = 0,
        Hdmi = 1,
        DisplayPort = 2,
        Thunderbolt = 3,
        Bluetooth = 4,
        Usb = 5,
        BuiltIn = 6,
        Headphones = 7,
        Virtual = 8,
    };

    // 三级显示器控制后端（与 SystemDisplay::DisplayBackendKind 对齐，POD 传输）
    enum class DisplayBackend : int
    {
        Smart = 0,
        Ddc = 1,
        SoftwareGamma = 2,
    };

    struct DdcInputItem
    {
        uint16_t code{ 0 };
        uint8_t vcpOpcode{ 0x60 };
        bool isCustom{ false };
        bool isLocalAnchored{ false };
        bool isPeerAnchored{ false };
        wchar_t label[24]{};
    };

    struct TrustedPeerSlotItem
    {
        char hostId[48]{};
        wchar_t hostName[48]{};
        char os[16]{};
        char lastIp[24]{};
        bool isActive{ false };
        bool isConnected{ false };
    };

    enum class PeerLinkStatus : int
    {
        Unpaired = 0,
        Disconnected = 1,
        Connecting = 2,
        Connected = 3,
    };

    // 连接介质（与 PeerLink::TransportKind 对齐，POD 传输）
    enum class PeerTransportKind : uint8_t
    {
        Unknown = 0,
        Wired = 1,
        Wifi = 2,
    };

    enum class PeerLayoutEdge : int
    {
        Right = 0,
        Left = 1,
        Top = 2,
        Bottom = 3,
    };

    struct PeerDiscoveredHostItem
    {
        char hostId[48]{};
        wchar_t hostName[48]{};
        char os[16]{};
        char ip[24]{};
        uint16_t ctrlPort{ 49528 };
        bool isLinkLocal{ false };
        bool isWiredHint{ false };
        int rttMs{ -1 };
    };

    struct UnifiedDisplayItem
    {
        char hostId[48]{};
        char hostOs[16]{};
        wchar_t hostName[48]{};
        char displayKey[96]{};
        char pnpId[16]{};
        uint32_t serialNumber{ 0 };
        wchar_t title[48]{};
        bool isBuiltin{ false };
        bool isPrimary{ false };
        bool isLocal{ false };
        int rotationDegrees{ 0 };
        double widthMm{ 597.0 };
        double heightMm{ 336.0 };
        double logicalW{ 1920.0 };
        double logicalH{ 1080.0 };
        double xMm{ 0.0 };
        double yMm{ 0.0 };
    };

    // UI -> Tray WM_COPYDATA 载荷：手动输入 IP 直连 (dwData = PeerConnectIpId)
    struct PeerConnectIpPayload
    {
        char ip[64]{};
        uint16_t ctrlPort{ 49528 };
    };

    // UI -> Tray WM_COPYDATA 载荷：提交画布多屏物理毫米布局并应用至系统 (dwData = PeerApplyLayoutId)
    struct PeerApplyLayoutPayload
    {
        bool applyToSystem{ true };
        int displayCount{ 0 };
        UnifiedDisplayItem displays[MaxUnifiedDisplays]{};
    };

    // UI -> Tray WM_COPYDATA 载荷：音频混合器按 globalId / hostId 寻址操作 (dwData = AudioMixerCommandId)
    enum class AudioUiOp : int
    {
        SelectActiveMic = 1,
        ToggleMicMute = 2,
        SetMicVolume = 3,
        ToggleMicReceiver = 4,
        ToggleHostMute = 5,
        SetHostVolume = 6,
        ToggleOutputMute = 7,
        SetOutputVolume = 8,
        ToggleOutputHostRoute = 9,
        SetOutputHostRoute = 10,
        DisconnectAllOutputRoutes = 11,
        SelectFocusedOutput = 12,
        SetMasterOutputVolume = 13,
        ToggleMasterOutputMute = 14,
        BeginMasterOutputDrag = 15,
    };

    struct AudioMixerCommandPayload
    {
        AudioUiOp op{ AudioUiOp::SelectActiveMic };
        int value{ 0 };
        bool isPreview{ false };
        char targetId[128]{};
        char secondaryId[48]{};
    };

    // UI -> Tray WM_COPYDATA 载荷：按稳定屏幕身份精确写入亮度 (dwData = SetBrightnessByTargetId)
    struct SetBrightnessByTargetPayload
    {
        wchar_t targetId[StableKeyCapacity + 16]{}; // e.g. "smart:<id>", "external:<stableKey>", "builtin:<stableKey>"
        int value{ 0 };
        bool isPreview{ false };
    };
    static_assert(std::is_trivially_copyable_v<SetBrightnessByTargetPayload>);
    static_assert(std::is_standard_layout_v<SetBrightnessByTargetPayload>);

    // UI -> Tray WM_COPYDATA 载荷：按稳定屏幕身份对单块 DDC 外接屏切源 (dwData = SwitchDdcInputByTargetId)
    // G01：requestId 由 UI 侧 SafePortLearningController 绑定 (stableKey, vcpOpcode, code, requestId)；
    // 托盘侧只对 targetId 命中的唯一屏幕执行单屏写入，永不读取 syncInputSwitch、永不回退当前选中屏。
    struct SwitchDdcInputByTargetPayload
    {
        wchar_t targetId[StableKeyCapacity + 16]{}; // "external:<stableKey>"
        uint8_t vcpOpcode{ 0x60 };
        uint16_t code{ 0 };
        uint64_t requestId{ 0 };
        uint8_t isTrial{ 0 }; // 1 = G01 未验证端口试切（抑制 Soft KVM 移交与对端 DDC 中继）
    };
    static_assert(std::is_trivially_copyable_v<SwitchDdcInputByTargetPayload>);
    static_assert(std::is_standard_layout_v<SwitchDdcInputByTargetPayload>);

    // UI -> Tray WM_COPYDATA 载荷：实屏校准浮层可选主题视觉令牌 (dwData = SetOverlayThemeTokensId)
    // 仅 accent / surface / ink / line 四个 ARGB32 颜色，active=false 表示恢复旧版固定配色。
    struct OverlayThemeTokensPayload
    {
        bool active{ false };
        uint32_t accentArgb{ 0 };
        uint32_t surfaceArgb{ 0 };
        uint32_t inkArgb{ 0 };
        uint32_t lineArgb{ 0 };
    };
    static_assert(std::is_trivially_copyable_v<OverlayThemeTokensPayload>);
    static_assert(std::is_standard_layout_v<OverlayThemeTokensPayload>);

    // P5: 版本化双端主题事务控制消息载荷 (dwData = ThemeRequestId / ThemePhaseId / ThemeAckId)
    inline constexpr uint32_t ThemeProtocolVersion = 1u;

    inline constexpr uint8_t ThemeActionApply = 0u;
    inline constexpr uint8_t ThemeActionRestoreDefault = 1u;
    inline constexpr uint8_t ThemeActionCancelPending = 2u;
    inline constexpr uint8_t ThemeActionRequestSync = 3u;

    inline constexpr uint8_t ThemeAppearanceSystem = 0u;
    inline constexpr uint8_t ThemeAppearanceLight = 1u;
    inline constexpr uint8_t ThemeAppearanceDark = 2u;

    inline constexpr uint8_t ThemePhaseSync = 0u;
    inline constexpr uint8_t ThemePhasePrepare = 1u;
    inline constexpr uint8_t ThemePhaseCommit = 2u;
    inline constexpr uint8_t ThemePhaseRollback = 3u;
    inline constexpr uint8_t ThemePhaseConfirmed = 4u;

    inline constexpr uint32_t ThemePhaseFlagPersisted = 1u << 0;
    inline constexpr uint32_t ThemePhaseFlagLiveSwitchingAllowed = 1u << 1;
    inline constexpr uint32_t ThemePhaseFlagIsRestoreFallback = 1u << 2;
    inline constexpr uint32_t ThemePhaseFlagWaitingHostSafePoint = 1u << 3;

    inline constexpr uint8_t ThemeAckPhasePrepare = 1u;
    inline constexpr uint8_t ThemeAckPhaseCommit = 2u;

    inline constexpr uint32_t ThemeAckFlagOk = 1u << 0;
    inline constexpr uint32_t ThemeAckFlagWaitingSafePoint = 1u << 1;

    // UI -> Host (dwData = ThemeRequestId = 8)
    struct ThemeRequestPayload
    {
        uint32_t protocolVersion{ ThemeProtocolVersion };
        uint32_t flags{ 0 };
        uint64_t sessionId{ 0 };
        uint8_t action{ ThemeActionApply };         // 0=Apply, 1=RestoreDefault, 2=CancelPending, 3=RequestSync
        uint8_t appearance{ ThemeAppearanceSystem }; // 0=system, 1=light, 2=dark
        char themeId[64]{};
    };
    static_assert(std::is_trivially_copyable_v<ThemeRequestPayload>);
    static_assert(std::is_standard_layout_v<ThemeRequestPayload>);

    // Host -> UI (dwData = ThemePhaseId = 9)
    struct ThemePhasePayload
    {
        uint32_t protocolVersion{ ThemeProtocolVersion };
        uint32_t flags{ 0 }; // bit0=persisted, bit1=liveSwitchingAllowed, bit2=isRestoreFallback, bit3=waitingHostSafePoint
        uint64_t sessionId{ 0 };
        uint64_t sequence{ 0 };
        uint8_t phase{ ThemePhaseSync };            // 0=Sync, 1=Prepare, 2=Commit, 3=Rollback, 4=Confirmed
        uint8_t appearance{ ThemeAppearanceSystem }; // 0=system, 1=light, 2=dark
        uint8_t errorCode{ 0 };
        uint8_t reserved{ 0 };
        char themeId[64]{};
        char version[32]{};
        char messageUtf8[128]{};
        OverlayThemeTokensPayload overlayTokens{};
    };
    static_assert(std::is_trivially_copyable_v<ThemePhasePayload>);
    static_assert(std::is_standard_layout_v<ThemePhasePayload>);

    // UI -> Host (dwData = ThemeAckId = 10)
    struct ThemeAckPayload
    {
        uint32_t protocolVersion{ ThemeProtocolVersion };
        uint32_t flags{ 0 }; // bit0=ok, bit1=waitingSafePoint
        uint64_t sessionId{ 0 };
        uint64_t sequence{ 0 };
        uint8_t ackPhase{ ThemeAckPhasePrepare }; // 1=PrepareAck, 2=CommitAck
        uint8_t errorCode{ 0 };
        uint16_t reserved{ 0 };
        char errorCategory[48]{};
    };
    static_assert(std::is_trivially_copyable_v<ThemeAckPayload>);
    static_assert(std::is_standard_layout_v<ThemeAckPayload>);

    // 轻量定长 UTF-8 安全截断拷贝（确保 '\0' 结尾且不劈裂多字节 UTF-8 字符，尾字节清零）
    template <size_t N>
    inline void CopyUtf8Fixed(char (&dst)[N], std::string_view src) noexcept
    {
        static_assert(N > 0);
        for (size_t i = 0; i < N; ++i)
        {
            dst[i] = '\0';
        }
        size_t len = src.size() < (N - 1) ? src.size() : (N - 1);
        // If truncating inside a multi-byte UTF-8 sequence, step back to the sequence lead byte.
        if (len < src.size() && len > 0)
        {
            size_t back = len;
            while (back > 0 && (static_cast<unsigned char>(src[back]) & 0xC0u) == 0x80u)
            {
                --back;
            }
            if (back < len)
            {
                unsigned char lead = static_cast<unsigned char>(src[back]);
                size_t expected = 1;
                if ((lead & 0xE0u) == 0xC0u) expected = 2;
                else if ((lead & 0xF0u) == 0xE0u) expected = 3;
                else if ((lead & 0xF8u) == 0xF0u) expected = 4;
                if (back + expected > len)
                {
                    len = back;
                }
            }
        }
        for (size_t i = 0; i < len; ++i)
        {
            if (src[i] == '\0')
            {
                len = i;
                break;
            }
            dst[i] = src[i];
        }
        dst[len] = '\0';
    }

    template <size_t N>
    inline std::string ReadUtf8Fixed(char const (&src)[N])
    {
        size_t len = 0;
        while (len < N && src[len] != '\0') ++len;
        return std::string(src, len);
    }

    inline constexpr uint8_t EncodeThemeAppearanceCode(std::string_view appearance) noexcept
    {
        if (appearance == "light") return ThemeAppearanceLight;
        if (appearance == "dark")  return ThemeAppearanceDark;
        return ThemeAppearanceSystem;
    }

    inline constexpr std::string_view DecodeThemeAppearanceCode(uint8_t code) noexcept
    {
        switch (code)
        {
        case ThemeAppearanceLight: return "light";
        case ThemeAppearanceDark:  return "dark";
        default:                   return "system";
        }
    }

    inline ThemeRequestPayload MakeThemeRequestPayload(
        uint64_t sessionId,
        uint8_t action,
        std::string_view themeId,
        uint8_t appearance = ThemeAppearanceSystem,
        uint32_t flags = 0) noexcept
    {
        ThemeRequestPayload p{};
        p.protocolVersion = ThemeProtocolVersion;
        p.flags = flags;
        p.sessionId = sessionId;
        p.action = action;
        p.appearance = appearance;
        CopyUtf8Fixed(p.themeId, themeId);
        return p;
    }

    inline ThemePhasePayload MakeThemePhasePayload(
        uint64_t sessionId,
        uint64_t sequence,
        uint8_t phase,
        std::string_view themeId,
        std::string_view version,
        uint8_t appearance,
        uint32_t flags,
        OverlayThemeTokensPayload overlayTokens = {},
        std::string_view messageUtf8 = {},
        uint8_t errorCode = 0) noexcept
    {
        ThemePhasePayload p{};
        p.protocolVersion = ThemeProtocolVersion;
        p.flags = flags;
        p.sessionId = sessionId;
        p.sequence = sequence;
        p.phase = phase;
        p.appearance = appearance;
        p.errorCode = errorCode;
        CopyUtf8Fixed(p.themeId, themeId);
        CopyUtf8Fixed(p.version, version);
        CopyUtf8Fixed(p.messageUtf8, messageUtf8);
        p.overlayTokens = overlayTokens;
        return p;
    }

    inline ThemeAckPayload MakeThemeAckPayload(
        uint64_t sessionId,
        uint64_t sequence,
        uint8_t ackPhase,
        bool ok,
        bool waitingSafePoint = false,
        std::string_view errorCategory = {},
        uint8_t errorCode = 0) noexcept
    {
        ThemeAckPayload p{};
        p.protocolVersion = ThemeProtocolVersion;
        p.flags = (ok ? ThemeAckFlagOk : 0u) | (waitingSafePoint ? ThemeAckFlagWaitingSafePoint : 0u);
        p.sessionId = sessionId;
        p.sequence = sequence;
        p.ackPhase = ackPhase;
        p.errorCode = errorCode;
        CopyUtf8Fixed(p.errorCategory, errorCategory);
        return p;
    }

    struct AudioMicSlot
    {
        char globalId[128]{};
        char hostId[48]{};
        char name[64]{};
        char hostShortName[32]{};
        int kind{ 0 };          // AudioEndpointKind
        int volume{ 70 };       // 0..100
        bool isActive{ false }; // 全局唯一激活收音主麦
        bool muted{ false };
        bool online{ false };
    };

    struct AudioHostSlot
    {
        char hostId[48]{};
        char name[64]{};
        char shortName[32]{};
        char osLabel[16]{}; // "macOS" | "Win 11"
        int volume{ 100 };  // 0..100
        bool muted{ false };
        bool receivesActiveMic{ false };
        bool hasVirtualMicSink{ false };
        bool isLocal{ false };
        bool online{ false };
    };

    struct AudioOutputSlot
    {
        char globalId[128]{};
        char hostId[48]{};
        char name[64]{};
        char hostShortName[32]{};
        int kind{ 0 };      // AudioEndpointKind
        int gainMode{ 0 };  // OutputGainControlMode
        int volume{ 50 };   // 0..100
        bool muted{ false };
        bool online{ false };
        bool suspendedByDisconnect{ false };
        uint32_t routedHostsMask{ 0 };
        bool isDefaultSystemOutput{ false };
    };

    struct PeerDisplayItem
    {
        wchar_t name[48]{};
        char displayKey[96]{};
        char pnpId[16]{};
        uint32_t serialNumber{ 0 };
        double orientedWidthMm{ 597.0 };
        double orientedHeightMm{ 336.0 };
        int pixelWidth{ 1920 };
        int pixelHeight{ 1080 };
        bool isActive{ true };
        bool supportsDdcInput{ false };
        uint16_t anchoredVcp60{ 0 };
    };

    struct MonitorTabItem
    {
        char id[40]{};
        wchar_t name[40]{};
        bool online{};
        // —— 实时通道在线与端口能力快照（Wave 2 AppState 写入，MainWindow / SettingsWindow 读取）——
        bool bleOnline{};
        bool adbOnline{};
        uint8_t supportedInputsMask{ 0x07 }; // bit0=DP(29), bit1=HDMI1(23), bit2=HDMI2(24), bit3=USBC(30)
        bool isAutoSoftDisconnected{ false };
        // —— 控制后端与五级能力元数据（POD）——
        DisplayBackend backend{ DisplayBackend::Smart };
        DisplayControlTier controlTier{ DisplayControlTier::Tier1Smart };
        bool isBuiltin{ false };
        bool isManualSoftDisconnected{ false };
        bool supportsDdcVolume{ false };
        bool supportsDdcInput{ false };
        bool supportsDdcContrast{ false };
        bool forceAlphaOverlay{ false };
        bool captureVolumeKeys{ true };
        wchar_t stableKey[StableKeyCapacity]{};
    };

    // 单块物理屏幕摘要（供主面板显示屏幕状态与「⇄ 互换对应」）
    struct PhysicalDisplaySlot
    {
        wchar_t title[48]{};
        wchar_t subtitle[64]{};
        wchar_t stableKey[StableKeyCapacity]{};
        wchar_t boundMonitorName[40]{};
        RECT bounds{};
        bool isBuiltin{};
        bool isPrimary{};
        bool isPortrait{};
        bool isSmartMonitor{ true };
        DisplayBackend backend{ DisplayBackend::Smart };
        DisplayControlTier controlTier{ DisplayControlTier::Tier1Smart };
        bool ddcProbed{ false };
        bool ddcHardwareSupported{ false };
        bool ddcVolumeSupported{ false };
        bool ddcContrastSupported{ false };
        int ddcContrast{ 50 };
        bool isHdrActive{ false };
        bool isSoftDisconnected{ false };
        bool forceAlphaOverlay{ false };
        uint16_t anchoredLocalInputCode{ 0 };
        double orientedWidthMm{ 0.0 };
        double orientedHeightMm{ 0.0 };
        double manualDiagonalInches{ 0.0 };
    };

    // 单条跨机文件传输多槽摘要（严格定长 POD，零动态容器）
    struct TransferSlotItem
    {
        uint32_t slotId{ 0 };
        int direction{ 0 };         // 0=None, 1=Sending, 2=Receiving
        int phase{ 0 };             // 0=Idle, 1=Running, 2=Completed, 3=Failed, 4=Cancelled, 5=Paused
        bool manifestFinal{ false };
        bool isDropFallback{ false };
        bool capsuleVisible{ false };
        int filesDone{ 0 };
        int totalFiles{ 0 };
        uint64_t bytesDone{ 0 };
        uint64_t totalBytes{ 0 };
        int percent{ 0 };
        double bytesPerSec{ 0.0 };
        int etaSeconds{ -1 };
        wchar_t headline[96]{};
        wchar_t error[96]{};
        wchar_t firstPath[260]{};
        wchar_t destDir[260]{};
    };

    struct Snapshot
    {
        int source{ -1 };
        int volume{};
        int maximum{ 100 };
        int backlight{};
        BacklightAvailability backlightAvailability{ BacklightAvailability::Unspecified };
        bool online{};
        bool adbMissing{};
        bool configured{};
        bool muted{};
        int monitorCount{};
        int selectedMonitor{};
        TransportChannel activeChannel{ TransportChannel::None };
        TransportChannel standbyChannel{ TransportChannel::None };
        int activeLatencyMs{ -1 };
        int standbyLatencyMs{ -1 };
        wchar_t selectedName[40]{};
        wchar_t statusSummary[160]{};
        MonitorTabItem monitors[MaxMonitors]{};

        // —— 画面模式 / 精密控光 / 同步切源 / BLE 鉴权修复（新增字段均带默认值，保持 POD 与旧 UI 兼容）——
        int pictureMode{ -1 };          // -1=Unknown 0=标准 1=游戏 2=电影
        int localDimming{ -1 };         // -1=Unknown 0=关 1=低 2=中 3=高
        bool isHdr{ false };
        bool syncInputSwitch{ false };
        bool bleAuthFailed{ false };
        bool canRepairBleViaAdb{ false };
        bool bleRepairing{ false };
        wchar_t pictureSummary[48]{};
        wchar_t bleRepairMessage[96]{};

        // —— 面板模块开关 / 软熄屏 / 物理屏幕 ——
        bool showPictureControls{ true };
        bool showDisplayCard{ true };
        bool isScreenOff{ false };
        bool canSwapDisplayBindings{ false };
        bool selectedIsPortrait{ false };
        int physicalDisplayCount{ 0 };
        PhysicalDisplaySlot physicalDisplays[MaxMonitors]{};

        // 各输入端口（顺序对应 kSourceItems: 0=DP(29), 1=HDMI1(23), 2=HDMI2(24), 3=USB-C(30)）
        // 归属主机 OS：0=None, 1=Mac, 2=Win
        int portHostOs[4]{};

        // 当前选中显示器的有效输入源掩码（bit0=DP(29), bit1=HDMI1(23), bit2=HDMI2(24), bit3=USBC(30)）
        uint8_t supportedInputsMask{ 0x07 };

        // —— 当前选中显示器的 5 级后端能力与 DDC 单向输入源列表（POD）——
        DisplayBackend selectedBackend{ DisplayBackend::Smart };
        DisplayControlTier selectedTier{ DisplayControlTier::Tier1Smart };
        bool selectedSupportsVolume{ true };
        bool selectedSupportsInput{ true };
        bool selectedDdcBlindWrite{ false };
        bool selectedSupportsContrast{ false };
        int selectedContrast{ 50 };
        bool selectedForceAlphaOverlay{ false };
        bool selectedAlphaOverlayActive{ false };
        bool selectedHdrActive{ false };
        bool selectedSoftDisconnected{ false };
        bool selectedCanSoftDisconnect{ false };
        uint16_t selectedAnchoredInputCode{ 0 };
        int ddcInputCount{ 0 };
        DdcInputItem ddcInputs[MaxDdcInputs]{};

        // —— Tier 0 笔记本内置屏 WMI / LCD 亮度状态（POD）——
        bool hasBuiltinDisplay{ false };
        bool builtinBrightnessSupported{ false };
        int builtinBrightness{ 100 };
        wchar_t builtinDisplayName[48]{};

        // —— 多模态 HUD 载荷（每次触发音量 / 亮度 / 软熄屏倒计时 / 热键切源 / 屏幕识别时更新并请求 View::Hud）——
        HudMode hudMode{ HudMode::Volume };
        int hudValue{ 0 };
        int hudMax{ 100 };
        bool hudMuted{ false };
        int hudRemainingSec{ 3 };
        int hudProgressPermille{ 1000 }; // 0..1000 -> 0.0..1.0
        int hudScreenIndex{ 1 };
        bool hudIsPortrait{ false };
        bool hudHasTargetRect{ false };
        RECT hudTargetRect{};
        wchar_t hudHeadline[64]{};
        wchar_t hudSubtitle[64]{};
        wchar_t hudBadge[48]{};

        // —— Peer Link 双机协同与全局多屏布局快照（Synergy v2，严格 POD）——
        PeerLinkStatus peerStatus{ PeerLinkStatus::Unpaired };
        bool peerPaired{ false };
        bool peerControlConnected{ false };
        bool peerBulkConnected{ false };
        bool peerIsLinkLocal{ false };
        bool peerIsWired{ false };
        bool peerIsScanning{ false };
        int peerRttMs{ -1 };
        wchar_t peerLocalHostName[48]{};
        char peerLocalHostId[48]{};
        wchar_t peerHostName[48]{};
        char peerHostId[48]{};
        char peerOs[16]{};
        char peerActiveIp[24]{};
        // 本机出站 socket 所在网卡 / 对端上报的连接介质（用于「本机有线/对端无线」等异构展示）
        PeerTransportKind peerLocalTransport{ PeerTransportKind::Unknown };
        PeerTransportKind peerRemoteTransport{ PeerTransportKind::Unknown };
        bool peerRemoteIsLinkLocal{ false };
        char peerLocalIp[24]{};
        wchar_t peerErrorMessage[96]{};
        int peerDiscoveredCount{ 0 };
        PeerDiscoveredHostItem peerDiscovered[MaxPeerDiscoveredHosts]{};

        // 首次来连信任请求（false -> true 触发自动置顶 SettingsWindow -> Pane::Synergy）
        bool hasPendingTrust{ false };
        char pendingTrustHostId[48]{};
        wchar_t pendingTrustHostName[48]{};
        char pendingTrustOs[16]{};
        char pendingTrustIp[24]{};

        int peerRemoteDisplayCount{ 0 };
        PeerDisplayItem peerRemoteDisplays[MaxPeerRemoteDisplays]{};

        // UnifiedWorkspaceLayout 全屏列表（含本机内置/外接与对端内置/外接）
        int64_t unifiedLayoutUpdatedAtMs{ 0 };
        int unifiedDisplayCount{ 0 };
        UnifiedDisplayItem unifiedDisplays[MaxUnifiedDisplays]{};

        int64_t peerLayoutRevision{ 0 };
        PeerLayoutEdge peerLayoutEdge{ PeerLayoutEdge::Right };
        double peerLayoutOffsetMm{ 0.0 };
        char peerLayoutAnchorHostId[48]{};
        char peerLayoutAnchorDisplayKey[96]{};
        char peerLayoutPeerDisplayKey[96]{};

        // —— 双向 DDC 中继状态（POD）——
        bool selectedHasPeerDdcMatch{ false };
        uint16_t selectedPeerAnchoredInputCode{ 0 };
        bool canRelayPullBackToLocal{ false };
        wchar_t relayPullBackMonitorName[48]{};
        wchar_t relayStatusMessage[96]{};

        // —— 剪贴板与跨机文件粘贴同步 / 双层进度投影（严格 POD）——
        bool clipboardSyncEnabled{ true };
        bool remoteFileArmed{ false };
        int remoteFileItemCount{ 0 };
        bool remoteFileHasDirs{ false };
        uint64_t remoteFileKnownBytes{ 0 };
        wchar_t remoteFileName[96]{};

        int transferDirection{ 0 };     // 0=None, 1=Sending, 2=Receiving
        int transferPhase{ 0 };         // 0=Idle, 1=Running, 2=Completed, 3=Failed, 4=Cancelled, 5=Paused
        bool transferManifestFinal{ false };
        int transferFilesDone{ 0 };
        int transferTotalFiles{ 0 };
        uint64_t transferBytesDone{ 0 };
        uint64_t transferTotalBytes{ 0 };
        int transferPercent{ 0 };
        double transferBytesPerSec{ 0.0 };
        int transferEtaSeconds{ -1 };
        bool transferCapsuleVisible{ false };
        wchar_t transferHeadline[96]{};
        wchar_t transferError[96]{};
        wchar_t transferFirstPath[260]{};
        wchar_t transferDestDir[260]{};

        // 多槽并发传输全量投影（最多 MaxTransferSlots = 8 项，兼容顶层单槽镜像字段）
        int transferCount{ 0 };
        TransferSlotItem transfers[MaxTransferSlots]{};

        // —— 跨屏键鼠共享 (Soft KVM Symmetric v2) 状态快照（严格 POD）——
        bool kvmEnabled{ true };
        int kvmState{ 0 };              // 0=Disabled, 1=Locked, 2=PooledLocalFocus, 3=PooledRemoteFocus
        bool kvmProcessElevated{ false };
        bool kvmElevatedTaskInstalled{ false };
        bool kvmIsController{ true };   // 过渡兼容：对等无主从模式下恒填 true
        bool kvmCrossingActive{ false };
        bool kvmCursorLockedOnPeer{ false }; // 语义泛化：共享光标是否已锁定在当前焦点屏幕（poolMode == PooledCursorLocked）
        int kvmPollingRateHz{ 0 };
        uint32_t kvmToggleModMask{ 0x03u };
        uint16_t kvmToggleVk{ 0x4Bu };
        wchar_t kvmLockedPeerName[64]{};

        // —— 系统输入服务（设备管理器 / PIN / UAC）状态快照（严格 POD）——
        bool kvmInputServiceInstalled{ false };
        bool kvmInputServiceRunning{ false };
        bool kvmInputServiceConnected{ false };
        bool kvmInputServiceUiAccess{ false };
        uint8_t kvmInputServiceUpdateState{ 0 }; // 0=NotInstalled, 1=UpToDate, 2=CompatibleUpdateAvailable, 3=IncompatibleUpdateRequired
        bool kvmInputServiceBusy{ false };
        bool kvmUipiBlockedHint{ false };
        bool kvmFirewallAllowed{ false };
        bool kvmFirewallBusy{ false };

        // —— 方案 #1 实屏红/蓝光晕校准会话状态（严格 POD）——
        bool screenCalibrationActive{ false };
        bool screenCalibrationIsInitiator{ false };

        // —— P1 智能音频路由、异构 PPI 接缝重映射、多信任设备槽与诊断反馈（严格 POD）——
        AudioRoutingMode audioRoutingMode{ AudioRoutingMode::FollowActiveOutputDevice };
        AudioOutputKind audioOutputCategory{ AudioOutputKind::Unknown };
        wchar_t audioOutputName[64]{};
        bool localSeamWarpEnabled{ false };
        bool localSeamWarpRecommended{ false };
        int trustedPeerCount{ 0 };
        TrustedPeerSlotItem trustedPeers[MaxTrustedPeers]{};
        wchar_t diagnosticFeedback[96]{};

        // —— Phase 5 跨设备三栏音频混合器状态快照（严格 POD）——
        bool showAudioMixerInPanel{ true };
        bool autoSpeakerAecEnabled{ true };
        bool aecCurrentlyActive{ false };
        int audioExpandedColumn{ 0 };
        AudioRouterViewMode audioViewMode{ AudioRouterViewMode::Tape };
        bool audioRouterExpanded{ false };
        bool audioMicExpanded{ true };
        char audioFocusedOutputId[128]{};
        char localVirtualMicName[64]{};
        int audioMicCount{ 0 };
        int audioHostCount{ 0 };
        int audioOutputCount{ 0 };
        AudioMicSlot audioMics[MaxAudioMics]{};
        AudioHostSlot audioHosts[MaxAudioHosts]{};
        AudioOutputSlot audioOutputs[MaxAudioOutputs]{};
    };

    static_assert(StableKeyCapacity == 160);
    static_assert(std::is_trivially_copyable_v<TransferSlotItem>);
    static_assert(std::is_trivially_copyable_v<TrustedPeerSlotItem>);
    static_assert(std::is_trivially_copyable_v<DdcInputItem>);
    static_assert(std::is_trivially_copyable_v<AudioMicSlot>);
    static_assert(std::is_trivially_copyable_v<AudioHostSlot>);
    static_assert(std::is_trivially_copyable_v<AudioOutputSlot>);
    static_assert(std::is_trivially_copyable_v<AudioMixerCommandPayload>);
    static_assert(std::is_trivially_copyable_v<Snapshot>);
    static_assert(std::is_trivially_copyable_v<PeerConnectIpPayload>);
    static_assert(std::is_trivially_copyable_v<PeerApplyLayoutPayload>);
    static_assert(std::is_standard_layout_v<AudioMicSlot>);
    static_assert(std::is_standard_layout_v<AudioHostSlot>);
    static_assert(std::is_standard_layout_v<AudioOutputSlot>);
    static_assert(std::is_standard_layout_v<AudioMixerCommandPayload>);
    static_assert(std::is_standard_layout_v<Snapshot>);
    static_assert(static_cast<UINT>(Command::SetAudioRouterViewMode) < static_cast<UINT>(Command::Exit));
    static_assert(static_cast<UINT>(Command::SetAudioMicExpanded) < static_cast<UINT>(Command::Exit));
    static_assert(static_cast<UINT>(Command::RescanVirtualMic) < static_cast<UINT>(Command::Exit));
    static_assert(static_cast<UINT>(Command::SetAudioRouterExpanded) < static_cast<UINT>(Command::Exit));
}
