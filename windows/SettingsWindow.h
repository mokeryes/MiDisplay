#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <winrt/Microsoft.UI.Dispatching.h>
#include <winrt/Microsoft.UI.Windowing.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>

#include "BleClient.h"
#include "Config.h"

// 多显示器 + 蓝牙（BLE）/ 无线 ADB 双通道设置窗口（原生 WinUI 3）。
class SettingsWindow
{
public:
    SettingsWindow();
    ~SettingsWindow();

    SettingsWindow(SettingsWindow const&) = delete;
    SettingsWindow& operator=(SettingsWindow const&) = delete;

    void Show();
    void Hide();
    std::function<void()> OnSaved;
    std::function<bool(bool)> OnCaptureChanged;

    bool IsVisible() const { return IsWindowVisible(m_hwnd) != FALSE; }

private:
    void BuildUi();
    void ApplyTheme();
    void ResizeToContent();
    void CenterOnScreen();

    void ReloadDraftsFromConfig();
    void RefreshMonitorSelector();
    void LoadDraftToForm(int index);
    void CommitFormToCurrentDraft();
    void AddMonitor();
    void RemoveCurrentMonitor();
    void UpdateChannelControlsState();

    void ToggleScan();
    void StopScan();
    void RenderDiscoveredDevices(std::vector<BleProtocol::DiscoveredBleDevice> const& devices);

    void StartAdbProvisioning();
    void Save();

    void SyncStartupSwitch();
    void ChangeStartup();
    void SyncVolumeKeySwitch();
    void ChangeVolumeKeys();
    void SyncShowMonitorVolumeOsdSwitch();
    void ChangeShowMonitorVolumeOsd();

    std::shared_ptr<std::atomic<bool>> m_alive = std::make_shared<std::atomic<bool>>(true);
    winrt::Microsoft::UI::Dispatching::DispatcherQueue m_dispatcher{ nullptr };

    winrt::Microsoft::UI::Xaml::Window m_window{ nullptr };
    winrt::Microsoft::UI::Windowing::AppWindow m_appWindow{ nullptr };
    HWND m_hwnd{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Grid m_root{ nullptr };
    std::vector<winrt::Microsoft::UI::Xaml::Controls::Border> m_sectionCards;
    winrt::Microsoft::UI::Xaml::Controls::Button m_saveButton{ nullptr };

    // 多显示器编辑状态
    std::vector<Config::MonitorProfile> m_drafts;
    int m_editingIndex{ 0 };
    bool m_loadingForm{ false };

    winrt::Microsoft::UI::Xaml::Controls::ComboBox m_monitorSelector{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Button m_addMonitorButton{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Button m_deleteMonitorButton{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBox m_nameField{ nullptr };

    // 蓝牙（BLE）配置控件
    winrt::Microsoft::UI::Xaml::Controls::ToggleSwitch m_bleSwitch{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_bleDetailsPanel{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Button m_scanButton{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_scanStatusText{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_scanListPanel{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBox m_bleDeviceIdField{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBox m_bleTokenField{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Button m_provisionButton{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::InfoBar m_provisionInfo{ nullptr };
    bool m_scanning{ false };
    bool m_provisioning{ false };
    std::unique_ptr<BleManager> m_scanner;

    // 无线 ADB 配置控件
    winrt::Microsoft::UI::Xaml::Controls::ToggleSwitch m_adbSwitch{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBox m_adbAddressField{ nullptr };

    winrt::Microsoft::UI::Xaml::Controls::InfoBar m_errorInfo{ nullptr };

    // 全局系统选项
    winrt::Microsoft::UI::Xaml::Controls::ToggleSwitch m_startupSwitch{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::InfoBar m_startupError{ nullptr };
    bool m_syncingStartup{ false };

    winrt::Microsoft::UI::Xaml::Controls::ToggleSwitch m_volumeKeySwitch{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::InfoBar m_volumeKeyError{ nullptr };
    bool m_syncingVolumeKeys{ false };

    winrt::Microsoft::UI::Xaml::Controls::ToggleSwitch m_showMonitorVolumeOsdSwitch{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::InfoBar m_showMonitorVolumeOsdError{ nullptr };
    bool m_syncingShowMonitorVolumeOsd{ false };
};
