#pragma once

// Win32 统一剪贴板同步 + 无限大小索引式文件/文件夹流式传输管理器：
// - AddClipboardFormatListener / WM_CLIPBOARDUPDATE 监听 + 隐私格式过滤 + GetClipboardSequenceNumber 自写守卫
// - CF_UNICODETEXT / 无损 PNG <-> GDI+ CF_DIB + "PNG" / CF_HDROP (<0.2ms 仅顶层 stat 索引)
// - 动态 Ctrl+V RegisterHotKey（仅在 RemoteFileIndex 处于 armed 且开启同步时注册，闲时 0 侵入）
// - <1ms 智能目标目录识别（桌面 / File Explorer IShellWindows 含 Win11 多标签 / 聊天与任意应用默认目录）
// - <250ms 小文件直贴回放（写回 CF_HDROP + 暂解热键 + SendInput Ctrl+V 一步直入微信/飞书等应用）

#include "ClipboardSyncProtocol.h"
#include "PeerProtocol.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace ClipboardAndFileSync
{
    inline constexpr int kPasteHotkeyId = 0x51C0;

    struct PendingRemoteFileSummary
    {
        bool armed{ false };
        int itemCount{ 0 };
        bool hasDirectories{ false };
        uint64_t knownBytes{ 0 };
        std::wstring displayName; // 第一项名称（如 "Architecture.pdf" 或 "DatasetFolder"）
    };

    struct UiSnapshot
    {
        bool enabled{ true };
        PendingRemoteFileSummary pendingRemote;
        ClipboardSync::TransferProgressSnapshot transfer;
    };

    struct Callbacks
    {
        std::function<void(std::function<void()>)> dispatchToTray;
        std::function<bool(PeerProtocol::PeerMessageType, std::string_view /*json*/, uint16_t /*streamId*/)> sendControlJson;
        std::function<bool(PeerProtocol::PeerMessageType, uint8_t const*, size_t, uint16_t /*streamId*/)> sendBulkMessage;
        std::function<void()> onStateChanged;
        std::function<void(bool /*active*/)> onTransferTimerNeeded;
    };

    // 在 Windows 资源管理器中打开并高亮选中文件/文件夹（供胶囊与主面板「打开所在文件夹」复用）
    void OpenFolderAndSelectPath(std::wstring const& targetPath, std::wstring const& fallbackDir = {});

    // 弹出系统文件夹选择框（IFileOpenDialog FOS_PICKFOLDERS），供设置页修改默认接收目录
    std::optional<std::wstring> PickFolderDialog(void* ownerHwnd, std::wstring const& initialDir);

    // 解析系统默认粘贴接收目录（%USERPROFILE%\Downloads\MiDisplay）
    std::wstring DefaultPasteDirectoryPath();

    class Manager
    {
    public:
        Manager();
        ~Manager();

        Manager(Manager const&) = delete;
        Manager& operator=(Manager const&) = delete;

#ifdef _WIN32
        void Start(
            HWND listenerHwnd,
            std::string localHostId,
            bool enabled,
            std::wstring defaultPasteDir,
            Callbacks callbacks);
#endif
        void Stop();

        void SetEnabled(bool enabled);
        void SetDefaultPasteDirectory(std::wstring dir);
        void SetPeerConnectionState(bool controlConnected, bool bulkConnected, std::string peerOs);

        // 在托盘线程调用（响应 TrayHost 的 WM_CLIPBOARDUPDATE / WM_HOTKEY / 定时器）
        void HandleClipboardUpdate();
        bool HandleHotkey(int hotkeyId);
        void Tick();

        // 在托盘线程调用（响应 PeerLink Control 通道 0x20 / 0x24 / 0x25 / 0x2A）
        void HandleControlMessage(
            PeerProtocol::PeerMessageType msgType,
            uint16_t streamId,
            std::vector<uint8_t> const& payload);

        // 可直接在 PeerLink Bulk 读取线程调用（全速流式写盘与 SHA-256 校验，不阻塞托盘 UI 线程）
        void HandleBulkMessage(
            PeerProtocol::PeerMessageType msgType,
            uint16_t streamId,
            std::vector<uint8_t> const& payload);

        // 用户主动面板/胶囊交互指令（托盘线程调用）
        void TriggerPasteToDefaultFolder();
        void DismissPendingRemoteIndex();
        void CancelActiveTransfer();
        void CollapseTransferCapsule();

        UiSnapshot GetUiSnapshot() const;

    private:
        struct Impl;
        std::unique_ptr<Impl> m_impl;
    };
} // namespace ClipboardAndFileSync
