#pragma once

#include <windows.h>

#include <functional>
#include <optional>
#include <string>

inline constexpr wchar_t kTrayWindowClass[] = L"MiDisplayTrayWindow";
inline constexpr UINT kTrayShowPanelMessage = WM_APP + 100;
inline constexpr UINT kTrayCallbackMessage = WM_APP + 101;
inline constexpr UINT kTrayIconId = 1;

enum class TrayVisualState
{
    Online,
    Offline,
    NotConfigured,
    AdbMissing,
};

// 桌面右下角托盘图标：Shell_NotifyIcon + 一个隐藏消息窗口。
// 图标用 GDI+ 按当前任务栏明暗实时绘制，对齐 macOS MenuBarIcon.swift 的纯单色横竖屏几何
// （display / display-slash / ? / !；深色任务栏纯白 #FFFFFF，浅色任务栏深墨 #1A1A1E，零彩色渐变）。
class TrayIcon
{
public:
    TrayIcon() = default;
    ~TrayIcon();

    TrayIcon(TrayIcon const&) = delete;
    TrayIcon& operator=(TrayIcon const&) = delete;

    bool Install(std::function<void()> onActivate, std::function<void(int)> onCommand);
    void Remove();
    // isPortrait == true 时屏幕外框绘制为竖屏比例，底座依然水平在下
    void SetVisualState(TrayVisualState state, std::wstring const& tooltip, bool isPortrait = false);
    // 独立跨屏激活状态位（渲染优先级：1. 文件传输进度条 > 2. 跨屏激活 ↔ > 3. 常规显示状态）
    void SetKvmCrossingActive(bool active);
    // 跨机文件传输进度百分比（0..100 显示进度条，-1 表示无活跃传输）
    void SetTransferProgressPercent(int percent);
    // 同步原生托盘右键菜单的跨屏开关与光标收回状态
    void SetKvmMenuState(
        bool canToggle,
        bool crossingActive,
        bool cursorLockedOnPeer,
        std::wstring const& lockedPeerName);
    // 同步实屏校准会话状态（为 true 时在原生托盘菜单显示「完成屏幕校准」）
    void SetCalibrationActive(bool active);
    // 设置后右键 / 菜单键直接唤出自定义浮层；未设置时使用原生弹出菜单
    void SetContextMenuHandler(std::function<void()> onContextMenu);
    HWND Window() const { return m_window; }
    static bool GetIconRect(HWND window, RECT& rect);

private:
    static LRESULT CALLBACK WndProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(UINT message, WPARAM wParam, LPARAM lParam);
    void OnTrayEvent(UINT event);
    void ShowContextMenu();
    void UpdateIcon();
    void UpdateTheme();
    void SyncKvmBlinkTimer();
    void EnsureKvmBlinkIcons();
    void DestroyKvmBlinkIcons();
    HICON RenderIcon(bool kvmArrowVisible = true) const;

    HWND m_window{ nullptr };
    HICON m_icon{ nullptr };
    HICON m_kvmBlinkIcons[2]{ nullptr, nullptr };
    bool m_kvmBlinkIconsDark{ false };
    int m_kvmBlinkIconsSize{ 0 };
    bool m_kvmArrowBlinkOn{ true };
    bool m_kvmBlinkTimerActive{ false };
    static constexpr UINT_PTR kKvmBlinkTimerId = 101;
    static constexpr UINT kKvmBlinkIntervalMs = 700;
    TrayVisualState m_state{ TrayVisualState::NotConfigured };
    std::wstring m_tooltip{ L"MiDisplay" };
    bool m_installed{ false };
    // 左键激活防抖：WM_LBUTTONUP / NIN_SELECT / 双击在 kActivateDebounceMs 内只触发一次 m_onActivate
    static constexpr ULONGLONG kActivateDebounceMs = 220;
    ULONGLONG m_lastActivateTick{ 0 };
    bool m_darkTaskbar{ false };
    bool m_isPortrait{ false };
    bool m_kvmCrossingActive{ false };
    int m_transferProgressPercent{ -1 };
    bool m_kvmCanToggle{ false };
    bool m_kvmCursorLockedOnPeer{ false };
    bool m_calibrationActive{ false };
    std::wstring m_kvmLockedPeerName;
    std::function<void()> m_onActivate;
    std::function<void()> m_onContextMenu;
    std::function<void(int)> m_onCommand;
};
