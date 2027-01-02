#pragma once
#include "../core-rs/include/midisplay_core.h"

// MiDisplay Soft KVM — 跨平台纯 C++20 协议、纯 Toggle 跨屏确定性状态机与工具组件。
// 零 Win32 依赖，可在 macOS (clang++ -std=c++20 -Wall -Wextra -Werror) 与 Windows (MSVC v143) 直接编译和单测。
// 严格对齐双端协议契约：
// - 8 字节大端头 + N * 12 字节大端记录 KvmInputBatch (0x32) 二进制编解码
// - 0x30 KvmCrossEnter / 0x31 KvmCrossLeave / 0x33 KvmKeyUpSweep / 0x34 KvmControlSync (含 crossing_mode_sync / crossing_mode_reject) UTF-8 JSON 编解码
// - 纯 Toggle 跨屏开关确定性状态机（支持被控端光标锁定、边角防误触死区、窄带近边辉光判定）
// - 全自动零配置三档链路自适应回报率决策器、热更新鼠标增量合并器、WHEEL_DELTA(120) 亚格小数累积器、3×Esc (800ms) 紧急收回、KeyUpSweepTracker (1500ms 看门狗)
// - 注入安全 schtasks.exe HighestAvailable 计划任务参数构造器

#include "HidKeyMap.h"
#include "PeerLayout.h"
#include "PeerProtocol.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace SoftKvm
{
    // =========================================================================
    // 1. 协议常量（严格对齐 soft_kvm_wire_contract_v1.md）
    // =========================================================================

    inline constexpr uint64_t kSelfInjectedExtraInfo = 0x4D494453ULL; // "MIDS"
    inline constexpr size_t kBatchHeaderBytes = 8;
    inline constexpr size_t kBatchRecordBytes = 12;
    inline constexpr uint16_t kMaxBatchEvents = 128;

    inline constexpr uint64_t kKeepaliveIntervalMs = 100;
    inline constexpr uint64_t kWatchdogTimeoutMs = 1500;
    inline constexpr int64_t kAutoPoolLocalFocusGuardMs = 5000;
    inline constexpr uint64_t kOrphanReclaimGraceMs = 300;
    inline constexpr uint64_t kCoalesceWindowDirect1000HzUs = 0ULL;    // 0us (1000Hz 原生直通)
    inline constexpr uint64_t kCoalesceWindow500HzUs = 2000ULL;        // 2.0ms (500Hz 优质 Wi-Fi)
    inline constexpr uint64_t kCoalesceWindow250HzUs = 4000ULL;        // 4.0ms (250Hz 起步/波动 Wi-Fi)
    inline constexpr uint64_t kCoalesceWindowUs = kCoalesceWindow250HzUs;
    inline constexpr double kCornerDeadzoneMinSeamLengthLogical = 60.0;
    inline constexpr double kCornerDeadzoneInsetLogical = 12.0;
    inline constexpr double kEdgeGlowEnterDistanceLogical = 28.0;
    inline constexpr double kEdgeGlowExitDistanceLogical = 32.0;       // 4.0 DIP 滞回
    inline constexpr double kEdgeGlowFullDistanceLogical = 4.0;
    inline constexpr double kEdgeGlowParallelPadLogical = 8.0;
    inline constexpr uint64_t kEmergencyEscWindowMs = 800;
    inline constexpr size_t kEmergencyEscPressCount = 3;
    inline constexpr int32_t kWheelDeltaUnit = 120;
    inline constexpr double kEntryEdgeInsetLogical = 6.0;
    inline constexpr double kEdgeHitThresholdLogical = 3.0;
    inline constexpr uint64_t kReCrossMinDwellMs = 28;
    inline constexpr double kRearmClearanceLogical = 14.0;
    inline constexpr double kShallowPullbackPushLogical = 10.0;
    inline constexpr double kDragSeamEdgeToleranceLogical = 1.0;
    inline constexpr uint64_t kDragSeamHysteresisWindowMs = 150;
    inline constexpr double kDragSeamOutwardThresholdLogical = 14.0;
    inline constexpr double kDragSeamInnerCrossThresholdLogical = 6.0;
    inline constexpr double kCalibrationEdgeHitThresholdPx = 1.0;
    inline constexpr uint64_t kCalibrationPushWindowMs = 250;
    inline constexpr double kCalibrationPushThresholdDip = 36.0;
    inline constexpr double kCalibrationPushRetreatResetDip = 4.0;
    inline constexpr double kCalibrationEntryInsetDip = 40.0;
    inline constexpr double kCalibrationEntryInsetMaxSpanRatio = 0.25;
    inline constexpr uint64_t kCalibrationReCrossMinDwellMs = 180;
    inline constexpr double kCalibrationSeamReleaseInsetDip = 12.0;
    inline constexpr uint64_t kControlledIdlePreemptThresholdMs = 1200;
    inline constexpr uint64_t kPendingSwitchHandoffTimeoutMs = 3000;
    inline constexpr uint64_t kSendInputStallThresholdUs = 300000ULL;  // 300ms（第三方低级钩子超时阻塞告警与恢复阈值）
    inline constexpr uint64_t kSlowHookFreshMoveWindowUs = 50000ULL;   // 50ms（慢钩子恢复时仅允许保留的尾部最新位移窗口）
    inline constexpr int32_t kSlowHookMaxRecoveryMovePx = 48;          // 恢复后单帧最大保留相对位移，防光标飞屏

    // 0x32 KvmInputBatch batchFlags 位定义（v1 + v2 微秒时标与运动租约扩展）
    inline constexpr uint16_t kBatchFlagKeepalive = 0x0001u;
    inline constexpr uint16_t kBatchFlagSwapCmdCtrl = 0x0002u;
    inline constexpr uint16_t kBatchFlagCrossingArmedOnRemote = 0x0004u;
    inline constexpr uint16_t kBatchFlagHasTimingTrailer = 0x0008u;
    inline constexpr uint16_t kBatchFlagMotionLeaseClaim = 0x0010u;
    inline constexpr uint16_t kBatchFlagSenderClockSynced = 0x0020u;
    // Native v2 only. 0x10 is the existing lease flag, set on ordinary legacy moves.
    inline constexpr uint16_t kBatchFlagRawUnscaledMouseDelta = 0x0040u;
    static_assert(!(kBatchFlagRawUnscaledMouseDelta & (kBatchFlagKeepalive | kBatchFlagSwapCmdCtrl |
        kBatchFlagCrossingArmedOnRemote | kBatchFlagHasTimingTrailer | kBatchFlagMotionLeaseClaim |
        kBatchFlagSenderClockSynced)));

    inline constexpr size_t kBatchTimingTrailerFixedBytes = 20;
    inline constexpr size_t kBatchTimingTrailerPerEventBytes = 4;

    // 0x32 KvmInputBatch eventKind 枚举
    enum class InputEventKind : uint8_t
    {
        MouseMoveRelative = 1,
        MouseButton = 2,
        MouseWheel = 3,
        KeyEvent = 4,
    };

    // 0x32 MouseButton code 枚举
    enum class MouseButtonCode : uint16_t
    {
        Left = 1,
        Right = 2,
        Middle = 3,
        Back = 4,    // XButton1
        Forward = 5, // XButton2
    };

    // 0x32 KeyEvent argU8 位定义
    inline constexpr uint8_t kKeyArgDownBit = 0x01u;
    inline constexpr uint8_t kKeyArgRepeatBit = 0x02u;

    // 0x32 MouseWheel argU8 位定义
    inline constexpr uint8_t kWheelArgContinuousBit = 0x01u;

    // =========================================================================
    // 2. 8B Header + N*12B Record 大端二进制编解码（0x32 KvmInputBatch）
    // =========================================================================

    struct KvmInputRecord
    {
        InputEventKind eventKind{ InputEventKind::MouseMoveRelative };
        uint8_t argU8{ 0 };
        uint16_t code{ 0 };
        int32_t valX{ 0 };
        int32_t valY{ 0 };

        bool operator==(KvmInputRecord const&) const = default;

        static KvmInputRecord MakeMouseMove(int32_t dx, int32_t dy) noexcept
        {
            return KvmInputRecord{ InputEventKind::MouseMoveRelative, 0, 0, dx, dy };
        }

        static KvmInputRecord MakeMouseButton(MouseButtonCode button, bool down) noexcept
        {
            return KvmInputRecord{
                InputEventKind::MouseButton,
                static_cast<uint8_t>(down ? 1u : 0u),
                static_cast<uint16_t>(button),
                0,
                0,
            };
        }

        static KvmInputRecord MakeMouseWheel(int32_t horizontalUnits, int32_t verticalUnits, bool continuous) noexcept
        {
            return KvmInputRecord{
                InputEventKind::MouseWheel,
                static_cast<uint8_t>(continuous ? kWheelArgContinuousBit : 0u),
                0,
                horizontalUnits,
                verticalUnits,
            };
        }

        // Windows 两路钩子都只合并相邻、同轴、同向的离散滚轮。反向滚动在内容边界处不能相抵。
        bool TryMergeDiscreteWheel(int32_t horizontalUnits, int32_t verticalUnits) noexcept
        {
            if (eventKind != InputEventKind::MouseWheel || argU8 != 0) return false;
            auto add = [](int32_t& current, int32_t delta) {
                if (current == 0 || delta == 0 || (current < 0) != (delta < 0)) return false;
                int64_t const sum = static_cast<int64_t>(current) + delta;
                if (sum < INT32_MIN || sum > INT32_MAX) return false;
                current = static_cast<int32_t>(sum);
                return true;
            };
            if (valX == 0 && horizontalUnits == 0) return add(valY, verticalUnits);
            if (valY == 0 && verticalUnits == 0) return add(valX, horizontalUnits);
            return false;
        }

        static KvmInputRecord MakeKeyEvent(uint16_t hidUsage, bool down, bool repeat = false) noexcept
        {
            uint8_t arg = static_cast<uint8_t>((down ? kKeyArgDownBit : 0u) | (repeat ? kKeyArgRepeatBit : 0u));
            return KvmInputRecord{ InputEventKind::KeyEvent, arg, hidUsage, 0, 0 };
        }
    };

    struct KvmInputBatchTimingTrailer
    {
        int64_t baseUnifiedTsUs{ 0 };
        int64_t leaseStartUnifiedTsUs{ 0 };
        uint32_t firstSourceSeq{ 0 };
        std::vector<uint32_t> relOffsetUs;

        bool operator==(KvmInputBatchTimingTrailer const&) const = default;
    };

    struct KvmInputBatch
    {
        uint32_t sessionId{ 0 };
        uint16_t batchFlags{ 0 };
        std::vector<KvmInputRecord> events;
        std::optional<KvmInputBatchTimingTrailer> timingTrailer;

        bool IsKeepalive() const noexcept { return (batchFlags & kBatchFlagKeepalive) != 0; }
        bool SwapCmdCtrl() const noexcept { return (batchFlags & kBatchFlagSwapCmdCtrl) != 0; }
        bool CrossingArmedOnRemote() const noexcept { return (batchFlags & kBatchFlagCrossingArmedOnRemote) != 0; }
        bool HasTimingTrailer() const noexcept
        {
            return (batchFlags & kBatchFlagHasTimingTrailer) != 0 && timingTrailer.has_value();
        }
        bool HasRawUnscaledMouseDelta() const noexcept { return (batchFlags & kBatchFlagRawUnscaledMouseDelta) != 0; }
        bool IsMotionLeaseClaim() const noexcept { return (batchFlags & kBatchFlagMotionLeaseClaim) != 0; }
        bool IsSenderClockSynced() const noexcept { return (batchFlags & kBatchFlagSenderClockSynced) != 0; }

        std::optional<int64_t> EventUnifiedTsUs(size_t index) const noexcept
        {
            if (!timingTrailer.has_value() || index >= timingTrailer->relOffsetUs.size())
            {
                return std::nullopt;
            }
            return timingTrailer->baseUnifiedTsUs + static_cast<int64_t>(timingTrailer->relOffsetUs[index]);
        }

        std::optional<uint32_t> EventSourceSeq(size_t index) const noexcept
        {
            if (!timingTrailer.has_value() || index >= events.size())
            {
                return std::nullopt;
            }
            return timingTrailer->firstSourceSeq + static_cast<uint32_t>(index);
        }

        bool operator==(KvmInputBatch const&) const = default;
    };

    inline int32_t ReadBeInt32(uint8_t const* p) noexcept
    {
        uint32_t u = PeerProtocol::ReadBe32(p);
        int32_t out = 0;
        std::memcpy(&out, &u, sizeof(out));
        return out;
    }

    inline void WriteBeInt32(uint8_t* p, int32_t v) noexcept
    {
        uint32_t u = 0;
        std::memcpy(&u, &v, sizeof(u));
        PeerProtocol::WriteBe32(p, u);
    }

    inline std::optional<std::vector<uint8_t>> EncodeKvmInputBatch(KvmInputBatch const& batch)
    {
        if (batch.events.size() > kMaxBatchEvents)
        {
            return std::nullopt;
        }
        bool const flagRequestsTrailer = (batch.batchFlags & kBatchFlagHasTimingTrailer) != 0;
        bool const hasTrailer = flagRequestsTrailer || batch.timingTrailer.has_value();
        if (hasTrailer)
        {
            if (!batch.timingTrailer.has_value()
                || batch.timingTrailer->relOffsetUs.size() != batch.events.size())
            {
                return std::nullopt;
            }
        }

        uint16_t const wireFlags = hasTrailer
            ? static_cast<uint16_t>(batch.batchFlags | kBatchFlagHasTimingTrailer)
            : batch.batchFlags;
        size_t const baseBytes = kBatchHeaderBytes + batch.events.size() * kBatchRecordBytes;
        size_t const trailerBytes = hasTrailer
            ? (kBatchTimingTrailerFixedBytes + batch.events.size() * kBatchTimingTrailerPerEventBytes)
            : 0u;
        std::vector<uint8_t> out(baseBytes + trailerBytes, 0);
        PeerProtocol::WriteBe32(out.data() + 0, batch.sessionId);
        PeerProtocol::WriteBe16(out.data() + 4, static_cast<uint16_t>(batch.events.size()));
        PeerProtocol::WriteBe16(out.data() + 6, wireFlags);

        for (size_t i = 0; i < batch.events.size(); ++i)
        {
            uint8_t* rec = out.data() + kBatchHeaderBytes + i * kBatchRecordBytes;
            auto const& ev = batch.events[i];
            rec[0] = static_cast<uint8_t>(ev.eventKind);
            rec[1] = ev.argU8;
            PeerProtocol::WriteBe16(rec + 2, ev.code);
            WriteBeInt32(rec + 4, ev.valX);
            WriteBeInt32(rec + 8, ev.valY);
        }

        if (hasTrailer)
        {
            auto const& tr = *batch.timingTrailer;
            uint8_t* tp = out.data() + baseBytes;
            PeerProtocol::WriteBeInt64(tp + 0, tr.baseUnifiedTsUs);
            PeerProtocol::WriteBeInt64(tp + 8, tr.leaseStartUnifiedTsUs);
            PeerProtocol::WriteBe32(tp + 16, tr.firstSourceSeq);
            for (size_t i = 0; i < tr.relOffsetUs.size(); ++i)
            {
                PeerProtocol::WriteBe32(tp + kBatchTimingTrailerFixedBytes + i * 4u, tr.relOffsetUs[i]);
            }
        }
        return out;
    }

    inline std::optional<KvmInputBatch> DecodeKvmInputBatch(uint8_t const* data, size_t len)
    {
        if (!data || len < kBatchHeaderBytes)
        {
            return std::nullopt;
        }
        uint32_t sessionId = PeerProtocol::ReadBe32(data + 0);
        uint16_t eventCount = PeerProtocol::ReadBe16(data + 4);
        uint16_t batchFlags = PeerProtocol::ReadBe16(data + 6);
        if (eventCount > kMaxBatchEvents)
        {
            return std::nullopt;
        }
        bool const hasTrailer = (batchFlags & kBatchFlagHasTimingTrailer) != 0;
        size_t const baseLen = kBatchHeaderBytes + static_cast<size_t>(eventCount) * kBatchRecordBytes;
        size_t const expectedLen = hasTrailer
            ? (baseLen + kBatchTimingTrailerFixedBytes + static_cast<size_t>(eventCount) * kBatchTimingTrailerPerEventBytes)
            : baseLen;
        if (len != expectedLen)
        {
            return std::nullopt;
        }

        KvmInputBatch batch{};
        batch.sessionId = sessionId;
        batch.batchFlags = batchFlags;
        batch.events.reserve(eventCount);
        for (uint16_t i = 0; i < eventCount; ++i)
        {
            uint8_t const* rec = data + kBatchHeaderBytes + static_cast<size_t>(i) * kBatchRecordBytes;
            uint8_t kindRaw = rec[0];
            if (kindRaw < 1 || kindRaw > 4)
            {
                return std::nullopt;
            }
            KvmInputRecord ev{};
            ev.eventKind = static_cast<InputEventKind>(kindRaw);
            ev.argU8 = rec[1];
            ev.code = PeerProtocol::ReadBe16(rec + 2);
            ev.valX = ReadBeInt32(rec + 4);
            ev.valY = ReadBeInt32(rec + 8);
            batch.events.push_back(ev);
        }

        if (hasTrailer)
        {
            uint8_t const* tp = data + baseLen;
            KvmInputBatchTimingTrailer tr{};
            tr.baseUnifiedTsUs = PeerProtocol::ReadBeInt64(tp + 0);
            tr.leaseStartUnifiedTsUs = PeerProtocol::ReadBeInt64(tp + 8);
            tr.firstSourceSeq = PeerProtocol::ReadBe32(tp + 16);
            tr.relOffsetUs.reserve(eventCount);
            for (uint16_t i = 0; i < eventCount; ++i)
            {
                tr.relOffsetUs.push_back(PeerProtocol::ReadBe32(tp + kBatchTimingTrailerFixedBytes + static_cast<size_t>(i) * 4u));
            }
            batch.timingTrailer = std::move(tr);
        }
        return batch;
    }

    // =========================================================================
    // 3. UTF-8 JSON 消息编解码（0x30 / 0x31 / 0x33 / 0x34）
    // =========================================================================

    struct KvmCrossEnterMessage
    {
        uint32_t sessionId{ 0 };
        std::string fromHostId;
        std::string targetDisplayKey;
        double entryX{ 0.0 };
        double entryY{ 0.0 };
        bool swapCmdCtrl{ true };
        int64_t tsMs{ 0 };
        std::optional<int64_t> unifiedTsUs;
        std::optional<std::string> leaseOwnerHostId;
        std::optional<uint8_t> heldButtonsMask;
        std::optional<uint32_t> prevSessionId;

        bool operator==(KvmCrossEnterMessage const&) const = default;
    };

    struct KvmCrossLeaveMessage
    {
        uint32_t sessionId{ 0 };
        std::string returnDisplayKey;
        double returnX{ 0.0 };
        double returnY{ 0.0 };
        std::string reason{ "edge_return" };
        std::optional<int64_t> unifiedTsUs;
        std::optional<std::string> leaseOwnerHostId;
        std::optional<uint8_t> heldButtonsMask;

        bool operator==(KvmCrossLeaveMessage const&) const = default;
    };

    struct KvmKeyUpSweepMessage
    {
        uint32_t sessionId{ 0 };
        std::string reason{ "transition" };

        bool operator==(KvmKeyUpSweepMessage const&) const = default;
    };

    inline constexpr std::string_view kControlActionRoleSync = "role_sync";
    inline constexpr std::string_view kControlActionCrossingModeSync = "crossing_mode_sync";
    inline constexpr std::string_view kControlActionCrossingModeReject = "crossing_mode_reject";
    inline constexpr std::string_view kControlActionPollingRateSync = "polling_rate_sync";
    inline constexpr std::string_view kControlActionMotionLeaseSync = "motion_lease_sync";

    struct KvmControlSyncMessage
    {
        uint32_t sessionId{ 0 };
        std::string action; // "emergency_reclaim" | "switch_focus_handoff" | "role_sync" | "crossing_mode_sync" | "crossing_mode_reject" | "polling_rate_sync" | "motion_lease_sync"
        std::string targetDisplayKey;
        std::string controllerHostId; // 兼容旧版 role_sync
        int64_t roleUpdatedAtMs{ 0 }; // 兼容旧版 role_sync
        std::optional<bool> crossingActive;
        std::optional<bool> cursorLockedOnPeer;
        std::string reason;
        int64_t epochMs{ 0 };
        int pollingHz{ 0 }; // 权威鼠标回报率（250 / 500 / 1000；0 = 未携带）
        std::optional<int> kvmSymVer;
        std::optional<std::string> writerHostId;
        std::optional<std::string> initiatorHostId;
        std::optional<std::string> activeFocusHostId;
        std::optional<std::string> leaseOwnerHostId;
        std::optional<int64_t> leaseStartUnifiedTsUs;
        std::optional<std::string> initiatorOs;
        std::optional<std::vector<std::string>> cancelledItems;
        std::optional<int64_t> senderIdleMs;

        bool operator==(KvmControlSyncMessage const&) const = default;
    };

    inline constexpr std::array<std::string_view, 4> kEmergencyReclaimItemOrder = {
        "crossing",
        "cursor_lock",
        "held_inputs",
        "drag",
    };

    inline bool IsInternalEmergencyReclaimReason(std::string_view reason) noexcept
    {
        return !reason.empty() && reason != "emergency_reclaim";
    }

    inline std::vector<std::string> BuildCanonicalCancelledItems(
        bool crossing,
        bool cursorLock,
        bool heldInputs,
        bool drag)
    {
        std::vector<std::string> items;
        if (crossing) items.emplace_back("crossing");
        if (cursorLock) items.emplace_back("cursor_lock");
        if (heldInputs) items.emplace_back("held_inputs");
        if (drag) items.emplace_back("drag");
        return items;
    }

    inline std::vector<std::string> MergeCancelledItems(
        std::optional<std::vector<std::string>> const& remoteItems,
        bool localCrossing,
        bool localCursorLock,
        bool localHeldInputs,
        bool localDrag)
    {
        bool hasCrossing = localCrossing;
        bool hasCursorLock = localCursorLock;
        bool hasHeldInputs = localHeldInputs;
        bool hasDrag = localDrag;
        if (remoteItems.has_value())
        {
            hasCrossing = false;
            for (auto const& item : *remoteItems)
            {
                if (item == "crossing") hasCrossing = true;
                else if (item == "cursor_lock") hasCursorLock = true;
                else if (item == "held_inputs") hasHeldInputs = true;
                else if (item == "drag") hasDrag = true;
            }
        }
        return BuildCanonicalCancelledItems(hasCrossing, hasCursorLock, hasHeldInputs, hasDrag);
    }

    struct ParkPointI32
    {
        int32_t x{ 0 };
        int32_t y{ 0 };
        bool operator==(ParkPointI32 const&) const = default;
    };

    // 计算远离显示器四边外边界的外围安全内区停泊点：
    // - 默认取 workRect 右下外围安全内区（避开屏幕中央窗口与常见热区）；
    // - 同时以 minBorderMarginPx（默认 256px，窄屏自动折半退让）向 monitorRect 内区钳制，
    //   确保 1080p/2K/4K 下单帧 ±256px 级物理甩鼠跑道不触碰虚拟桌面边界钳制。
    inline constexpr ParkPointI32 ComputeSafeParkPointForMonitorRects(
        int32_t workLeft, int32_t workTop, int32_t workRight, int32_t workBottom,
        int32_t monLeft, int32_t monTop, int32_t monRight, int32_t monBottom,
        int32_t minBorderMarginPx = 256) noexcept
    {
        int64_t const wL = workLeft;
        int64_t const wT = workTop;
        int64_t const wR = (workRight > workLeft) ? workRight : (wL + 1);
        int64_t const wB = (workBottom > workTop) ? workBottom : (wT + 1);

        int64_t const mL = (monRight > monLeft) ? monLeft : wL;
        int64_t const mT = (monBottom > monTop) ? monTop : wT;
        int64_t const mR = (monRight > monLeft) ? monRight : wR;
        int64_t const mB = (monBottom > monTop) ? monBottom : wB;

        int64_t const monW = (std::max<int64_t>)(1, mR - mL);
        int64_t const monH = (std::max<int64_t>)(1, mB - mT);
        int64_t const margin = (std::max<int64_t>)(1, minBorderMarginPx);
        int64_t const effMarginX = (std::min<int64_t>)(margin, (std::max<int64_t>)(0, (monW - 1) / 2));
        int64_t const effMarginY = (std::min<int64_t>)(margin, (std::max<int64_t>)(0, (monH - 1) / 2));

        int64_t const minX = mL + effMarginX;
        int64_t const maxX = (std::max<int64_t>)(minX, mR - 1 - effMarginX);
        int64_t const minY = mT + effMarginY;
        int64_t const maxY = (std::max<int64_t>)(minY, mB - 1 - effMarginY);

        int64_t const targetX = wR - 1 - effMarginX;
        int64_t const targetY = wB - 1 - effMarginY;
        return ParkPointI32{
            static_cast<int32_t>(std::clamp<int64_t>(targetX, minX, maxX)),
            static_cast<int32_t>(std::clamp<int64_t>(targetY, minY, maxY))
        };
    }

    enum class ParkSnapFilterReason : uint8_t
    {
        None = 0,
        AbsBaselineInit = 1,             // cursorStationary==false 首帧无基线：建立 lastHookPt 并返回 (0,0)
        AbsWarpJumpSuppressed = 2,       // cursorStationary==false 瞬移大跳（含 parkWarp 落锚跳变）：同步 lastHookPt=pt 并返回 (0,0)
        StationaryPreParkInit = 3,       // cursorStationary==true && awaitingParkSnap && !hasLastHookPt：建立静止基线返回 (0,0)
        StationaryPreParkSpike = 4,      // cursorStationary==true && awaitingParkSnap && maxStep > rearmDist：丢弃尖峰且不污染 lastHookPt
        StationaryParkedOutlier = 5,     // cursorStationary==true && !awaitingParkSnap && maxDist > rearmDist：单帧丢弃离群伪帧
        AbsSeamParallelWarpSuppressed = 6 // cursorStationary==false 跨过幽灵副屏接缝的平行轴单帧跳变：清零平行轴分量、保留垂直穿越轴分量
    };

    inline constexpr char const* ParkSnapFilterReasonLabel(ParkSnapFilterReason r) noexcept
    {
        switch (r)
        {
        case ParkSnapFilterReason::None:                          return "none";
        case ParkSnapFilterReason::AbsBaselineInit:               return "abs_baseline_init";
        case ParkSnapFilterReason::AbsWarpJumpSuppressed:         return "abs_warp_jump";
        case ParkSnapFilterReason::StationaryPreParkInit:         return "rel_prepark_init";
        case ParkSnapFilterReason::StationaryPreParkSpike:        return "rel_prepark_spike";
        case ParkSnapFilterReason::StationaryParkedOutlier:       return "rel_parked_outlier";
        case ParkSnapFilterReason::AbsSeamParallelWarpSuppressed: return "abs_seam_parallel_warp";
        }
        return "none";
    }

    // 异步 Park Warp 完成前的相对位移守卫（零 Win32 依赖，防止 ms.pt - lockAnchorPt 注入大跳变、abs 二次方爆炸与减速反向倒跳）
    struct ParkSnapFilter
    {
        static constexpr int32_t kDefaultMaxSnapDist = 256;
        static constexpr int32_t kDefaultRearmDist = 800;
        static constexpr int32_t kDefaultAbsWarpJumpDist = 256;
        static constexpr int32_t kAbsAnchorSnapRadiusPx = 32;
        static constexpr int32_t kAbsAnchorSnapJumpPx = 64;
        static constexpr int32_t kParkSpikeDiagThresholdPx = 150;
        static constexpr int32_t kInternalSeamNearBoundaryPx = 96;

        bool awaitingParkSnap{ false };
        bool hasLastHookPt{ false };
        int32_t lastHookX{ 0 };
        int32_t lastHookY{ 0 };
        bool hasInitialPt{ false };
        int32_t initialX{ 0 };
        int32_t initialY{ 0 };
        bool hasSeamContext{ false };
        bool isVerticalSeam{ true };
        bool isInternalLocalSeam{ false };
        int32_t exitBoundary{ 0 };
        ParkSnapFilterReason lastFilterReason{ ParkSnapFilterReason::None };

        void Arm(
            bool hasInitPt,
            int32_t initX,
            int32_t initY,
            bool seamCtx = false,
            bool verticalSeam = true,
            bool internalLocalSeam = false,
            int32_t seamExitBoundary = 0) noexcept
        {
            awaitingParkSnap = true;
            hasLastHookPt = hasInitPt;
            lastHookX = hasInitPt ? initX : 0;
            lastHookY = hasInitPt ? initY : 0;
            hasInitialPt = hasInitPt;
            initialX = hasInitPt ? initX : 0;
            initialY = hasInitPt ? initY : 0;
            hasSeamContext = seamCtx;
            isVerticalSeam = verticalSeam;
            isInternalLocalSeam = internalLocalSeam;
            exitBoundary = seamExitBoundary;
            lastFilterReason = ParkSnapFilterReason::None;
        }

        // 当本地 WH_MOUSE_LL 已观测到 0x4D494453 自注入 parkWarp 落位通过钩子链，
        // 或服务模式通过 InjectAck 采样确认 parkWarp 落位后调用：
        // 此后 win32k gpsi->ptCursor 已 100% 锚定在 anchor，后续任意幅度高速甩鼠均直接按 pt - anchor 计算。
        void MarkParked() noexcept
        {
            awaitingParkSnap = false;
            hasLastHookPt = false;
            lastHookX = 0;
            lastHookY = 0;
            lastFilterReason = ParkSnapFilterReason::None;
        }

        void Reset() noexcept
        {
            awaitingParkSnap = false;
            hasLastHookPt = false;
            lastHookX = 0;
            lastHookY = 0;
            hasInitialPt = false;
            initialX = 0;
            initialY = 0;
            hasSeamContext = false;
            isVerticalSeam = true;
            isInternalLocalSeam = false;
            exitBoundary = 0;
            lastFilterReason = ParkSnapFilterReason::None;
        }

        std::pair<int32_t, int32_t> ComputeDelta(
            int32_t ptX, int32_t ptY,
            int32_t anchorX, int32_t anchorY,
            int32_t maxSnapDist = kDefaultMaxSnapDist,
            int32_t rearmDist = kDefaultRearmDist,
            bool cursorStationary = false) noexcept
        {
            lastFilterReason = ParkSnapFilterReason::None;
            int64_t const distX = std::llabs(static_cast<int64_t>(ptX) - static_cast<int64_t>(anchorX));
            int64_t const distY = std::llabs(static_cast<int64_t>(ptY) - static_cast<int64_t>(anchorY));
            int64_t const maxDist = (std::max)(distX, distY);

            if (!cursorStationary)
            {
                // 铁律：未裁剪的 MouseMoveAbs 累积坐标流绝不允许调用 MarkParked() 或进入 pt - anchor 静止解算，
                // 避免自由移动光标在 anchor 附近触发 d1, d1+d2, d1+d2+d3 二次方位移爆炸。
                if (!awaitingParkSnap)
                {
                    awaitingParkSnap = true;
                }
                if (!hasLastHookPt)
                {
                    lastHookX = ptX;
                    lastHookY = ptY;
                    hasLastHookPt = true;
                    lastFilterReason = ParkSnapFilterReason::AbsBaselineInit;
                    return { 0, 0 };
                }
                int64_t const stepX = static_cast<int64_t>(ptX) - static_cast<int64_t>(lastHookX);
                int64_t const stepY = static_cast<int64_t>(ptY) - static_cast<int64_t>(lastHookY);
                int64_t const maxStep = (std::max)(std::llabs(stepX), std::llabs(stepY));
                int64_t const absJumpLimit = (std::min)(
                    static_cast<int64_t>(kDefaultAbsWarpJumpDist),
                    static_cast<int64_t>(rearmDist));

                int64_t const stepParallel = isVerticalSeam ? stepY : stepX;
                int64_t const stepPerp = isVerticalSeam ? stepX : stepY;
                int64_t const ptPerp = isVerticalSeam ? static_cast<int64_t>(ptX) : static_cast<int64_t>(ptY);
                int64_t const lastPerp = isVerticalSeam ? static_cast<int64_t>(lastHookX) : static_cast<int64_t>(lastHookY);
                int64_t const absPar = std::llabs(stepParallel);
                int64_t const absPerp = std::llabs(stepPerp);

                bool const crossedBoundary =
                    (lastPerp <= exitBoundary && ptPerp >= exitBoundary)
                    || (lastPerp >= exitBoundary && ptPerp <= exitBoundary);
                bool const nearInternalBoundary =
                    hasSeamContext && isInternalLocalSeam
                    && (crossedBoundary
                        || std::llabs(ptPerp - exitBoundary) <= kInternalSeamNearBoundaryPx
                        || std::llabs(lastPerp - exitBoundary) <= kInternalSeamNearBoundaryPx);

                bool const isParallelWarp =
                    hasSeamContext
                    && maxDist > kAbsAnchorSnapRadiusPx
                    && absPerp <= absJumpLimit
                    && ((nearInternalBoundary && absPar >= 32 && absPar > 3 * absPerp + 12)
                        || (absPar >= 48 && absPar > 3 * absPerp + 16));
                if (isParallelWarp)
                {
                    lastHookX = ptX;
                    lastHookY = ptY;
                    hasLastHookPt = true;
                    lastFilterReason = ParkSnapFilterReason::AbsSeamParallelWarpSuppressed;
                    return isVerticalSeam
                        ? std::pair<int32_t, int32_t>{ static_cast<int32_t>(stepX), 0 }
                        : std::pair<int32_t, int32_t>{ 0, static_cast<int32_t>(stepY) };
                }

                if (maxStep > absJumpLimit
                    || (maxDist <= static_cast<int64_t>(kAbsAnchorSnapRadiusPx)
                        && maxStep >= static_cast<int64_t>(kAbsAnchorSnapJumpPx)))
                {
                    // 同步基线并吞掉 parkWarp / 跨屏瞬移大跳
                    lastHookX = ptX;
                    lastHookY = ptY;
                    hasLastHookPt = true;
                    lastFilterReason = ParkSnapFilterReason::AbsWarpJumpSuppressed;
                    return { 0, 0 };
                }
                lastHookX = ptX;
                lastHookY = ptY;
                hasLastHookPt = true;
                return { static_cast<int32_t>(stepX), static_cast<int32_t>(stepY) };
            }

            int64_t effectiveSnapDist = static_cast<int64_t>(maxSnapDist);
            if (hasInitialPt && maxSnapDist > 32)
            {
                int64_t const initDistX = std::llabs(static_cast<int64_t>(initialX) - static_cast<int64_t>(anchorX));
                int64_t const initDistY = std::llabs(static_cast<int64_t>(initialY) - static_cast<int64_t>(anchorY));
                int64_t const initMaxDist = (std::max)(initDistX, initDistY);
                if (initMaxDist > 64)
                {
                    effectiveSnapDist = (std::min)(effectiveSnapDist, (std::max<int64_t>)(32, initMaxDist / 2));
                }
                else
                {
                    effectiveSnapDist = 32;
                }
            }

            if (awaitingParkSnap)
            {
                if (maxDist > effectiveSnapDist)
                {
                    if (!hasLastHookPt)
                    {
                        lastHookX = ptX;
                        lastHookY = ptY;
                        hasLastHookPt = true;
                        lastFilterReason = ParkSnapFilterReason::StationaryPreParkInit;
                        return { 0, 0 };
                    }
                    int64_t const stepX = static_cast<int64_t>(ptX) - static_cast<int64_t>(lastHookX);
                    int64_t const stepY = static_cast<int64_t>(ptY) - static_cast<int64_t>(lastHookY);
                    int64_t const maxStep = (std::max)(std::llabs(stepX), std::llabs(stepY));
                    if (maxStep > static_cast<int64_t>(rearmDist))
                    {
                        // 静止态内核光标并未移动：丢弃超限尖峰且绝不覆写 lastHookX/Y，避免污染后续帧基线
                        lastFilterReason = ParkSnapFilterReason::StationaryPreParkSpike;
                        return { 0, 0 };
                    }
                    return { static_cast<int32_t>(stepX), static_cast<int32_t>(stepY) };
                }
            }
            else if (maxDist > static_cast<int64_t>(rearmDist))
            {
                // 已确认固定停泊锚点下的极端离群伪帧（>rearmDist）：单帧静默丢弃，不重入 awaitingParkSnap 污染后续减速帧
                lastFilterReason = ParkSnapFilterReason::StationaryParkedOutlier;
                return { 0, 0 };
            }
            MarkParked();
            return {
                static_cast<int32_t>(static_cast<int64_t>(ptX) - static_cast<int64_t>(anchorX)),
                static_cast<int32_t>(static_cast<int64_t>(ptY) - static_cast<int64_t>(anchorY))
            };
        }
    };

    inline constexpr uint64_t kDefaultReturnWarpFenceTimeoutMs = 50ULL;

    // 跨线程无锁返屏绝对落位围栏（零 Win32 依赖，支持 macOS clang++ / Windows MSVC C++20 直接单测）：
    // - 严格单调递增 64 位序号（Reset 仅推进 ackedSeq 追平 pendingSeq，绝不清零回退 pendingSeq，免疫 ABA 与迟到旧 Ack）；
    // - Arm 先以 release 写入 armedAtMs，再以 acq_rel 递增 pendingSeq，杜绝并发读取看到新序号配旧时间戳的伪超时；
    // - ShouldBlockHardwareMove 在 >= timeoutMs 时通过 CAS max(ackedSeq, pending) 自动超时自愈，绝不永久吞鼠。
    class ReturnWarpFence
    {
    public:
        static constexpr uint64_t kDefaultTimeoutMs = kDefaultReturnWarpFenceTimeoutMs;

        ReturnWarpFence() noexcept = default;
        ReturnWarpFence(ReturnWarpFence const&) = delete;
        ReturnWarpFence& operator=(ReturnWarpFence const&) = delete;

        uint64_t Arm(uint64_t nowMs, uint64_t timeoutMs = kDefaultTimeoutMs) noexcept
        {
            uint64_t const effTimeout = (timeoutMs > 0ULL) ? timeoutMs : 1ULL;
            m_timeoutMs.store(effTimeout, std::memory_order_relaxed);
            m_armedAtMs.store(nowMs, std::memory_order_release);
            return m_pendingSeq.fetch_add(1ULL, std::memory_order_acq_rel) + 1ULL;
        }

        void Ack(uint64_t seq) noexcept
        {
            if (seq == 0ULL)
            {
                return;
            }
            uint64_t cur = m_ackedSeq.load(std::memory_order_relaxed);
            while (seq > cur
                && !m_ackedSeq.compare_exchange_weak(
                    cur, seq, std::memory_order_release, std::memory_order_relaxed))
            {
            }
        }

        void Reset() noexcept
        {
            uint64_t const pending = m_pendingSeq.load(std::memory_order_acquire);
            Ack(pending);
        }

        // 仅在 Engine::Start 冷启动无并发线程时调用，完整归零计数器
        void ResetAllForColdStart() noexcept
        {
            m_pendingSeq.store(0ULL, std::memory_order_relaxed);
            m_ackedSeq.store(0ULL, std::memory_order_relaxed);
            m_armedAtMs.store(0ULL, std::memory_order_relaxed);
            m_timeoutMs.store(kDefaultTimeoutMs, std::memory_order_relaxed);
        }

        bool IsPending() const noexcept
        {
            uint64_t const pending = m_pendingSeq.load(std::memory_order_acquire);
            uint64_t const acked = m_ackedSeq.load(std::memory_order_acquire);
            return acked < pending;
        }

        bool ShouldBlockHardwareMove(uint64_t nowMs, bool* outAutoHealedTimeout = nullptr) noexcept
        {
            if (outAutoHealedTimeout != nullptr)
            {
                *outAutoHealedTimeout = false;
            }
            uint64_t const pending = m_pendingSeq.load(std::memory_order_acquire);
            uint64_t const acked = m_ackedSeq.load(std::memory_order_acquire);
            if (acked >= pending)
            {
                return false;
            }
            uint64_t const armedAt = m_armedAtMs.load(std::memory_order_acquire);
            uint64_t const timeout = m_timeoutMs.load(std::memory_order_relaxed);
            if (nowMs >= armedAt && (nowMs - armedAt) >= timeout)
            {
                Ack(pending);
                if (outAutoHealedTimeout != nullptr)
                {
                    *outAutoHealedTimeout = true;
                }
                return false;
            }
            return true;
        }

        uint64_t PendingSeq() const noexcept { return m_pendingSeq.load(std::memory_order_acquire); }
        uint64_t AckedSeq() const noexcept { return m_ackedSeq.load(std::memory_order_acquire); }

    private:
        std::atomic<uint64_t> m_pendingSeq{ 0ULL };
        std::atomic<uint64_t> m_ackedSeq{ 0ULL };
        std::atomic<uint64_t> m_armedAtMs{ 0ULL };
        std::atomic<uint64_t> m_timeoutMs{ kDefaultTimeoutMs };
    };

    // 服务模式跨出停泊落位无锁代际确认门控（零 Win32 依赖）：
    // - m_activeEpoch 仅由 workerThread（持 stateMutex）单调递增，避免旧跨出迟到 InjectAck 误确认新跨出；
    // - m_confirmedMonoUs / m_confirmedEpoch 仅由 injectThread 写入，先 relaxed 写时间再 release 发布代际。
    class ParkWarpConfirmationGate
    {
    public:
        static constexpr int32_t kDefaultTolerancePx = 4;

        struct AckEvaluation
        {
            bool epochMatched{ false };
            bool accepted{ false };
            int32_t maxErrorPx{ 0 };
        };

        ParkWarpConfirmationGate() noexcept = default;
        ParkWarpConfirmationGate(ParkWarpConfirmationGate const&) = delete;
        ParkWarpConfirmationGate& operator=(ParkWarpConfirmationGate const&) = delete;

        uint64_t BeginNewPark() noexcept
        {
            return m_activeEpoch.fetch_add(1ULL, std::memory_order_acq_rel) + 1ULL;
        }

        void Reset() noexcept
        {
            m_activeEpoch.fetch_add(1ULL, std::memory_order_acq_rel);
        }

        void ResetAllForColdStart() noexcept
        {
            m_activeEpoch.store(0ULL, std::memory_order_relaxed);
            m_confirmedEpoch.store(0ULL, std::memory_order_relaxed);
            m_confirmedMonoUs.store(0LL, std::memory_order_relaxed);
        }

        uint64_t ActiveEpoch() const noexcept
        {
            return m_activeEpoch.load(std::memory_order_acquire);
        }

        AckEvaluation TryConfirmFromAck(
            uint64_t warpEpoch,
            bool cursorOk,
            int32_t cursorX,
            int32_t cursorY,
            int32_t targetX,
            int32_t targetY,
            int64_t ackMonoUs,
            int32_t tolerancePx = kDefaultTolerancePx) noexcept
        {
            AckEvaluation eval{};
            if (warpEpoch == 0ULL || warpEpoch != m_activeEpoch.load(std::memory_order_acquire))
            {
                return eval;
            }
            eval.epochMatched = true;
            if (!cursorOk || ackMonoUs <= 0LL)
            {
                return eval;
            }
            int64_t const errX = std::llabs(static_cast<int64_t>(cursorX) - static_cast<int64_t>(targetX));
            int64_t const errY = std::llabs(static_cast<int64_t>(cursorY) - static_cast<int64_t>(targetY));
            int64_t const maxErr = (std::max)(errX, errY);
            eval.maxErrorPx = static_cast<int32_t>((std::min<int64_t>)(maxErr, INT32_MAX));
            int64_t const effTol = (tolerancePx >= 0) ? static_cast<int64_t>(tolerancePx) : 0LL;
            if (maxErr > effTol)
            {
                return eval;
            }
            m_confirmedMonoUs.store(ackMonoUs, std::memory_order_relaxed);
            m_confirmedEpoch.store(warpEpoch, std::memory_order_release);
            eval.accepted = true;
            return eval;
        }

        bool ShouldMarkParkedOnRelMove(
            uint64_t expectedEpoch,
            bool microsecondTimestamps,
            uint64_t eventTimestampUs) const noexcept
        {
            if (!microsecondTimestamps || expectedEpoch == 0ULL)
            {
                return false;
            }
            if (m_confirmedEpoch.load(std::memory_order_acquire) != expectedEpoch)
            {
                return false;
            }
            int64_t const confirmedUs = m_confirmedMonoUs.load(std::memory_order_relaxed);
            if (confirmedUs <= 0LL)
            {
                return false;
            }
            return eventTimestampUs >= static_cast<uint64_t>(confirmedUs);
        }

    private:
        std::atomic<uint64_t> m_activeEpoch{ 0ULL };
        std::atomic<uint64_t> m_confirmedEpoch{ 0ULL };
        std::atomic<int64_t> m_confirmedMonoUs{ 0LL };
    };

    // 返屏绝对落位完成后的同域 QPC 微秒时标门控：拦截仍在管道中的落位前陈旧 MouseMoveAbs，
    // 收到首帧 >= completedMonoUs 事件或超过 50ms / 遇时钟回退立即 CAS 清零，绝不误吞新帧。
    class ReturnWarpTimestampGate
    {
    public:
        static constexpr int64_t kMaxGateDurationUs = 50'000LL;

        ReturnWarpTimestampGate() noexcept = default;
        ReturnWarpTimestampGate(ReturnWarpTimestampGate const&) = delete;
        ReturnWarpTimestampGate& operator=(ReturnWarpTimestampGate const&) = delete;

        void Reset() noexcept
        {
            m_completedMonoUs.store(0LL, std::memory_order_release);
        }

        void RecordWarpCompleted(
            uint64_t completedSeq,
            uint64_t latestPendingSeq,
            int64_t completedMonoUs) noexcept
        {
            if (completedSeq == 0ULL || completedSeq < latestPendingSeq || completedMonoUs <= 0LL)
            {
                return;
            }
            int64_t cur = m_completedMonoUs.load(std::memory_order_relaxed);
            while (completedMonoUs > cur
                && !m_completedMonoUs.compare_exchange_weak(
                    cur, completedMonoUs, std::memory_order_release, std::memory_order_relaxed))
            {
            }
        }

        bool ShouldDropStalePreWarpAbsMove(
            bool microsecondTimestamps,
            uint64_t eventTimestampUs,
            int64_t nowMonoUs) noexcept
        {
            int64_t cutoff = m_completedMonoUs.load(std::memory_order_acquire);
            if (cutoff <= 0LL)
            {
                return false;
            }
            if (nowMonoUs < cutoff || (nowMonoUs - cutoff) >= kMaxGateDurationUs)
            {
                (void)m_completedMonoUs.compare_exchange_strong(
                    cutoff, 0LL, std::memory_order_acq_rel, std::memory_order_relaxed);
                return false;
            }
            if (!microsecondTimestamps)
            {
                return false;
            }
            if (eventTimestampUs >= static_cast<uint64_t>(cutoff))
            {
                (void)m_completedMonoUs.compare_exchange_strong(
                    cutoff, 0LL, std::memory_order_acq_rel, std::memory_order_relaxed);
                return false;
            }
            return true;
        }

        int64_t CutoffMonoUs() const noexcept
        {
            return m_completedMonoUs.load(std::memory_order_acquire);
        }

    private:
        std::atomic<int64_t> m_completedMonoUs{ 0LL };
    };

    enum class RelayedLocalMoveGateDecision : uint8_t
    {
        Allow = 0,
        DropStaleRelInLocalState = 1,
        DropPendingReturnWarpFence = 2,
        DropPreReturnWarpTimestamp = 3,
    };

    inline RelayedLocalMoveGateDecision EvaluateRelayedLocalMoveGate(
        bool inPooledRemoteFocus,
        bool isRelMove,
        bool microsecondTimestamps,
        uint64_t eventTimestampUs,
        uint64_t nowMs,
        int64_t nowMonoUs,
        ReturnWarpFence& fence,
        ReturnWarpTimestampGate& tsGate,
        bool* outFenceTimedOut = nullptr) noexcept
    {
        if (outFenceTimedOut != nullptr)
        {
            *outFenceTimedOut = false;
        }
        if (inPooledRemoteFocus)
        {
            return RelayedLocalMoveGateDecision::Allow;
        }
        if (isRelMove)
        {
            return RelayedLocalMoveGateDecision::DropStaleRelInLocalState;
        }
        if (fence.ShouldBlockHardwareMove(nowMs, outFenceTimedOut))
        {
            return RelayedLocalMoveGateDecision::DropPendingReturnWarpFence;
        }
        if (tsGate.ShouldDropStalePreWarpAbsMove(microsecondTimestamps, eventTimestampUs, nowMonoUs))
        {
            return RelayedLocalMoveGateDecision::DropPreReturnWarpTimestamp;
        }
        return RelayedLocalMoveGateDecision::Allow;
    }

    // 返屏绝对落位自愈重试与 OS 合法边界钳位豁免纯决策器（零 Win32 依赖）
    struct ScreenClampBoundsI32
    {
        bool hasVirtualScreen{ false };
        int32_t virtLeft{ 0 };
        int32_t virtTop{ 0 };
        int32_t virtRight{ 0 };
        int32_t virtBottom{ 0 };
        bool pointInAnyMonitor{ true };
        bool hasNearestMonitor{ false };
        int32_t monLeft{ 0 };
        int32_t monTop{ 0 };
        int32_t monRight{ 0 };
        int32_t monBottom{ 0 };
    };

    inline std::pair<int32_t, int32_t> ComputeExpectedOsClampedWarpTarget(
        int32_t targetX,
        int32_t targetY,
        ScreenClampBoundsI32 const& bounds) noexcept
    {
        int32_t clampedX = targetX;
        int32_t clampedY = targetY;
        if (bounds.hasVirtualScreen && bounds.virtRight > bounds.virtLeft && bounds.virtBottom > bounds.virtTop)
        {
            clampedX = std::clamp<int32_t>(clampedX, bounds.virtLeft, bounds.virtRight - 1);
            clampedY = std::clamp<int32_t>(clampedY, bounds.virtTop, bounds.virtBottom - 1);
        }
        if (!bounds.pointInAnyMonitor
            && bounds.hasNearestMonitor
            && bounds.monRight > bounds.monLeft
            && bounds.monBottom > bounds.monTop)
        {
            clampedX = std::clamp<int32_t>(clampedX, bounds.monLeft, bounds.monRight - 1);
            clampedY = std::clamp<int32_t>(clampedY, bounds.monTop, bounds.monBottom - 1);
        }
        return { clampedX, clampedY };
    }

    struct ReturnWarpRetryConfig
    {
        int32_t tolerancePx{ 8 };
        uint32_t maxRetries{ 2u };
        uint64_t retryBackoffUs{ 2'000ULL };
        uint64_t maxTotalElapsedUs{ 12'000ULL };
    };

    enum class ReturnWarpRetryStopReason : uint8_t
    {
        Retry = 0,
        EngineStoppingOrLeftState = 1,
        ServiceOrSampleUnavailable = 2,
        LandedWithinTolerance = 3,
        LandedAtOsClampBound = 4,
        MaxRetriesReached = 5,
        TotalBudgetExceeded = 6,
    };

    inline constexpr char const* ReturnWarpRetryStopReasonLabel(ReturnWarpRetryStopReason r) noexcept
    {
        switch (r)
        {
        case ReturnWarpRetryStopReason::Retry:                      return "retry";
        case ReturnWarpRetryStopReason::EngineStoppingOrLeftState:  return "stopping_or_left_state";
        case ReturnWarpRetryStopReason::ServiceOrSampleUnavailable: return "sample_unavailable";
        case ReturnWarpRetryStopReason::LandedWithinTolerance:      return "landed_within_tol";
        case ReturnWarpRetryStopReason::LandedAtOsClampBound:       return "landed_at_os_clamp";
        case ReturnWarpRetryStopReason::MaxRetriesReached:          return "max_retries";
        case ReturnWarpRetryStopReason::TotalBudgetExceeded:        return "budget_exceeded";
        }
        return "unknown";
    }

    struct ReturnWarpRetryDecision
    {
        bool shouldRetry{ false };
        ReturnWarpRetryStopReason reason{ ReturnWarpRetryStopReason::LandedWithinTolerance };
        int32_t targetErrorPx{ 0 };
        int32_t clampedErrorPx{ 0 };
        int32_t expectedClampedX{ 0 };
        int32_t expectedClampedY{ 0 };
    };

    inline ReturnWarpRetryDecision EvaluateReturnWarpRetry(
        bool engineStopping,
        bool stillInReceivableLocalFocus,
        bool serviceUsedAndAcked,
        bool cursorOk,
        int32_t targetX,
        int32_t targetY,
        int32_t actualX,
        int32_t actualY,
        uint32_t retriesDoneSoFar,
        uint64_t elapsedUsSoFar,
        ScreenClampBoundsI32 const& bounds = ScreenClampBoundsI32{},
        ReturnWarpRetryConfig const& cfg = ReturnWarpRetryConfig{}) noexcept
    {
        ReturnWarpRetryDecision dec{};
        dec.expectedClampedX = targetX;
        dec.expectedClampedY = targetY;

        if (engineStopping || !stillInReceivableLocalFocus)
        {
            dec.shouldRetry = false;
            dec.reason = ReturnWarpRetryStopReason::EngineStoppingOrLeftState;
            return dec;
        }
        if (!serviceUsedAndAcked || !cursorOk)
        {
            dec.shouldRetry = false;
            dec.reason = ReturnWarpRetryStopReason::ServiceOrSampleUnavailable;
            return dec;
        }

        int64_t const tol = (cfg.tolerancePx >= 0) ? static_cast<int64_t>(cfg.tolerancePx) : 0LL;
        int64_t const tErrX = std::llabs(static_cast<int64_t>(actualX) - static_cast<int64_t>(targetX));
        int64_t const tErrY = std::llabs(static_cast<int64_t>(actualY) - static_cast<int64_t>(targetY));
        int64_t const tMaxErr = (std::max)(tErrX, tErrY);
        dec.targetErrorPx = static_cast<int32_t>((std::min<int64_t>)(tMaxErr, INT32_MAX));
        dec.clampedErrorPx = dec.targetErrorPx;

        if (tMaxErr <= tol)
        {
            dec.shouldRetry = false;
            dec.reason = ReturnWarpRetryStopReason::LandedWithinTolerance;
            return dec;
        }

        auto const clamped = ComputeExpectedOsClampedWarpTarget(targetX, targetY, bounds);
        dec.expectedClampedX = clamped.first;
        dec.expectedClampedY = clamped.second;
        int64_t const cErrX = std::llabs(static_cast<int64_t>(actualX) - static_cast<int64_t>(clamped.first));
        int64_t const cErrY = std::llabs(static_cast<int64_t>(actualY) - static_cast<int64_t>(clamped.second));
        int64_t const cMaxErr = (std::max)(cErrX, cErrY);
        dec.clampedErrorPx = static_cast<int32_t>((std::min<int64_t>)(cMaxErr, INT32_MAX));

        if ((clamped.first != targetX || clamped.second != targetY) && cMaxErr <= tol)
        {
            dec.shouldRetry = false;
            dec.reason = ReturnWarpRetryStopReason::LandedAtOsClampBound;
            return dec;
        }

        if (retriesDoneSoFar >= cfg.maxRetries)
        {
            dec.shouldRetry = false;
            dec.reason = ReturnWarpRetryStopReason::MaxRetriesReached;
            return dec;
        }
        if (elapsedUsSoFar > cfg.maxTotalElapsedUs
            || (cfg.maxTotalElapsedUs - elapsedUsSoFar) < cfg.retryBackoffUs)
        {
            dec.shouldRetry = false;
            dec.reason = ReturnWarpRetryStopReason::TotalBudgetExceeded;
            return dec;
        }

        dec.shouldRetry = true;
        dec.reason = ReturnWarpRetryStopReason::Retry;
        return dec;
    }

    // 跨出首 8 帧诊断记录器（热路径 0 堆分配，第 8 帧满或提前离开 PooledRemoteFocus 时一次性格式化）
    struct CrossOutFrameSample
    {
        bool isRel{ false };
        int32_t ptX{ 0 };
        int32_t ptY{ 0 };
        int32_t anchorX{ 0 };
        int32_t anchorY{ 0 };
        int32_t dx{ 0 };
        int32_t dy{ 0 };
        bool awaitingBefore{ false };
        bool awaitingAfter{ false };
        uint32_t dtMs{ 0u };
    };

    struct CrossOutFrameRecorder
    {
        static constexpr size_t kMaxFrames = 8u;

        bool active{ false };
        bool flushed{ false };
        uint32_t sessionId{ 0u };
        uint64_t armedAtMs{ 0ULL };
        size_t count{ 0u };
        std::array<CrossOutFrameSample, kMaxFrames> frames{};

        void Reset() noexcept
        {
            active = false;
            flushed = false;
            sessionId = 0u;
            armedAtMs = 0ULL;
            count = 0u;
        }

        void Arm(uint32_t sid, uint64_t nowMs) noexcept
        {
            active = true;
            flushed = false;
            sessionId = sid;
            armedAtMs = nowMs;
            count = 0u;
        }

        bool HasUnflushedSamples() const noexcept
        {
            return count > 0u && !flushed;
        }

        bool RecordFrame(
            bool isRel,
            int32_t ptX,
            int32_t ptY,
            int32_t anchorX,
            int32_t anchorY,
            int32_t dx,
            int32_t dy,
            bool awaitingBefore,
            bool awaitingAfter,
            uint64_t nowMs) noexcept
        {
            if (!active)
            {
                return false;
            }
            if (count >= kMaxFrames)
            {
                active = false;
                return false;
            }
            uint64_t const rawDt = (nowMs >= armedAtMs) ? (nowMs - armedAtMs) : 0ULL;
            CrossOutFrameSample& s = frames[count++];
            s.isRel = isRel;
            s.ptX = ptX;
            s.ptY = ptY;
            s.anchorX = anchorX;
            s.anchorY = anchorY;
            s.dx = dx;
            s.dy = dy;
            s.awaitingBefore = awaitingBefore;
            s.awaitingAfter = awaitingAfter;
            s.dtMs = static_cast<uint32_t>((std::min<uint64_t>)(rawDt, UINT32_MAX));
            if (count >= kMaxFrames)
            {
                active = false;
                return true;
            }
            return false;
        }

        std::string FormatAndMarkFlushed(char const* src)
        {
            active = false;
            flushed = true;
            if (count == 0u)
            {
                return {};
            }
            std::string out;
            out.reserve(96u + count * 96u);
            out += "[KVM-CROSS-OUT-FRAMES] sid=#";
            out += std::to_string(sessionId);
            out += " src=";
            out += (src != nullptr ? src : "unknown");
            out += " n=";
            out += std::to_string(count);
            for (size_t i = 0u; i < count; ++i)
            {
                CrossOutFrameSample const& s = frames[i];
                out += " | #";
                out += std::to_string(i);
                out += " kind=";
                out += (s.isRel ? "rel" : "abs");
                out += " pt=(";
                out += std::to_string(s.ptX);
                out += ",";
                out += std::to_string(s.ptY);
                out += ") anchor=(";
                out += std::to_string(s.anchorX);
                out += ",";
                out += std::to_string(s.anchorY);
                out += ") dx=";
                out += std::to_string(s.dx);
                out += " dy=";
                out += std::to_string(s.dy);
                out += " awaiting=";
                out += (s.awaitingBefore ? "1" : "0");
                out += "->";
                out += (s.awaitingAfter ? "1" : "0");
                out += " dtMs=";
                out += std::to_string(s.dtMs);
            }
            return out;
        }
    };

    inline KvmControlSyncMessage MakeEmergencyReclaimMessage(
        uint32_t sessionId,
        std::string reason = {},
        int64_t epochMs = 0,
        std::optional<int> kvmSymVer = std::nullopt,
        std::optional<std::string> writerHostId = std::nullopt,
        std::optional<std::string> initiatorHostId = std::nullopt,
        std::optional<std::string> initiatorOs = std::nullopt,
        std::optional<std::vector<std::string>> cancelledItems = std::nullopt)
    {
        KvmControlSyncMessage msg{};
        msg.sessionId = sessionId;
        msg.action = "emergency_reclaim";
        msg.reason = std::move(reason);
        msg.epochMs = epochMs;
        msg.kvmSymVer = kvmSymVer;
        msg.writerHostId = std::move(writerHostId);
        msg.initiatorHostId = std::move(initiatorHostId);
        msg.initiatorOs = std::move(initiatorOs);
        msg.cancelledItems = std::move(cancelledItems);
        return msg;
    }

    inline KvmControlSyncMessage MakeCrossingModeSyncMessage(
        uint32_t sessionId,
        bool crossingActive,
        bool cursorLockedOnPeer,
        int64_t epochMs,
        std::string reason = {},
        std::optional<int> kvmSymVer = std::nullopt,
        std::optional<std::string> writerHostId = std::nullopt,
        std::optional<std::string> initiatorHostId = std::nullopt,
        std::optional<std::string> activeFocusHostId = std::nullopt,
        std::optional<std::string> leaseOwnerHostId = std::nullopt,
        std::optional<int64_t> leaseStartUnifiedTsUs = std::nullopt,
        std::optional<int64_t> senderIdleMs = std::nullopt)
    {
        KvmControlSyncMessage msg{};
        msg.sessionId = sessionId;
        msg.action = std::string(kControlActionCrossingModeSync);
        msg.crossingActive = crossingActive;
        msg.cursorLockedOnPeer = cursorLockedOnPeer;
        msg.reason = std::move(reason);
        msg.epochMs = epochMs;
        msg.kvmSymVer = kvmSymVer;
        msg.writerHostId = std::move(writerHostId);
        msg.initiatorHostId = std::move(initiatorHostId);
        msg.activeFocusHostId = std::move(activeFocusHostId);
        msg.leaseOwnerHostId = std::move(leaseOwnerHostId);
        msg.leaseStartUnifiedTsUs = leaseStartUnifiedTsUs;
        msg.senderIdleMs = senderIdleMs;
        return msg;
    }

    inline KvmControlSyncMessage MakeMotionLeaseSyncMessage(
        uint32_t sessionId,
        std::string leaseOwnerHostId,
        int64_t leaseStartUnifiedTsUs,
        int64_t epochMs = 0)
    {
        KvmControlSyncMessage msg{};
        msg.sessionId = sessionId;
        msg.action = std::string(kControlActionMotionLeaseSync);
        msg.epochMs = epochMs;
        msg.kvmSymVer = PeerProtocol::kKvmSymmetricProtocolVersion;
        msg.leaseOwnerHostId = std::move(leaseOwnerHostId);
        msg.leaseStartUnifiedTsUs = leaseStartUnifiedTsUs;
        return msg;
    }

    inline KvmControlSyncMessage MakeCrossingModeRejectMessage(
        uint32_t sessionId,
        std::string reason,
        int64_t epochMs,
        std::optional<int> kvmSymVer = std::nullopt,
        std::optional<std::string> writerHostId = std::nullopt)
    {
        KvmControlSyncMessage msg{};
        msg.sessionId = sessionId;
        msg.action = std::string(kControlActionCrossingModeReject);
        msg.crossingActive = false;
        msg.cursorLockedOnPeer = false;
        msg.reason = std::move(reason);
        msg.epochMs = epochMs;
        msg.kvmSymVer = kvmSymVer;
        msg.writerHostId = std::move(writerHostId);
        return msg;
    }

    inline KvmControlSyncMessage MakePollingRateSyncMessage(
        uint32_t sessionId,
        int pollingHz,
        int64_t epochMs)
    {
        KvmControlSyncMessage msg{};
        msg.sessionId = sessionId;
        msg.action = std::string(kControlActionPollingRateSync);
        msg.epochMs = epochMs;
        msg.pollingHz = pollingHz;
        return msg;
    }

    inline constexpr bool IsValidPollingRateHz(int hz) noexcept
    {
        return hz == 250 || hz == 500 || hz == 1000;
    }

    inline std::string SerializeKvmCrossEnter(KvmCrossEnterMessage const& msg)
    {
        PeerProtocol::Json::Object obj;
        obj["sessionId"] = static_cast<int64_t>(msg.sessionId);
        obj["fromHostId"] = msg.fromHostId;
        obj["targetDisplayKey"] = msg.targetDisplayKey;
        obj["entryX"] = msg.entryX;
        obj["entryY"] = msg.entryY;
        obj["swapCmdCtrl"] = msg.swapCmdCtrl;
        obj["tsMs"] = msg.tsMs;
        if (msg.unifiedTsUs.has_value()) obj["unifiedTsUs"] = *msg.unifiedTsUs;
        if (msg.leaseOwnerHostId.has_value()) obj["leaseOwnerHostId"] = *msg.leaseOwnerHostId;
        if (msg.heldButtonsMask.has_value()) obj["heldButtonsMask"] = static_cast<int64_t>(*msg.heldButtonsMask);
        if (msg.prevSessionId.has_value() && *msg.prevSessionId != 0u) obj["prevSessionId"] = static_cast<int64_t>(*msg.prevSessionId);
        return PeerProtocol::Json::Stringify(PeerProtocol::Json::Value(std::move(obj)));
    }

    inline std::optional<KvmCrossEnterMessage> ParseKvmCrossEnter(std::string_view json)
    {
        auto root = PeerProtocol::Json::Parse(json);
        if (!root || !root->IsObject()) return std::nullopt;
        KvmCrossEnterMessage msg{};
        if (auto const* p = root->Get("sessionId")) msg.sessionId = static_cast<uint32_t>(p->AsInt64());
        if (auto const* p = root->Get("fromHostId")) msg.fromHostId = p->AsString();
        if (auto const* p = root->Get("targetDisplayKey")) msg.targetDisplayKey = p->AsString();
        if (auto const* p = root->Get("entryX")) msg.entryX = p->AsDouble();
        if (auto const* p = root->Get("entryY")) msg.entryY = p->AsDouble();
        if (auto const* p = root->Get("swapCmdCtrl")) msg.swapCmdCtrl = p->AsBool(true);
        if (auto const* p = root->Get("tsMs")) msg.tsMs = p->AsInt64();
        if (auto const* p = root->Get("unifiedTsUs"); p && p->IsNumber()) msg.unifiedTsUs = p->AsInt64();
        if (auto const* p = root->Get("leaseOwnerHostId"); p && p->IsString()) msg.leaseOwnerHostId = p->AsString();
        if (auto const* p = root->Get("heldButtonsMask"); p && p->IsNumber())
        {
            msg.heldButtonsMask = static_cast<uint8_t>(std::clamp<int64_t>(p->AsInt64(0), 0, 255));
        }
        if (auto const* p = root->Get("prevSessionId"); p && p->IsNumber())
        {
            int64_t const prevSid = p->AsInt64(0);
            if (prevSid > 0)
            {
                msg.prevSessionId = static_cast<uint32_t>(prevSid);
            }
        }
        if (msg.sessionId == 0) return std::nullopt;
        return msg;
    }

    inline std::string SerializeKvmCrossLeave(KvmCrossLeaveMessage const& msg)
    {
        PeerProtocol::Json::Object obj;
        obj["sessionId"] = static_cast<int64_t>(msg.sessionId);
        obj["returnDisplayKey"] = msg.returnDisplayKey;
        obj["returnX"] = msg.returnX;
        obj["returnY"] = msg.returnY;
        obj["reason"] = msg.reason;
        if (msg.unifiedTsUs.has_value()) obj["unifiedTsUs"] = *msg.unifiedTsUs;
        if (msg.leaseOwnerHostId.has_value()) obj["leaseOwnerHostId"] = *msg.leaseOwnerHostId;
        if (msg.heldButtonsMask.has_value()) obj["heldButtonsMask"] = static_cast<int64_t>(*msg.heldButtonsMask);
        return PeerProtocol::Json::Stringify(PeerProtocol::Json::Value(std::move(obj)));
    }

    inline std::optional<KvmCrossLeaveMessage> ParseKvmCrossLeave(std::string_view json)
    {
        auto root = PeerProtocol::Json::Parse(json);
        if (!root || !root->IsObject()) return std::nullopt;
        KvmCrossLeaveMessage msg{};
        if (auto const* p = root->Get("sessionId")) msg.sessionId = static_cast<uint32_t>(p->AsInt64());
        if (auto const* p = root->Get("returnDisplayKey")) msg.returnDisplayKey = p->AsString();
        if (auto const* p = root->Get("returnX")) msg.returnX = p->AsDouble();
        if (auto const* p = root->Get("returnY")) msg.returnY = p->AsDouble();
        if (auto const* p = root->Get("reason")) msg.reason = p->AsString("edge_return");
        if (auto const* p = root->Get("unifiedTsUs"); p && p->IsNumber()) msg.unifiedTsUs = p->AsInt64();
        if (auto const* p = root->Get("leaseOwnerHostId"); p && p->IsString()) msg.leaseOwnerHostId = p->AsString();
        if (auto const* p = root->Get("heldButtonsMask"); p && p->IsNumber())
        {
            msg.heldButtonsMask = static_cast<uint8_t>(std::clamp<int64_t>(p->AsInt64(0), 0, 255));
        }
        return msg;
    }

    inline std::string SerializeKvmKeyUpSweep(KvmKeyUpSweepMessage const& msg)
    {
        PeerProtocol::Json::Object obj;
        obj["sessionId"] = static_cast<int64_t>(msg.sessionId);
        obj["reason"] = msg.reason;
        return PeerProtocol::Json::Stringify(PeerProtocol::Json::Value(std::move(obj)));
    }

    inline std::optional<KvmKeyUpSweepMessage> ParseKvmKeyUpSweep(std::string_view json)
    {
        auto root = PeerProtocol::Json::Parse(json);
        if (!root || !root->IsObject()) return std::nullopt;
        KvmKeyUpSweepMessage msg{};
        if (auto const* p = root->Get("sessionId")) msg.sessionId = static_cast<uint32_t>(p->AsInt64());
        if (auto const* p = root->Get("reason")) msg.reason = p->AsString("transition");
        return msg;
    }

    inline std::string SerializeKvmControlSync(KvmControlSyncMessage const& msg)
    {
        PeerProtocol::Json::Object obj;
        obj["sessionId"] = static_cast<int64_t>(msg.sessionId);
        obj["action"] = msg.action;
        obj["targetDisplayKey"] = msg.targetDisplayKey;
        // 可选字段：仅当非空/非 0（或 role_sync）时写入，保持对旧版对端的向后兼容
        if (!msg.controllerHostId.empty() || msg.action == kControlActionRoleSync)
        {
            obj["controllerHostId"] = msg.controllerHostId;
        }
        if (msg.roleUpdatedAtMs != 0 || msg.action == kControlActionRoleSync)
        {
            obj["roleUpdatedAtMs"] = msg.roleUpdatedAtMs;
        }
        bool const isCrossingAction = (msg.action == kControlActionCrossingModeSync
            || msg.action == kControlActionCrossingModeReject);
        if (msg.crossingActive.has_value())
        {
            obj["crossingActive"] = *msg.crossingActive;
        }
        if (msg.cursorLockedOnPeer.has_value())
        {
            obj["cursorLockedOnPeer"] = *msg.cursorLockedOnPeer;
        }
        if (!msg.reason.empty())
        {
            obj["reason"] = msg.reason;
        }
        if (msg.epochMs != 0 || isCrossingAction || msg.action == kControlActionPollingRateSync)
        {
            obj["epochMs"] = msg.epochMs;
        }
        if (msg.pollingHz > 0)
        {
            obj["pollingHz"] = static_cast<int64_t>(msg.pollingHz);
        }
        if (msg.kvmSymVer.has_value())
        {
            obj["kvmSymVer"] = static_cast<int64_t>(*msg.kvmSymVer);
        }
        if (msg.writerHostId.has_value())
        {
            obj["writerHostId"] = *msg.writerHostId;
        }
        if (msg.initiatorHostId.has_value())
        {
            obj["initiatorHostId"] = *msg.initiatorHostId;
        }
        if (msg.activeFocusHostId.has_value())
        {
            obj["activeFocusHostId"] = *msg.activeFocusHostId;
        }
        if (msg.leaseOwnerHostId.has_value())
        {
            obj["leaseOwnerHostId"] = *msg.leaseOwnerHostId;
        }
        if (msg.leaseStartUnifiedTsUs.has_value())
        {
            obj["leaseStartUnifiedTsUs"] = *msg.leaseStartUnifiedTsUs;
        }
        if (msg.initiatorOs.has_value())
        {
            obj["initiatorOs"] = *msg.initiatorOs;
        }
        if (msg.cancelledItems.has_value())
        {
            PeerProtocol::Json::Array items;
            items.reserve(msg.cancelledItems->size());
            for (auto const& item : *msg.cancelledItems)
            {
                items.emplace_back(item);
            }
            obj["cancelledItems"] = std::move(items);
        }
        if (msg.senderIdleMs.has_value())
        {
            obj["senderIdleMs"] = *msg.senderIdleMs;
        }
        return PeerProtocol::Json::Stringify(PeerProtocol::Json::Value(std::move(obj)));
    }

    inline std::optional<KvmControlSyncMessage> ParseKvmControlSync(std::string_view json)
    {
        auto root = PeerProtocol::Json::Parse(json);
        if (!root || !root->IsObject()) return std::nullopt;
        KvmControlSyncMessage msg{};
        if (auto const* p = root->Get("sessionId")) msg.sessionId = static_cast<uint32_t>(p->AsInt64());
        if (auto const* p = root->Get("action")) msg.action = p->AsString();
        if (auto const* p = root->Get("targetDisplayKey")) msg.targetDisplayKey = p->AsString();
        if (auto const* p = root->Get("controllerHostId")) msg.controllerHostId = p->AsString();
        if (auto const* p = root->Get("roleUpdatedAtMs")) msg.roleUpdatedAtMs = p->AsInt64(0);
        if (auto const* p = root->Get("crossingActive"))
        {
            if (p->IsBool()) msg.crossingActive = p->AsBool(false);
        }
        if (auto const* p = root->Get("cursorLockedOnPeer"))
        {
            if (p->IsBool()) msg.cursorLockedOnPeer = p->AsBool(false);
        }
        if (auto const* p = root->Get("reason"))
        {
            if (p->IsString()) msg.reason = p->AsString();
        }
        if (auto const* p = root->Get("epochMs"))
        {
            msg.epochMs = p->AsInt64(0);
        }
        if (auto const* p = root->Get("pollingHz"))
        {
            msg.pollingHz = static_cast<int>(p->AsInt64(0));
        }
        if (auto const* p = root->Get("kvmSymVer"); p && p->IsNumber())
        {
            msg.kvmSymVer = static_cast<int>(p->AsInt64(0));
        }
        if (auto const* p = root->Get("writerHostId"); p && p->IsString())
        {
            msg.writerHostId = p->AsString();
        }
        if (auto const* p = root->Get("initiatorHostId"); p && p->IsString())
        {
            msg.initiatorHostId = p->AsString();
        }
        if (auto const* p = root->Get("activeFocusHostId"); p && p->IsString())
        {
            msg.activeFocusHostId = p->AsString();
        }
        if (auto const* p = root->Get("leaseOwnerHostId"); p && p->IsString())
        {
            msg.leaseOwnerHostId = p->AsString();
        }
        if (auto const* p = root->Get("leaseStartUnifiedTsUs"); p && p->IsNumber())
        {
            msg.leaseStartUnifiedTsUs = p->AsInt64(0);
        }
        if (auto const* p = root->Get("initiatorOs"); p && p->IsString())
        {
            msg.initiatorOs = p->AsString();
        }
        if (auto const* p = root->Get("cancelledItems"); p && p->AsArray())
        {
            std::vector<std::string> items;
            auto const* arr = p->AsArray();
            items.reserve(arr->size());
            for (auto const& item : *arr)
            {
                if (item.IsString())
                {
                    items.push_back(item.AsString());
                }
            }
            msg.cancelledItems = std::move(items);
        }
        if (auto const* p = root->Get("senderIdleMs"); p && p->IsNumber())
        {
            msg.senderIdleMs = p->AsInt64(0);
        }
        if (msg.action.empty()) return std::nullopt;
        return msg;
    }

    // =========================================================================
    // 4. Toggle 快捷键校验 / 匹配 / 格式化与配置持久化（含老配置自动迁移）
    // =========================================================================

    inline constexpr uint32_t kTriggerModCtrl = 0x01u;
    inline constexpr uint32_t kTriggerModAlt = 0x02u;
    inline constexpr uint32_t kTriggerModShift = 0x04u;
    inline constexpr uint32_t kTriggerModWin = 0x08u;
    inline constexpr uint32_t kTriggerModMask = kTriggerModCtrl | kTriggerModAlt | kTriggerModShift | kTriggerModWin;

    inline constexpr uint32_t kDefaultToggleModMask = kTriggerModCtrl | kTriggerModAlt;
    inline constexpr uint16_t kDefaultToggleVk = 0x4Bu; // VK_K ('K')

    enum class ToggleHotkeyValidationError : int
    {
        None = 0,
        EmptyKey = 1,
        ModifierOnlyKey = 2,
        BareEscapeForbidden = 3,
        MissingModifier = 4,
    };

    inline constexpr bool IsModifierVirtualKey(uint16_t vk) noexcept
    {
        return vk == 0x10u // VK_SHIFT
            || vk == 0x11u // VK_CONTROL
            || vk == 0x12u // VK_MENU (Alt)
            || vk == 0x14u // VK_CAPITAL (CapsLock)
            || vk == 0x5Bu // VK_LWIN
            || vk == 0x5Cu // VK_RWIN
            || (vk >= 0xA0u && vk <= 0xA5u); // VK_LSHIFT..VK_RMENU
    }

    inline constexpr bool IsFunctionKeyF1ToF12(uint16_t vk) noexcept
    {
        return vk >= 0x70u && vk <= 0x7Bu; // VK_F1..VK_F12
    }

    inline constexpr ToggleHotkeyValidationError ValidateToggleHotkeyDetailed(uint32_t modMask, uint16_t vk) noexcept
    {
        uint32_t const cleanMod = modMask & kTriggerModMask;
        if (vk == 0u || vk > 0xFEu)
        {
            return ToggleHotkeyValidationError::EmptyKey;
        }
        if (IsModifierVirtualKey(vk))
        {
            return ToggleHotkeyValidationError::ModifierOnlyKey;
        }
        if (vk == 0x1Bu && cleanMod == 0u) // 禁止裸 Esc，保护 3×Esc 紧急收回
        {
            return ToggleHotkeyValidationError::BareEscapeForbidden;
        }
        if (!IsFunctionKeyF1ToF12(vk) && cleanMod == 0u)
        {
            return ToggleHotkeyValidationError::MissingModifier;
        }
        return ToggleHotkeyValidationError::None;
    }

    inline constexpr bool ValidateToggleHotkey(uint32_t modMask, uint16_t vk) noexcept
    {
        return ValidateToggleHotkeyDetailed(modMask, vk) == ToggleHotkeyValidationError::None;
    }

    // 跨端统一「主控 / 被控」严格单向角色（与 macOS 端 wire contract 字节级一致）
    enum class KvmRole : int
    {
        Controller = 0, // 主控端：键鼠物理来源，挂载低级钩子并可跨出
        Controlled = 1, // 被控端：仅接收注入，零鼠标钩子（Windows 默认）
    };

    inline constexpr std::string_view KvmRoleToString(KvmRole role) noexcept
    {
        return role == KvmRole::Controller ? std::string_view{ "controller" } : std::string_view{ "controlled" };
    }

    inline KvmRole ParseKvmRole(std::string_view text, KvmRole fallback) noexcept
    {
        if (text == "controller") return KvmRole::Controller;
        if (text == "controlled") return KvmRole::Controlled;
        return fallback;
    }

    struct SoftKvmConfig
    {
        bool enabled{ true };
        uint32_t toggleModMask{ kDefaultToggleModMask };
        uint16_t toggleVk{ kDefaultToggleVk };
        bool swapCmdCtrl{ true };
        bool followFocusOnInputSwitch{ false };
        KvmRole role{ KvmRole::Controlled }; // Windows 新装 / 旧配置无该字段时默认被控
        std::string controllerHostId;        // 当前主控端 hostId；空 = 未知（对端离线时手动点了被控）
        int64_t roleUpdatedAtMs{ 0 };        // LWW UTC 毫秒时间戳；0 = 从未手动选过
        // 只用于本机接收的跨屏纵向滚动，不随输入批次发送给对端。
        bool wheelReverse{ false };
        bool trackpadReverse{ false };

        constexpr bool ShouldReverseIncomingWheel(bool continuous, bool hasModifier) const noexcept
        {
            // 保留 Ctrl + 滚轮缩放、Shift + 滚轮横移等快捷操作。
            return !hasModifier && (continuous ? trackpadReverse : wheelReverse);
        }

        constexpr bool MatchesToggleHotkey(uint32_t activeModMask, uint16_t vk) const noexcept
        {
            uint32_t const targetMod = toggleModMask & kTriggerModMask;
            if (!ValidateToggleHotkey(targetMod, toggleVk))
            {
                return false;
            }
            return (activeModMask & kTriggerModMask) == targetMod && vk == toggleVk;
        }

        bool operator==(SoftKvmConfig const&) const = default;
    };

    inline void NormalizeToggleHotkey(SoftKvmConfig& cfg) noexcept
    {
        cfg.toggleModMask &= kTriggerModMask;
        if (!ValidateToggleHotkey(cfg.toggleModMask, cfg.toggleVk))
        {
            cfg.toggleModMask = kDefaultToggleModMask;
            cfg.toggleVk = kDefaultToggleVk;
        }
    }

    inline constexpr bool MatchesToggleHotkey(
        SoftKvmConfig const& cfg,
        uint32_t activeModMask,
        uint16_t vk) noexcept
    {
        return cfg.MatchesToggleHotkey(activeModMask, vk);
    }

    inline constexpr bool MatchesToggleHotkey(
        uint32_t targetModMask,
        uint16_t targetVk,
        uint32_t activeModMask,
        uint16_t vk) noexcept
    {
        uint32_t const cleanTarget = targetModMask & kTriggerModMask;
        if (!ValidateToggleHotkey(cleanTarget, targetVk))
        {
            return false;
        }
        return (activeModMask & kTriggerModMask) == cleanTarget && vk == targetVk;
    }

    inline std::string FormatToggleHotkeyUtf8(uint32_t modMask, uint16_t vk)
    {
        uint32_t const cleanMod = modMask & kTriggerModMask;
        if (!ValidateToggleHotkey(cleanMod, vk))
        {
            return "Ctrl + Alt + K";
        }
        std::string s;
        auto append = [&s](char const* part) {
            if (!s.empty()) s += " + ";
            s += part;
        };
        if (cleanMod & kTriggerModCtrl) append("Ctrl");
        if (cleanMod & kTriggerModAlt) append("Alt");
        if (cleanMod & kTriggerModShift) append("Shift");
        if (cleanMod & kTriggerModWin) append("Win");

        if (vk >= 0x41u && vk <= 0x5Au)
        {
            char ch[2] = { static_cast<char>(vk), '\0' };
            append(ch);
        }
        else if (vk >= 0x30u && vk <= 0x39u)
        {
            char ch[2] = { static_cast<char>(vk), '\0' };
            append(ch);
        }
        else if (vk >= 0x70u && vk <= 0x87u)
        {
            std::string fk = "F" + std::to_string(vk - 0x70u + 1u);
            append(fk.c_str());
        }
        else
        {
            switch (vk)
            {
            case 0x20u: append("Space"); break;
            case 0x09u: append("Tab"); break;
            case 0x0Du: append("Enter"); break;
            case 0x08u: append("Backspace"); break;
            case 0x1Bu: append("Esc"); break;
            case 0x2Du: append("Insert"); break;
            case 0x2Eu: append("Delete"); break;
            case 0x24u: append("Home"); break;
            case 0x23u: append("End"); break;
            case 0x21u: append("PageUp"); break;
            case 0x22u: append("PageDown"); break;
            case 0x25u: append("Left"); break;
            case 0x26u: append("Up"); break;
            case 0x27u: append("Right"); break;
            case 0x28u: append("Down"); break;
            case 0xC0u: append("`"); break;
            case 0xBDu: append("-"); break;
            case 0xBBu: append("="); break;
            case 0xDBu: append("["); break;
            case 0xDDu: append("]"); break;
            case 0xDCu: append("\\"); break;
            case 0xBAu: append(";"); break;
            case 0xDEu: append("'"); break;
            case 0xBCu: append(","); break;
            case 0xBEu: append("."); break;
            case 0xBFu: append("/"); break;
            default:
            {
                char buf[16]{};
                std::snprintf(buf, sizeof(buf), "VK 0x%02X", static_cast<unsigned>(vk));
                append(buf);
                break;
            }
            }
        }
        return s;
    }

    inline std::string FormatToggleHotkeyUtf8(SoftKvmConfig const& cfg)
    {
        return FormatToggleHotkeyUtf8(cfg.toggleModMask, cfg.toggleVk);
    }

    inline std::string SerializeSoftKvmConfigJson(SoftKvmConfig const& cfg)
    {
        SoftKvmConfig normalized = cfg;
        NormalizeToggleHotkey(normalized);

        PeerProtocol::Json::Object obj;
        obj["enabled"] = normalized.enabled;
        obj["toggleModMask"] = static_cast<int64_t>(normalized.toggleModMask);
        obj["toggleVk"] = static_cast<int64_t>(normalized.toggleVk);
        obj["swapCmdCtrl"] = normalized.swapCmdCtrl;
        obj["followFocusOnInputSwitch"] = normalized.followFocusOnInputSwitch;
        obj["wheelReverse"] = normalized.wheelReverse;
        obj["trackpadReverse"] = normalized.trackpadReverse;
        obj["role"] = std::string(KvmRoleToString(normalized.role));
        obj["controllerHostId"] = normalized.controllerHostId;
        obj["roleUpdatedAtMs"] = normalized.roleUpdatedAtMs;
        return PeerProtocol::Json::Stringify(PeerProtocol::Json::Value(std::move(obj)));
    }

    inline std::optional<SoftKvmConfig> ParseSoftKvmConfigJson(std::string_view json)
    {
        auto root = PeerProtocol::Json::Parse(json);
        if (!root || !root->IsObject()) return std::nullopt;
        SoftKvmConfig cfg{};
        if (auto const* p = root->Get("enabled")) cfg.enabled = p->AsBool(true);

        // 优先读取新 Toggle 字段；历史 Hold-to-Cross 老配置（仅有 triggerPreset / customVk == 0）或非法组合自动迁移为默认 Ctrl + Alt + K
        auto const* pToggleVk = root->Get("toggleVk");
        auto const* pToggleMod = root->Get("toggleModMask");
        if (pToggleVk != nullptr)
        {
            int64_t const rawVk = pToggleVk->AsInt64(0);
            int64_t const rawMod = pToggleMod ? pToggleMod->AsInt64(0) : 0;
            uint32_t const candidateMod = (rawMod >= 0) ? (static_cast<uint32_t>(rawMod) & kTriggerModMask) : 0u;
            uint16_t const candidateVk = (rawVk > 0 && rawVk <= 0xFE) ? static_cast<uint16_t>(rawVk) : 0u;
            if (ValidateToggleHotkey(candidateMod, candidateVk))
            {
                cfg.toggleModMask = candidateMod;
                cfg.toggleVk = candidateVk;
            }
            else
            {
                cfg.toggleModMask = kDefaultToggleModMask;
                cfg.toggleVk = kDefaultToggleVk;
            }
        }
        else
        {
            cfg.toggleModMask = kDefaultToggleModMask;
            cfg.toggleVk = kDefaultToggleVk;
        }

        if (auto const* p = root->Get("swapCmdCtrl")) cfg.swapCmdCtrl = p->AsBool(true);
        if (auto const* p = root->Get("followFocusOnInputSwitch")) cfg.followFocusOnInputSwitch = p->AsBool(false);
        if (auto const* p = root->Get("wheelReverse")) cfg.wheelReverse = p->AsBool(false);
        if (auto const* p = root->Get("trackpadReverse")) cfg.trackpadReverse = p->AsBool(false);
        if (auto const* p = root->Get("role")) cfg.role = ParseKvmRole(p->AsString(), KvmRole::Controlled);
        if (auto const* p = root->Get("controllerHostId")) cfg.controllerHostId = p->AsString();
        if (auto const* p = root->Get("roleUpdatedAtMs")) cfg.roleUpdatedAtMs = p->AsInt64(0);
        NormalizeToggleHotkey(cfg);
        return cfg;
    }

    // =========================================================================
    // 4b. 确定性 LWW 角色裁决纯函数（macOS / Windows 两端对同一输入必得一致结论）
    // =========================================================================

    struct KvmRoleSyncResolution
    {
        std::string winner;                      // 裁决后的主控端 hostId
        KvmRole nextLocalRole{ KvmRole::Controlled };
        std::string nextControllerHostId;        // 本机应持久化的 controllerHostId
        int64_t nextUpdatedAtMs{ 0 };            // 本机应持久化的 roleUpdatedAtMs
        bool adoptedRemote{ false };             // 采用了对端较新的角色设置
        bool shouldEchoRoleSync{ false };        // 本机较新：需回发 role_sync 对齐对端

        bool operator==(KvmRoleSyncResolution const&) const = default;
    };

    inline KvmRoleSyncResolution ResolveKvmRoleSync(
        std::string_view localHostId,
        std::string_view localOs,
        KvmRole localRole,
        std::string_view localControllerHostId,
        int64_t localUpdatedAtMs,
        std::string_view peerHostId,
        std::string_view peerOs,
        std::string_view remoteControllerHostId,
        int64_t remoteUpdatedAtMs)
    {
        KvmRoleSyncResolution out{};

        // 本机视角的有效主控：Controller → 自己；Controlled → 已记录的主控，缺省补齐为已配对对端
        std::string localWinner;
        if (localRole == KvmRole::Controller)
        {
            localWinner = std::string(localHostId);
        }
        else if (!localControllerHostId.empty())
        {
            localWinner = std::string(localControllerHostId);
        }
        else
        {
            localWinner = std::string(peerHostId);
        }
        // 对端视角的有效主控：空 = 对端离线时手动点了被控 → 主控是本机
        std::string remoteWinner = remoteControllerHostId.empty()
            ? std::string(localHostId)
            : std::string(remoteControllerHostId);

        if (remoteUpdatedAtMs > localUpdatedAtMs)
        {
            out.winner = remoteWinner;
            out.nextUpdatedAtMs = remoteUpdatedAtMs;
            out.adoptedRemote = true;
        }
        else if (localUpdatedAtMs > remoteUpdatedAtMs)
        {
            out.winner = localWinner;
            out.nextUpdatedAtMs = localUpdatedAtMs;
            out.shouldEchoRoleSync = true;
        }
        else if (localUpdatedAtMs > 0)
        {
            // 时间戳相同且均手动选过：两方认定不同时取字典序较小者为主控
            out.winner = localWinner.empty() ? remoteWinner : (std::min)(localWinner, remoteWinner);
            out.nextUpdatedAtMs = localUpdatedAtMs;
        }
        else
        {
            // 均从未手动选过：确定性默认 macOS 主控 / Windows 被控；同 OS 取字典序较小 hostId
            out.nextUpdatedAtMs = 0;
            if (localOs == peerOs)
            {
                out.winner = std::string((std::min)(localHostId, peerHostId));
            }
            else if (localOs == "macos")
            {
                out.winner = std::string(localHostId);
            }
            else if (peerOs == "macos")
            {
                out.winner = std::string(peerHostId);
            }
            else if (localOs == "windows")
            {
                out.winner = std::string(peerHostId);
            }
            else
            {
                out.winner = std::string((std::min)(localHostId, peerHostId));
            }
        }

        out.nextLocalRole = (out.winner == localHostId) ? KvmRole::Controller : KvmRole::Controlled;
        out.nextControllerHostId = out.winner;
        return out;
    }

    // =========================================================================
    // 5. 热更新鼠标增量合并器、全自动三档回报率决策器、WHEEL_DELTA(120) 亚格累积器、3×Esc、Key-Up Sweep
    // =========================================================================

    class MouseDeltaCoalescer
    {
    public:
        explicit MouseDeltaCoalescer(uint64_t windowUs = kCoalesceWindow250HzUs) noexcept
            : m_windowUs(windowUs)
        {}

        // 运行时无感热更新合并窗口（0 = 1000Hz 原生直通）；严禁清空挂起位移或重置 lastEmitUs 锚点，确保总位移 100% 守恒
        void SetWindowUs(uint64_t windowUs) noexcept
        {
            m_windowUs = windowUs;
        }

        uint64_t WindowUs() const noexcept { return m_windowUs; }

        void AddDelta(int32_t dx, int32_t dy, uint64_t /*nowUs*/) noexcept
        {
            if (dx == 0 && dy == 0) return;
            m_hasPending = true;
            m_dx += dx;
            m_dy += dy;
        }

        bool HasPending() const noexcept { return m_hasPending && (m_dx != 0 || m_dy != 0); }

        // 前沿即时节流：windowUs == 0 时原生直通；否则空闲首帧或距上次发出已满 m_windowUs 时立即就绪
        bool ShouldFlush(uint64_t nowUs) const noexcept
        {
            if (!HasPending()) return false;
            if (m_windowUs == 0ULL) return true;
            if (!m_hasEmitted || nowUs < m_lastEmitUs) return true;
            return (nowUs - m_lastEmitUs) >= m_windowUs;
        }

        std::optional<uint64_t> RemainingDelayUs(uint64_t nowUs) const noexcept
        {
            if (!HasPending()) return std::nullopt;
            if (m_windowUs == 0ULL || !m_hasEmitted || nowUs < m_lastEmitUs) return 0ULL;
            uint64_t const elapsed = nowUs - m_lastEmitUs;
            return (elapsed >= m_windowUs) ? 0ULL : (m_windowUs - elapsed);
        }

        std::optional<std::pair<int32_t, int32_t>> Flush(uint64_t nowUs) noexcept
        {
            auto out = Flush();
            if (out.has_value())
            {
                m_lastEmitUs = nowUs;
                m_hasEmitted = true;
            }
            return out;
        }

        std::optional<std::pair<int32_t, int32_t>> Flush() noexcept
        {
            if (!HasPending())
            {
                m_hasPending = false;
                m_dx = 0;
                m_dy = 0;
                return std::nullopt;
            }
            auto out = std::make_pair(m_dx, m_dy);
            m_dx = 0;
            m_dy = 0;
            m_hasPending = false;
            return out;
        }

        void Reset() noexcept
        {
            m_dx = 0;
            m_dy = 0;
            m_lastEmitUs = 0;
            m_hasPending = false;
            m_hasEmitted = false;
        }

    private:
        uint64_t m_windowUs{ kCoalesceWindow250HzUs };
        int32_t m_dx{ 0 };
        int32_t m_dy{ 0 };
        uint64_t m_lastEmitUs{ 0 };
        bool m_hasPending{ false };
        bool m_hasEmitted{ false };
    };

    // 全自动零配置三档链路自适应鼠标回报率决策器（与 macOS KvmAdaptivePollingRateController 100% 对称）
    enum class PollingRateTier : int
    {
        Direct1000Hz = 0, // 0us ("1000Hz-direct")：双端有线直通
        Wifi500Hz = 1,    // 2000us ("500Hz")：优质 Wi-Fi 慢升
        Wifi250Hz = 2,    // 4000us ("250Hz")：起步/波动 Wi-Fi 保底
    };

    inline constexpr uint64_t PollingRateTierWindowUs(PollingRateTier tier) noexcept
    {
        switch (tier)
        {
        case PollingRateTier::Direct1000Hz: return kCoalesceWindowDirect1000HzUs;
        case PollingRateTier::Wifi500Hz:    return kCoalesceWindow500HzUs;
        case PollingRateTier::Wifi250Hz:    return kCoalesceWindow250HzUs;
        }
        return kCoalesceWindow250HzUs;
    }

    inline constexpr std::string_view PollingRateTierLabel(PollingRateTier tier) noexcept
    {
        switch (tier)
        {
        case PollingRateTier::Direct1000Hz: return "1000Hz-direct";
        case PollingRateTier::Wifi500Hz:    return "500Hz";
        case PollingRateTier::Wifi250Hz:    return "250Hz";
        }
        return "250Hz";
    }

    inline constexpr int PollingRateTierNominalHz(PollingRateTier tier) noexcept
    {
        switch (tier)
        {
        case PollingRateTier::Direct1000Hz: return 1000;
        case PollingRateTier::Wifi500Hz:    return 500;
        case PollingRateTier::Wifi250Hz:    return 250;
        }
        return 250;
    }

    struct ControlRttStats
    {
        size_t sampleCount{ 0 };
        int64_t latestMs{ 0 };
        int64_t medianMs{ 0 };
        int64_t maxMs{ 0 };
        size_t spikeCount{ 0 }; // >= 25ms 尖峰计数

        bool operator==(ControlRttStats const&) const = default;
    };

    struct LinkPollingInput
    {
        bool localWired{ false };
        bool peerWired{ false };
        bool peerUnknown{ false };
        bool isLinkLocal{ false };
        bool isWifi24GHz{ false };
        bool hasAwdlConflict{ false };
        bool hasWifiRssi{ false };
        int wifiRssiDbm{ 0 };
        ControlRttStats rttStats{};
        int64_t nowMs{ 0 };
    };

    struct PollingRateDecision
    {
        PollingRateTier activeTier{ PollingRateTier::Wifi250Hz };
        std::optional<PollingRateTier> pendingTier;
        bool activeChanged{ false };
        bool appliedImmediately{ false };
        std::string reason;
    };

    class AdaptivePollingRateController
    {
    public:
        static constexpr size_t kWifi500HzMinSamples = 6;
        static constexpr int64_t kWifi500HzMaxMedianMs = 6;
        static constexpr int64_t kWifi500HzMaxPeakMs = 15;
        static constexpr int64_t kWifi250HzFastDownMedianMs = 10;
        static constexpr size_t kWifi250HzFastDownSpikeCount = 2;
        static constexpr int64_t kWifi250HzExtremeLatestMs = 40;
        static constexpr int kWifiMinGoodRssiDbm = -72;
        static constexpr int64_t kUpgradeCooldownMs = 30000;
        static constexpr int64_t kIdleGapSwitchMs = 150;
        static constexpr double kSendBlockThresholdMs = 8.0;
        static constexpr int64_t kSendBlockWindowMs = 1000;
        static constexpr size_t kSendBlockConsecutiveTrigger = 3;

        PollingRateTier ActiveTier() const noexcept { return m_activeTier; }
        uint64_t ActiveWindowUs() const noexcept { return PollingRateTierWindowUs(m_activeTier); }
        std::string_view ActiveTierLabel() const noexcept { return PollingRateTierLabel(m_activeTier); }
        std::optional<PollingRateTier> PendingTier() const noexcept { return m_pendingTier; }
        std::string const& LastTransitionReason() const noexcept { return m_lastTransitionReason; }
        int64_t LastDowngradeMs() const noexcept { return m_lastDowngradeMs; }

        void RecordMouseActivity(int64_t nowMs) noexcept
        {
            m_hasMouseActivity = true;
            m_lastMouseActivityMs = nowMs;
        }

        // 记录单次 send() 写入耗时：1s 内连续 >= 3 次 >= 8.0ms 触发极端阻塞即时降档止损；返回是否立即改变了 activeTier
        bool RecordSendDurationMs(double durationMs, int64_t nowMs)
        {
            if (!std::isfinite(durationMs) || durationMs < kSendBlockThresholdMs)
            {
                m_slowSendCount = 0;
                return false;
            }
            if (m_slowSendCount > 0 && nowMs < m_slowSendTimes[m_slowSendCount - 1])
            {
                m_slowSendCount = 0;
            }
            if (m_slowSendCount < kSendBlockConsecutiveTrigger)
            {
                m_slowSendTimes[m_slowSendCount++] = nowMs;
            }
            else
            {
                m_slowSendTimes[0] = m_slowSendTimes[1];
                m_slowSendTimes[1] = m_slowSendTimes[2];
                m_slowSendTimes[2] = nowMs;
            }

            if (m_slowSendCount == kSendBlockConsecutiveTrigger
                && (m_slowSendTimes[2] - m_slowSendTimes[0]) <= kSendBlockWindowMs)
            {
                m_slowSendCount = 0;
                m_sendBlockActiveUntilMs = nowMs + kSendBlockWindowMs;
                m_hasDowngrade = true;
                m_lastDowngradeMs = nowMs;
                if (m_activeTier != PollingRateTier::Wifi250Hz)
                {
                    m_activeTier = PollingRateTier::Wifi250Hz;
                    m_pendingTier.reset();
                    m_pendingReason.clear();
                    m_lastTransitionReason = "send_block_immediate";
                    return true;
                }
                m_pendingTier.reset();
                m_pendingReason.clear();
            }
            return false;
        }

        bool HasActiveSendBlock(int64_t nowMs) const noexcept
        {
            return m_sendBlockActiveUntilMs > 0 && nowMs <= m_sendBlockActiveUntilMs;
        }

        PollingRateDecision Evaluate(LinkPollingInput const& input)
        {
            PollingRateDecision decision{};
            decision.activeTier = m_activeTier;

            bool const dualWired = input.localWired
                && (input.peerWired || (input.peerUnknown && input.isLinkLocal));

            PollingRateTier targetTier = m_activeTier;
            bool immediate = false;
            std::string targetReason;

            if (dualWired)
            {
                targetTier = PollingRateTier::Direct1000Hz;
                targetReason = "dual_wired_1000hz";
            }
            else
            {
                bool const sendBlocked = HasActiveSendBlock(input.nowMs);
                bool const rssiPoor = input.hasWifiRssi && (input.wifiRssiDbm < kWifiMinGoodRssiDbm);
                bool const physDegraded = input.isWifi24GHz || input.hasAwdlConflict || rssiPoor;
                bool const extremeRtt = (input.rttStats.sampleCount > 0)
                    && (input.rttStats.latestMs >= kWifi250HzExtremeLatestMs);
                bool const rttSpikes = input.rttStats.spikeCount >= kWifi250HzFastDownSpikeCount;
                bool const rttHighMedian = (input.rttStats.sampleCount > 0)
                    && (input.rttStats.medianMs > kWifi250HzFastDownMedianMs);
                bool const fastDown = sendBlocked || extremeRtt || rttSpikes || rttHighMedian || physDegraded;

                bool const cooldownMet = !m_hasDowngrade
                    || (input.nowMs >= m_lastDowngradeMs && (input.nowMs - m_lastDowngradeMs) >= kUpgradeCooldownMs);
                bool const rttGoodFor500 = (input.rttStats.sampleCount >= kWifi500HzMinSamples)
                    && (input.rttStats.medianMs <= kWifi500HzMaxMedianMs)
                    && (input.rttStats.maxMs <= kWifi500HzMaxPeakMs)
                    && (input.rttStats.spikeCount == 0);
                bool const canUpgrade500 = !physDegraded && !sendBlocked && rttGoodFor500 && cooldownMet;

                if (fastDown)
                {
                    targetTier = PollingRateTier::Wifi250Hz;
                    immediate = sendBlocked || extremeRtt;
                    m_hasDowngrade = true;
                    m_lastDowngradeMs = input.nowMs;
                    if (sendBlocked) targetReason = "send_block_immediate";
                    else if (extremeRtt) targetReason = "rtt_extreme_spike_immediate";
                    else if (input.isWifi24GHz) targetReason = "wifi_24ghz_fallback";
                    else if (input.hasAwdlConflict) targetReason = "wifi_awdl_conflict_fallback";
                    else if (rssiPoor) targetReason = "wifi_rssi_weak_fallback";
                    else if (rttSpikes) targetReason = "rtt_spikes_fallback";
                    else targetReason = "rtt_high_median_fallback";
                }
                else if (input.rttStats.sampleCount < kWifi500HzMinSamples)
                {
                    targetTier = PollingRateTier::Wifi250Hz;
                    targetReason = "wifi_warmup_250hz";
                }
                else if (canUpgrade500)
                {
                    targetTier = PollingRateTier::Wifi500Hz;
                    targetReason = "wifi_good_500hz";
                }
                else if (m_activeTier == PollingRateTier::Direct1000Hz)
                {
                    targetTier = PollingRateTier::Wifi250Hz;
                    targetReason = "wired_to_wifi_fallback";
                }
                else
                {
                    // 滞回保持当前无线档位
                    targetTier = m_activeTier;
                }
            }

            if (targetTier == m_activeTier)
            {
                m_pendingTier.reset();
                m_pendingReason.clear();
                decision.activeTier = m_activeTier;
                decision.pendingTier = std::nullopt;
                decision.activeChanged = false;
                decision.reason = m_lastTransitionReason;
                return decision;
            }

            bool const mouseIsIdle = !m_hasMouseActivity
                || (input.nowMs >= m_lastMouseActivityMs && (input.nowMs - m_lastMouseActivityMs) >= kIdleGapSwitchMs);

            if (immediate || mouseIsIdle)
            {
                m_activeTier = targetTier;
                m_pendingTier.reset();
                m_pendingReason.clear();
                m_lastTransitionReason = targetReason;
                decision.activeTier = m_activeTier;
                decision.pendingTier = std::nullopt;
                decision.activeChanged = true;
                decision.appliedImmediately = immediate;
                decision.reason = m_lastTransitionReason;
            }
            else
            {
                m_pendingTier = targetTier;
                m_pendingReason = targetReason;
                decision.activeTier = m_activeTier;
                decision.pendingTier = m_pendingTier;
                decision.activeChanged = false;
                decision.appliedImmediately = false;
                decision.reason = targetReason;
            }
            return decision;
        }

        // 鼠标停顿 >= 150ms 间隙无感生效挂起切档
        bool TryApplyPendingOnIdle(int64_t nowMs)
        {
            if (!m_pendingTier.has_value())
            {
                return false;
            }
            bool const mouseIsIdle = !m_hasMouseActivity
                || (nowMs >= m_lastMouseActivityMs && (nowMs - m_lastMouseActivityMs) >= kIdleGapSwitchMs);
            if (!mouseIsIdle)
            {
                return false;
            }
            m_activeTier = *m_pendingTier;
            m_pendingTier.reset();
            m_lastTransitionReason = std::move(m_pendingReason);
            m_pendingReason.clear();
            return true;
        }

        // 跨屏会话边界（切出/新进入）无感生效挂起切档
        bool ApplyPendingOnSessionBoundary()
        {
            if (!m_pendingTier.has_value())
            {
                return false;
            }
            m_activeTier = *m_pendingTier;
            m_pendingTier.reset();
            m_lastTransitionReason = std::move(m_pendingReason);
            m_pendingReason.clear();
            return true;
        }

        void Reset() noexcept
        {
            m_activeTier = PollingRateTier::Wifi250Hz;
            m_pendingTier.reset();
            m_pendingReason.clear();
            m_lastTransitionReason = "init_250hz";
            m_hasDowngrade = false;
            m_lastDowngradeMs = 0;
            m_hasMouseActivity = false;
            m_lastMouseActivityMs = 0;
            m_slowSendCount = 0;
            m_slowSendTimes = {};
            m_sendBlockActiveUntilMs = 0;
        }

    private:
        PollingRateTier m_activeTier{ PollingRateTier::Wifi250Hz };
        std::optional<PollingRateTier> m_pendingTier;
        std::string m_pendingReason;
        std::string m_lastTransitionReason{ "init_250hz" };
        bool m_hasDowngrade{ false };
        int64_t m_lastDowngradeMs{ 0 };
        bool m_hasMouseActivity{ false };
        int64_t m_lastMouseActivityMs{ 0 };
        std::array<int64_t, kSendBlockConsecutiveTrigger> m_slowSendTimes{};
        size_t m_slowSendCount{ 0 };
        int64_t m_sendBlockActiveUntilMs{ 0 };
    };

    // 亚格滚轮小数累积器：支持任意步进量子（如 1 单位高精平滑滚动，或 120 单位传统刻痕模式），
    // 确保来自触控板的小增量（±4..±30）绝不会被截断归零。
    class WheelAccumulator
    {
    public:
        struct EmittedScroll
        {
            int32_t horizontal{ 0 };
            int32_t vertical{ 0 };
        };

        explicit WheelAccumulator(int32_t quantum = 1, double scale = 1.0) noexcept
            : m_quantum(quantum > 0 ? quantum : 1)
            , m_scale(scale)
        {}

        EmittedScroll Accumulate(int32_t wireDeltaX, int32_t wireDeltaY, uint64_t nowMs = 0,
                                 bool reverseVertical = false) noexcept
        {
            // 切换方向后丢弃旧方向的纵向余量，保留横向精度。
            if (m_reverseVertical != reverseVertical)
            {
                m_reverseVertical = reverseVertical;
                m_remY = 0.0;
            }
            if (reverseVertical)
            {
                wireDeltaY = wireDeltaY == INT32_MIN ? INT32_MAX : -wireDeltaY;
            }
            // 超过 350ms 停顿自动清零历史残余，避免下次反向滚动有滞涩
            if (nowMs > 0 && m_lastEventMs > 0 && nowMs >= m_lastEventMs && (nowMs - m_lastEventMs) > 350)
            {
                m_remX = 0.0;
                m_remY = 0.0;
            }
            if (nowMs > 0) m_lastEventMs = nowMs;

            auto stepAxis = [this](double& rem, int32_t delta) noexcept -> int32_t {
                if (delta == 0) return 0;
                double scaled = static_cast<double>(delta) * m_scale;
                // 方向反转时清零反方向残留
                if ((rem > 0.0 && scaled < 0.0) || (rem < 0.0 && scaled > 0.0))
                {
                    rem = 0.0;
                }
                rem += scaled;
                double q = static_cast<double>(m_quantum);
                double steps = std::trunc(rem / q);
                int32_t emit = static_cast<int32_t>(steps) * m_quantum;
                rem -= static_cast<double>(emit);
                return emit;
            };

            EmittedScroll out{};
            out.horizontal = stepAxis(m_remX, wireDeltaX);
            out.vertical = stepAxis(m_remY, wireDeltaY);
            return out;
        }

        double RemainderX() const noexcept { return m_remX; }
        double RemainderY() const noexcept { return m_remY; }

        void Reset() noexcept
        {
            m_remX = 0.0;
            m_remY = 0.0;
            m_lastEventMs = 0;
        }

    private:
        int32_t m_quantum{ 1 };
        double m_scale{ 1.0 };
        double m_remX{ 0.0 };
        double m_remY{ 0.0 };
        uint64_t m_lastEventMs{ 0 };
        bool m_reverseVertical{ false };
    };

    // 3× Esc (800ms) 紧急强制收回检测器（忽略系统自动连发 repeat）
    class EmergencyEscDetector
    {
    public:
        bool RecordEscPress(uint64_t nowMs, bool isRepeat = false) noexcept
        {
            if (isRepeat) return false;
            if (m_count > 0 && nowMs < m_timestamps[m_count - 1])
            {
                Reset();
            }
            if (m_count < kEmergencyEscPressCount)
            {
                m_timestamps[m_count++] = nowMs;
            }
            else
            {
                m_timestamps[0] = m_timestamps[1];
                m_timestamps[1] = m_timestamps[2];
                m_timestamps[2] = nowMs;
            }
            if (m_count == kEmergencyEscPressCount
                && (m_timestamps[2] - m_timestamps[0]) <= kEmergencyEscWindowMs)
            {
                Reset();
                return true;
            }
            return false;
        }

        void Reset() noexcept
        {
            m_count = 0;
            m_timestamps = {};
        }

    private:
        std::array<uint64_t, kEmergencyEscPressCount> m_timestamps{};
        size_t m_count{ 0 };
    };

    // 校准模式单按 ESC 退出拦截器（便携纯逻辑状态机，与 macOS 1:1 同构）：
    // 校准态按下 ESC 时立即吞掉并触发退出，随后持续吞掉 repeat 与配对 keyUp（最长 2s 超时自清）防止泄漏给前台应用。
    enum class CalibrationEscDecision : int
    {
        PassThrough = 0,
        SwallowOnly = 1,
        SwallowAndExitCalibration = 2,
        SwallowAndRefreshHooks = 3,
    };

    struct CalibrationEscInterceptor
    {
        static constexpr int64_t kTimeoutMs = 2000;
        static constexpr uint32_t kVkEscape = 0x1Bu;

        bool pendingUp{ false };
        int64_t armedAtMs{ 0 };

        CalibrationEscDecision HandleKey(
            uint32_t vkCode,
            bool isDown,
            bool isUp,
            bool isAutorepeat,
            bool isCalibrationActive,
            int64_t nowMs) noexcept
        {
            if (vkCode != kVkEscape)
            {
                return CalibrationEscDecision::PassThrough;
            }
            if (isCalibrationActive)
            {
                if (isDown && !isAutorepeat)
                {
                    if (!pendingUp)
                    {
                        pendingUp = true;
                        armedAtMs = nowMs;
                        return CalibrationEscDecision::SwallowAndExitCalibration;
                    }
                    return CalibrationEscDecision::SwallowOnly;
                }
                if (isDown && isAutorepeat)
                {
                    return CalibrationEscDecision::SwallowOnly;
                }
                if (isUp)
                {
                    pendingUp = false;
                    return CalibrationEscDecision::SwallowAndRefreshHooks;
                }
                return CalibrationEscDecision::PassThrough;
            }
            if (pendingUp)
            {
                if (nowMs - armedAtMs > kTimeoutMs)
                {
                    pendingUp = false;
                    return CalibrationEscDecision::PassThrough;
                }
                if (isDown)
                {
                    return CalibrationEscDecision::SwallowOnly;
                }
                if (isUp)
                {
                    pendingUp = false;
                    return CalibrationEscDecision::SwallowAndRefreshHooks;
                }
            }
            return CalibrationEscDecision::PassThrough;
        }

        bool IsPendingUp(int64_t nowMs) noexcept
        {
            if (!pendingUp)
            {
                return false;
            }
            if (nowMs - armedAtMs > kTimeoutMs)
            {
                pendingUp = false;
                return false;
            }
            return true;
        }

        void Reset() noexcept
        {
            pendingUp = false;
            armedAtMs = 0;
        }
    };

    // 按键/鼠标按压跟踪器与 450ms 看门狗：保证任意断线、切态、锁屏、看门狗超时下 0 粘键
    class KeyUpSweepTracker
    {
    public:
        struct SweepSnapshot
        {
            std::vector<uint16_t> hidKeys;
            std::vector<MouseButtonCode> mouseButtons;

            bool Empty() const noexcept { return hidKeys.empty() && mouseButtons.empty(); }
        };

        void OnKeyEvent(uint16_t hidUsage, bool down, uint64_t nowMs)
        {
            m_lastActivityMs = nowMs;
            if (down) m_pressedKeys.insert(hidUsage);
            else m_pressedKeys.erase(hidUsage);
        }

        void OnMouseButtonEvent(MouseButtonCode button, bool down, uint64_t nowMs)
        {
            m_lastActivityMs = nowMs;
            uint16_t code = static_cast<uint16_t>(button);
            if (down) m_pressedButtons.insert(code);
            else m_pressedButtons.erase(code);
        }

        void TouchHeartbeat(uint64_t nowMs) noexcept
        {
            m_lastActivityMs = nowMs;
        }

        bool IsWatchdogExpired(uint64_t nowMs, bool sessionActive) const noexcept
        {
            if (!sessionActive || m_lastActivityMs == 0) return false;
            if (nowMs < m_lastActivityMs) return false;
            return (nowMs - m_lastActivityMs) > kWatchdogTimeoutMs;
        }

        bool HasPressedInputs() const noexcept
        {
            return !m_pressedKeys.empty() || !m_pressedButtons.empty();
        }

        size_t PressedKeyCount() const noexcept { return m_pressedKeys.size(); }
        size_t PressedButtonCount() const noexcept { return m_pressedButtons.size(); }

        SweepSnapshot DrainAll()
        {
            SweepSnapshot snap{};
            snap.hidKeys.assign(m_pressedKeys.begin(), m_pressedKeys.end());
            snap.mouseButtons.reserve(m_pressedButtons.size());
            for (uint16_t code : m_pressedButtons)
            {
                snap.mouseButtons.push_back(static_cast<MouseButtonCode>(code));
            }
            m_pressedKeys.clear();
            m_pressedButtons.clear();
            m_lastActivityMs = 0;
            return snap;
        }

    private:
        std::set<uint16_t> m_pressedKeys;
        std::set<uint16_t> m_pressedButtons;
        uint64_t m_lastActivityMs{ 0 };
    };

    // 受控态入站注入队列：解耦网络读线程与 Win32 低级钩子线程，杜绝跨线程 SendInput + stateMutex 死锁，
    // 自动合并连续相对位移，并通过 sessionId 栅栏在退出受控态瞬间丢弃过期排队包（保留 sessionId == 0 的粘键释放）。
    enum class PendingInjectKind : uint8_t
    {
        WarpAbsolute = 1,
        MouseMoveRelative = 2,
        MouseButton = 3,
        MouseWheel = 4,
        KeyHid = 5,
    };

    // One instance on the injection thread. Do not move this state into the
    // network reader: a queued move can still be discarded at a session fence.
    class CrossMouseScaler
    {
    public:
        static constexpr uint64_t idleUs = 250'000;
        static double Normalize(double scale) noexcept
        {
            return std::isfinite(scale) ? std::clamp(scale, 0.25, 2.0) : 1.0;
        }

        void Reset() noexcept { *this = {}; }

        void Apply(uint32_t session, uint64_t whenUs, double scale, int32_t& x, int32_t& y) noexcept
        {
            scale = Normalize(scale);
            if (session != sessionId || scale != lastScale || whenUs < lastUs || whenUs - lastUs >= idleUs)
            {
                remX = remY = 0.0;
            }
            sessionId = session;
            lastUs = whenUs;
            lastScale = scale;
            x = Step(x, scale, remX);
            y = Step(y, scale, remY);
        }

    private:
        static int32_t Step(int32_t delta, double scale, double& remainder) noexcept
        {
            double const value = static_cast<double>(delta) * scale + remainder;
            // Nearest integer bounds the cumulative error by 0.5, including
            // reversals. A half-unit on an idle axis must never oscillate.
            if (!delta) return 0;
            double const rounded = std::round(value);
            double const clamped = std::clamp(rounded, double(INT32_MIN), double(INT32_MAX));
            remainder = rounded == clamped ? value - rounded : 0.0;
            return static_cast<int32_t>(clamped);
        }
        uint32_t sessionId{};
        uint64_t lastUs{};
        double lastScale{ 1.0 }, remX{}, remY{};
    };

    struct PendingInjectOp
    {
        PendingInjectKind kind{ PendingInjectKind::MouseMoveRelative };
        bool down{ false };
        bool checkReturnSeam{ false };
        uint16_t code{ 0 };
        uint32_t sessionId{ 0 }; // 0 = 无条件执行（如 KeyUpSweep 粘键释放）；>0 = 仅当当前受控会话匹配时注入
        int32_t x{ 0 };
        int32_t y{ 0 };
        uint64_t enqueueUs{ 0 }; // 入队单调时间戳（µs）；0 = 未打标
        uint64_t returnWarpSeq{ 0 }; // >0 表示完成后须调用 ReturnWarpFence::Ack(returnWarpSeq)
        uint64_t parkWarpEpoch{ 0 }; // >0 表示跨出停泊 parkWarp 的代际号，完成后需采样确认 ParkWarpConfirmationGate

        bool rawUnscaledMouseDelta{};
        double appliedMouseScale{ 1.0 };

        void PrepareMove(CrossMouseScaler& scaler, double scale) noexcept
        {
            if (kind == PendingInjectKind::WarpAbsolute ||
                (kind == PendingInjectKind::MouseMoveRelative && !rawUnscaledMouseDelta))
                scaler.Reset();
            if (kind != PendingInjectKind::MouseMoveRelative || !rawUnscaledMouseDelta) return;
            appliedMouseScale = CrossMouseScaler::Normalize(scale);
            scaler.Apply(sessionId, enqueueUs, appliedMouseScale, x, y);
        }

        bool operator==(PendingInjectOp const&) const = default;
    };

    class RemoteInjectQueue
    {
    public:
        void Enqueue(PendingInjectOp const& op)
        {
            PendingInjectOp effectiveOp = op;
            if (effectiveOp.kind == PendingInjectKind::WarpAbsolute && !m_ops.empty())
            {
                // 新绝对定位（含入站落点 Warp 或最新停泊/恢复 Warp）取代队列中尚未消费的旧 WarpAbsolute
                // （包括 sessionId == 0 或同会话被新 Warp 覆盖），继承被移除旧项中的最大 returnWarpSeq，
                // 并仅当新项自身为 parkWarp (parkWarpEpoch > 0) 时继承最大 parkWarpEpoch（否则清零旧停泊代际），
                // 严格保留所有 sessionId == 0 的安全释放操作（MouseButton LeftUp / KeyHid Up 等）。
                uint64_t maxRemovedReturnWarpSeq = 0ULL;
                uint64_t maxRemovedParkWarpEpoch = 0ULL;
                auto it = std::remove_if(m_ops.begin(), m_ops.end(), [&](PendingInjectOp const& prev) {
                    bool const removeIt = (prev.kind == PendingInjectKind::WarpAbsolute)
                        && (prev.sessionId == 0
                            || (effectiveOp.sessionId != 0 && prev.sessionId == effectiveOp.sessionId));
                    if (removeIt)
                    {
                        if (prev.returnWarpSeq > maxRemovedReturnWarpSeq)
                        {
                            maxRemovedReturnWarpSeq = prev.returnWarpSeq;
                        }
                        if (prev.parkWarpEpoch > maxRemovedParkWarpEpoch)
                        {
                            maxRemovedParkWarpEpoch = prev.parkWarpEpoch;
                        }
                    }
                    return removeIt;
                });
                m_ops.erase(it, m_ops.end());
                effectiveOp.returnWarpSeq = (std::max)(effectiveOp.returnWarpSeq, maxRemovedReturnWarpSeq);
                if (effectiveOp.parkWarpEpoch > 0ULL)
                {
                    effectiveOp.parkWarpEpoch = (std::max)(effectiveOp.parkWarpEpoch, maxRemovedParkWarpEpoch);
                }
            }
            if (effectiveOp.kind == PendingInjectKind::MouseMoveRelative)
            {
                ++m_enqueuedMoveOps;
                ++m_pendingEnqueuedMoves;
            }
            if ((effectiveOp.kind == PendingInjectKind::MouseMoveRelative || effectiveOp.kind == PendingInjectKind::MouseWheel)
                && !m_ops.empty())
            {
                // MouseMoveRelative 与 MouseWheel 在未跨越 WarpAbsolute / MouseButton / KeyHid 栅栏时可交换合并：
                // 即使连续拨动物理滚轮时伴随 ±1px 鼠标传感器微抖动产生 Move->Wheel->Move->Wheel 交错序列，
                // 同向输入也能在单次 workerThread 排空中合并为 1 次 Move + 1 次 Wheel。
                for (size_t idx = m_ops.size(); idx > 0; --idx)
                {
                    auto& prev = m_ops[idx - 1];
                    if (prev.sessionId != effectiveOp.sessionId)
                    {
                        break;
                    }
                    if (prev.kind != PendingInjectKind::MouseMoveRelative
                        && prev.kind != PendingInjectKind::MouseWheel)
                    {
                        break; // 遇到按键/点击/Warp 顺序栅栏，停止向前合并
                    }
                    if (prev.kind == effectiveOp.kind)
                    {
                        // Raw counts and legacy desktop deltas use different units.
                        if (prev.rawUnscaledMouseDelta != effectiveOp.rawUnscaledMouseDelta) break;
                        // 相反方向的滚动在页面边界处不能直接相抵，保留它们的顺序。
                        if (prev.kind == PendingInjectKind::MouseWheel
                            && (int64_t(prev.x) * effectiveOp.x < 0 || int64_t(prev.y) * effectiveOp.y < 0)) break;
                        int64_t sumX = static_cast<int64_t>(prev.x) + static_cast<int64_t>(effectiveOp.x);
                        int64_t sumY = static_cast<int64_t>(prev.y) + static_cast<int64_t>(effectiveOp.y);
                        prev.x = static_cast<int32_t>(std::clamp<int64_t>(sumX, INT32_MIN, INT32_MAX));
                        prev.y = static_cast<int32_t>(std::clamp<int64_t>(sumY, INT32_MIN, INT32_MAX));
                        prev.checkReturnSeam = prev.checkReturnSeam || effectiveOp.checkReturnSeam;
                        if (effectiveOp.enqueueUs != 0 && (prev.enqueueUs == 0 || effectiveOp.enqueueUs < prev.enqueueUs))
                        {
                            prev.enqueueUs = effectiveOp.enqueueUs;
                        }
                        return;
                    }
                }
            }
            m_ops.push_back(effectiveOp);
        }

        struct StallRecoverySummary
        {
            size_t droppedMoveOps{ 0 };
            size_t attenuatedMoveOps{ 0 };
            size_t preservedNonMoveOps{ 0 };
        };

        // 第三方低级钩子阻塞 SendInput (>=300ms) 恢复时调用：
        // - 100% 保留全部按键（KeyHid）、鼠标按键（MouseButton）、绝对定位（WarpAbsolute）与滚轮（MouseWheel）事件；
        // - 丢弃停顿期间积压的陈旧纯相对位移帧；仅当尾部最新位移落在 freshWindowUs 内时予以保留并按比例衰减至 maxRetainedDeltaPx 内。
        StallRecoverySummary CollapseStaleRelativeMovesAfterStall(
            uint64_t stallEndUs,
            uint64_t freshWindowUs = kSlowHookFreshMoveWindowUs,
            int32_t maxRetainedDeltaPx = kSlowHookMaxRecoveryMovePx)
        {
            StallRecoverySummary summary{};
            if (m_ops.empty())
            {
                return summary;
            }

            size_t lastMoveIdx = m_ops.size();
            for (size_t i = m_ops.size(); i > 0; --i)
            {
                if (m_ops[i - 1].kind == PendingInjectKind::MouseMoveRelative)
                {
                    lastMoveIdx = i - 1;
                    break;
                }
            }

            std::vector<PendingInjectOp> filtered;
            filtered.reserve(m_ops.size());
            for (size_t i = 0; i < m_ops.size(); ++i)
            {
                auto op = m_ops[i];
                if (op.kind != PendingInjectKind::MouseMoveRelative)
                {
                    ++summary.preservedNonMoveOps;
                    filtered.push_back(op);
                    continue;
                }

                bool const isLastMove = (i == lastMoveIdx);
                bool const isFresh = isLastMove
                    && op.enqueueUs > 0
                    && stallEndUs >= op.enqueueUs
                    && (stallEndUs - op.enqueueUs) <= freshWindowUs;
                if (!isFresh)
                {
                    ++summary.droppedMoveOps;
                    continue;
                }

                if (maxRetainedDeltaPx > 0)
                {
                    int64_t const absX = std::llabs(static_cast<int64_t>(op.x));
                    int64_t const absY = std::llabs(static_cast<int64_t>(op.y));
                    int64_t const maxAbs = (std::max)(absX, absY);
                    if (maxAbs > static_cast<int64_t>(maxRetainedDeltaPx))
                    {
                        double const scale = static_cast<double>(maxRetainedDeltaPx) / static_cast<double>(maxAbs);
                        op.x = static_cast<int32_t>(std::lround(static_cast<double>(op.x) * scale));
                        op.y = static_cast<int32_t>(std::lround(static_cast<double>(op.y) * scale));
                        ++summary.attenuatedMoveOps;
                    }
                }
                filtered.push_back(op);
            }

            m_ops.swap(filtered);
            if (m_ops.empty())
            {
                m_pendingEnqueuedMoves = 0;
            }
            return summary;
        }

        // 退出或切换受控会话时调用：立即清除旧会话残留移动/按键包；
        // 切入新会话（activeControlledSessionId != 0）时同时清除残留未消费的停泊 WarpAbsolute (sessionId == 0)，
        // 严格保留所有无条件粘键/左键释放操作（MouseButton / KeyHid 且 sessionId == 0）。
        // 返回本次被清除元素中的最大 returnWarpSeq（无则返回 0），防止挂起的 ReturnWarpFence 漏 Ack。
        uint64_t PurgeStaleSessionOps(uint32_t activeControlledSessionId) noexcept
        {
            uint64_t maxPurgedReturnWarpSeq = 0ULL;
            auto it = std::remove_if(m_ops.begin(), m_ops.end(), [activeControlledSessionId, &maxPurgedReturnWarpSeq](PendingInjectOp const& op) {
                bool removeIt = false;
                if (op.sessionId != 0)
                {
                    removeIt = (op.sessionId != activeControlledSessionId);
                }
                else
                {
                    removeIt = (activeControlledSessionId != 0 && op.kind == PendingInjectKind::WarpAbsolute);
                }
                if (removeIt && op.returnWarpSeq > maxPurgedReturnWarpSeq)
                {
                    maxPurgedReturnWarpSeq = op.returnWarpSeq;
                }
                return removeIt;
            });
            m_ops.erase(it, m_ops.end());
            if (m_ops.empty())
            {
                m_pendingEnqueuedMoves = 0;
            }
            return maxPurgedReturnWarpSeq;
        }

        std::vector<PendingInjectOp> DrainAll(uint64_t* outEnqueuedMoves = nullptr) noexcept
        {
            std::vector<PendingInjectOp> out;
            out.swap(m_ops);
            uint64_t drainedMoves = 0;
            for (auto const& op : out)
            {
                if (op.kind == PendingInjectKind::MouseMoveRelative)
                {
                    ++drainedMoves;
                }
            }
            m_drainedMoveOps += drainedMoves;
            if (outEnqueuedMoves)
            {
                *outEnqueuedMoves = m_pendingEnqueuedMoves;
            }
            m_pendingEnqueuedMoves = 0;
            return out;
        }

        uint64_t EnqueuedMoveOps() const noexcept { return m_enqueuedMoveOps; }
        uint64_t DrainedMoveOps() const noexcept { return m_drainedMoveOps; }

        bool Empty() const noexcept { return m_ops.empty(); }
        size_t Size() const noexcept { return m_ops.size(); }

        void Clear() noexcept
        {
            m_ops.clear();
            m_pendingEnqueuedMoves = 0;
            m_enqueuedMoveOps = 0;
            m_drainedMoveOps = 0;
        }

    private:
        std::vector<PendingInjectOp> m_ops;
        uint64_t m_pendingEnqueuedMoves{ 0 };
        uint64_t m_enqueuedMoveOps{ 0 };
        uint64_t m_drainedMoveOps{ 0 };
    };

    // =========================================================================
    // 5b. 轻量低开销跨屏键鼠分段遥测统计（纯 C++20，零堆分配，无隐私泄露）
    // =========================================================================

    struct LatencyHistogram
    {
        static constexpr size_t kCapacity = 512;

        void Record(double sample) noexcept
        {
            if (!std::isfinite(sample))
            {
                return;
            }
            if (sample < 0.0)
            {
                sample = 0.0;
            }
            m_samples[m_writeIdx] = sample;
            m_writeIdx = (m_writeIdx + 1) % kCapacity;
            if (m_stored < kCapacity)
            {
                ++m_stored;
            }
            ++m_totalCount;
            if (m_totalCount == 1 || sample > m_max)
            {
                m_max = sample;
            }
        }

        uint64_t Count() const noexcept { return m_totalCount; }
        size_t SampleCount() const noexcept { return m_stored; }
        double Max() const noexcept { return m_totalCount == 0 ? 0.0 : m_max; }

        double Percentile(double p) const noexcept
        {
            if (m_stored == 0)
            {
                return 0.0;
            }
            std::array<double, kCapacity> sorted{};
            std::copy_n(m_samples.begin(), m_stored, sorted.begin());
            std::sort(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(m_stored));
            double clamped = std::clamp(p, 0.0, 1.0);
            size_t rank = static_cast<size_t>(std::ceil(clamped * static_cast<double>(m_stored)));
            if (rank > 0)
            {
                --rank;
            }
            if (rank >= m_stored)
            {
                rank = m_stored - 1;
            }
            return sorted[rank];
        }

        double P50() const noexcept { return Percentile(0.50); }
        double P95() const noexcept { return Percentile(0.95); }

        uint64_t CountOver(double threshold) const noexcept
        {
            uint64_t hits = 0;
            for (size_t i = 0; i < m_stored; ++i)
            {
                if (m_samples[i] > threshold)
                {
                    ++hits;
                }
            }
            return hits;
        }

        void Reset() noexcept
        {
            m_writeIdx = 0;
            m_stored = 0;
            m_totalCount = 0;
            m_max = 0.0;
        }

    private:
        std::array<double, kCapacity> m_samples{};
        size_t m_writeIdx{ 0 };
        size_t m_stored{ 0 };
        uint64_t m_totalCount{ 0 };
        double m_max{ 0.0 };
    };

    struct KvmSessionTelemetryWindow
    {
        static constexpr double kMaxContinuousMoveGapMs = 250.0;
        static constexpr double kMaxActiveStallGapMs = 1500.0;

        LatencyHistogram batchGapMs{};
        uint64_t batchCount{ 0 };
        uint64_t batchGapOver10Ms{ 0 };
        uint64_t batchGapOver20Ms{ 0 };

        LatencyHistogram moveBatchGapMs{};
        uint32_t moveBatchCount{ 0 };
        double moveMaxActiveGapMs{ 0.0 };
        uint32_t moveStallOver40Ms{ 0 };
        uint32_t moveStallOver80Ms{ 0 };
        uint32_t moveStallOver150Ms{ 0 };

        LatencyHistogram stateLockWaitUs{};
        LatencyHistogram queueDelayUs{};
        LatencyHistogram sendInputUs{};
        uint64_t sendInputFailCount{ 0 };

        uint64_t enqueuedMoves{ 0 };
        uint64_t drainedMoves{ 0 };
        uint64_t armedSlowPathHits{ 0 };
        uint64_t haloPosts{ 0 };
        uint64_t keyOps{ 0 };
        uint64_t buttonOps{ 0 };
        uint64_t wheelOps{ 0 };
        uint64_t keySweepCount{ 0 };

        void RecordBatchArrival(bool hasGap, double gapMs) noexcept
        {
            ++batchCount;
            if (hasGap)
            {
                batchGapMs.Record(gapMs);
                if (gapMs > 10.0) ++batchGapOver10Ms;
                if (gapMs > 20.0) ++batchGapOver20Ms;
            }
        }

        void RecordMoveBatchArrival(bool hasGap, double gapMs) noexcept
        {
            ++moveBatchCount;
            if (hasGap && gapMs >= 0.0 && std::isfinite(gapMs))
            {
                if (gapMs <= kMaxContinuousMoveGapMs)
                {
                    moveBatchGapMs.Record(gapMs);
                }
                if (gapMs <= kMaxActiveStallGapMs)
                {
                    moveMaxActiveGapMs = (std::max)(moveMaxActiveGapMs, gapMs);
                    if (gapMs > 40.0) ++moveStallOver40Ms;
                    if (gapMs > 80.0) ++moveStallOver80Ms;
                    if (gapMs > 150.0) ++moveStallOver150Ms;
                }
            }
        }

        void RecordStateLockWaitUs(double us) noexcept
        {
            stateLockWaitUs.Record(us);
        }

        void RecordQueueDelayUs(double us) noexcept
        {
            queueDelayUs.Record(us);
        }

        void RecordSendInputUs(double us, bool succeeded) noexcept
        {
            sendInputUs.Record(us);
            if (!succeeded)
            {
                ++sendInputFailCount;
            }
        }

        void RecordMoves(uint64_t enqueued, uint64_t drained) noexcept
        {
            enqueuedMoves += enqueued;
            drainedMoves += drained;
        }

        double EffectiveBatchHz(double windowSec) const noexcept
        {
            if (windowSec <= 0.0 || !std::isfinite(windowSec))
            {
                return 0.0;
            }
            return static_cast<double>(batchCount) / windowSec;
        }

        double EffectiveMoveBatchHz(double windowSec) const noexcept
        {
            if (windowSec <= 0.0 || !std::isfinite(windowSec))
            {
                return 0.0;
            }
            return static_cast<double>(moveBatchCount) / windowSec;
        }

        double MoveCoalesceRatio() const noexcept
        {
            if (drainedMoves == 0)
            {
                return enqueuedMoves > 0 ? static_cast<double>(enqueuedMoves) : 1.0;
            }
            return static_cast<double>(enqueuedMoves) / static_cast<double>(drainedMoves);
        }

        bool HasActivity() const noexcept
        {
            return batchCount > 0
                || moveBatchCount > 0
                || moveStallOver40Ms > 0
                || moveStallOver80Ms > 0
                || moveStallOver150Ms > 0
                || enqueuedMoves > 0
                || drainedMoves > 0
                || sendInputUs.Count() > 0
                || keyOps > 0
                || buttonOps > 0
                || wheelOps > 0
                || keySweepCount > 0
                || armedSlowPathHits > 0;
        }

        void ResetWindow() noexcept
        {
            batchGapMs.Reset();
            batchCount = 0;
            batchGapOver10Ms = 0;
            batchGapOver20Ms = 0;
            moveBatchGapMs.Reset();
            moveBatchCount = 0;
            moveMaxActiveGapMs = 0.0;
            moveStallOver40Ms = 0;
            moveStallOver80Ms = 0;
            moveStallOver150Ms = 0;
            stateLockWaitUs.Reset();
            queueDelayUs.Reset();
            sendInputUs.Reset();
            sendInputFailCount = 0;
            enqueuedMoves = 0;
            drainedMoves = 0;
            armedSlowPathHits = 0;
            haloPosts = 0;
            keyOps = 0;
            buttonOps = 0;
            wheelOps = 0;
            keySweepCount = 0;
        }

        std::string FormatSummary(uint32_t sessionId, double windowSec) const
        {
            double const safeWin = (windowSec > 0.0 && std::isfinite(windowSec)) ? windowSec : 0.0;
            char moveGapBuf[64]{};
            if (moveBatchGapMs.Count() > 0)
            {
                double const moveMax = (std::max)(moveBatchGapMs.Max(), moveMaxActiveGapMs);
                std::snprintf(
                    moveGapBuf,
                    sizeof(moveGapBuf),
                    "%.1f/%.1f/%.1f",
                    moveBatchGapMs.P50(),
                    moveBatchGapMs.P95(),
                    moveMax);
            }
            else if (moveMaxActiveGapMs > 0.0)
            {
                std::snprintf(
                    moveGapBuf,
                    sizeof(moveGapBuf),
                    "n/a/n/a/%.1f",
                    moveMaxActiveGapMs);
            }
            else
            {
                std::snprintf(moveGapBuf, sizeof(moveGapBuf), "n/a");
            }

            char buf[768]{};
            std::snprintf(
                buf,
                sizeof(buf),
                "[KVM-TEL] sid=#%u win=%.2fs hz=%.1f "
                "batchGapMs(p50=%.1f/p95=%.1f/max=%.1f >10=%llu >20=%llu) "
                "lockUs(p95=%.0f/max=%.0f) "
                "qDelayUs(p50=%.0f/p95=%.0f/max=%.0f) "
                "sendUs(p50=%.0f/p95=%.0f/max=%.0f fail=%llu) "
                "moves=%llu->%llu(%.2fx) "
                "ops(key=%llu btn=%llu whl=%llu sweep=%llu) "
                "armed=%llu halo=%llu "
                "moveGapMs(p50/p95/max)=%s "
                "moveStall(>40/80/150)=%u/%u/%u "
                "moveHz=%.0f",
                static_cast<unsigned>(sessionId),
                safeWin,
                EffectiveBatchHz(safeWin),
                batchGapMs.P50(),
                batchGapMs.P95(),
                batchGapMs.Max(),
                static_cast<unsigned long long>(batchGapOver10Ms),
                static_cast<unsigned long long>(batchGapOver20Ms),
                stateLockWaitUs.P95(),
                stateLockWaitUs.Max(),
                queueDelayUs.P50(),
                queueDelayUs.P95(),
                queueDelayUs.Max(),
                sendInputUs.P50(),
                sendInputUs.P95(),
                sendInputUs.Max(),
                static_cast<unsigned long long>(sendInputFailCount),
                static_cast<unsigned long long>(enqueuedMoves),
                static_cast<unsigned long long>(drainedMoves),
                MoveCoalesceRatio(),
                static_cast<unsigned long long>(keyOps),
                static_cast<unsigned long long>(buttonOps),
                static_cast<unsigned long long>(wheelOps),
                static_cast<unsigned long long>(keySweepCount),
                static_cast<unsigned long long>(armedSlowPathHits),
                static_cast<unsigned long long>(haloPosts),
                moveGapBuf,
                static_cast<unsigned>(moveStallOver40Ms),
                static_cast<unsigned>(moveStallOver80Ms),
                static_cast<unsigned>(moveStallOver150Ms),
                EffectiveMoveBatchHz(safeWin));
            return std::string(buf);
        }
    };

    using KvmTelemetryWindow = KvmSessionTelemetryWindow;

    // =========================================================================
    // 5c. Symmetric KVM v2 核心纯逻辑仲裁与定序核（零 Win32 依赖、零堆碎片）
    //     - UnifiedEventPrecedence（§2.3 ε 窗内 Mac 优先与严格全序三元组）
    //     - MotionLeaseArbiter（§3.1 0ms 乐观获锁 + 150ms / 拖拽期 100% 互斥 + RTT 抢占）
    //     - PerSourceKeyTracker（§4.4 双源 256-bit 位图 + 修饰键 OR-Gate 并集 + 分源/全量 Sweep）
    //     - UnifiedKeyMergeQueue（§4.2 500ms 共现检测 + 0ms 单盘快径 + Δ_hold 微滑窗定序）
    //     - 双向 0x2B 文件拖拽路由谓词（§6.1）与实屏校准去角色化驱动端解析（§6.2）
    // =========================================================================

    inline constexpr int64_t kMotionLeaseIdleTimeoutUs = 150'000LL;
    inline constexpr int64_t kMotionLeaseMinRaceWindowUs = 6'000LL;
    inline constexpr int64_t kMotionLeaseMaxRaceWindowUs = 60'000LL;

    inline constexpr int64_t kDualKeyCoActiveWindowUs = 500'000LL;
    inline constexpr int64_t kKeyMergeMinHoldUs = 2'000LL;
    inline constexpr int64_t kKeyMergeMaxHoldUs = 8'000LL;
    inline constexpr size_t kKeyMergeMaxQueueDepth = 64u;

    struct UnifiedEventPrecedence
    {
        enum class Order : int
        {
            Before = -1,
            Equal = 0,
            After = 1,
        };

        struct SortKey
        {
            int64_t effectiveTsUs{ 0 };
            uint8_t prioRank{ 1 }; // 0 = 高优先端 P (Mac / 同构较小 hostId), 1 = 次优先端 S
            uint32_t seq{ 0 };

            constexpr auto operator<=>(SortKey const&) const = default;
            constexpr bool operator==(SortKey const&) const = default;
        };

        static std::string NormalizeLowerAscii(std::string_view raw)
        {
            std::string out;
            out.reserve(raw.size());
            for (char ch : raw)
            {
                if (ch >= 'A' && ch <= 'Z') out.push_back(static_cast<char>(ch - 'A' + 'a'));
                else out.push_back(ch);
            }
            return out;
        }

        static int CompareAsciiLower(std::string_view a, std::string_view b) noexcept
        {
            size_t const minLen = (std::min)(a.size(), b.size());
            for (size_t i = 0; i < minLen; ++i)
            {
                unsigned char ca = static_cast<unsigned char>(a[i]);
                unsigned char cb = static_cast<unsigned char>(b[i]);
                if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca - 'A' + 'a');
                if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb - 'A' + 'a');
                if (ca < cb) return -1;
                if (ca > cb) return 1;
            }
            if (a.size() < b.size()) return -1;
            if (a.size() > b.size()) return 1;
            return 0;
        }

        static bool IsHighPriorityHost(
            std::string_view eventOs,
            std::string_view otherOs,
            std::string_view eventHostId,
            std::string_view otherHostId) noexcept
        {
            auto classifyOs = [](std::string_view raw) noexcept -> int {
                if (CompareAsciiLower(raw, "macos") == 0
                    || CompareAsciiLower(raw, "mac") == 0
                    || CompareAsciiLower(raw, "darwin") == 0)
                {
                    return 1;
                }
                if (CompareAsciiLower(raw, "windows") == 0
                    || CompareAsciiLower(raw, "win") == 0
                    || CompareAsciiLower(raw, "win32") == 0)
                {
                    return 2;
                }
                return 0;
            };

            int const osA = classifyOs(eventOs);
            int const osB = classifyOs(otherOs);
            if (osA != osB)
            {
                if (osA == 1) return true;
                if (osB == 1) return false;
            }
            return CompareAsciiLower(eventHostId, otherHostId) < 0;
        }

        static Order Compare(
            int64_t tsA,
            std::string_view osA,
            std::string_view hostIdA,
            uint32_t seqA,
            int64_t tsB,
            std::string_view osB,
            std::string_view hostIdB,
            uint32_t seqB,
            int64_t epsilonUs) noexcept
        {
            bool const same = CompareAsciiLower(hostIdA, hostIdB) == 0;
            return static_cast<Order>(md_kvm_precedence(tsA, tsB, seqA, seqB, epsilonUs,
                same, !same && IsHighPriorityHost(osA, osB, hostIdA, hostIdB)));
        }

        static SortKey MakeSortKey(
            int64_t unifiedTsUs,
            bool isPriorityHost,
            uint32_t sourceSeq,
            int64_t epsilonUs) noexcept
        {
            int64_t const eps = (epsilonUs > 0) ? epsilonUs : 0LL;
            SortKey key{};
            key.effectiveTsUs = md_kvm_effective_time(unifiedTsUs, eps, isPriorityHost);
            key.prioRank = isPriorityHost ? 0u : 1u;
            key.seq = sourceSeq;
            return key;
        }
    };

    // 双鼠标 0ms 乐观获锁 + 150ms / 拖拽期 100% 互斥 + RTT 窗口内微秒抢占仲裁器（§3.1）
    enum class MotionLeaseAction : uint8_t
    {
        AllowContinue = 0,
        AcquireNew = 1,
        PreemptPrevious = 2,
        SwallowIgnore = 3,
        IgnoreNonPhysical = 4,
    };

    struct MotionLeaseDecision
    {
        MotionLeaseAction action{ MotionLeaseAction::SwallowIgnore };
        std::string activeHolderHostId;
        std::string preemptedHolderHostId;
        uint8_t buttonsToReleaseOnPreempt{ 0 };
        bool shouldBroadcastLeaseSync{ false };

        bool Allowed() const noexcept
        {
            return action == MotionLeaseAction::AllowContinue
                || action == MotionLeaseAction::AcquireNew
                || action == MotionLeaseAction::PreemptPrevious;
        }

        bool operator==(MotionLeaseDecision const&) const = default;
    };

    class MotionLeaseArbiter
    {
    public:
        static constexpr int64_t kIdleTimeoutUs = kMotionLeaseIdleTimeoutUs;

        static int64_t ComputeRaceWindowUs(int64_t minRttUs) noexcept
        {
            return md_kvm_race_us(minRttUs);
        }

        std::string const& HolderHostId() const noexcept { return m_holderHostId; }
        std::string const& HolderOs() const noexcept { return m_holderOs; }
        int64_t LeaseStartUnifiedTsUs() const noexcept { return m_leaseStartUnifiedTsUs; }
        int64_t LeaseAcquiredMonoUs() const noexcept { return m_leaseAcquiredMonoUs; }
        int64_t LastActivityMonoUs() const noexcept { return m_lastActivityMonoUs; }
        uint8_t HolderButtonsMask() const noexcept { return m_holderButtonsMask; }

        bool IsIdleAt(int64_t nowMonoUs) const noexcept
        {
            return m_holderHostId.empty() || md_kvm_idle(nowMonoUs, m_lastActivityMonoUs, m_holderButtonsMask);
        }

        std::optional<std::string> ActiveHolder(int64_t nowMonoUs) const
        {
            if (IsIdleAt(nowMonoUs))
            {
                return std::nullopt;
            }
            return m_holderHostId;
        }

        bool IsHeldBy(std::string_view hostId, int64_t nowMonoUs) const noexcept
        {
            return !IsIdleAt(nowMonoUs)
                && UnifiedEventPrecedence::CompareAsciiLower(m_holderHostId, hostId) == 0;
        }

        bool IsHeldByOther(std::string_view localHostId, int64_t nowMonoUs) const noexcept
        {
            return !IsIdleAt(nowMonoUs)
                && UnifiedEventPrecedence::CompareAsciiLower(m_holderHostId, localHostId) != 0;
        }

        MotionLeaseDecision TryAcquireOrContinue(
            std::string_view candidateHostId,
            std::string_view candidateOs,
            std::string_view otherHostId,
            std::string_view otherOs,
            int64_t eventUnifiedTsUs,
            int64_t nowMonoUs,
            uint8_t buttonsMaskAfter,
            bool isPhysicalAction,
            int64_t epsilonUs,
            int64_t raceWindowUs,
            std::optional<int64_t> candidateLeaseStartUnifiedTsUs = std::nullopt)
        {
            (void)otherHostId;
            MotionLeaseDecision decision{};

            auto const ts = candidateLeaseStartUnifiedTsUs.value_or(eventUnifiedTsUs);
            bool const same = UnifiedEventPrecedence::CompareAsciiLower(candidateHostId, m_holderHostId) == 0;
            bool const before = !same && !m_holderHostId.empty() && UnifiedEventPrecedence::Compare(
                ts, candidateOs, candidateHostId, 0, m_leaseStartUnifiedTsUs,
                m_holderOs.empty() ? otherOs : std::string_view(m_holderOs), m_holderHostId,
                0, epsilonUs) == UnifiedEventPrecedence::Order::Before;
            auto const action = md_kvm_lease(nowMonoUs, m_lastActivityMonoUs, m_leaseAcquiredMonoUs,
                raceWindowUs, m_holderButtonsMask, !m_holderHostId.empty(), same, isPhysicalAction, before);
            if (action == 0)
            {
                Reset();
                decision.action = MotionLeaseAction::IgnoreNonPhysical;
            }
            else if (action == 1 || action == 3)
            {
                decision.action = action == 3 ? MotionLeaseAction::PreemptPrevious : MotionLeaseAction::AcquireNew;
                if (action == 3)
                {
                    decision.preemptedHolderHostId = m_holderHostId;
                    decision.buttonsToReleaseOnPreempt = m_holderButtonsMask;
                }
                InheritLease(candidateHostId, candidateOs, ts, nowMonoUs, buttonsMaskAfter);
            }
            else if (action == 2)
            {
                decision.action = MotionLeaseAction::AllowContinue;
                m_holderButtonsMask = buttonsMaskAfter;
                m_lastActivityMonoUs = nowMonoUs;
            }
            decision.activeHolderHostId = m_holderHostId;
            decision.shouldBroadcastLeaseSync = action == 1 || action == 3 || action == 5;
            return decision;
        }

        // 跨屏接缝移交时直接继承租约与按住的鼠标键，保证跨缝拖拽不断流（§3.1.2 规则 4）
        void InheritLease(
            std::string_view holderHostId,
            std::string_view holderOs,
            int64_t leaseStartUnifiedTsUs,
            int64_t nowMonoUs,
            uint8_t buttonsMask)
        {
            if (holderHostId.empty())
            {
                Reset();
                return;
            }
            m_holderHostId = std::string(holderHostId);
            m_holderOs = PeerProtocol::NormalizeOsTag(holderOs);
            m_leaseStartUnifiedTsUs = leaseStartUnifiedTsUs;
            m_leaseAcquiredMonoUs = nowMonoUs;
            m_lastActivityMonoUs = nowMonoUs;
            m_holderButtonsMask = buttonsMask;
        }

        // 非焦点端接收来自焦点端的 0x34 motion_lease_sync 更新本地镜像
        uint8_t ApplyRemoteLeaseSync(
            std::string_view owner, std::string_view os, int64_t start, int64_t now,
            int64_t epsilon, int64_t race)
        {
            if (owner.empty()) return 0;
            bool const same = UnifiedEventPrecedence::CompareAsciiLower(m_holderHostId, owner) == 0;
            auto decision = TryAcquireOrContinue(owner, os, m_holderHostId, m_holderOs, start, now,
                same ? m_holderButtonsMask : 0, true, epsilon, race);
            return decision.buttonsToReleaseOnPreempt;
        }

        void Reset() noexcept
        {
            m_holderHostId.clear();
            m_holderOs.clear();
            m_leaseStartUnifiedTsUs = 0;
            m_leaseAcquiredMonoUs = 0;
            m_lastActivityMonoUs = 0;
            m_holderButtonsMask = 0u;
        }

        bool operator==(MotionLeaseArbiter const&) const = default;

    private:
        std::string m_holderHostId;
        std::string m_holderOs;
        int64_t m_leaseStartUnifiedTsUs{ 0 };
        int64_t m_leaseAcquiredMonoUs{ 0 };
        int64_t m_lastActivityMonoUs{ 0 };
        uint8_t m_holderButtonsMask{ 0u };
    };

    // 256-bit 静态位图（32 字节，零堆分配，覆盖全部 USB HID Usage 0x00..0xFF）
    struct BitSet256
    {
        std::array<uint64_t, 4> words{};

        constexpr void Set(uint8_t bit) noexcept
        {
            words[bit >> 6u] |= (uint64_t{ 1 } << (bit & 63u));
        }

        constexpr void Clear(uint8_t bit) noexcept
        {
            words[bit >> 6u] &= ~(uint64_t{ 1 } << (bit & 63u));
        }

        constexpr bool Test(uint8_t bit) const noexcept
        {
            return (words[bit >> 6u] & (uint64_t{ 1 } << (bit & 63u))) != 0ULL;
        }

        constexpr bool Any() const noexcept
        {
            return (words[0] | words[1] | words[2] | words[3]) != 0ULL;
        }

        constexpr void Reset() noexcept
        {
            words = {};
        }

        constexpr bool operator==(BitSet256 const&) const = default;
    };

    enum class KeySource : uint8_t
    {
        Local = 0,
        Remote = 1,
    };

    inline constexpr bool IsModifierHidUsage(uint16_t hidUsage) noexcept
    {
        return hidUsage >= 0x00E0u && hidUsage <= 0x00E7u;
    }

    struct KeyTransition
    {
        bool shouldInjectToOs{ false };
        bool injectDown{ false };
        uint16_t hidUsage{ 0 };
        uint8_t effectiveModifiersMask{ 0u }; // bit0=0xE0(LCtrl)..bit7=0xE7(RGui)

        bool operator==(KeyTransition const&) const = default;
    };

    // 双键盘独立按键追踪与修饰键 OR-Gate 并集状态机（§4.4，零堆碎片 3 × 256-bit）
    class PerSourceKeyTracker
    {
    public:
        KeyTransition OnKey(
            KeySource source,
            uint16_t hidUsage,
            bool isDown,
            bool isNativePassthrough = false) noexcept
        {
            KeyTransition tx{};
            tx.hidUsage = hidUsage;
            tx.injectDown = isDown;
            if (hidUsage > 0x00FFu)
            {
                tx.effectiveModifiersMask = EffectiveModifiersMask();
                return tx;
            }

            uint8_t const bit = static_cast<uint8_t>(hidUsage);
            BitSet256& srcSet = (source == KeySource::Local) ? m_heldLocal : m_heldRemote;
            BitSet256 const& otherSet = (source == KeySource::Local) ? m_heldRemote : m_heldLocal;
            bool const nativeLocal = isNativePassthrough && (source == KeySource::Local);

            auto const result = md_kvm_key(hidUsage, isDown, otherSet.Test(bit), m_injectedOsState.Test(bit), nativeLocal);
            if (isDown)
            {
                srcSet.Set(bit);
                if (nativeLocal) m_nativePassthroughDown.Set(bit);
            }
            else
            {
                srcSet.Clear(bit);
                if (source == KeySource::Local) m_nativePassthroughDown.Clear(bit);
            }
            if (result & 1) m_injectedOsState.Set(bit);
            else m_injectedOsState.Clear(bit);
            tx.shouldInjectToOs = (result & 2) != 0;
            tx.effectiveModifiersMask = EffectiveModifiersMask();
            return tx;
        }

        uint8_t HeldModifiersMask(KeySource source) const noexcept
        {
            BitSet256 const& set = (source == KeySource::Local) ? m_heldLocal : m_heldRemote;
            uint8_t mask = 0u;
            for (uint8_t i = 0; i < 8u; ++i)
            {
                if (set.Test(static_cast<uint8_t>(0xE0u + i)))
                {
                    mask = static_cast<uint8_t>(mask | (1u << i));
                }
            }
            return mask;
        }

        uint8_t EffectiveModifiersMask() const noexcept
        {
            return static_cast<uint8_t>(HeldModifiersMask(KeySource::Local) | HeldModifiersMask(KeySource::Remote));
        }

        bool IsHeld(KeySource source, uint16_t hidUsage) const noexcept
        {
            if (hidUsage > 0x00FFu) return false;
            BitSet256 const& set = (source == KeySource::Local) ? m_heldLocal : m_heldRemote;
            return set.Test(static_cast<uint8_t>(hidUsage));
        }

        bool IsInjectedInOs(uint16_t hidUsage) const noexcept
        {
            if (hidUsage > 0x00FFu) return false;
            return m_injectedOsState.Test(static_cast<uint8_t>(hidUsage));
        }

        bool IsNativePassthroughDown(uint16_t hidUsage) const noexcept
        {
            if (hidUsage > 0x00FFu) return false;
            return m_nativePassthroughDown.Test(static_cast<uint8_t>(hidUsage));
        }

        bool HasAnyHeld() const noexcept
        {
            return m_heldLocal.Any() || m_heldRemote.Any() || m_injectedOsState.Any();
        }

        // 分源精准 KeyUpSweep：仅释放仅由 source 按住、而另一源未按住的键（heldKeys[src] \ heldKeys[other]）
        std::vector<uint16_t> SweepSource(KeySource source)
        {
            BitSet256& srcSet = (source == KeySource::Local) ? m_heldLocal : m_heldRemote;
            BitSet256 const& otherSet = (source == KeySource::Local) ? m_heldRemote : m_heldLocal;
            std::vector<uint16_t> toRelease;
            for (uint16_t h = 0; h < 256u; ++h)
            {
                uint8_t const bit = static_cast<uint8_t>(h);
                if (srcSet.Test(bit))
                {
                    srcSet.Clear(bit);
                    if (source == KeySource::Local)
                    {
                        m_nativePassthroughDown.Clear(bit);
                    }
                    if (!otherSet.Test(bit) && m_injectedOsState.Test(bit))
                    {
                        m_injectedOsState.Clear(bit);
                        toRelease.push_back(h);
                    }
                }
            }
            return toRelease;
        }

        // 全量 KeyUpSweep：释放 injectedOsState ∪ heldKeys[Local] ∪ heldKeys[Remote] 并归零全部位图
        std::vector<uint16_t> SweepAll()
        {
            std::vector<uint16_t> toRelease;
            for (uint16_t h = 0; h < 256u; ++h)
            {
                uint8_t const bit = static_cast<uint8_t>(h);
                if (m_injectedOsState.Test(bit) || m_heldLocal.Test(bit) || m_heldRemote.Test(bit))
                {
                    toRelease.push_back(h);
                }
            }
            Reset();
            return toRelease;
        }

        void Reset() noexcept
        {
            m_heldLocal.Reset();
            m_heldRemote.Reset();
            m_injectedOsState.Reset();
            m_nativePassthroughDown.Reset();
        }

        bool operator==(PerSourceKeyTracker const&) const = default;

    private:
        BitSet256 m_heldLocal{};
        BitSet256 m_heldRemote{};
        BitSet256 m_injectedOsState{};
        BitSet256 m_nativePassthroughDown{};
    };

    // 双键盘 500ms 共现检测 + 0ms 单盘直通 + Δ_hold (2~8ms) 微滑窗定序队列（§4.2，64 槽内联零堆碎片）
    struct MergedKeyEvent
    {
        KeySource source{ KeySource::Local };
        uint16_t hidUsage{ 0 };
        bool isDown{ false };
        bool isRepeat{ false };
        int64_t unifiedTsUs{ 0 };
        int64_t enqueueMonoUs{ 0 };
        uint32_t sourceSeq{ 0 };
        bool isPriorityHost{ false };
        UnifiedEventPrecedence::SortKey sortKey{};

        bool operator==(MergedKeyEvent const&) const = default;
    };

    class UnifiedKeyMergeQueue
    {
    public:
        static constexpr int64_t kCoActiveWindowUs = kDualKeyCoActiveWindowUs;
        static constexpr size_t kMaxQueueDepth = kKeyMergeMaxQueueDepth;

        struct EnqueueResult
        {
            bool passedThroughImmediately{ false };
            std::vector<MergedKeyEvent> readyToEmit;
        };

        static int64_t ComputeHoldWindowUs(int64_t minRttUs) noexcept
        {
            return md_kvm_hold_us(minRttUs);
        }

        bool Empty() const noexcept { return m_size == 0; }
        size_t Size() const noexcept { return m_size; }

        bool IsSourceActive(KeySource source, int64_t nowMonoUs) const noexcept
        {
            size_t const idx = static_cast<size_t>(source);
            return m_hasArrival[idx]
                && md_kvm_source_active(nowMonoUs, m_lastArrivalMonoUs[idx]);
        }

        bool IsCoActive(int64_t nowMonoUs) const noexcept
        {
            return IsSourceActive(KeySource::Local, nowMonoUs)
                && IsSourceActive(KeySource::Remote, nowMonoUs);
        }

        bool ShouldFastPath(KeySource source, int64_t nowMonoUs) const noexcept
        {
            if (m_size > 0)
            {
                return false;
            }
            KeySource const other = (source == KeySource::Local) ? KeySource::Remote : KeySource::Local;
            return !IsSourceActive(other, nowMonoUs);
        }

        // 记录单盘原生放行到达（供 InputService kHookEventFlagAlreadyPassedThrough 调用）
        void RecordNativePassthroughArrival(
            KeySource source,
            int64_t unifiedTsUs,
            int64_t nowMonoUs,
            uint32_t sourceSeq,
            bool isPriorityHost,
            int64_t epsilonUs) noexcept
        {
            size_t const idx = static_cast<size_t>(source);
            constexpr int64_t kLargeNegativeClockJumpUs = 1'000'000LL;
            if (m_hasLastUnifiedTs[idx] && unifiedTsUs + kLargeNegativeClockJumpUs < m_lastUnifiedTs[idx])
            {
                m_lastUnifiedTs[idx] = unifiedTsUs;
                m_hasMaxWatermark[idx] = false;
            }
            else if (m_hasLastUnifiedTs[idx] && unifiedTsUs < m_lastUnifiedTs[idx])
            {
                unifiedTsUs = m_lastUnifiedTs[idx];
            }
            m_hasLastUnifiedTs[idx] = true;
            m_lastUnifiedTs[idx] = unifiedTsUs;
            m_hasArrival[idx] = true;
            m_lastArrivalMonoUs[idx] = nowMonoUs;
            auto const key = UnifiedEventPrecedence::MakeSortKey(unifiedTsUs, isPriorityHost, sourceSeq, epsilonUs);
            if (!m_hasMaxWatermark[idx] || m_maxWatermarkKey[idx] < key)
            {
                m_hasMaxWatermark[idx] = true;
                m_maxWatermarkKey[idx] = key;
            }
        }

        EnqueueResult Push(
            KeySource source,
            uint16_t hidUsage,
            bool isDown,
            bool isRepeat,
            int64_t unifiedTsUs,
            int64_t nowMonoUs,
            uint32_t sourceSeq,
            bool isPriorityHost,
            int64_t epsilonUs,
            int64_t minRttUs)
        {
            EnqueueResult result{};
            size_t const idx = static_cast<size_t>(source);

            // 同源时间戳单调非减钳位（首轮 0x35 负偏移收敛回退 > 1s 时自动重锚，防止高水位锁死）
            constexpr int64_t kLargeNegativeClockJumpUs = 1'000'000LL;
            if (m_hasLastUnifiedTs[idx] && unifiedTsUs + kLargeNegativeClockJumpUs < m_lastUnifiedTs[idx])
            {
                m_lastUnifiedTs[idx] = unifiedTsUs;
                m_hasMaxWatermark[idx] = false;
            }
            else if (m_hasLastUnifiedTs[idx] && unifiedTsUs < m_lastUnifiedTs[idx])
            {
                unifiedTsUs = m_lastUnifiedTs[idx];
            }
            m_hasLastUnifiedTs[idx] = true;
            m_lastUnifiedTs[idx] = unifiedTsUs;

            bool const fastPath = ShouldFastPath(source, nowMonoUs);

            m_hasArrival[idx] = true;
            m_lastArrivalMonoUs[idx] = nowMonoUs;

            UnifiedEventPrecedence::SortKey const sortKey = UnifiedEventPrecedence::MakeSortKey(
                unifiedTsUs, isPriorityHost, sourceSeq, epsilonUs);
            if (!m_hasMaxWatermark[idx] || m_maxWatermarkKey[idx] < sortKey)
            {
                m_hasMaxWatermark[idx] = true;
                m_maxWatermarkKey[idx] = sortKey;
            }

            MergedKeyEvent ev{};
            ev.source = source;
            ev.hidUsage = hidUsage;
            ev.isDown = isDown;
            ev.isRepeat = isRepeat;
            ev.unifiedTsUs = unifiedTsUs;
            ev.enqueueMonoUs = nowMonoUs;
            ev.sourceSeq = sourceSeq;
            ev.isPriorityHost = isPriorityHost;
            ev.sortKey = sortKey;

            if (fastPath)
            {
                result.passedThroughImmediately = true;
                result.readyToEmit.push_back(ev);
                return result;
            }

            // 按严格全序三元组插入 64+1 槽内联有序缓冲
            size_t insertPos = m_size;
            while (insertPos > 0 && ev.sortKey < m_items[insertPos - 1u].sortKey)
            {
                m_items[insertPos] = m_items[insertPos - 1u];
                --insertPos;
            }
            m_items[insertPos] = ev;
            ++m_size;

            result.readyToEmit = DrainReady(nowMonoUs, minRttUs);
            return result;
        }

        std::vector<MergedKeyEvent> DrainReady(int64_t nowMonoUs, int64_t minRttUs)
        {
            std::vector<MergedKeyEvent> out;

            while (m_size > 0)
            {
                MergedKeyEvent const& head = m_items[0];
                KeySource const otherSrc = (head.source == KeySource::Local) ? KeySource::Remote : KeySource::Local;
                size_t const otherIdx = static_cast<size_t>(otherSrc);
                bool const watermarkSurpassed = m_hasMaxWatermark[otherIdx]
                    && IsSourceActive(otherSrc, nowMonoUs)
                    && (head.sortKey < m_maxWatermarkKey[otherIdx]);

                if (!md_kvm_ready(nowMonoUs, head.enqueueMonoUs, minRttUs, m_size, watermarkSurpassed))
                {
                    break;
                }
                out.push_back(head);
                for (size_t i = 1; i < m_size; ++i)
                {
                    m_items[i - 1u] = m_items[i];
                }
                --m_size;
            }
            return out;
        }

        std::vector<MergedKeyEvent> DrainAll()
        {
            std::vector<MergedKeyEvent> out;
            out.reserve(m_size);
            for (size_t i = 0; i < m_size; ++i)
            {
                out.push_back(m_items[i]);
            }
            m_size = 0;
            return out;
        }

        std::optional<int64_t> NextDeadlineMonoUs(int64_t minRttUs) const noexcept
        {
            if (m_size == 0)
            {
                return std::nullopt;
            }
            return m_items[0].enqueueMonoUs + ComputeHoldWindowUs(minRttUs);
        }

        void ClearQueuedOnly() noexcept
        {
            m_size = 0;
        }

        void Reset() noexcept
        {
            m_size = 0;
            m_hasArrival = { false, false };
            m_lastArrivalMonoUs = { 0, 0 };
            m_hasMaxWatermark = { false, false };
            m_maxWatermarkKey = {};
            m_hasLastUnifiedTs = { false, false };
            m_lastUnifiedTs = { 0, 0 };
        }

    private:
        std::array<MergedKeyEvent, kMaxQueueDepth + 1u> m_items{};
        size_t m_size{ 0 };
        std::array<bool, 2> m_hasArrival{ false, false };
        std::array<int64_t, 2> m_lastArrivalMonoUs{ 0, 0 };
        std::array<bool, 2> m_hasMaxWatermark{ false, false };
        std::array<UnifiedEventPrecedence::SortKey, 2> m_maxWatermarkKey{};
        std::array<bool, 2> m_hasLastUnifiedTs{ false, false };
        std::array<int64_t, 2> m_lastUnifiedTs{ 0, 0 };
    };

    // 实屏标尺校准驱动端去角色化解析（§6.2.4）
    enum class PoolMode : uint8_t
    {
        Locked = 0,
        PooledOpen = 1,
        PooledCursorLocked = 2,
    };

    inline std::string ResolveCalibrationActiveDriverHostId(
        PoolMode poolMode,
        std::string_view activeLeaseOwnerHostId,
        std::string_view activeFocusHostId,
        std::string_view localHostId)
    {
        if (poolMode != PoolMode::Locked)
        {
            if (!activeLeaseOwnerHostId.empty())
            {
                return std::string(activeLeaseOwnerHostId);
            }
            if (!activeFocusHostId.empty())
            {
                return std::string(activeFocusHostId);
            }
        }
        return std::string(localHostId);
    }

    // =========================================================================
    // 6. PortHostSync 活跃对端显示器门控 & 双向物理毫米边缝几何解析
    // =========================================================================

    inline size_t CountActiveDisplays(PeerProtocol::PeerHostTopology const& topo) noexcept
    {
        size_t count = 0;
        for (auto const& d : topo.displays)
        {
            if (d.isActive) ++count;
        }
        return count;
    }

    inline bool HasActivePeerDisplay(PeerProtocol::PeerHostTopology const* peerTopology) noexcept
    {
        if (!peerTopology) return false;
        if (peerTopology->activeDisplayCount <= 0) return false;
        return CountActiveDisplays(*peerTopology) > 0;
    }

    inline std::string_view TrimAsciiWhitespace(std::string_view sv) noexcept
    {
        while (!sv.empty()
            && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n'))
        {
            sv.remove_prefix(1);
        }
        while (!sv.empty()
            && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n'))
        {
            sv.remove_suffix(1);
        }
        return sv;
    }

    inline bool EqualsAsciiCaseInsensitiveTrimmed(std::string_view a, std::string_view b) noexcept
    {
        a = TrimAsciiWhitespace(a);
        b = TrimAsciiWhitespace(b);
        if (a.empty() || a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i)
        {
            unsigned char ca = static_cast<unsigned char>(a[i]);
            unsigned char cb = static_cast<unsigned char>(b[i]);
            if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca - 'A' + 'a');
            if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb - 'A' + 'a');
            if (ca != cb) return false;
        }
        return true;
    }

    inline bool IsSamePhysicalDisplay(
        PeerProtocol::PeerDisplayDescriptor const& a,
        PeerProtocol::PeerDisplayDescriptor const& b) noexcept
    {
        if (EqualsAsciiCaseInsensitiveTrimmed(a.smartMonitorId, b.smartMonitorId))
        {
            return true;
        }
        if (a.serialNumber != 0
            && a.serialNumber == b.serialNumber
            && EqualsAsciiCaseInsensitiveTrimmed(a.pnpId, b.pnpId))
        {
            return true;
        }
        return false;
    }

    inline bool HasIndependentActivePeerDisplay(
        PeerProtocol::PeerHostTopology const& localTopology,
        PeerProtocol::PeerHostTopology const* peerTopology) noexcept
    {
        if (!HasActivePeerDisplay(peerTopology))
        {
            return false;
        }
        for (auto const& peerDisp : peerTopology->displays)
        {
            if (!peerDisp.isActive) continue;
            bool ownedByLocal = false;
            for (auto const& localDisp : localTopology.displays)
            {
                if (!localDisp.isActive) continue;
                if (IsSamePhysicalDisplay(localDisp, peerDisp))
                {
                    ownedByLocal = true;
                    break;
                }
            }
            if (!ownedByLocal)
            {
                return true;
            }
        }
        return false;
    }

    inline PeerProtocol::PeerDisplayDescriptor const* FindDisplayByKey(
        PeerProtocol::PeerHostTopology const& topo,
        std::string_view displayKey,
        bool requireActive = true) noexcept
    {
        if (!displayKey.empty())
        {
            for (auto const& d : topo.displays)
            {
                if (d.displayKey == displayKey && (!requireActive || d.isActive))
                {
                    return &d;
                }
            }
        }
        // 回退到首块活跃屏
        for (auto const& d : topo.displays)
        {
            if (!requireActive || d.isActive) return &d;
        }
        return nullptr;
    }

    struct ResolvedCrossingGeometry
    {
        bool valid{ false };
        bool localIsAnchor{ true };
        bool isInternalLocalSeam{ false };
        bool startBackedByLocalDisplay{ false };
        bool endBackedByLocalDisplay{ false };
        PeerLayout::AdjacencyEdge localExitEdge{ PeerLayout::AdjacencyEdge::Right };
        PeerLayout::AdjacencyEdge edgeOnAnchor{ PeerLayout::AdjacencyEdge::Right };
        double offsetMm{ 0.0 };
        PeerProtocol::PeerDisplayDescriptor localDisplay{};
        PeerProtocol::PeerDisplayDescriptor peerDisplay{};
        PeerLayout::OverlapSeam seam{};

        // 本地退出边缝的逻辑坐标区间 [seamStartLogical, seamEndLogical]
        double LocalSeamStart() const noexcept
        {
            return localIsAnchor ? seam.anchorStartLogical : seam.peerStartLogical;
        }
        double LocalSeamEnd() const noexcept
        {
            return localIsAnchor ? seam.anchorEndLogical : seam.peerEndLogical;
        }
    };

    struct AdjacentLocalBackingInfo
    {
        bool isInternal{ false };
        bool startBacked{ false };
        bool endBacked{ false };
    };

    inline AdjacentLocalBackingInfo InspectAdjacentLocalDisplayBacking(
        PeerProtocol::PeerHostTopology const& localTopology,
        PeerProtocol::PeerDisplayDescriptor const& d,
        PeerLayout::AdjacencyEdge edge,
        double seamStartLogical,
        double seamEndLogical) noexcept
    {
        constexpr double kEdgeGapTol = 4.0;
        double const leftEdge = d.boundsX;
        double const rightBoundary = d.boundsX + (std::max)(1.0, d.boundsW);
        double const topEdge = d.boundsY;
        double const bottomBoundary = d.boundsY + (std::max)(1.0, d.boundsH);
        double const rawMin = (std::min)(seamStartLogical, seamEndLogical);
        double const rawMax = (std::max)(seamStartLogical, seamEndLogical);
        double const startCornerEnd = (std::min)(rawMax, rawMin + kCornerDeadzoneInsetLogical);
        double const endCornerStart = (std::max)(rawMin, rawMax - kCornerDeadzoneInsetLogical);

        AdjacentLocalBackingInfo info{};
        for (auto const& other : localTopology.displays)
        {
            if (!other.isActive || other.displayKey == d.displayKey) continue;
            double const oLeft = other.boundsX;
            double const oRight = other.boundsX + (std::max)(1.0, other.boundsW);
            double const oTop = other.boundsY;
            double const oBottom = other.boundsY + (std::max)(1.0, other.boundsH);

            bool touches = false;
            double otherStart = 0.0;
            double otherEnd = 0.0;
            double selfStart = 0.0;
            double selfEnd = 0.0;

            switch (edge)
            {
            case PeerLayout::AdjacencyEdge::Right:
                touches = (std::fabs(oLeft - rightBoundary) <= kEdgeGapTol);
                otherStart = oTop; otherEnd = oBottom; selfStart = topEdge; selfEnd = bottomBoundary;
                break;
            case PeerLayout::AdjacencyEdge::Left:
                touches = (std::fabs(oRight - leftEdge) <= kEdgeGapTol);
                otherStart = oTop; otherEnd = oBottom; selfStart = topEdge; selfEnd = bottomBoundary;
                break;
            case PeerLayout::AdjacencyEdge::Bottom:
                touches = (std::fabs(oTop - bottomBoundary) <= kEdgeGapTol);
                otherStart = oLeft; otherEnd = oRight; selfStart = leftEdge; selfEnd = rightBoundary;
                break;
            case PeerLayout::AdjacencyEdge::Top:
                touches = (std::fabs(oBottom - topEdge) <= kEdgeGapTol);
                otherStart = oLeft; otherEnd = oRight; selfStart = leftEdge; selfEnd = rightBoundary;
                break;
            }

            if (!touches || ((std::min)(otherEnd, selfEnd) - (std::max)(otherStart, selfStart)) <= 0.5)
            {
                continue;
            }
            info.isInternal = true;
            if (otherEnd > rawMin + 0.5 && otherStart < startCornerEnd - 0.5)
            {
                info.startBacked = true;
            }
            if (otherEnd > endCornerStart + 0.5 && otherStart < rawMax - 0.5)
            {
                info.endBacked = true;
            }
        }
        return info;
    }

    struct BlockedLocalBoundary
    {
        PeerProtocol::PeerDisplayDescriptor sourceDisplay{};
        PeerProtocol::PeerDisplayDescriptor neighborDisplay{};
        PeerLayout::AdjacencyEdge sourceEdge{ PeerLayout::AdjacencyEdge::Right };
        double osOverlapStartLogical{ 0.0 };
        double osOverlapEndLogical{ 0.0 };
    };

    inline std::vector<BlockedLocalBoundary> ResolveBlockedLocalBoundaries(
        std::string_view localHostId,
        PeerProtocol::PeerHostTopology const& localTopology,
        std::vector<ResolvedCrossingGeometry> const& activeGeometries,
        PeerProtocol::UnifiedWorkspaceLayout const* unifiedLayout)
    {
        std::vector<BlockedLocalBoundary> blocked;
        if (activeGeometries.empty() || CountActiveDisplays(localTopology) < 2)
        {
            return blocked;
        }

        std::set<std::string> physicalIntraHostPairs;
        bool hasAuthoritativePhysicalPositions = false;
        if (unifiedLayout != nullptr)
        {
            auto hasExactActiveLocal = [&](std::string_view key) noexcept -> bool {
                if (key.empty()) return false;
                for (auto const& d : localTopology.displays)
                {
                    if (d.isActive && d.displayKey == key) return true;
                }
                return false;
            };
            std::vector<PeerProtocol::UnifiedDisplayPlacement const*> localPlacements;
            for (auto const& p : unifiedLayout->displays)
            {
                if (p.hostId == localHostId && hasExactActiveLocal(p.displayKey))
                {
                    localPlacements.push_back(&p);
                }
            }
            if (localPlacements.size() >= 2u)
            {
                hasAuthoritativePhysicalPositions = true;
                constexpr double kTouchGapMaxMm = 15.0;
                constexpr double kMinOverlapMm = 20.0;
                for (size_t i = 0; i < localPlacements.size(); ++i)
                {
                    auto const& a = *localPlacements[i];
                    double const aMaxX = a.xMm + a.widthMm;
                    double const aMaxY = a.yMm + a.heightMm;
                    for (size_t j = 0; j < localPlacements.size(); ++j)
                    {
                        if (i == j) continue;
                        auto const& b = *localPlacements[j];
                        double const bMaxX = b.xMm + b.widthMm;
                        double const bMaxY = b.yMm + b.heightMm;
                        double const vOverlap = (std::min)(aMaxY, bMaxY) - (std::max)(a.yMm, b.yMm);
                        double const hOverlap = (std::min)(aMaxX, bMaxX) - (std::max)(a.xMm, b.xMm);
                        if (std::fabs(b.xMm - aMaxX) <= kTouchGapMaxMm && vOverlap >= kMinOverlapMm)
                        {
                            physicalIntraHostPairs.insert(a.displayKey + "|R|" + b.displayKey);
                        }
                        if (std::fabs(bMaxX - a.xMm) <= kTouchGapMaxMm && vOverlap >= kMinOverlapMm)
                        {
                            physicalIntraHostPairs.insert(a.displayKey + "|L|" + b.displayKey);
                        }
                        if (std::fabs(b.yMm - aMaxY) <= kTouchGapMaxMm && hOverlap >= kMinOverlapMm)
                        {
                            physicalIntraHostPairs.insert(a.displayKey + "|B|" + b.displayKey);
                        }
                        if (std::fabs(bMaxY - a.yMm) <= kTouchGapMaxMm && hOverlap >= kMinOverlapMm)
                        {
                            physicalIntraHostPairs.insert(a.displayKey + "|T|" + b.displayKey);
                        }
                    }
                }
            }
        }

        auto edgeCode = [](PeerLayout::AdjacencyEdge e) noexcept -> char const* {
            switch (e)
            {
            case PeerLayout::AdjacencyEdge::Right:  return "R";
            case PeerLayout::AdjacencyEdge::Left:   return "L";
            case PeerLayout::AdjacencyEdge::Bottom: return "B";
            case PeerLayout::AdjacencyEdge::Top:    return "T";
            }
            return "R";
        };

        constexpr double kEdgeGapTol = 4.0;
        for (auto const& src : localTopology.displays)
        {
            if (!src.isActive) continue;
            double const minX = src.boundsX;
            double const maxX = minX + (std::max)(1.0, src.boundsW);
            double const minY = src.boundsY;
            double const maxY = minY + (std::max)(1.0, src.boundsH);

            for (auto const& dst : localTopology.displays)
            {
                if (!dst.isActive || dst.displayKey == src.displayKey) continue;
                double const dMinX = dst.boundsX;
                double const dMaxX = dMinX + (std::max)(1.0, dst.boundsW);
                double const dMinY = dst.boundsY;
                double const dMaxY = dMinY + (std::max)(1.0, dst.boundsH);

                struct Candidate
                {
                    PeerLayout::AdjacencyEdge edge;
                    bool touches;
                    double ovStart;
                    double ovEnd;
                };
                std::array<Candidate, 4> const candidates = {{
                    { PeerLayout::AdjacencyEdge::Right,  std::fabs(dMinX - maxX) <= kEdgeGapTol, (std::max)(minY, dMinY), (std::min)(maxY, dMaxY) },
                    { PeerLayout::AdjacencyEdge::Left,   std::fabs(dMaxX - minX) <= kEdgeGapTol, (std::max)(minY, dMinY), (std::min)(maxY, dMaxY) },
                    { PeerLayout::AdjacencyEdge::Bottom, std::fabs(dMinY - maxY) <= kEdgeGapTol, (std::max)(minX, dMinX), (std::min)(maxX, dMaxX) },
                    { PeerLayout::AdjacencyEdge::Top,    std::fabs(dMaxY - minY) <= kEdgeGapTol, (std::max)(minX, dMinX), (std::min)(maxX, dMaxX) },
                }};

                for (auto const& c : candidates)
                {
                    if (!c.touches || (c.ovEnd - c.ovStart) <= 0.5) continue;
                    std::string const pairKey = src.displayKey + "|" + edgeCode(c.edge) + "|" + dst.displayKey;
                    if (hasAuthoritativePhysicalPositions)
                    {
                        if (physicalIntraHostPairs.count(pairKey) > 0u)
                        {
                            continue;
                        }
                    }
                    else
                    {
                        bool occupiedByPeer = false;
                        PeerLayout::AdjacencyEdge const opp = PeerLayout::OppositeEdge(c.edge);
                        for (auto const& g : activeGeometries)
                        {
                            if ((g.localDisplay.displayKey == src.displayKey && g.localExitEdge == c.edge)
                                || (g.localDisplay.displayKey == dst.displayKey && g.localExitEdge == opp))
                            {
                                occupiedByPeer = true;
                                break;
                            }
                        }
                        if (!occupiedByPeer)
                        {
                            continue;
                        }
                    }
                    BlockedLocalBoundary b{};
                    b.sourceDisplay = src;
                    b.neighborDisplay = dst;
                    b.sourceEdge = c.edge;
                    b.osOverlapStartLogical = c.ovStart;
                    b.osOverlapEndLogical = c.ovEnd;
                    blocked.push_back(std::move(b));
                }
            }
        }
        return blocked;
    }

    inline bool HasAdjacentLocalDisplay(
        PeerProtocol::PeerHostTopology const& localTopology,
        PeerProtocol::PeerDisplayDescriptor const& d,
        PeerLayout::AdjacencyEdge edge) noexcept
    {
        constexpr double kEdgeGapTol = 4.0;
        double const leftEdge = d.boundsX;
        double const rightBoundary = d.boundsX + std::max(1.0, d.boundsW);
        double const topEdge = d.boundsY;
        double const bottomBoundary = d.boundsY + std::max(1.0, d.boundsH);

        for (auto const& other : localTopology.displays)
        {
            if (!other.isActive || other.displayKey == d.displayKey) continue;
            double const oLeft = other.boundsX;
            double const oRight = other.boundsX + std::max(1.0, other.boundsW);
            double const oTop = other.boundsY;
            double const oBottom = other.boundsY + std::max(1.0, other.boundsH);

            switch (edge)
            {
            case PeerLayout::AdjacencyEdge::Right:
                if (std::fabs(oLeft - rightBoundary) <= kEdgeGapTol && oBottom > topEdge && oTop < bottomBoundary)
                    return true;
                break;
            case PeerLayout::AdjacencyEdge::Left:
                if (std::fabs(oRight - leftEdge) <= kEdgeGapTol && oBottom > topEdge && oTop < bottomBoundary)
                    return true;
                break;
            case PeerLayout::AdjacencyEdge::Bottom:
                if (std::fabs(oTop - bottomBoundary) <= kEdgeGapTol && oRight > leftEdge && oLeft < rightBoundary)
                    return true;
                break;
            case PeerLayout::AdjacencyEdge::Top:
                if (std::fabs(oBottom - topEdge) <= kEdgeGapTol && oRight > leftEdge && oLeft < rightBoundary)
                    return true;
                break;
            }
        }
        return false;
    }

    inline ResolvedCrossingGeometry ResolveCrossingGeometry(
        std::string_view localHostId,
        PeerProtocol::PeerHostTopology const& localTopology,
        PeerProtocol::PeerHostTopology const* peerTopology,
        PeerProtocol::SharedPeerLayout const& layout)
    {
        ResolvedCrossingGeometry out{};
        if (!HasActivePeerDisplay(peerTopology) || CountActiveDisplays(localTopology) == 0)
        {
            return out;
        }

        auto const& adj = layout.adjacency;
        bool localIsAnchor = true;
        if (!adj.peerHostId.empty() && adj.peerHostId == localHostId && adj.anchorHostId != localHostId)
        {
            localIsAnchor = false;
        }

        std::string_view localKey = localIsAnchor ? std::string_view(adj.anchorDisplayKey) : std::string_view(adj.peerDisplayKey);
        std::string_view peerKey = localIsAnchor ? std::string_view(adj.peerDisplayKey) : std::string_view(adj.anchorDisplayKey);

        auto const* localDisp = FindDisplayByKey(localTopology, localKey, true);
        auto const* peerDisp = FindDisplayByKey(*peerTopology, peerKey, true);
        if (!localDisp || !peerDisp)
        {
            return out;
        }

        PeerLayout::AdjacencyEdge edgeOnAnchor = PeerLayout::ParseEdge(adj.edgeOnAnchor);
        PeerProtocol::PeerDisplayDescriptor const& anchorDisp = localIsAnchor ? *localDisp : *peerDisp;
        PeerProtocol::PeerDisplayDescriptor const& otherDisp = localIsAnchor ? *peerDisp : *localDisp;

        auto seam = PeerLayout::ComputeOverlapSeam(anchorDisp, otherDisp, edgeOnAnchor, adj.offsetMm);
        if (!seam.hasOverlap)
        {
            return out;
        }

        out.valid = true;
        out.localIsAnchor = localIsAnchor;
        out.edgeOnAnchor = edgeOnAnchor;
        out.localExitEdge = localIsAnchor ? edgeOnAnchor : PeerLayout::OppositeEdge(edgeOnAnchor);
        out.offsetMm = adj.offsetMm;
        out.localDisplay = *localDisp;
        out.peerDisplay = *peerDisp;
        out.seam = seam;
        auto const backing = InspectAdjacentLocalDisplayBacking(
            localTopology, *localDisp, out.localExitEdge, out.LocalSeamStart(), out.LocalSeamEnd());
        out.isInternalLocalSeam = backing.isInternal;
        out.startBackedByLocalDisplay = backing.startBacked;
        out.endBackedByLocalDisplay = backing.endBacked;
        return out;
    }

    inline PeerProtocol::PeerDisplayDescriptor const* FindExactActiveDisplayByKey(
        PeerProtocol::PeerHostTopology const& topo,
        std::string_view displayKey) noexcept
    {
        if (displayKey.empty()) return nullptr;
        for (auto const& d : topo.displays)
        {
            if (d.isActive && d.displayKey == displayKey)
            {
                return &d;
            }
        }
        return nullptr;
    }

    // Section 3.5: 从 UnifiedWorkspaceLayout 解析全部跨主机相切屏幕边缝（支持内置屏与多台外接屏）
    inline std::vector<ResolvedCrossingGeometry> ResolveUnifiedCrossingGeometries(
        std::string_view localHostId,
        PeerProtocol::PeerHostTopology const& localTopology,
        PeerProtocol::PeerHostTopology const* peerTopology,
        PeerProtocol::UnifiedWorkspaceLayout const& unifiedLayout)
    {
        std::vector<ResolvedCrossingGeometry> out;
        if (!HasActivePeerDisplay(peerTopology) || CountActiveDisplays(localTopology) == 0)
        {
            return out;
        }
        auto seams = PeerLayout::ResolveUnifiedCrossHostSeams(unifiedLayout, localHostId);
        out.reserve(seams.size());
        for (auto const& s : seams)
        {
            auto const* localDisp = FindExactActiveDisplayByKey(localTopology, s.localDisplayKey);
            auto const* peerDisp = FindExactActiveDisplayByKey(*peerTopology, s.peerDisplayKey);
            if (!localDisp || !peerDisp) continue;

            auto overlapSeam = PeerLayout::ComputeOverlapSeam(*localDisp, *peerDisp, s.localExitEdge, s.offsetMm);
            if (!overlapSeam.hasOverlap) continue;

            ResolvedCrossingGeometry g{};
            g.valid = true;
            g.localIsAnchor = true;
            g.edgeOnAnchor = s.localExitEdge;
            g.localExitEdge = s.localExitEdge;
            g.offsetMm = s.offsetMm;
            g.localDisplay = *localDisp;
            g.peerDisplay = *peerDisp;
            g.seam = overlapSeam;
            auto const backing = InspectAdjacentLocalDisplayBacking(
                localTopology, *localDisp, g.localExitEdge, g.LocalSeamStart(), g.LocalSeamEnd());
            g.isInternalLocalSeam = backing.isInternal;
            g.startBackedByLocalDisplay = backing.startBacked;
            g.endBackedByLocalDisplay = backing.endBacked;
            out.push_back(std::move(g));
        }

        // 严格保持物理毫米重叠段（ComputeOverlapSeam），不做全边扩展，确保跨屏检测与翡翠绿导轨 100% 忠于真实物理重叠。
        return out;
    }

    inline double EffectiveCalibrationDpiScale(PeerProtocol::PeerDisplayDescriptor const& d) noexcept
    {
        return std::clamp(PeerLayout::EffectiveBoundsDpiScale(d), 1.0, 4.0);
    }

    inline double CalibrationEntryInsetForEdge(
        PeerProtocol::PeerDisplayDescriptor const& d,
        PeerLayout::AdjacencyEdge edge) noexcept
    {
        double const span = (edge == PeerLayout::AdjacencyEdge::Left || edge == PeerLayout::AdjacencyEdge::Right)
            ? (std::max)(1.0, d.boundsW)
            : (std::max)(1.0, d.boundsH);
        double const scale = EffectiveCalibrationDpiScale(d);
        double const rawInset = kCalibrationEntryInsetDip * scale;
        double const maxByRatio = span * kCalibrationEntryInsetMaxSpanRatio;
        double const maxByHalf = (std::max)(0.0, (span - 1.0) * 0.5);
        return (std::min)(rawInset, (std::min)(maxByRatio, maxByHalf));
    }

    inline double ClampInsetInsideEdge(
        double origin,
        double span,
        bool nearStartEdge,
        double inset = kEntryEdgeInsetLogical) noexcept
    {
        double safeSpan = (std::max)(1.0, span);
        double effectiveInset = (std::min)((std::max)(0.0, inset), (std::max)(0.0, (safeSpan - 1.0) * 0.5));
        if (nearStartEdge)
        {
            return PeerLayout::ClampLogicalCoord(origin + effectiveInset, origin, safeSpan);
        }
        return PeerLayout::ClampLogicalCoord(origin + safeSpan - 1.0 - effectiveInset, origin, safeSpan);
    }

    // 计算点到指定屏幕边缘的向内法向距离（正值 = 屏幕内侧，负值 = 越出该边缘外侧）
    inline double InwardDistanceFromEdge(
        PeerProtocol::PeerDisplayDescriptor const& d,
        PeerLayout::AdjacencyEdge edge,
        double x,
        double y) noexcept
    {
        double const leftEdge = d.boundsX;
        double const rightEdge = d.boundsX + (std::max)(1.0, d.boundsW) - 1.0;
        double const topEdge = d.boundsY;
        double const bottomEdge = d.boundsY + (std::max)(1.0, d.boundsH) - 1.0;
        switch (edge)
        {
        case PeerLayout::AdjacencyEdge::Left:   return x - leftEdge;
        case PeerLayout::AdjacencyEdge::Right:  return rightEdge - x;
        case PeerLayout::AdjacencyEdge::Top:    return y - topEdge;
        case PeerLayout::AdjacencyEdge::Bottom: return bottomEdge - y;
        }
        return 0.0;
    }

    // 对入站落点按匹配边缝执行 max(inset, 指定内缩深度) 钳位（常态 6.0，校准期 DPI 感知深落点）
    inline std::pair<double, double> ClampEntryPointInset(
        PeerProtocol::PeerDisplayDescriptor const& d,
        PeerLayout::AdjacencyEdge enteredEdge,
        double x,
        double y,
        double inset = kEntryEdgeInsetLogical) noexcept
    {
        double const safeInset = (std::max)(0.0, inset);
        if (InwardDistanceFromEdge(d, enteredEdge, x, y) < safeInset)
        {
            switch (enteredEdge)
            {
            case PeerLayout::AdjacencyEdge::Left:
                x = ClampInsetInsideEdge(d.boundsX, d.boundsW, true, safeInset);
                break;
            case PeerLayout::AdjacencyEdge::Right:
                x = ClampInsetInsideEdge(d.boundsX, d.boundsW, false, safeInset);
                break;
            case PeerLayout::AdjacencyEdge::Top:
                y = ClampInsetInsideEdge(d.boundsY, d.boundsH, true, safeInset);
                break;
            case PeerLayout::AdjacencyEdge::Bottom:
                y = ClampInsetInsideEdge(d.boundsY, d.boundsH, false, safeInset);
                break;
            }
        }
        return { x, y };
    }

    // 计算当前帧沿指定边缝向外的推力增量与位移增量（正值 = 朝该边缘外推，负值 = 向屏幕内撤退）
    inline std::pair<double, double> ComputeOutwardDeltasForEdge(
        PeerLayout::AdjacencyEdge edge,
        std::optional<std::pair<double, double>> const& prevPt,
        double cursorX,
        double cursorY,
        int32_t pushDx,
        int32_t pushDy) noexcept
    {
        double posDeltaOut = 0.0;
        double pushDeltaOut = 0.0;
        switch (edge)
        {
        case PeerLayout::AdjacencyEdge::Left:
            if (prevPt.has_value()) posDeltaOut = prevPt->first - cursorX;
            pushDeltaOut = -static_cast<double>(pushDx);
            break;
        case PeerLayout::AdjacencyEdge::Right:
            if (prevPt.has_value()) posDeltaOut = cursorX - prevPt->first;
            pushDeltaOut = static_cast<double>(pushDx);
            break;
        case PeerLayout::AdjacencyEdge::Top:
            if (prevPt.has_value()) posDeltaOut = prevPt->second - cursorY;
            pushDeltaOut = -static_cast<double>(pushDy);
            break;
        case PeerLayout::AdjacencyEdge::Bottom:
            if (prevPt.has_value()) posDeltaOut = cursorY - prevPt->second;
            pushDeltaOut = static_cast<double>(pushDy);
            break;
        }
        return { posDeltaOut, pushDeltaOut };
    }

    // 四层防反弹门控：仅保护刚进入的 (displayKey, enteredEdge)，零影响对侧或其他屏幕
    // - Layer 1: 6.0 逻辑单位几何落点内缩 vs 3.0 命中带（3.0 逻辑单位死区）
    // - Layer 2: 硬驻留 nowMs - landedAtMs < 28ms 拦截同边反向
    // - Layer 3 (路径 A): 向内法向距离 dPerp >= 14.0 置 spatialCleared = true 解锁
    // - Layer 4 (路径 B): 未达 14.0 但已满 28ms 时，朝进入边外推步长累加 outwardAccum（向内移动立即归零），>= 10.0 解锁
    struct EntryBounceGuard
    {
        bool active{ false };
        std::string displayKey;
        PeerLayout::AdjacencyEdge enteredEdge{ PeerLayout::AdjacencyEdge::Left };
        uint64_t landedAtMs{ 0 };
        bool spatialCleared{ false };
        double outwardAccum{ 0.0 };
        std::optional<double> enteredEdgeCoord;

        static double EdgeCoordinate(
            PeerProtocol::PeerDisplayDescriptor const& d,
            PeerLayout::AdjacencyEdge edge) noexcept
        {
            switch (edge)
            {
            case PeerLayout::AdjacencyEdge::Left:   return d.boundsX;
            case PeerLayout::AdjacencyEdge::Right:  return d.boundsX + (std::max)(1.0, d.boundsW);
            case PeerLayout::AdjacencyEdge::Top:    return d.boundsY;
            case PeerLayout::AdjacencyEdge::Bottom: return d.boundsY + (std::max)(1.0, d.boundsH);
            }
            return d.boundsX;
        }

        void Arm(
            std::string key,
            PeerLayout::AdjacencyEdge edge,
            uint64_t nowMs,
            std::optional<double> edgeCoord = std::nullopt)
        {
            active = true;
            displayKey = std::move(key);
            enteredEdge = edge;
            landedAtMs = nowMs;
            spatialCleared = false;
            outwardAccum = 0.0;
            enteredEdgeCoord = edgeCoord;
        }

        void Reset() noexcept
        {
            active = false;
            displayKey.clear();
            landedAtMs = 0;
            spatialCleared = false;
            outwardAccum = 0.0;
            enteredEdgeCoord.reset();
        }

        void Observe(
            PeerProtocol::PeerDisplayDescriptor const& d,
            std::optional<std::pair<double, double>> const& prevPt,
            double cursorX,
            double cursorY,
            int32_t pushDx,
            int32_t pushDy,
            uint64_t nowMs,
            uint64_t minDwellMs = kReCrossMinDwellMs) noexcept
        {
            if (!active) return;

            double const dPerp = InwardDistanceFromEdge(d, enteredEdge, cursorX, cursorY);
            if (dPerp >= kRearmClearanceLogical)
            {
                spatialCleared = true;
                outwardAccum = 0.0;
                return;
            }
            if (spatialCleared)
            {
                return;
            }

            uint64_t const elapsedMs = (nowMs >= landedAtMs) ? (nowMs - landedAtMs) : 0ULL;
            if (elapsedMs < minDwellMs)
            {
                // 硬驻留窗口内不累积外推步长，彻底吸收高速惯性与首帧抖动
                outwardAccum = 0.0;
                return;
            }

            auto [posDeltaOut, pushDeltaOut] = ComputeOutwardDeltasForEdge(
                enteredEdge, prevPt, cursorX, cursorY, pushDx, pushDy);

            if (pushDeltaOut < 0.0 || (pushDeltaOut == 0.0 && posDeltaOut < 0.0))
            {
                // 任意向内移动立即归零外推累计，杜绝 ±3px 震荡抖动缓慢爬升触发误跨
                outwardAccum = 0.0;
            }
            else if (pushDeltaOut > 0.0 || posDeltaOut > 0.0)
            {
                outwardAccum += (std::max)((std::max)(0.0, pushDeltaOut), (std::max)(0.0, posDeltaOut));
            }
        }

        bool Blocks(
            std::string_view key,
            PeerLayout::AdjacencyEdge edge,
            uint64_t nowMs,
            uint64_t minDwellMs = kReCrossMinDwellMs,
            std::optional<double> candidateEdgeCoord = std::nullopt) const noexcept
        {
            if (!active) return false;
            uint64_t const elapsedMs = (nowMs >= landedAtMs) ? (nowMs - landedAtMs) : 0ULL;
            if (displayKey != key || enteredEdge != edge)
            {
                if (elapsedMs < minDwellMs
                    && displayKey != key
                    && edge == PeerLayout::OppositeEdge(enteredEdge)
                    && enteredEdgeCoord.has_value()
                    && candidateEdgeCoord.has_value()
                    && std::fabs(*candidateEdgeCoord - *enteredEdgeCoord) <= 4.0)
                {
                    return true;
                }
                return false;
            }
            if (elapsedMs < minDwellMs) return true;
            if (spatialCleared) return false;
            if (outwardAccum >= kShallowPullbackPushLogical) return false;
            return true;
        }
    };

    // 拖拽态贴边防误跨阻尼状态（纯内存，<1µs）
    struct DragSeamHysteresisState
    {
        bool active{ false };
        bool isInnerSeam{ false };
        std::string displayKey;
        PeerLayout::AdjacencyEdge edge{ PeerLayout::AdjacencyEdge::Right };
        uint64_t startedAtMs{ 0 };
        double outwardAccum{ 0.0 };
        std::pair<double, double> innerEntryPrev{ 0.0, 0.0 };

        void Reset() noexcept
        {
            active = false;
            isInnerSeam = false;
            displayKey.clear();
            startedAtMs = 0;
            outwardAccum = 0.0;
            innerEntryPrev = { 0.0, 0.0 };
        }
    };

    // 校准期贴边防误跨阻尼状态（纯内存，<1µs；250ms 滑动窗口 + DPI 感知 36 DIP 穿透阈值 + 4 DIP 退回清零）
    struct CalibrationEdgeDampingState
    {
        struct PushSample
        {
            uint64_t timestampMs{ 0 };
            double outwardDelta{ 0.0 };
        };

        bool active{ false };
        bool isInnerSeam{ false };
        std::string displayKey;
        PeerLayout::AdjacencyEdge edge{ PeerLayout::AdjacencyEdge::Right };
        std::vector<PushSample> pushSamples;
        std::pair<double, double> innerEntryPrev{ 0.0, 0.0 };
        uint64_t innerStartedAtMs{ 0 };

        void Reset() noexcept
        {
            active = false;
            isInnerSeam = false;
            displayKey.clear();
            pushSamples.clear();
            innerEntryPrev = { 0.0, 0.0 };
            innerStartedAtMs = 0;
        }
    };

    // 计算跨入对端时的精确落点（常态内缩 kEntryEdgeInsetLogical=6.0；校准期按目标屏 DPI 感知深落点 40 DIP*scale，上限 25% 跨度）
    inline std::pair<double, double> MapLocalCrossingToPeerEntry(
        ResolvedCrossingGeometry const& geom,
        double localX,
        double localY,
        bool isCalibrationMode = false) noexcept
    {
        PeerLayout::MappedCursorPoint pt{};
        if (geom.localIsAnchor)
        {
            pt = PeerLayout::MapAnchorToPeer(
                geom.localDisplay, geom.peerDisplay, geom.edgeOnAnchor, geom.offsetMm, localX, localY);
        }
        else
        {
            pt = PeerLayout::MapPeerToAnchor(
                geom.peerDisplay, geom.localDisplay, geom.edgeOnAnchor, geom.offsetMm, localX, localY);
        }

        switch (geom.localExitEdge)
        {
        case PeerLayout::AdjacencyEdge::Right:
        {
            double const inset = isCalibrationMode
                ? CalibrationEntryInsetForEdge(geom.peerDisplay, PeerLayout::AdjacencyEdge::Left)
                : kEntryEdgeInsetLogical;
            pt.x = ClampInsetInsideEdge(geom.peerDisplay.boundsX, geom.peerDisplay.boundsW, true, inset);
            break;
        }
        case PeerLayout::AdjacencyEdge::Left:
        {
            double const inset = isCalibrationMode
                ? CalibrationEntryInsetForEdge(geom.peerDisplay, PeerLayout::AdjacencyEdge::Right)
                : kEntryEdgeInsetLogical;
            pt.x = ClampInsetInsideEdge(geom.peerDisplay.boundsX, geom.peerDisplay.boundsW, false, inset);
            break;
        }
        case PeerLayout::AdjacencyEdge::Bottom:
        {
            double const inset = isCalibrationMode
                ? CalibrationEntryInsetForEdge(geom.peerDisplay, PeerLayout::AdjacencyEdge::Top)
                : kEntryEdgeInsetLogical;
            pt.y = ClampInsetInsideEdge(geom.peerDisplay.boundsY, geom.peerDisplay.boundsH, true, inset);
            break;
        }
        case PeerLayout::AdjacencyEdge::Top:
        {
            double const inset = isCalibrationMode
                ? CalibrationEntryInsetForEdge(geom.peerDisplay, PeerLayout::AdjacencyEdge::Bottom)
                : kEntryEdgeInsetLogical;
            pt.y = ClampInsetInsideEdge(geom.peerDisplay.boundsY, geom.peerDisplay.boundsH, false, inset);
            break;
        }
        }
        return { pt.x, pt.y };
    }

    struct SeamCrossHit
    {
        double crossX{ 0.0 };
        double crossY{ 0.0 };
        bool isInnerSeamTraversal{ false };
        double innerOvershoot{ 0.0 };
    };

    inline constexpr bool IsAnomalousSeamParallelJump(double perpSpan, double parSpan) noexcept
    {
        return (parSpan >= 48.0 && parSpan > 3.0 * perpSpan + 16.0)
            || (parSpan >= 32.0 && parSpan > 4.0 * perpSpan + 12.0);
    }

    inline std::optional<SeamCrossHit> CheckSeamCrossing(
        ResolvedCrossingGeometry const& geom,
        std::optional<std::pair<double, double>> prevPt,
        double cursorX,
        double cursorY,
        int32_t pushDx = 0,
        int32_t pushDy = 0,
        bool isLocalDragging = false,
        bool isCalibrationMode = false) noexcept
    {
        if (!geom.valid) return std::nullopt;
        auto const& d = geom.localDisplay;
        double w = (std::max)(1.0, d.boundsW);
        double h = (std::max)(1.0, d.boundsH);
        double leftEdge = d.boundsX;
        double rightBoundary = d.boundsX + w;
        double rightEdge = rightBoundary - 1.0;
        double topEdge = d.boundsY;
        double bottomBoundary = d.boundsY + h;
        double bottomEdge = bottomBoundary - 1.0;

        double const rawSeamStart = (std::min)(geom.LocalSeamStart(), geom.LocalSeamEnd());
        double const rawSeamEnd = (std::max)(geom.LocalSeamStart(), geom.LocalSeamEnd());
        double seamStart = rawSeamStart;
        double seamEnd = rawSeamEnd;
        bool const cornerDeadzoneCandidate = !isCalibrationMode
            && ((rawSeamEnd - rawSeamStart) >= kCornerDeadzoneMinSeamLengthLogical);
        double seamStartTol = 2.0;
        double seamEndTol = 2.0;
        if (cornerDeadzoneCandidate)
        {
            if (geom.startBackedByLocalDisplay)
            {
                seamStart = rawSeamStart;
                seamStartTol = 0.5;
            }
            else
            {
                seamStart = rawSeamStart + kCornerDeadzoneInsetLogical;
                seamStartTol = 0.0;
            }
            if (geom.endBackedByLocalDisplay)
            {
                seamEnd = rawSeamEnd;
                seamEndTol = 0.5;
            }
            else
            {
                seamEnd = rawSeamEnd - kCornerDeadzoneInsetLogical;
                seamEndTol = 0.0;
            }
        }
        double const wallThreshold = isLocalDragging ? kDragSeamEdgeToleranceLogical : kEdgeHitThresholdLogical;
        constexpr double kDisplayPad = 2.0;

        std::optional<std::pair<double, double>> effectivePrev = prevPt;
        if (!effectivePrev.has_value() && (pushDx != 0 || pushDy != 0))
        {
            effectivePrev = std::make_pair(
                cursorX - static_cast<double>(pushDx),
                cursorY - static_cast<double>(pushDy));
        }

        switch (geom.localExitEdge)
        {
        case PeerLayout::AdjacencyEdge::Right:
        {
            bool prevOnSide = !effectivePrev.has_value() || effectivePrev->first < rightBoundary;
            bool inSeam = (cursorY >= seamStart - seamStartTol) && (cursorY <= seamEnd + seamEndTol);
            if (effectivePrev.has_value() && (!isLocalDragging || geom.isInternalLocalSeam))
            {
                double px = effectivePrev->first;
                double py = effectivePrev->second;
                bool prevInDisplay = (px >= leftEdge - kDisplayPad) && (px < rightBoundary)
                    && (py >= topEdge - kDisplayPad) && (py <= bottomBoundary + kDisplayPad);
                if (prevInDisplay && cursorX >= rightBoundary && cursorX > px && pushDx >= 0)
                {
                    double overshoot = cursorX - rightBoundary;
                    if (isLocalDragging && overshoot < kDragSeamInnerCrossThresholdLogical)
                    {
                        return std::nullopt;
                    }
                    double const perpSpan = std::fabs(cursorX - px);
                    double const parSpan = std::fabs(cursorY - py);
                    double crossY = py;
                    if (!IsAnomalousSeamParallelJump(perpSpan, parSpan))
                    {
                        double t = std::clamp((rightBoundary - px) / (cursorX - px), 0.0, 1.0);
                        crossY = py + t * (cursorY - py);
                    }
                    if (crossY >= seamStart - seamStartTol && crossY <= seamEnd + seamEndTol)
                    {
                        return SeamCrossHit{ rightEdge, std::clamp(crossY, seamStart, seamEnd), true, overshoot };
                    }
                }
            }
            bool const atEdge = geom.isInternalLocalSeam
                ? ((cursorX >= rightEdge - wallThreshold) && (cursorX < rightBoundary)
                    && (cursorY >= topEdge) && (cursorY < bottomBoundary))
                : ((cursorX >= rightEdge - wallThreshold) && (cursorX <= rightBoundary + wallThreshold));
            if (prevOnSide && atEdge && inSeam && pushDx > 0)
            {
                return SeamCrossHit{ rightEdge, std::clamp(cursorY, seamStart, seamEnd), false, 0.0 };
            }
            return std::nullopt;
        }
        case PeerLayout::AdjacencyEdge::Left:
        {
            bool prevOnSide = !effectivePrev.has_value() || effectivePrev->first >= leftEdge;
            bool inSeam = (cursorY >= seamStart - seamStartTol) && (cursorY <= seamEnd + seamEndTol);
            if (effectivePrev.has_value() && (!isLocalDragging || geom.isInternalLocalSeam))
            {
                double px = effectivePrev->first;
                double py = effectivePrev->second;
                bool prevInDisplay = (px >= leftEdge) && (px <= rightBoundary + kDisplayPad)
                    && (py >= topEdge - kDisplayPad) && (py <= bottomBoundary + kDisplayPad);
                if (prevInDisplay && cursorX < leftEdge && cursorX < px && pushDx <= 0)
                {
                    double overshoot = leftEdge - cursorX;
                    if (isLocalDragging && overshoot < kDragSeamInnerCrossThresholdLogical)
                    {
                        return std::nullopt;
                    }
                    double const perpSpan = std::fabs(cursorX - px);
                    double const parSpan = std::fabs(cursorY - py);
                    double crossY = py;
                    if (!IsAnomalousSeamParallelJump(perpSpan, parSpan))
                    {
                        double t = std::clamp((leftEdge - px) / (cursorX - px), 0.0, 1.0);
                        crossY = py + t * (cursorY - py);
                    }
                    if (crossY >= seamStart - seamStartTol && crossY <= seamEnd + seamEndTol)
                    {
                        return SeamCrossHit{ leftEdge, std::clamp(crossY, seamStart, seamEnd), true, overshoot };
                    }
                }
            }
            bool const atEdge = geom.isInternalLocalSeam
                ? ((cursorX >= leftEdge) && (cursorX <= leftEdge + wallThreshold)
                    && (cursorY >= topEdge) && (cursorY < bottomBoundary))
                : ((cursorX <= leftEdge + wallThreshold) && (cursorX >= leftEdge - wallThreshold));
            if (prevOnSide && atEdge && inSeam && pushDx < 0)
            {
                return SeamCrossHit{ leftEdge, std::clamp(cursorY, seamStart, seamEnd), false, 0.0 };
            }
            return std::nullopt;
        }
        case PeerLayout::AdjacencyEdge::Bottom:
        {
            bool prevOnSide = !effectivePrev.has_value() || effectivePrev->second < bottomBoundary;
            bool inSeam = (cursorX >= seamStart - seamStartTol) && (cursorX <= seamEnd + seamEndTol);
            if (effectivePrev.has_value() && (!isLocalDragging || geom.isInternalLocalSeam))
            {
                double px = effectivePrev->first;
                double py = effectivePrev->second;
                bool prevInDisplay = (px >= leftEdge - kDisplayPad) && (px <= rightBoundary + kDisplayPad)
                    && (py >= topEdge - kDisplayPad) && (py < bottomBoundary);
                if (prevInDisplay && cursorY >= bottomBoundary && cursorY > py && pushDy >= 0)
                {
                    double overshoot = cursorY - bottomBoundary;
                    if (isLocalDragging && overshoot < kDragSeamInnerCrossThresholdLogical)
                    {
                        return std::nullopt;
                    }
                    double const perpSpan = std::fabs(cursorY - py);
                    double const parSpan = std::fabs(cursorX - px);
                    double crossX = px;
                    if (!IsAnomalousSeamParallelJump(perpSpan, parSpan))
                    {
                        double t = std::clamp((bottomBoundary - py) / (cursorY - py), 0.0, 1.0);
                        crossX = px + t * (cursorX - px);
                    }
                    if (crossX >= seamStart - seamStartTol && crossX <= seamEnd + seamEndTol)
                    {
                        return SeamCrossHit{ std::clamp(crossX, seamStart, seamEnd), bottomEdge, true, overshoot };
                    }
                }
            }
            bool const atEdge = geom.isInternalLocalSeam
                ? ((cursorY >= bottomEdge - wallThreshold) && (cursorY < bottomBoundary)
                    && (cursorX >= leftEdge) && (cursorX < rightBoundary))
                : ((cursorY >= bottomEdge - wallThreshold) && (cursorY <= bottomBoundary + wallThreshold));
            if (prevOnSide && atEdge && inSeam && pushDy > 0)
            {
                return SeamCrossHit{ std::clamp(cursorX, seamStart, seamEnd), bottomEdge, false, 0.0 };
            }
            return std::nullopt;
        }
        case PeerLayout::AdjacencyEdge::Top:
        {
            bool prevOnSide = !effectivePrev.has_value() || effectivePrev->second >= topEdge;
            bool inSeam = (cursorX >= seamStart - seamStartTol) && (cursorX <= seamEnd + seamEndTol);
            if (effectivePrev.has_value() && (!isLocalDragging || geom.isInternalLocalSeam))
            {
                double px = effectivePrev->first;
                double py = effectivePrev->second;
                bool prevInDisplay = (px >= leftEdge - kDisplayPad) && (px <= rightBoundary + kDisplayPad)
                    && (py >= topEdge) && (py <= bottomBoundary + kDisplayPad);
                if (prevInDisplay && cursorY < topEdge && cursorY < py && pushDy <= 0)
                {
                    double overshoot = topEdge - cursorY;
                    if (isLocalDragging && overshoot < kDragSeamInnerCrossThresholdLogical)
                    {
                        return std::nullopt;
                    }
                    double const perpSpan = std::fabs(cursorY - py);
                    double const parSpan = std::fabs(cursorX - px);
                    double crossX = px;
                    if (!IsAnomalousSeamParallelJump(perpSpan, parSpan))
                    {
                        double t = std::clamp((topEdge - py) / (cursorY - py), 0.0, 1.0);
                        crossX = px + t * (cursorX - px);
                    }
                    if (crossX >= seamStart - seamStartTol && crossX <= seamEnd + seamEndTol)
                    {
                        return SeamCrossHit{ std::clamp(crossX, seamStart, seamEnd), topEdge, true, overshoot };
                    }
                }
            }
            bool const atEdge = geom.isInternalLocalSeam
                ? ((cursorY >= topEdge) && (cursorY <= topEdge + wallThreshold)
                    && (cursorX >= leftEdge) && (cursorX < rightBoundary))
                : ((cursorY <= topEdge + wallThreshold) && (cursorY >= topEdge - wallThreshold));
            if (prevOnSide && atEdge && inSeam && pushDy < 0)
            {
                return SeamCrossHit{ std::clamp(cursorX, seamStart, seamEnd), topEdge, false, 0.0 };
            }
            return std::nullopt;
        }
        }
        return std::nullopt;
    }

    inline bool IsCursorAtLocalExitSeam(
        ResolvedCrossingGeometry const& geom,
        double cursorX,
        double cursorY,
        int32_t pushDx = 0,
        int32_t pushDy = 0,
        bool isLocalDragging = false,
        bool isCalibrationMode = false) noexcept
    {
        return CheckSeamCrossing(geom, std::nullopt, cursorX, cursorY, pushDx, pushDy, isLocalDragging, isCalibrationMode).has_value();
    }

    // =========================================================================
    // 7. 纯 Toggle 确定性状态机、窄带近边辉光判定器与安全桌面逃生
    // =========================================================================

    enum class KvmState : int
    {
        Disabled = 0,
        Locked = 1,
        PooledLocalFocus = 2,
        ArmedLocal = 2,         // 兼容别名：本地持有唯一可见共享光标（IsSuppressedBySoftKvm == false）
        PooledRemoteFocus = 3,
        CrossedToPeer = 3,      // 兼容别名：远端持有唯一可见共享光标，本机隐藏停泊（IsSuppressedBySoftKvm == true）
        ControlledByPeer = 4,   // 兼容别名：v1 过渡状态（IsSuppressedBySoftKvm == true）
        BlockedNoPeerDisplay = 5,
    };

    // 2×2 四象限双向文件拖拽（0x2B）零角色路由谓词（§6.1.1）：
    // 仅当本机物理鼠标左键在远端焦点会话中按住并将远端文件拖回本机时走 ReverseInboundDrag；
    // 否则（对端物理鼠标将对端文件正向跨入本机）返回 false 交由 ClipboardAndFileSync 正向接收！
    inline constexpr bool ShouldRouteIncomingDragToReverseInbound(
        KvmState state,
        bool physicalLeftDownInRemote,
        int64_t nowMs,
        int64_t lastInboundFocusReturnMs,
        int64_t graceWindowMs = 500) noexcept
    {
        if (!physicalLeftDownInRemote)
        {
            return false;
        }
        if (state == KvmState::PooledRemoteFocus)
        {
            return true;
        }
        if (state == KvmState::PooledLocalFocus
            && nowMs >= lastInboundFocusReturnMs
            && (nowMs - lastInboundFocusReturnMs) <= graceWindowMs)
        {
            return true;
        }
        return false;
    }

    // 分布式共享合体账本（§1.3.1）
    struct PooledLedger
    {
        int64_t poolEpochMs{ 0 };
        std::string poolWriterHostId;
        std::string poolWriterOs;
        PoolMode poolMode{ PoolMode::Locked };
        std::string initiatorHostId;
        std::string activeFocusHostId;
        uint32_t sessionId{ 0 };

        bool operator==(PooledLedger const&) const = default;
    };

    // UAC / Winlogon 安全桌面不可达自动弹回检测器（纯状态机，零 Win32 依赖）：
    // 仅在 ControlledByPeer 状态下计数：连续 >= 3 次检测且时间跨度 >= 45ms 满足
    // (!getCursorPosOk || !inputDesktopAccessible) 时触发一次自动弹回并重置，避免单帧抖动误触发。
    class SecureDesktopEscapeDetector
    {
    public:
        static constexpr uint32_t kRequiredConsecutiveFailures = 3;
        static constexpr uint64_t kMinFailureSpanMs = 45;

        bool Observe(
            KvmState state,
            bool getCursorPosOk,
            bool inputDesktopAccessible,
            uint64_t nowMonoMs) noexcept
        {
            if (state != KvmState::ControlledByPeer)
            {
                Reset();
                return false;
            }
            bool const inaccessible = (!getCursorPosOk) || (!inputDesktopAccessible);
            if (!inaccessible)
            {
                Reset();
                return false;
            }
            if (m_consecutiveFailures == 0 || nowMonoMs < m_firstFailureMs)
            {
                m_firstFailureMs = nowMonoMs;
                m_consecutiveFailures = 1;
                return false;
            }
            ++m_consecutiveFailures;
            if (m_consecutiveFailures >= kRequiredConsecutiveFailures
                && (nowMonoMs - m_firstFailureMs) >= kMinFailureSpanMs)
            {
                Reset();
                return true;
            }
            return false;
        }

        uint32_t ConsecutiveFailures() const noexcept { return m_consecutiveFailures; }

        void Reset() noexcept
        {
            m_consecutiveFailures = 0;
            m_firstFailureMs = 0;
        }

    private:
        uint32_t m_consecutiveFailures{ 0 };
        uint64_t m_firstFailureMs{ 0 };
    };

    enum class PortalVisualMode : int
    {
        Hidden = 0,
        ArmedJade = 1,    // 冰川青 #2AA89A / #5EEAD4 窄带近边辉光 / 多缝引导边轨
        BlockedEmber = 2, // 兼容枚举值（Toggle 模式激活失败改由 Liquid Glass 悬浮胶囊提示）
    };

    struct PortalEdgeSeam
    {
        PeerLayout::AdjacencyEdge edge{ PeerLayout::AdjacencyEdge::Right };
        int32_t displayBoundsX{ 0 };
        int32_t displayBoundsY{ 0 };
        int32_t displayBoundsW{ 0 };
        int32_t displayBoundsH{ 0 };
        double seamStartLogical{ 0.0 };
        double seamEndLogical{ 0.0 };

        bool operator==(PortalEdgeSeam const&) const = default;
    };

    struct PortalVisualState
    {
        PortalVisualMode mode{ PortalVisualMode::Hidden };
        bool showEdgeSeam{ false };
        PeerLayout::AdjacencyEdge seamEdge{ PeerLayout::AdjacencyEdge::Right };
        double displayBoundsX{ 0.0 };
        double displayBoundsY{ 0.0 };
        double displayBoundsW{ 0.0 };
        double displayBoundsH{ 0.0 };
        double seamStartLogical{ 0.0 };
        double seamEndLogical{ 0.0 };
        std::vector<PortalEdgeSeam> seams;

        bool operator==(PortalVisualState const&) const = default;
    };

    // 纯函数窄带近边辉光判定器（与 macOS 100% 同参数）：
    // - 仅当 isGlowAllowed == true 时生效，关闭态（含光标锁定在被控端）恒返回 visible = false, alpha = 0.0f
    // - 平行重叠段限制：[min(start, end) - 8.0, max(start, end) + 8.0]
    // - 垂直距离：<= 28.0 DIP 进入，<= 32.0 DIP 同接缝滞回保持，> 32.0 DIP 隐藏
    // - smoothstep: t = clamp((28.0 - dist) / 24.0, 0.0, 1.0), alpha = t * t * (3.0 - 2.0 * t)
    // - 多接缝仅返回垂直距离最近的一条
    inline std::string MakeCrossingSeamId(ResolvedCrossingGeometry const& g)
    {
        char const* edgeName = "right";
        switch (g.localExitEdge)
        {
        case PeerLayout::AdjacencyEdge::Left:   edgeName = "left"; break;
        case PeerLayout::AdjacencyEdge::Right:  edgeName = "right"; break;
        case PeerLayout::AdjacencyEdge::Top:    edgeName = "top"; break;
        case PeerLayout::AdjacencyEdge::Bottom: edgeName = "bottom"; break;
        }
        return g.localDisplay.displayKey + ":" + edgeName + "->" + g.peerDisplay.displayKey;
    }

    inline float ComputeEdgeGlowSmoothstepAlpha(double perpDist) noexcept
    {
        if (!std::isfinite(perpDist) || perpDist >= kEdgeGlowEnterDistanceLogical)
        {
            return 0.0f;
        }
        if (perpDist <= kEdgeGlowFullDistanceLogical)
        {
            return 1.0f;
        }
        double const span = kEdgeGlowEnterDistanceLogical - kEdgeGlowFullDistanceLogical; // 24.0
        double const t = std::clamp((kEdgeGlowEnterDistanceLogical - perpDist) / span, 0.0, 1.0);
        return static_cast<float>(t * t * (3.0 - 2.0 * t));
    }

    inline PortalEdgeSeam PortalSeamFor(ResolvedCrossingGeometry const& g) noexcept
    {
        return {
            g.localExitEdge,
            static_cast<int32_t>(std::lround(g.localDisplay.boundsX)),
            static_cast<int32_t>(std::lround(g.localDisplay.boundsY)),
            static_cast<int32_t>(std::lround(g.localDisplay.boundsW)),
            static_cast<int32_t>(std::lround(g.localDisplay.boundsH)),
            (std::min)(g.LocalSeamStart(), g.LocalSeamEnd()),
            (std::max)(g.LocalSeamStart(), g.LocalSeamEnd())
        };
    }

    struct EdgeGlowEvaluation
    {
        bool visible{ false };
        float alpha{ 0.0f };
        std::string seamId;
        size_t seamIndex{ static_cast<size_t>(-1) };
        PortalEdgeSeam seam{};
        double perpendicularDistance{ 0.0 };
        double centerLogical{ 0.0 };

        bool operator==(EdgeGlowEvaluation const&) const = default;
    };

    inline EdgeGlowEvaluation EvaluateEdgeGlow(
        double cursorX,
        double cursorY,
        std::vector<ResolvedCrossingGeometry> const& geometries,
        bool isGlowAllowed,
        std::string_view previousActiveSeamId = {})
    {
        EdgeGlowEvaluation out{};
        if (!isGlowAllowed || geometries.empty() || !std::isfinite(cursorX) || !std::isfinite(cursorY))
        {
            return out;
        }

        bool found = false;
        double bestPerp = 1e18;
        bool bestMatchesPrev = false;
        size_t bestIdx = 0;
        std::string bestId;

        for (size_t i = 0; i < geometries.size(); ++i)
        {
            auto const& g = geometries[i];
            if (!g.valid) continue;
            double const s0 = (std::min)(g.LocalSeamStart(), g.LocalSeamEnd());
            double const s1 = (std::max)(g.LocalSeamStart(), g.LocalSeamEnd());
            if ((s1 - s0) < 1.0) continue;

            double const parallel = (g.localExitEdge == PeerLayout::AdjacencyEdge::Left
                || g.localExitEdge == PeerLayout::AdjacencyEdge::Right) ? cursorY : cursorX;
            if (parallel < s0 - kEdgeGlowParallelPadLogical || parallel > s1 + kEdgeGlowParallelPadLogical)
            {
                continue;
            }

            double const inward = InwardDistanceFromEdge(g.localDisplay, g.localExitEdge, cursorX, cursorY);
            if (inward < -2.0)
            {
                continue;
            }
            double const perpDist = (std::max)(0.0, inward);
            std::string const seamId = MakeCrossingSeamId(g);
            bool const sameAsPrev = (!previousActiveSeamId.empty() && seamId == previousActiveSeamId);
            double const threshold = sameAsPrev ? kEdgeGlowExitDistanceLogical : kEdgeGlowEnterDistanceLogical;
            if (perpDist > threshold)
            {
                continue;
            }

            bool const isBetter = !found
                || (perpDist + 1e-6 < bestPerp)
                || (std::fabs(perpDist - bestPerp) <= 1e-6 && sameAsPrev && !bestMatchesPrev);
            if (isBetter)
            {
                found = true;
                bestPerp = perpDist;
                bestMatchesPrev = sameAsPrev;
                bestIdx = i;
                bestId = seamId;
            }
        }

        if (!found)
        {
            return out;
        }

        auto const& best = geometries[bestIdx];
        out.visible = true;
        out.alpha = ComputeEdgeGlowSmoothstepAlpha(bestPerp);
        out.seamId = std::move(bestId);
        out.seamIndex = bestIdx;
        out.perpendicularDistance = bestPerp;
        out.seam = PortalSeamFor(best);
        bool const vertical = best.localExitEdge == PeerLayout::AdjacencyEdge::Left
            || best.localExitEdge == PeerLayout::AdjacencyEdge::Right;
        out.centerLogical = std::clamp(vertical ? cursorY : cursorX, out.seam.seamStartLogical, out.seam.seamEndLogical);
        return out;
    }

    enum class ToggleRejectReason : int
    {
        None = 0,
        NotController = 1,
        LocalDisabled = 2,
        PeerDisconnected = 3,
        PeerDisabled = 4,
        NoActivePeerDisplay = 5,
        NoOverlappingSeam = 6,
    };

    inline constexpr std::string_view ToggleRejectReasonToString(ToggleRejectReason reason) noexcept
    {
        switch (reason)
        {
        case ToggleRejectReason::None:                return "";
        case ToggleRejectReason::NotController:       return "not_controller";
        case ToggleRejectReason::LocalDisabled:       return "local_disabled";
        case ToggleRejectReason::PeerDisconnected:    return "peer_disconnected";
        case ToggleRejectReason::PeerDisabled:        return "peer_disabled";
        case ToggleRejectReason::NoActivePeerDisplay: return "no_active_peer_display";
        case ToggleRejectReason::NoOverlappingSeam:   return "no_overlapping_seam";
        }
        return "";
    }

    enum class CrossingNotificationKind : int
    {
        None = 0,
        Activated = 1,
        Deactivated = 2,
        DeactivatedCursorLockedOnPeer = 3,
        DeactivatedReclaimedToController = 4,
        Rejected = 5,
        CursorLocked = 6,
        CursorUnlocked = 7,
    };

    struct CrossingNotification
    {
        CrossingNotificationKind kind{ CrossingNotificationKind::None };
        ToggleRejectReason rejectReason{ ToggleRejectReason::None };
        std::string reason;
        std::optional<std::string> initiatorHostId;
        std::optional<std::string> initiatorOs;
        std::optional<std::vector<std::string>> cancelledItems;

        bool operator==(CrossingNotification const&) const = default;
    };

    struct StateMachineEffects
    {
        std::optional<KvmCrossEnterMessage> sendCrossEnter;
        std::optional<KvmCrossLeaveMessage> sendCrossLeave;
        std::optional<KvmKeyUpSweepMessage> sendKeyUpSweep;
        std::optional<KvmControlSyncMessage> sendControlSync;
        std::optional<KvmControlSyncMessage> sendCrossingModeSync; // 当 sendControlSync 已承载 emergency_reclaim 时，附带的 0x34 crossing_mode_sync
        std::optional<KvmControlSyncMessage> sendRoleSync;         // 兼容旧版字段（v2 不再主动发送）
        std::optional<bool> setLocalCursorLocked;
        std::optional<std::pair<double, double>> warpLocalCursor;
        std::optional<std::pair<double, double>> clampLocalCursor;
        std::optional<PortalVisualState> updatePortalVisual;
        bool runLocalKeyUpSweep{ false };
        ToggleRejectReason toggleRejectReason{ ToggleRejectReason::None };
        std::optional<CrossingNotification> notifyCrossing;
        std::optional<bool> crossingActiveChanged;
        // Symmetric KVM v2 扩展副作用
        std::optional<bool> hideAndParkLocalCursor;
        std::optional<PeerProtocol::PeerDisplayDescriptor> parkSourceDisplay;
        std::optional<PeerLayout::AdjacencyEdge> parkExitEdge;
        bool parkIsInternalLocalSeam{ false };
        std::optional<std::string> inheritedLeaseOwnerHostId;
        std::optional<uint8_t> inheritedHeldButtonsMask;
        bool glareRejectedRemoteEnter{ false };
        // A focus handoff to the centre of a display can also send 0x30.
        // Only a physical crossing should fade the seam glow on both sides.
        bool crossedSeam{ false };
    };

    inline bool EqualsAsciiTrimLower(std::string_view raw, std::string_view lowerTarget) noexcept
    {
        auto isAsciiSpace = [](unsigned char c) noexcept -> bool {
            return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
        };
        size_t start = 0;
        while (start < raw.size() && isAsciiSpace(static_cast<unsigned char>(raw[start])))
        {
            ++start;
        }
        size_t end = raw.size();
        while (end > start && isAsciiSpace(static_cast<unsigned char>(raw[end - 1])))
        {
            --end;
        }
        if ((end - start) != lowerTarget.size())
        {
            return false;
        }
        for (size_t i = 0; i < lowerTarget.size(); ++i)
        {
            unsigned char c = static_cast<unsigned char>(raw[start + i]);
            if (c >= 'A' && c <= 'Z')
            {
                c = static_cast<unsigned char>(c - 'A' + 'a');
            }
            if (static_cast<char>(c) != lowerTarget[i])
            {
                return false;
            }
        }
        return true;
    }

    // HUD 抑制策略：仅当光标留在本机可见可用（PooledLocalFocus）且为后台 auto_pool / auto_pool_keep_focus 激活时静默；
    // 只要本机处于 PooledRemoteFocus（或任何其他通知），严禁静默吞 HUD。
    inline bool ShouldSuppressCrossingHud(
        CrossingNotificationKind kind,
        std::string_view reason,
        KvmState currentState) noexcept
    {
        if (kind != CrossingNotificationKind::Activated
            || currentState != KvmState::PooledLocalFocus)
        {
            return false;
        }
        return EqualsAsciiTrimLower(reason, "auto_pool")
            || EqualsAsciiTrimLower(reason, "auto_pool_keep_focus");
    }

    // 实屏校准异常退出（preserveRequested == false / abort_safety）后的自动入池退避与入站同步冷却窗口（2.0s）
    inline constexpr uint64_t kCalibrationAbortExitAutoPoolBackoffMs = 2000ULL;

    struct CalibrationExitPoolPlan
    {
        bool shouldReconcileAutoPoolImmediately{ false };
        uint64_t autoPoolBackoffMs{ 0ULL };
        uint64_t incomingSyncCooldownMs{ 0ULL };
        bool shouldAutoReevaluateAfterBackoff{ false };

        bool operator==(CalibrationExitPoolPlan const&) const = default;
    };

    inline constexpr CalibrationExitPoolPlan ResolveCalibrationExitPoolPlan(
        bool preserveRequested,
        bool isKvmEnabled) noexcept
    {
        if (!isKvmEnabled)
        {
            return CalibrationExitPoolPlan{ false, 0ULL, 0ULL, false };
        }
        if (preserveRequested)
        {
            return CalibrationExitPoolPlan{ true, 0ULL, 0ULL, false };
        }
        return CalibrationExitPoolPlan{
            false,
            kCalibrationAbortExitAutoPoolBackoffMs,
            kCalibrationAbortExitAutoPoolBackoffMs,
            false
        };
    }

    inline constexpr bool ShouldSuppressIncomingPoolSyncDuringAbortCooldown(
        bool crossingActive,
        uint64_t nowMs,
        uint64_t cooldownUntilMs) noexcept
    {
        return crossingActive && cooldownUntilMs > 0ULL && nowMs < cooldownUntilMs;
    }

    class SoftKvmStateMachine
    {
    public:
        static constexpr int64_t kGlareWindowUs = 25'000LL;
        static constexpr uint64_t kGlareLocalMaxWindowMs = 25ULL;
        bool IsEnabled() const noexcept { return m_config.enabled; }
        void Configure(
            SoftKvmConfig const& config,
            std::string localHostId,
            std::string localOs = {})
        {
            m_config = config;
            m_localHostId = std::move(localHostId);
            if (!localOs.empty())
            {
                m_localOsOverride = PeerProtocol::NormalizeOsTag(localOs);
            }
            if (!m_config.enabled)
            {
                m_pendingSwitchHandoff.Reset();
            }
        }

        void SetPeerIdentity(std::string peerHostId, std::string peerOs)
        {
            m_knownPeerHostId = std::move(peerHostId);
            m_knownPeerOs = PeerProtocol::NormalizeOsTag(peerOs);
        }

        void UpdateContext(
            bool peerConnected,
            PeerProtocol::PeerHostTopology const& localTopology,
            std::optional<PeerProtocol::PeerHostTopology> const& peerTopology,
            PeerProtocol::SharedPeerLayout const& sharedLayout)
        {
            if (m_peerConnected != peerConnected)
            {
                m_emergencyReclaimPausedAutoPool = false;
            }
            m_peerConnected = peerConnected;
            m_localTopology = localTopology;
            m_peerTopology = peerTopology;
            if (m_peerTopology.has_value() && !m_peerTopology->hostId.empty())
            {
                m_knownPeerHostId = m_peerTopology->hostId;
                if (!m_peerTopology->os.empty())
                {
                    m_knownPeerOs = PeerProtocol::NormalizeOsTag(m_peerTopology->os);
                }
            }
            m_sharedLayout = sharedLayout;
            m_geometry = ResolveCrossingGeometry(
                m_localHostId,
                m_localTopology,
                m_peerTopology ? &(*m_peerTopology) : nullptr,
                m_sharedLayout);
            m_geometries.clear();
            if (m_geometry.valid)
            {
                m_geometries.push_back(m_geometry);
            }
            m_blockedLocalBoundaries = ResolveBlockedLocalBoundaries(
                m_localHostId,
                m_localTopology,
                m_geometries,
                nullptr);
        }

        void UpdateUnifiedContext(
            bool peerConnected,
            PeerProtocol::PeerHostTopology const& localTopology,
            std::optional<PeerProtocol::PeerHostTopology> const& peerTopology,
            PeerProtocol::UnifiedWorkspaceLayout const& unifiedLayout)
        {
            if (m_peerConnected != peerConnected)
            {
                m_emergencyReclaimPausedAutoPool = false;
            }
            m_peerConnected = peerConnected;
            m_localTopology = localTopology;
            m_peerTopology = peerTopology;
            if (m_peerTopology.has_value() && !m_peerTopology->hostId.empty())
            {
                m_knownPeerHostId = m_peerTopology->hostId;
                if (!m_peerTopology->os.empty())
                {
                    m_knownPeerOs = PeerProtocol::NormalizeOsTag(m_peerTopology->os);
                }
            }
            m_geometries = ResolveUnifiedCrossingGeometries(
                m_localHostId,
                m_localTopology,
                m_peerTopology ? &(*m_peerTopology) : nullptr,
                unifiedLayout);
            m_geometry = m_geometries.empty() ? ResolvedCrossingGeometry{} : m_geometries.front();
            m_blockedLocalBoundaries = ResolveBlockedLocalBoundaries(
                m_localHostId,
                m_localTopology,
                m_geometries,
                &unifiedLayout);
        }

        KvmState State() const noexcept { return m_state; }
        KvmRole Role() const noexcept { return m_config.role; }
        PoolMode CurrentPoolMode() const noexcept { return m_ledger.poolMode; }
        PooledLedger const& Ledger() const noexcept { return m_ledger; }
        std::string const& ActiveFocusHostId() const noexcept { return m_ledger.activeFocusHostId; }
        std::string const& InitiatorHostId() const noexcept { return m_ledger.initiatorHostId; }
        bool IsPooled() const noexcept { return m_ledger.poolMode != PoolMode::Locked; }
        bool IsPeerConnected() const noexcept { return m_peerConnected; }
        bool EmergencyReclaimPausedAutoPool() const noexcept { return m_emergencyReclaimPausedAutoPool; }
        bool ShouldAcceptEmergencyReclaim(KvmControlSyncMessage const& msg) const noexcept
        {
            if (msg.action != "emergency_reclaim") return false;
            return !(msg.sessionId != 0 && m_activeSessionId != 0 && msg.sessionId != m_activeSessionId);
        }

        // 兼容过渡桩（v2 不再主动发送 role_sync）
        KvmControlSyncMessage BuildRoleSyncMessage() const
        {
            KvmControlSyncMessage msg{};
            msg.sessionId = 0;
            msg.action = std::string(kControlActionRoleSync);
            msg.controllerHostId = m_localHostId;
            msg.roleUpdatedAtMs = m_config.roleUpdatedAtMs;
            return msg;
        }
        uint32_t ActiveSessionId() const noexcept { return m_activeSessionId; }
        bool IsCrossingToggleActive() const noexcept
        {
            return m_ledger.poolMode != PoolMode::Locked || m_crossingToggleActive;
        }
        bool IsRemoteCrossingActive() const noexcept { return m_remoteCrossingActive; }
        bool IsCursorLockedOnScreen() const noexcept { return m_ledger.poolMode == PoolMode::PooledCursorLocked; }
        bool IsCursorLockedOnPeer() const noexcept { return m_ledger.poolMode == PoolMode::PooledCursorLocked; }
        bool CrossingArmedOnRemote() const noexcept { return m_crossingArmedOnRemote; }
        bool CalibrationFreeCross() const noexcept { return m_calibrationFreeCross; }
        bool IsEffectiveCrossingOpen() const noexcept
        {
            return (m_ledger.poolMode == PoolMode::PooledOpen) || m_calibrationFreeCross;
        }
        int64_t LastCrossingSyncEpochMs() const noexcept { return m_lastCrossingSyncEpochMs; }
        int64_t LastLocalPhysicalInputMs() const noexcept { return m_lastLocalPhysicalInputMs; }
        int64_t RecentLocalFocusGuardUntilMs() const noexcept { return m_recentLocalFocusGuardUntilMs; }
        void ArmRecentLocalFocusGuard(int64_t untilMs) noexcept
        {
            if (untilMs > m_recentLocalFocusGuardUntilMs)
            {
                m_recentLocalFocusGuardUntilMs = untilMs;
            }
        }
        std::optional<int64_t> CurrentLocalInputIdleMs(int64_t nowMs) const noexcept
        {
            if (m_recentLocalFocusGuardUntilMs > 0 && nowMs < m_recentLocalFocusGuardUntilMs)
            {
                return 0LL;
            }
            if (m_lastLocalPhysicalInputMs > 0 && nowMs >= m_lastLocalPhysicalInputMs)
            {
                return nowMs - m_lastLocalPhysicalInputMs;
            }
            return std::nullopt;
        }
        void RecordLocalPhysicalInput(int64_t nowMs) noexcept
        {
            if (nowMs > m_lastLocalPhysicalInputMs)
            {
                m_lastLocalPhysicalInputMs = nowMs;
            }
        }
        void SetSessionSecurityState(bool sessionLocked, bool secureInputOrDesktopActive) noexcept
        {
            m_sessionLocked = sessionLocked;
            m_secureInputOrDesktopActive = secureInputOrDesktopActive;
        }
        void AdvancePoolEpochWatermark(int64_t epochMs) noexcept
        {
            if (epochMs > m_ledger.poolEpochMs)
            {
                m_ledger.poolEpochMs = epochMs;
                m_lastCrossingSyncEpochMs = (std::max)(m_lastCrossingSyncEpochMs, epochMs);
            }
            else if (epochMs > m_lastCrossingSyncEpochMs)
            {
                m_lastCrossingSyncEpochMs = epochMs;
            }
        }
        static std::string NormalizeAsciiTrimLower(std::string_view sv)
        {
            auto isAsciiSpace = [](unsigned char c) noexcept -> bool {
                return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
            };
            size_t start = 0;
            while (start < sv.size() && isAsciiSpace(static_cast<unsigned char>(sv[start])))
            {
                ++start;
            }
            size_t end = sv.size();
            while (end > start && isAsciiSpace(static_cast<unsigned char>(sv[end - 1])))
            {
                --end;
            }
            std::string out;
            out.reserve(end - start);
            for (size_t i = start; i < end; ++i)
            {
                unsigned char c = static_cast<unsigned char>(sv[i]);
                if (c >= 'A' && c <= 'Z')
                {
                    c = static_cast<unsigned char>(c - 'A' + 'a');
                }
                out.push_back(static_cast<char>(c));
            }
            return out;
        }
        bool HasResidualCrossingSyncState() const noexcept
        {
            return m_ledger.poolMode != PoolMode::Locked
                || m_crossingToggleActive
                || m_remoteCrossingActive
                || IsCursorLockedOnScreen()
                || m_hasAuthoritativeCrossingSync
                || m_lastCrossingSyncEpochMs != 0;
        }
        bool PeerSoftKvmEnabled() const noexcept { return m_peerSoftKvmEnabled; }
        void SetPeerSoftKvmEnabled(bool enabled) noexcept { m_peerSoftKvmEnabled = enabled; }
        EntryBounceGuard const& BounceGuard() const noexcept { return m_bounceGuard; }
        CalibrationEdgeDampingState const& CalibrationEdgeDamping() const noexcept { return m_calibrationEdgeDamping; }
        bool RemoteSwapCmdCtrl() const noexcept { return m_remoteSwapCmdCtrl; }
        ResolvedCrossingGeometry const& Geometry() const noexcept { return m_geometry; }
        std::vector<ResolvedCrossingGeometry> const& Geometries() const noexcept { return m_geometries; }
        std::optional<PeerProtocol::PeerHostTopology> const& PeerTopology() const noexcept { return m_peerTopology; }
        PortalVisualState const& LastVisual() const noexcept { return m_lastVisual; }
        bool HasPendingSwitchHandoff() const noexcept { return m_pendingSwitchHandoff.active; }

        bool IsEdgeGlowAllowed() const noexcept
        {
            if (m_state == KvmState::PooledLocalFocus)
            {
                return IsEffectiveCrossingOpen();
            }
            if (m_state == KvmState::ControlledByPeer)
            {
                return m_remoteCrossingActive || m_calibrationFreeCross;
            }
            return false;
        }

        EdgeGlowEvaluation EvaluateEdgeGlow(
            double cursorX,
            double cursorY,
            std::string_view previousActiveSeamId = {}) const
        {
            return SoftKvm::EvaluateEdgeGlow(
                cursorX,
                cursorY,
                m_geometries,
                IsEdgeGlowAllowed(),
                previousActiveSeamId);
        }

        void Reset() noexcept
        {
            m_state = KvmState::Locked;
            m_ledger = {};
            m_activeSessionId = 0;
            m_crossingToggleActive = false;
            m_remoteCrossingActive = false;
            m_crossingArmedOnRemote = false;
            m_calibrationFreeCross = false;
            m_emergencyReclaimPausedAutoPool = false;
            m_hasAuthoritativeCrossingSync = false;
            m_lastCrossingSyncEpochMs = 0;
            m_remoteSwapCmdCtrl = true;
            m_lastRemoteActivityMs = 0;
            m_lastRemoteRealInputMs = 0;
            m_lastOutboundSessionEndMs = 0;
            m_hasOutboundSessionEnd = false;
            m_lastLocalPhysicalInputMs = 0;
            m_recentLocalFocusGuardUntilMs = 0;
            m_autoPoolKeepFocusUsedInCurrentLockedEpoch = false;
            m_sessionLocked = false;
            m_secureInputOrDesktopActive = false;
            ResetPendingOutboundCross();
            ClearLastEntryAnchor();
            m_pendingSwitchHandoff.Reset();
            ResetBounceGuard();
            ResetLocalDragSeamHysteresis();
            ResetCalibrationEdgeDamping();
            ResetLastCursor();
            m_lastVisual = MakeHiddenVisual();
        }

        bool EffectiveOutboundSwapCmdCtrl() const noexcept
        {
            if (!m_config.swapCmdCtrl)
            {
                return false;
            }
            if (m_peerTopology.has_value())
            {
                return ShouldSwapPeerModifiers(LocalOs(), m_peerTopology->os);
            }
            if (!m_knownPeerOs.empty())
            {
                return ShouldSwapPeerModifiers(LocalOs(), m_knownPeerOs);
            }
            return true;
        }

        // 同步光标上一帧锚点（供异步 return Warp 完成后消除伪线段）
        void SyncCursorAnchor(double x, double y) noexcept
        {
            m_hasLastCursor = true;
            m_lastCursorX = x;
            m_lastCursorY = y;
            ResetCalibrationEdgeDamping();
        }

        // 立即清零拖拽态贴边阻尼累计（供 WM_LBUTTONUP 调用）
        void ResetLocalDragSeamHysteresis() noexcept
        {
            m_dragSeamHysteresis.Reset();
        }

        // 立即清零校准期贴边防误跨阻尼累计
        void ResetCalibrationEdgeDamping() noexcept
        {
            m_calibrationEdgeDamping.Reset();
        }

        // 实屏标尺校准期间临时自由跨屏开关（去角色化，不破坏原合体态）
        StateMachineEffects SetCalibrationFreeCross(bool active, uint64_t nowMs = 0)
        {
            (void)nowMs;
            StateMachineEffects fx{};
            m_calibrationFreeCross = active;
            ResetCalibrationEdgeDamping();

            if (m_state == KvmState::PooledRemoteFocus)
            {
                m_crossingArmedOnRemote = IsEffectiveCrossingOpen();
                return fx;
            }

            if (m_state == KvmState::ControlledByPeer)
            {
                bool const armed = m_remoteCrossingActive || m_calibrationFreeCross;
                if (armed != m_crossingArmedOnRemote)
                {
                    m_crossingArmedOnRemote = armed;
                    if (armed && m_geometry.valid)
                    {
                        SetVisual(fx, MakeArmedSeamVisual(m_geometry));
                    }
                    else
                    {
                        ResetLastCursor();
                        SetVisual(fx, MakeHiddenVisual());
                    }
                }
                return fx;
            }

            if (active)
            {
                if (m_config.enabled
                    && m_peerConnected
                    && HasIndependentActivePeerDisplay(m_localTopology, m_peerTopology ? &(*m_peerTopology) : nullptr)
                    && m_geometry.valid)
                {
                    if (m_state != KvmState::PooledLocalFocus)
                    {
                        m_state = KvmState::PooledLocalFocus;
                        ResetLocalDragSeamHysteresis();
                        ResetLastCursor();
                        SetVisual(fx, MakeArmedSeamVisual(m_geometry));
                    }
                    else if (IsEffectiveCrossingOpen())
                    {
                        SetVisual(fx, MakeArmedSeamVisual(m_geometry));
                    }
                }
            }
            else if (!IsPooled() && m_state != KvmState::Locked)
            {
                m_state = KvmState::Locked;
                m_recentLocalFocusGuardUntilMs = 0;
                m_autoPoolKeepFocusUsedInCurrentLockedEpoch = false;
                ResetBounceGuard();
                ResetLocalDragSeamHysteresis();
                ResetLastCursor();
                SetVisual(fx, MakeHiddenVisual());
            }
            else if (IsPooled() && m_state == KvmState::PooledLocalFocus)
            {
                if (IsEffectiveCrossingOpen() && m_geometry.valid)
                {
                    SetVisual(fx, MakeArmedSeamVisual(m_geometry));
                }
                else
                {
                    SetVisual(fx, MakeHiddenVisual());
                }
            }
            return fx;
        }

        // 对称无主从 Toggle 跨屏开关（§1.4：任一端均可一键开启进入 PooledLocalFocus 或一键关闭退回 Locked）
        StateMachineEffects ToggleCrossingMode(
            int64_t nowMs,
            std::optional<bool> peerSoftKvmEnabled = std::nullopt)
        {
            StateMachineEffects fx{};
            if (peerSoftKvmEnabled.has_value())
            {
                m_peerSoftKvmEnabled = *peerSoftKvmEnabled;
            }
            if (!m_config.enabled)
            {
                fx.toggleRejectReason = ToggleRejectReason::LocalDisabled;
                fx.notifyCrossing = CrossingNotification{
                    CrossingNotificationKind::Rejected,
                    ToggleRejectReason::LocalDisabled,
                    std::string(ToggleRejectReasonToString(ToggleRejectReason::LocalDisabled)),
                    std::nullopt, std::nullopt, std::nullopt
                };
                return fx;
            }

            // 任一端处于合体态（PooledOpen 或 PooledCursorLocked，无论本机或对端持有焦点）-> 双端同步 Toggle OFF 退回 Locked
            if (m_ledger.poolMode != PoolMode::Locked || m_crossingToggleActive)
            {
                uint32_t const oldSession = m_activeSessionId;
                bool const wasRemoteFocus = (m_state == KvmState::PooledRemoteFocus);
                int64_t const nextEpoch = NextPoolEpochMs(nowMs);

                m_ledger.poolEpochMs = nextEpoch;
                m_ledger.poolWriterHostId = m_localHostId;
                m_ledger.poolWriterOs = LocalOs();
                m_ledger.poolMode = PoolMode::Locked;
                m_ledger.initiatorHostId.clear();
                m_ledger.activeFocusHostId.clear();
                m_ledger.sessionId = 0;

                m_activeSessionId = 0;
                m_crossingToggleActive = false;
                m_remoteCrossingActive = false;
                m_crossingArmedOnRemote = false;
                m_hasAuthoritativeCrossingSync = true;
                m_lastCrossingSyncEpochMs = nextEpoch;
                m_lastRemoteActivityMs = 0;
                m_lastRemoteRealInputMs = 0;
                ResetPendingOutboundCross();
                ClearLastEntryAnchor();
                m_pendingSwitchHandoff.Reset();
                ResetBounceGuard();
                ResetLocalDragSeamHysteresis();
                ResetLastCursor();

                if (!m_calibrationFreeCross)
                {
                    m_state = KvmState::Locked;
                    m_recentLocalFocusGuardUntilMs = 0;
                    m_autoPoolKeepFocusUsedInCurrentLockedEpoch = false;
                    SetVisual(fx, MakeHiddenVisual());
                }
                else
                {
                    m_state = KvmState::PooledLocalFocus;
                    if (m_geometry.valid)
                    {
                        SetVisual(fx, MakeArmedSeamVisual(m_geometry));
                    }
                }

                if (wasRemoteFocus)
                {
                    fx.setLocalCursorLocked = false;
                    fx.hideAndParkLocalCursor = false;
                }
                fx.runLocalKeyUpSweep = true;
                fx.sendKeyUpSweep = KvmKeyUpSweepMessage{ oldSession, "toggle_off" };
                fx.sendControlSync = MakeCrossingModeSyncMessage(
                    0,
                    false,
                    false,
                    nextEpoch,
                    "toggle_off",
                    PeerProtocol::kKvmSymmetricProtocolVersion,
                    m_localHostId,
                    std::string{},
                    std::string{});
                fx.crossingActiveChanged = false;
                fx.notifyCrossing = CrossingNotification{
                    CrossingNotificationKind::Deactivated,
                    ToggleRejectReason::None,
                    "toggle_off",
                    std::nullopt, std::nullopt, std::nullopt
                };
                return fx;
            }

            // Locked 态触发 Toggle ON -> 前置校验通过后本机直入 PooledLocalFocus 并广播 0x34 令对端一步进 PooledRemoteFocus
            ToggleRejectReason const reject = ValidateTogglePreconditions();
            if (reject != ToggleRejectReason::None)
            {
                if (!m_calibrationFreeCross)
                {
                    m_state = KvmState::Locked;
                    m_recentLocalFocusGuardUntilMs = 0;
                    m_autoPoolKeepFocusUsedInCurrentLockedEpoch = false;
                    SetVisual(fx, MakeHiddenVisual());
                }
                m_crossingToggleActive = false;
                fx.toggleRejectReason = reject;
                fx.notifyCrossing = CrossingNotification{
                    CrossingNotificationKind::Rejected,
                    reject,
                    std::string(ToggleRejectReasonToString(reject)),
                    std::nullopt, std::nullopt, std::nullopt
                };
                return fx;
            }

            return EnterPooledLocalFocusFromLocked(nowMs, "toggle_on");
        }

        StateMachineEffects SetCrossingMode(
            bool active,
            int64_t nowMs,
            std::optional<bool> peerSoftKvmEnabled = std::nullopt)
        {
            if (active == IsCrossingToggleActive())
            {
                return StateMachineEffects{};
            }
            return ToggleCrossingMode(nowMs, peerSoftKvmEnabled);
        }

        // 对称光标锁定切换（§1.4 & §6.2.1：PooledOpen <-> PooledCursorLocked，保持 activeFocusHostId 不变）
        StateMachineEffects SetCursorLocked(bool locked, int64_t nowMs)
        {
            StateMachineEffects fx{};
            if (m_ledger.poolMode == PoolMode::Locked)
            {
                return fx;
            }
            PoolMode const targetMode = locked ? PoolMode::PooledCursorLocked : PoolMode::PooledOpen;
            if (m_ledger.poolMode == targetMode)
            {
                return fx;
            }

            int64_t const nextEpoch = NextPoolEpochMs(nowMs);
            m_ledger.poolEpochMs = nextEpoch;
            m_ledger.poolWriterHostId = m_localHostId;
            m_ledger.poolWriterOs = LocalOs();
            m_ledger.poolMode = targetMode;
            m_hasAuthoritativeCrossingSync = true;
            m_lastCrossingSyncEpochMs = nextEpoch;
            m_remoteCrossingActive = !locked;
            m_crossingArmedOnRemote = (!locked) || m_calibrationFreeCross;

            std::string const reason = locked ? "cursor_lock_on" : "cursor_lock_off";
            fx.sendControlSync = MakeCrossingModeSyncMessage(
                m_activeSessionId,
                true,
                locked,
                nextEpoch,
                reason,
                PeerProtocol::kKvmSymmetricProtocolVersion,
                m_localHostId,
                m_ledger.initiatorHostId,
                m_ledger.activeFocusHostId);
            fx.notifyCrossing = CrossingNotification{
                locked ? CrossingNotificationKind::CursorLocked : CrossingNotificationKind::CursorUnlocked,
                ToggleRejectReason::None,
                reason,
                std::nullopt, std::nullopt, std::nullopt
            };
            if (m_state == KvmState::PooledLocalFocus)
            {
                if (IsEffectiveCrossingOpen() && m_geometry.valid)
                {
                    SetVisual(fx, MakeArmedSeamVisual(m_geometry));
                }
                else
                {
                    SetVisual(fx, MakeHiddenVisual());
                }
            }
            return fx;
        }

        StateMachineEffects ToggleCursorLock(int64_t nowMs)
        {
            return SetCursorLocked(m_ledger.poolMode != PoolMode::PooledCursorLocked, nowMs);
        }

        // 默认常驻共享池：满足条件且未被 3×Esc 紧急收回暂停时自动进入 PooledOpen 并广播 0x34
        StateMachineEffects ReconcileAutoPool(int64_t nowMs, int64_t epochNowMs = 0)
        {
            if (m_state != KvmState::Locked || IsPooled() || m_crossingToggleActive)
            {
                return StateMachineEffects{};
            }
            if (m_emergencyReclaimPausedAutoPool || m_calibrationFreeCross)
            {
                return StateMachineEffects{};
            }
            if (!m_config.enabled)
            {
                return StateMachineEffects{};
            }
            if (ValidateTogglePreconditions() != ToggleRejectReason::None)
            {
                return StateMachineEffects{};
            }
            return EnterPooledLocalFocusFromLocked(nowMs, "auto_pool", epochNowMs);
        }

        // 本机光标移动（§1.4 对称无主从：PooledLocalFocus 在 PooledOpen 下检测跨出并发送 0x30，携带统一时标与运动锁）
        StateMachineEffects OnLocalCursorAt(
            double cursorX,
            double cursorY,
            int32_t pushDx,
            int32_t pushDy,
            int64_t wallClockMs,
            uint64_t nowMs = 0,
            bool isLocalDragging = false,
            std::optional<int64_t> unifiedTsUs = std::nullopt,
            std::string_view leaseOwnerHostId = {},
            uint8_t heldButtonsMask = 0u,
            bool isPhysicalLocalInput = true)
        {
            StateMachineEffects fx{};
            uint64_t const effectiveNowMs = (nowMs > 0)
                ? nowMs
                : (wallClockMs > 0 ? static_cast<uint64_t>(wallClockMs) : 0ULL);
            // 严禁使用远端注入、对端租约或墙钟兜底污染本机单调物理输入时间戳
            bool const leaseOwnedByLocalOrNone = leaseOwnerHostId.empty()
                || (!m_localHostId.empty()
                    && UnifiedEventPrecedence::CompareAsciiLower(leaseOwnerHostId, m_localHostId) == 0);
            if (isPhysicalLocalInput && nowMs > 0ULL && leaseOwnedByLocalOrNone)
            {
                RecordLocalPhysicalInput(static_cast<int64_t>(nowMs));
            }

            std::optional<std::pair<double, double>> prevPt;
            if (m_hasLastCursor)
            {
                prevPt = std::make_pair(m_lastCursorX, m_lastCursorY);
            }

            if (m_state == KvmState::PooledLocalFocus)
            {
                if (!IsEffectiveCrossingOpen())
                {
                    // PooledCursorLocked 态冻结接缝穿越与边缘辉光（但持续更新防反弹空间清除状态）
                    ObserveBounceGuard(prevPt, cursorX, cursorY, pushDx, pushDy, effectiveNowMs);
                    ResetLocalDragSeamHysteresis();
                    ResetCalibrationEdgeDamping();
                    SetVisual(fx, MakeHiddenVisual());
                    m_hasLastCursor = true;
                    m_lastCursorX = cursorX;
                    m_lastCursorY = cursorY;
                    return fx;
                }

                if (!m_config.enabled || !m_peerConnected || m_geometries.empty())
                {
                    bool const wasPooled = IsCrossingToggleActive();
                    m_state = KvmState::Locked;
                    m_recentLocalFocusGuardUntilMs = 0;
                    m_autoPoolKeepFocusUsedInCurrentLockedEpoch = false;
                    m_ledger.poolMode = PoolMode::Locked;
                    m_ledger.activeFocusHostId.clear();
                    m_ledger.initiatorHostId.clear();
                    m_ledger.sessionId = 0;
                    m_activeSessionId = 0;
                    m_crossingToggleActive = false;
                    m_remoteCrossingActive = false;
                    m_crossingArmedOnRemote = false;
                    ResetPendingOutboundCross();
                    ResetBounceGuard();
                    ResetLocalDragSeamHysteresis();
                    ResetLastCursor();
                    SetVisual(fx, MakeHiddenVisual());
                    if (wasPooled)
                    {
                        int64_t const nextEpoch = NextPoolEpochMs(static_cast<int64_t>(effectiveNowMs));
                        m_ledger.poolEpochMs = nextEpoch;
                        fx.runLocalKeyUpSweep = true;
                        fx.crossingActiveChanged = false;
                        fx.sendControlSync = MakeCrossingModeSyncMessage(
                            0,
                            false,
                            false,
                            nextEpoch,
                            "no_active_peer_display",
                            PeerProtocol::kKvmSymmetricProtocolVersion,
                            m_localHostId,
                            std::string{},
                            std::string{});
                    }
                    return fx;
                }
                ObserveBounceGuard(prevPt, cursorX, cursorY, pushDx, pushDy, effectiveNowMs);

                if (auto const* activeSeam = FindGeometryForCursorScreen(cursorX, cursorY))
                {
                    SetVisual(fx, MakeArmedSeamVisual(*activeSeam));
                }

                if (!isLocalDragging)
                {
                    ResetLocalDragSeamHysteresis();
                }
                if (!m_calibrationFreeCross)
                {
                    ResetCalibrationEdgeDamping();
                }

                uint64_t const minDwellMs = m_calibrationFreeCross ? kCalibrationReCrossMinDwellMs : kReCrossMinDwellMs;
                bool crossed = false;
                bool keepDragHysteresis = false;
                bool keepCalibrationDamping = false;
                for (auto const& geom : m_geometries)
                {
                    if (m_bounceGuard.Blocks(
                            geom.localDisplay.displayKey,
                            geom.localExitEdge,
                            effectiveNowMs,
                            minDwellMs,
                            EntryBounceGuard::EdgeCoordinate(geom.localDisplay, geom.localExitEdge)))
                    {
                        continue;
                    }
                    std::optional<SeamCrossHit> hit;
                    if (m_calibrationFreeCross)
                    {
                        hit = EvaluateCalibrationEdgeDamping(
                            geom, prevPt, cursorX, cursorY, pushDx, pushDy, effectiveNowMs, keepCalibrationDamping);
                    }
                    else
                    {
                        hit = EvaluateCrossingWithDragHysteresis(
                            geom, prevPt, cursorX, cursorY, pushDx, pushDy, effectiveNowMs, isLocalDragging, keepDragHysteresis);
                        if (!hit.has_value())
                        {
                            hit = TryRecoverBounceGuardEscapeCrossing(
                                geom, prevPt, cursorX, cursorY, pushDx, pushDy, effectiveNowMs, isLocalDragging, keepDragHysteresis);
                        }
                    }
                    if (!hit.has_value())
                    {
                        continue;
                    }
                    auto [entryX, entryY] = MapLocalCrossingToPeerEntry(
                        geom, hit->crossX, hit->crossY, m_calibrationFreeCross);
                    uint32_t const prevSid = (m_state == KvmState::PooledLocalFocus) ? m_activeSessionId : 0u;
                    m_activeSessionId = NextSessionId();
                    m_ledger.sessionId = m_activeSessionId;
                    if (m_ledger.poolMode == PoolMode::Locked)
                    {
                        // 校准期跨出保持不覆盖 poolMode，否则记录焦点移交至对端
                    }
                    else
                    {
                        m_ledger.activeFocusHostId = PeerHostId();
                    }
                    m_state = KvmState::PooledRemoteFocus;
                    m_crossingArmedOnRemote = IsEffectiveCrossingOpen();
                    m_pendingOutboundCrossUnifiedTsUs = unifiedTsUs;
                    m_pendingOutboundCrossLocalMs = effectiveNowMs;
                    m_pendingSwitchHandoff.Reset();
                    ResetBounceGuard();
                    ResetLocalDragSeamHysteresis();
                    ResetCalibrationEdgeDamping();
                    ResetLastCursor();

                    KvmCrossEnterMessage enter{};
                    enter.sessionId = m_activeSessionId;
                    enter.fromHostId = m_localHostId;
                    enter.targetDisplayKey = geom.peerDisplay.displayKey;
                    enter.entryX = entryX;
                    enter.entryY = entryY;
                    enter.swapCmdCtrl = EffectiveOutboundSwapCmdCtrl();
                    enter.tsMs = wallClockMs;
                    enter.unifiedTsUs = unifiedTsUs;
                    if (!leaseOwnerHostId.empty())
                    {
                        enter.leaseOwnerHostId = std::string(leaseOwnerHostId);
                    }
                    enter.heldButtonsMask = heldButtonsMask;
                    if (prevSid != 0u)
                    {
                        enter.prevSessionId = prevSid;
                    }

                    fx.runLocalKeyUpSweep = true;
                    fx.sendCrossEnter = std::move(enter);
                    fx.crossedSeam = true;
                    fx.setLocalCursorLocked = true;
                    fx.hideAndParkLocalCursor = true;
                    fx.parkSourceDisplay = geom.localDisplay;
                    fx.parkExitEdge = geom.localExitEdge;
                    fx.parkIsInternalLocalSeam = geom.isInternalLocalSeam;
                    SetVisual(fx, MakeHiddenVisual());
                    crossed = true;
                    break;
                }
                if (!crossed)
                {
                    if (isLocalDragging && !keepDragHysteresis)
                    {
                        ResetLocalDragSeamHysteresis();
                    }
                    if (m_calibrationFreeCross && !keepCalibrationDamping)
                    {
                        ResetCalibrationEdgeDamping();
                    }
                    if (!m_calibrationFreeCross && !keepDragHysteresis && !keepCalibrationDamping)
                    {
                        if (auto clamped = EvaluateBlockedBoundaryClamp(prevPt, cursorX, cursorY))
                        {
                            m_hasLastCursor = true;
                            m_lastCursorX = clamped->first;
                            m_lastCursorY = clamped->second;
                            fx.clampLocalCursor = *clamped;
                            return fx;
                        }
                    }
                    m_hasLastCursor = true;
                    m_lastCursorX = cursorX;
                    m_lastCursorY = cursorY;
                }
                return fx;
            }

            if (m_state == KvmState::ControlledByPeer)
            {
                ObserveBounceGuard(prevPt, cursorX, cursorY, pushDx, pushDy, effectiveNowMs);

                if (!isLocalDragging)
                {
                    ResetLocalDragSeamHysteresis();
                }
                if (!m_calibrationFreeCross)
                {
                    ResetCalibrationEdgeDamping();
                }

                bool const canReturn = m_hasAuthoritativeCrossingSync
                    ? (m_remoteCrossingActive || m_calibrationFreeCross)
                    : (m_crossingArmedOnRemote || m_remoteCrossingActive || m_calibrationFreeCross);

                if (canReturn && !m_geometries.empty())
                {
                    if (auto const* activeSeam = FindGeometryForCursorScreen(cursorX, cursorY))
                    {
                        SetVisual(fx, MakeArmedSeamVisual(*activeSeam));
                    }
                    uint64_t const minDwellMs = m_calibrationFreeCross ? kCalibrationReCrossMinDwellMs : kReCrossMinDwellMs;
                    bool returned = false;
                    bool keepDragHysteresis = false;
                    bool keepCalibrationDamping = false;
                    for (auto const& geom : m_geometries)
                    {
                        if (m_bounceGuard.Blocks(
                                geom.localDisplay.displayKey,
                                geom.localExitEdge,
                                effectiveNowMs,
                                minDwellMs,
                                EntryBounceGuard::EdgeCoordinate(geom.localDisplay, geom.localExitEdge)))
                        {
                            continue;
                        }
                        std::optional<SeamCrossHit> hit;
                        if (m_calibrationFreeCross)
                        {
                            hit = EvaluateCalibrationEdgeDamping(
                                geom, prevPt, cursorX, cursorY, pushDx, pushDy, effectiveNowMs, keepCalibrationDamping);
                        }
                        else
                        {
                            hit = EvaluateCrossingWithDragHysteresis(
                                geom, prevPt, cursorX, cursorY, pushDx, pushDy, effectiveNowMs, isLocalDragging, keepDragHysteresis);
                            if (!hit.has_value())
                            {
                                hit = TryRecoverBounceGuardEscapeCrossing(
                                    geom, prevPt, cursorX, cursorY, pushDx, pushDy, effectiveNowMs, isLocalDragging, keepDragHysteresis);
                            }
                        }
                        if (!hit.has_value())
                        {
                            continue;
                        }
                        auto [returnX, returnY] = MapLocalCrossingToPeerEntry(
                            geom, hit->crossX, hit->crossY, m_calibrationFreeCross);
                        KvmCrossLeaveMessage leave{};
                        leave.sessionId = m_activeSessionId;
                        leave.returnDisplayKey = geom.peerDisplay.displayKey;
                        leave.returnX = returnX;
                        leave.returnY = returnY;
                        leave.reason = "edge_return";
                        if (unifiedTsUs.has_value()) leave.unifiedTsUs = *unifiedTsUs;
                        if (!leaseOwnerHostId.empty()) leave.leaseOwnerHostId = std::string(leaseOwnerHostId);
                        leave.heldButtonsMask = heldButtonsMask;

                        RecordOutboundSessionEnd(effectiveNowMs > 0 ? effectiveNowMs : m_lastRemoteActivityMs);
                        m_state = KvmState::Locked;
                        m_recentLocalFocusGuardUntilMs = 0;
                        m_autoPoolKeepFocusUsedInCurrentLockedEpoch = false;
                        m_activeSessionId = 0;
                        m_crossingArmedOnRemote = false;
                        m_lastRemoteActivityMs = 0;
                        m_lastRemoteRealInputMs = 0;
                        ClearLastEntryAnchor();
                        ResetBounceGuard();
                        ResetLocalDragSeamHysteresis();
                        ResetCalibrationEdgeDamping();
                        ResetLastCursor();

                        fx.runLocalKeyUpSweep = true;
                        fx.sendCrossLeave = std::move(leave);
                        fx.crossedSeam = true;
                        SetVisual(fx, MakeHiddenVisual());
                        returned = true;
                        break;
                    }
                    if (!returned)
                    {
                        if (isLocalDragging && !keepDragHysteresis)
                        {
                            ResetLocalDragSeamHysteresis();
                        }
                        if (m_calibrationFreeCross && !keepCalibrationDamping)
                        {
                            ResetCalibrationEdgeDamping();
                        }
                        if (!m_calibrationFreeCross && !keepDragHysteresis && !keepCalibrationDamping)
                        {
                            if (auto clamped = EvaluateBlockedBoundaryClamp(prevPt, cursorX, cursorY))
                            {
                                m_hasLastCursor = true;
                                m_lastCursorX = clamped->first;
                                m_lastCursorY = clamped->second;
                                fx.clampLocalCursor = *clamped;
                                return fx;
                            }
                        }
                        m_hasLastCursor = true;
                        m_lastCursorX = cursorX;
                        m_lastCursorY = cursorY;
                    }
                }
                else
                {
                    ResetLocalDragSeamHysteresis();
                    ResetCalibrationEdgeDamping();
                    m_hasLastCursor = true;
                    m_lastCursorX = cursorX;
                    m_lastCursorY = cursorY;
                }
            }
            return fx;
        }

        // 收到对端 0x30 KvmCrossEnter（§1.4 去主从对称接收 + <=25ms 有界同毫秒 Glare 碰撞 Mac 优先收敛）
        StateMachineEffects OnRemoteCrossEnter(
            KvmCrossEnterMessage const& msg,
            uint64_t nowMs,
            int64_t epsilonUs = PeerProtocol::PeerClockSync::kBootstrapEpsilonUs)
        {
            StateMachineEffects fx{};
            AdvanceSessionWatermark(msg.sessionId);
            if (!m_config.enabled)
            {
                RecordOutboundSessionEnd(nowMs);
                fx.sendControlSync = MakeEmergencyReclaimMessage(msg.sessionId);
                return fx;
            }

            // 本机待决跨出 Glare 窗口过期清理（> 25ms 或单调时钟未前进时失效）
            if (m_pendingOutboundCrossLocalMs.has_value()
                && (nowMs < *m_pendingOutboundCrossLocalMs
                    || (nowMs - *m_pendingOutboundCrossLocalMs) > kGlareLocalMaxWindowMs))
            {
                ResetPendingOutboundCross();
            }

            // 因果返程豁免：对端携带的 prevSessionId 等于本机当前刚跨出的 activeSessionId，
            // 表明对端已接收本机 0x30 并基于该会话跨回，绝非并发 Glare 碰撞，直接放行接收。
            bool const isCausalReturn = (msg.prevSessionId.value_or(0u) != 0u)
                && (msg.prevSessionId.value_or(0u) == m_activeSessionId);
            if (isCausalReturn)
            {
                ResetPendingOutboundCross();
            }

            // 双端极端延迟下同时发出 0x30（Glare 碰撞）：
            // 严禁按 sessionId 大小或墙钟回退做非对称门控！
            // 仅当本机仍在 <=25ms 有界跨出窗内、双侧均携带真实同步 unifiedTsUs 且差值 <=25ms 时执行对称裁决：
            // - 若本机跨出胜出：维持 PooledRemoteFocus 并标记 glareRejectedRemoteEnter 供诊断日志输出；
            // - 其余一切情况（正常返程、>25ms、因果返程、缺失 unifiedTsUs 或对端胜出）：撤回本机跨出并显形光标落入 PooledLocalFocus！
            if (!isCausalReturn
                && m_state == KvmState::PooledRemoteFocus
                && m_pendingOutboundCrossLocalMs.has_value()
                && nowMs >= *m_pendingOutboundCrossLocalMs
                && (nowMs - *m_pendingOutboundCrossLocalMs) <= kGlareLocalMaxWindowMs
                && m_pendingOutboundCrossUnifiedTsUs.has_value()
                && msg.unifiedTsUs.has_value()
                && std::llabs(*msg.unifiedTsUs - *m_pendingOutboundCrossUnifiedTsUs) <= kGlareWindowUs)
            {
                int64_t const remoteTsUs = *msg.unifiedTsUs;
                int64_t const localTsUs = *m_pendingOutboundCrossUnifiedTsUs;
                std::string const remoteHost = !msg.fromHostId.empty() ? msg.fromHostId : PeerHostId();
                auto const cmp = UnifiedEventPrecedence::Compare(
                    remoteTsUs, PeerOs(), remoteHost, 0u,
                    localTsUs, LocalOs(), m_localHostId, 0u,
                    epsilonUs);
                if (cmp == UnifiedEventPrecedence::Order::After)
                {
                    // 本机跨出胜出：维持 PooledRemoteFocus
                    ResetPendingOutboundCross();
                    fx.glareRejectedRemoteEnter = true;
                    return fx;
                }
                // 对端跨出胜出：继续落入下方接收分支，撤回本机跨出并显形光标
            }

            // 对称拓扑门禁（§1.4）：
            // 1) 本机拓扑已初始化但 0 活跃屏：禁止进入 PooledLocalFocus 或升格 PooledOpen，直接回发 local_no_active_display 收敛。
            bool const localTopoInitialized = !m_localTopology.hostId.empty() || !m_localTopology.displays.empty();
            if (localTopoInitialized && CountActiveDisplays(m_localTopology) == 0)
            {
                bool const wasRemoteFocus = (m_state == KvmState::PooledRemoteFocus);
                bool const wasInSession = (m_state != KvmState::Locked);
                bool const wasAnyActive = IsCrossingToggleActive() || m_remoteCrossingActive;
                int64_t const nextEpoch = NextPoolEpochMs(static_cast<int64_t>(nowMs));
                RecordOutboundSessionEnd(nowMs);
                m_ledger.poolEpochMs = nextEpoch;
                m_ledger.poolMode = PoolMode::Locked;
                ResetPendingOutboundCross();
                if (wasRemoteFocus)
                {
                    fx.setLocalCursorLocked = false;
                    fx.hideAndParkLocalCursor = false;
                }
                if (wasInSession)
                {
                    fx.runLocalKeyUpSweep = true;
                    if (wasAnyActive)
                    {
                        fx.crossingActiveChanged = false;
                    }
                    m_ledger.activeFocusHostId.clear();
                    m_ledger.initiatorHostId.clear();
                    m_ledger.sessionId = 0;
                    m_state = KvmState::Locked;
                    m_recentLocalFocusGuardUntilMs = 0;
                    m_autoPoolKeepFocusUsedInCurrentLockedEpoch = false;
                    m_activeSessionId = 0;
                    m_crossingToggleActive = false;
                    m_remoteCrossingActive = false;
                    m_crossingArmedOnRemote = false;
                    m_lastRemoteActivityMs = 0;
                    m_lastRemoteRealInputMs = 0;
                    m_pendingSwitchHandoff.Reset();
                    ClearLastEntryAnchor();
                    ResetBounceGuard();
                    ResetLocalDragSeamHysteresis();
                    ResetLastCursor();
                    SetVisual(fx, MakeHiddenVisual());
                }
                fx.sendControlSync = MakeEmergencyReclaimMessage(
                    msg.sessionId,
                    "local_no_active_display",
                    nextEpoch,
                    PeerProtocol::kKvmSymmetricProtocolVersion,
                    m_localHostId,
                    m_localHostId,
                    LocalOs());
                return fx;
            }

            // 2) 非校准自由跨屏且已收到对端拓扑时：对端断连或无独立活跃屏 -> 禁止解锁→重锁抖动
            if (!m_calibrationFreeCross && m_peerTopology.has_value())
            {
                bool const peerMissing = !m_peerConnected
                    || !HasIndependentActivePeerDisplay(m_localTopology, &(*m_peerTopology));
                if (peerMissing)
                {
                    std::string const reason = !m_peerConnected
                        ? "peer_disconnected"
                        : "no_active_peer_display";
                    int64_t const nextEpoch = NextPoolEpochMs(static_cast<int64_t>(nowMs));
                    if (m_state == KvmState::Locked)
                    {
                        RecordOutboundSessionEnd(nowMs);
                        m_ledger.poolEpochMs = nextEpoch;
                        m_ledger.poolMode = PoolMode::Locked;
                        fx.sendControlSync = MakeEmergencyReclaimMessage(
                            msg.sessionId,
                            reason,
                            nextEpoch,
                            PeerProtocol::kKvmSymmetricProtocolVersion,
                            m_localHostId,
                            m_localHostId,
                            LocalOs());
                        return fx;
                    }
                    if (m_state == KvmState::PooledRemoteFocus)
                    {
                        double entryX = msg.entryX;
                        double entryY = msg.entryY;
                        if (auto const* matchedSeam = FindSeamForLanding(msg.targetDisplayKey, entryX, entryY))
                        {
                            auto [clampedX, clampedY] = ClampEntryPointInset(
                                matchedSeam->localDisplay, matchedSeam->localExitEdge, entryX, entryY);
                            entryX = clampedX;
                            entryY = clampedY;
                        }
                        RecordOutboundSessionEnd(nowMs);
                        m_ledger.poolEpochMs = nextEpoch;
                        m_ledger.poolMode = PoolMode::Locked;
                        m_ledger.activeFocusHostId.clear();
                        m_ledger.initiatorHostId.clear();
                        m_ledger.sessionId = 0;
                        m_state = KvmState::Locked;
                        m_recentLocalFocusGuardUntilMs = 0;
                        m_autoPoolKeepFocusUsedInCurrentLockedEpoch = false;
                        m_activeSessionId = 0;
                        m_crossingToggleActive = false;
                        m_remoteCrossingActive = false;
                        m_crossingArmedOnRemote = false;
                        m_lastRemoteActivityMs = 0;
                        m_lastRemoteRealInputMs = 0;
                        ResetPendingOutboundCross();
                        m_pendingSwitchHandoff.Reset();
                        ClearLastEntryAnchor();
                        ResetBounceGuard();
                        ResetLocalDragSeamHysteresis();
                        ResetLastCursor();

                        fx.setLocalCursorLocked = false;
                        fx.hideAndParkLocalCursor = false;
                        fx.warpLocalCursor = std::make_pair(entryX, entryY);
                        fx.runLocalKeyUpSweep = true;
                        fx.crossingActiveChanged = false;
                        fx.sendControlSync = MakeCrossingModeSyncMessage(
                            0,
                            false,
                            false,
                            nextEpoch,
                            reason,
                            PeerProtocol::kKvmSymmetricProtocolVersion,
                            m_localHostId,
                            std::string{},
                            std::string{});
                        SetVisual(fx, MakeHiddenVisual());
                        return fx;
                    }
                }
            }

            bool const wasRemoteFocus = (m_state == KvmState::PooledRemoteFocus);
            if (wasRemoteFocus)
            {
                fx.setLocalCursorLocked = false;
                fx.hideAndParkLocalCursor = false;
            }
            fx.runLocalKeyUpSweep = true;

            m_activeSessionId = msg.sessionId;
            m_ledger.sessionId = msg.sessionId;
            if (m_ledger.poolMode == PoolMode::Locked)
            {
                m_ledger.poolMode = PoolMode::PooledOpen;
            }
            m_ledger.activeFocusHostId = m_localHostId;
            if (m_ledger.initiatorHostId.empty())
            {
                m_ledger.initiatorHostId = !msg.fromHostId.empty() ? msg.fromHostId : PeerHostId();
            }

            m_state = KvmState::PooledLocalFocus;
            m_recentLocalFocusGuardUntilMs = 0;
            m_crossingToggleActive = true;
            m_remoteCrossingActive = (m_ledger.poolMode == PoolMode::PooledOpen);
            m_crossingArmedOnRemote = IsEffectiveCrossingOpen();
            m_remoteSwapCmdCtrl = msg.swapCmdCtrl;
            m_lastRemoteActivityMs = nowMs;
            m_lastRemoteRealInputMs = nowMs;
            ResetPendingOutboundCross();
            m_pendingSwitchHandoff.Reset();
            ResetBounceGuard();
            ResetLocalDragSeamHysteresis();
            ResetCalibrationEdgeDamping();

            double entryX = msg.entryX;
            double entryY = msg.entryY;
            if (auto const* matchedSeam = FindSeamForLanding(msg.targetDisplayKey, entryX, entryY))
            {
                double const entryInset = m_calibrationFreeCross
                    ? CalibrationEntryInsetForEdge(matchedSeam->localDisplay, matchedSeam->localExitEdge)
                    : kEntryEdgeInsetLogical;
                auto [clampedX, clampedY] = ClampEntryPointInset(
                    matchedSeam->localDisplay, matchedSeam->localExitEdge, entryX, entryY, entryInset);
                entryX = clampedX;
                entryY = clampedY;
                if (m_calibrationFreeCross
                    || InwardDistanceFromEdge(matchedSeam->localDisplay, matchedSeam->localExitEdge, entryX, entryY)
                        < kRearmClearanceLogical)
                {
                    ArmBounceGuard(matchedSeam->localDisplay.displayKey, matchedSeam->localExitEdge, nowMs);
                }
            }

            SyncCursorAnchor(entryX, entryY);
            m_hasLastEntryAnchor = true;
            m_lastEntryTargetDisplayKey = msg.targetDisplayKey;
            m_lastEntryX = entryX;
            m_lastEntryY = entryY;
            fx.warpLocalCursor = std::make_pair(entryX, entryY);
            fx.crossedSeam = wasRemoteFocus;
            fx.inheritedLeaseOwnerHostId = msg.leaseOwnerHostId;
            fx.inheritedHeldButtonsMask = msg.heldButtonsMask;
            if (IsEffectiveCrossingOpen() && m_geometry.valid)
            {
                SetVisual(fx, MakeArmedSeamVisual(m_geometry));
            }
            else
            {
                SetVisual(fx, MakeHiddenVisual());
            }
            return fx;
        }

        // 收到对端 0x31 KvmCrossLeave（兼容 v1 返回及反向文件拖拽焦点归还，去角色化）
        StateMachineEffects OnRemoteCrossLeave(KvmCrossLeaveMessage const& msg, uint64_t nowMs = 0)
        {
            StateMachineEffects fx{};
            AdvanceSessionWatermark(msg.sessionId);
            if (m_state == KvmState::PooledRemoteFocus)
            {
                if (msg.sessionId != 0 && m_activeSessionId != 0 && msg.sessionId != m_activeSessionId)
                {
                    return fx;
                }
                double returnX = msg.returnX;
                double returnY = msg.returnY;
                ResolvedCrossingGeometry const* matchedSeam = FindSeamForLanding(msg.returnDisplayKey, returnX, returnY);
                ResetBounceGuard();
                ResetLocalDragSeamHysteresis();
                ResetCalibrationEdgeDamping();
                if (matchedSeam != nullptr)
                {
                    double const returnInset = m_calibrationFreeCross
                        ? CalibrationEntryInsetForEdge(matchedSeam->localDisplay, matchedSeam->localExitEdge)
                        : kEntryEdgeInsetLogical;
                    auto [clampedX, clampedY] = ClampEntryPointInset(
                        matchedSeam->localDisplay, matchedSeam->localExitEdge, returnX, returnY, returnInset);
                    returnX = clampedX;
                    returnY = clampedY;
                }

                ResetPendingOutboundCross();
                m_crossingArmedOnRemote = IsEffectiveCrossingOpen();
                fx.setLocalCursorLocked = false;
                fx.hideAndParkLocalCursor = false;
                fx.warpLocalCursor = std::make_pair(returnX, returnY);
                fx.crossedSeam = msg.reason == "edge_return";
                fx.inheritedLeaseOwnerHostId = msg.leaseOwnerHostId;
                fx.inheritedHeldButtonsMask = msg.heldButtonsMask;

                bool const topologyValid = m_config.enabled
                    && m_peerConnected
                    && HasIndependentActivePeerDisplay(m_localTopology, m_peerTopology ? &(*m_peerTopology) : nullptr)
                    && !m_geometries.empty()
                    && m_geometry.valid;

                if ((IsPooled() || m_calibrationFreeCross) && topologyValid)
                {
                    m_state = KvmState::PooledLocalFocus;
                    m_ledger.activeFocusHostId = m_localHostId;
                    SyncCursorAnchor(returnX, returnY);
                    if (matchedSeam != nullptr)
                    {
                        if (m_calibrationFreeCross
                            || InwardDistanceFromEdge(matchedSeam->localDisplay, matchedSeam->localExitEdge, returnX, returnY)
                                < kRearmClearanceLogical)
                        {
                            ArmBounceGuard(matchedSeam->localDisplay.displayKey, matchedSeam->localExitEdge, nowMs);
                        }
                        if (IsEffectiveCrossingOpen())
                        {
                            SetVisual(fx, MakeArmedSeamVisual(*matchedSeam));
                        }
                        else
                        {
                            SetVisual(fx, MakeHiddenVisual());
                        }
                    }
                    else if (IsEffectiveCrossingOpen())
                    {
                        SetVisual(fx, MakeArmedSeamVisual(m_geometry));
                    }
                    else
                    {
                        SetVisual(fx, MakeHiddenVisual());
                    }
                }
                else
                {
                    bool const wasPooled = IsCrossingToggleActive();
                    m_state = KvmState::Locked;
                    m_recentLocalFocusGuardUntilMs = 0;
                    m_autoPoolKeepFocusUsedInCurrentLockedEpoch = false;
                    m_ledger.poolMode = PoolMode::Locked;
                    m_ledger.activeFocusHostId.clear();
                    m_ledger.initiatorHostId.clear();
                    m_ledger.sessionId = 0;
                    m_activeSessionId = 0;
                    m_crossingToggleActive = false;
                    m_remoteCrossingActive = false;
                    m_crossingArmedOnRemote = false;
                    ResetLastCursor();
                    SetVisual(fx, MakeHiddenVisual());
                    if (wasPooled)
                    {
                        int64_t const nextEpoch = NextPoolEpochMs(static_cast<int64_t>(nowMs));
                        m_ledger.poolEpochMs = nextEpoch;
                        fx.crossingActiveChanged = false;
                        fx.sendControlSync = MakeCrossingModeSyncMessage(
                            0,
                            false,
                            false,
                            nextEpoch,
                            "return_topology_invalid",
                            PeerProtocol::kKvmSymmetricProtocolVersion,
                            m_localHostId,
                            std::string{},
                            std::string{});
                    }
                }
                return fx;
            }
            if (m_state == KvmState::ControlledByPeer)
            {
                if (msg.sessionId != 0 && m_activeSessionId != 0 && msg.sessionId != m_activeSessionId)
                {
                    return fx;
                }
                m_state = KvmState::Locked;
                m_recentLocalFocusGuardUntilMs = 0;
                m_autoPoolKeepFocusUsedInCurrentLockedEpoch = false;
                m_ledger.poolMode = PoolMode::Locked;
                m_ledger.activeFocusHostId.clear();
                m_ledger.sessionId = 0;
                m_activeSessionId = 0;
                m_crossingToggleActive = false;
                m_remoteCrossingActive = false;
                m_crossingArmedOnRemote = false;
                m_lastRemoteActivityMs = 0;
                m_lastRemoteRealInputMs = 0;
                ClearLastEntryAnchor();
                ResetBounceGuard();
                ResetLocalDragSeamHysteresis();
                ResetLastCursor();
                fx.runLocalKeyUpSweep = true;
                SetVisual(fx, MakeHiddenVisual());
            }
            return fx;
        }

        // 收到对端 0x32 KvmInputBatch（去角色化：PooledLocalFocus 与兼容 ControlledByPeer 均接受对端输入）
        StateMachineEffects OnRemoteInputBatch(KvmInputBatch const& batch, uint64_t nowMs)
        {
            StateMachineEffects fx{};
            AdvanceSessionWatermark(batch.sessionId);
            if (m_state != KvmState::PooledLocalFocus && m_state != KvmState::ControlledByPeer)
            {
                if (m_state != KvmState::PooledRemoteFocus && CanEmitOrphanReclaim(nowMs))
                {
                    RecordOutboundSessionEnd(nowMs);
                    fx.sendControlSync = MakeEmergencyReclaimMessage(batch.sessionId);
                }
                return fx;
            }
            if (batch.sessionId != 0 && m_activeSessionId != 0 && batch.sessionId != m_activeSessionId)
            {
                return fx;
            }
            m_lastRemoteActivityMs = nowMs;
            if (!batch.events.empty())
            {
                m_lastRemoteRealInputMs = nowMs;
            }
            m_remoteSwapCmdCtrl = batch.SwapCmdCtrl();

            bool armed = IsEffectiveCrossingOpen();
            if (!m_hasAuthoritativeCrossingSync)
            {
                m_remoteCrossingActive = batch.CrossingArmedOnRemote();
                if (m_state == KvmState::PooledLocalFocus && m_ledger.poolMode != PoolMode::Locked)
                {
                    m_ledger.poolMode = m_remoteCrossingActive ? PoolMode::PooledOpen : PoolMode::PooledCursorLocked;
                }
                armed = m_remoteCrossingActive || m_calibrationFreeCross;
            }
            if (armed != m_crossingArmedOnRemote)
            {
                m_crossingArmedOnRemote = armed;
                if (!armed)
                {
                    ResetLastCursor();
                }
                if (armed && m_geometry.valid)
                {
                    SetVisual(fx, MakeArmedSeamVisual(m_geometry));
                }
                else
                {
                    SetVisual(fx, MakeHiddenVisual());
                }
            }
            return fx;
        }

        // 收到对端 0x33 KvmKeyUpSweep
        StateMachineEffects OnRemoteKeyUpSweep(KvmKeyUpSweepMessage const& msg)
        {
            StateMachineEffects fx{};
            AdvanceSessionWatermark(msg.sessionId);
            fx.runLocalKeyUpSweep = true;
            return fx;
        }

        // 收到对端 0x34 KvmControlSync（对称 LWW 合体同步、motion_lease_sync、role_sync 静默忽略）
        StateMachineEffects OnRemoteControlSync(
            KvmControlSyncMessage const& msg,
            uint64_t nowMs,
            bool localHeldInputs = false,
            bool localActiveDrag = false,
            int64_t epochNowMs = 0)
        {
            StateMachineEffects fx{};
            int64_t const effectiveEpochNowMs = (epochNowMs > 0) ? epochNowMs : static_cast<int64_t>(nowMs);
            AdvanceSessionWatermark(msg.sessionId);

            // 旧版 role_sync 静默忽略（§1.2 & §5.3.1）
            if (msg.action == kControlActionRoleSync)
            {
                return fx;
            }

            if (msg.action == kControlActionMotionLeaseSync)
            {
                fx.inheritedLeaseOwnerHostId = msg.leaseOwnerHostId;
                return fx;
            }

            if (msg.action == kControlActionCrossingModeSync)
            {
                std::string const remoteWriter = (msg.writerHostId.has_value() && !msg.writerHostId->empty())
                    ? *msg.writerHostId
                    : PeerHostId();
                std::string const remoteWriterOs = (UnifiedEventPrecedence::CompareAsciiLower(remoteWriter, m_localHostId) == 0)
                    ? LocalOs()
                    : PeerOs();

                // 对称 LWW（按 (epochMs, writerHostId) 决胜；同 epochMs 异构 Mac 优先、同构小 hostId 优先）
                if (m_hasAuthoritativeCrossingSync)
                {
                    if (msg.epochMs < m_ledger.poolEpochMs)
                    {
                        return fx;
                    }
                    if (msg.epochMs == m_ledger.poolEpochMs
                        && !remoteWriter.empty()
                        && !m_ledger.poolWriterHostId.empty()
                        && UnifiedEventPrecedence::CompareAsciiLower(remoteWriter, m_ledger.poolWriterHostId) != 0)
                    {
                        std::string const localWriterOs = m_ledger.poolWriterOs.empty() ? LocalOs() : m_ledger.poolWriterOs;
                        bool const remoteWins = UnifiedEventPrecedence::IsHighPriorityHost(
                            remoteWriterOs, localWriterOs, remoteWriter, m_ledger.poolWriterHostId);
                        if (!remoteWins)
                        {
                            return fx;
                        }
                    }
                }

                bool const nextActive = msg.crossingActive.value_or(false);
                bool const lockedOnScreen = msg.cursorLockedOnPeer.value_or(false);
                bool const isSymV2 = msg.kvmSymVer.value_or(0) >= PeerProtocol::kKvmSymmetricProtocolVersion
                    || msg.activeFocusHostId.has_value()
                    || msg.writerHostId.has_value()
                    || msg.initiatorHostId.has_value();
                std::string const normalizedReason = NormalizeAsciiTrimLower(msg.reason);

                if (nextActive && !m_config.enabled)
                {
                    fx.sendControlSync = MakeCrossingModeRejectMessage(msg.sessionId, "peer_disabled", msg.epochMs);
                    return fx;
                }

                // 铁闸 1：3xEsc 紧急收回暂停自动入池后，不得被 auto_pool / auto_pool_keep_focus 静默清除或污染水位
                if (nextActive
                    && m_emergencyReclaimPausedAutoPool
                    && (normalizedReason == "auto_pool" || normalizedReason == "auto_pool_keep_focus"))
                {
                    fx.sendControlSync = MakeCrossingModeRejectMessage(
                        msg.sessionId,
                        "emergency_reclaim_paused",
                        effectiveEpochNowMs,
                        PeerProtocol::kKvmSymmetricProtocolVersion,
                        m_localHostId);
                    return fx;
                }

                // 分支 A：Toggle OFF -> 双端同步退回 Locked
                if (!nextActive && (isSymV2 || !lockedOnScreen))
                {
                    m_hasAuthoritativeCrossingSync = true;
                    m_lastCrossingSyncEpochMs = msg.epochMs;
                    m_ledger.poolEpochMs = msg.epochMs;
                    m_ledger.poolWriterHostId = remoteWriter;
                    m_ledger.poolWriterOs = remoteWriterOs;

                    bool const wasAnyActive = (m_ledger.poolMode != PoolMode::Locked)
                        || m_crossingToggleActive
                        || m_remoteCrossingActive;
                    bool const wasLocked = (m_state == KvmState::Locked);
                    bool const prevCursorLocked = (m_ledger.poolMode == PoolMode::PooledCursorLocked);
                    bool const wasRemoteFocus = (m_state == KvmState::PooledRemoteFocus);

                    m_ledger.poolMode = PoolMode::Locked;
                    m_ledger.activeFocusHostId.clear();
                    m_ledger.initiatorHostId.clear();
                    m_ledger.sessionId = 0;
                    m_activeSessionId = 0;
                    m_crossingToggleActive = false;
                    m_remoteCrossingActive = false;
                    m_crossingArmedOnRemote = false;
                    if (msg.reason == "emergency_reclaim")
                    {
                        m_emergencyReclaimPausedAutoPool = true;
                    }
                    m_lastRemoteActivityMs = 0;
                    m_lastRemoteRealInputMs = 0;
                    ResetPendingOutboundCross();
                    ClearLastEntryAnchor();
                    m_pendingSwitchHandoff.Reset();
                    ResetBounceGuard();
                    ResetLocalDragSeamHysteresis();
                    ResetLastCursor();

                    if (!m_calibrationFreeCross)
                    {
                        m_state = KvmState::Locked;
                        bool const isInternalSelfHealEcho = wasLocked
                            && (normalizedReason == "watchdog_timeout"
                                || normalizedReason == "controlled_idle_preempt"
                                || normalizedReason == "tray_reclaim"
                                || normalizedReason == "manual_reclaim");
                        if (!isInternalSelfHealEcho)
                        {
                            m_recentLocalFocusGuardUntilMs = 0;
                        }
                        m_autoPoolKeepFocusUsedInCurrentLockedEpoch = false;
                    }
                    if (wasRemoteFocus)
                    {
                        fx.setLocalCursorLocked = false;
                        fx.hideAndParkLocalCursor = false;
                    }
                    fx.runLocalKeyUpSweep = true;
                    SetVisual(fx, MakeHiddenVisual());

                    if (wasAnyActive)
                    {
                        fx.crossingActiveChanged = false;
                        CrossingNotification notif{};
                        notif.kind = (msg.reason == "emergency_reclaim")
                            ? CrossingNotificationKind::DeactivatedReclaimedToController
                            : CrossingNotificationKind::Deactivated;
                        notif.rejectReason = ToggleRejectReason::None;
                        notif.reason = msg.reason;
                        if (msg.reason == "emergency_reclaim")
                        {
                            if (msg.initiatorHostId.has_value() && !msg.initiatorHostId->empty())
                            {
                                notif.initiatorHostId = *msg.initiatorHostId;
                            }
                            else if (!remoteWriter.empty())
                            {
                                notif.initiatorHostId = remoteWriter;
                            }
                            if (msg.initiatorOs.has_value() && !msg.initiatorOs->empty())
                            {
                                notif.initiatorOs = PeerProtocol::NormalizeOsTag(*msg.initiatorOs);
                            }
                            else if (m_peerTopology.has_value() && !m_peerTopology->os.empty())
                            {
                                notif.initiatorOs = PeerProtocol::NormalizeOsTag(m_peerTopology->os);
                            }
                            else if (!m_knownPeerOs.empty())
                            {
                                notif.initiatorOs = PeerProtocol::NormalizeOsTag(m_knownPeerOs);
                            }
                            notif.cancelledItems = MergeCancelledItems(
                                msg.cancelledItems, wasAnyActive, prevCursorLocked, localHeldInputs, localActiveDrag);
                        }
                        fx.notifyCrossing = std::move(notif);
                    }
                    return fx;
                }

                // 分支 B：兼容 v1 cursorLockedOnPeer=true 且 crossingActive=false
                if (!nextActive && lockedOnScreen && !isSymV2)
                {
                    m_hasAuthoritativeCrossingSync = true;
                    m_lastCrossingSyncEpochMs = msg.epochMs;
                    m_ledger.poolEpochMs = msg.epochMs;
                    m_ledger.poolWriterHostId = remoteWriter;
                    m_ledger.poolWriterOs = remoteWriterOs;

                    PoolMode const prevMode = m_ledger.poolMode;
                    m_ledger.poolMode = PoolMode::PooledCursorLocked;
                    m_remoteCrossingActive = false;
                    m_crossingArmedOnRemote = m_calibrationFreeCross;
                    if (!m_calibrationFreeCross)
                    {
                        ResetLastCursor();
                        SetVisual(fx, MakeHiddenVisual());
                    }
                    if (prevMode != PoolMode::PooledCursorLocked)
                    {
                        fx.crossingActiveChanged = false;
                        fx.notifyCrossing = CrossingNotification{
                            CrossingNotificationKind::DeactivatedCursorLockedOnPeer,
                            ToggleRejectReason::None,
                            msg.reason,
                            std::nullopt, std::nullopt, std::nullopt
                        };
                    }
                    return fx;
                }

                // 分支 C：合体激活（PooledOpen 或 PooledCursorLocked）
                bool const wasLockedState = (m_state == KvmState::Locked);
                bool const wasRemoteFocus = (m_state == KvmState::PooledRemoteFocus);
                PoolMode const prevMode = m_ledger.poolMode;
                bool const wasPooled = (prevMode != PoolMode::Locked);
                PoolMode const nextMode = lockedOnScreen ? PoolMode::PooledCursorLocked : PoolMode::PooledOpen;

                std::string targetFocus;
                if (msg.activeFocusHostId.has_value() && !msg.activeFocusHostId->empty())
                {
                    targetFocus = *msg.activeFocusHostId;
                }
                else if (msg.initiatorHostId.has_value() && !msg.initiatorHostId->empty())
                {
                    targetFocus = *msg.initiatorHostId;
                }
                else if (!remoteWriter.empty())
                {
                    targetFocus = remoteWriter;
                }
                else
                {
                    targetFocus = PeerHostId();
                }

                bool const focusIsLocal = !m_localHostId.empty()
                    && UnifiedEventPrecedence::CompareAsciiLower(targetFocus, m_localHostId) == 0;
                bool const localHasActiveDisplay = (m_localTopology.activeDisplayCount > 0
                    && CountActiveDisplays(m_localTopology) > 0);

                // 铁闸 3：任何 0x34(active=true, focus=peer) 进入 PooledRemoteFocus 前的拓扑与接缝门禁（拒收前不污染 watermark）
                if (!focusIsLocal)
                {
                    if (!m_peerConnected)
                    {
                        fx.sendControlSync = MakeCrossingModeRejectMessage(
                            msg.sessionId,
                            "peer_disconnected",
                            effectiveEpochNowMs,
                            PeerProtocol::kKvmSymmetricProtocolVersion,
                            m_localHostId);
                        return fx;
                    }
                    if (!HasIndependentActivePeerDisplay(m_localTopology, m_peerTopology ? &(*m_peerTopology) : nullptr))
                    {
                        fx.sendControlSync = MakeCrossingModeRejectMessage(
                            msg.sessionId,
                            "no_active_peer_display",
                            effectiveEpochNowMs,
                            PeerProtocol::kKvmSymmetricProtocolVersion,
                            m_localHostId);
                        return fx;
                    }
                    // 无头模式豁免：仅当本机存在活跃屏时要求有效重叠接缝，杜绝拉入有去无回的 PooledRemoteFocus
                    if (localHasActiveDisplay && (m_geometries.empty() || !m_geometry.valid))
                    {
                        fx.sendControlSync = MakeCrossingModeRejectMessage(
                            msg.sessionId,
                            "no_overlapping_seam",
                            effectiveEpochNowMs,
                            PeerProtocol::kKvmSymmetricProtocolVersion,
                            m_localHostId);
                        return fx;
                    }
                }

                // 铁闸 2：防抢焦点（扩展至 Locked || PooledLocalFocus）+ senderIdleMs 活跃度零乒乓裁决
                if (!lockedOnScreen
                    && !focusIsLocal
                    && !m_localHostId.empty()
                    && localHasActiveDisplay
                    && !m_sessionLocked
                    && !m_secureInputOrDesktopActive
                    && !m_autoPoolKeepFocusUsedInCurrentLockedEpoch)
                {
                    int64_t const nowSigned = static_cast<int64_t>(nowMs);
                    bool const inGuardWindow = (m_recentLocalFocusGuardUntilMs > 0
                        && nowSigned < m_recentLocalFocusGuardUntilMs);
                    bool const hasRecentInput = (m_lastLocalPhysicalInputMs > 0
                        && nowSigned >= m_lastLocalPhysicalInputMs
                        && (nowSigned - m_lastLocalPhysicalInputMs) <= kAutoPoolLocalFocusGuardMs);
                    bool const isProtectedLocalFocus = (inGuardWindow || hasRecentInput);
                    std::optional<int64_t> const localIdleMs = CurrentLocalInputIdleMs(nowSigned);
                    bool shouldKeepLocalFocus = false;

                    if (normalizedReason == "auto_pool"
                        && (wasLockedState || m_state == KvmState::PooledLocalFocus))
                    {
                        if (!msg.senderIdleMs.has_value())
                        {
                            shouldKeepLocalFocus = isProtectedLocalFocus;
                        }
                        else if (localIdleMs.has_value()
                            && (isProtectedLocalFocus || m_state == KvmState::PooledLocalFocus))
                        {
                            if (*localIdleMs < *msg.senderIdleMs)
                            {
                                shouldKeepLocalFocus = true;
                            }
                            else if (*localIdleMs > *msg.senderIdleMs)
                            {
                                shouldKeepLocalFocus = false;
                            }
                            else
                            {
                                shouldKeepLocalFocus = UnifiedEventPrecedence::IsHighPriorityHost(
                                    LocalOs(), PeerOs(), m_localHostId, PeerHostId());
                            }
                        }
                    }
                    else if (normalizedReason == "auto_pool_keep_focus"
                        && m_state == KvmState::PooledLocalFocus
                        && msg.senderIdleMs.has_value())
                    {
                        if (isProtectedLocalFocus
                            && localIdleMs.has_value()
                            && *localIdleMs < *msg.senderIdleMs)
                        {
                            shouldKeepLocalFocus = true;
                        }
                    }

                    if (shouldKeepLocalFocus)
                    {
                        m_autoPoolKeepFocusUsedInCurrentLockedEpoch = true;
                        m_recentLocalFocusGuardUntilMs = 0;

                        int64_t const keepFocusEpoch = (std::max)(msg.epochMs + 1, NextPoolEpochMs(effectiveEpochNowMs));
                        m_activeSessionId = NextSessionId();
                        m_ledger.poolEpochMs = keepFocusEpoch;
                        m_lastCrossingSyncEpochMs = keepFocusEpoch;
                        m_hasAuthoritativeCrossingSync = true;
                        m_ledger.poolWriterHostId = m_localHostId;
                        m_ledger.poolWriterOs = LocalOs();
                        m_ledger.poolMode = PoolMode::PooledOpen;
                        m_ledger.initiatorHostId = m_localHostId;
                        m_ledger.activeFocusHostId = m_localHostId;
                        m_ledger.sessionId = m_activeSessionId;

                        m_state = KvmState::PooledLocalFocus;
                        m_crossingToggleActive = true;
                        m_emergencyReclaimPausedAutoPool = false;
                        m_remoteCrossingActive = true;
                        m_crossingArmedOnRemote = IsEffectiveCrossingOpen();
                        m_lastRemoteActivityMs = 0;
                        m_lastRemoteRealInputMs = 0;
                        ResetPendingOutboundCross();
                        ResetLocalDragSeamHysteresis();
                        ResetLastCursor();

                        fx.sendControlSync = MakeCrossingModeSyncMessage(
                            m_activeSessionId,
                            true,
                            false,
                            keepFocusEpoch,
                            "auto_pool_keep_focus",
                            PeerProtocol::kKvmSymmetricProtocolVersion,
                            m_localHostId,
                            m_localHostId,
                            m_localHostId,
                            std::nullopt,
                            std::nullopt,
                            localIdleMs);
                        if (!wasPooled)
                        {
                            fx.crossingActiveChanged = true;
                            fx.notifyCrossing = CrossingNotification{
                                CrossingNotificationKind::Activated,
                                ToggleRejectReason::None,
                                "auto_pool_keep_focus",
                                std::nullopt, std::nullopt, std::nullopt
                            };
                        }
                        if (IsEffectiveCrossingOpen() && m_geometry.valid)
                        {
                            SetVisual(fx, MakeArmedSeamVisual(m_geometry));
                        }
                        else
                        {
                            SetVisual(fx, MakeHiddenVisual());
                        }
                        return fx;
                    }
                }

                // 门禁全部通过后提交 LWW 水位
                m_hasAuthoritativeCrossingSync = true;
                m_lastCrossingSyncEpochMs = msg.epochMs;
                m_ledger.poolEpochMs = msg.epochMs;
                m_ledger.poolWriterHostId = remoteWriter;
                m_ledger.poolWriterOs = remoteWriterOs;

                m_ledger.poolMode = nextMode;
                m_ledger.activeFocusHostId = targetFocus;
                if (msg.initiatorHostId.has_value() && !msg.initiatorHostId->empty())
                {
                    m_ledger.initiatorHostId = *msg.initiatorHostId;
                }
                else if (m_ledger.initiatorHostId.empty())
                {
                    m_ledger.initiatorHostId = targetFocus;
                }
                if (msg.sessionId != 0)
                {
                    m_activeSessionId = msg.sessionId;
                    m_ledger.sessionId = msg.sessionId;
                }
                m_crossingToggleActive = true;
                m_emergencyReclaimPausedAutoPool = false;
                m_recentLocalFocusGuardUntilMs = 0;
                m_remoteCrossingActive = (nextMode == PoolMode::PooledOpen);
                m_crossingArmedOnRemote = IsEffectiveCrossingOpen();
                ResetPendingOutboundCross();
                if (msg.leaseOwnerHostId.has_value())
                {
                    fx.inheritedLeaseOwnerHostId = msg.leaseOwnerHostId;
                }

                if (focusIsLocal)
                {
                    m_state = KvmState::PooledLocalFocus;
                    if (wasRemoteFocus)
                    {
                        fx.setLocalCursorLocked = false;
                        fx.hideAndParkLocalCursor = false;
                    }
                    if (IsEffectiveCrossingOpen() && m_geometry.valid)
                    {
                        SetVisual(fx, MakeArmedSeamVisual(m_geometry));
                    }
                    else
                    {
                        SetVisual(fx, MakeHiddenVisual());
                    }
                }
                else
                {
                    // 对端为焦点：本机立即从 Locked（或 LWW 竞败的 PooledLocalFocus）一步切入 PooledRemoteFocus 并隐藏停泊本地光标！
                    bool const wasNotRemoteFocus = !wasRemoteFocus;
                    m_state = KvmState::PooledRemoteFocus;
                    ResetBounceGuard();
                    ResetLocalDragSeamHysteresis();
                    ResetLastCursor();
                    if (wasNotRemoteFocus)
                    {
                        fx.setLocalCursorLocked = true;
                        fx.hideAndParkLocalCursor = true;
                    }
                    SetVisual(fx, MakeHiddenVisual());
                }

                if (!wasPooled)
                {
                    fx.crossingActiveChanged = true;
                    fx.notifyCrossing = CrossingNotification{
                        (nextMode == PoolMode::PooledCursorLocked)
                            ? CrossingNotificationKind::CursorLocked
                            : CrossingNotificationKind::Activated,
                        ToggleRejectReason::None,
                        msg.reason,
                        std::nullopt, std::nullopt, std::nullopt
                    };
                }
                else if (prevMode != nextMode)
                {
                    fx.notifyCrossing = CrossingNotification{
                        (nextMode == PoolMode::PooledCursorLocked)
                            ? CrossingNotificationKind::CursorLocked
                            : CrossingNotificationKind::CursorUnlocked,
                        ToggleRejectReason::None,
                        msg.reason,
                        std::nullopt, std::nullopt, std::nullopt
                    };
                }
                else if (!wasRemoteFocus && m_state == KvmState::PooledRemoteFocus)
                {
                    // 关键补齐：PooledLocalFocus -> PooledRemoteFocus 被 0x34 切入远端焦点时必须发射 notifyCrossing，杜绝静默失鼠
                    fx.notifyCrossing = CrossingNotification{
                        CrossingNotificationKind::Activated,
                        ToggleRejectReason::None,
                        msg.reason,
                        std::nullopt, std::nullopt, std::nullopt
                    };
                }
                return fx;
            }

            if (msg.action == kControlActionCrossingModeReject)
            {
                if (msg.reason == "peer_disabled")
                {
                    m_peerSoftKvmEnabled = false;
                }
                else if (msg.reason == "emergency_reclaim_paused")
                {
                    m_emergencyReclaimPausedAutoPool = true;
                }
                bool const wasActive = IsCrossingToggleActive();
                bool const wasRemoteFocus = (m_state == KvmState::PooledRemoteFocus);
                m_ledger.poolMode = PoolMode::Locked;
                m_ledger.activeFocusHostId.clear();
                m_ledger.initiatorHostId.clear();
                m_ledger.sessionId = 0;
                m_activeSessionId = 0;
                m_crossingToggleActive = false;
                m_remoteCrossingActive = false;
                m_crossingArmedOnRemote = false;
                ResetPendingOutboundCross();
                if (!m_calibrationFreeCross)
                {
                    m_state = KvmState::Locked;
                    m_recentLocalFocusGuardUntilMs = 0;
                    m_autoPoolKeepFocusUsedInCurrentLockedEpoch = false;
                    ResetBounceGuard();
                    ResetLocalDragSeamHysteresis();
                    ResetLastCursor();
                    SetVisual(fx, MakeHiddenVisual());
                }
                if (wasRemoteFocus)
                {
                    fx.setLocalCursorLocked = false;
                    fx.hideAndParkLocalCursor = false;
                }
                if (wasActive)
                {
                    fx.crossingActiveChanged = false;
                }
                ToggleRejectReason reject = ToggleRejectReason::NoActivePeerDisplay;
                if (msg.reason == "peer_disabled")
                {
                    reject = ToggleRejectReason::PeerDisabled;
                }
                else if (msg.reason == "peer_disconnected")
                {
                    reject = ToggleRejectReason::PeerDisconnected;
                }
                else if (msg.reason == "no_overlapping_seam")
                {
                    reject = ToggleRejectReason::NoOverlappingSeam;
                }
                else if (msg.reason == "emergency_reclaim_paused")
                {
                    reject = ToggleRejectReason::None;
                }
                fx.toggleRejectReason = reject;
                if (reject != ToggleRejectReason::None)
                {
                    fx.notifyCrossing = CrossingNotification{
                        CrossingNotificationKind::Rejected,
                        reject,
                        msg.reason,
                        std::nullopt, std::nullopt, std::nullopt
                    };
                }
                return fx;
            }

            if (msg.action == "emergency_reclaim")
            {
                if (!ShouldAcceptEmergencyReclaim(msg))
                {
                    return fx;
                }
                bool const isUserEmergency = !IsInternalEmergencyReclaimReason(msg.reason);
                bool const wasLocalFocus = (m_state == KvmState::PooledLocalFocus || m_state == KvmState::ControlledByPeer);
                bool const wasCrossing = (m_state != KvmState::Locked)
                    || IsCrossingToggleActive()
                    || m_remoteCrossingActive;
                bool const wasCursorLocked = (m_ledger.poolMode == PoolMode::PooledCursorLocked);
                bool const wasAnyActive = IsCrossingToggleActive() || m_remoteCrossingActive;
                bool const wasRemoteFocus = (m_state == KvmState::PooledRemoteFocus);
                if (wasRemoteFocus)
                {
                    fx.setLocalCursorLocked = false;
                    fx.hideAndParkLocalCursor = false;
                }
                if (m_state != KvmState::Locked || isUserEmergency)
                {
                    fx.runLocalKeyUpSweep = true;
                }
                if (isUserEmergency)
                {
                    m_emergencyReclaimPausedAutoPool = true;
                    std::string effInitiatorHost;
                    if (msg.initiatorHostId.has_value() && !msg.initiatorHostId->empty())
                    {
                        effInitiatorHost = *msg.initiatorHostId;
                    }
                    else if (msg.writerHostId.has_value() && !msg.writerHostId->empty())
                    {
                        effInitiatorHost = *msg.writerHostId;
                    }
                    else
                    {
                        effInitiatorHost = PeerHostId();
                    }
                    std::optional<std::string> effInitiatorOs;
                    if (msg.initiatorOs.has_value() && !msg.initiatorOs->empty())
                    {
                        effInitiatorOs = PeerProtocol::NormalizeOsTag(*msg.initiatorOs);
                    }
                    else if (m_peerTopology.has_value() && !m_peerTopology->os.empty())
                    {
                        effInitiatorOs = PeerProtocol::NormalizeOsTag(m_peerTopology->os);
                    }
                    else if (!m_knownPeerOs.empty())
                    {
                        effInitiatorOs = PeerProtocol::NormalizeOsTag(m_knownPeerOs);
                    }
                    auto mergedItems = MergeCancelledItems(
                        msg.cancelledItems,
                        wasCrossing,
                        wasCursorLocked,
                        localHeldInputs,
                        localActiveDrag);
                    fx.notifyCrossing = CrossingNotification{
                        CrossingNotificationKind::DeactivatedReclaimedToController,
                        ToggleRejectReason::None,
                        "emergency_reclaim",
                        effInitiatorHost.empty() ? std::nullopt : std::optional<std::string>(std::move(effInitiatorHost)),
                        std::move(effInitiatorOs),
                        std::move(mergedItems)
                    };
                }
                int64_t const nextEpoch = NextPoolEpochMs(effectiveEpochNowMs);
                m_ledger.poolEpochMs = nextEpoch;
                m_ledger.poolMode = PoolMode::Locked;
                m_ledger.activeFocusHostId.clear();
                m_ledger.initiatorHostId.clear();
                m_ledger.sessionId = 0;
                m_state = KvmState::Locked;
                m_autoPoolKeepFocusUsedInCurrentLockedEpoch = false;
                if (wasLocalFocus && IsInternalEmergencyReclaimReason(msg.reason))
                {
                    ArmRecentLocalFocusGuardFromNow(static_cast<int64_t>(nowMs));
                }
                else
                {
                    m_recentLocalFocusGuardUntilMs = 0;
                }
                m_activeSessionId = 0;
                m_crossingToggleActive = false;
                m_remoteCrossingActive = false;
                m_crossingArmedOnRemote = false;
                m_lastRemoteActivityMs = 0;
                m_lastRemoteRealInputMs = 0;
                ResetPendingOutboundCross();
                ClearLastEntryAnchor();
                ResetBounceGuard();
                ResetLocalDragSeamHysteresis();
                ResetLastCursor();
                if (wasAnyActive)
                {
                    fx.crossingActiveChanged = false;
                }
                SetVisual(fx, MakeHiddenVisual());
                return fx;
            }

            if (msg.action == "switch_focus_handoff" && m_config.enabled && m_config.followFocusOnInputSwitch)
            {
                if ((m_state == KvmState::Locked || m_state == KvmState::PooledLocalFocus)
                    && m_peerConnected && m_geometry.valid)
                {
                    auto const& target = m_geometry.peerDisplay;
                    m_activeSessionId = NextSessionId();
                    m_ledger.poolMode = PoolMode::PooledOpen;
                    m_ledger.activeFocusHostId = PeerHostId();
                    m_ledger.sessionId = m_activeSessionId;
                    m_state = KvmState::PooledRemoteFocus;
                    m_crossingToggleActive = true;
                    m_remoteCrossingActive = true;
                    m_crossingArmedOnRemote = true;
                    ResetPendingOutboundCross();
                    m_pendingSwitchHandoff.Reset();
                    ResetBounceGuard();
                    ResetLocalDragSeamHysteresis();
                    ResetLastCursor();
                    KvmCrossEnterMessage enter{};
                    enter.sessionId = m_activeSessionId;
                    enter.fromHostId = m_localHostId;
                    enter.targetDisplayKey = !msg.targetDisplayKey.empty() ? msg.targetDisplayKey : target.displayKey;
                    enter.entryX = target.boundsX + target.boundsW * 0.5;
                    enter.entryY = target.boundsY + target.boundsH * 0.5;
                    enter.swapCmdCtrl = EffectiveOutboundSwapCmdCtrl();
                    enter.tsMs = static_cast<int64_t>(nowMs);
                    fx.runLocalKeyUpSweep = true;
                    fx.sendCrossEnter = std::move(enter);
                    fx.setLocalCursorLocked = true;
                    fx.hideAndParkLocalCursor = true;
                    fx.parkSourceDisplay = m_geometry.localDisplay;
                    fx.parkExitEdge = m_geometry.localExitEdge;
                    fx.parkIsInternalLocalSeam = m_geometry.isInternalLocalSeam;
                    SetVisual(fx, MakeHiddenVisual());
                }
            }
            return fx;
        }

        // 兼容过渡接口（v2 中 1200ms 抢占已正式由 150ms MotionLease 仲裁器替代，保留仅兼容旧单测/调用点）
        StateMachineEffects OnLocalPhysicalActivityWhileControlled(uint64_t nowMs, bool hasPressedRemoteInputs)
        {
            RecordLocalPhysicalInput(static_cast<int64_t>(nowMs));
            if (m_state == KvmState::ControlledByPeer
                && !hasPressedRemoteInputs
                && nowMs >= m_lastRemoteRealInputMs
                && (nowMs - m_lastRemoteRealInputMs) >= kControlledIdlePreemptThresholdMs)
            {
                RecordOutboundSessionEnd(nowMs);
                return OnEmergencyReclaim(static_cast<int64_t>(nowMs));
            }
            return StateMachineEffects{};
        }

        // 任意一端触发 3× Esc (800ms) 紧急退出合体态并释放全部按键与鼠标键（§1.4 & §6.2.2）
        StateMachineEffects OnEmergencyReclaim(
            int64_t nowMs = 0,
            std::string reason = "emergency_reclaim",
            bool hasHeldInputs = false,
            bool hasActiveDrag = false,
            std::optional<int64_t> guardNowMs = std::nullopt)
        {
            StateMachineEffects fx{};
            uint32_t const oldSession = m_activeSessionId;
            bool const isUserEmergency = !IsInternalEmergencyReclaimReason(reason);
            bool const wasLocalFocus = (m_state == KvmState::PooledLocalFocus || m_state == KvmState::ControlledByPeer);
            bool const wasCrossing = (m_state != KvmState::Locked) || IsCrossingToggleActive() || m_remoteCrossingActive;
            bool const wasCursorLocked = (m_ledger.poolMode == PoolMode::PooledCursorLocked);
            bool const wasAnyActive = IsCrossingToggleActive() || m_remoteCrossingActive;
            bool const wasRemoteFocus = (m_state == KvmState::PooledRemoteFocus);
            int64_t const nextEpoch = NextPoolEpochMs(nowMs);
            std::string const effReason = reason.empty() ? std::string("emergency_reclaim") : std::move(reason);

            if (wasRemoteFocus)
            {
                fx.setLocalCursorLocked = false;
                fx.hideAndParkLocalCursor = false;
            }
            if (isUserEmergency)
            {
                m_emergencyReclaimPausedAutoPool = true;
                auto cancelled = BuildCanonicalCancelledItems(wasCrossing, wasCursorLocked, hasHeldInputs, hasActiveDrag);
                fx.runLocalKeyUpSweep = true;
                if (m_state != KvmState::Locked || wasAnyActive || hasHeldInputs || hasActiveDrag)
                {
                    fx.sendKeyUpSweep = KvmKeyUpSweepMessage{ oldSession, effReason };
                }
                fx.sendControlSync = MakeEmergencyReclaimMessage(
                    oldSession,
                    effReason,
                    nextEpoch,
                    PeerProtocol::kKvmSymmetricProtocolVersion,
                    m_localHostId,
                    m_localHostId,
                    LocalOs(),
                    cancelled);
                if (m_state != KvmState::Locked || wasAnyActive)
                {
                    fx.sendCrossingModeSync = MakeCrossingModeSyncMessage(
                        oldSession,
                        false,
                        false,
                        nextEpoch,
                        effReason,
                        PeerProtocol::kKvmSymmetricProtocolVersion,
                        m_localHostId,
                        std::string{},
                        std::string{});
                }
                fx.notifyCrossing = CrossingNotification{
                    CrossingNotificationKind::DeactivatedReclaimedToController,
                    ToggleRejectReason::None,
                    effReason,
                    m_localHostId.empty() ? std::nullopt : std::optional<std::string>(m_localHostId),
                    LocalOs(),
                    std::move(cancelled)
                };
            }
            else if (m_state != KvmState::Locked || wasAnyActive)
            {
                fx.runLocalKeyUpSweep = true;
                fx.sendKeyUpSweep = KvmKeyUpSweepMessage{ oldSession, effReason };
                fx.sendControlSync = MakeEmergencyReclaimMessage(
                    oldSession,
                    effReason,
                    nextEpoch,
                    PeerProtocol::kKvmSymmetricProtocolVersion,
                    m_localHostId,
                    m_localHostId,
                    LocalOs(),
                    std::nullopt);
                fx.sendCrossingModeSync = MakeCrossingModeSyncMessage(
                    oldSession,
                    false,
                    false,
                    nextEpoch,
                    effReason,
                    PeerProtocol::kKvmSymmetricProtocolVersion,
                    m_localHostId,
                    std::string{},
                    std::string{});
            }

            m_ledger.poolEpochMs = nextEpoch;
            m_ledger.poolWriterHostId = m_localHostId;
            m_ledger.poolWriterOs = LocalOs();
            m_ledger.poolMode = PoolMode::Locked;
            m_ledger.activeFocusHostId.clear();
            m_ledger.initiatorHostId.clear();
            m_ledger.sessionId = 0;

            m_state = KvmState::Locked;
            m_autoPoolKeepFocusUsedInCurrentLockedEpoch = false;
            if (wasLocalFocus && IsInternalEmergencyReclaimReason(effReason))
            {
                ArmRecentLocalFocusGuardFromNow(guardNowMs.value_or(nowMs));
            }
            else
            {
                m_recentLocalFocusGuardUntilMs = 0;
            }
            m_activeSessionId = 0;
            m_crossingToggleActive = false;
            m_remoteCrossingActive = false;
            m_crossingArmedOnRemote = false;
            m_hasAuthoritativeCrossingSync = true;
            m_lastCrossingSyncEpochMs = nextEpoch;
            m_lastRemoteActivityMs = 0;
            m_lastRemoteRealInputMs = 0;
            ResetPendingOutboundCross();
            ClearLastEntryAnchor();
            m_pendingSwitchHandoff.Reset();
            ResetBounceGuard();
            ResetLocalDragSeamHysteresis();
            ResetLastCursor();
            if (wasAnyActive)
            {
                fx.crossingActiveChanged = false;
            }
            SetVisual(fx, MakeHiddenVisual());
            return fx;
        }

        // UAC / Winlogon 安全桌面不可达时的自动弹回逃生（支持 PooledLocalFocus 与兼容 ControlledByPeer）
        StateMachineEffects OnControlledDesktopInaccessible(
            uint64_t nowWallMs,
            uint64_t nowMonoMs,
            std::string_view reason = "secure_desktop_uac")
        {
            (void)nowWallMs;
            StateMachineEffects fx{};
            if (m_state != KvmState::ControlledByPeer && m_state != KvmState::PooledLocalFocus)
            {
                return fx;
            }
            uint32_t const oldSession = m_activeSessionId;
            bool const wasAnyActive = IsCrossingToggleActive() || m_remoteCrossingActive;
            std::string const effectiveReason = reason.empty()
                ? std::string("secure_desktop_uac")
                : std::string(reason);

            ResolvedCrossingGeometry const* seam = nullptr;
            double anchorX = 0.0;
            double anchorY = 0.0;
            bool hasAnchor = false;
            if (m_hasLastEntryAnchor)
            {
                anchorX = m_lastEntryX;
                anchorY = m_lastEntryY;
                hasAnchor = true;
                seam = FindSeamForLanding(m_lastEntryTargetDisplayKey, anchorX, anchorY);
            }
            if (seam == nullptr && m_hasLastCursor)
            {
                anchorX = m_lastCursorX;
                anchorY = m_lastCursorY;
                hasAnchor = true;
                seam = FindGeometryForCursorScreen(anchorX, anchorY);
            }
            if (seam != nullptr && (!seam->valid || seam->peerDisplay.boundsW <= 0.0 || seam->peerDisplay.boundsH <= 0.0))
            {
                seam = nullptr;
            }

            if (seam != nullptr && hasAnchor)
            {
                double crossX = anchorX;
                double crossY = anchorY;
                auto const& ld = seam->localDisplay;
                double const seamStart = seam->LocalSeamStart();
                double const seamEnd = seam->LocalSeamEnd();
                switch (seam->localExitEdge)
                {
                case PeerLayout::AdjacencyEdge::Left:
                    crossX = ld.boundsX;
                    crossY = std::clamp(anchorY, seamStart, seamEnd);
                    break;
                case PeerLayout::AdjacencyEdge::Right:
                    crossX = ld.boundsX + (std::max)(1.0, ld.boundsW) - 1.0;
                    crossY = std::clamp(anchorY, seamStart, seamEnd);
                    break;
                case PeerLayout::AdjacencyEdge::Top:
                    crossX = std::clamp(anchorX, seamStart, seamEnd);
                    crossY = ld.boundsY;
                    break;
                case PeerLayout::AdjacencyEdge::Bottom:
                    crossX = std::clamp(anchorX, seamStart, seamEnd);
                    crossY = ld.boundsY + (std::max)(1.0, ld.boundsH) - 1.0;
                    break;
                }
                auto [returnX, returnY] = MapLocalCrossingToPeerEntry(*seam, crossX, crossY, m_calibrationFreeCross);
                KvmCrossLeaveMessage leave{};
                leave.sessionId = oldSession;
                leave.returnDisplayKey = seam->peerDisplay.displayKey;
                leave.returnX = returnX;
                leave.returnY = returnY;
                leave.reason = effectiveReason;
                fx.sendCrossLeave = std::move(leave);
            }
            else
            {
                fx.sendControlSync = MakeEmergencyReclaimMessage(oldSession);
            }

            uint64_t const effectiveEndMs = (nowMonoMs > 0) ? nowMonoMs : m_lastRemoteActivityMs;
            RecordOutboundSessionEnd(effectiveEndMs);
            m_ledger.poolMode = PoolMode::Locked;
            m_ledger.activeFocusHostId.clear();
            m_ledger.initiatorHostId.clear();
            m_ledger.sessionId = 0;
            m_state = KvmState::Locked;
            m_recentLocalFocusGuardUntilMs = 0;
            m_autoPoolKeepFocusUsedInCurrentLockedEpoch = false;
            m_activeSessionId = 0;
            m_crossingToggleActive = false;
            m_remoteCrossingActive = false;
            m_crossingArmedOnRemote = false;
            m_lastRemoteActivityMs = 0;
            m_lastRemoteRealInputMs = 0;
            ResetPendingOutboundCross();
            ClearLastEntryAnchor();
            ResetBounceGuard();
            ResetLocalDragSeamHysteresis();
            ResetLastCursor();
            fx.runLocalKeyUpSweep = true;
            if (wasAnyActive)
            {
                fx.crossingActiveChanged = false;
            }
            SetVisual(fx, MakeHiddenVisual());
            return fx;
        }

        // 断线、锁屏、休眠、关闭开关时的无条件安全清理与重连复位（<=50ms 恢复本机光标可见）
        StateMachineEffects OnAbortOrDisconnect(std::string const& reason)
        {
            StateMachineEffects fx{};
            uint32_t const oldSession = m_activeSessionId;
            bool const wasAnyActive = IsCrossingToggleActive() || m_remoteCrossingActive;
            if (m_state == KvmState::PooledRemoteFocus)
            {
                fx.setLocalCursorLocked = false;
                fx.hideAndParkLocalCursor = false;
                fx.runLocalKeyUpSweep = true;
                fx.sendKeyUpSweep = KvmKeyUpSweepMessage{ oldSession, reason };
            }
            else if (m_state == KvmState::PooledLocalFocus || m_state == KvmState::ControlledByPeer)
            {
                fx.runLocalKeyUpSweep = true;
            }
            m_ledger = {};
            m_state = KvmState::Locked;
            m_recentLocalFocusGuardUntilMs = 0;
            m_autoPoolKeepFocusUsedInCurrentLockedEpoch = false;
            m_activeSessionId = 0;
            m_crossingToggleActive = false;
            m_remoteCrossingActive = false;
            m_crossingArmedOnRemote = false;
            if (reason == "disconnect" || reason == "input_service_disconnected")
            {
                m_emergencyReclaimPausedAutoPool = false;
            }
            m_hasAuthoritativeCrossingSync = false;
            m_lastCrossingSyncEpochMs = 0;
            m_lastRemoteActivityMs = 0;
            m_lastRemoteRealInputMs = 0;
            ResetPendingOutboundCross();
            ClearLastEntryAnchor();
            m_pendingSwitchHandoff.Reset();
            ResetBounceGuard();
            ResetLocalDragSeamHysteresis();
            ResetLastCursor();
            if (wasAnyActive)
            {
                fx.crossingActiveChanged = false;
            }
            SetVisual(fx, MakeHiddenVisual());
            return fx;
        }

        // 1500ms 看门狗检查（超时本地释放粘键并回发 emergency_reclaim 令双端退回独立态）
        StateMachineEffects TickWatchdog(uint64_t nowMs, int64_t epochNowMs = 0)
        {
            StateMachineEffects fx{};
            if ((m_state == KvmState::PooledLocalFocus || m_state == KvmState::ControlledByPeer)
                && m_lastRemoteActivityMs > 0
                && nowMs >= m_lastRemoteActivityMs
                && (nowMs - m_lastRemoteActivityMs) > kWatchdogTimeoutMs)
            {
                uint32_t const expiredSession = m_activeSessionId;
                bool const wasAnyActive = IsCrossingToggleActive() || m_remoteCrossingActive;
                int64_t const effectiveEpochNowMs = (epochNowMs > 0) ? epochNowMs : static_cast<int64_t>(nowMs);
                int64_t const epochMs = NextPoolEpochMs(effectiveEpochNowMs);
                RecordOutboundSessionEnd(nowMs);
                m_ledger.poolEpochMs = epochMs;
                m_lastCrossingSyncEpochMs = epochMs;
                m_ledger.poolMode = PoolMode::Locked;
                m_ledger.activeFocusHostId.clear();
                m_ledger.initiatorHostId.clear();
                m_ledger.sessionId = 0;
                m_state = KvmState::Locked;
                m_autoPoolKeepFocusUsedInCurrentLockedEpoch = false;
                ArmRecentLocalFocusGuardFromNow(static_cast<int64_t>(nowMs));
                m_activeSessionId = 0;
                m_crossingToggleActive = false;
                m_remoteCrossingActive = false;
                m_crossingArmedOnRemote = false;
                m_lastRemoteActivityMs = 0;
                m_lastRemoteRealInputMs = 0;
                ResetPendingOutboundCross();
                ClearLastEntryAnchor();
                ResetBounceGuard();
                ResetLocalDragSeamHysteresis();
                ResetLastCursor();
                fx.runLocalKeyUpSweep = true;
                fx.sendControlSync = MakeEmergencyReclaimMessage(
                    expiredSession,
                    "watchdog_timeout",
                    epochMs,
                    PeerProtocol::kKvmSymmetricProtocolVersion,
                    m_localHostId);
                if (wasAnyActive)
                {
                    fx.crossingActiveChanged = false;
                }
                SetVisual(fx, MakeHiddenVisual());
            }
            return fx;
        }

        // 拓扑更新后的在途会话门禁对账（去角色化）
        StateMachineEffects ReconcileActiveTopology(uint64_t nowMs, int64_t wallClockMs = 0)
        {
            StateMachineEffects fx{};
            PeerProtocol::PeerHostTopology const* peerPtr = m_peerTopology ? &(*m_peerTopology) : nullptr;
            int64_t const effectiveEpochNowMs = (wallClockMs > 0) ? wallClockMs : static_cast<int64_t>(nowMs);

            if ((m_state == KvmState::ControlledByPeer || m_state == KvmState::PooledLocalFocus)
                && CountActiveDisplays(m_localTopology) == 0)
            {
                uint32_t const oldSession = m_activeSessionId;
                bool const wasAnyActive = IsCrossingToggleActive() || m_remoteCrossingActive;
                int64_t const nextEpoch = NextPoolEpochMs(effectiveEpochNowMs);
                RecordOutboundSessionEnd(nowMs);
                m_ledger.poolEpochMs = nextEpoch;
                m_ledger.poolMode = PoolMode::Locked;
                m_ledger.activeFocusHostId.clear();
                m_ledger.initiatorHostId.clear();
                m_ledger.sessionId = 0;
                m_state = KvmState::Locked;
                m_recentLocalFocusGuardUntilMs = 0;
                m_autoPoolKeepFocusUsedInCurrentLockedEpoch = false;
                m_activeSessionId = 0;
                m_crossingToggleActive = false;
                m_remoteCrossingActive = false;
                m_crossingArmedOnRemote = false;
                m_lastRemoteActivityMs = 0;
                m_lastRemoteRealInputMs = 0;
                ResetPendingOutboundCross();
                ClearLastEntryAnchor();
                ResetBounceGuard();
                ResetLocalDragSeamHysteresis();
                ResetLastCursor();

                fx.runLocalKeyUpSweep = true;
                fx.sendControlSync = MakeEmergencyReclaimMessage(
                    oldSession,
                    "local_no_active_display",
                    nextEpoch,
                    PeerProtocol::kKvmSymmetricProtocolVersion,
                    m_localHostId,
                    m_localHostId,
                    LocalOs());
                if (wasAnyActive)
                {
                    fx.crossingActiveChanged = false;
                }
                SetVisual(fx, MakeHiddenVisual());
                return fx;
            }

            bool const localHasActiveDisplay = (m_localTopology.activeDisplayCount > 0
                && CountActiveDisplays(m_localTopology) > 0);
            bool const peerDisplayMissing = !HasIndependentActivePeerDisplay(m_localTopology, peerPtr);
            bool const seamMissingForNonHeadless = (m_ledger.poolMode != PoolMode::PooledCursorLocked)
                && localHasActiveDisplay
                && (m_geometries.empty() || !m_geometry.valid);

            if (m_state == KvmState::PooledRemoteFocus
                && m_peerConnected
                && (peerDisplayMissing || seamMissingForNonHeadless))
            {
                uint32_t const oldSession = m_activeSessionId;
                bool const wasAnyActive = IsCrossingToggleActive() || m_remoteCrossingActive;
                int64_t const nextEpoch = NextPoolEpochMs(effectiveEpochNowMs);
                std::string const reason = peerDisplayMissing ? "peer_no_active_display" : "no_overlapping_seam";
                RecordOutboundSessionEnd(nowMs);
                m_ledger.poolEpochMs = nextEpoch;
                m_ledger.poolMode = PoolMode::Locked;
                m_ledger.activeFocusHostId.clear();
                m_ledger.initiatorHostId.clear();
                m_ledger.sessionId = 0;
                m_state = KvmState::Locked;
                m_recentLocalFocusGuardUntilMs = 0;
                m_autoPoolKeepFocusUsedInCurrentLockedEpoch = false;
                m_activeSessionId = 0;
                m_crossingToggleActive = false;
                m_remoteCrossingActive = false;
                m_crossingArmedOnRemote = false;
                ResetPendingOutboundCross();
                ResetBounceGuard();
                ResetLocalDragSeamHysteresis();
                ResetLastCursor();

                fx.setLocalCursorLocked = false;
                fx.hideAndParkLocalCursor = false;
                fx.runLocalKeyUpSweep = true;
                fx.sendKeyUpSweep = KvmKeyUpSweepMessage{ oldSession, reason };
                fx.sendControlSync = MakeEmergencyReclaimMessage(oldSession);
                fx.sendCrossingModeSync = MakeCrossingModeSyncMessage(
                    oldSession,
                    false,
                    false,
                    nextEpoch,
                    reason,
                    PeerProtocol::kKvmSymmetricProtocolVersion,
                    m_localHostId,
                    std::string{},
                    std::string{});
                if (wasAnyActive)
                {
                    fx.crossingActiveChanged = false;
                }
                SetVisual(fx, MakeHiddenVisual());
                return fx;
            }

            if (m_state == KvmState::PooledLocalFocus
                && m_ledger.poolMode != PoolMode::PooledCursorLocked
                && (!m_peerConnected
                    || peerDisplayMissing
                    || m_geometries.empty()))
            {
                std::string const reason = !m_peerConnected
                    ? "peer_disconnected"
                    : (!HasIndependentActivePeerDisplay(m_localTopology, peerPtr)
                        ? "no_active_peer_display"
                        : "no_overlapping_seam");
                bool const wasAnyActive = IsCrossingToggleActive();
                int64_t const nextEpoch = NextPoolEpochMs(effectiveEpochNowMs);
                m_ledger.poolEpochMs = nextEpoch;
                m_ledger.poolMode = PoolMode::Locked;
                m_ledger.activeFocusHostId.clear();
                m_ledger.initiatorHostId.clear();
                m_ledger.sessionId = 0;
                m_state = KvmState::Locked;
                m_recentLocalFocusGuardUntilMs = 0;
                m_autoPoolKeepFocusUsedInCurrentLockedEpoch = false;
                m_activeSessionId = 0;
                m_crossingToggleActive = false;
                m_remoteCrossingActive = false;
                m_crossingArmedOnRemote = false;
                ResetPendingOutboundCross();
                ResetBounceGuard();
                ResetLocalDragSeamHysteresis();
                ResetLastCursor();
                SetVisual(fx, MakeHiddenVisual());
                if (wasAnyActive)
                {
                    fx.runLocalKeyUpSweep = true;
                    fx.crossingActiveChanged = false;
                    fx.sendControlSync = MakeCrossingModeSyncMessage(
                        0,
                        false,
                        false,
                        nextEpoch,
                        reason,
                        PeerProtocol::kKvmSymmetricProtocolVersion,
                        m_localHostId,
                        std::string{},
                        std::string{});
                }
                return fx;
            }

            if (m_pendingSwitchHandoff.active)
            {
                bool const expired = (nowMs > m_pendingSwitchHandoff.expiresAtMs);
                bool const invalidState = !m_config.enabled
                    || !m_peerConnected
                    || (m_state != KvmState::Locked && m_state != KvmState::PooledLocalFocus);
                bool const localRecoveredWithoutFollow = m_pendingSwitchHandoff.forceHandoff
                    && !m_config.followFocusOnInputSwitch
                    && CountActiveDisplays(m_localTopology) > 0;
                if (expired || invalidState || localRecoveredWithoutFollow)
                {
                    m_pendingSwitchHandoff.Reset();
                }
                else if (HasIndependentActivePeerDisplay(m_localTopology, peerPtr))
                {
                    std::string pendingKey = std::move(m_pendingSwitchHandoff.targetDisplayKey);
                    bool const pendingForce = m_pendingSwitchHandoff.forceHandoff;
                    m_pendingSwitchHandoff.Reset();
                    int64_t const effectiveWallMs = (wallClockMs > 0)
                        ? wallClockMs
                        : static_cast<int64_t>(nowMs);
                    return OnLocalSwitchedDisplayToPeer(effectiveWallMs, pendingKey, pendingForce, nowMs);
                }
            }

            return fx;
        }

        // 切源跟随移交（去角色化：双端均可对称触发）
        StateMachineEffects OnLocalSwitchedDisplayToPeer(
            int64_t wallClockMs,
            std::string_view targetDisplayKey = {},
            bool forceHandoff = false,
            uint64_t nowMs = 0)
        {
            StateMachineEffects fx{};
            if (!m_config.enabled) return fx;
            if (!m_config.followFocusOnInputSwitch && !forceHandoff) return fx;
            if ((m_state != KvmState::Locked && m_state != KvmState::PooledLocalFocus) || !m_peerConnected) return fx;

            uint64_t const effectiveNowMs = (nowMs > 0)
                ? nowMs
                : (wallClockMs > 0 ? static_cast<uint64_t>(wallClockMs) : 0ULL);

            PeerProtocol::PeerHostTopology const* peerPtr = m_peerTopology ? &(*m_peerTopology) : nullptr;
            if (!HasIndependentActivePeerDisplay(m_localTopology, peerPtr))
            {
                m_pendingSwitchHandoff.active = true;
                m_pendingSwitchHandoff.targetDisplayKey = std::string(targetDisplayKey);
                m_pendingSwitchHandoff.forceHandoff = forceHandoff;
                m_pendingSwitchHandoff.expiresAtMs = effectiveNowMs + kPendingSwitchHandoffTimeoutMs;
                return fx;
            }

            auto isOwnedByLocal = [this](PeerProtocol::PeerDisplayDescriptor const& d) noexcept -> bool {
                for (auto const& ld : m_localTopology.displays)
                {
                    if (ld.isActive && IsSamePhysicalDisplay(ld, d))
                    {
                        return true;
                    }
                }
                return false;
            };

            PeerProtocol::PeerDisplayDescriptor const* target = nullptr;
            if (!targetDisplayKey.empty())
            {
                for (auto const& d : peerPtr->displays)
                {
                    if (d.isActive && d.displayKey == targetDisplayKey && !isOwnedByLocal(d))
                    {
                        target = &d;
                        break;
                    }
                }
            }
            if (!target)
            {
                for (auto const& d : peerPtr->displays)
                {
                    if (d.isActive && !isOwnedByLocal(d))
                    {
                        target = &d;
                        break;
                    }
                }
            }
            if (!target)
            {
                target = FindDisplayByKey(*peerPtr, targetDisplayKey, /*requireActive=*/true);
            }
            if (!target) return fx;

            m_pendingSwitchHandoff.Reset();
            m_activeSessionId = NextSessionId();
            m_ledger.poolMode = PoolMode::PooledOpen;
            m_ledger.activeFocusHostId = PeerHostId();
            m_ledger.sessionId = m_activeSessionId;
            m_state = KvmState::PooledRemoteFocus;
            m_crossingToggleActive = true;
            m_remoteCrossingActive = true;
            m_crossingArmedOnRemote = true;
            ResetPendingOutboundCross();
            ResetBounceGuard();
            ResetLocalDragSeamHysteresis();
            ResetLastCursor();

            KvmCrossEnterMessage enter{};
            enter.sessionId = m_activeSessionId;
            enter.fromHostId = m_localHostId;
            enter.targetDisplayKey = target->displayKey;
            enter.entryX = target->boundsX + target->boundsW * 0.5;
            enter.entryY = target->boundsY + target->boundsH * 0.5;
            enter.swapCmdCtrl = EffectiveOutboundSwapCmdCtrl();
            enter.tsMs = wallClockMs;
            fx.runLocalKeyUpSweep = true;
            fx.sendCrossEnter = std::move(enter);
            fx.setLocalCursorLocked = true;
            fx.hideAndParkLocalCursor = true;
            SetVisual(fx, MakeHiddenVisual());
            return fx;
        }

    private:
        StateMachineEffects EnterPooledLocalFocusFromLocked(
            int64_t nowMs,
            std::string const& reason,
            int64_t epochNowMs = 0)
        {
            StateMachineEffects fx{};
            int64_t const effectiveEpochNowMs = (epochNowMs > 0) ? epochNowMs : nowMs;
            std::optional<int64_t> senderIdleMs;
            if (reason == "auto_pool")
            {
                senderIdleMs = CurrentLocalInputIdleMs(nowMs);
            }
            int64_t const nextEpoch = NextPoolEpochMs(effectiveEpochNowMs);
            m_activeSessionId = NextSessionId();
            m_ledger.poolEpochMs = nextEpoch;
            m_ledger.poolWriterHostId = m_localHostId;
            m_ledger.poolWriterOs = LocalOs();
            m_ledger.poolMode = PoolMode::PooledOpen;
            m_ledger.initiatorHostId = m_localHostId;
            m_ledger.activeFocusHostId = m_localHostId;
            m_ledger.sessionId = m_activeSessionId;

            m_state = KvmState::PooledLocalFocus;
            m_recentLocalFocusGuardUntilMs = 0;
            m_emergencyReclaimPausedAutoPool = false;
            m_crossingToggleActive = true;
            m_remoteCrossingActive = true;
            m_crossingArmedOnRemote = true;
            m_hasAuthoritativeCrossingSync = true;
            m_lastCrossingSyncEpochMs = nextEpoch;
            m_lastRemoteActivityMs = 0;
            m_lastRemoteRealInputMs = 0;
            ResetPendingOutboundCross();
            ResetLocalDragSeamHysteresis();
            ResetLastCursor();

            fx.sendControlSync = MakeCrossingModeSyncMessage(
                m_activeSessionId,
                true,
                false,
                nextEpoch,
                reason,
                PeerProtocol::kKvmSymmetricProtocolVersion,
                m_localHostId,
                m_localHostId,
                m_localHostId,
                std::nullopt,
                std::nullopt,
                senderIdleMs);
            fx.crossingActiveChanged = true;
            fx.notifyCrossing = CrossingNotification{
                CrossingNotificationKind::Activated,
                ToggleRejectReason::None,
                reason,
                std::nullopt, std::nullopt, std::nullopt
            };
            SetVisual(fx, MakeArmedSeamVisual(m_geometry));
            return fx;
        }

        void ArmRecentLocalFocusGuardFromNow(int64_t nowMs) noexcept
        {
            if (nowMs > 0)
            {
                ArmRecentLocalFocusGuard(nowMs + kAutoPoolLocalFocusGuardMs);
            }
        }

        std::string LocalOs() const
        {
            if (!m_localOsOverride.empty()) return m_localOsOverride;
            if (!m_localTopology.os.empty()) return PeerProtocol::NormalizeOsTag(m_localTopology.os);
            return "windows";
        }

        std::string PeerHostId() const
        {
            if (m_peerTopology.has_value() && !m_peerTopology->hostId.empty())
            {
                return m_peerTopology->hostId;
            }
            return m_knownPeerHostId;
        }

        std::string PeerOs() const
        {
            if (m_peerTopology.has_value() && !m_peerTopology->os.empty())
            {
                return PeerProtocol::NormalizeOsTag(m_peerTopology->os);
            }
            if (!m_knownPeerOs.empty()) return m_knownPeerOs;
            return (LocalOs() == "macos") ? "windows" : "macos";
        }

        int64_t NextPoolEpochMs(int64_t candidateMs) const noexcept
        {
            if (m_ledger.poolEpochMs <= 0)
            {
                return candidateMs > 0 ? candidateMs : 1LL;
            }
            return (candidateMs > m_ledger.poolEpochMs) ? candidateMs : (m_ledger.poolEpochMs + 1LL);
        }

        ToggleRejectReason ValidateTogglePreconditions() const noexcept
        {
            if (!m_peerConnected)
            {
                return ToggleRejectReason::PeerDisconnected;
            }
            if (!m_peerSoftKvmEnabled)
            {
                return ToggleRejectReason::PeerDisabled;
            }
            if (!HasIndependentActivePeerDisplay(m_localTopology, m_peerTopology ? &(*m_peerTopology) : nullptr))
            {
                return ToggleRejectReason::NoActivePeerDisplay;
            }
            if (m_geometries.empty() || !m_geometry.valid)
            {
                return ToggleRejectReason::NoOverlappingSeam;
            }
            return ToggleRejectReason::None;
        }

        void ResetBounceGuard() noexcept
        {
            m_bounceGuard.Reset();
            m_bounceGuardPreEscapePt.reset();
        }

        void ArmBounceGuard(std::string key, PeerLayout::AdjacencyEdge edge, uint64_t nowMs)
        {
            m_bounceGuardPreEscapePt.reset();
            std::optional<double> edgeCoord;
            if (auto const* d = FindExactActiveDisplayByKey(m_localTopology, key))
            {
                edgeCoord = EntryBounceGuard::EdgeCoordinate(*d, edge);
            }
            m_bounceGuard.Arm(std::move(key), edge, nowMs, edgeCoord);
        }

        std::optional<std::pair<double, double>> EvaluateBlockedBoundaryClamp(
            std::optional<std::pair<double, double>> const& prevPt,
            double cursorX,
            double cursorY) const noexcept
        {
            if (!prevPt.has_value() || m_blockedLocalBoundaries.empty())
            {
                return std::nullopt;
            }
            double const px = prevPt->first;
            double const py = prevPt->second;

            for (auto const& b : m_blockedLocalBoundaries)
            {
                double const minX = b.sourceDisplay.boundsX;
                double const maxX = minX + (std::max)(1.0, b.sourceDisplay.boundsW);
                double const minY = b.sourceDisplay.boundsY;
                double const maxY = minY + (std::max)(1.0, b.sourceDisplay.boundsH);
                if (!(px >= minX && px < maxX && py >= minY && py < maxY))
                {
                    continue;
                }
                double const safeMaxX = (std::max)(minX, maxX - 1.0);
                double const safeMaxY = (std::max)(minY, maxY - 1.0);

                switch (b.sourceEdge)
                {
                case PeerLayout::AdjacencyEdge::Right:
                    if (cursorX >= maxX
                        && cursorY >= b.osOverlapStartLogical - 2.0
                        && cursorY <= b.osOverlapEndLogical + 2.0)
                    {
                        return std::make_pair(safeMaxX, std::clamp(cursorY, minY, safeMaxY));
                    }
                    break;
                case PeerLayout::AdjacencyEdge::Left:
                    if (cursorX < minX
                        && cursorY >= b.osOverlapStartLogical - 2.0
                        && cursorY <= b.osOverlapEndLogical + 2.0)
                    {
                        return std::make_pair(minX, std::clamp(cursorY, minY, safeMaxY));
                    }
                    break;
                case PeerLayout::AdjacencyEdge::Bottom:
                    if (cursorY >= maxY
                        && cursorX >= b.osOverlapStartLogical - 2.0
                        && cursorX <= b.osOverlapEndLogical + 2.0)
                    {
                        return std::make_pair(std::clamp(cursorX, minX, safeMaxX), safeMaxY);
                    }
                    break;
                case PeerLayout::AdjacencyEdge::Top:
                    if (cursorY < minY
                        && cursorX >= b.osOverlapStartLogical - 2.0
                        && cursorX <= b.osOverlapEndLogical + 2.0)
                    {
                        return std::make_pair(std::clamp(cursorX, minX, safeMaxX), minY);
                    }
                    break;
                }
            }
            return std::nullopt;
        }

        static bool IsPointInDisplayRect(
            PeerProtocol::PeerDisplayDescriptor const& d,
            double x,
            double y) noexcept
        {
            double const w = (std::max)(1.0, d.boundsW);
            double const h = (std::max)(1.0, d.boundsH);
            return x >= d.boundsX && x < (d.boundsX + w)
                && y >= d.boundsY && y < (d.boundsY + h);
        }

        static bool IsCursorPastExitBoundary(
            PeerProtocol::PeerDisplayDescriptor const& d,
            PeerLayout::AdjacencyEdge edge,
            double x,
            double y) noexcept
        {
            double const w = (std::max)(1.0, d.boundsW);
            double const h = (std::max)(1.0, d.boundsH);
            switch (edge)
            {
            case PeerLayout::AdjacencyEdge::Right:  return x >= d.boundsX + w;
            case PeerLayout::AdjacencyEdge::Left:   return x < d.boundsX;
            case PeerLayout::AdjacencyEdge::Bottom: return y >= d.boundsY + h;
            case PeerLayout::AdjacencyEdge::Top:    return y < d.boundsY;
            }
            return false;
        }

        std::optional<SeamCrossHit> TryRecoverBounceGuardEscapeCrossing(
            ResolvedCrossingGeometry const& geom,
            std::optional<std::pair<double, double>> const& prevPt,
            double cursorX,
            double cursorY,
            int32_t pushDx,
            int32_t pushDy,
            uint64_t nowMs,
            bool isLocalDragging,
            bool& keepDragHysteresis)
        {
            if (!geom.isInternalLocalSeam
                || !m_bounceGuard.active
                || geom.localDisplay.displayKey != m_bounceGuard.displayKey
                || geom.localExitEdge != m_bounceGuard.enteredEdge
                || !m_bounceGuardPreEscapePt.has_value())
            {
                return std::nullopt;
            }
            if (!IsCursorPastExitBoundary(geom.localDisplay, geom.localExitEdge, cursorX, cursorY))
            {
                return std::nullopt;
            }
            auto [posDeltaOut, pushDeltaOut] = ComputeOutwardDeltasForEdge(
                geom.localExitEdge, prevPt, cursorX, cursorY, pushDx, pushDy);
            if (!((pushDeltaOut > 0.0) || (pushDeltaOut == 0.0 && posDeltaOut > 0.0)))
            {
                return std::nullopt;
            }
            return EvaluateCrossingWithDragHysteresis(
                geom, m_bounceGuardPreEscapePt, cursorX, cursorY, pushDx, pushDy, nowMs, isLocalDragging, keepDragHysteresis);
        }

        void ObserveBounceGuard(
            std::optional<std::pair<double, double>> const& prevPt,
            double cursorX,
            double cursorY,
            int32_t pushDx,
            int32_t pushDy,
            uint64_t nowMs) noexcept
        {
            if (!m_bounceGuard.active) return;
            PeerProtocol::PeerDisplayDescriptor const* disp = nullptr;
            for (auto const& g : m_geometries)
            {
                if (g.localDisplay.displayKey == m_bounceGuard.displayKey)
                {
                    disp = &g.localDisplay;
                    break;
                }
            }
            if (!disp)
            {
                disp = FindExactActiveDisplayByKey(m_localTopology, m_bounceGuard.displayKey);
            }
            if (!disp) return;
            uint64_t const minDwellMs = m_calibrationFreeCross ? kCalibrationReCrossMinDwellMs : kReCrossMinDwellMs;
            m_bounceGuard.Observe(*disp, prevPt, cursorX, cursorY, pushDx, pushDy, nowMs, minDwellMs);
            if (m_bounceGuard.spatialCleared)
            {
                m_bounceGuardPreEscapePt.reset();
                return;
            }
            for (auto const& g : m_geometries)
            {
                if (g.isInternalLocalSeam
                    && g.localDisplay.displayKey == m_bounceGuard.displayKey
                    && g.localExitEdge == m_bounceGuard.enteredEdge)
                {
                    if (prevPt.has_value()
                        && IsPointInDisplayRect(g.localDisplay, prevPt->first, prevPt->second)
                        && !m_bounceGuardPreEscapePt.has_value())
                    {
                        m_bounceGuardPreEscapePt = *prevPt;
                    }
                    if (IsPointInDisplayRect(g.localDisplay, cursorX, cursorY))
                    {
                        m_bounceGuardPreEscapePt = std::make_pair(cursorX, cursorY);
                    }
                    break;
                }
            }
        }

        ResolvedCrossingGeometry const* FindSeamForLanding(
            std::string_view displayKey,
            double x,
            double y) const noexcept
        {
            if (m_geometries.empty()) return nullptr;

            auto evalCandidates = [&](bool requireKeyMatch) noexcept -> ResolvedCrossingGeometry const* {
                ResolvedCrossingGeometry const* best = nullptr;
                double bestScore = 1e18;
                for (auto const& g : m_geometries)
                {
                    if (requireKeyMatch && g.localDisplay.displayKey != displayKey)
                    {
                        continue;
                    }
                    double const dPerp = InwardDistanceFromEdge(g.localDisplay, g.localExitEdge, x, y);
                    double const dist = std::fabs(dPerp);
                    double const parallel = (g.localExitEdge == PeerLayout::AdjacencyEdge::Left
                        || g.localExitEdge == PeerLayout::AdjacencyEdge::Right) ? y : x;
                    bool const inSeam = (parallel >= g.LocalSeamStart() - 4.0 && parallel <= g.LocalSeamEnd() + 4.0);
                    // 优先平行坐标落在重叠边缝内且法向距离最近的边
                    double const score = dist + (inSeam ? 0.0 : 10000.0);
                    if (score < bestScore)
                    {
                        bestScore = score;
                        best = &g;
                    }
                }
                return best;
            };

            if (!displayKey.empty())
            {
                if (auto const* exact = evalCandidates(true))
                {
                    return exact;
                }
            }
            return evalCandidates(false);
        }

        std::optional<SeamCrossHit> EvaluateCalibrationEdgeDamping(
            ResolvedCrossingGeometry const& geom,
            std::optional<std::pair<double, double>> const& prevPt,
            double cursorX,
            double cursorY,
            int32_t pushDx,
            int32_t pushDy,
            uint64_t nowMs,
            bool& keepCalibrationDamping)
        {
            if (!geom.valid) return std::nullopt;

            auto const& d = geom.localDisplay;
            double const scale = EffectiveCalibrationDpiScale(d);
            double const thresholdPx = kCalibrationPushThresholdDip * scale;
            double const retreatResetPx = kCalibrationPushRetreatResetDip * scale;
            double const dPerp = InwardDistanceFromEdge(d, geom.localExitEdge, cursorX, cursorY);

            double const w = (std::max)(1.0, d.boundsW);
            double const h = (std::max)(1.0, d.boundsH);
            double const leftEdge = d.boundsX;
            double const rightBoundary = d.boundsX + w;
            double const rightEdge = rightBoundary - 1.0;
            double const topEdge = d.boundsY;
            double const bottomBoundary = d.boundsY + h;
            double const bottomEdge = bottomBoundary - 1.0;

            double const seamStart = (std::min)(geom.LocalSeamStart(), geom.LocalSeamEnd());
            double const seamEnd = (std::max)(geom.LocalSeamStart(), geom.LocalSeamEnd());
            constexpr double kSeamTol = 2.0; // 校准期无边角死区，带 ±2.0 端点容差

            bool const isVertical = (geom.localExitEdge == PeerLayout::AdjacencyEdge::Left
                || geom.localExitEdge == PeerLayout::AdjacencyEdge::Right);
            double const parallelCoord = isVertical ? cursorY : cursorX;
            bool const inSeam = (parallelCoord >= seamStart - kSeamTol) && (parallelCoord <= seamEnd + kSeamTol);

            std::optional<std::pair<double, double>> effectivePrev = prevPt;
            if (!effectivePrev.has_value() && (pushDx != 0 || pushDy != 0))
            {
                effectivePrev = std::make_pair(
                    cursorX - static_cast<double>(pushDx),
                    cursorY - static_cast<double>(pushDy));
            }
            bool prevOnSide = true;
            if (effectivePrev.has_value())
            {
                switch (geom.localExitEdge)
                {
                case PeerLayout::AdjacencyEdge::Right:  prevOnSide = (effectivePrev->first < rightBoundary); break;
                case PeerLayout::AdjacencyEdge::Left:   prevOnSide = (effectivePrev->first >= leftEdge); break;
                case PeerLayout::AdjacencyEdge::Bottom: prevOnSide = (effectivePrev->second < bottomBoundary); break;
                case PeerLayout::AdjacencyEdge::Top:    prevOnSide = (effectivePrev->second >= topEdge); break;
                }
            }

            auto [posDeltaOut, pushDeltaOut] = ComputeOutwardDeltasForEdge(
                geom.localExitEdge, prevPt, cursorX, cursorY, pushDx, pushDy);
            double const stepOut = (std::max)((std::max)(0.0, pushDeltaOut), (std::max)(0.0, posDeltaOut));

            auto pruneAndSumSamples = [&](uint64_t tMs) noexcept -> double {
                auto& samples = m_calibrationEdgeDamping.pushSamples;
                samples.erase(
                    std::remove_if(samples.begin(), samples.end(), [tMs](CalibrationEdgeDampingState::PushSample const& s) noexcept {
                        return (tMs < s.timestampMs) || ((tMs - s.timestampMs) > kCalibrationPushWindowMs);
                    }),
                    samples.end());
                double sum = 0.0;
                for (auto const& s : samples)
                {
                    sum += s.outwardDelta;
                }
                return sum;
            };

            bool const isSameTrackedSeam = m_calibrationEdgeDamping.active
                && m_calibrationEdgeDamping.displayKey == d.displayKey
                && m_calibrationEdgeDamping.edge == geom.localExitEdge;

            // 1. 夹心内接缝持续跟踪态：退回 > 4*scale 或窗口过期立即清零；250ms 窗内 overshoot 或累计 >= thresholdPx 才放行
            if (isSameTrackedSeam && m_calibrationEdgeDamping.isInnerSeam)
            {
                if (dPerp > retreatResetPx)
                {
                    m_calibrationEdgeDamping.Reset();
                    return std::nullopt;
                }
                double accum = pruneAndSumSamples(nowMs);
                bool const withinStartWindow = (nowMs >= m_calibrationEdgeDamping.innerStartedAtMs)
                    && ((nowMs - m_calibrationEdgeDamping.innerStartedAtMs) <= kCalibrationPushWindowMs);
                if (m_calibrationEdgeDamping.pushSamples.empty() && !withinStartWindow)
                {
                    m_calibrationEdgeDamping.Reset();
                    return std::nullopt;
                }
                auto fullHit = CheckSeamCrossing(
                    geom, m_calibrationEdgeDamping.innerEntryPrev, cursorX, cursorY, pushDx, pushDy, false, true);
                if (fullHit.has_value() && fullHit->isInnerSeamTraversal)
                {
                    if (stepOut > 0.0)
                    {
                        m_calibrationEdgeDamping.pushSamples.push_back({ nowMs, stepOut });
                        accum += stepOut;
                    }
                    double const overshoot = fullHit->innerOvershoot;
                    if ((withinStartWindow && overshoot >= thresholdPx) || accum >= thresholdPx)
                    {
                        return fullHit;
                    }
                    keepCalibrationDamping = true;
                    return std::nullopt;
                }
                if (inSeam && (!m_calibrationEdgeDamping.pushSamples.empty() || withinStartWindow))
                {
                    keepCalibrationDamping = true;
                }
                return std::nullopt;
            }

            // 2. 夹心内接缝首次越界检测（轻微越界 < thresholdPx 吸收挂起，单帧猛推 >= thresholdPx 直接放行）
            if (geom.isInternalLocalSeam)
            {
                auto rawHit = CheckSeamCrossing(geom, prevPt, cursorX, cursorY, pushDx, pushDy, false, true);
                if (rawHit.has_value() && rawHit->isInnerSeamTraversal)
                {
                    std::pair<double, double> const anchor = prevPt.has_value()
                        ? *prevPt
                        : std::make_pair(cursorX - static_cast<double>(pushDx), cursorY - static_cast<double>(pushDy));
                    double const overshoot = rawHit->innerOvershoot;
                    double priorAccum = 0.0;
                    if (isSameTrackedSeam && !m_calibrationEdgeDamping.isInnerSeam)
                    {
                        priorAccum = pruneAndSumSamples(nowMs);
                    }
                    else
                    {
                        m_calibrationEdgeDamping.Reset();
                    }
                    m_calibrationEdgeDamping.active = true;
                    m_calibrationEdgeDamping.isInnerSeam = true;
                    m_calibrationEdgeDamping.displayKey = d.displayKey;
                    m_calibrationEdgeDamping.edge = geom.localExitEdge;
                    m_calibrationEdgeDamping.innerEntryPrev = anchor;
                    m_calibrationEdgeDamping.innerStartedAtMs = nowMs;
                    if (overshoot > 0.0)
                    {
                        m_calibrationEdgeDamping.pushSamples.push_back({ nowMs, overshoot });
                    }
                    double const totalAccum = priorAccum + overshoot;
                    if (overshoot >= thresholdPx || totalAccum >= thresholdPx)
                    {
                        return rawHit;
                    }
                    keepCalibrationDamping = true;
                    return std::nullopt;
                }
            }

            // 3. 外物理边跟踪态退回与过期维护
            if (isSameTrackedSeam && !m_calibrationEdgeDamping.isInnerSeam)
            {
                if (dPerp > retreatResetPx)
                {
                    m_calibrationEdgeDamping.Reset();
                    return std::nullopt;
                }
                (void)pruneAndSumSamples(nowMs);
                if (m_calibrationEdgeDamping.pushSamples.empty())
                {
                    m_calibrationEdgeDamping.Reset();
                }
            }

            // 4. 外物理边判定：|dPerp| <= 1.0px、平行坐标在重叠缝内、prevOnSide；250ms 窗内累计 stepOut >= thresholdPx 才放行
            bool const atOuterEdge = (dPerp <= kCalibrationEdgeHitThresholdPx) && (dPerp >= -kCalibrationEdgeHitThresholdPx);
            if (atOuterEdge && inSeam && prevOnSide)
            {
                if (stepOut > 0.0)
                {
                    if (!(isSameTrackedSeam && !m_calibrationEdgeDamping.isInnerSeam))
                    {
                        m_calibrationEdgeDamping.Reset();
                        m_calibrationEdgeDamping.active = true;
                        m_calibrationEdgeDamping.isInnerSeam = false;
                        m_calibrationEdgeDamping.displayKey = d.displayKey;
                        m_calibrationEdgeDamping.edge = geom.localExitEdge;
                    }
                    double accum = pruneAndSumSamples(nowMs);
                    m_calibrationEdgeDamping.pushSamples.push_back({ nowMs, stepOut });
                    accum += stepOut;
                    if (accum >= thresholdPx)
                    {
                        double crossX = cursorX;
                        double crossY = cursorY;
                        switch (geom.localExitEdge)
                        {
                        case PeerLayout::AdjacencyEdge::Right:
                            crossX = rightEdge;
                            crossY = std::clamp(cursorY, seamStart, seamEnd);
                            break;
                        case PeerLayout::AdjacencyEdge::Left:
                            crossX = leftEdge;
                            crossY = std::clamp(cursorY, seamStart, seamEnd);
                            break;
                        case PeerLayout::AdjacencyEdge::Bottom:
                            crossX = std::clamp(cursorX, seamStart, seamEnd);
                            crossY = bottomEdge;
                            break;
                        case PeerLayout::AdjacencyEdge::Top:
                            crossX = std::clamp(cursorX, seamStart, seamEnd);
                            crossY = topEdge;
                            break;
                        }
                        return SeamCrossHit{ crossX, crossY, false, 0.0 };
                    }
                    keepCalibrationDamping = true;
                    return std::nullopt;
                }
                if (isSameTrackedSeam && !m_calibrationEdgeDamping.isInnerSeam && !m_calibrationEdgeDamping.pushSamples.empty())
                {
                    keepCalibrationDamping = true;
                }
                return std::nullopt;
            }

            // 5. 光标在缝内且轻微抖动在 (1.0, retreatResetPx] 内时保留未过期样本（超 4*scale 才清零）
            if (isSameTrackedSeam
                && !m_calibrationEdgeDamping.isInnerSeam
                && inSeam
                && dPerp <= retreatResetPx
                && !m_calibrationEdgeDamping.pushSamples.empty())
            {
                keepCalibrationDamping = true;
            }
            return std::nullopt;
        }

        std::optional<SeamCrossHit> EvaluateCrossingWithDragHysteresis(
            ResolvedCrossingGeometry const& geom,
            std::optional<std::pair<double, double>> const& prevPt,
            double cursorX,
            double cursorY,
            int32_t pushDx,
            int32_t pushDy,
            uint64_t nowMs,
            bool isLocalDragging,
            bool& keepDragHysteresis)
        {
            if (!isLocalDragging)
            {
                return CheckSeamCrossing(geom, prevPt, cursorX, cursorY, pushDx, pushDy, false, m_calibrationFreeCross);
            }

            // 1. 若正在跟踪同一夹心内接缝的多帧慢速越界，先用原始入缝锚点复测是否已累计越界 >= 6.0px（150ms 内）
            if (m_dragSeamHysteresis.active
                && m_dragSeamHysteresis.isInnerSeam
                && m_dragSeamHysteresis.displayKey == geom.localDisplay.displayKey
                && m_dragSeamHysteresis.edge == geom.localExitEdge)
            {
                bool const withinWindow = (nowMs >= m_dragSeamHysteresis.startedAtMs)
                    && ((nowMs - m_dragSeamHysteresis.startedAtMs) <= kDragSeamHysteresisWindowMs);
                if (withinWindow)
                {
                    auto fullHit = CheckSeamCrossing(
                        geom, m_dragSeamHysteresis.innerEntryPrev, cursorX, cursorY, pushDx, pushDy, true, m_calibrationFreeCross);
                    if (fullHit.has_value() && fullHit->isInnerSeamTraversal)
                    {
                        return fullHit;
                    }
                    auto rawInner = CheckSeamCrossing(
                        geom, m_dragSeamHysteresis.innerEntryPrev, cursorX, cursorY, pushDx, pushDy, false, m_calibrationFreeCross);
                    if (rawInner.has_value() && rawInner->isInnerSeamTraversal)
                    {
                        keepDragHysteresis = true;
                        return std::nullopt;
                    }
                }
            }

            // 2. 常规拖拽态 CheckSeamCrossing（紧贴物理边 <= 1.0px 或单帧夹心内接缝越界 >= 6.0px）
            auto hit = CheckSeamCrossing(geom, prevPt, cursorX, cursorY, pushDx, pushDy, true, m_calibrationFreeCross);
            if (hit.has_value())
            {
                if (hit->isInnerSeamTraversal)
                {
                    return hit;
                }
                // 物理外边紧贴 <= 1.0px：要求 150ms 内外推累计 >= 14.0px
                auto [posDeltaOut, pushDeltaOut] = ComputeOutwardDeltasForEdge(
                    geom.localExitEdge, prevPt, cursorX, cursorY, pushDx, pushDy);
                double const stepOut = (std::max)((std::max)(0.0, pushDeltaOut), (std::max)(0.0, posDeltaOut));
                bool const sameWallWithinWindow = m_dragSeamHysteresis.active
                    && !m_dragSeamHysteresis.isInnerSeam
                    && m_dragSeamHysteresis.displayKey == geom.localDisplay.displayKey
                    && m_dragSeamHysteresis.edge == geom.localExitEdge
                    && nowMs >= m_dragSeamHysteresis.startedAtMs
                    && (nowMs - m_dragSeamHysteresis.startedAtMs) <= kDragSeamHysteresisWindowMs;

                if (sameWallWithinWindow)
                {
                    m_dragSeamHysteresis.outwardAccum += stepOut;
                }
                else
                {
                    m_dragSeamHysteresis.active = true;
                    m_dragSeamHysteresis.isInnerSeam = false;
                    m_dragSeamHysteresis.displayKey = geom.localDisplay.displayKey;
                    m_dragSeamHysteresis.edge = geom.localExitEdge;
                    m_dragSeamHysteresis.startedAtMs = nowMs;
                    m_dragSeamHysteresis.outwardAccum = stepOut;
                }

                if (m_dragSeamHysteresis.outwardAccum >= kDragSeamOutwardThresholdLogical)
                {
                    return hit;
                }
                keepDragHysteresis = true;
                return std::nullopt;
            }

            // 3. 若刚进入夹心内接缝但单帧越界 < 6.0px，挂起内接缝阻尼窗口等待后续帧
            if (geom.isInternalLocalSeam)
            {
                auto rawHit = CheckSeamCrossing(geom, prevPt, cursorX, cursorY, pushDx, pushDy, false, m_calibrationFreeCross);
                if (rawHit.has_value() && rawHit->isInnerSeamTraversal)
                {
                    std::pair<double, double> anchor = prevPt.has_value()
                        ? *prevPt
                        : std::make_pair(cursorX - static_cast<double>(pushDx), cursorY - static_cast<double>(pushDy));
                    m_dragSeamHysteresis.active = true;
                    m_dragSeamHysteresis.isInnerSeam = true;
                    m_dragSeamHysteresis.displayKey = geom.localDisplay.displayKey;
                    m_dragSeamHysteresis.edge = geom.localExitEdge;
                    m_dragSeamHysteresis.startedAtMs = nowMs;
                    m_dragSeamHysteresis.outwardAccum = rawHit->innerOvershoot;
                    m_dragSeamHysteresis.innerEntryPrev = anchor;
                    keepDragHysteresis = true;
                    return std::nullopt;
                }
            }

            // 4. 若光标仍紧贴物理边 <= 1.0px 且仅沿边平行滑动（未向内撤退、窗口未超时），保持已有外推累计
            if (m_dragSeamHysteresis.active
                && !m_dragSeamHysteresis.isInnerSeam
                && m_dragSeamHysteresis.displayKey == geom.localDisplay.displayKey
                && m_dragSeamHysteresis.edge == geom.localExitEdge
                && nowMs >= m_dragSeamHysteresis.startedAtMs
                && (nowMs - m_dragSeamHysteresis.startedAtMs) <= kDragSeamHysteresisWindowMs)
            {
                double const dPerp = InwardDistanceFromEdge(geom.localDisplay, geom.localExitEdge, cursorX, cursorY);
                auto [posDeltaOut, pushDeltaOut] = ComputeOutwardDeltasForEdge(
                    geom.localExitEdge, prevPt, cursorX, cursorY, pushDx, pushDy);
                if (dPerp <= kDragSeamEdgeToleranceLogical && pushDeltaOut >= 0.0 && posDeltaOut >= 0.0)
                {
                    keepDragHysteresis = true;
                }
            }
            return std::nullopt;
        }

        void RecordOutboundSessionEnd(uint64_t nowMs) noexcept
        {
            m_lastOutboundSessionEndMs = nowMs;
            m_hasOutboundSessionEnd = true;
        }

        bool CanEmitOrphanReclaim(uint64_t nowMs) const noexcept
        {
            if (!m_hasOutboundSessionEnd) return true;
            if (nowMs < m_lastOutboundSessionEndMs) return true;
            return (nowMs - m_lastOutboundSessionEndMs) >= kOrphanReclaimGraceMs;
        }

        void ResetLastCursor() noexcept
        {
            m_hasLastCursor = false;
            m_lastCursorX = 0.0;
            m_lastCursorY = 0.0;
            m_calibrationEdgeDamping.Reset();
        }
        uint32_t NextSessionId() noexcept
        {
            ++m_sessionCounter;
            if (m_sessionCounter == 0) ++m_sessionCounter;
            return m_sessionCounter;
        }

        static PortalVisualState MakeHiddenVisual() noexcept
        {
            return PortalVisualState{};
        }

        PortalVisualState MakeArmedSeamVisual(ResolvedCrossingGeometry const& geom) const
        {
            PortalVisualState vis{};
            vis.mode = PortalVisualMode::ArmedJade;
            vis.seamEdge = geom.localExitEdge;
            vis.displayBoundsX = geom.localDisplay.boundsX;
            vis.displayBoundsY = geom.localDisplay.boundsY;
            vis.displayBoundsW = geom.localDisplay.boundsW;
            vis.displayBoundsH = geom.localDisplay.boundsH;
            vis.seamStartLogical = geom.LocalSeamStart();
            vis.seamEndLogical = geom.LocalSeamEnd();

            auto appendGeom = [&](ResolvedCrossingGeometry const& g) {
                if (!g.valid) return;
                double const startL = g.LocalSeamStart();
                double const endL = g.LocalSeamEnd();
                if (endL - startL < 1.0) return;
                PortalEdgeSeam entry{};
                entry.edge = g.localExitEdge;
                entry.displayBoundsX = static_cast<int32_t>(std::lround(g.localDisplay.boundsX));
                entry.displayBoundsY = static_cast<int32_t>(std::lround(g.localDisplay.boundsY));
                entry.displayBoundsW = static_cast<int32_t>(std::lround(g.localDisplay.boundsW));
                entry.displayBoundsH = static_cast<int32_t>(std::lround(g.localDisplay.boundsH));
                entry.seamStartLogical = startL;
                entry.seamEndLogical = endL;
                vis.seams.push_back(entry);
            };

            if (!m_geometries.empty())
            {
                vis.seams.reserve(m_geometries.size());
                for (auto const& g : m_geometries)
                {
                    appendGeom(g);
                }
            }
            else
            {
                appendGeom(geom);
            }

            std::sort(vis.seams.begin(), vis.seams.end(), [](PortalEdgeSeam const& a, PortalEdgeSeam const& b) noexcept {
                if (a.displayBoundsX != b.displayBoundsX) return a.displayBoundsX < b.displayBoundsX;
                if (a.displayBoundsY != b.displayBoundsY) return a.displayBoundsY < b.displayBoundsY;
                if (a.displayBoundsW != b.displayBoundsW) return a.displayBoundsW < b.displayBoundsW;
                if (a.displayBoundsH != b.displayBoundsH) return a.displayBoundsH < b.displayBoundsH;
                if (static_cast<int>(a.edge) != static_cast<int>(b.edge))
                {
                    return static_cast<int>(a.edge) < static_cast<int>(b.edge);
                }
                if (std::fabs(a.seamStartLogical - b.seamStartLogical) > 1e-6)
                {
                    return a.seamStartLogical < b.seamStartLogical;
                }
                return a.seamEndLogical < b.seamEndLogical;
            });

            std::vector<PortalEdgeSeam> deduped;
            deduped.reserve(vis.seams.size());
            for (auto const& s : vis.seams)
            {
                if (!deduped.empty())
                {
                    auto const& prev = deduped.back();
                    if (prev.displayBoundsX == s.displayBoundsX
                        && prev.displayBoundsY == s.displayBoundsY
                        && prev.displayBoundsW == s.displayBoundsW
                        && prev.displayBoundsH == s.displayBoundsH
                        && prev.edge == s.edge
                        && std::fabs(prev.seamStartLogical - s.seamStartLogical) < 0.5
                        && std::fabs(prev.seamEndLogical - s.seamEndLogical) < 0.5)
                    {
                        continue;
                    }
                }
                deduped.push_back(s);
            }
            vis.seams = std::move(deduped);
            vis.showEdgeSeam = geom.valid || !vis.seams.empty();
            return vis;
        }

        void SetVisual(StateMachineEffects& fx, PortalVisualState const& next)
        {
            if (next != m_lastVisual)
            {
                m_lastVisual = next;
                fx.updatePortalVisual = next;
            }
        }

        ResolvedCrossingGeometry const* FindGeometryForCursorScreen(double cursorX, double cursorY) const noexcept
        {
            if (m_geometries.empty()) return nullptr;
            for (auto const& g : m_geometries)
            {
                auto const& d = g.localDisplay;
                if (cursorX >= d.boundsX - 2.0 && cursorX <= d.boundsX + d.boundsW + 2.0
                    && cursorY >= d.boundsY - 2.0 && cursorY <= d.boundsY + d.boundsH + 2.0)
                {
                    return &g;
                }
            }
            return &m_geometries.front();
        }

        SoftKvmConfig m_config{};
        std::string m_localHostId;
        std::string m_localOsOverride;
        std::string m_knownPeerHostId;
        std::string m_knownPeerOs;
        bool m_peerConnected{ false };
        PeerProtocol::PeerHostTopology m_localTopology{};
        std::optional<PeerProtocol::PeerHostTopology> m_peerTopology;
        PeerProtocol::SharedPeerLayout m_sharedLayout{};
        ResolvedCrossingGeometry m_geometry{};
        std::vector<ResolvedCrossingGeometry> m_geometries;

        KvmState m_state{ KvmState::Locked };
        PooledLedger m_ledger{};
        uint32_t m_sessionCounter{ 0 };
        uint32_t m_activeSessionId{ 0 };
        bool m_crossingToggleActive{ false };
        bool m_remoteCrossingActive{ false };
        bool m_crossingArmedOnRemote{ false };
        bool m_calibrationFreeCross{ false };
        bool m_emergencyReclaimPausedAutoPool{ false };
        bool m_peerSoftKvmEnabled{ true };
        bool m_hasAuthoritativeCrossingSync{ false };
        int64_t m_lastCrossingSyncEpochMs{ 0 };
        bool m_remoteSwapCmdCtrl{ true };
        uint64_t m_lastRemoteActivityMs{ 0 };
        uint64_t m_lastRemoteRealInputMs{ 0 };
        uint64_t m_lastOutboundSessionEndMs{ 0 };
        bool m_hasOutboundSessionEnd{ false };
        int64_t m_lastLocalPhysicalInputMs{ 0 };
        int64_t m_recentLocalFocusGuardUntilMs{ 0 };
        bool m_autoPoolKeepFocusUsedInCurrentLockedEpoch{ false };
        bool m_sessionLocked{ false };
        bool m_secureInputOrDesktopActive{ false };
        std::optional<int64_t> m_pendingOutboundCrossUnifiedTsUs;
        std::optional<uint64_t> m_pendingOutboundCrossLocalMs;
        void ResetPendingOutboundCross() noexcept
        {
            m_pendingOutboundCrossUnifiedTsUs.reset();
            m_pendingOutboundCrossLocalMs.reset();
        }
        void AdvanceSessionWatermark(uint32_t sid) noexcept
        {
            if (sid != 0u)
            {
                m_sessionCounter = (std::max)(m_sessionCounter, sid);
            }
        }
        void ClearLastEntryAnchor() noexcept
        {
            m_hasLastEntryAnchor = false;
            m_lastEntryTargetDisplayKey.clear();
            m_lastEntryX = 0.0;
            m_lastEntryY = 0.0;
        }

        bool m_hasLastCursor{ false };
        double m_lastCursorX{ 0.0 };
        double m_lastCursorY{ 0.0 };
        bool m_hasLastEntryAnchor{ false };
        std::string m_lastEntryTargetDisplayKey;
        double m_lastEntryX{ 0.0 };
        double m_lastEntryY{ 0.0 };
        struct PendingSwitchFocusHandoff
        {
            bool active{ false };
            std::string targetDisplayKey;
            bool forceHandoff{ false };
            uint64_t expiresAtMs{ 0 };

            void Reset() noexcept
            {
                active = false;
                targetDisplayKey.clear();
                forceHandoff = false;
                expiresAtMs = 0;
            }
        };

        EntryBounceGuard m_bounceGuard{};
        std::optional<std::pair<double, double>> m_bounceGuardPreEscapePt;
        DragSeamHysteresisState m_dragSeamHysteresis{};
        CalibrationEdgeDampingState m_calibrationEdgeDamping{};
        PendingSwitchFocusHandoff m_pendingSwitchHandoff{};
        std::vector<BlockedLocalBoundary> m_blockedLocalBoundaries;
        PortalVisualState m_lastVisual{};
    };

    // =========================================================================
    // 8. 注入安全的 schtasks.exe HighestAvailable 计划任务参数构造器
    // =========================================================================

    inline constexpr std::string_view kElevatedTaskName = "MiDisplayElevated";

    inline bool IsSafeExecutablePathUtf8(std::string_view exePath) noexcept
    {
        if (exePath.empty() || exePath.size() > 260) return false;
        for (unsigned char ch : exePath)
        {
            if (ch < 0x20u || ch == 0x7Fu) return false; // 拒绝控制字符 / CR / LF / NUL
            if (ch == '"' || ch == '&' || ch == '|' || ch == '<' || ch == '>' || ch == '^' || ch == ';' || ch == '`')
            {
                return false;
            }
        }
        return true;
    }

    inline std::optional<std::string> BuildCreateElevatedTaskArgsUtf8(std::string_view exePath)
    {
        if (!IsSafeExecutablePathUtf8(exePath))
        {
            return std::nullopt;
        }
        // 使用 CreateProcessW 直接调用 schtasks.exe，不经由 cmd.exe；
        // /TR 内层用 \"...\" 包裹带空格路径，严格避免参数分裂或命令注入。
        std::string args = "/Create /TN \"";
        args += kElevatedTaskName;
        args += "\" /TR \"\\\"";
        args += exePath;
        args += "\\\"\" /SC ONLOGON /RL HIGHEST /F";
        return args;
    }

    inline std::string BuildDeleteElevatedTaskArgsUtf8()
    {
        std::string args = "/Delete /TN \"";
        args += kElevatedTaskName;
        args += "\" /F";
        return args;
    }

    inline std::string BuildQueryElevatedTaskArgsUtf8()
    {
        std::string args = "/Query /TN \"";
        args += kElevatedTaskName;
        args += "\"";
        return args;
    }

    inline std::string BuildRunElevatedTaskArgsUtf8()
    {
        std::string args = "/Run /TN \"";
        args += kElevatedTaskName;
        args += "\"";
        return args;
    }

    inline std::optional<std::string> BuildCreateElevatedTaskFromXmlArgsUtf8(std::string_view xmlPathUtf8)
    {
        if (!IsSafeExecutablePathUtf8(xmlPathUtf8))
        {
            return std::nullopt;
        }
        std::string args = "/Create /TN \"";
        args += kElevatedTaskName;
        args += "\" /XML \"";
        args += xmlPathUtf8;
        args += "\" /F";
        return args;
    }

    inline std::string EscapeXmlTextUtf8(std::string_view raw)
    {
        std::string out;
        out.reserve(raw.size() + 16);
        for (char ch : raw)
        {
            switch (ch)
            {
            case '&':  out += "&amp;";  break;
            case '<':  out += "&lt;";   break;
            case '>':  out += "&gt;";   break;
            case '"':  out += "&quot;"; break;
            case '\'': out += "&apos;"; break;
            default:   out.push_back(ch); break;
            }
        }
        return out;
    }

    // 生成电池友好、不限时、最高权限的 Windows Task Scheduler 1.2 XML（供 schtasks /Create /XML 使用）：
    // - 显式 DisallowStartIfOnBatteries=false / StopIfGoingOnBatteries=false / ExecutionTimeLimit=PT0S
    // - 严格对 exePathUtf8 执行 XML 实体转义 (& < > " ')，并拒绝空路径或控制字符
    inline std::optional<std::string> BuildElevatedTaskXmlUtf8(std::string_view exePathUtf8)
    {
        if (exePathUtf8.empty() || exePathUtf8.size() > 1024)
        {
            return std::nullopt;
        }
        for (unsigned char ch : exePathUtf8)
        {
            if (ch < 0x20u || ch == 0x7Fu)
            {
                return std::nullopt;
            }
        }
        std::string const escapedExe = EscapeXmlTextUtf8(exePathUtf8);
        std::string xml;
        xml.reserve(escapedExe.size() + 900);
        xml += "<?xml version=\"1.0\" encoding=\"UTF-16\"?>\r\n";
        xml += "<Task version=\"1.2\" xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\">\r\n";
        xml += "  <RegistrationInfo>\r\n";
        xml += "    <Description>MiDisplay Elevated Soft KVM Task</Description>\r\n";
        xml += "  </RegistrationInfo>\r\n";
        xml += "  <Triggers>\r\n";
        xml += "    <LogonTrigger>\r\n";
        xml += "      <Enabled>true</Enabled>\r\n";
        xml += "    </LogonTrigger>\r\n";
        xml += "  </Triggers>\r\n";
        xml += "  <Principals>\r\n";
        xml += "    <Principal id=\"Author\">\r\n";
        xml += "      <LogonType>InteractiveToken</LogonType>\r\n";
        xml += "      <RunLevel>HighestAvailable</RunLevel>\r\n";
        xml += "    </Principal>\r\n";
        xml += "  </Principals>\r\n";
        xml += "  <Settings>\r\n";
        xml += "    <MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>\r\n";
        xml += "    <DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>\r\n";
        xml += "    <StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>\r\n";
        xml += "    <AllowHardTerminate>true</AllowHardTerminate>\r\n";
        xml += "    <StartWhenAvailable>false</StartWhenAvailable>\r\n";
        xml += "    <RunOnlyIfNetworkAvailable>false</RunOnlyIfNetworkAvailable>\r\n";
        xml += "    <AllowStartOnDemand>true</AllowStartOnDemand>\r\n";
        xml += "    <Enabled>true</Enabled>\r\n";
        xml += "    <Hidden>false</Hidden>\r\n";
        xml += "    <RunOnlyIfIdle>false</RunOnlyIfIdle>\r\n";
        xml += "    <WakeToRun>false</WakeToRun>\r\n";
        xml += "    <ExecutionTimeLimit>PT0S</ExecutionTimeLimit>\r\n";
        xml += "    <Priority>7</Priority>\r\n";
        xml += "  </Settings>\r\n";
        xml += "  <Actions Context=\"Author\">\r\n";
        xml += "    <Exec>\r\n";
        xml += "      <Command>\"";
        xml += escapedExe;
        xml += "\"</Command>\r\n";
        xml += "    </Exec>\r\n";
        xml += "  </Actions>\r\n";
        xml += "</Task>\r\n";
        return xml;
    }
} // namespace SoftKvm
