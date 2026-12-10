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
    };

    static_assert(std::is_trivially_copyable_v<Snapshot>);
}
