#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>

#include "BleProtocol.h"

struct SourceItem
{
    int id;
    wchar_t const* name;
};

// ID: 23=HDMI1 24=HDMI2 29=DP 30=USB-C（与 macOS 版一致）
inline constexpr SourceItem kSourceItems[] = {
    { 29, L"DP" },
    { 23, L"HDMI 1" },
    { 24, L"HDMI 2" },
    { 30, L"USB-C" },
};
inline constexpr size_t kSourceCount = sizeof(kSourceItems) / sizeof(kSourceItems[0]);

// 默认物理输入源（Redmi G Pro 27U）：DP(29) / HDMI 1(23) / HDMI 2(24)，不含幽灵 USB-C(30)；
// 输入源位掩码：bit0=DP bit1=HDMI1 bit2=HDMI2 bit3=USB-C，默认 0x07；
// mask == 0 时 IsSourceSupportedByMask 按 kDefaultSupportedInputsMask (0x07) 处理。
// 以 using 声明导出（与 BleProtocol 内同一实体，不会和 `using namespace BleProtocol` 产生歧义）。
using BleProtocol::kDefaultPhysicalSourceIds;
using BleProtocol::kInputMaskDp;
using BleProtocol::kInputMaskHdmi1;
using BleProtocol::kInputMaskHdmi2;
using BleProtocol::kInputMaskUsbc;
using BleProtocol::kDefaultSupportedInputsMask;
using BleProtocol::SourceIdToMaskBit;
using BleProtocol::IsSourceSupportedByMask;

inline wchar_t const* SourceName(int id)
{
    for (auto const& item : kSourceItems)
        if (item.id == id) return item.name;
    return L"未知";
}

// MTK 寄存器通道（背光等真正生效的硬件写入，支持按指定 ADB 地址控制多台显示器）
namespace Mtk
{
    bool DeployJar(std::wstring const& address);
    // 预部署 HpdDirectTool.jar 到 /data/data/mitv.service/cache/HpdDirectTool.jar
    bool DeployHpdJar(std::wstring const& address);
    // 寄存器直写背光并 RefreshPQ；value >= 1 时同步记账 picture_backlight / xiaomi_picture_backlight。
    // value == 0 为软熄屏态，不写 Settings（防止锁死在熄屏值，与 macOS / Android MonitorController 一致）。
    bool SetBacklight(std::wstring const& address, int value);
    // 优先 settings get global picture_backlight（回退 xiaomi_picture_backlight），两者均无效才读 MTK 寄存器
    std::optional<int> ReadBacklight(std::wstring const& address);
    // 经 logcat 读指定 MTK 寄存器整数值（350ms + 650ms 两段轮询；仅在 Settings.Global 无效时兜底调用）
    std::optional<int> ReadRegister(std::wstring const& address, std::wstring const& key);
    // 寄存器直写精密控光档位（0..3）
    bool SetLocalDimming(std::wstring const& address, int value);
    void RefreshPQ(std::wstring const& address);

    bool DeployJar();
    bool DeployHpdJar();
    bool SetBacklight(int value);
    std::optional<int> ReadBacklight();
    void RefreshPQ();
}

// 画面模式（含 HDR 自动识别）与 MiniLED 精密控光（Redmi G Pro 27U 实测映射，与 macOS DevicePicture 一致）
namespace DevicePicture
{
    using PictureMode = BleProtocol::PictureMode;
    using LocalDimmingLevel = BleProtocol::LocalDimmingLevel;

    struct PictureModeState
    {
        int rawValue{ -1 };
        PictureMode mode{ PictureMode::Unknown };
        bool isHdr{ false };

        explicit PictureModeState(int raw = -1)
            : rawValue(raw)
            , mode(BleProtocol::PictureModeFromRaw(raw))
            , isHdr(BleProtocol::IsHdrPictureModeRaw(raw))
        {
        }
    };

    // 优先 settings get global picture_mode；allowMtkFallback 时再回退 MtkDirectTool 寄存器
    std::optional<PictureModeState> ReadPictureMode(std::wstring const& address, bool allowMtkFallback = true);
    // 按当前 SDR/HDR 状态写入目标画面模式，返回实际写入的 raw 值（Unknown 模式返回 -1 且不写入）
    int SetPictureMode(std::wstring const& address, PictureMode mode, bool isHdr);
    // 常态轮询（preferMtk=false）只读 settings（零 logcat -c 污染）；preferMtk=true 先读寄存器
    std::optional<LocalDimmingLevel> ReadLocalDimming(std::wstring const& address, bool preferMtk = false);
    // 寄存器 + 合并写两个 global settings + RefreshPQ；level 越界返回 false
    bool SetLocalDimming(std::wstring const& address, int level);
}

// 音量直写通道（与小爱同学同一条 AudioManager 路径，瞬时一步到位）
namespace VolDirect
{
    bool DeployJar(std::wstring const& address);
    bool Set(std::wstring const& address, int value, bool showOsd = false);
    bool ToggleMute(std::wstring const& address, bool showOsd = false);

    bool DeployJar();
    bool Set(int value, bool showOsd = false);
    bool ToggleMute(bool showOsd = false);
}

// 解析 "cmd media_session volume --stream 3 --get" 的输出
std::optional<std::pair<int, int>> QueryVolume(std::wstring const& address);
std::optional<std::pair<int, int>> QueryVolume();
