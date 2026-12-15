#pragma once

#include <windows.h>
#include <cstdint>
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
    constexpr int MaxMonitors = 8;
    constexpr int MaxDdcInputs = 8;

    enum class View { TogglePanel, Panel, ContextMenu, Settings, Hud, PreviewHud };

    // HUD 多模态载荷类型（音量 / 亮度 / 3 秒长按软熄屏倒计时 / 热键切源 / 屏幕识别）
    enum class HudMode : int
    {
        Volume = 0,
        Brightness = 1,
        HoldToScreenOff = 2,
        InputSwitch = 3,
        DisplayIdentify = 4,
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
        SwitchDdcInput,         // value: VCP 0x60 单向输入源码 (1..254)
        ReprobeDdc,             // value: 显示器索引或 -1（重新探测全部外接屏 DDC/CI 能力）
        ReloadExternalDisplayPrefs, // 设置页更新非智能外接屏偏好（音量键接管 / 软件调光 / 自定义端口）后重载
        Exit
    };

    enum class TransportChannel : int
    {
        None = 0,
        Bluetooth = 1,
        Adb = 2,
        Ddc = 3,
        SoftwareGamma = 4,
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
        uint8_t code{ 0 };
        bool isCustom{ false };
        bool isLocalAnchored{ false };
        wchar_t label[24]{};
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
        // —— 三级控制后端元数据（POD）——
        DisplayBackend backend{ DisplayBackend::Smart };
        bool supportsDdcVolume{ false };
        bool supportsDdcInput{ false };
        bool captureVolumeKeys{ true };
        wchar_t stableKey[96]{};
    };

    // 单块物理屏幕摘要（供主面板显示屏幕状态与「⇄ 互换对应」）
    struct PhysicalDisplaySlot
    {
        wchar_t title[48]{};
        wchar_t subtitle[64]{};
        wchar_t stableKey[96]{};
        wchar_t boundMonitorName[40]{};
        RECT bounds{};
        bool isBuiltin{};
        bool isPrimary{};
        bool isPortrait{};
        bool isSmartMonitor{ true };
        DisplayBackend backend{ DisplayBackend::Smart };
        bool ddcProbed{ false };
        bool ddcHardwareSupported{ false };
        bool ddcVolumeSupported{ false };
        uint8_t anchoredLocalInputCode{ 0 };
    };

    struct Snapshot
    {
        int source{ -1 };
        int volume{};
        int maximum{ 100 };
        int backlight{};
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

        // —— 当前选中显示器的 3 级后端能力与 DDC 单向输入源列表（POD）——
        DisplayBackend selectedBackend{ DisplayBackend::Smart };
        bool selectedSupportsVolume{ true };
        bool selectedSupportsInput{ true };
        bool selectedDdcBlindWrite{ false };
        uint8_t selectedAnchoredInputCode{ 0 };
        int ddcInputCount{ 0 };
        DdcInputItem ddcInputs[MaxDdcInputs]{};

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
    };

    static_assert(std::is_trivially_copyable_v<Snapshot>);
}
