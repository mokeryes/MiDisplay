#pragma once

// Win32 DXVA2 DDC/CI 异步硬件驱动管理器。
// - 动态加载 dxva2.dll（无头 VM 缺失 dxva2.dll 时安全降级，绝不阻止进程启动）；
// - 按显示器维护独立串行工作线程 + 50ms 写合并队列（绝不阻塞 WH_KEYBOARD_LL 钩子或 WinUI 3 UI 线程）；
// - 拓扑变化与退出时通过 DestroyPhysicalMonitors 完整释放物理显示器句柄；
// - 非 Windows 平台提供安全空桩，支持在 macOS 上直接编译单元测试。

#include "DdcProtocol.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>

namespace DdcMonitor
{
    using ProbeCallback = std::function<void(DdcProtocol::DdcProbeResult)>;
    using WriteCallback = std::function<void(bool /*success*/, uint8_t /*vcpCode*/, uint32_t /*rawValue*/)>;

    class Manager
    {
    public:
        Manager();
        ~Manager();

        Manager(Manager const&) = delete;
        Manager& operator=(Manager const&) = delete;

        // 是否已成功动态加载 dxva2.dll 及所需低级 DDC/CI 符号
        bool IsDxva2Available() const noexcept;

        // 异步探测指定物理显示器的 DDC/CI 能力（0x10 亮度 / 0x62 音量 / 0x8D 静音 / 0x60 当前端口与 Capabilities）。
        // 回调在工作线程触发，由调用方（如 AppState）封送回托盘线程。
        void ProbeDisplayAsync(
            std::wstring const& displayKey,
            std::wstring const& gdiDeviceName,
            std::optional<int> cachedBrightness,
            std::optional<int> cachedVolume,
            ProbeCallback onComplete);

        // 异步写入任意 VCP 功能码（同一 displayKey + vcpCode 自动覆盖合并，且强制 >= 50ms 节拍间隔）
        void WriteVcpAsync(
            std::wstring const& displayKey,
            std::wstring const& gdiDeviceName,
            uint8_t vcpCode,
            uint32_t rawValue,
            WriteCallback onComplete = {});

        // 便捷异步写入接口
        void SetBrightnessAsync(
            std::wstring const& displayKey,
            std::wstring const& gdiDeviceName,
            int percent,
            uint32_t maxValue,
            WriteCallback onComplete = {});

        void SetContrastAsync(
            std::wstring const& displayKey,
            std::wstring const& gdiDeviceName,
            int percent,
            uint32_t maxValue,
            WriteCallback onComplete = {});

        void SetVolumeAsync(
            std::wstring const& displayKey,
            std::wstring const& gdiDeviceName,
            int percent,
            uint32_t maxValue,
            WriteCallback onComplete = {});

        void SetMuteAsync(
            std::wstring const& displayKey,
            std::wstring const& gdiDeviceName,
            bool muted,
            WriteCallback onComplete = {});

        // 16-bit VCP 0x60 切源接口（100% 兼容旧 uint8_t 调用方，同时支持 Dell/ASUS 16-bit 高位端口码）
        void SetInputSourceAsync(
            std::wstring const& displayKey,
            std::wstring const& gdiDeviceName,
            uint16_t inputCode,
            WriteCallback onComplete = {});

        // 16-bit / 专有 VCP 切源二元组接口（支持标准 0x60、LG 0xF4 专有切源及 16-bit 高位码）
        void SetInputSourceSpecAsync(
            std::wstring const& displayKey,
            std::wstring const& gdiDeviceName,
            DdcProtocol::DdcInputPortSpec spec,
            WriteCallback onComplete = {});

        // 退出兜底同步唤醒（仅用于软熄屏显示器退出恢复亮度，快速单次调用）
        bool SetBrightnessSyncForShutdown(
            std::wstring const& gdiDeviceName,
            int percent,
            uint32_t maxValue) noexcept;

        // 显示拓扑变更（WM_DISPLAYCHANGE / 热插拔）时释放并失效全部缓存物理句柄
        void InvalidateTopology();

        // 停止所有后台工作线程并释放全部物理显示器句柄（幂等）
        void Shutdown();

    private:
        struct Impl;
        std::unique_ptr<Impl> m_impl;
    };
} // namespace DdcMonitor
