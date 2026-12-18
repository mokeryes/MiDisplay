#pragma once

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
#include <cmath>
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
    inline constexpr uint64_t kControlledIdlePreemptThresholdMs = 1200;
    inline constexpr uint64_t kPendingSwitchHandoffTimeoutMs = 3000;
    inline constexpr uint64_t kSendInputStallThresholdUs = 300000ULL;  // 300ms（第三方低级钩子超时阻塞告警与恢复阈值）
    inline constexpr uint64_t kSlowHookFreshMoveWindowUs = 50000ULL;   // 50ms（慢钩子恢复时仅允许保留的尾部最新位移窗口）
    inline constexpr int32_t kSlowHookMaxRecoveryMovePx = 48;          // 恢复后单帧最大保留相对位移，防光标飞屏

    // 0x32 KvmInputBatch batchFlags 位定义
    inline constexpr uint16_t kBatchFlagKeepalive = 0x0001u;
    inline constexpr uint16_t kBatchFlagSwapCmdCtrl = 0x0002u;
    inline constexpr uint16_t kBatchFlagCrossingArmedOnRemote = 0x0004u;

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

        static KvmInputRecord MakeKeyEvent(uint16_t hidUsage, bool down, bool repeat = false) noexcept
        {
            uint8_t arg = static_cast<uint8_t>((down ? kKeyArgDownBit : 0u) | (repeat ? kKeyArgRepeatBit : 0u));
            return KvmInputRecord{ InputEventKind::KeyEvent, arg, hidUsage, 0, 0 };
        }
    };

    struct KvmInputBatch
    {
        uint32_t sessionId{ 0 };
        uint16_t batchFlags{ 0 };
        std::vector<KvmInputRecord> events;

        bool IsKeepalive() const noexcept { return (batchFlags & kBatchFlagKeepalive) != 0; }
        bool SwapCmdCtrl() const noexcept { return (batchFlags & kBatchFlagSwapCmdCtrl) != 0; }
        bool CrossingArmedOnRemote() const noexcept { return (batchFlags & kBatchFlagCrossingArmedOnRemote) != 0; }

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
        size_t totalBytes = kBatchHeaderBytes + batch.events.size() * kBatchRecordBytes;
        std::vector<uint8_t> out(totalBytes, 0);
        PeerProtocol::WriteBe32(out.data() + 0, batch.sessionId);
        PeerProtocol::WriteBe16(out.data() + 4, static_cast<uint16_t>(batch.events.size()));
        PeerProtocol::WriteBe16(out.data() + 6, batch.batchFlags);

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
        size_t expectedLen = kBatchHeaderBytes + static_cast<size_t>(eventCount) * kBatchRecordBytes;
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

        bool operator==(KvmCrossEnterMessage const&) const = default;
    };

    struct KvmCrossLeaveMessage
    {
        uint32_t sessionId{ 0 };
        std::string returnDisplayKey;
        double returnX{ 0.0 };
        double returnY{ 0.0 };
        std::string reason{ "edge_return" };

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

    struct KvmControlSyncMessage
    {
        uint32_t sessionId{ 0 };
        std::string action; // "emergency_reclaim" | "switch_focus_handoff" | "role_sync" | "crossing_mode_sync" | "crossing_mode_reject" | "polling_rate_sync"
        std::string targetDisplayKey;
        std::string controllerHostId; // 可选；role_sync 时携带当前主控端 hostId（空 = 对端离线时手动点了被控）
        int64_t roleUpdatedAtMs{ 0 }; // 可选；role_sync 时携带 LWW UTC 毫秒时间戳（0 = 从未手动选过）
        std::optional<bool> crossingActive;
        std::optional<bool> cursorLockedOnPeer;
        std::string reason;
        int64_t epochMs{ 0 };
        int pollingHz{ 0 }; // 可选；主控端权威鼠标回报率（250 / 500 / 1000；0 = 未携带）

        bool operator==(KvmControlSyncMessage const&) const = default;
    };

    inline KvmControlSyncMessage MakeEmergencyReclaimMessage(uint32_t sessionId)
    {
        KvmControlSyncMessage msg{};
        msg.sessionId = sessionId;
        msg.action = "emergency_reclaim";
        return msg;
    }

    inline KvmControlSyncMessage MakeCrossingModeSyncMessage(
        uint32_t sessionId,
        bool crossingActive,
        bool cursorLockedOnPeer,
        int64_t epochMs,
        std::string reason = {})
    {
        KvmControlSyncMessage msg{};
        msg.sessionId = sessionId;
        msg.action = std::string(kControlActionCrossingModeSync);
        msg.crossingActive = crossingActive;
        msg.cursorLockedOnPeer = cursorLockedOnPeer;
        msg.reason = std::move(reason);
        msg.epochMs = epochMs;
        return msg;
    }

    inline KvmControlSyncMessage MakeCrossingModeRejectMessage(
        uint32_t sessionId,
        std::string reason,
        int64_t epochMs)
    {
        KvmControlSyncMessage msg{};
        msg.sessionId = sessionId;
        msg.action = std::string(kControlActionCrossingModeReject);
        msg.crossingActive = false;
        msg.cursorLockedOnPeer = false;
        msg.reason = std::move(reason);
        msg.epochMs = epochMs;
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

        EmittedScroll Accumulate(int32_t wireDeltaX, int32_t wireDeltaY, uint64_t nowMs = 0) noexcept
        {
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

        bool operator==(PendingInjectOp const&) const = default;
    };

    class RemoteInjectQueue
    {
    public:
        void Enqueue(PendingInjectOp const& op)
        {
            if (op.kind == PendingInjectKind::MouseMoveRelative)
            {
                ++m_enqueuedMoveOps;
                ++m_pendingEnqueuedMoves;
            }
            if ((op.kind == PendingInjectKind::MouseMoveRelative || op.kind == PendingInjectKind::MouseWheel)
                && !m_ops.empty())
            {
                // MouseMoveRelative 与 MouseWheel 在未跨越 WarpAbsolute / MouseButton / KeyHid 栅栏时可交换合并：
                // 即使连续拨动物理滚轮时伴随 ±1px 鼠标传感器微抖动产生 Move->Wheel->Move->Wheel 交错序列，
                // 也能在单次 workerThread 排空中坍缩为至多 1 次 Move + 1 次 Wheel，彻底消除队列堆积卡顿。
                for (size_t idx = m_ops.size(); idx > 0; --idx)
                {
                    auto& prev = m_ops[idx - 1];
                    if (prev.sessionId != op.sessionId)
                    {
                        break;
                    }
                    if (prev.kind != PendingInjectKind::MouseMoveRelative
                        && prev.kind != PendingInjectKind::MouseWheel)
                    {
                        break; // 遇到按键/点击/Warp 顺序栅栏，停止向前合并
                    }
                    if (prev.kind == op.kind)
                    {
                        int64_t sumX = static_cast<int64_t>(prev.x) + static_cast<int64_t>(op.x);
                        int64_t sumY = static_cast<int64_t>(prev.y) + static_cast<int64_t>(op.y);
                        prev.x = static_cast<int32_t>(std::clamp<int64_t>(sumX, INT32_MIN, INT32_MAX));
                        prev.y = static_cast<int32_t>(std::clamp<int64_t>(sumY, INT32_MIN, INT32_MAX));
                        prev.checkReturnSeam = prev.checkReturnSeam || op.checkReturnSeam;
                        if (op.enqueueUs != 0 && (prev.enqueueUs == 0 || op.enqueueUs < prev.enqueueUs))
                        {
                            prev.enqueueUs = op.enqueueUs;
                        }
                        return;
                    }
                }
            }
            m_ops.push_back(op);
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

        // 退出或切换受控会话时调用：立即清除旧会话残留移动/按键包，仅保留无条件粘键释放（sessionId == 0）
        void PurgeStaleSessionOps(uint32_t activeControlledSessionId)
        {
            auto it = std::remove_if(m_ops.begin(), m_ops.end(), [activeControlledSessionId](PendingInjectOp const& op) {
                return op.sessionId != 0 && op.sessionId != activeControlledSessionId;
            });
            m_ops.erase(it, m_ops.end());
            if (m_ops.empty())
            {
                m_pendingEnqueuedMoves = 0;
            }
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
        out.isInternalLocalSeam = HasAdjacentLocalDisplay(localTopology, *localDisp, out.localExitEdge);
        out.offsetMm = adj.offsetMm;
        out.localDisplay = *localDisp;
        out.peerDisplay = *peerDisp;
        out.seam = seam;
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
            g.isInternalLocalSeam = HasAdjacentLocalDisplay(localTopology, *localDisp, s.localExitEdge);
            g.offsetMm = s.offsetMm;
            g.localDisplay = *localDisp;
            g.peerDisplay = *peerDisp;
            g.seam = overlapSeam;
            out.push_back(std::move(g));
        }

        // 严格保持物理毫米重叠段（ComputeOverlapSeam），不做全边扩展，确保跨屏检测与翡翠绿导轨 100% 忠于真实物理重叠。
        return out;
    }

    inline double ClampInsetInsideEdge(double origin, double span, bool nearStartEdge) noexcept
    {
        double safeSpan = std::max(1.0, span);
        double inset = std::min(kEntryEdgeInsetLogical, std::max(0.0, (safeSpan - 1.0) * 0.5));
        if (nearStartEdge)
        {
            return PeerLayout::ClampLogicalCoord(origin + inset, origin, safeSpan);
        }
        return PeerLayout::ClampLogicalCoord(origin + safeSpan - 1.0 - inset, origin, safeSpan);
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

    // 对入站落点按匹配边缝执行 max(inset, kEntryEdgeInsetLogical) 钳位（兼容旧版 2px 端发来的落点）
    inline std::pair<double, double> ClampEntryPointInset(
        PeerProtocol::PeerDisplayDescriptor const& d,
        PeerLayout::AdjacencyEdge enteredEdge,
        double x,
        double y) noexcept
    {
        if (InwardDistanceFromEdge(d, enteredEdge, x, y) < kEntryEdgeInsetLogical)
        {
            switch (enteredEdge)
            {
            case PeerLayout::AdjacencyEdge::Left:
                x = ClampInsetInsideEdge(d.boundsX, d.boundsW, true);
                break;
            case PeerLayout::AdjacencyEdge::Right:
                x = ClampInsetInsideEdge(d.boundsX, d.boundsW, false);
                break;
            case PeerLayout::AdjacencyEdge::Top:
                y = ClampInsetInsideEdge(d.boundsY, d.boundsH, true);
                break;
            case PeerLayout::AdjacencyEdge::Bottom:
                y = ClampInsetInsideEdge(d.boundsY, d.boundsH, false);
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

        void Arm(std::string key, PeerLayout::AdjacencyEdge edge, uint64_t nowMs)
        {
            active = true;
            displayKey = std::move(key);
            enteredEdge = edge;
            landedAtMs = nowMs;
            spatialCleared = false;
            outwardAccum = 0.0;
        }

        void Reset() noexcept
        {
            active = false;
            displayKey.clear();
            landedAtMs = 0;
            spatialCleared = false;
            outwardAccum = 0.0;
        }

        void Observe(
            PeerProtocol::PeerDisplayDescriptor const& d,
            std::optional<std::pair<double, double>> const& prevPt,
            double cursorX,
            double cursorY,
            int32_t pushDx,
            int32_t pushDy,
            uint64_t nowMs) noexcept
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
            if (elapsedMs < kReCrossMinDwellMs)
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

        bool Blocks(std::string_view key, PeerLayout::AdjacencyEdge edge, uint64_t nowMs) const noexcept
        {
            if (!active) return false;
            if (displayKey != key || enteredEdge != edge) return false;
            uint64_t const elapsedMs = (nowMs >= landedAtMs) ? (nowMs - landedAtMs) : 0ULL;
            if (elapsedMs < kReCrossMinDwellMs) return true;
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

    // 计算跨入对端时的精确落点（向对端屏幕内缩 kEntryEdgeInsetLogical=6.0 逻辑单位构筑 3.0 几何死区防抖回弹）
    inline std::pair<double, double> MapLocalCrossingToPeerEntry(
        ResolvedCrossingGeometry const& geom,
        double localX,
        double localY) noexcept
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
            pt.x = ClampInsetInsideEdge(geom.peerDisplay.boundsX, geom.peerDisplay.boundsW, true);
            break;
        case PeerLayout::AdjacencyEdge::Left:
            pt.x = ClampInsetInsideEdge(geom.peerDisplay.boundsX, geom.peerDisplay.boundsW, false);
            break;
        case PeerLayout::AdjacencyEdge::Bottom:
            pt.y = ClampInsetInsideEdge(geom.peerDisplay.boundsY, geom.peerDisplay.boundsH, true);
            break;
        case PeerLayout::AdjacencyEdge::Top:
            pt.y = ClampInsetInsideEdge(geom.peerDisplay.boundsY, geom.peerDisplay.boundsH, false);
            break;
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
        bool const cornerDeadzoneApplied = !isCalibrationMode
            && ((rawSeamEnd - rawSeamStart) >= kCornerDeadzoneMinSeamLengthLogical);
        if (cornerDeadzoneApplied)
        {
            seamStart = rawSeamStart + kCornerDeadzoneInsetLogical;
            seamEnd = rawSeamEnd - kCornerDeadzoneInsetLogical;
        }
        double const wallThreshold = isLocalDragging ? kDragSeamEdgeToleranceLogical : kEdgeHitThresholdLogical;
        double const seamTolerance = cornerDeadzoneApplied ? 0.0 : 2.0;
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
            bool inSeam = (cursorY >= seamStart - seamTolerance) && (cursorY <= seamEnd + seamTolerance);
            if (effectivePrev.has_value() && (!isLocalDragging || geom.isInternalLocalSeam))
            {
                double px = effectivePrev->first;
                double py = effectivePrev->second;
                bool prevInDisplay = (px >= leftEdge - kDisplayPad) && (px < rightBoundary)
                    && (py >= topEdge - kDisplayPad) && (py <= bottomBoundary + kDisplayPad);
                if (prevInDisplay && cursorX >= rightBoundary && cursorX > px)
                {
                    double overshoot = cursorX - rightBoundary;
                    if (isLocalDragging && overshoot < kDragSeamInnerCrossThresholdLogical)
                    {
                        return std::nullopt;
                    }
                    double t = std::clamp((rightBoundary - px) / (cursorX - px), 0.0, 1.0);
                    double crossY = py + t * (cursorY - py);
                    if (crossY >= seamStart - seamTolerance && crossY <= seamEnd + seamTolerance)
                    {
                        return SeamCrossHit{ rightEdge, std::clamp(crossY, seamStart, seamEnd), true, overshoot };
                    }
                }
            }
            bool atEdge = isLocalDragging
                ? ((cursorX >= rightEdge - wallThreshold) && (!geom.isInternalLocalSeam || cursorX <= rightBoundary + wallThreshold))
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
            bool inSeam = (cursorY >= seamStart - seamTolerance) && (cursorY <= seamEnd + seamTolerance);
            if (effectivePrev.has_value() && (!isLocalDragging || geom.isInternalLocalSeam))
            {
                double px = effectivePrev->first;
                double py = effectivePrev->second;
                bool prevInDisplay = (px >= leftEdge) && (px <= rightBoundary + kDisplayPad)
                    && (py >= topEdge - kDisplayPad) && (py <= bottomBoundary + kDisplayPad);
                if (prevInDisplay && cursorX < leftEdge && cursorX < px)
                {
                    double overshoot = leftEdge - cursorX;
                    if (isLocalDragging && overshoot < kDragSeamInnerCrossThresholdLogical)
                    {
                        return std::nullopt;
                    }
                    double t = std::clamp((leftEdge - px) / (cursorX - px), 0.0, 1.0);
                    double crossY = py + t * (cursorY - py);
                    if (crossY >= seamStart - seamTolerance && crossY <= seamEnd + seamTolerance)
                    {
                        return SeamCrossHit{ leftEdge, std::clamp(crossY, seamStart, seamEnd), true, overshoot };
                    }
                }
            }
            bool atEdge = isLocalDragging
                ? ((cursorX <= leftEdge + wallThreshold) && (!geom.isInternalLocalSeam || cursorX >= leftEdge - wallThreshold))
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
            bool inSeam = (cursorX >= seamStart - seamTolerance) && (cursorX <= seamEnd + seamTolerance);
            if (effectivePrev.has_value() && (!isLocalDragging || geom.isInternalLocalSeam))
            {
                double px = effectivePrev->first;
                double py = effectivePrev->second;
                bool prevInDisplay = (px >= leftEdge - kDisplayPad) && (px <= rightBoundary + kDisplayPad)
                    && (py >= topEdge - kDisplayPad) && (py < bottomBoundary);
                if (prevInDisplay && cursorY >= bottomBoundary && cursorY > py)
                {
                    double overshoot = cursorY - bottomBoundary;
                    if (isLocalDragging && overshoot < kDragSeamInnerCrossThresholdLogical)
                    {
                        return std::nullopt;
                    }
                    double t = std::clamp((bottomBoundary - py) / (cursorY - py), 0.0, 1.0);
                    double crossX = px + t * (cursorX - px);
                    if (crossX >= seamStart - seamTolerance && crossX <= seamEnd + seamTolerance)
                    {
                        return SeamCrossHit{ std::clamp(crossX, seamStart, seamEnd), bottomEdge, true, overshoot };
                    }
                }
            }
            bool atEdge = isLocalDragging
                ? ((cursorY >= bottomEdge - wallThreshold) && (!geom.isInternalLocalSeam || cursorY <= bottomBoundary + wallThreshold))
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
            bool inSeam = (cursorX >= seamStart - seamTolerance) && (cursorX <= seamEnd + seamTolerance);
            if (effectivePrev.has_value() && (!isLocalDragging || geom.isInternalLocalSeam))
            {
                double px = effectivePrev->first;
                double py = effectivePrev->second;
                bool prevInDisplay = (px >= leftEdge - kDisplayPad) && (px <= rightBoundary + kDisplayPad)
                    && (py >= topEdge) && (py <= bottomBoundary + kDisplayPad);
                if (prevInDisplay && cursorY < topEdge && cursorY < py)
                {
                    double overshoot = topEdge - cursorY;
                    if (isLocalDragging && overshoot < kDragSeamInnerCrossThresholdLogical)
                    {
                        return std::nullopt;
                    }
                    double t = std::clamp((topEdge - py) / (cursorY - py), 0.0, 1.0);
                    double crossX = px + t * (cursorX - px);
                    if (crossX >= seamStart - seamTolerance && crossX <= seamEnd + seamTolerance)
                    {
                        return SeamCrossHit{ std::clamp(crossX, seamStart, seamEnd), topEdge, true, overshoot };
                    }
                }
            }
            bool atEdge = isLocalDragging
                ? ((cursorY <= topEdge + wallThreshold) && (!geom.isInternalLocalSeam || cursorY >= topEdge - wallThreshold))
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
        Locked = 0,
        ArmedLocal = 1,
        BlockedNoPeerDisplay = 2,
        CrossedToPeer = 3,
        ControlledByPeer = 4,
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

    struct EdgeGlowEvaluation
    {
        bool visible{ false };
        float alpha{ 0.0f };
        std::string seamId;
        size_t seamIndex{ static_cast<size_t>(-1) };
        PortalEdgeSeam seam{};
        double perpendicularDistance{ 0.0 };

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
        out.seam.edge = best.localExitEdge;
        out.seam.displayBoundsX = static_cast<int32_t>(std::lround(best.localDisplay.boundsX));
        out.seam.displayBoundsY = static_cast<int32_t>(std::lround(best.localDisplay.boundsY));
        out.seam.displayBoundsW = static_cast<int32_t>(std::lround(best.localDisplay.boundsW));
        out.seam.displayBoundsH = static_cast<int32_t>(std::lround(best.localDisplay.boundsH));
        out.seam.seamStartLogical = (std::min)(best.LocalSeamStart(), best.LocalSeamEnd());
        out.seam.seamEndLogical = (std::max)(best.LocalSeamStart(), best.LocalSeamEnd());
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
    };

    struct CrossingNotification
    {
        CrossingNotificationKind kind{ CrossingNotificationKind::None };
        ToggleRejectReason rejectReason{ ToggleRejectReason::None };
        std::string reason;

        bool operator==(CrossingNotification const&) const = default;
    };

    struct StateMachineEffects
    {
        std::optional<KvmCrossEnterMessage> sendCrossEnter;
        std::optional<KvmCrossLeaveMessage> sendCrossLeave;
        std::optional<KvmKeyUpSweepMessage> sendKeyUpSweep;
        std::optional<KvmControlSyncMessage> sendControlSync;
        std::optional<KvmControlSyncMessage> sendCrossingModeSync; // 当 sendControlSync 已承载 emergency_reclaim 时，附带的 0x34 crossing_mode_sync
        std::optional<KvmControlSyncMessage> sendRoleSync;         // 主控端拒绝 CrossEnter 时附带的 role_sync 自愈包
        std::optional<bool> setLocalCursorLocked;
        std::optional<std::pair<double, double>> warpLocalCursor;
        std::optional<PortalVisualState> updatePortalVisual;
        bool runLocalKeyUpSweep{ false };
        ToggleRejectReason toggleRejectReason{ ToggleRejectReason::None };
        std::optional<CrossingNotification> notifyCrossing;
        std::optional<bool> crossingActiveChanged;
    };

    class SoftKvmStateMachine
    {
    public:
        void Configure(
            SoftKvmConfig const& config,
            std::string localHostId)
        {
            m_config = config;
            m_localHostId = std::move(localHostId);
            if (!m_config.enabled || m_config.role != KvmRole::Controller)
            {
                m_pendingSwitchHandoff.Reset();
            }
        }

        void UpdateContext(
            bool peerConnected,
            PeerProtocol::PeerHostTopology const& localTopology,
            std::optional<PeerProtocol::PeerHostTopology> const& peerTopology,
            PeerProtocol::SharedPeerLayout const& sharedLayout)
        {
            m_peerConnected = peerConnected;
            m_localTopology = localTopology;
            m_peerTopology = peerTopology;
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
        }

        void UpdateUnifiedContext(
            bool peerConnected,
            PeerProtocol::PeerHostTopology const& localTopology,
            std::optional<PeerProtocol::PeerHostTopology> const& peerTopology,
            PeerProtocol::UnifiedWorkspaceLayout const& unifiedLayout)
        {
            m_peerConnected = peerConnected;
            m_localTopology = localTopology;
            m_peerTopology = peerTopology;
            m_geometries = ResolveUnifiedCrossingGeometries(
                m_localHostId,
                m_localTopology,
                m_peerTopology ? &(*m_peerTopology) : nullptr,
                unifiedLayout);
            m_geometry = m_geometries.empty() ? ResolvedCrossingGeometry{} : m_geometries.front();
        }

        KvmState State() const noexcept { return m_state; }
        KvmRole Role() const noexcept { return m_config.role; }

        // 以本机当前 role / controllerHostId / roleUpdatedAtMs 构造 role_sync 自愈包
        KvmControlSyncMessage BuildRoleSyncMessage() const
        {
            KvmControlSyncMessage msg{};
            msg.sessionId = 0;
            msg.action = std::string(kControlActionRoleSync);
            msg.controllerHostId = (m_config.role == KvmRole::Controller) ? m_localHostId : m_config.controllerHostId;
            msg.roleUpdatedAtMs = m_config.roleUpdatedAtMs;
            return msg;
        }
        uint32_t ActiveSessionId() const noexcept { return m_activeSessionId; }
        bool IsCrossingToggleActive() const noexcept { return m_crossingToggleActive; }
        bool IsRemoteCrossingActive() const noexcept { return m_remoteCrossingActive; }
        bool IsCursorLockedOnPeer() const noexcept { return m_state == KvmState::CrossedToPeer && !m_crossingToggleActive; }
        bool CrossingArmedOnRemote() const noexcept { return m_crossingArmedOnRemote; }
        bool CalibrationFreeCross() const noexcept { return m_calibrationFreeCross; }
        bool IsEffectiveCrossingOpen() const noexcept { return m_crossingToggleActive || m_calibrationFreeCross; }
        int64_t LastCrossingSyncEpochMs() const noexcept { return m_lastCrossingSyncEpochMs; }
        bool HasResidualCrossingSyncState() const noexcept
        {
            return m_crossingToggleActive
                || m_remoteCrossingActive
                || IsCursorLockedOnPeer()
                || m_hasAuthoritativeCrossingSync
                || m_lastCrossingSyncEpochMs != 0;
        }
        bool PeerSoftKvmEnabled() const noexcept { return m_peerSoftKvmEnabled; }
        void SetPeerSoftKvmEnabled(bool enabled) noexcept { m_peerSoftKvmEnabled = enabled; }
        EntryBounceGuard const& BounceGuard() const noexcept { return m_bounceGuard; }
        bool RemoteSwapCmdCtrl() const noexcept { return m_remoteSwapCmdCtrl; }
        ResolvedCrossingGeometry const& Geometry() const noexcept { return m_geometry; }
        std::vector<ResolvedCrossingGeometry> const& Geometries() const noexcept { return m_geometries; }
        std::optional<PeerProtocol::PeerHostTopology> const& PeerTopology() const noexcept { return m_peerTopology; }
        PortalVisualState const& LastVisual() const noexcept { return m_lastVisual; }
        bool HasPendingSwitchHandoff() const noexcept { return m_pendingSwitchHandoff.active; }

        bool IsEdgeGlowAllowed() const noexcept
        {
            if (m_config.role == KvmRole::Controller)
            {
                return m_state == KvmState::ArmedLocal && (m_crossingToggleActive || m_calibrationFreeCross);
            }
            return m_state == KvmState::ControlledByPeer && (m_remoteCrossingActive || m_calibrationFreeCross);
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
            m_activeSessionId = 0;
            m_crossingToggleActive = false;
            m_remoteCrossingActive = false;
            m_crossingArmedOnRemote = false;
            m_calibrationFreeCross = false;
            m_hasAuthoritativeCrossingSync = false;
            m_lastCrossingSyncEpochMs = 0;
            m_remoteSwapCmdCtrl = true;
            m_lastRemoteActivityMs = 0;
            m_lastRemoteRealInputMs = 0;
            m_lastOutboundSessionEndMs = 0;
            m_hasOutboundSessionEnd = false;
            ClearLastEntryAnchor();
            m_pendingSwitchHandoff.Reset();
            m_bounceGuard.Reset();
            ResetLocalDragSeamHysteresis();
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
                return ShouldSwapPeerModifiers(m_localTopology.os, m_peerTopology->os);
            }
            return true;
        }

        // 同步光标上一帧锚点（供异步 return Warp 完成 SetCursorPos 后消除伪线段）
        void SyncCursorAnchor(double x, double y) noexcept
        {
            m_hasLastCursor = true;
            m_lastCursorX = x;
            m_lastCursorY = y;
        }

        // 立即清零拖拽态贴边阻尼累计（供 WM_LBUTTONUP 调用）
        void ResetLocalDragSeamHysteresis() noexcept
        {
            m_dragSeamHysteresis.Reset();
        }

        // 实屏标尺校准期间临时自由跨屏开关（不影响 m_crossingToggleActive）
        StateMachineEffects SetCalibrationFreeCross(bool active, uint64_t nowMs = 0)
        {
            (void)nowMs;
            StateMachineEffects fx{};
            m_calibrationFreeCross = active;
            if (m_config.role == KvmRole::Controlled)
            {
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
                }
                return fx;
            }

            if (m_state == KvmState::CrossedToPeer)
            {
                m_crossingArmedOnRemote = IsEffectiveCrossingOpen();
                return fx;
            }

            if (active)
            {
                if (m_config.enabled
                    && m_peerConnected
                    && HasIndependentActivePeerDisplay(m_localTopology, m_peerTopology ? &(*m_peerTopology) : nullptr)
                    && m_geometry.valid)
                {
                    if (m_state != KvmState::ArmedLocal)
                    {
                        m_state = KvmState::ArmedLocal;
                        ResetLocalDragSeamHysteresis();
                        ResetLastCursor();
                        SetVisual(fx, MakeArmedSeamVisual(m_geometry));
                    }
                }
            }
            else if (!m_crossingToggleActive && m_state != KvmState::Locked)
            {
                m_state = KvmState::Locked;
                m_bounceGuard.Reset();
                ResetLocalDragSeamHysteresis();
                ResetLastCursor();
                SetVisual(fx, MakeHiddenVisual());
            }
            return fx;
        }

        // 纯 Toggle 跨屏开关（支持全部 7 条状态转移；被控端光标锁定不强行拉回主控端）
        StateMachineEffects ToggleCrossingMode(
            int64_t nowMs,
            std::optional<bool> peerSoftKvmEnabled = std::nullopt)
        {
            StateMachineEffects fx{};
            if (peerSoftKvmEnabled.has_value())
            {
                m_peerSoftKvmEnabled = *peerSoftKvmEnabled;
            }
            if (m_config.role != KvmRole::Controller)
            {
                fx.toggleRejectReason = ToggleRejectReason::NotController;
                return fx;
            }
            if (!m_config.enabled)
            {
                fx.toggleRejectReason = ToggleRejectReason::LocalDisabled;
                fx.notifyCrossing = CrossingNotification{
                    CrossingNotificationKind::Rejected,
                    ToggleRejectReason::LocalDisabled,
                    std::string(ToggleRejectReasonToString(ToggleRejectReason::LocalDisabled))
                };
                return fx;
            }

            // 转移 5 & 6：已在被控端（CrossedToPeer），Toggle 纯粹开关跨屏通道，关闭时不拉回光标！
            if (m_state == KvmState::CrossedToPeer)
            {
                if (m_crossingToggleActive)
                {
                    // 转移 5：关闭跨屏通道 -> 保持 CrossedToPeer，光标锁定在被控端
                    m_crossingToggleActive = false;
                    m_crossingArmedOnRemote = m_calibrationFreeCross;
                    fx.sendKeyUpSweep = KvmKeyUpSweepMessage{ m_activeSessionId, "toggle_lock_on_peer" };
                    fx.sendControlSync = MakeCrossingModeSyncMessage(
                        m_activeSessionId, false, true, nowMs, "toggle_lock_on_peer");
                    fx.crossingActiveChanged = false;
                    fx.notifyCrossing = CrossingNotification{
                        CrossingNotificationKind::DeactivatedCursorLockedOnPeer,
                        ToggleRejectReason::None,
                        "toggle_lock_on_peer"
                    };
                }
                else
                {
                    // 转移 6：被控端已锁定 -> 重新开启跨屏通道，允许自由推回主控端
                    m_crossingToggleActive = true;
                    m_crossingArmedOnRemote = true;
                    fx.sendKeyUpSweep = KvmKeyUpSweepMessage{ m_activeSessionId, "toggle_unlock_on_peer" };
                    fx.sendControlSync = MakeCrossingModeSyncMessage(
                        m_activeSessionId, true, false, nowMs, "toggle_unlock_on_peer");
                    fx.crossingActiveChanged = true;
                    fx.notifyCrossing = CrossingNotification{
                        CrossingNotificationKind::Activated,
                        ToggleRejectReason::None,
                        "toggle_unlock_on_peer"
                    };
                }
                return fx;
            }

            // 转移 3：主控端 ArmedLocal（开）+ Toggle -> Locked（关）
            if (m_state == KvmState::ArmedLocal && m_crossingToggleActive)
            {
                m_crossingToggleActive = false;
                if (!m_calibrationFreeCross)
                {
                    m_state = KvmState::Locked;
                    m_bounceGuard.Reset();
                    ResetLocalDragSeamHysteresis();
                    ResetLastCursor();
                    SetVisual(fx, MakeHiddenVisual());
                }
                fx.sendControlSync = MakeCrossingModeSyncMessage(0, false, false, nowMs, "toggle_off");
                fx.crossingActiveChanged = false;
                fx.notifyCrossing = CrossingNotification{
                    CrossingNotificationKind::Deactivated,
                    ToggleRejectReason::None,
                    "toggle_off"
                };
                return fx;
            }

            if (m_state == KvmState::ControlledByPeer)
            {
                return fx;
            }

            // 转移 1：主控端 Locked（关，或仅校准进入的 ArmedLocal）+ Toggle -> 前置校验
            ToggleRejectReason const reject = ValidateTogglePreconditions();
            if (reject != ToggleRejectReason::None)
            {
                if (!m_calibrationFreeCross)
                {
                    m_state = KvmState::Locked;
                    SetVisual(fx, MakeHiddenVisual());
                }
                m_crossingToggleActive = false;
                fx.toggleRejectReason = reject;
                fx.notifyCrossing = CrossingNotification{
                    CrossingNotificationKind::Rejected,
                    reject,
                    std::string(ToggleRejectReasonToString(reject))
                };
                return fx;
            }

            m_crossingToggleActive = true;
            m_state = KvmState::ArmedLocal;
            ResetLocalDragSeamHysteresis();
            ResetLastCursor();
            fx.sendControlSync = MakeCrossingModeSyncMessage(0, true, false, nowMs, "toggle_on");
            fx.crossingActiveChanged = true;
            fx.notifyCrossing = CrossingNotification{
                CrossingNotificationKind::Activated,
                ToggleRejectReason::None,
                "toggle_on"
            };
            SetVisual(fx, MakeArmedSeamVisual(m_geometry));
            return fx;
        }

        StateMachineEffects SetCrossingMode(
            bool active,
            int64_t nowMs,
            std::optional<bool> peerSoftKvmEnabled = std::nullopt)
        {
            if (active == m_crossingToggleActive)
            {
                return StateMachineEffects{};
            }
            return ToggleCrossingMode(nowMs, peerSoftKvmEnabled);
        }

        // 本机光标移动（供 Locked / ArmedLocal 检测跨出，以及 ControlledByPeer 检测跨回，支持多屏、四层防反弹、12 DIP 边角死区与拖拽阻尼）
        StateMachineEffects OnLocalCursorAt(
            double cursorX,
            double cursorY,
            int32_t pushDx,
            int32_t pushDy,
            int64_t wallClockMs,
            uint64_t nowMs = 0,
            bool isLocalDragging = false)
        {
            StateMachineEffects fx{};
            uint64_t const effectiveNowMs = (nowMs > 0)
                ? nowMs
                : (wallClockMs > 0 ? static_cast<uint64_t>(wallClockMs) : 0ULL);

            std::optional<std::pair<double, double>> prevPt;
            if (m_hasLastCursor)
            {
                prevPt = std::make_pair(m_lastCursorX, m_lastCursorY);
            }

            if (m_config.role == KvmRole::Controlled && m_state != KvmState::ControlledByPeer)
            {
                // 被控端 Locked / ArmedLocal 下绝不主动跨出；仅 ControlledByPeer 期间保留返回边缝检测
                return fx;
            }

            if (m_state == KvmState::ArmedLocal)
            {
                if (!m_config.enabled || !m_peerConnected || m_geometries.empty())
                {
                    bool const wasToggleActive = m_crossingToggleActive;
                    m_state = KvmState::Locked;
                    m_crossingToggleActive = false;
                    m_bounceGuard.Reset();
                    ResetLocalDragSeamHysteresis();
                    ResetLastCursor();
                    SetVisual(fx, MakeHiddenVisual());
                    if (wasToggleActive)
                    {
                        fx.crossingActiveChanged = false;
                        fx.sendControlSync = MakeCrossingModeSyncMessage(
                            0, false, false, static_cast<int64_t>(effectiveNowMs), "no_active_peer_display");
                    }
                    return fx;
                }
                ObserveBounceGuard(prevPt, cursorX, cursorY, pushDx, pushDy, effectiveNowMs);

                // 若存在多条边缝，跟随光标所在本地屏实时切换引导边缝主字段
                if (auto const* activeSeam = FindGeometryForCursorScreen(cursorX, cursorY))
                {
                    SetVisual(fx, MakeArmedSeamVisual(*activeSeam));
                }

                if (!isLocalDragging)
                {
                    ResetLocalDragSeamHysteresis();
                }

                bool crossed = false;
                bool keepDragHysteresis = false;
                for (auto const& geom : m_geometries)
                {
                    if (m_bounceGuard.Blocks(geom.localDisplay.displayKey, geom.localExitEdge, effectiveNowMs))
                    {
                        continue;
                    }
                    auto hit = EvaluateCrossingWithDragHysteresis(
                        geom, prevPt, cursorX, cursorY, pushDx, pushDy, effectiveNowMs, isLocalDragging, keepDragHysteresis);
                    if (!hit.has_value())
                    {
                        continue;
                    }
                    // 转移 2：主控端 ArmedLocal（开）+ 推过共享边 -> CrossedToPeer（保持 toggleActive=true，无重复通知）
                    auto [entryX, entryY] = MapLocalCrossingToPeerEntry(geom, hit->crossX, hit->crossY);
                    m_activeSessionId = NextSessionId();
                    m_state = KvmState::CrossedToPeer;
                    m_crossingArmedOnRemote = IsEffectiveCrossingOpen();
                    m_pendingSwitchHandoff.Reset();
                    m_bounceGuard.Reset();
                    ResetLocalDragSeamHysteresis();
                    ResetLastCursor();

                    KvmCrossEnterMessage enter{};
                    enter.sessionId = m_activeSessionId;
                    enter.fromHostId = m_localHostId;
                    enter.targetDisplayKey = geom.peerDisplay.displayKey;
                    enter.entryX = entryX;
                    enter.entryY = entryY;
                    enter.swapCmdCtrl = EffectiveOutboundSwapCmdCtrl();
                    enter.tsMs = wallClockMs;

                    fx.sendCrossEnter = std::move(enter);
                    fx.setLocalCursorLocked = true;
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

                bool const canReturn = m_hasAuthoritativeCrossingSync
                    ? (m_remoteCrossingActive || m_calibrationFreeCross)
                    : (m_crossingArmedOnRemote || m_remoteCrossingActive || m_calibrationFreeCross);

                if (canReturn && !m_geometries.empty())
                {
                    if (auto const* activeSeam = FindGeometryForCursorScreen(cursorX, cursorY))
                    {
                        SetVisual(fx, MakeArmedSeamVisual(*activeSeam));
                    }
                    bool returned = false;
                    bool keepDragHysteresis = false;
                    for (auto const& geom : m_geometries)
                    {
                        if (m_bounceGuard.Blocks(geom.localDisplay.displayKey, geom.localExitEdge, effectiveNowMs))
                        {
                            continue;
                        }
                        auto hit = EvaluateCrossingWithDragHysteresis(
                            geom, prevPt, cursorX, cursorY, pushDx, pushDy, effectiveNowMs, isLocalDragging, keepDragHysteresis);
                        if (!hit.has_value())
                        {
                            continue;
                        }
                        auto [returnX, returnY] = MapLocalCrossingToPeerEntry(geom, hit->crossX, hit->crossY);
                        KvmCrossLeaveMessage leave{};
                        leave.sessionId = m_activeSessionId;
                        leave.returnDisplayKey = geom.peerDisplay.displayKey;
                        leave.returnX = returnX;
                        leave.returnY = returnY;
                        leave.reason = "edge_return";

                        // 正常沿共享边返程：保持 m_remoteCrossingActive（跨屏通道仍开，双端托盘双向箭头 ↔ 保持点亮）
                        RecordOutboundSessionEnd(effectiveNowMs > 0 ? effectiveNowMs : m_lastRemoteActivityMs);
                        m_state = KvmState::Locked;
                        m_activeSessionId = 0;
                        m_crossingArmedOnRemote = false;
                        m_lastRemoteActivityMs = 0;
                        m_lastRemoteRealInputMs = 0;
                        ClearLastEntryAnchor();
                        m_bounceGuard.Reset();
                        ResetLocalDragSeamHysteresis();
                        ResetLastCursor();

                        fx.runLocalKeyUpSweep = true;
                        fx.sendCrossLeave = std::move(leave);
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
                        m_hasLastCursor = true;
                        m_lastCursorX = cursorX;
                        m_lastCursorY = cursorY;
                    }
                }
                else
                {
                    ResetLocalDragSeamHysteresis();
                    m_hasLastCursor = true;
                    m_lastCursorX = cursorX;
                    m_lastCursorY = cursorY;
                }
            }
            return fx;
        }

        // 收到对端 0x30 KvmCrossEnter
        StateMachineEffects OnRemoteCrossEnter(KvmCrossEnterMessage const& msg, uint64_t nowMs)
        {
            StateMachineEffects fx{};
            if (m_config.role == KvmRole::Controller)
            {
                // 严格单向：主控端绝不进入 ControlledByPeer，拒绝并回发 emergency_reclaim + role_sync 自愈对端
                RecordOutboundSessionEnd(nowMs);
                fx.sendControlSync = MakeEmergencyReclaimMessage(msg.sessionId);
                fx.sendRoleSync = BuildRoleSyncMessage();
                return fx;
            }
            if (!m_config.enabled)
            {
                // 若本机未开启 Soft KVM，立即回发 emergency_reclaim 解锁对端光标，杜绝单边黑洞死锁
                RecordOutboundSessionEnd(nowMs);
                fx.sendControlSync = MakeEmergencyReclaimMessage(msg.sessionId);
                return fx;
            }
            if (m_state == KvmState::CrossedToPeer)
            {
                fx.setLocalCursorLocked = false;
            }
            fx.runLocalKeyUpSweep = true;
            m_state = KvmState::ControlledByPeer;
            m_activeSessionId = msg.sessionId;
            m_remoteSwapCmdCtrl = msg.swapCmdCtrl;
            m_crossingArmedOnRemote = (m_remoteCrossingActive || m_calibrationFreeCross);
            m_lastRemoteActivityMs = nowMs;
            m_lastRemoteRealInputMs = nowMs;
            m_pendingSwitchHandoff.Reset();
            m_bounceGuard.Reset();
            ResetLocalDragSeamHysteresis();

            double entryX = msg.entryX;
            double entryY = msg.entryY;
            if (auto const* matchedSeam = FindSeamForLanding(msg.targetDisplayKey, entryX, entryY))
            {
                auto [clampedX, clampedY] = ClampEntryPointInset(
                    matchedSeam->localDisplay, matchedSeam->localExitEdge, entryX, entryY);
                entryX = clampedX;
                entryY = clampedY;
                if (InwardDistanceFromEdge(matchedSeam->localDisplay, matchedSeam->localExitEdge, entryX, entryY)
                    < kRearmClearanceLogical)
                {
                    m_bounceGuard.Arm(matchedSeam->localDisplay.displayKey, matchedSeam->localExitEdge, nowMs);
                }
            }

            SyncCursorAnchor(entryX, entryY);
            m_hasLastEntryAnchor = true;
            m_lastEntryTargetDisplayKey = msg.targetDisplayKey;
            m_lastEntryX = entryX;
            m_lastEntryY = entryY;
            fx.warpLocalCursor = std::make_pair(entryX, entryY);
            if (m_crossingArmedOnRemote && m_geometry.valid)
            {
                SetVisual(fx, MakeArmedSeamVisual(m_geometry));
            }
            else
            {
                SetVisual(fx, MakeHiddenVisual());
            }
            return fx;
        }

        // 收到对端 0x31 KvmCrossLeave（转移 4：保持 m_crossingToggleActive=true 回到 ArmedLocal，无重复通知）
        StateMachineEffects OnRemoteCrossLeave(KvmCrossLeaveMessage const& msg, uint64_t nowMs = 0)
        {
            StateMachineEffects fx{};
            if (m_state == KvmState::CrossedToPeer)
            {
                if (msg.sessionId != 0 && m_activeSessionId != 0 && msg.sessionId != m_activeSessionId)
                {
                    return fx;
                }
                double returnX = msg.returnX;
                double returnY = msg.returnY;
                ResolvedCrossingGeometry const* matchedSeam = FindSeamForLanding(msg.returnDisplayKey, returnX, returnY);
                m_bounceGuard.Reset();
                ResetLocalDragSeamHysteresis();
                if (matchedSeam != nullptr)
                {
                    auto [clampedX, clampedY] = ClampEntryPointInset(
                        matchedSeam->localDisplay, matchedSeam->localExitEdge, returnX, returnY);
                    returnX = clampedX;
                    returnY = clampedY;
                }

                m_activeSessionId = 0;
                m_crossingArmedOnRemote = false;
                fx.setLocalCursorLocked = false;
                fx.warpLocalCursor = std::make_pair(returnX, returnY);

                bool const topologyValid = m_config.enabled
                    && m_peerConnected
                    && HasIndependentActivePeerDisplay(m_localTopology, m_peerTopology ? &(*m_peerTopology) : nullptr)
                    && !m_geometries.empty()
                    && m_geometry.valid;

                if (m_config.role == KvmRole::Controller
                    && IsEffectiveCrossingOpen()
                    && topologyValid)
                {
                    m_state = KvmState::ArmedLocal;
                    SyncCursorAnchor(returnX, returnY);
                    if (matchedSeam != nullptr)
                    {
                        if (InwardDistanceFromEdge(matchedSeam->localDisplay, matchedSeam->localExitEdge, returnX, returnY)
                            < kRearmClearanceLogical)
                        {
                            m_bounceGuard.Arm(matchedSeam->localDisplay.displayKey, matchedSeam->localExitEdge, nowMs);
                        }
                        SetVisual(fx, MakeArmedSeamVisual(*matchedSeam));
                    }
                    else
                    {
                        SetVisual(fx, MakeArmedSeamVisual(m_geometry));
                    }
                }
                else
                {
                    bool const wasToggleActive = m_crossingToggleActive;
                    m_state = KvmState::Locked;
                    m_crossingToggleActive = false;
                    ResetLastCursor();
                    SetVisual(fx, MakeHiddenVisual());
                    if (wasToggleActive)
                    {
                        fx.crossingActiveChanged = false;
                        fx.sendControlSync = MakeCrossingModeSyncMessage(
                            0, false, false, static_cast<int64_t>(nowMs), "return_topology_invalid");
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
                m_activeSessionId = 0;
                m_crossingArmedOnRemote = false;
                m_lastRemoteActivityMs = 0;
                m_lastRemoteRealInputMs = 0;
                ClearLastEntryAnchor();
                m_bounceGuard.Reset();
                ResetLocalDragSeamHysteresis();
                ResetLastCursor();
                fx.runLocalKeyUpSweep = true;
                SetVisual(fx, MakeHiddenVisual());
            }
            return fx;
        }

        // 收到对端 0x32 KvmInputBatch（更新看门狗时间戳、swapCmdCtrl 与兼容旧版返程标志）
        StateMachineEffects OnRemoteInputBatch(KvmInputBatch const& batch, uint64_t nowMs)
        {
            StateMachineEffects fx{};
            if (m_config.role == KvmRole::Controller)
            {
                // 主控端永不接受注入：直接忽略（对端若仍认为自己被控，由 CrossEnter 拒绝 / role_sync 自愈）
                return fx;
            }
            if (m_state != KvmState::ControlledByPeer)
            {
                // 双端状态失步自愈：若本机既未处于受控态也未处于主控跨出态（例如此前看门狗超时已切回 Locked），
                // 且距上次正常发出 CrossLeave / emergency_reclaim 已超过在途尾包宽限期，立即回发 emergency_reclaim 解锁对端隐藏的光标
                if (m_state != KvmState::CrossedToPeer && CanEmitOrphanReclaim(nowMs))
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

            // 若已收到权威 0x34 crossing_mode_sync，防止在途旧 0x32 标志反覆写 m_remoteCrossingActive；
            // 否则兼容旧版对端继续从 batchFlags 同步返程开关
            bool armed = m_remoteCrossingActive || m_calibrationFreeCross;
            if (!m_hasAuthoritativeCrossingSync)
            {
                m_remoteCrossingActive = batch.CrossingArmedOnRemote();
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
        StateMachineEffects OnRemoteKeyUpSweep(KvmKeyUpSweepMessage const& /*msg*/)
        {
            StateMachineEffects fx{};
            fx.runLocalKeyUpSweep = true;
            return fx;
        }

        // 收到对端 0x34 KvmControlSync
        StateMachineEffects OnRemoteControlSync(KvmControlSyncMessage const& msg, uint64_t nowMs)
        {
            StateMachineEffects fx{};
            if (msg.action == kControlActionCrossingModeSync)
            {
                // 防乱序旧包：仅接受 epochMs >= m_lastCrossingSyncEpochMs
                if (m_hasAuthoritativeCrossingSync && msg.epochMs < m_lastCrossingSyncEpochMs)
                {
                    return fx;
                }
                m_hasAuthoritativeCrossingSync = true;
                m_lastCrossingSyncEpochMs = msg.epochMs;

                bool const nextActive = msg.crossingActive.value_or(false);
                bool const lockedOnPeer = msg.cursorLockedOnPeer.value_or(false);
                bool const changed = (nextActive != m_remoteCrossingActive);
                m_remoteCrossingActive = nextActive;

                if (m_state == KvmState::ControlledByPeer)
                {
                    bool const effectiveArmed = m_remoteCrossingActive || m_calibrationFreeCross;
                    if (effectiveArmed != m_crossingArmedOnRemote)
                    {
                        m_crossingArmedOnRemote = effectiveArmed;
                        if (!effectiveArmed)
                        {
                            ResetLastCursor();
                            SetVisual(fx, MakeHiddenVisual());
                        }
                        else if (m_geometry.valid)
                        {
                            SetVisual(fx, MakeArmedSeamVisual(m_geometry));
                        }
                    }
                }

                if (changed)
                {
                    fx.crossingActiveChanged = nextActive;
                    if (nextActive)
                    {
                        fx.notifyCrossing = CrossingNotification{
                            CrossingNotificationKind::Activated,
                            ToggleRejectReason::None,
                            msg.reason
                        };
                    }
                    else if (lockedOnPeer)
                    {
                        fx.notifyCrossing = CrossingNotification{
                            CrossingNotificationKind::DeactivatedCursorLockedOnPeer,
                            ToggleRejectReason::None,
                            msg.reason
                        };
                    }
                    else if (msg.reason == "emergency_reclaim")
                    {
                        fx.notifyCrossing = CrossingNotification{
                            CrossingNotificationKind::DeactivatedReclaimedToController,
                            ToggleRejectReason::None,
                            msg.reason
                        };
                    }
                    else
                    {
                        fx.notifyCrossing = CrossingNotification{
                            CrossingNotificationKind::Deactivated,
                            ToggleRejectReason::None,
                            msg.reason
                        };
                    }
                }
                return fx;
            }

            if (msg.action == kControlActionCrossingModeReject)
            {
                if (msg.reason == "peer_disabled")
                {
                    m_peerSoftKvmEnabled = false;
                }
                if (m_config.role == KvmRole::Controller)
                {
                    bool const wasActive = m_crossingToggleActive;
                    m_crossingToggleActive = false;
                    m_crossingArmedOnRemote = false;
                    if (m_state == KvmState::ArmedLocal && !m_calibrationFreeCross)
                    {
                        m_state = KvmState::Locked;
                        m_bounceGuard.Reset();
                        ResetLocalDragSeamHysteresis();
                        ResetLastCursor();
                        SetVisual(fx, MakeHiddenVisual());
                    }
                    if (wasActive)
                    {
                        fx.crossingActiveChanged = false;
                    }
                    ToggleRejectReason const reject = (msg.reason == "peer_disabled")
                        ? ToggleRejectReason::PeerDisabled
                        : ToggleRejectReason::NoActivePeerDisplay;
                    fx.toggleRejectReason = reject;
                    fx.notifyCrossing = CrossingNotification{
                        CrossingNotificationKind::Rejected,
                        reject,
                        msg.reason
                    };
                }
                return fx;
            }

            if (msg.action == "emergency_reclaim")
            {
                if (msg.sessionId != 0 && msg.sessionId != m_activeSessionId)
                {
                    return fx;
                }
                bool const wasAnyActive = m_crossingToggleActive || m_remoteCrossingActive;
                if (m_state == KvmState::CrossedToPeer)
                {
                    fx.setLocalCursorLocked = false;
                    fx.sendCrossingModeSync = MakeCrossingModeSyncMessage(
                        msg.sessionId, false, false, static_cast<int64_t>(nowMs), "emergency_reclaim");
                    fx.notifyCrossing = CrossingNotification{
                        CrossingNotificationKind::DeactivatedReclaimedToController,
                        ToggleRejectReason::None,
                        "emergency_reclaim"
                    };
                }
                if (m_state == KvmState::ControlledByPeer)
                {
                    fx.runLocalKeyUpSweep = true;
                    fx.notifyCrossing = CrossingNotification{
                        CrossingNotificationKind::DeactivatedReclaimedToController,
                        ToggleRejectReason::None,
                        "emergency_reclaim"
                    };
                }
                m_state = KvmState::Locked;
                m_activeSessionId = 0;
                m_crossingToggleActive = false;
                m_remoteCrossingActive = false;
                m_crossingArmedOnRemote = false;
                m_lastRemoteActivityMs = 0;
                m_lastRemoteRealInputMs = 0;
                ClearLastEntryAnchor();
                m_bounceGuard.Reset();
                ResetLocalDragSeamHysteresis();
                ResetLastCursor();
                if (wasAnyActive)
                {
                    fx.crossingActiveChanged = false;
                }
                SetVisual(fx, MakeHiddenVisual());
                return fx;
            }
            if (msg.action == "switch_focus_handoff" && m_config.enabled && m_config.followFocusOnInputSwitch
                && m_config.role == KvmRole::Controller)
            {
                // 对端把某台显示器切给了对端自己，若本机允许切源跟随则主动把键鼠移交给对端
                if (m_state == KvmState::Locked && m_peerConnected && m_geometry.valid)
                {
                    auto const& target = m_geometry.peerDisplay;
                    m_activeSessionId = NextSessionId();
                    m_state = KvmState::CrossedToPeer;
                    m_crossingArmedOnRemote = IsEffectiveCrossingOpen();
                    m_pendingSwitchHandoff.Reset();
                    m_bounceGuard.Reset();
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
                    fx.sendCrossEnter = std::move(enter);
                    fx.setLocalCursorLocked = true;
                    SetVisual(fx, MakeHiddenVisual());
                }
            }
            return fx;
        }

        // 受控态下检测到本机真实物理键鼠输入：若对端已闲置 >= 1200ms（仅空 keepalive 且无按住键），自动收回本机控制权并解锁对端鼠标
        StateMachineEffects OnLocalPhysicalActivityWhileControlled(uint64_t nowMs, bool hasPressedRemoteInputs)
        {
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

        // 转移 7：本地触发 3× Esc (800ms) 或托盘手动强制收回
        StateMachineEffects OnEmergencyReclaim(int64_t nowMs = 0)
        {
            StateMachineEffects fx{};
            uint32_t oldSession = m_activeSessionId;
            bool const wasAnyActive = m_crossingToggleActive || m_remoteCrossingActive;
            if (m_state == KvmState::CrossedToPeer)
            {
                fx.setLocalCursorLocked = false;
                fx.sendKeyUpSweep = KvmKeyUpSweepMessage{ oldSession, "emergency_reclaim" };
                fx.sendControlSync = MakeEmergencyReclaimMessage(oldSession);
                fx.sendCrossingModeSync = MakeCrossingModeSyncMessage(
                    oldSession, false, false, nowMs, "emergency_reclaim");
                fx.notifyCrossing = CrossingNotification{
                    CrossingNotificationKind::DeactivatedReclaimedToController,
                    ToggleRejectReason::None,
                    "emergency_reclaim"
                };
            }
            else if (m_state == KvmState::ArmedLocal)
            {
                if (m_crossingToggleActive)
                {
                    fx.sendControlSync = MakeCrossingModeSyncMessage(
                        0, false, false, nowMs, "emergency_reclaim");
                    fx.notifyCrossing = CrossingNotification{
                        CrossingNotificationKind::Deactivated,
                        ToggleRejectReason::None,
                        "emergency_reclaim"
                    };
                }
            }
            else if (m_state == KvmState::ControlledByPeer)
            {
                fx.runLocalKeyUpSweep = true;
                fx.sendControlSync = MakeEmergencyReclaimMessage(oldSession);
                fx.notifyCrossing = CrossingNotification{
                    CrossingNotificationKind::DeactivatedReclaimedToController,
                    ToggleRejectReason::None,
                    "emergency_reclaim"
                };
            }
            m_state = KvmState::Locked;
            m_activeSessionId = 0;
            m_crossingToggleActive = false;
            m_remoteCrossingActive = false;
            m_crossingArmedOnRemote = false;
            m_lastRemoteActivityMs = 0;
            m_lastRemoteRealInputMs = 0;
            ClearLastEntryAnchor();
            m_pendingSwitchHandoff.Reset();
            m_bounceGuard.Reset();
            ResetLocalDragSeamHysteresis();
            ResetLastCursor();
            if (wasAnyActive)
            {
                fx.crossingActiveChanged = false;
            }
            SetVisual(fx, MakeHiddenVisual());
            return fx;
        }

        // 受控端检测到 UAC / Winlogon 安全桌面不可达时的自动弹回逃生：
        // - 若有有效接缝几何与上次有效跨入锚点，经 MapLocalCrossingToPeerEntry 计算精确边缘回退点发出 0x31 KvmCrossLeave；
        // - 否则发出 0x34 emergency_reclaim 让主控端原地解锁在锚定边缘像素，严禁伪造 (0, 0) 坐标瞬移！
        StateMachineEffects OnControlledDesktopInaccessible(
            uint64_t nowWallMs,
            uint64_t nowMonoMs,
            std::string_view reason = "secure_desktop_uac")
        {
            (void)nowWallMs;
            StateMachineEffects fx{};
            if (m_state != KvmState::ControlledByPeer)
            {
                return fx;
            }
            uint32_t const oldSession = m_activeSessionId;
            bool const wasRemoteActive = m_remoteCrossingActive;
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
                auto [returnX, returnY] = MapLocalCrossingToPeerEntry(*seam, crossX, crossY);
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
                KvmControlSyncMessage msg{};
                msg.sessionId = oldSession;
                msg.action = "emergency_reclaim";
                msg.targetDisplayKey.clear();
                msg.controllerHostId.clear();
                msg.roleUpdatedAtMs = 0;
                fx.sendControlSync = std::move(msg);
            }

            uint64_t const effectiveEndMs = (nowMonoMs > 0) ? nowMonoMs : m_lastRemoteActivityMs;
            RecordOutboundSessionEnd(effectiveEndMs);
            m_state = KvmState::Locked;
            m_activeSessionId = 0;
            m_remoteCrossingActive = false;
            m_crossingArmedOnRemote = false;
            m_lastRemoteActivityMs = 0;
            m_lastRemoteRealInputMs = 0;
            ClearLastEntryAnchor();
            m_bounceGuard.Reset();
            ResetLocalDragSeamHysteresis();
            ResetLastCursor();
            fx.runLocalKeyUpSweep = true;
            if (wasRemoteActive)
            {
                fx.crossingActiveChanged = false;
            }
            SetVisual(fx, MakeHiddenVisual());
            return fx;
        }

        // 断线、锁屏、休眠、关闭开关时的无条件安全清理与重连复位
        StateMachineEffects OnAbortOrDisconnect(std::string const& reason)
        {
            StateMachineEffects fx{};
            uint32_t oldSession = m_activeSessionId;
            bool const wasAnyActive = m_crossingToggleActive || m_remoteCrossingActive;
            if (m_state == KvmState::CrossedToPeer)
            {
                fx.setLocalCursorLocked = false;
                fx.sendKeyUpSweep = KvmKeyUpSweepMessage{ oldSession, reason };
            }
            else if (m_state == KvmState::ControlledByPeer)
            {
                fx.runLocalKeyUpSweep = true;
            }
            m_state = KvmState::Locked;
            m_activeSessionId = 0;
            m_crossingToggleActive = false;
            m_remoteCrossingActive = false;
            m_crossingArmedOnRemote = false;
            m_hasAuthoritativeCrossingSync = false;
            m_lastCrossingSyncEpochMs = 0;
            m_lastRemoteActivityMs = 0;
            m_lastRemoteRealInputMs = 0;
            ClearLastEntryAnchor();
            m_pendingSwitchHandoff.Reset();
            m_bounceGuard.Reset();
            ResetLocalDragSeamHysteresis();
            ResetLastCursor();
            if (wasAnyActive)
            {
                fx.crossingActiveChanged = false;
            }
            SetVisual(fx, MakeHiddenVisual());
            return fx;
        }

        // 1500ms 看门狗检查（受控端周期调用；超时除本地释放粘键外，主动回发 emergency_reclaim 通知主控端解锁光标）
        StateMachineEffects TickWatchdog(uint64_t nowMs)
        {
            StateMachineEffects fx{};
            if (m_state == KvmState::ControlledByPeer && m_lastRemoteActivityMs > 0
                && nowMs >= m_lastRemoteActivityMs && (nowMs - m_lastRemoteActivityMs) > kWatchdogTimeoutMs)
            {
                uint32_t expiredSession = m_activeSessionId;
                bool const wasRemoteActive = m_remoteCrossingActive;
                RecordOutboundSessionEnd(nowMs);
                m_state = KvmState::Locked;
                m_activeSessionId = 0;
                m_remoteCrossingActive = false;
                m_crossingArmedOnRemote = false;
                m_lastRemoteActivityMs = 0;
                m_lastRemoteRealInputMs = 0;
                ClearLastEntryAnchor();
                m_bounceGuard.Reset();
                ResetLocalDragSeamHysteresis();
                ResetLastCursor();
                fx.runLocalKeyUpSweep = true;
                fx.sendControlSync = MakeEmergencyReclaimMessage(expiredSession);
                if (wasRemoteActive)
                {
                    fx.crossingActiveChanged = false;
                }
                SetVisual(fx, MakeHiddenVisual());
            }
            return fx;
        }

        // 拓扑更新后的在途会话门禁对账：
        // - 受控态本机 0 活跃可见屏 -> 自动结束受控态并回发 emergency_reclaim 归还主控端控制权
        // - 主控跨出态对端无独立活跃可见屏（0 屏或全部物理屏已归属本机）-> 自动收回本机控制权（绝不因本机 0 屏退出 CrossedToPeer）
        // - 本地 ArmedLocal 失去独立对端活跃屏或跨屏边缝 -> 关闭跨屏退回 Locked
        // - 存在 3s 内待决切源焦点移交且对端独立活跃屏已上线 -> 自动触发 CrossedToPeer
        StateMachineEffects ReconcileActiveTopology(uint64_t nowMs, int64_t wallClockMs = 0)
        {
            StateMachineEffects fx{};
            PeerProtocol::PeerHostTopology const* peerPtr = m_peerTopology ? &(*m_peerTopology) : nullptr;

            if (m_state == KvmState::ControlledByPeer && CountActiveDisplays(m_localTopology) == 0)
            {
                uint32_t const oldSession = m_activeSessionId;
                bool const wasRemoteActive = m_remoteCrossingActive;
                RecordOutboundSessionEnd(nowMs);
                m_state = KvmState::Locked;
                m_activeSessionId = 0;
                m_remoteCrossingActive = false;
                m_crossingArmedOnRemote = false;
                m_lastRemoteActivityMs = 0;
                m_lastRemoteRealInputMs = 0;
                ClearLastEntryAnchor();
                m_bounceGuard.Reset();
                ResetLocalDragSeamHysteresis();
                ResetLastCursor();

                fx.runLocalKeyUpSweep = true;
                fx.sendControlSync = MakeEmergencyReclaimMessage(oldSession);
                if (wasRemoteActive)
                {
                    fx.crossingActiveChanged = false;
                }
                SetVisual(fx, MakeHiddenVisual());
                return fx;
            }

            if (m_state == KvmState::CrossedToPeer
                && m_peerConnected
                && !HasIndependentActivePeerDisplay(m_localTopology, peerPtr))
            {
                uint32_t const oldSession = m_activeSessionId;
                bool const wasToggleActive = m_crossingToggleActive;
                RecordOutboundSessionEnd(nowMs);
                m_state = KvmState::Locked;
                m_activeSessionId = 0;
                m_crossingToggleActive = false;
                m_crossingArmedOnRemote = false;
                m_bounceGuard.Reset();
                ResetLocalDragSeamHysteresis();
                ResetLastCursor();

                fx.setLocalCursorLocked = false;
                fx.sendKeyUpSweep = KvmKeyUpSweepMessage{ oldSession, "peer_no_active_display" };
                fx.sendControlSync = MakeEmergencyReclaimMessage(oldSession);
                fx.sendCrossingModeSync = MakeCrossingModeSyncMessage(
                    oldSession, false, false, static_cast<int64_t>(nowMs), "peer_no_active_display");
                if (wasToggleActive)
                {
                    fx.crossingActiveChanged = false;
                }
                SetVisual(fx, MakeHiddenVisual());
                return fx;
            }

            if (m_state == KvmState::ArmedLocal
                && (!HasIndependentActivePeerDisplay(m_localTopology, peerPtr) || m_geometries.empty()))
            {
                bool const wasToggleActive = m_crossingToggleActive;
                m_state = KvmState::Locked;
                m_crossingToggleActive = false;
                m_bounceGuard.Reset();
                ResetLocalDragSeamHysteresis();
                ResetLastCursor();
                SetVisual(fx, MakeHiddenVisual());
                if (wasToggleActive)
                {
                    fx.crossingActiveChanged = false;
                    fx.sendControlSync = MakeCrossingModeSyncMessage(
                        0, false, false, static_cast<int64_t>(nowMs), "no_active_peer_display");
                }
                return fx;
            }

            if (m_pendingSwitchHandoff.active)
            {
                bool const expired = (nowMs > m_pendingSwitchHandoff.expiresAtMs);
                bool const invalidState = !m_config.enabled
                    || m_config.role != KvmRole::Controller
                    || !m_peerConnected
                    || m_state != KvmState::Locked;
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

        // 切源跟随移交：本机把显示器切给对端后，若启用了 followFocusOnInputSwitch（或本机归 0 屏 forceHandoff）且已连对端，
        // 立即把键鼠移交至目标/默认独立对端活跃屏中央（不依赖 m_geometry.valid，兼容本机已 0 活跃屏场景）；
        // 若单屏共享瞬间对端尚未上报活跃屏，暂存 3s 待决移交待对端拓扑到达后由 ReconcileActiveTopology 自动补发。
        StateMachineEffects OnLocalSwitchedDisplayToPeer(
            int64_t wallClockMs,
            std::string_view targetDisplayKey = {},
            bool forceHandoff = false,
            uint64_t nowMs = 0)
        {
            StateMachineEffects fx{};
            if (!m_config.enabled) return fx;
            if (!m_config.followFocusOnInputSwitch && !forceHandoff) return fx;
            if (m_config.role == KvmRole::Controlled) return fx; // 被控端严格单向：忽略切源跟随主动移交
            if (m_state != KvmState::Locked || !m_peerConnected) return fx;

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
            m_state = KvmState::CrossedToPeer;
            m_crossingArmedOnRemote = IsEffectiveCrossingOpen();
            m_bounceGuard.Reset();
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
            fx.sendCrossEnter = std::move(enter);
            fx.setLocalCursorLocked = true;
            SetVisual(fx, MakeHiddenVisual());
            return fx;
        }

    private:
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
            m_bounceGuard.Observe(*disp, prevPt, cursorX, cursorY, pushDx, pushDy, nowMs);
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
        bool m_peerConnected{ false };
        PeerProtocol::PeerHostTopology m_localTopology{};
        std::optional<PeerProtocol::PeerHostTopology> m_peerTopology;
        PeerProtocol::SharedPeerLayout m_sharedLayout{};
        ResolvedCrossingGeometry m_geometry{};
        std::vector<ResolvedCrossingGeometry> m_geometries;

        KvmState m_state{ KvmState::Locked };
        uint32_t m_sessionCounter{ 0 };
        uint32_t m_activeSessionId{ 0 };
        bool m_crossingToggleActive{ false };
        bool m_remoteCrossingActive{ false };
        bool m_crossingArmedOnRemote{ false };
        bool m_calibrationFreeCross{ false };
        bool m_peerSoftKvmEnabled{ true };
        bool m_hasAuthoritativeCrossingSync{ false };
        int64_t m_lastCrossingSyncEpochMs{ 0 };
        bool m_remoteSwapCmdCtrl{ true };
        uint64_t m_lastRemoteActivityMs{ 0 };
        uint64_t m_lastRemoteRealInputMs{ 0 };
        uint64_t m_lastOutboundSessionEndMs{ 0 };
        bool m_hasOutboundSessionEnd{ false };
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
        DragSeamHysteresisState m_dragSeamHysteresis{};
        PendingSwitchFocusHandoff m_pendingSwitchHandoff{};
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
