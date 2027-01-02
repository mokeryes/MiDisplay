#pragma once
#include "../core-rs/include/midisplay_core.h"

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

#include "RustClipboardFileBridge.h"

#include <algorithm>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace ClipboardAndFileSync
{
#ifndef MIDISPLAY_TRANSFER_ENGINE_TYPES_DEFINED
#define MIDISPLAY_TRANSFER_ENGINE_TYPES_DEFINED
    enum class TransferEngineBackend : uint8_t
    {
        Legacy = 0,
        RustCoreV3 = 1,
    };

    enum class NegotiatedTransferProtocol : uint8_t
    {
        Unknown = 0,
        V2Legacy = 2,
        V3RustBlake3Lz4 = 3,
    };
#endif

    inline constexpr int kPasteHotkeyId = 0x51C0;
    inline constexpr uint64_t kDragFileTokenTtlMs = 30000ULL;
    inline constexpr uint64_t kFallbackDefaultBannerHoldMs = 6000ULL;

    enum class DropTargetKind : int
    {
        Desktop = 0,
        Explorer = 1,
        FallbackDefault = 2,
    };

    // Only consume the drag that owns this cancel/drop. Older peers can omit the session ID.
    inline std::optional<ClipboardSync::DragSessionSyncPayload> TakeMatchingInboundDrag(
        std::optional<ClipboardSync::DragSessionSyncPayload>& pending,
        std::string_view dragId,
        uint32_t kvmSessionId)
    {
        if (!pending || dragId.empty() || pending->dragId != dragId
            || (kvmSessionId != 0 && pending->kvmSessionId != 0 && pending->kvmSessionId != kvmSessionId))
        {
            return std::nullopt;
        }
        return std::exchange(pending, std::nullopt);
    }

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

    // =========================================================================
    // 16 槽多 Token TTL 表（默认 10 分钟）：
    // - 剪贴板复制纯文本/图片只清空「待粘贴剪贴板索引提示」，绝不销毁近期文件拉取 Token 或拖拽 Token
    // - 每个发送会话启动时即快照一份源路径列表，支持大文件传输中随时并发新拉取
    // =========================================================================
    enum class FileTokenKind : uint8_t
    {
        Clipboard = 0,
        Drag = 1,
    };

    struct FileTokenRecord
    {
        std::string token;
        FileTokenKind kind{ FileTokenKind::Clipboard };
        std::string dragId;
        std::vector<std::filesystem::path> paths;
        uint64_t createdAtMs{ 0 };
        uint64_t expiresAtMs{ 0 };
    };

    class FileTokenTable
    {
    public:
        static constexpr size_t kMaxSlots = ClipboardSync::kMaxFileTokenSlots;
        static constexpr uint64_t kDefaultTtlMs = ClipboardSync::kFileTokenTtlMs;

        void Authorize(
            std::string token,
            std::vector<std::filesystem::path> paths,
            uint64_t nowMs,
            FileTokenKind kind = FileTokenKind::Clipboard,
            std::string dragId = {},
            uint64_t ttlMs = kDefaultTtlMs)
        {
            PruneExpired(nowMs);
            if (token.empty() || paths.empty()) return;

            for (auto it = m_entries.begin(); it != m_entries.end(); ++it)
            {
                if (it->token == token)
                {
                    m_entries.erase(it);
                    break;
                }
            }

            while (m_entries.size() >= kMaxSlots)
            {
                m_entries.pop_front();
            }

            FileTokenRecord rec{};
            rec.token = std::move(token);
            rec.kind = kind;
            rec.dragId = std::move(dragId);
            rec.paths = std::move(paths);
            rec.createdAtMs = nowMs;
            rec.expiresAtMs = (ttlMs > 0) ? (nowMs + ttlMs) : 0;
            m_entries.push_back(std::move(rec));
        }

        std::optional<std::vector<std::filesystem::path>> Validate(std::string_view token, uint64_t nowMs) const
        {
            if (token.empty()) return std::nullopt;
            for (auto it = m_entries.rbegin(); it != m_entries.rend(); ++it)
            {
                if (it->expiresAtMs > 0 && nowMs > it->expiresAtMs) continue;
                if (token.size() != it->token.size()) continue;
                if (PeerProtocol::ConstantTimeEqual(
                        reinterpret_cast<uint8_t const*>(token.data()),
                        reinterpret_cast<uint8_t const*>(it->token.data()),
                        it->token.size()))
                {
                    return it->paths;
                }
            }
            return std::nullopt;
        }

        void RevokeDrag(std::string_view dragId = {})
        {
            m_entries.erase(
                std::remove_if(m_entries.begin(), m_entries.end(), [&](FileTokenRecord const& rec) {
                    if (rec.kind != FileTokenKind::Drag) return false;
                    return dragId.empty() || rec.dragId == dragId;
                }),
                m_entries.end());
        }

        void RevokeAll()
        {
            m_entries.clear();
        }

        void PruneExpired(uint64_t nowMs)
        {
            m_entries.erase(
                std::remove_if(m_entries.begin(), m_entries.end(), [&](FileTokenRecord const& rec) {
                    return rec.expiresAtMs > 0 && nowMs > rec.expiresAtMs;
                }),
                m_entries.end());
        }

        size_t Size(uint64_t nowMs) const noexcept
        {
            size_t count = 0;
            for (auto const& rec : m_entries)
            {
                if (rec.expiresAtMs == 0 || nowMs <= rec.expiresAtMs)
                {
                    ++count;
                }
            }
            return count;
        }

        size_t RawSize() const noexcept { return m_entries.size(); }

    private:
        std::deque<FileTokenRecord> m_entries;
    };

    // =========================================================================
    // 多槽并发传输追踪器 + UI 终态墓碑防复活表 (TTL 60s) + W1/W2 看门狗（纯 C++20）
    // - 最多 4 路活跃发送、4 路活跃接收；总未终结槽位上限 8（Paused 不占活跃并发额度）
    // - 单调非零 slotId、每 transferId 单调递增 sequence
    // - 终态写入墓碑表（60s），丢弃一切迟到的非终态更新，彻底闭合 W5 与僵尸卡片复活
    // - W1: Active 接收 20s 停滞超时（Paused 豁免）；W2: 8s Manifest 等待超时
    // =========================================================================
    class MultiTransferTracker
    {
    public:
        struct TickOutcome
        {
            bool changed{ false };
            std::vector<std::string> manifestTimeoutReceives;
            std::vector<std::string> stallTimeoutReceives;
            std::vector<std::string> ackTimeoutSends;
        };

        size_t ActiveSendCount() const noexcept
        {
            size_t n = 0;
            for (auto const& slot : m_slots)
            {
                auto const& s = slot.tracker.Snapshot();
                if (s.direction == ClipboardSync::TransferDirection::Sending
                    && s.phase == ClipboardSync::TransferPhase::Running)
                {
                    ++n;
                }
            }
            return n;
        }

        size_t ActiveReceiveCount() const noexcept
        {
            size_t n = 0;
            for (auto const& slot : m_slots)
            {
                auto const& s = slot.tracker.Snapshot();
                if (s.direction == ClipboardSync::TransferDirection::Receiving
                    && s.phase == ClipboardSync::TransferPhase::Running)
                {
                    ++n;
                }
            }
            return n;
        }

        size_t OngoingCount() const noexcept
        {
            size_t n = 0;
            for (auto const& slot : m_slots)
            {
                if (ClipboardSync::IsOngoing(slot.tracker.Snapshot().phase))
                {
                    ++n;
                }
            }
            return n;
        }

        bool CanStartSend() const noexcept
        {
            return ActiveSendCount() < ClipboardSync::kMaxActiveSends
                && OngoingCount() < ClipboardSync::kMaxTotalOngoingTransfers;
        }

        bool CanStartReceive() const noexcept
        {
            return ActiveReceiveCount() < ClipboardSync::kMaxActiveReceives
                && OngoingCount() < ClipboardSync::kMaxTotalOngoingTransfers;
        }

        bool IsTombstoned(std::string const& transferId, uint64_t nowMs) const noexcept
        {
            auto it = m_tombstones.find(transferId);
            if (it == m_tombstones.end()) return false;
            return nowMs <= it->second || (nowMs - it->second) <= ClipboardSync::kTombstoneTtlMs;
        }

        bool IsOngoing(std::string_view transferId) const noexcept
        {
            auto const* slot = FindSlotConst(transferId);
            return slot != nullptr && ClipboardSync::IsOngoing(slot->tracker.Snapshot().phase);
        }

        // 启动新传输槽位；返回分配的单调非零 slotId（若超并发上限或已在墓碑表则返回 0）
        uint32_t Begin(
            std::string transferId,
            ClipboardSync::TransferDirection direction,
            std::string headline,
            ClipboardSync::PasteTargetKind targetKind,
            std::string destDirUtf8,
            uint64_t nowMs,
            int initialTotalFiles,
            uint64_t initialTotalBytes,
            bool manifestFinal,
            bool isDragDrop = false)
        {
            PruneTombstones(nowMs);
            if (transferId.empty() || IsTombstoned(transferId, nowMs) || FindSlotConst(transferId) != nullptr)
            {
                return 0;
            }
            if (direction == ClipboardSync::TransferDirection::Sending && !CanStartSend())
            {
                return 0;
            }
            if (direction == ClipboardSync::TransferDirection::Receiving && !CanStartReceive())
            {
                return 0;
            }

            uint32_t slotId = m_nextSlotId++;
            if (slotId == 0) slotId = m_nextSlotId++;

            SlotRecord rec{};
            rec.slotId = slotId;
            rec.createdAtMs = nowMs;
            rec.lastDataAtMs = nowMs;
            rec.manifestReceived = (direction == ClipboardSync::TransferDirection::Sending);
            rec.state = md_transfer_step(0, rec.manifestReceived ? 1 : 6);
            rec.tracker.Begin(
                std::move(transferId),
                direction,
                std::move(headline),
                targetKind,
                std::move(destDirUtf8),
                nowMs,
                initialTotalFiles,
                initialTotalBytes,
                manifestFinal,
                slotId,
                isDragDrop);
            m_slots.push_back(std::move(rec));
            return slotId;
        }

        bool MarkManifestReceived(
            std::string const& transferId,
            uint64_t nowMs,
            uint64_t bytesDone,
            uint64_t totalBytes,
            int filesDone,
            int totalFiles,
            bool manifestFinal)
        {
            if (IsTombstoned(transferId, nowMs)) return false;
            auto* slot = FindSlot(transferId);
            if (!slot || !ClipboardSync::IsOngoing(slot->tracker.Snapshot().phase)) return false;
            if (!slot->Step(9)) return false;
            slot->manifestReceived = true;
            slot->lastDataAtMs = nowMs;
            slot->tracker.Update(nowMs, bytesDone, totalBytes, filesDone, totalFiles, manifestFinal);
            return true;
        }

        bool Update(
            std::string const& transferId,
            uint64_t nowMs,
            uint64_t bytesDone,
            uint64_t totalBytes,
            int filesDone,
            int totalFiles,
            bool manifestFinal)
        {
            if (IsTombstoned(transferId, nowMs)) return false;
            auto* slot = FindSlot(transferId);
            if (!slot || !ClipboardSync::IsOngoing(slot->tracker.Snapshot().phase)) return false;
            slot->lastDataAtMs = nowMs;
            slot->tracker.Update(nowMs, bytesDone, totalBytes, filesDone, totalFiles, manifestFinal);
            return true;
        }

        // 记录接收端或发送端有数据活动（例如写入分片但尚未到 200ms UI 节流周期），刷新 W1 看门狗时间戳
        void TouchDataActivity(std::string const& transferId, uint64_t nowMs)
        {
            if (IsTombstoned(transferId, nowMs)) return;
            auto* slot = FindSlot(transferId);
            if (slot && ClipboardSync::IsOngoing(slot->tracker.Snapshot().phase))
            {
                slot->lastDataAtMs = nowMs;
            }
        }

        bool MarkSendStreamEndSent(std::string const& transferId, uint64_t nowMs, uint64_t bytesSent, int filesSent)
        {
            if (IsTombstoned(transferId, nowMs)) return false;
            auto* slot = FindSlot(transferId);
            if (!slot || !ClipboardSync::IsOngoing(slot->tracker.Snapshot().phase)) return false;
            if (slot->state == 7 || slot->state == 9) return slot->ackBytes == bytesSent;
            if (!slot->Step(7)) return false;
            slot->ackBytes = bytesSent;
            slot->streamEndSentAtMs = nowMs;
            slot->lastDataAtMs = nowMs;
            slot->tracker.Update(nowMs, bytesSent, bytesSent, filesSent, filesSent, true);
            return true;
        }

        bool Pause(std::string const& transferId, uint64_t nowMs)
        {
            if (IsTombstoned(transferId, nowMs)) return false;
            auto* slot = FindSlot(transferId);
            if (!slot) return false;
            return slot->Step(5) && slot->tracker.MarkPaused(nowMs);
        }

        bool Resume(std::string const& transferId, uint64_t nowMs)
        {
            if (IsTombstoned(transferId, nowMs)) return false;
            auto* slot = FindSlot(transferId);
            if (!slot) return false;
            if (!slot->Step(8) || !slot->tracker.MarkResumed(nowMs)) return false;
            if (slot->state == 7) slot->streamEndSentAtMs = nowMs;
            // 恢复后重置停滞计时器，防止因暂停期间耗时触发 W1 误超时
            slot->lastDataAtMs = nowMs;
            // 若 Manifest 尚未到达，同步刷新 createdAtMs，防止暂停超过 8s 后恢复瞬间误判 W2 Manifest 超时
            if (!slot->manifestReceived)
            {
                slot->createdAtMs = nowMs;
            }
            return true;
        }

        bool AcceptsAck(std::string const& id, uint64_t done, uint64_t total)
        {
            auto* slot = FindSlot(id);
            return slot && slot->tracker.Snapshot().direction == ClipboardSync::TransferDirection::Sending
                && done == total && total == slot->ackBytes && md_transfer_step(slot->state, 10) == 2;
        }

        bool MarkCompleted(
            std::string const& transferId,
            uint64_t nowMs,
            std::string firstFinalizedPathUtf8 = {},
            bool fallbackDefaultNotice = false,
            bool* outUnder250ms = nullptr)
        {
            if (IsTombstoned(transferId, nowMs)) return false;
            auto* slot = FindSlot(transferId);
            if (!slot || !ClipboardSync::IsOngoing(slot->tracker.Snapshot().phase)) return false;
            if (!slot->Step(slot->tracker.Snapshot().direction == ClipboardSync::TransferDirection::Sending ? 10 : 2)) return false;
            slot->streamEndSentAtMs = 0;
            bool under250 = slot->tracker.MarkCompleted(nowMs, std::move(firstFinalizedPathUtf8), fallbackDefaultNotice);
            if (outUnder250ms) *outUnder250ms = under250;
            m_tombstones[transferId] = nowMs;
            return true;
        }

        bool MarkFailed(std::string const& transferId, uint64_t nowMs, std::string errorMessage)
        {
            if (IsTombstoned(transferId, nowMs)) return false;
            auto* slot = FindSlot(transferId);
            if (!slot || !ClipboardSync::IsOngoing(slot->tracker.Snapshot().phase)) return false;
            slot->streamEndSentAtMs = 0;
            if (!slot->Step(3)) return false;
            slot->tracker.MarkFailed(nowMs, std::move(errorMessage));
            m_tombstones[transferId] = nowMs;
            return true;
        }

        bool MarkCancelled(std::string const& transferId, uint64_t nowMs)
        {
            if (IsTombstoned(transferId, nowMs)) return false;
            auto it = std::find_if(m_slots.begin(), m_slots.end(), [&](SlotRecord const& r) {
                return r.tracker.Snapshot().transferId == transferId;
            });
            if (it == m_slots.end()) return false;
            if (!ClipboardSync::IsOngoing(it->tracker.Snapshot().phase)) return false;
            if (!it->Step(4)) return false;
            it->tracker.MarkCancelled(nowMs);
            m_tombstones[transferId] = nowMs;
            m_slots.erase(it);
            return true;
        }

        // 通道断开（W1）：立即中止所有 Running 与 Paused 的收发槽位并标为 Failed
        std::vector<std::string> FailAllOngoing(uint64_t nowMs, std::string const& errorMessage)
        {
            std::vector<std::string> affected;
            for (auto& slot : m_slots)
            {
                if (ClipboardSync::IsOngoing(slot.tracker.Snapshot().phase))
                {
                    std::string tid = slot.tracker.Snapshot().transferId;
                    slot.streamEndSentAtMs = 0;
                    slot.Step(3);
                    slot.tracker.MarkFailed(nowMs, errorMessage);
                    m_tombstones[tid] = nowMs;
                    affected.push_back(std::move(tid));
                }
            }
            return affected;
        }

        bool DismissBySlot(uint32_t slotId)
        {
            auto it = std::find_if(m_slots.begin(), m_slots.end(), [&](SlotRecord const& r) {
                return r.slotId == slotId;
            });
            if (it == m_slots.end()) return false;
            if (!ClipboardSync::IsTerminal(it->tracker.Snapshot().phase)) return false;
            m_slots.erase(it);
            return true;
        }

        bool DismissAnyTerminal()
        {
            auto before = m_slots.size();
            m_slots.erase(
                std::remove_if(m_slots.begin(), m_slots.end(), [](SlotRecord const& r) {
                    return ClipboardSync::IsTerminal(r.tracker.Snapshot().phase);
                }),
                m_slots.end());
            return m_slots.size() != before;
        }

        void ClearAll()
        {
            m_slots.clear();
            m_tombstones.clear();
        }

        TickOutcome Tick(uint64_t nowMs)
        {
            TickOutcome out{};
            PruneTombstones(nowMs);

            for (auto it = m_slots.begin(); it != m_slots.end();)
            {
                auto const snap = it->tracker.Snapshot();
                if (snap.phase == ClipboardSync::TransferPhase::Running)
                {
                    it->tracker.TickCapsuleVisibility(nowMs);
                    if (snap.direction == ClipboardSync::TransferDirection::Receiving)
                    {
                        // W2: 0x25 发出后 8s 内未收到 0x26 Manifest -> 超时失败
                        if (!it->manifestReceived
                            && nowMs >= it->createdAtMs
                            && (nowMs - it->createdAtMs) >= ClipboardSync::kManifestWaitTimeoutMs)
                        {
                            it->Step(3);
                            it->tracker.MarkFailed(nowMs, "等待对端响应超时");
                            m_tombstones[snap.transferId] = nowMs;
                            out.manifestTimeoutReceives.push_back(snap.transferId);
                            out.changed = true;
                            ++it;
                            continue;
                        }
                        // W1: Active 接收态 20s 无任何数据帧到达 -> 停滞超时失败（Paused 态豁免）
                        if (it->manifestReceived
                            && nowMs >= it->lastDataAtMs
                            && (nowMs - it->lastDataAtMs) >= ClipboardSync::kReceiveStallTimeoutMs)
                        {
                            it->Step(3);
                            it->tracker.MarkFailed(nowMs, "传输响应超时");
                            m_tombstones[snap.transferId] = nowMs;
                            out.stallTimeoutReceives.push_back(snap.transferId);
                            out.changed = true;
                            ++it;
                            continue;
                        }
                    }
                    else if (snap.direction == ClipboardSync::TransferDirection::Sending)
                    {
                        // 发送端 15s complete_ack 兜底超时
                        if (it->state == 7
                            && nowMs >= it->streamEndSentAtMs
                            && (nowMs - it->streamEndSentAtMs) >= ClipboardSync::kSenderCompleteAckTimeoutMs)
                        {
                            it->streamEndSentAtMs = 0;
                            it->Step(3);
                            it->tracker.MarkFailed(nowMs, "等待接收端确认超时");
                            m_tombstones[snap.transferId] = nowMs;
                            out.ackTimeoutSends.push_back(snap.transferId);
                            out.changed = true;
                            ++it;
                            continue;
                        }
                    }
                    ++it;
                }
                else if (snap.phase == ClipboardSync::TransferPhase::Paused)
                {
                    // W1/W2: 暂停态完全豁免 20s 停滞与 8s Manifest 超时，胶囊保持常驻
                    it->tracker.TickCapsuleVisibility(nowMs);
                    ++it;
                }
                else if (snap.phase == ClipboardSync::TransferPhase::Completed)
                {
                    uint64_t holdMs = snap.fallbackDefaultNotice
                        ? kFallbackDefaultBannerHoldMs
                        : snap.CompleteBannerHoldMs();
                    if (snap.completedAtMs > 0 && nowMs >= snap.completedAtMs
                        && (nowMs - snap.completedAtMs) >= holdMs)
                    {
                        it = m_slots.erase(it);
                        out.changed = true;
                    }
                    else
                    {
                        ++it;
                    }
                }
                else if (snap.phase == ClipboardSync::TransferPhase::Failed)
                {
                    if (snap.completedAtMs > 0 && nowMs >= snap.completedAtMs
                        && (nowMs - snap.completedAtMs) >= ClipboardSync::kFailedBannerHoldMs)
                    {
                        it = m_slots.erase(it);
                        out.changed = true;
                    }
                    else
                    {
                        ++it;
                    }
                }
                else
                {
                    it = m_slots.erase(it);
                    out.changed = true;
                }
            }
            return out;
        }

        std::optional<std::string> FindTransferIdBySlot(uint32_t slotId) const
        {
            if (slotId == 0) return std::nullopt;
            for (auto const& slot : m_slots)
            {
                if (slot.slotId == slotId)
                {
                    return slot.tracker.Snapshot().transferId;
                }
            }
            return std::nullopt;
        }

        std::optional<ClipboardSync::TransferSnapshot> FindSnapshot(std::string_view transferId) const
        {
            auto const* slot = FindSlotConst(transferId);
            if (!slot) return std::nullopt;
            return slot->tracker.Snapshot();
        }

        std::vector<ClipboardSync::TransferSnapshot> GetSnapshots() const
        {
            std::vector<ClipboardSync::TransferSnapshot> out;
            out.reserve(m_slots.size());
            for (auto const& slot : m_slots)
            {
                auto const& snap = slot.tracker.Snapshot();
                if (snap.phase != ClipboardSync::TransferPhase::Idle
                    && snap.phase != ClipboardSync::TransferPhase::Cancelled)
                {
                    out.push_back(snap);
                }
            }
            return out;
        }

        // 向后兼容单胶囊视图：优先返回最近 Running -> 最近 Paused -> 最近 Failed -> 最近 Completed
        ClipboardSync::TransferSnapshot PrimarySnapshot() const
        {
            auto pickLatest = [&](ClipboardSync::TransferPhase want) -> std::optional<ClipboardSync::TransferSnapshot> {
                for (auto it = m_slots.rbegin(); it != m_slots.rend(); ++it)
                {
                    if (it->tracker.Snapshot().phase == want)
                    {
                        return it->tracker.Snapshot();
                    }
                }
                return std::nullopt;
            };
            if (auto s = pickLatest(ClipboardSync::TransferPhase::Running)) return *s;
            if (auto s = pickLatest(ClipboardSync::TransferPhase::Paused)) return *s;
            if (auto s = pickLatest(ClipboardSync::TransferPhase::Failed)) return *s;
            if (auto s = pickLatest(ClipboardSync::TransferPhase::Completed)) return *s;
            return {};
        }

        bool HasVisibleOrOngoing() const noexcept
        {
            return !m_slots.empty();
        }

    private:
        struct SlotRecord
        {
            uint32_t slotId{ 0 };
            uint64_t createdAtMs{ 0 };
            uint64_t lastDataAtMs{ 0 };
            bool manifestReceived{ false };
            uint64_t streamEndSentAtMs{ 0 };
            // Serialized by trackerMutex. The UI phase only projects this lifecycle.
            uint8_t state{ 0 };
            uint64_t ackBytes{ 0 };
            bool Step(uint8_t event) noexcept
            {
                auto const next = md_transfer_step(state, event);
                if (!next) return false;
                state = next;
                return true;
            }
            ClipboardSync::TransferProgressTracker tracker;
        };

        SlotRecord* FindSlot(std::string_view transferId) noexcept
        {
            for (auto& slot : m_slots)
            {
                if (slot.tracker.Snapshot().transferId == transferId)
                {
                    return &slot;
                }
            }
            return nullptr;
        }

        SlotRecord const* FindSlotConst(std::string_view transferId) const noexcept
        {
            for (auto const& slot : m_slots)
            {
                if (slot.tracker.Snapshot().transferId == transferId)
                {
                    return &slot;
                }
            }
            return nullptr;
        }

        void PruneTombstones(uint64_t nowMs)
        {
            for (auto it = m_tombstones.begin(); it != m_tombstones.end();)
            {
                if (nowMs > it->second && (nowMs - it->second) > ClipboardSync::kTombstoneTtlMs)
                {
                    it = m_tombstones.erase(it);
                }
                else
                {
                    ++it;
                }
            }
        }

        uint32_t m_nextSlotId{ 1 };
        std::vector<SlotRecord> m_slots;
        std::unordered_map<std::string, uint64_t> m_tombstones;
    };

    inline constexpr size_t kMaxClipboardHistoryEntries = 10u;
    inline constexpr size_t kMaxClipboardHistoryPayloadBytes = 2u * 1024u * 1024u;

    struct ClipboardHistorySummary
    {
        uint32_t id{ 0u };
        bool isImage{ false };
        std::string textPreview;
        std::string peerName;
        uint64_t receivedEpochSec{ 0u };
        std::string kind;
        std::string thumbnail; // base64 JPEG, <= 4096 bytes
        bool local{ false };
        bool armed{ false };
        bool previewOnly{ false };
    };

    // 将换行符规范化为空格，并在完整 UTF-8 码点边界上安全截断（同时满足 <= maxCodepoints 与 <= maxBytes）
    inline std::string BuildClipboardHistoryTextPreview(
        std::string_view utf8Text,
        size_t maxCodepoints = 96u,
        size_t maxBytes = 96u)
    {
        std::string out;
        out.reserve((std::min)(utf8Text.size(), maxBytes));
        size_t codepoints = 0u;
        size_t i = 0u;
        size_t const n = utf8Text.size();

        while (i < n && codepoints < maxCodepoints && out.size() < maxBytes)
        {
            unsigned char const c = static_cast<unsigned char>(utf8Text[i]);
            if (c < 0x80u)
            {
                if (c == '\r')
                {
                    if (n - i >= 2u && utf8Text[i + 1u] == '\n')
                    {
                        i += 2u;
                    }
                    else
                    {
                        i += 1u;
                    }
                    out.push_back(' ');
                }
                else if (c == '\n')
                {
                    i += 1u;
                    out.push_back(' ');
                }
                else
                {
                    i += 1u;
                    out.push_back(static_cast<char>(c));
                }
                ++codepoints;
                continue;
            }

            size_t seqLen = 0u;
            bool valid = false;
            if ((c & 0xE0u) == 0xC0u)
            {
                seqLen = 2u;
                if (c >= 0xC2u && n - i >= 2u)
                {
                    unsigned char const b1 = static_cast<unsigned char>(utf8Text[i + 1u]);
                    valid = (b1 & 0xC0u) == 0x80u;
                }
            }
            else if ((c & 0xF0u) == 0xE0u)
            {
                seqLen = 3u;
                if (n - i >= 3u)
                {
                    unsigned char const b1 = static_cast<unsigned char>(utf8Text[i + 1u]);
                    unsigned char const b2 = static_cast<unsigned char>(utf8Text[i + 2u]);
                    valid = (b1 & 0xC0u) == 0x80u
                        && (b2 & 0xC0u) == 0x80u
                        && !(c == 0xE0u && b1 < 0xA0u)
                        && !(c == 0xEDu && b1 >= 0xA0u);
                }
            }
            else if ((c & 0xF8u) == 0xF0u)
            {
                seqLen = 4u;
                if (c <= 0xF4u && n - i >= 4u)
                {
                    unsigned char const b1 = static_cast<unsigned char>(utf8Text[i + 1u]);
                    unsigned char const b2 = static_cast<unsigned char>(utf8Text[i + 2u]);
                    unsigned char const b3 = static_cast<unsigned char>(utf8Text[i + 3u]);
                    valid = (b1 & 0xC0u) == 0x80u
                        && (b2 & 0xC0u) == 0x80u
                        && (b3 & 0xC0u) == 0x80u
                        && !(c == 0xF0u && b1 < 0x90u)
                        && !(c == 0xF4u && b1 >= 0x90u);
                }
            }

            if (!valid)
            {
                ++i;
                continue;
            }
            if (out.size() + seqLen > maxBytes)
            {
                break;
            }
            out.append(utf8Text.data() + i, seqLen);
            i += seqLen;
            ++codepoints;
        }
        return out;
    }

    inline std::string HistoryFileKind(std::vector<ClipboardSync::FileIndexItem> const& items, int count)
    {
        if (count > 1 || items.size() > 1) return "bundle";
        switch (ClipboardSync::ResolveDragFileIconKind(items))
        {
        case ClipboardSync::DragFileIconKind::Folder: return "folder";
        case ClipboardSync::DragFileIconKind::Image: return "image";
        case ClipboardSync::DragFileIconKind::Video: return "video";
        default: return "file";
        }
    }

#ifdef _WIN32
    // Only call for a locally available file. Completion runs on a worker thread.
    void RequestFileThumbnail(std::wstring path, std::function<void(std::string)> completion);
#endif

    // Both directions share one owner-scoped ring. File indexes retain display
    // metadata only, never a usable file path, capability token or payload.
    class ClipboardHistoryStore
    {
    public:
        struct HistoryPayload
        {
            bool isImage{ false };
            std::string utf8Text;
            std::vector<uint8_t> pngBytes;
        };

        uint64_t Generation() const
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            return m_generation;
        }

        // A newer copy may invalidate a blob while it is finishing on
        // the send thread. Never let a late completion disarm the new item.
        void CancelPendingSend()
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            ++m_generation;
        }

        uint32_t RecordText(
            std::string const& utf8Text,
            std::string const& peerHostId,
            std::string const& peerName,
            uint64_t epochSec,
            bool local = false,
            std::optional<uint64_t> generation = {})
        {
            if (utf8Text.empty() || utf8Text.size() > kMaxClipboardHistoryPayloadBytes) return 0u;
            Entry entry{};
            entry.kind = "text";
            entry.textPreview = BuildClipboardHistoryTextPreview(utf8Text);
            entry.utf8Text = utf8Text;
            return Append(std::move(entry), peerHostId, peerName, epochSec, local, generation);
        }

        uint32_t RecordImagePng(
            std::vector<uint8_t> pngBytes,
            std::string const& peerHostId,
            std::string const& peerName,
            uint64_t epochSec,
            bool local = false,
            std::optional<uint64_t> generation = {})
        {
            if (pngBytes.empty() || pngBytes.size() > kMaxClipboardHistoryPayloadBytes) return 0u;
            Entry entry{};
            entry.kind = "image";
            entry.isImage = true;
            entry.textPreview = "图片";
            entry.pngBytes = std::move(pngBytes);
            return Append(std::move(entry), peerHostId, peerName, epochSec, local, generation);
        }

        // This path is only for a successfully shared item above the payload
        // limit. Keep at most the display summary, never a copyable body.
        uint32_t RecordLargePreview(std::string_view mime, std::string_view bytes,
                                    std::string const& peerHostId, uint64_t epochSec,
                                    bool local = false, std::optional<uint64_t> generation = {})
        {
            if (bytes.size() <= kMaxClipboardHistoryPayloadBytes
                || (mime != "text/plain" && mime != "image/png")) return 0u;
            Entry entry{};
            entry.previewOnly = true;
            entry.isImage = mime == "image/png";
            entry.kind = entry.isImage ? "image" : "text";
            entry.textPreview = entry.isImage ? "图片" : BuildClipboardHistoryTextPreview(bytes.substr(0, 512));
            return Append(std::move(entry), peerHostId, {}, epochSec, local, generation);
        }

        uint32_t RecordFiles(ClipboardSync::RemoteFileIndexPayload const& index, bool local, uint64_t epochSec)
        {
            if (index.cleared || index.itemCount <= 0) return 0u;
            Entry entry{};
            entry.kind = index.itemCount == 1 && index.hasDirectories
                ? "folder" : HistoryFileKind(index.items, index.itemCount);
            if (!index.items.empty())
            {
                std::string_view name = index.items.front().name;
                const auto slash = name.find_last_of("/\\");
                if (slash != std::string_view::npos) name.remove_prefix(slash + 1);
                entry.textPreview = BuildClipboardHistoryTextPreview(name);
            }
            if (entry.textPreview.empty())
                entry.textPreview = std::to_string(index.itemCount) + " 项文件";
            else if (index.itemCount > 1)
                entry.textPreview += " 等 " + std::to_string(index.itemCount) + " 项";
            entry.fileClock = index.clock;
            entry.armed = !local;
            return Append(std::move(entry), index.originHostId, {}, epochSec, local, {});
        }

        // Bind at paste time. A later copy (even the same basename) must
        // neither receive this thumbnail nor invalidate the original row.
        struct FilePreview
        {
            uint32_t id{};
            uint64_t control{};
            uint64_t bulk{};

            bool Matches(uint64_t currentControl, uint64_t currentBulk) const
            {
                return id && control && bulk && control == currentControl && bulk == currentBulk;
            }
        };

        FilePreview BindFilePreview(ClipboardSync::RemoteFileIndexPayload const& index,
                                    uint64_t control, uint64_t bulk) const
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_entries.empty() || !index.clock || index.originHostId.empty()
                || index.originHostId != m_currentOwnerHostId || index.itemCount != 1
                || index.hasDirectories || index.cleared || index.token.empty()) return {};
            auto const& row = m_entries.front();
            if (!row.armed || row.fileClock != index.clock || !row.thumbnail.empty()
                || (row.kind != "image" && row.kind != "video")) return {};
            return { row.id, control, bulk };
        }

        bool SetThumbnail(uint32_t id, std::string data)
        {
            if (!id || data.empty() || data.size() > 4096) return false;
            std::lock_guard<std::mutex> lock(m_mutex);
            for (auto& entry : m_entries)
            {
                if (entry.id == id && (entry.kind == "image" || entry.kind == "video"))
                {
                    entry.thumbnail = std::move(data);
                    return true;
                }
            }
            return false;
        }

        void Disarm()
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!m_entries.empty()) m_entries.front().armed = false;
        }

        void SyncOwner(std::string const& peerHostId, bool syncEnabled)
        {
            (void)SyncOwnerInternal(peerHostId, syncEnabled);
        }

        void Clear()
        {
            (void)ClearInternal();
        }

        std::vector<ClipboardHistorySummary> Summaries() const
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            std::vector<ClipboardHistorySummary> out;
            out.reserve(m_entries.size());
            for (auto const& entry : m_entries)
            {
                out.push_back(static_cast<ClipboardHistorySummary const&>(entry));
            }
            return out;
        }

        std::optional<HistoryPayload> FindPayload(uint32_t id) const
        {
            if (id == 0u) return std::nullopt;
            std::lock_guard<std::mutex> lock(m_mutex);
            for (auto const& entry : m_entries)
            {
                if (entry.id == id && !entry.previewOnly && (entry.isImage || entry.kind == "text"))
                {
                    return HistoryPayload{ entry.isImage, entry.utf8Text, entry.pngBytes };
                }
            }
            return std::nullopt;
        }

    private:
        friend class Manager;

        struct Entry : ClipboardHistorySummary
        {
            uint64_t fileClock{};
            std::string utf8Text;
            std::vector<uint8_t> pngBytes;
        };

        uint32_t Append(Entry entry, std::string const& peerHostId, std::string const& peerName,
                        uint64_t epochSec, bool local, std::optional<uint64_t> generation)
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!m_enabled || (generation && *generation != m_generation)) return 0u;
            // A local copy belongs to the current peer session. Its own origin
            // must never replace that owner or erase the peer's previous copy.
            if (local && m_currentOwnerHostId.empty()) return 0u;
            if (!local && peerHostId != m_currentOwnerHostId)
            {
                ++m_generation;
                m_entries.clear();
                m_currentOwnerHostId = peerHostId;
            }
            entry.id = AllocateIdLocked();
            entry.local = local;
            entry.peerName = peerName;
            entry.receivedEpochSec = epochSec;
            if (!m_entries.empty()) m_entries.front().armed = false;
            m_entries.push_front(std::move(entry));
            if (m_entries.size() > kMaxClipboardHistoryEntries) m_entries.pop_back();
            return m_entries.front().id;
        }

        uint32_t AllocateIdLocked() noexcept
        {
            uint32_t id = m_nextId++;
            if (id == 0u)
            {
                id = m_nextId++;
            }
            return id;
        }

        bool SyncOwnerInternal(std::string const& peerHostId, bool syncEnabled)
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_enabled = syncEnabled;
            if (!syncEnabled || peerHostId != m_currentOwnerHostId)
            {
                ++m_generation;
                bool const hadEntries = !m_entries.empty();
                m_entries.clear();
                m_currentOwnerHostId = peerHostId;
                return hadEntries;
            }
            return false;
        }

        bool ClearInternal()
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            ++m_generation;
            bool const hadEntries = !m_entries.empty();
            m_entries.clear();
            return hadEntries;
        }

        mutable std::mutex m_mutex;
        std::string m_currentOwnerHostId;
        uint64_t m_generation{ 1 };
        bool m_enabled{ true };
        uint32_t m_nextId{ 1u };
        std::deque<Entry> m_entries;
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
        std::function<void()> onHistoryChanged;
        std::function<void(bool /*active*/)> onTransferTimerNeeded;
        // 目标端收到 0x2B(enter/cancel) 或 0x2C 提交后，同步点亮/熄灭对端光标旁 10 类 Direct2D 拖拽文件浮标
        std::function<void(bool /*active*/, ClipboardSync::DragFileIconKind, int /*itemCount*/)> onRemoteDragVisualChanged;

        // 可选 Priority + DRR Bulk 调度器钩子（Wave 2 可直接接入 PeerLink，未配置时自动降级兼容 sendBulkMessage）
        std::function<bool(PeerProtocol::PeerMessageType, uint8_t const*, size_t, uint16_t /*streamId*/, ClipboardSync::BulkPriority)> sendBulkFrame;
        std::function<std::vector<ClipboardSync::BulkFrame>(uint16_t /*streamId*/, bool /*rejectFuture*/)> purgeBulkStream;
        std::function<void(uint16_t /*streamId*/)> unblockBulkStream;
        std::function<void(uint16_t /*streamId*/)> removeBulkStream;
        std::function<bool()> shouldUseSmallBulkChunks;
        std::function<bool(bool /*bulk*/, uint64_t /*generation*/)> isCurrentSession;
        std::function<void(uint64_t /*requestId*/)> requestClipboardClock;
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
        void SetPeerConnectionState(bool controlConnected, bool bulkConnected, std::string peerOs,
                                    uint64_t controlSessionGeneration, uint64_t bulkSessionGeneration);

        // Phase 2 Rust Core 灰度开关与协议协商（MIDISPLAY_TRANSFER_ENGINE=legacy 时自动走全量 C++ 旧路径）
        TransferEngineBackend GetTransferEngineBackend() const noexcept;
        NegotiatedTransferProtocol NegotiatePeerTransferProtocol(uint64_t peerCapabilityFlags) const noexcept;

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

        // 在 Control 读线程取快照。0 表示关闭，非零值只在这一次开启期间有效。
        uint64_t ClipboardEnabledEpoch() const noexcept;

        // 在托盘线程调用（响应 TrayHost 的 WM_CLIPBOARDUPDATE / WM_HOTKEY / 定时器）
        uint64_t ClockWatermark() const;
        void ObserveClock(uint64_t clock);
        void HandleClipboardClockHello(uint64_t clock, uint64_t reply);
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
            std::vector<uint8_t> const& payload,
            uint64_t bulkSessionGeneration);

        // 用户主动面板/胶囊交互指令（托盘线程调用）
        void TriggerPasteToDefaultFolder();
        void TriggerPasteToDirectory(std::wstring const& overrideDestDir);
        void DismissPendingRemoteIndex();
        void CancelActiveTransfer();
        void DismissTransferCapsule();

        // Wave 2 多槽并行传输与双向暂停/继续接口（线程安全/托盘线程调用）
        ClipboardSync::TransferSnapshot GetTransferSnapshot() const;
        std::vector<ClipboardSync::TransferSnapshot> GetTransferSnapshots() const;
        bool PauseTransfer(std::string const& transferId, std::string const& reason = "user_paused");
        bool ResumeTransfer(std::string const& transferId, std::string const& reason = "user_resumed");
        bool CancelTransfer(std::string const& transferId, std::string const& reason = "user_cancelled");
        bool PauseTransferBySlot(uint32_t slotId, std::string const& reason = "user_paused");
        bool ResumeTransferBySlot(uint32_t slotId, std::string const& reason = "user_resumed");
        bool CancelTransferBySlot(uint32_t slotId, std::string const& reason = "user_cancelled");
        void DismissTransferBySlot(uint32_t slotId);

        // 最近 10 条双向剪贴板历史接口（线程安全）
        std::vector<ClipboardHistorySummary> GetClipboardHistorySummaries() const;
        bool CopyClipboardHistoryEntry(uint32_t id);
        void ClearClipboardHistory();
        void SyncClipboardHistoryOwner(std::string const& peerHostId, bool syncEnabled);

        UiSnapshot GetUiSnapshot() const;

    private:
        struct Impl;
        std::unique_ptr<Impl> m_impl;
    };
} // namespace ClipboardAndFileSync
