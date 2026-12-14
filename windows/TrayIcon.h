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
    // 设置后右键 / 菜单键直接唤出自定义（WinUI Liquid Glass）浮层；未设置时回退原生弹出菜单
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
    HICON RenderIcon() const;

    HWND m_window{ nullptr };
    HICON m_icon{ nullptr };
    TrayVisualState m_state{ TrayVisualState::NotConfigured };
    std::wstring m_tooltip{ L"MiDisplay" };
    bool m_installed{ false };
    // 左键激活防抖：WM_LBUTTONUP / NIN_SELECT / 双击在 kActivateDebounceMs 内只触发一次 m_onActivate
    static constexpr ULONGLONG kActivateDebounceMs = 220;
    ULONGLONG m_lastActivateTick{ 0 };
    bool m_darkTaskbar{ false };
    bool m_isPortrait{ false };
    std::function<void()> m_onActivate;
    std::function<void()> m_onContextMenu;
    std::function<void(int)> m_onCommand;
};
