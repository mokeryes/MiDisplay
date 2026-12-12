#pragma once

#include <windows.h>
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

    enum class View { TogglePanel, Panel, Settings, Hud, PreviewHud };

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
        Exit
    };

    enum class TransportChannel : int
    {
        None = 0,
        Bluetooth = 1,
        Adb = 2,
    };

    struct MonitorTabItem
    {
        wchar_t name[40]{};
        bool online{};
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
    };

    static_assert(std::is_trivially_copyable_v<Snapshot>);
}
