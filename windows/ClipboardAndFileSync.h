#pragma once

// Win32 统一剪贴板同步 + 无限大小索引式文件/文件夹流式传输管理器：
// - AddClipboardFormatListener / WM_CLIPBOARDUPDATE 监听 + 隐私格式过滤 + GetClipboardSequenceNumber 自写守卫
// - CF_UNICODETEXT / 无损 PNG <-> GDI+ CF_DIB + "PNG" / CF_HDROP (<0.2ms 仅顶层 stat 索引)
// - 动态 Ctrl+V RegisterHotKey（仅在 RemoteFileIndex 处于 armed 且开启同步时注册，闲时 0 侵入）
// - <1ms 智能目标目录识别（桌面 / File Explorer IShellWindows 含 Win11 多标签 / 聊天与任意应用默认目录）
// - <250ms 小文件直贴回放（写回 CF_HDROP + 暂解热键 + SendInput Ctrl+V 一步直入微信/飞书等应用）
// - Wave 3 方案 #2/#4 独立 m_dragFileToken 授权槽（30s TTL、零剪贴板污染）+ 0x2B/0x2C 跨设备拖拽
//   坐标落点命中识别（含非焦点后台 Explorer + 虚拟目录回退默认目录 6.0s 琥珀色提示）

#include "ClipboardSyncProtocol.h"
#include "PeerProtocol.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace ClipboardAndFileSync
{
    inline constexpr int kPasteHotkeyId = 0x51C0;
    inline constexpr uint64_t kDragFileTokenTtlMs = 30000ULL;
    inline constexpr uint64_t kFallbackDefaultBannerHoldMs = 6000ULL;

    enum class DropTargetKind : int
    {
        Desktop = 0,
        Explorer = 1,
        FallbackDefault = 2,
    };

    // 独立于常规剪贴板状态机的跨设备拖拽文件令牌槽（30s 过期，零剪贴板污染）
    struct DragFileTokenEntry
    {
        std::string token;
        std::string dragId;
        std::vector<std::filesystem::path> paths;
        uint64_t expiresAtMs{ 0 };
    };

    class DragFileTokenSlot
    {
    public:
        void Authorize(
            std::string token,
            std::string dragId,
            std::vector<std::filesystem::path> paths,
            uint64_t nowMs,
            uint64_t ttlMs = kDragFileTokenTtlMs)
        {
            if (token.empty() || paths.empty())
            {
                m_entry.reset();
                return;
            }
            DragFileTokenEntry entry{};
            entry.token = std::move(token);
            entry.dragId = std::move(dragId);
            entry.paths = std::move(paths);
            entry.expiresAtMs = nowMs + ttlMs;
            m_entry = std::move(entry);
        }

        void Revoke(std::string_view dragId = {})
        {
            if (!m_entry.has_value()) return;
            if (dragId.empty() || m_entry->dragId == dragId)
            {
                m_entry.reset();
            }
        }

        std::optional<std::vector<std::filesystem::path>> Validate(std::string_view token, uint64_t nowMs) const
        {
            if (!m_entry.has_value() || token.empty() || token.size() != m_entry->token.size())
            {
                return std::nullopt;
            }
            if (!PeerProtocol::ConstantTimeEqual(
                    reinterpret_cast<uint8_t const*>(token.data()),
                    reinterpret_cast<uint8_t const*>(m_entry->token.data()),
                    m_entry->token.size()))
            {
                return std::nullopt;
            }
            if (m_entry->expiresAtMs > 0 && nowMs > m_entry->expiresAtMs)
            {
                return std::nullopt;
            }
            return m_entry->paths;
        }

        bool HasValidToken(uint64_t nowMs) const noexcept
        {
            return m_entry.has_value()
                && !m_entry->token.empty()
                && !m_entry->paths.empty()
                && (m_entry->expiresAtMs == 0 || nowMs <= m_entry->expiresAtMs);
        }

        std::string ActiveDragId() const
        {
            return m_entry.has_value() ? m_entry->dragId : std::string{};
        }

        std::string ActiveToken() const
        {
            return m_entry.has_value() ? m_entry->token : std::string{};
        }

    private:
        std::optional<DragFileTokenEntry> m_entry;
    };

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
        bool transferFallbackDefaultNotice{ false }; // 跨设备拖拽落点未识别目录，已存至默认目录（6.0s 琥珀色提示）
    };

    struct Callbacks
    {
        std::function<void(std::function<void()>)> dispatchToTray;
        std::function<bool(PeerProtocol::PeerMessageType, std::string_view /*json*/, uint16_t /*streamId*/)> sendControlJson;
        std::function<bool(PeerProtocol::PeerMessageType, uint8_t const*, size_t, uint16_t /*streamId*/)> sendBulkMessage;
        std::function<void()> onStateChanged;
        std::function<void(bool /*active*/)> onTransferTimerNeeded;
        // 目标端收到 0x2B(enter/cancel) 或 0x2C 提交后，同步点亮/熄灭对端光标旁 10 类 Direct2D 拖拽文件浮标
        std::function<void(bool /*active*/, ClipboardSync::DragFileIconKind, int /*itemCount*/)> onRemoteDragVisualChanged;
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

        // 独立跨设备拖拽授权槽（线程安全叶子锁，绝不污染系统剪贴板或已有 Ctrl+V RemoteFileIndex）
        void AuthorizeDragToken(
            std::string const& token,
            std::string const& dragId,
            std::vector<std::filesystem::path> const& paths);
        void RevokeDragToken(std::string const& dragId = {});
        void ClearRemoteDragSession();

        // 对称主控端接收对端反向拖拽 Path C 落点投放（托盘线程调用）：解析落点目录并启动 0x25 FilePullRequest
        void TriggerReverseDragDropReceive(
            ClipboardSync::DragSessionSyncPayload const& drag,
            int dropX,
            int dropY);

        // 在托盘线程调用（响应 TrayHost 的 WM_CLIPBOARDUPDATE / WM_HOTKEY / 定时器）
        void HandleClipboardUpdate();
        bool HandleHotkey(int hotkeyId);
        void Tick();

        // 在托盘线程调用（响应 PeerLink Control 通道 0x20 / 0x24 / 0x25 / 0x2A / 0x2B / 0x2C）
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
        void DismissTransferCapsule();

        UiSnapshot GetUiSnapshot() const;

    private:
        struct Impl;
        std::unique_ptr<Impl> m_impl;
    };
} // namespace ClipboardAndFileSync
