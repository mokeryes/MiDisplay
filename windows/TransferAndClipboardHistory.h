#pragma once

// MiDisplay Engine-Owned Clipboard History (10 items), Completed Transfer Archive (20 items),
// and Bounded Thumbnail Metadata (<= 4 KiB base64 JPEG) — Spec §§1.3, 7.2.
//
// Pure C++20 with ZERO Win32 and ZERO `ui-gpui/` header dependencies so it compiles and
// unit-tests cleanly under both Windows MSVC (/std:c++20 /MD) and macOS clang++ (-std=c++20).
//
// Owning this state inside the Windows Service Engine ensures headless `--daemon` operation
// and closing/restarting `MiDisplayUI.exe` NEVER loses clipboard history, transfer archive,
// reveal paths, or thumbnail metadata.

#include <algorithm>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace MiDisplay::EngineHistory
{
    inline constexpr size_t kMaxClipboardHistory = 10u;
    inline constexpr size_t kMaxActiveTransfers = 8u;
    inline constexpr size_t kMaxFinishedTransfers = 20u;
    inline constexpr size_t kMaxThumbnailBytes = 4096u;
    inline constexpr size_t kMaxClipboardPayloadBytes = 2u * 1024u * 1024u;

    namespace Detail
    {
        inline std::string ToLowerAscii(std::string_view sv)
        {
            std::string out(sv);
            for (char& ch : out)
            {
                if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
            }
            return out;
        }

        inline std::string TrimAscii(std::string_view sv)
        {
            size_t b = 0u;
            size_t e = sv.size();
            while (b < e && (sv[b] == ' ' || sv[b] == '\t' || sv[b] == '\r' || sv[b] == '\n')) ++b;
            while (e > b && (sv[e - 1u] == ' ' || sv[e - 1u] == '\t' || sv[e - 1u] == '\r' || sv[e - 1u] == '\n')) --e;
            return std::string(sv.substr(b, e - b));
        }

        inline std::string BasenameUtf8(std::string_view raw)
        {
            auto const slash = raw.find_last_of("/\\");
            return std::string(slash == std::string_view::npos ? raw : raw.substr(slash + 1u));
        }

        // Normalize CR/LF into spaces and truncate strictly on valid UTF-8 code-point boundaries.
        inline std::string BuildTextPreviewUtf8(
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
                        i += (n - i >= 2u && utf8Text[i + 1u] == '\n') ? 2u : 1u;
                        out.push_back(' ');
                    }
                    else if (c == '\n')
                    {
                        ++i;
                        out.push_back(' ');
                    }
                    else
                    {
                        ++i;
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

        inline std::optional<uint32_t> ParsePositiveUint32(std::string_view digits) noexcept
        {
            if (digits.empty()) return std::nullopt;
            uint64_t val = 0u;
            for (char ch : digits)
            {
                if (ch < '0' || ch > '9') return std::nullopt;
                val = val * 10u + static_cast<uint64_t>(ch - '0');
                if (val > 0xFFFFFFFFu) return std::nullopt;
            }
            if (val == 0u) return std::nullopt;
            return static_cast<uint32_t>(val);
        }

        inline bool IsThumbnailEligibleKind(std::string_view kind) noexcept
        {
            return kind == "image" || kind == "video";
        }

        inline std::string InferFileKindFromName(std::string_view name, int totalFiles)
        {
            if (totalFiles > 1) return "bundle";
            std::string const base = BasenameUtf8(name);
            auto const dot = base.find_last_of('.');
            if (dot == std::string::npos || dot + 1u >= base.size()) return "file";
            std::string const ext = ToLowerAscii(std::string_view(base).substr(dot + 1u));
            if (ext == "png" || ext == "jpg" || ext == "jpeg" || ext == "webp"
                || ext == "gif" || ext == "bmp" || ext == "heic" || ext == "heif"
                || ext == "tiff" || ext == "tif" || ext == "avif" || ext == "ico")
            {
                return "image";
            }
            if (ext == "mp4" || ext == "mov" || ext == "mkv" || ext == "webm"
                || ext == "avi" || ext == "m4v" || ext == "wmv" || ext == "ts")
            {
                return "video";
            }
            return "file";
        }
    } // namespace Detail

    // Canonical stable ID formatters & parsers (Spec §3.1: `clip:<id>`, `xfer:<slot_id>`)
    inline std::string FormatClipboardEntryId(uint32_t id)
    {
        return "clip:" + std::to_string(id);
    }

    inline std::optional<uint32_t> ParseClipboardEntryId(std::string_view raw) noexcept
    {
        std::string const trimmed = Detail::TrimAscii(raw);
        std::string_view sv(trimmed);
        if (sv.size() > 5u && sv.compare(0, 5, "clip:") == 0)
        {
            sv.remove_prefix(5u);
        }
        return Detail::ParsePositiveUint32(sv);
    }

    inline std::string FormatTransferEntryId(uint32_t slotId)
    {
        return "xfer:" + std::to_string(slotId);
    }

    inline std::optional<uint32_t> ParseTransferSlotId(std::string_view raw) noexcept
    {
        std::string const trimmed = Detail::TrimAscii(raw);
        std::string_view sv(trimmed);
        if (sv.size() > 5u && sv.compare(0, 5, "xfer:") == 0)
        {
            sv.remove_prefix(5u);
        }
        return Detail::ParsePositiveUint32(sv);
    }

    enum class TransferPhaseKind : uint8_t
    {
        Preparing = 0,
        Active = 1,
        Completed = 2,
        Failed = 3,
        Cancelled = 4,
        Paused = 5,
    };

    inline constexpr bool IsOngoingTransferPhase(TransferPhaseKind phase) noexcept
    {
        return phase == TransferPhaseKind::Preparing
            || phase == TransferPhaseKind::Active
            || phase == TransferPhaseKind::Paused;
    }

    inline constexpr bool IsTerminalTransferPhase(TransferPhaseKind phase) noexcept
    {
        return phase == TransferPhaseKind::Completed
            || phase == TransferPhaseKind::Failed
            || phase == TransferPhaseKind::Cancelled;
    }

    inline std::string_view TransferPhaseName(TransferPhaseKind phase) noexcept
    {
        switch (phase)
        {
        case TransferPhaseKind::Preparing: return "preparing";
        case TransferPhaseKind::Active: return "active";
        case TransferPhaseKind::Completed: return "completed";
        case TransferPhaseKind::Failed: return "failed";
        case TransferPhaseKind::Cancelled: return "cancelled";
        case TransferPhaseKind::Paused: return "paused";
        }
        return "preparing";
    }

    struct ClipboardEntry
    {
        uint32_t id{ 0u };
        std::string canonicalId; // "clip:<id>"
        std::string kind{ "text" }; // "text" | "image" | "file" | "folder" | "video" | "bundle"
        bool isImage{ false };
        std::string textPreview;
        std::string peerName;
        bool local{ false };
        bool armed{ false };
        bool previewOnly{ false };
        uint64_t receivedEpochSec{ 0u };
        std::string thumbnail; // bounded base64 JPEG (<= 4096 bytes)
    };

    struct ClipboardPayload
    {
        bool isImage{ false };
        std::string utf8Text;
        std::vector<uint8_t> pngBytes;
    };

    // Input snapshot of one live transfer slot pushed from ClipboardAndFileSync / TrayProtocol.
    struct TransferObservation
    {
        uint32_t slotId{ 0u };
        std::string rawTransferId;
        bool isSending{ false };
        TransferPhaseKind phase{ TransferPhaseKind::Preparing };
        int percent{ 0 };
        int filesDone{ 0 };
        int totalFiles{ 0 };
        uint64_t bytesDone{ 0u };
        uint64_t totalBytes{ 0u };
        double bytesPerSec{ 0.0 };
        int etaSeconds{ -1 };
        std::string headline;
        std::string failureReason;
        bool fallbackToDefault{ false };
        std::string kind; // optional override; inferred from headline/totalFiles if empty
        std::string firstPathUtf8;
        std::string destDirUtf8;
        bool pathTruncated{ false };
    };

    struct TransferEntry
    {
        uint32_t slotId{ 0u };
        std::string canonicalId; // "xfer:<slotId>"
        std::string rawTransferId;
        bool isSending{ false };
        TransferPhaseKind phase{ TransferPhaseKind::Preparing };
        std::string phaseName{ "preparing" };
        int percent{ 0 };
        int filesDone{ 0 };
        int totalFiles{ 0 };
        uint64_t bytesDone{ 0u };
        uint64_t totalBytes{ 0u };
        double bytesPerSec{ 0.0 };
        int etaSeconds{ -1 };
        std::string title;
        std::string failureReason;
        bool fallbackToDefault{ false };
        std::string peerName;
        std::string kind{ "file" };
        uint64_t stampEpochSec{ 0u };
        bool canReveal{ false };
        bool isPreviousScope{ false };
        std::string firstPathUtf8;
        std::string destDirUtf8;
        std::string thumbnail; // bounded base64 JPEG (<= 4096 bytes)
    };

    struct TransferThumbnailRequest
    {
        uint64_t generation{ 0u };
        uint32_t slotId{ 0u };
        std::string canonicalId;
        uint64_t stampEpochSec{ 0u };
        std::string firstPathUtf8;
    };

    struct TransferObserveResult
    {
        bool scopeChanged{ false };
        bool archiveChanged{ false };
        uint64_t generation{ 0u };
        std::vector<TransferThumbnailRequest> pendingThumbnails;
    };

    // Peer-scoped monotonic slot guard (replaces `ui-gpui/windows/transfer_history.hpp`).
    // Completed slots from an earlier peer remain visible briefly in MultiTransferTracker
    // with monotonically allocated slotIds. Never re-archive those slots under a new peer
    // even if intermediate updates were coalesced or missed.
    class TransferScopeGuard
    {
    public:
        struct SlotHint
        {
            uint32_t slotId{ 0u };
            TransferPhaseKind phase{ TransferPhaseKind::Preparing };
        };

        bool Observe(
            std::string_view owner,
            bool clipboardSyncEnabled,
            std::vector<SlotHint> const& slots,
            size_t maxSlotsCapacity = kMaxActiveTransfers)
        {
            if (!clipboardSyncEnabled) owner = {};
            bool const hadPriorState = (m_generation > 0u) || (m_highestSeen > 0u);
            bool const changed = (owner != m_owner);
            if (changed)
            {
                m_owner = std::string(owner);
                ++m_generation;
                m_captureOldSlots = hadPriorState;
            }
            size_t const count = (std::min)(slots.size(), maxSlotsCapacity);
            uint32_t firstNewSlot = 0u;
            for (size_t i = 0u; i < count; ++i)
            {
                auto const& slot = slots[i];
                m_highestSeen = (std::max)(m_highestSeen, slot.slotId);
                // Running and paused tasks are projected first (at most 8 active).
                // A fresh live ID strictly above blockedThrough_ belongs to the new scope
                // even if old completions keep the slot window saturated.
                if (m_captureOldSlots && !changed
                    && (slot.phase == TransferPhaseKind::Active || slot.phase == TransferPhaseKind::Paused)
                    && slot.slotId > m_blockedThrough
                    && (firstNewSlot == 0u || slot.slotId < firstNewSlot))
                {
                    firstNewSlot = slot.slotId;
                }
            }
            if (m_captureOldSlots)
            {
                m_blockedThrough = (firstNewSlot != 0u) ? (firstNewSlot - 1u) : m_highestSeen;
                m_captureOldSlots = (firstNewSlot == 0u) && (count == maxSlotsCapacity);
            }
            return changed;
        }

        bool MayArchive(uint32_t slotId) const noexcept
        {
            return !m_owner.empty() && slotId > m_blockedThrough;
        }

        uint64_t Generation() const noexcept { return m_generation; }
        std::string const& Owner() const noexcept { return m_owner; }

    private:
        std::string m_owner;
        uint64_t m_generation{ 0u };
        uint32_t m_highestSeen{ 0u };
        uint32_t m_blockedThrough{ 0u };
        bool m_captureOldSlots{ false };
    };

    // Thread-safe engine-owned store holding:
    //   1. 10-item owner-scoped clipboard history + bounded <=4 KiB thumbnails
    //   2. Up to 8 active transfers + 20-item peer-scoped completed transfer archive + reveal paths + <=4 KiB thumbnails
    class TransferAndClipboardHistoryStore
    {
    public:
        // =====================================================================
        // Clipboard History (10 items, owner-scoped)
        // =====================================================================

        bool SyncClipboardOwner(std::string_view peerHostId, bool syncEnabled)
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_clipboardEnabled = syncEnabled;
            if (!syncEnabled || peerHostId != m_clipboardOwnerHostId)
            {
                ++m_clipboardGeneration;
                bool const hadEntries = !m_clipboardEntries.empty();
                m_clipboardEntries.clear();
                m_clipboardOwnerHostId = std::string(peerHostId);
                return hadEntries;
            }
            return false;
        }

        uint32_t RecordClipboardText(
            std::string const& utf8Text,
            std::string const& peerHostId,
            std::string const& peerName,
            uint64_t epochSec,
            bool local = false)
        {
            if (utf8Text.empty()) return 0u;
            ClipboardRecord rec{};
            rec.summary.kind = "text";
            rec.summary.isImage = false;
            if (utf8Text.size() > kMaxClipboardPayloadBytes)
            {
                rec.summary.previewOnly = true;
                rec.summary.textPreview = Detail::BuildTextPreviewUtf8(
                    std::string_view(utf8Text).substr(0u, 512u));
            }
            else
            {
                rec.summary.textPreview = Detail::BuildTextPreviewUtf8(utf8Text);
                rec.utf8Text = utf8Text;
            }
            return AppendClipboardLocked(std::move(rec), peerHostId, peerName, epochSec, local);
        }

        uint32_t RecordClipboardImage(
            std::vector<uint8_t> pngBytes,
            std::string const& peerHostId,
            std::string const& peerName,
            uint64_t epochSec,
            bool local = false)
        {
            if (pngBytes.empty()) return 0u;
            ClipboardRecord rec{};
            rec.summary.kind = "image";
            rec.summary.isImage = true;
            rec.summary.textPreview = "图片";
            if (pngBytes.size() > kMaxClipboardPayloadBytes)
            {
                rec.summary.previewOnly = true;
            }
            else
            {
                rec.pngBytes = std::move(pngBytes);
            }
            return AppendClipboardLocked(std::move(rec), peerHostId, peerName, epochSec, local);
        }

        uint32_t RecordClipboardFiles(
            std::string kind,
            std::string textPreview,
            std::string const& peerHostId,
            std::string const& peerName,
            uint64_t epochSec,
            bool local = false,
            bool armed = false)
        {
            if (textPreview.empty()) return 0u;
            ClipboardRecord rec{};
            rec.summary.kind = kind.empty() ? "file" : std::move(kind);
            rec.summary.isImage = false;
            rec.summary.textPreview = Detail::BuildTextPreviewUtf8(textPreview);
            rec.summary.armed = armed && !local;
            rec.summary.previewOnly = true; // File index rows hold metadata only, never copyable payloads
            return AppendClipboardLocked(std::move(rec), peerHostId, peerName, epochSec, local);
        }

        bool SetClipboardThumbnail(uint32_t entryId, std::string base64Jpeg)
        {
            if (entryId == 0u || base64Jpeg.empty() || base64Jpeg.size() > kMaxThumbnailBytes)
            {
                return false;
            }
            std::lock_guard<std::mutex> lock(m_mutex);
            for (auto& rec : m_clipboardEntries)
            {
                if (rec.summary.id == entryId && Detail::IsThumbnailEligibleKind(rec.summary.kind))
                {
                    rec.summary.thumbnail = std::move(base64Jpeg);
                    return true;
                }
            }
            return false;
        }

        void DisarmClipboardTop()
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!m_clipboardEntries.empty())
            {
                m_clipboardEntries.front().summary.armed = false;
            }
        }

        bool ClearClipboardHistory()
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            ++m_clipboardGeneration;
            bool const had = !m_clipboardEntries.empty();
            m_clipboardEntries.clear();
            return had;
        }

        std::vector<ClipboardEntry> GetClipboardEntries(size_t limit = kMaxClipboardHistory) const
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            size_t const cap = (std::min)(limit, m_clipboardEntries.size());
            std::vector<ClipboardEntry> out;
            out.reserve(cap);
            for (size_t i = 0u; i < cap; ++i)
            {
                out.push_back(m_clipboardEntries[i].summary);
            }
            return out;
        }

        std::optional<ClipboardPayload> FindClipboardPayload(uint32_t entryId) const
        {
            if (entryId == 0u) return std::nullopt;
            std::lock_guard<std::mutex> lock(m_mutex);
            for (auto const& rec : m_clipboardEntries)
            {
                if (rec.summary.id == entryId && !rec.summary.previewOnly
                    && (rec.summary.isImage || rec.summary.kind == "text"))
                {
                    return ClipboardPayload{ rec.summary.isImage, rec.utf8Text, rec.pngBytes };
                }
            }
            return std::nullopt;
        }

        size_t ClipboardHistoryCount() const noexcept
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            return m_clipboardEntries.size();
        }

        // =====================================================================
        // Transfers (up to 8 active + 20-item completed archive + <=4 KiB thumbnails)
        // =====================================================================

        TransferObserveResult ObserveTransfers(
            std::string_view peerOwnerId,
            std::string_view activePeerName,
            bool clipboardSyncEnabled,
            std::vector<TransferObservation> const& liveSlots,
            uint64_t nowEpochSec)
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            TransferObserveResult result{};

            std::vector<TransferScopeGuard::SlotHint> hints;
            hints.reserve(liveSlots.size());
            for (auto const& s : liveSlots)
            {
                hints.push_back(TransferScopeGuard::SlotHint{ s.slotId, s.phase });
            }

            result.scopeChanged = m_transferScope.Observe(
                peerOwnerId, clipboardSyncEnabled, hints, kMaxActiveTransfers);
            result.generation = m_transferScope.Generation();
            if (result.scopeChanged)
            {
                if (!m_finishedTransfers.empty()) result.archiveChanged = true;
                m_finishedTransfers.clear();
                m_transferStartedAt.clear();
                m_activeTransfers.clear();
            }

            std::vector<TransferEntry> nextActive;
            std::unordered_set<uint32_t> activeSlotIds;

            size_t const count = (std::min)(liveSlots.size(), kMaxActiveTransfers);
            for (size_t i = 0u; i < count; ++i)
            {
                auto const& obs = liveSlots[i];
                uint32_t const slotId = (obs.slotId != 0u) ? obs.slotId : static_cast<uint32_t>(i + 1u);
                bool const terminal = IsTerminalTransferPhase(obs.phase);
                bool const currentScope = m_transferScope.MayArchive(slotId);
                if (!currentScope && terminal)
                {
                    continue;
                }

                TransferEntry entry{};
                entry.slotId = slotId;
                entry.canonicalId = FormatTransferEntryId(slotId);
                entry.rawTransferId = obs.rawTransferId.empty() ? std::to_string(slotId) : obs.rawTransferId;
                entry.isSending = obs.isSending;
                entry.phase = obs.phase;
                entry.phaseName = std::string(TransferPhaseName(obs.phase));
                entry.percent = std::clamp(obs.percent, 0, 100);
                entry.filesDone = obs.filesDone;
                entry.totalFiles = obs.totalFiles;
                entry.bytesDone = obs.bytesDone;
                entry.totalBytes = obs.totalBytes;
                entry.bytesPerSec = obs.bytesPerSec;
                entry.etaSeconds = obs.etaSeconds;

                if (!currentScope)
                {
                    // Live transfer from previous peer session: keep pause/resume/cancel
                    // reachable without leaking old peer name, filename, or filesystem paths.
                    entry.isPreviousScope = true;
                    entry.title = "文件传输";
                    entry.peerName = "先前连接";
                    entry.kind = "file";
                    entry.stampEpochSec = nowEpochSec;
                    entry.canReveal = false;
                    activeSlotIds.insert(slotId);
                    nextActive.push_back(std::move(entry));
                    continue;
                }

                entry.title = Detail::BasenameUtf8(obs.headline);
                if (entry.title.empty()) entry.title = "文件传输";
                entry.kind = !obs.kind.empty()
                    ? obs.kind
                    : Detail::InferFileKindFromName(entry.title, obs.totalFiles);
                entry.failureReason = obs.failureReason;
                entry.fallbackToDefault = obs.fallbackToDefault;
                entry.peerName = std::string(activePeerName);
                entry.firstPathUtf8 = obs.firstPathUtf8;
                entry.destDirUtf8 = obs.destDirUtf8;
                entry.canReveal = (!obs.firstPathUtf8.empty() || !obs.destDirUtf8.empty());

                if (terminal)
                {
                    auto archIt = std::find_if(m_finishedTransfers.begin(), m_finishedTransfers.end(),
                        [slotId](TransferEntry const& existing) { return existing.slotId == slotId; });
                    if (archIt != m_finishedTransfers.end())
                    {
                        entry.stampEpochSec = archIt->stampEpochSec;
                        entry.thumbnail = std::move(archIt->thumbnail);
                        if (entry.firstPathUtf8.empty() && entry.destDirUtf8.empty())
                        {
                            entry.firstPathUtf8 = std::move(archIt->firstPathUtf8);
                            entry.destDirUtf8 = std::move(archIt->destDirUtf8);
                            entry.canReveal = (!entry.firstPathUtf8.empty() || !entry.destDirUtf8.empty());
                        }
                        *archIt = std::move(entry);
                    }
                    else
                    {
                        entry.stampEpochSec = nowEpochSec;
                        // Only request a thumbnail for newly completed receive images/videos whose
                        // path was NOT truncated by a fixed-size POD buffer.
                        if (obs.phase == TransferPhaseKind::Completed
                            && !entry.isSending
                            && !obs.pathTruncated
                            && !entry.firstPathUtf8.empty()
                            && Detail::IsThumbnailEligibleKind(entry.kind))
                        {
                            result.pendingThumbnails.push_back(TransferThumbnailRequest{
                                result.generation,
                                entry.slotId,
                                entry.canonicalId,
                                entry.stampEpochSec,
                                entry.firstPathUtf8
                            });
                        }
                        m_finishedTransfers.insert(m_finishedTransfers.begin(), std::move(entry));
                        if (m_finishedTransfers.size() > kMaxFinishedTransfers)
                        {
                            m_finishedTransfers.resize(kMaxFinishedTransfers);
                        }
                        result.archiveChanged = true;
                    }
                }
                else
                {
                    activeSlotIds.insert(slotId);
                    entry.stampEpochSec = m_transferStartedAt.try_emplace(slotId, nowEpochSec).first->second;
                    nextActive.push_back(std::move(entry));
                }
            }

            std::erase_if(m_transferStartedAt, [&](auto const& kv) {
                return !activeSlotIds.contains(kv.first);
            });
            m_activeTransfers = std::move(nextActive);
            return result;
        }

        // Attach async-generated base64 JPEG thumbnail to a completed archived transfer.
        // Guards against stale peer-scope generation, recycled IDs, changed paths, or >4 KiB blobs.
        bool SetTransferThumbnail(
            uint64_t generation,
            uint32_t slotId,
            uint64_t stampEpochSec,
            std::string_view firstPathUtf8,
            std::string base64Jpeg)
        {
            if (slotId == 0u || base64Jpeg.empty() || base64Jpeg.size() > kMaxThumbnailBytes)
            {
                return false;
            }
            std::lock_guard<std::mutex> lock(m_mutex);
            if (generation != m_transferScope.Generation())
            {
                return false;
            }
            for (auto& entry : m_finishedTransfers)
            {
                if (entry.slotId == slotId
                    && entry.stampEpochSec == stampEpochSec
                    && entry.firstPathUtf8 == firstPathUtf8
                    && Detail::IsThumbnailEligibleKind(entry.kind))
                {
                    entry.thumbnail = std::move(base64Jpeg);
                    return true;
                }
            }
            return false;
        }

        std::vector<TransferEntry> ListTransfers(bool includeFinished = true) const
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            std::vector<TransferEntry> out;
            out.reserve(m_activeTransfers.size() + (includeFinished ? m_finishedTransfers.size() : 0u));
            std::unordered_set<uint32_t> seenSlots;
            for (auto const& act : m_activeTransfers)
            {
                seenSlots.insert(act.slotId);
                out.push_back(act);
            }
            if (includeFinished)
            {
                for (auto const& fin : m_finishedTransfers)
                {
                    if (seenSlots.contains(fin.slotId)) continue;
                    out.push_back(fin);
                }
            }
            return out;
        }

        std::optional<TransferEntry> FindTransfer(std::string_view idOrSlot) const
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto const parsedSlot = ParseTransferSlotId(idOrSlot);
            auto matches = [&](TransferEntry const& e) {
                if (parsedSlot.has_value() && e.slotId == *parsedSlot) return true;
                return e.canonicalId == idOrSlot || e.rawTransferId == idOrSlot;
            };
            for (auto const& act : m_activeTransfers)
            {
                if (matches(act)) return act;
            }
            for (auto const& fin : m_finishedTransfers)
            {
                if (matches(fin)) return fin;
            }
            return std::nullopt;
        }

        // Returns {firstPathUtf8, destDirUtf8} for a known current-scope transfer.
        // Never exposes paths for previous-scope redacted live transfers.
        std::optional<std::pair<std::string, std::string>> FindRevealPaths(std::string_view idOrSlot) const
        {
            auto found = FindTransfer(idOrSlot);
            if (!found || found->isPreviousScope || !found->canReveal)
            {
                return std::nullopt;
            }
            return std::make_pair(found->firstPathUtf8, found->destDirUtf8);
        }

        bool DismissTransfer(std::string_view idOrSlot)
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto const parsedSlot = ParseTransferSlotId(idOrSlot);
            size_t const before = m_finishedTransfers.size();
            m_finishedTransfers.erase(
                std::remove_if(m_finishedTransfers.begin(), m_finishedTransfers.end(),
                    [&](TransferEntry const& e) {
                        if (parsedSlot.has_value() && e.slotId == *parsedSlot) return true;
                        return e.canonicalId == idOrSlot || e.rawTransferId == idOrSlot;
                    }),
                m_finishedTransfers.end());
            return m_finishedTransfers.size() != before;
        }

        uint64_t TransferGeneration() const noexcept
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            return m_transferScope.Generation();
        }

        size_t FinishedTransferCount() const noexcept
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            return m_finishedTransfers.size();
        }

        size_t ActiveTransferCount() const noexcept
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            return m_activeTransfers.size();
        }

    private:
        struct ClipboardRecord
        {
            ClipboardEntry summary;
            std::string utf8Text;
            std::vector<uint8_t> pngBytes;
        };

        uint32_t AppendClipboardLocked(
            ClipboardRecord rec,
            std::string const& peerHostId,
            std::string const& peerName,
            uint64_t epochSec,
            bool local)
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!m_clipboardEnabled) return 0u;
            // Local copies belong to the current peer session; never create an unowned ring
            // or replace the peer owner.
            if (local && m_clipboardOwnerHostId.empty()) return 0u;
            if (!local && peerHostId != m_clipboardOwnerHostId)
            {
                ++m_clipboardGeneration;
                m_clipboardEntries.clear();
                m_clipboardOwnerHostId = peerHostId;
            }
            uint32_t id = m_nextClipboardId++;
            if (id == 0u) id = m_nextClipboardId++;
            rec.summary.id = id;
            rec.summary.canonicalId = FormatClipboardEntryId(id);
            rec.summary.local = local;
            rec.summary.peerName = peerName;
            rec.summary.receivedEpochSec = epochSec;
            if (!m_clipboardEntries.empty())
            {
                m_clipboardEntries.front().summary.armed = false;
            }
            m_clipboardEntries.push_front(std::move(rec));
            if (m_clipboardEntries.size() > kMaxClipboardHistory)
            {
                m_clipboardEntries.pop_back();
            }
            return id;
        }

        mutable std::mutex m_mutex;

        // Clipboard ring (max 10)
        std::string m_clipboardOwnerHostId;
        uint64_t m_clipboardGeneration{ 1u };
        bool m_clipboardEnabled{ true };
        uint32_t m_nextClipboardId{ 1u };
        std::deque<ClipboardRecord> m_clipboardEntries;

        // Transfer active slots (max 8) + finished archive (max 20)
        TransferScopeGuard m_transferScope;
        std::unordered_map<uint32_t, uint64_t> m_transferStartedAt;
        std::vector<TransferEntry> m_activeTransfers;
        std::vector<TransferEntry> m_finishedTransfers;
    };
} // namespace MiDisplay::EngineHistory
