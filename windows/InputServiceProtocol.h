#pragma once

// MiDisplay Input Service (Mission 4) — 零 <windows.h> 依赖的纯标准 C++20 协议、安全校验与状态机核心。
// 可在 macOS (clang++ -std=c++20 -Wall -Wextra -Werror) 与 Windows (MSVC v143 /W4 /std:c++20) 直接编译和单测。
//
// 契约内容：
// 1. 显式小端二进制帧头（20 字节）与全部消息载荷编解码（零 UB、零结构体对齐歧义、严格边界校验）
// 2. 受信任客户端路径安全规范化与比对（防 UNC / .. / trailing dot-space / ADS / 控制字符绕过）
// 3. Windows 桌面名称分类器（Default / Winlogon / Screen-saver / Other / Unknown）
// 4. 零锁零堆分配的 ControllerHookPolicyEngine（自注入豁免、左右独立修饰键追踪、3×Esc 800ms 紧急解锁、Toggle 热键防连发与抬起吞并、全模式键鼠路由）
// 5. DesktopSwitchPolicy（安全桌面回退抑制与锁屏动作裁决）与 ServiceVersionPolicy（服务版本/哈希升级态判定）

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace MiDisplay::InputService
{
    // =========================================================================
    // 1. 协议常量与枚举
    // =========================================================================

    inline constexpr uint32_t kFrameMagic = 0x5344494Du;          // "MIDS"
    inline constexpr uint16_t kProtocolVersion = 2u;
    inline constexpr size_t kFrameHeaderBytes = 20u;
    inline constexpr uint32_t kMaxPayloadBytes = 16u * 1024u;
    inline constexpr uint32_t kMaxInjectOpsPerBatch = 32u;
    inline constexpr uint32_t kMaxHookEventsPerBatch = 32u;
    inline constexpr uint32_t kMaxSeamRects = 16u;
    inline constexpr uint64_t kSelfInjectedExtraInfo = 0x4D494453ULL; // 与 SoftKvm::kSelfInjectedExtraInfo 100% 对齐
    inline constexpr uint32_t kEmergencyEscTapCount = 3u;
    inline constexpr uint64_t kEmergencyEscWindowMs = 800u;

    inline constexpr size_t kClientVersionMaxBytes = 32u;
    inline constexpr size_t kSha256HexBytes = 64u;
    // Phase 3 P0-1 security cutover (§1.2.2): strictly trust ONLY midisplayd.exe.
    // Rejects both midisplay.exe (CLI) and legacy MiDisplay.exe to eliminate NTFS case-insensitive impersonation.
    inline constexpr std::string_view kTrustedClientExeName = "midisplayd.exe";

    // 修饰键掩码（与 SoftKvmProtocol.h 的 kTriggerMod* 100% 对齐）
    inline constexpr uint32_t kModCtrl = 0x01u;
    inline constexpr uint32_t kModAlt = 0x02u;
    inline constexpr uint32_t kModShift = 0x04u;
    inline constexpr uint32_t kModWin = 0x08u;
    inline constexpr uint32_t kModMask = kModCtrl | kModAlt | kModShift | kModWin;

    // 常用 Win32 虚拟键码常量（零 <windows.h> 依赖）
    inline constexpr uint16_t kVkShift = 0x10u;
    inline constexpr uint16_t kVkControl = 0x11u;
    inline constexpr uint16_t kVkMenu = 0x12u;
    inline constexpr uint16_t kVkEscape = 0x1Bu;
    inline constexpr uint16_t kVkLWin = 0x5Bu;
    inline constexpr uint16_t kVkRWin = 0x5Cu;
    inline constexpr uint16_t kVkLShift = 0xA0u;
    inline constexpr uint16_t kVkRShift = 0xA1u;
    inline constexpr uint16_t kVkLControl = 0xA2u;
    inline constexpr uint16_t kVkRControl = 0xA3u;
    inline constexpr uint16_t kVkLMenu = 0xA4u;
    inline constexpr uint16_t kVkRMenu = 0xA5u;

    // HookEvent 键盘与因果标志位（放入 HookEvent::flags，保持 33 字节精确布局不变）
    inline constexpr uint32_t kHookKeyFlagExtended = 1u << 0;
    inline constexpr uint32_t kHookEventFlagAlreadyPassedThrough = 0x80000000u;

    // FrameHeader::flags 对称 KVM v2 策略位与微秒时间戳指示位（保持 UpdateCapturePolicy 29+16*M 载荷长度 100% 不变）
    inline constexpr uint16_t kPolicyFlagSwallowLocalKeysForMerge = 0x0001u;
    inline constexpr uint16_t kPolicyFlagSwallowLocalMouseForPeerLease = 0x0002u;
    inline constexpr uint16_t kPolicyFlagSwallowLocalLeftForDrag = 0x0004u;
    inline constexpr uint16_t kPolicyFlagsMask =
        kPolicyFlagSwallowLocalKeysForMerge
        | kPolicyFlagSwallowLocalMouseForPeerLease
        | kPolicyFlagSwallowLocalLeftForDrag;
    inline constexpr uint16_t kFrameFlagMicrosecondTimestamps = 0x0100u;
    // Only requested on InjectBatch after HelloAck advertises kCapInjectTiming.
    inline constexpr uint16_t kFrameFlagInjectTiming = 0x0200u;
    inline constexpr uint16_t kFrameFlagPipelinedMove = 0x0400u;

    // HookEvent 主键索引约定（兼容 InputHelperRuntime 传入的 1u 与历史单测传入的 0u；Right..Forward 为 2..5）
    inline constexpr uint32_t kHookMouseBtnLeft = 1u;
    inline constexpr bool IsLeftMouseButtonIndex(uint32_t btnIdx) noexcept
    {
        return btnIdx <= kHookMouseBtnLeft;
    }

    // CapabilityFlags 位掩码
    inline constexpr uint32_t kCapInject = 1u << 0;
    inline constexpr uint32_t kCapHookRelay = 1u << 1;
    inline constexpr uint32_t kCapWinlogonDesktop = 1u << 2;
    inline constexpr uint32_t kCapUiAccess = 1u << 3;
    inline constexpr uint32_t kCapToggleHotkey = 1u << 4;
    inline constexpr uint32_t kCapInjectTiming = 1u << 5;

    enum class MessageType : uint16_t
    {
        Hello = 1,
        HelloAck = 2,
        Ping = 3,
        Pong = 4,
        InjectBatch = 5,
        InjectAck = 6,
        UpdateCapturePolicy = 7,
        RequestEmergencyUnlock = 8,
        RequestKeyUpSweep = 9,
        HookEventBatch = 10,
        DesktopChanged = 11,
    };

    enum class ClientRole : uint8_t
    {
        Bidirectional = 0,
        ControlledOnly = 1,
        ControllerOnly = 2,
    };

    enum class DesktopKind : uint8_t
    {
        Unknown = 0,
        Default = 1,
        Winlogon = 2,
        ScreenSaver = 3,
        Other = 4,
    };

    enum class CaptureMode : uint8_t
    {
        Idle = 0,
        CrossingArmed = 1,
        CrossedToPeer = 2,
        CalibrationActive = 3,
        ControlledWatchEsc = 4,
    };

    enum class InjectOpKind : uint8_t
    {
        MoveRelative = 1,
        MoveAbsoluteWarp = 2,
        MouseButton = 3,
        MouseWheel = 4,
        KeyHid = 5,
        KeyUpSweep = 6,
    };

    enum class HookEventKind : uint8_t
    {
        MouseMoveAbs = 1,
        MouseMoveRel = 2,
        MouseButton = 3,
        MouseWheel = 4,
        KeyDown = 5,
        KeyUp = 6,
        ToggleHotkeyTriggered = 7,
        EmergencyEscTriggered = 8,
    };

    enum class ServiceUpdateState : uint8_t
    {
        NotInstalled = 0,
        UpToDate = 1,
        CompatibleUpdateAvailable = 2,
        IncompatibleUpdateRequired = 3,
    };

    inline constexpr bool IsValidMessageType(uint16_t raw) noexcept
    {
        return raw >= static_cast<uint16_t>(MessageType::Hello)
            && raw <= static_cast<uint16_t>(MessageType::DesktopChanged);
    }

    inline constexpr bool IsValidMessageType(MessageType type) noexcept
    {
        return IsValidMessageType(static_cast<uint16_t>(type));
    }

    inline constexpr bool IsValidClientRole(uint8_t raw) noexcept
    {
        return raw <= static_cast<uint8_t>(ClientRole::ControllerOnly);
    }

    inline constexpr bool IsValidDesktopKind(uint8_t raw) noexcept
    {
        return raw <= static_cast<uint8_t>(DesktopKind::Other);
    }

    inline constexpr bool IsValidCaptureMode(uint8_t raw) noexcept
    {
        return raw <= static_cast<uint8_t>(CaptureMode::ControlledWatchEsc);
    }

    inline constexpr bool IsValidInjectOpKind(uint8_t raw) noexcept
    {
        return raw >= static_cast<uint8_t>(InjectOpKind::MoveRelative)
            && raw <= static_cast<uint8_t>(InjectOpKind::KeyUpSweep);
    }

    inline constexpr bool IsValidHookEventKind(uint8_t raw) noexcept
    {
        return raw >= static_cast<uint8_t>(HookEventKind::MouseMoveAbs)
            && raw <= static_cast<uint8_t>(HookEventKind::EmergencyEscTriggered);
    }

    // =========================================================================
    // 2. 基础字节与固定字符串辅助函数（零 UB 显式小端读写）
    // =========================================================================

    inline constexpr char ToAsciiLower(char ch) noexcept
    {
        return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
    }

    inline constexpr char ToAsciiUpper(char ch) noexcept
    {
        return (ch >= 'a' && ch <= 'z') ? static_cast<char>(ch - 'a' + 'A') : ch;
    }

    inline constexpr bool IsAsciiAlpha(char ch) noexcept
    {
        return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z');
    }

    inline constexpr bool AsciiEqualsIgnoreCase(std::string_view a, std::string_view b) noexcept
    {
        if (a.size() != b.size())
        {
            return false;
        }
        for (size_t i = 0; i < a.size(); ++i)
        {
            if (ToAsciiLower(a[i]) != ToAsciiLower(b[i]))
            {
                return false;
            }
        }
        return true;
    }

    inline void CopyFixedString(std::string_view src, std::span<char> dst) noexcept
    {
        if (dst.empty())
        {
            return;
        }
        std::memset(dst.data(), 0, dst.size());
        size_t const copyLen = src.size() < dst.size() ? src.size() : dst.size();
        if (copyLen > 0)
        {
            std::memcpy(dst.data(), src.data(), copyLen);
        }
    }

    inline std::string_view ReadFixedStringView(std::span<const char> src) noexcept
    {
        size_t len = 0;
        while (len < src.size() && src[len] != '\0')
        {
            ++len;
        }
        return std::string_view(src.data(), len);
    }

    inline void WriteLe16(uint8_t* dst, uint16_t v) noexcept
    {
        dst[0] = static_cast<uint8_t>(v & 0xFFu);
        dst[1] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
    }

    inline void WriteLe32(uint8_t* dst, uint32_t v) noexcept
    {
        dst[0] = static_cast<uint8_t>(v & 0xFFu);
        dst[1] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
        dst[2] = static_cast<uint8_t>((v >> 16u) & 0xFFu);
        dst[3] = static_cast<uint8_t>((v >> 24u) & 0xFFu);
    }

    inline void WriteLe64(uint8_t* dst, uint64_t v) noexcept
    {
        for (unsigned i = 0; i < 8u; ++i)
        {
            dst[i] = static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu);
        }
    }

    inline void WriteLeI32(uint8_t* dst, int32_t v) noexcept
    {
        uint32_t u = 0;
        std::memcpy(&u, &v, sizeof(u));
        WriteLe32(dst, u);
    }

    inline uint16_t ReadLe16(uint8_t const* src) noexcept
    {
        return static_cast<uint16_t>(
            static_cast<uint16_t>(src[0])
            | (static_cast<uint16_t>(src[1]) << 8u));
    }

    inline uint32_t ReadLe32(uint8_t const* src) noexcept
    {
        return static_cast<uint32_t>(src[0])
            | (static_cast<uint32_t>(src[1]) << 8u)
            | (static_cast<uint32_t>(src[2]) << 16u)
            | (static_cast<uint32_t>(src[3]) << 24u);
    }

    inline uint64_t ReadLe64(uint8_t const* src) noexcept
    {
        uint64_t v = 0;
        for (unsigned i = 0; i < 8u; ++i)
        {
            v |= (static_cast<uint64_t>(src[i]) << (i * 8u));
        }
        return v;
    }

    inline int32_t ReadLeI32(uint8_t const* src) noexcept
    {
        uint32_t const u = ReadLe32(src);
        int32_t v = 0;
        std::memcpy(&v, &u, sizeof(v));
        return v;
    }

    namespace detail
    {
        class ByteWriter
        {
        public:
            explicit ByteWriter(std::vector<uint8_t>& out) noexcept : out_(out) {}

            void WriteU8(uint8_t v) { out_.push_back(v); }
            void WriteBool(bool v) { out_.push_back(v ? 1u : 0u); }

            void WriteU16(uint16_t v)
            {
                uint8_t buf[2]{};
                WriteLe16(buf, v);
                out_.insert(out_.end(), buf, buf + 2);
            }

            void WriteU32(uint32_t v)
            {
                uint8_t buf[4]{};
                WriteLe32(buf, v);
                out_.insert(out_.end(), buf, buf + 4);
            }

            void WriteI32(int32_t v)
            {
                uint8_t buf[4]{};
                WriteLeI32(buf, v);
                out_.insert(out_.end(), buf, buf + 4);
            }

            void WriteU64(uint64_t v)
            {
                uint8_t buf[8]{};
                WriteLe64(buf, v);
                out_.insert(out_.end(), buf, buf + 8);
            }

            void WriteChars(std::span<const char> chars)
            {
                for (char ch : chars)
                {
                    out_.push_back(static_cast<uint8_t>(ch));
                }
            }

        private:
            std::vector<uint8_t>& out_;
        };

        class ByteReader
        {
        public:
            explicit ByteReader(std::span<const uint8_t> data) noexcept : data_(data) {}

            size_t Remaining() const noexcept { return data_.size() - pos_; }
            bool AtEnd() const noexcept { return pos_ == data_.size(); }

            bool ReadU8(uint8_t& out) noexcept
            {
                if (Remaining() < 1u) return false;
                out = data_[pos_++];
                return true;
            }

            bool ReadBool(bool& out) noexcept
            {
                uint8_t raw = 0;
                if (!ReadU8(raw) || raw > 1u) return false;
                out = (raw != 0u);
                return true;
            }

            bool ReadU16(uint16_t& out) noexcept
            {
                if (Remaining() < 2u) return false;
                out = ReadLe16(data_.data() + pos_);
                pos_ += 2u;
                return true;
            }

            bool ReadU32(uint32_t& out) noexcept
            {
                if (Remaining() < 4u) return false;
                out = ReadLe32(data_.data() + pos_);
                pos_ += 4u;
                return true;
            }

            bool ReadI32(int32_t& out) noexcept
            {
                if (Remaining() < 4u) return false;
                out = ReadLeI32(data_.data() + pos_);
                pos_ += 4u;
                return true;
            }

            bool ReadU64(uint64_t& out) noexcept
            {
                if (Remaining() < 8u) return false;
                out = ReadLe64(data_.data() + pos_);
                pos_ += 8u;
                return true;
            }

            bool ReadChars(std::span<char> out) noexcept
            {
                if (Remaining() < out.size()) return false;
                if (!out.empty())
                {
                    std::memcpy(out.data(), data_.data() + pos_, out.size());
                    pos_ += out.size();
                }
                return true;
            }

        private:
            std::span<const uint8_t> data_;
            size_t pos_{ 0 };
        };
    } // namespace detail

    // =========================================================================
    // 3. 帧头与消息载荷结构体定义
    // =========================================================================

    // 线格式固定 20 字节（显式小端）：
    // [0..3]   magic        (uint32_t = kFrameMagic)
    // [4..5]   version      (uint16_t = kProtocolVersion)
    // [6..7]   type         (uint16_t = MessageType)
    // [8..9]   flags        (uint16_t)
    // [10..11] reserved     (uint16_t = 0)
    // [12..15] seq          (uint32_t)
    // [16..19] payloadBytes (uint32_t <= kMaxPayloadBytes)
    struct FrameHeader
    {
        uint32_t magic{ kFrameMagic };
        uint16_t version{ kProtocolVersion };
        MessageType type{ MessageType::Hello };
        uint16_t flags{ 0 };
        uint16_t reserved{ 0 };
        uint32_t seq{ 0 };
        uint32_t payloadBytes{ 0 };

        bool operator==(FrameHeader const&) const = default;
    };

    struct HelloPayload
    {
        uint32_t clientPid{ 0 };
        std::array<char, kClientVersionMaxBytes> clientVersion{};
        ClientRole role{ ClientRole::Bidirectional };

        bool operator==(HelloPayload const&) const = default;
    };

    struct HelloAckPayload
    {
        uint32_t protocolVersion{ kProtocolVersion };
        uint32_t helperPid{ 0 };
        bool uiAccessActive{ false };
        DesktopKind currentDesktopKind{ DesktopKind::Unknown };
        bool desktopAttached{ false };
        std::array<char, kSha256HexBytes> serviceSha256{};
        uint32_t capabilityFlags{ 0 };

        bool operator==(HelloAckPayload const&) const = default;
    };

    struct PingPayload
    {
        uint64_t timestampMs{ 0 };

        bool operator==(PingPayload const&) const = default;
    };

    struct PongPayload
    {
        uint64_t timestampMs{ 0 };

        bool operator==(PongPayload const&) const = default;
    };

    struct InjectOp
    {
        InjectOpKind kind{ InjectOpKind::MoveRelative };
        int32_t param1{ 0 };
        int32_t param2{ 0 };
        int32_t param3{ 0 };
        uint32_t flags{ 0 };

        bool operator==(InjectOp const&) const = default;
    };

    struct InjectBatchPayload
    {
        uint32_t sessionId{ 0 };
        bool requestCursorSample{ false };
        uint32_t opCount{ 0 };
        std::array<InjectOp, kMaxInjectOpsPerBatch> ops{};

        bool operator==(InjectBatchPayload const&) const = default;
    };

    // Restrict pipelining and cached desktop checks to non-interactive motion.
    // A button, wheel, warp, cursor readback or release sweep remains a barrier.
    inline bool IsRelativeMotionOnly(InjectBatchPayload const& batch) noexcept
    {
        if (!batch.sessionId || batch.requestCursorSample || !batch.opCount || batch.opCount > kMaxInjectOpsPerBatch)
            return false;
        for (uint32_t i = 0; i < batch.opCount; ++i)
        {
            if (batch.ops[i].kind != InjectOpKind::MoveRelative) return false;
        }
        return true;
    }

    // An earlier pure move must never be replayed on a newly active desktop
    // or after a capture-mode change, emergency unlock or release fence.
    inline bool CanExecutePipelineMove(uint64_t queuedEpoch, uint64_t currentEpoch,
                                       DesktopKind kind, bool attached) noexcept
    {
        return queuedEpoch == currentEpoch && kind == DesktopKind::Default && attached;
    }

    // Monotonic microsecond timestamps. desktopUs is the duration of
    // desktop validation. Send timestamps bracket the batch's sends.
    struct InjectTiming
    {
        uint64_t receivedUs{};
        uint64_t dequeuedUs{};
        uint64_t desktopUs{};
        uint64_t sendBeginUs{};
        uint64_t sendEndUs{};
        uint64_t replyUs{};

        bool operator==(InjectTiming const&) const = default;
    };

    struct InjectAckPayload
    {
        uint32_t seq{ 0 };
        int32_t cursorX{ 0 };
        int32_t cursorY{ 0 };
        bool cursorOk{ false };
        DesktopKind desktopKind{ DesktopKind::Unknown };
        bool desktopAttached{ false };
        uint32_t sendOkCount{ 0 };
        uint32_t sendFailCount{ 0 };
        uint32_t maxSendUs{ 0 };
        InjectTiming timing{};

        bool operator==(InjectAckPayload const&) const = default;
    };

    struct RectI32
    {
        int32_t left{ 0 };
        int32_t top{ 0 };
        int32_t right{ 0 };
        int32_t bottom{ 0 };

        bool operator==(RectI32 const&) const = default;
    };

    struct UpdateCapturePolicyPayload
    {
        CaptureMode mode{ CaptureMode::Idle };
        bool hookRelayEnabled{ false };
        uint16_t toggleVk{ 0 };
        uint32_t toggleModifiersMask{ 0 };
        bool clipEnabled{ false };
        RectI32 clipRect{};
        uint32_t seamRectCount{ 0 };
        std::array<RectI32, kMaxSeamRects> seamRects{};

        bool operator==(UpdateCapturePolicyPayload const&) const = default;
    };

    struct RequestEmergencyUnlockPayload
    {
        uint32_t sessionId{ 0 };

        bool operator==(RequestEmergencyUnlockPayload const&) const = default;
    };

    struct RequestKeyUpSweepPayload
    {
        uint32_t sessionId{ 0 };

        bool operator==(RequestKeyUpSweepPayload const&) const = default;
    };

    // HookEvent 字段语义约定：
    // - MouseMoveAbs / MouseMoveRel / MouseButton / MouseWheel:
    //     x, y = 屏幕坐标; dx, dy = 增量或滚轮水平/垂直量; code = 按键/滚轮码; flags = 标志位
    // - KeyDown / KeyUp:
    //     code = Win32 VK; dx = hardware scanCode; flags = kHookKeyFlagExtended 等标志位
    // - ToggleHotkeyTriggered:
    //     code = toggleVk; flags = 触发时的 ActiveModifiersMask()
    // - EmergencyEscTriggered:
    //     code = kVkEscape (0x1B)
    struct HookEvent
    {
        HookEventKind kind{ HookEventKind::MouseMoveAbs };
        int32_t x{ 0 };
        int32_t y{ 0 };
        int32_t dx{ 0 };
        int32_t dy{ 0 };
        uint32_t code{ 0 };
        uint32_t flags{ 0 };
        uint64_t timestampMs{ 0 };

        bool operator==(HookEvent const&) const = default;
    };

    struct HookEventBatchPayload
    {
        uint32_t eventCount{ 0 };
        std::array<HookEvent, kMaxHookEventsPerBatch> events{};

        bool operator==(HookEventBatchPayload const&) const = default;
    };

    struct DesktopChangedPayload
    {
        DesktopKind desktopKind{ DesktopKind::Unknown };
        bool desktopAttached{ false };
        bool sessionLocked{ false };

        bool operator==(DesktopChangedPayload const&) const = default;
    };

    // =========================================================================
    // 4. 帧与载荷显式小端编解码
    // =========================================================================

    inline bool EncodeFrame(
        MessageType type,
        uint32_t seq,
        std::span<const uint8_t> payload,
        std::vector<uint8_t>& outFrame,
        uint16_t flags = 0)
    {
        outFrame.clear();
        if (!IsValidMessageType(type) || payload.size() > kMaxPayloadBytes)
        {
            return false;
        }
        outFrame.reserve(kFrameHeaderBytes + payload.size());
        detail::ByteWriter w(outFrame);
        w.WriteU32(kFrameMagic);
        w.WriteU16(kProtocolVersion);
        w.WriteU16(static_cast<uint16_t>(type));
        w.WriteU16(flags);
        w.WriteU16(0u);
        w.WriteU32(seq);
        w.WriteU32(static_cast<uint32_t>(payload.size()));
        if (!payload.empty())
        {
            outFrame.insert(outFrame.end(), payload.begin(), payload.end());
        }
        return true;
    }

    inline bool DecodeFrameHeader(
        std::span<const uint8_t> bytes,
        FrameHeader& outHeader,
        bool requireCurrentVersion = true) noexcept
    {
        outHeader = {};
        if (bytes.size() < kFrameHeaderBytes)
        {
            return false;
        }
        detail::ByteReader r(bytes);
        uint32_t magic = 0;
        uint16_t version = 0;
        uint16_t rawType = 0;
        uint16_t flags = 0;
        uint16_t reserved = 0;
        uint32_t seq = 0;
        uint32_t payloadBytes = 0;
        if (!r.ReadU32(magic)
            || !r.ReadU16(version)
            || !r.ReadU16(rawType)
            || !r.ReadU16(flags)
            || !r.ReadU16(reserved)
            || !r.ReadU32(seq)
            || !r.ReadU32(payloadBytes))
        {
            return false;
        }
        if (magic != kFrameMagic)
        {
            return false;
        }
        if (version == 0u || (requireCurrentVersion && version != kProtocolVersion))
        {
            return false;
        }
        if (!IsValidMessageType(rawType))
        {
            return false;
        }
        if (payloadBytes > kMaxPayloadBytes)
        {
            return false;
        }
        outHeader.magic = magic;
        outHeader.version = version;
        outHeader.type = static_cast<MessageType>(rawType);
        outHeader.flags = flags;
        outHeader.reserved = reserved;
        outHeader.seq = seq;
        outHeader.payloadBytes = payloadBytes;
        return true;
    }

    inline bool DecodeFrame(
        std::span<const uint8_t> frameBytes,
        FrameHeader& outHeader,
        std::span<const uint8_t>& outPayload,
        bool requireCurrentVersion = true) noexcept
    {
        outPayload = {};
        if (!DecodeFrameHeader(frameBytes, outHeader, requireCurrentVersion))
        {
            return false;
        }
        size_t const totalBytes = kFrameHeaderBytes + static_cast<size_t>(outHeader.payloadBytes);
        if (frameBytes.size() != totalBytes)
        {
            return false;
        }
        outPayload = frameBytes.subspan(kFrameHeaderBytes, outHeader.payloadBytes);
        return true;
    }

    inline bool EncodeHello(HelloPayload const& payload, std::vector<uint8_t>& out)
    {
        out.clear();
        if (!IsValidClientRole(static_cast<uint8_t>(payload.role)))
        {
            return false;
        }
        out.reserve(4u + kClientVersionMaxBytes + 1u);
        detail::ByteWriter w(out);
        w.WriteU32(payload.clientPid);
        w.WriteChars(payload.clientVersion);
        w.WriteU8(static_cast<uint8_t>(payload.role));
        return true;
    }

    inline bool DecodeHello(std::span<const uint8_t> bytes, HelloPayload& out) noexcept
    {
        out = {};
        detail::ByteReader r(bytes);
        uint8_t rawRole = 0;
        if (!r.ReadU32(out.clientPid)
            || !r.ReadChars(out.clientVersion)
            || !r.ReadU8(rawRole)
            || !r.AtEnd()
            || !IsValidClientRole(rawRole))
        {
            out = {};
            return false;
        }
        out.role = static_cast<ClientRole>(rawRole);
        return true;
    }

    inline bool EncodeHelloAck(HelloAckPayload const& payload, std::vector<uint8_t>& out)
    {
        out.clear();
        if (!IsValidDesktopKind(static_cast<uint8_t>(payload.currentDesktopKind)))
        {
            return false;
        }
        out.reserve(4u + 4u + 1u + 1u + 1u + kSha256HexBytes + 4u);
        detail::ByteWriter w(out);
        w.WriteU32(payload.protocolVersion);
        w.WriteU32(payload.helperPid);
        w.WriteBool(payload.uiAccessActive);
        w.WriteU8(static_cast<uint8_t>(payload.currentDesktopKind));
        w.WriteBool(payload.desktopAttached);
        w.WriteChars(payload.serviceSha256);
        w.WriteU32(payload.capabilityFlags);
        return true;
    }

    inline bool DecodeHelloAck(std::span<const uint8_t> bytes, HelloAckPayload& out) noexcept
    {
        out = {};
        detail::ByteReader r(bytes);
        uint8_t rawDesktop = 0;
        if (!r.ReadU32(out.protocolVersion)
            || !r.ReadU32(out.helperPid)
            || !r.ReadBool(out.uiAccessActive)
            || !r.ReadU8(rawDesktop)
            || !r.ReadBool(out.desktopAttached)
            || !r.ReadChars(out.serviceSha256)
            || !r.ReadU32(out.capabilityFlags)
            || !r.AtEnd()
            || !IsValidDesktopKind(rawDesktop))
        {
            out = {};
            return false;
        }
        out.currentDesktopKind = static_cast<DesktopKind>(rawDesktop);
        return true;
    }

    inline bool EncodePing(PingPayload const& payload, std::vector<uint8_t>& out)
    {
        out.clear();
        out.reserve(8u);
        detail::ByteWriter w(out);
        w.WriteU64(payload.timestampMs);
        return true;
    }

    inline bool DecodePing(std::span<const uint8_t> bytes, PingPayload& out) noexcept
    {
        out = {};
        detail::ByteReader r(bytes);
        if (!r.ReadU64(out.timestampMs) || !r.AtEnd())
        {
            out = {};
            return false;
        }
        return true;
    }

    inline bool EncodePong(PongPayload const& payload, std::vector<uint8_t>& out)
    {
        out.clear();
        out.reserve(8u);
        detail::ByteWriter w(out);
        w.WriteU64(payload.timestampMs);
        return true;
    }

    inline bool DecodePong(std::span<const uint8_t> bytes, PongPayload& out) noexcept
    {
        out = {};
        detail::ByteReader r(bytes);
        if (!r.ReadU64(out.timestampMs) || !r.AtEnd())
        {
            out = {};
            return false;
        }
        return true;
    }

    inline bool EncodeInjectBatch(InjectBatchPayload const& payload, std::vector<uint8_t>& out)
    {
        out.clear();
        if (payload.opCount > kMaxInjectOpsPerBatch)
        {
            return false;
        }
        for (uint32_t i = 0; i < payload.opCount; ++i)
        {
            if (!IsValidInjectOpKind(static_cast<uint8_t>(payload.ops[i].kind)))
            {
                return false;
            }
        }
        out.reserve(9u + static_cast<size_t>(payload.opCount) * 17u);
        detail::ByteWriter w(out);
        w.WriteU32(payload.sessionId);
        w.WriteBool(payload.requestCursorSample);
        w.WriteU32(payload.opCount);
        for (uint32_t i = 0; i < payload.opCount; ++i)
        {
            auto const& op = payload.ops[i];
            w.WriteU8(static_cast<uint8_t>(op.kind));
            w.WriteI32(op.param1);
            w.WriteI32(op.param2);
            w.WriteI32(op.param3);
            w.WriteU32(op.flags);
        }
        return true;
    }

    inline bool DecodeInjectBatch(std::span<const uint8_t> bytes, InjectBatchPayload& out) noexcept
    {
        out = {};
        detail::ByteReader r(bytes);
        if (!r.ReadU32(out.sessionId)
            || !r.ReadBool(out.requestCursorSample)
            || !r.ReadU32(out.opCount)
            || out.opCount > kMaxInjectOpsPerBatch)
        {
            out = {};
            return false;
        }
        for (uint32_t i = 0; i < out.opCount; ++i)
        {
            uint8_t rawKind = 0;
            auto& op = out.ops[i];
            if (!r.ReadU8(rawKind)
                || !IsValidInjectOpKind(rawKind)
                || !r.ReadI32(op.param1)
                || !r.ReadI32(op.param2)
                || !r.ReadI32(op.param3)
                || !r.ReadU32(op.flags))
            {
                out = {};
                return false;
            }
            op.kind = static_cast<InjectOpKind>(rawKind);
        }
        if (!r.AtEnd())
        {
            out = {};
            return false;
        }
        return true;
    }

    inline bool EncodeInjectAck(InjectAckPayload const& payload, std::vector<uint8_t>& out)
    {
        out.clear();
        if (!IsValidDesktopKind(static_cast<uint8_t>(payload.desktopKind)))
        {
            return false;
        }
        out.reserve(payload.timing.receivedUs ? 75u : 27u);
        detail::ByteWriter w(out);
        w.WriteU32(payload.seq);
        w.WriteI32(payload.cursorX);
        w.WriteI32(payload.cursorY);
        w.WriteBool(payload.cursorOk);
        w.WriteU8(static_cast<uint8_t>(payload.desktopKind));
        w.WriteBool(payload.desktopAttached);
        w.WriteU32(payload.sendOkCount);
        w.WriteU32(payload.sendFailCount);
        w.WriteU32(payload.maxSendUs);
        if (payload.timing.receivedUs)
        {
            auto const& t = payload.timing;
            w.WriteU64(t.receivedUs);
            w.WriteU64(t.dequeuedUs);
            w.WriteU64(t.desktopUs);
            w.WriteU64(t.sendBeginUs);
            w.WriteU64(t.sendEndUs);
            w.WriteU64(t.replyUs);
        }
        return true;
    }

    inline bool DecodeInjectAck(std::span<const uint8_t> bytes, InjectAckPayload& out) noexcept
    {
        out = {};
        detail::ByteReader r(bytes);
        uint8_t rawDesktop = 0;
        if (!r.ReadU32(out.seq)
            || !r.ReadI32(out.cursorX)
            || !r.ReadI32(out.cursorY)
            || !r.ReadBool(out.cursorOk)
            || !r.ReadU8(rawDesktop)
            || !IsValidDesktopKind(rawDesktop)
            || !r.ReadBool(out.desktopAttached)
            || !r.ReadU32(out.sendOkCount)
            || !r.ReadU32(out.sendFailCount)
            || !r.ReadU32(out.maxSendUs))
        {
            out = {};
            return false;
        }
        auto& t = out.timing;
        if (!r.AtEnd() && (!r.ReadU64(t.receivedUs) || !t.receivedUs
            || !r.ReadU64(t.dequeuedUs) || !r.ReadU64(t.desktopUs)
            || !r.ReadU64(t.sendBeginUs) || !r.ReadU64(t.sendEndUs)
            || !r.ReadU64(t.replyUs) || !r.AtEnd()))
        {
            out = {};
            return false;
        }
        out.desktopKind = static_cast<DesktopKind>(rawDesktop);
        return true;
    }

    inline bool EncodeUpdateCapturePolicy(UpdateCapturePolicyPayload const& payload, std::vector<uint8_t>& out)
    {
        out.clear();
        if (!IsValidCaptureMode(static_cast<uint8_t>(payload.mode))
            || payload.seamRectCount > kMaxSeamRects)
        {
            return false;
        }
        out.reserve(29u + static_cast<size_t>(payload.seamRectCount) * 16u);
        detail::ByteWriter w(out);
        w.WriteU8(static_cast<uint8_t>(payload.mode));
        w.WriteBool(payload.hookRelayEnabled);
        w.WriteU16(payload.toggleVk);
        w.WriteU32(payload.toggleModifiersMask);
        w.WriteBool(payload.clipEnabled);
        w.WriteI32(payload.clipRect.left);
        w.WriteI32(payload.clipRect.top);
        w.WriteI32(payload.clipRect.right);
        w.WriteI32(payload.clipRect.bottom);
        w.WriteU32(payload.seamRectCount);
        for (uint32_t i = 0; i < payload.seamRectCount; ++i)
        {
            auto const& rc = payload.seamRects[i];
            w.WriteI32(rc.left);
            w.WriteI32(rc.top);
            w.WriteI32(rc.right);
            w.WriteI32(rc.bottom);
        }
        return true;
    }

    inline bool DecodeUpdateCapturePolicy(
        std::span<const uint8_t> bytes,
        UpdateCapturePolicyPayload& out) noexcept
    {
        out = {};
        detail::ByteReader r(bytes);
        uint8_t rawMode = 0;
        if (!r.ReadU8(rawMode)
            || !IsValidCaptureMode(rawMode)
            || !r.ReadBool(out.hookRelayEnabled)
            || !r.ReadU16(out.toggleVk)
            || !r.ReadU32(out.toggleModifiersMask)
            || !r.ReadBool(out.clipEnabled)
            || !r.ReadI32(out.clipRect.left)
            || !r.ReadI32(out.clipRect.top)
            || !r.ReadI32(out.clipRect.right)
            || !r.ReadI32(out.clipRect.bottom)
            || !r.ReadU32(out.seamRectCount)
            || out.seamRectCount > kMaxSeamRects)
        {
            out = {};
            return false;
        }
        out.mode = static_cast<CaptureMode>(rawMode);
        for (uint32_t i = 0; i < out.seamRectCount; ++i)
        {
            auto& rc = out.seamRects[i];
            if (!r.ReadI32(rc.left)
                || !r.ReadI32(rc.top)
                || !r.ReadI32(rc.right)
                || !r.ReadI32(rc.bottom))
            {
                out = {};
                return false;
            }
        }
        if (!r.AtEnd())
        {
            out = {};
            return false;
        }
        return true;
    }

    inline bool EncodeRequestEmergencyUnlock(
        RequestEmergencyUnlockPayload const& payload,
        std::vector<uint8_t>& out)
    {
        out.clear();
        out.reserve(4u);
        detail::ByteWriter w(out);
        w.WriteU32(payload.sessionId);
        return true;
    }

    inline bool DecodeRequestEmergencyUnlock(
        std::span<const uint8_t> bytes,
        RequestEmergencyUnlockPayload& out) noexcept
    {
        out = {};
        if (bytes.empty())
        {
            return true;
        }
        detail::ByteReader r(bytes);
        if (!r.ReadU32(out.sessionId) || !r.AtEnd())
        {
            out = {};
            return false;
        }
        return true;
    }

    inline bool EncodeRequestKeyUpSweep(
        RequestKeyUpSweepPayload const& payload,
        std::vector<uint8_t>& out)
    {
        out.clear();
        out.reserve(4u);
        detail::ByteWriter w(out);
        w.WriteU32(payload.sessionId);
        return true;
    }

    inline bool DecodeRequestKeyUpSweep(
        std::span<const uint8_t> bytes,
        RequestKeyUpSweepPayload& out) noexcept
    {
        out = {};
        if (bytes.empty())
        {
            return true;
        }
        detail::ByteReader r(bytes);
        if (!r.ReadU32(out.sessionId) || !r.AtEnd())
        {
            out = {};
            return false;
        }
        return true;
    }

    inline bool EncodeHookEventBatch(HookEventBatchPayload const& payload, std::vector<uint8_t>& out)
    {
        out.clear();
        if (payload.eventCount > kMaxHookEventsPerBatch)
        {
            return false;
        }
        for (uint32_t i = 0; i < payload.eventCount; ++i)
        {
            if (!IsValidHookEventKind(static_cast<uint8_t>(payload.events[i].kind)))
            {
                return false;
            }
        }
        out.reserve(4u + static_cast<size_t>(payload.eventCount) * 33u);
        detail::ByteWriter w(out);
        w.WriteU32(payload.eventCount);
        for (uint32_t i = 0; i < payload.eventCount; ++i)
        {
            auto const& ev = payload.events[i];
            w.WriteU8(static_cast<uint8_t>(ev.kind));
            w.WriteI32(ev.x);
            w.WriteI32(ev.y);
            w.WriteI32(ev.dx);
            w.WriteI32(ev.dy);
            w.WriteU32(ev.code);
            w.WriteU32(ev.flags);
            w.WriteU64(ev.timestampMs);
        }
        return true;
    }

    inline bool DecodeHookEventBatch(std::span<const uint8_t> bytes, HookEventBatchPayload& out) noexcept
    {
        out = {};
        detail::ByteReader r(bytes);
        if (!r.ReadU32(out.eventCount) || out.eventCount > kMaxHookEventsPerBatch)
        {
            out = {};
            return false;
        }
        for (uint32_t i = 0; i < out.eventCount; ++i)
        {
            uint8_t rawKind = 0;
            auto& ev = out.events[i];
            if (!r.ReadU8(rawKind)
                || !IsValidHookEventKind(rawKind)
                || !r.ReadI32(ev.x)
                || !r.ReadI32(ev.y)
                || !r.ReadI32(ev.dx)
                || !r.ReadI32(ev.dy)
                || !r.ReadU32(ev.code)
                || !r.ReadU32(ev.flags)
                || !r.ReadU64(ev.timestampMs))
            {
                out = {};
                return false;
            }
            ev.kind = static_cast<HookEventKind>(rawKind);
        }
        if (!r.AtEnd())
        {
            out = {};
            return false;
        }
        return true;
    }

    inline bool EncodeDesktopChanged(DesktopChangedPayload const& payload, std::vector<uint8_t>& out)
    {
        out.clear();
        if (!IsValidDesktopKind(static_cast<uint8_t>(payload.desktopKind)))
        {
            return false;
        }
        out.reserve(3u);
        detail::ByteWriter w(out);
        w.WriteU8(static_cast<uint8_t>(payload.desktopKind));
        w.WriteBool(payload.desktopAttached);
        w.WriteBool(payload.sessionLocked);
        return true;
    }

    inline bool DecodeDesktopChanged(std::span<const uint8_t> bytes, DesktopChangedPayload& out) noexcept
    {
        out = {};
        detail::ByteReader r(bytes);
        uint8_t rawDesktop = 0;
        if (!r.ReadU8(rawDesktop)
            || !IsValidDesktopKind(rawDesktop)
            || !r.ReadBool(out.desktopAttached)
            || !r.ReadBool(out.sessionLocked)
            || !r.AtEnd())
        {
            out = {};
            return false;
        }
        out.desktopKind = static_cast<DesktopKind>(rawDesktop);
        return true;
    }

    // =========================================================================
    // 5. 受信任客户端路径规范化与安全比对
    // =========================================================================

    inline bool NormalizeTrustedClientPath(std::string_view input, std::string& outNormalized)
    {
        outNormalized.clear();
        if (input.empty())
        {
            return false;
        }

        // 拒绝 NUL 与一切 ASCII 控制字符
        for (char ch : input)
        {
            auto const uc = static_cast<unsigned char>(ch);
            if (uc < 0x20u || uc == 0x7Fu)
            {
                return false;
            }
        }

        std::string_view rest = input;
        // 剥离 \\?\ 前缀（明确拒绝 \\?\UNC\...、\\.\... 以及普通 UNC \\server\...）
        if (rest.size() >= 4u
            && rest[0] == '\\' && rest[1] == '\\' && rest[2] == '?' && rest[3] == '\\')
        {
            rest.remove_prefix(4u);
            if (rest.size() >= 4u
                && AsciiEqualsIgnoreCase(rest.substr(0, 3), "UNC")
                && (rest[3] == '\\' || rest[3] == '/'))
            {
                return false;
            }
        }
        else if (rest.size() >= 2u
            && (rest[0] == '\\' || rest[0] == '/')
            && (rest[1] == '\\' || rest[1] == '/'))
        {
            // 普通 UNC (\\server\share\...) 或设备命名空间 (\\.\...) 一律拒绝
            return false;
        }

        // 必须为驱动器绝对路径：[A-Za-z]:\ 或 [A-Za-z]:/
        if (rest.size() < 3u
            || !IsAsciiAlpha(rest[0])
            || rest[1] != ':'
            || (rest[2] != '\\' && rest[2] != '/'))
        {
            return false;
        }

        char const driveUpper = ToAsciiUpper(rest[0]);
        std::string_view tail = rest.substr(3u);

        // 统一 '/' -> '\' 并折叠连续 '\'
        // 先检查末尾不能以分隔符结束（必须是文件路径，不能是目录或空尾段）
        if (tail.empty() || tail.back() == '\\' || tail.back() == '/')
        {
            return false;
        }

        std::string folded;
        folded.reserve(tail.size());
        bool prevSep = false;
        for (char ch : tail)
        {
            if (ch == '\\' || ch == '/')
            {
                if (!prevSep)
                {
                    folded.push_back('\\');
                    prevSep = true;
                }
            }
            else
            {
                folded.push_back(ch);
                prevSep = false;
            }
        }

        // 如果开头还有折叠来的 '\'（来自原路径 C:\\foo），剥除前导分隔符
        std::string_view sv(folded);
        while (!sv.empty() && sv.front() == '\\')
        {
            sv.remove_prefix(1u);
        }
        if (sv.empty() || sv.back() == '\\')
        {
            return false;
        }

        // 逐段校验
        std::string result;
        result.reserve(3u + sv.size());
        result.push_back(driveUpper);
        result.push_back(':');

        std::string_view lastSegment;
        size_t pos = 0;
        while (pos <= sv.size())
        {
            size_t const nextSep = sv.find('\\', pos);
            std::string_view const seg = (nextSep == std::string_view::npos)
                ? sv.substr(pos)
                : sv.substr(pos, nextSep - pos);

            // 拒绝空段、"."、".."
            if (seg.empty() || seg == "." || seg == "..")
            {
                return false;
            }
            // 拒绝段末尾带 '.' 或空格（Windows 路径截断绕过）
            if (seg.back() == '.' || seg.back() == ' ')
            {
                return false;
            }
            // 拒绝段内包含 ':'（防 NTFS ADS 如 midisplayd.exe:stream）及非法路径字符
            for (char ch : seg)
            {
                if (ch == ':' || ch == '<' || ch == '>' || ch == '"' || ch == '|' || ch == '?' || ch == '*')
                {
                    return false;
                }
            }

            result.push_back('\\');
            result.append(seg);
            lastSegment = seg;

            if (nextSep == std::string_view::npos)
            {
                break;
            }
            pos = nextSep + 1u;
        }

        // 最终文件名必须忽略大小写精确等于 midisplayd.exe（严格拒绝 MiDisplay.exe 与 midisplay.exe）
        if (!AsciiEqualsIgnoreCase(lastSegment, kTrustedClientExeName))
        {
            return false;
        }

        outNormalized = std::move(result);
        return true;
    }

    inline bool NormalizeAndMatchTrustedClientPath(
        std::string_view candidateUtf8,
        std::string_view trustedUtf8)
    {
        std::string normCandidate;
        std::string normTrusted;
        if (!NormalizeTrustedClientPath(candidateUtf8, normCandidate)
            || !NormalizeTrustedClientPath(trustedUtf8, normTrusted))
        {
            return false;
        }
        return AsciiEqualsIgnoreCase(normCandidate, normTrusted);
    }

    // =========================================================================
    // 6. 桌面名称分类器
    // =========================================================================

    inline constexpr DesktopKind ClassifyDesktopName(std::string_view desktopNameUtf8) noexcept
    {
        if (desktopNameUtf8.empty())
        {
            return DesktopKind::Unknown;
        }
        if (AsciiEqualsIgnoreCase(desktopNameUtf8, "Default"))
        {
            return DesktopKind::Default;
        }
        if (AsciiEqualsIgnoreCase(desktopNameUtf8, "Winlogon"))
        {
            return DesktopKind::Winlogon;
        }
        if (AsciiEqualsIgnoreCase(desktopNameUtf8, "Screen-saver")
            || AsciiEqualsIgnoreCase(desktopNameUtf8, "ScreenSaver"))
        {
            return DesktopKind::ScreenSaver;
        }
        return DesktopKind::Other;
    }

    // =========================================================================
    // 7. ControllerHookPolicyEngine（零锁、零动态分配，< 2 us）
    // =========================================================================

    struct RawMouseInput
    {
        HookEventKind kind{ HookEventKind::MouseMoveAbs };
        int32_t x{ 0 };
        int32_t y{ 0 };
        int32_t dx{ 0 };
        int32_t dy{ 0 };
        uint32_t buttonOrWheel{ 0 };
        uint32_t flags{ 0 };
        uint64_t extraInfo{ 0 };
        uint64_t timestampMs{ 0 };
        bool isInjected{ false };
    };

    struct RawKeyInput
    {
        uint16_t vk{ 0 };
        uint16_t scanCode{ 0 };
        bool isKeyDown{ false };
        bool isExtended{ false };
        uint64_t extraInfo{ 0 };
        uint64_t timestampMs{ 0 };
        bool isInjected{ false };
    };

    struct HookDecision
    {
        bool consume{ false };
        bool emitEvent{ false };
        bool requestLocalUnclip{ false };
        HookEvent event{};

        bool operator==(HookDecision const&) const = default;
    };

    class ControllerHookPolicyEngine
    {
    public:
        void ApplyPolicy(UpdateCapturePolicyPayload const& policy, uint16_t policyFlags = 0u) noexcept
        {
            bool const toggleKeyChanged = (policy.toggleVk != policy_.toggleVk);
            CaptureMode const prevMode = mode_;
            policy_ = policy;
            policyFlags_ = policyFlags;
            mode_ = IsValidCaptureMode(static_cast<uint8_t>(policy.mode))
                ? policy.mode
                : CaptureMode::Idle;
            clipEnabled_ = policy.clipEnabled;

            if (prevMode != CaptureMode::CrossedToPeer || mode_ != CaptureMode::CrossedToPeer)
            {
                ClearEscTracker();
            }
            if (toggleKeyChanged)
            {
                toggleKeyDownConsumed_ = false;
                toggleKeyHeld_ = false;
            }
        }

        void SetPolicyFlags(uint16_t policyFlags) noexcept
        {
            policyFlags_ = policyFlags;
        }

        uint16_t PolicyFlags() const noexcept { return policyFlags_; }
        bool SwallowLocalKeysForMerge() const noexcept
        {
            return (policyFlags_ & kPolicyFlagSwallowLocalKeysForMerge) != 0u;
        }
        bool SwallowLocalMouseForPeerLease() const noexcept
        {
            return (policyFlags_ & kPolicyFlagSwallowLocalMouseForPeerLease) != 0u;
        }
        bool SwallowLocalLeftForDrag() const noexcept
        {
            return (policyFlags_ & kPolicyFlagSwallowLocalLeftForDrag) != 0u;
        }
        bool UsesMicrosecondTimestamps() const noexcept
        {
            return (policyFlags_ & kFrameFlagMicrosecondTimestamps) != 0u;
        }

        void ResetToIdle() noexcept
        {
            mode_ = CaptureMode::Idle;
            policy_.mode = CaptureMode::Idle;
            policyFlags_ = 0u;
            clipEnabled_ = false;
            policy_.clipEnabled = false;
            ClearModifiers();
            ClearEscTracker();
            toggleKeyDownConsumed_ = false;
            toggleKeyHeld_ = false;
            keyPassedLocal_.fill(false);
            keyConsumedRemote_.fill(false);
            keyConsumedForMerge_.fill(false);
            btnPassedLocal_.fill(false);
            btnConsumedRemote_.fill(false);
        }

        HookDecision OnMouse(RawMouseInput const& input) noexcept
        {
            HookDecision decision{};
            // 真值表行 1：0x4D494453ULL ("MIDS") 自注入零锁短路放行
            if (input.extraInfo == kSelfInjectedExtraInfo)
            {
                return decision;
            }

            bool const swallowForPeerLease = SwallowLocalMouseForPeerLease();
            bool const isMouseMove = (input.kind == HookEventKind::MouseMoveAbs
                || input.kind == HookEventKind::MouseMoveRel);
            // 防残留 SetCursorPos (LLMHF_INJECTED == 1 && dwExtraInfo == 0) 误触发物理状态跳变或自抢占
            bool const isResidualSetCursorPos = input.isInjected && input.extraInfo == 0ULL && isMouseMove;
            if (isResidualSetCursorPos)
            {
                if (swallowForPeerLease && mode_ != CaptureMode::Idle)
                {
                    decision.consume = true;
                }
                decision.emitEvent = false;
                return decision;
            }

            bool const isMouseBtn = (input.kind == HookEventKind::MouseButton);
            bool const isBtnDown = isMouseBtn && ((input.flags & 1u) != 0u);
            uint32_t const btnIdx = input.buttonOrWheel;
            bool const validBtn = isMouseBtn && btnIdx < btnPassedLocal_.size();

            switch (mode_)
            {
            case CaptureMode::CrossedToPeer:
                // 真值表行 4：PooledRemoteFocus 吞掉本地物理/宏鼠标，仅在非对端持锁时发包
                if (validBtn)
                {
                    if (isBtnDown)
                    {
                        btnConsumedRemote_[btnIdx] = true;
                        decision.consume = true;
                    }
                    else if (btnPassedLocal_[btnIdx])
                    {
                        btnPassedLocal_[btnIdx] = false;
                        if (SwallowLocalLeftForDrag() && IsLeftMouseButtonIndex(btnIdx))
                        {
                            // 跨屏携文件拖出：吞掉物理 LMB_UP 防止本机 Explorer 在停泊点误投，同时保持上报触发 OnPhysicalLeftUpWhileCrossed
                            btnConsumedRemote_[btnIdx] = false;
                            decision.consume = true;
                        }
                        else
                        {
                            // 普通跨屏窗口拖拽松手：放行配对 Up 还给本机 OS，避免窗口拖拽/框选卡死
                            decision.consume = false;
                        }
                    }
                    else
                    {
                        btnConsumedRemote_[btnIdx] = false;
                        decision.consume = true;
                    }
                }
                else
                {
                    decision.consume = true;
                }
                if (!swallowForPeerLease
                    || (validBtn && !isBtnDown && IsLeftMouseButtonIndex(btnIdx) && SwallowLocalLeftForDrag()))
                {
                    decision.emitEvent = true;
                    decision.event = MakeMouseEvent(input);
                }
                break;

            case CaptureMode::CrossingArmed:
                // B1 / B1-late（必须在 swallowForPeerLease 之前判定，防止返屏 50ms returnWarpFence 误丢 LMB_UP）：
                if (validBtn && IsLeftMouseButtonIndex(btnIdx) && SwallowLocalLeftForDrag())
                {
                    if (!isBtnDown)
                    {
                        btnPassedLocal_[btnIdx] = false;
                        btnConsumedRemote_[btnIdx] = false;
                        decision.consume = true;
                        decision.emitEvent = true;
                        decision.event = MakeMouseEvent(input);
                        return decision;
                    }
                    btnPassedLocal_[btnIdx] = false;
                    decision.consume = true;
                    decision.emitEvent = false;
                    return decision;
                }
                if (validBtn && !isBtnDown && btnConsumedRemote_[btnIdx])
                {
                    btnPassedLocal_[btnIdx] = false;
                    btnConsumedRemote_[btnIdx] = false;
                    decision.consume = true;
                    if (IsLeftMouseButtonIndex(btnIdx))
                    {
                        decision.emitEvent = true;
                        decision.event = MakeMouseEvent(input);
                    }
                    else
                    {
                        decision.emitEvent = false;
                    }
                    return decision;
                }

                // 真值表行 2：PooledLocalFocus 且对端鼠标持锁（kPolicyFlagSwallowLocalMouseForPeerLease）-> return 1 100% 吞掉物理鼠及第三方注入鼠
                if (swallowForPeerLease)
                {
                    if (validBtn && !isBtnDown && btnPassedLocal_[btnIdx])
                    {
                        btnPassedLocal_[btnIdx] = false;
                        decision.consume = false;
                        decision.emitEvent = false;
                        return decision;
                    }
                    decision.consume = true;
                    decision.emitEvent = false;
                    return decision;
                }

                // 真值表行 3：空闲或本机持锁 -> 放行本机物理鼠与第三方驱动宏并上报引擎
                if (validBtn)
                {
                    if (isBtnDown)
                    {
                        btnPassedLocal_[btnIdx] = true;
                        decision.consume = false;
                    }
                    else
                    {
                        btnPassedLocal_[btnIdx] = false;
                        decision.consume = false;
                    }
                }
                else
                {
                    decision.consume = false;
                }
                decision.emitEvent = true;
                decision.event = MakeMouseEvent(input);
                break;

            case CaptureMode::CalibrationActive:
                // 真值表行 2：对端鼠标持锁（kPolicyFlagSwallowLocalMouseForPeerLease）-> return 1 100% 吞掉物理鼠及第三方注入鼠
                if (swallowForPeerLease)
                {
                    if (validBtn && !isBtnDown && btnPassedLocal_[btnIdx])
                    {
                        btnPassedLocal_[btnIdx] = false;
                        decision.consume = false;
                        decision.emitEvent = false;
                        return decision;
                    }
                    decision.consume = true;
                    decision.emitEvent = false;
                    return decision;
                }

                // 真值表行 3：空闲或本机持锁 -> 放行本机物理鼠与第三方驱动宏并上报引擎
                if (validBtn)
                {
                    if (isBtnDown)
                    {
                        btnPassedLocal_[btnIdx] = true;
                        decision.consume = false;
                    }
                    else
                    {
                        btnPassedLocal_[btnIdx] = false;
                        if (btnConsumedRemote_[btnIdx])
                        {
                            btnConsumedRemote_[btnIdx] = false;
                            decision.consume = true;
                            decision.emitEvent = false;
                            return decision;
                        }
                        decision.consume = false;
                    }
                }
                else
                {
                    decision.consume = false;
                }
                decision.emitEvent = true;
                decision.event = MakeMouseEvent(input);
                break;

            case CaptureMode::ControlledWatchEsc:
                if (swallowForPeerLease)
                {
                    if (validBtn && !isBtnDown && btnPassedLocal_[btnIdx])
                    {
                        btnPassedLocal_[btnIdx] = false;
                        decision.consume = false;
                        decision.emitEvent = false;
                        return decision;
                    }
                    decision.consume = true;
                    decision.emitEvent = false;
                    return decision;
                }
                if (validBtn)
                {
                    if (isBtnDown)
                    {
                        btnPassedLocal_[btnIdx] = true;
                    }
                    else
                    {
                        btnPassedLocal_[btnIdx] = false;
                        if (btnConsumedRemote_[btnIdx])
                        {
                            btnConsumedRemote_[btnIdx] = false;
                            decision.consume = true;
                            decision.emitEvent = false;
                            return decision;
                        }
                    }
                }
                break;

            case CaptureMode::Idle:
            default:
                if (validBtn)
                {
                    if (isBtnDown)
                    {
                        btnPassedLocal_[btnIdx] = true;
                    }
                    else
                    {
                        btnPassedLocal_[btnIdx] = false;
                        if (btnConsumedRemote_[btnIdx])
                        {
                            btnConsumedRemote_[btnIdx] = false;
                            decision.consume = true;
                            decision.emitEvent = false;
                            return decision;
                        }
                    }
                }
                break;
            }
            return decision;
        }

        HookDecision OnKey(RawKeyInput const& input) noexcept
        {
            HookDecision decision{};
            if (input.extraInfo == kSelfInjectedExtraInfo)
            {
                return decision;
            }

            UpdateModifierState(input.vk, input.isKeyDown);

            // 1. Toggle 快捷键检测（全模式生效，toggleVk != 0）
            if (policy_.toggleVk != 0u && input.vk == policy_.toggleVk)
            {
                if (input.isKeyDown)
                {
                    if (toggleKeyDownConsumed_)
                    {
                        // 已触发且仍按住连发：继续吞掉，避免连发触发或泄漏字符
                        decision.consume = true;
                        decision.emitEvent = false;
                        return decision;
                    }
                    if (!toggleKeyHeld_)
                    {
                        toggleKeyHeld_ = true;
                        uint32_t const activeMods = ActiveModifiersMask();
                        uint32_t const targetMods = policy_.toggleModifiersMask & kModMask;
                        if (activeMods == targetMods)
                        {
                            toggleKeyDownConsumed_ = true;
                            decision.consume = true;
                            decision.emitEvent = true;
                            decision.event.kind = HookEventKind::ToggleHotkeyTriggered;
                            decision.event.code = input.vk;
                            decision.event.flags = activeMods;
                            decision.event.timestampMs = input.timestampMs;
                            return decision;
                        }
                    }
                }
                else
                {
                    toggleKeyHeld_ = false;
                    if (toggleKeyDownConsumed_)
                    {
                        toggleKeyDownConsumed_ = false;
                        decision.consume = true;
                        decision.emitEvent = false;
                        return decision;
                    }
                }
            }

            // 2. 3×Esc (800ms 窗口) 紧急解锁（CrossedToPeer / CrossingArmed / ControlledWatchEsc 均生效）
            bool const escWatchActive = (mode_ == CaptureMode::CrossedToPeer
                || mode_ == CaptureMode::CrossingArmed
                || mode_ == CaptureMode::ControlledWatchEsc);
            if (input.vk == kVkEscape)
            {
                if (input.isKeyDown)
                {
                    bool const isRepeat = escKeyDown_;
                    escKeyDown_ = true;
                    if (escWatchActive && !isRepeat)
                    {
                        if (RecordEscTapAndCheckTriggered(input.timestampMs))
                        {
                            mode_ = CaptureMode::Idle;
                            policy_.mode = CaptureMode::Idle;
                            policyFlags_ = 0u;
                            clipEnabled_ = false;
                            policy_.clipEnabled = false;
                            ClearEscTracker();
                            // 保持 escKeyDown_ = true 直到抬起，避免后续连发被误计
                            escKeyDown_ = true;
                            if (input.vk < keyConsumedRemote_.size())
                            {
                                keyConsumedRemote_[input.vk] = true;
                            }

                            decision.consume = true;
                            decision.emitEvent = true;
                            decision.requestLocalUnclip = true;
                            decision.event.kind = HookEventKind::EmergencyEscTriggered;
                            decision.event.code = kVkEscape;
                            decision.event.timestampMs = input.timestampMs;
                            return decision;
                        }
                    }
                }
                else
                {
                    escKeyDown_ = false;
                }
            }

            bool const validVk = (input.vk < keyPassedLocal_.size());
            uint32_t const baseKeyFlags = input.isExtended ? kHookKeyFlagExtended : 0u;

            // 3. CrossedToPeer（PooledRemoteFocus）：吞并本机按键并发往对端（保留本地已按下键的配对 Up）
            if (mode_ == CaptureMode::CrossedToPeer)
            {
                if (input.isKeyDown)
                {
                    if (validVk) keyConsumedRemote_[input.vk] = true;
                    decision.consume = true;
                }
                else if (validVk && keyPassedLocal_[input.vk])
                {
                    // 本地态按下后跨屏再松开：放行配对 KeyUp 还给本机 OS，杜绝本机粘键
                    keyPassedLocal_[input.vk] = false;
                    decision.consume = false;
                }
                else
                {
                    if (validVk)
                    {
                        keyConsumedRemote_[input.vk] = false;
                        keyConsumedForMerge_[input.vk] = false;
                    }
                    decision.consume = true;
                }
                decision.emitEvent = true;
                decision.event.kind = input.isKeyDown ? HookEventKind::KeyDown : HookEventKind::KeyUp;
                decision.event.code = input.vk;
                decision.event.dx = static_cast<int32_t>(input.scanCode);
                decision.event.flags = baseKeyFlags;
                decision.event.timestampMs = input.timestampMs;
                return decision;
            }

            // 4. CrossingArmed (PooledLocalFocus) / ControlledWatchEsc 双盘合并定序零重零漏协同（§4.3）
            bool const inLocalFocusMode = (mode_ == CaptureMode::CrossingArmed
                || mode_ == CaptureMode::ControlledWatchEsc);
            if (inLocalFocusMode && SwallowLocalKeysForMerge())
            {
                if (input.isKeyDown)
                {
                    if (validVk)
                    {
                        keyConsumedForMerge_[input.vk] = true;
                    }
                    decision.consume = true;
                    decision.emitEvent = true;
                    decision.event.kind = HookEventKind::KeyDown;
                    decision.event.code = input.vk;
                    decision.event.dx = static_cast<int32_t>(input.scanCode);
                    decision.event.flags = baseKeyFlags; // kHookEventFlagAlreadyPassedThrough = 0
                    decision.event.timestampMs = input.timestampMs;
                    return decision;
                }
                // KeyUp in SwallowLocalKeysForMerge == 1:
                if (validVk && keyPassedLocal_[input.vk])
                {
                    // 在 0 -> 1 切换前已原生放行按下的键：放行原生 Up 并打上 AlreadyPassedThrough，零重零粘键
                    keyPassedLocal_[input.vk] = false;
                    decision.consume = false;
                    decision.emitEvent = true;
                    decision.event.kind = HookEventKind::KeyUp;
                    decision.event.code = input.vk;
                    decision.event.dx = static_cast<int32_t>(input.scanCode);
                    decision.event.flags = baseKeyFlags | kHookEventFlagAlreadyPassedThrough;
                    decision.event.timestampMs = input.timestampMs;
                    return decision;
                }
                if (validVk)
                {
                    keyConsumedForMerge_[input.vk] = false;
                    keyConsumedRemote_[input.vk] = false;
                }
                decision.consume = true;
                decision.emitEvent = true;
                decision.event.kind = HookEventKind::KeyUp;
                decision.event.code = input.vk;
                decision.event.dx = static_cast<int32_t>(input.scanCode);
                decision.event.flags = baseKeyFlags; // kHookEventFlagAlreadyPassedThrough = 0
                decision.event.timestampMs = input.timestampMs;
                return decision;
            }

            // 5. 非吞并态（Idle / CrossingArmed 单盘直通 / CalibrationActive / ControlledWatchEsc）：
            //    - 优先清理 1 -> 0 切换前在 merge 模式下吞并按下的键（继续吞并 Up 并上报无 AlreadyPassedThrough 由引擎配对注入 Up）
            //    - 其次吞并 CrossedToPeer 期间按下、返回本机后才松开的孤儿 KeyUp
            //    - CrossingArmed 单盘 0ms 直通时：放行原生键（consume=false）同时上报带 kHookEventFlagAlreadyPassedThrough 的事件
            if (validVk && !input.isKeyDown)
            {
                if (keyConsumedForMerge_[input.vk])
                {
                    keyConsumedForMerge_[input.vk] = false;
                    decision.consume = true;
                    decision.emitEvent = true;
                    decision.event.kind = HookEventKind::KeyUp;
                    decision.event.code = input.vk;
                    decision.event.dx = static_cast<int32_t>(input.scanCode);
                    decision.event.flags = baseKeyFlags; // kHookEventFlagAlreadyPassedThrough = 0
                    decision.event.timestampMs = input.timestampMs;
                    return decision;
                }
                if (keyConsumedRemote_[input.vk])
                {
                    keyConsumedRemote_[input.vk] = false;
                    keyPassedLocal_[input.vk] = false;
                    decision.consume = true;
                    decision.emitEvent = false;
                    return decision;
                }
            }

            if (validVk)
            {
                keyPassedLocal_[input.vk] = input.isKeyDown;
            }

            if (mode_ == CaptureMode::CrossingArmed)
            {
                decision.consume = false;
                decision.emitEvent = true;
                decision.event.kind = input.isKeyDown ? HookEventKind::KeyDown : HookEventKind::KeyUp;
                decision.event.code = input.vk;
                decision.event.dx = static_cast<int32_t>(input.scanCode);
                decision.event.flags = baseKeyFlags | kHookEventFlagAlreadyPassedThrough;
                decision.event.timestampMs = input.timestampMs;
                return decision;
            }

            return decision;
        }

        CaptureMode Mode() const noexcept { return mode_; }
        bool ClipEnabled() const noexcept { return clipEnabled_; }
        bool HookRelayEnabled() const noexcept { return policy_.hookRelayEnabled; }
        UpdateCapturePolicyPayload const& Policy() const noexcept { return policy_; }

        uint32_t ActiveModifiersMask() const noexcept
        {
            uint32_t mask = 0u;
            if (leftCtrl_ || rightCtrl_ || genericCtrl_) mask |= kModCtrl;
            if (leftAlt_ || rightAlt_ || genericAlt_) mask |= kModAlt;
            if (leftShift_ || rightShift_ || genericShift_) mask |= kModShift;
            if (leftWin_ || rightWin_) mask |= kModWin;
            return mask;
        }

    private:
        static HookEvent MakeMouseEvent(RawMouseInput const& input) noexcept
        {
            HookEvent ev{};
            ev.kind = input.kind;
            ev.x = input.x;
            ev.y = input.y;
            ev.dx = input.dx;
            ev.dy = input.dy;
            ev.code = input.buttonOrWheel;
            ev.flags = input.flags;
            ev.timestampMs = input.timestampMs;
            return ev;
        }

        void UpdateModifierState(uint16_t vk, bool down) noexcept
        {
            switch (vk)
            {
            case kVkLControl: leftCtrl_ = down; break;
            case kVkRControl: rightCtrl_ = down; break;
            case kVkControl:  genericCtrl_ = down; break;
            case kVkLMenu:    leftAlt_ = down; break;
            case kVkRMenu:    rightAlt_ = down; break;
            case kVkMenu:     genericAlt_ = down; break;
            case kVkLShift:   leftShift_ = down; break;
            case kVkRShift:   rightShift_ = down; break;
            case kVkShift:    genericShift_ = down; break;
            case kVkLWin:     leftWin_ = down; break;
            case kVkRWin:     rightWin_ = down; break;
            default: break;
            }
        }

        void ClearModifiers() noexcept
        {
            leftCtrl_ = false;
            rightCtrl_ = false;
            genericCtrl_ = false;
            leftAlt_ = false;
            rightAlt_ = false;
            genericAlt_ = false;
            leftShift_ = false;
            rightShift_ = false;
            genericShift_ = false;
            leftWin_ = false;
            rightWin_ = false;
        }

        void ClearEscTracker() noexcept
        {
            escTapCount_ = 0u;
            escTapTimestamps_ = {};
            escKeyDown_ = false;
        }

        bool RecordEscTapAndCheckTriggered(uint64_t timestampMs) noexcept
        {
            if (escTapCount_ > 0u && timestampMs < escTapTimestamps_[escTapCount_ - 1u])
            {
                escTapCount_ = 0u;
                escTapTimestamps_ = {};
            }

            if (escTapCount_ < kEmergencyEscTapCount)
            {
                escTapTimestamps_[escTapCount_++] = timestampMs;
            }
            else
            {
                for (uint32_t i = 1u; i < kEmergencyEscTapCount; ++i)
                {
                    escTapTimestamps_[i - 1u] = escTapTimestamps_[i];
                }
                escTapTimestamps_[kEmergencyEscTapCount - 1u] = timestampMs;
            }

            uint64_t const windowTicks = UsesMicrosecondTimestamps()
                ? (kEmergencyEscWindowMs * 1000u)
                : kEmergencyEscWindowMs;
            return escTapCount_ == kEmergencyEscTapCount
                && (escTapTimestamps_[kEmergencyEscTapCount - 1u] - escTapTimestamps_[0]) <= windowTicks;
        }

        UpdateCapturePolicyPayload policy_{};
        uint16_t policyFlags_{ 0u };
        CaptureMode mode_{ CaptureMode::Idle };
        bool clipEnabled_{ false };

        bool leftCtrl_{ false };
        bool rightCtrl_{ false };
        bool genericCtrl_{ false };
        bool leftAlt_{ false };
        bool rightAlt_{ false };
        bool genericAlt_{ false };
        bool leftShift_{ false };
        bool rightShift_{ false };
        bool genericShift_{ false };
        bool leftWin_{ false };
        bool rightWin_{ false };

        std::array<uint64_t, kEmergencyEscTapCount> escTapTimestamps_{};
        uint32_t escTapCount_{ 0u };
        bool escKeyDown_{ false };

        bool toggleKeyDownConsumed_{ false };
        bool toggleKeyHeld_{ false };

        std::array<bool, 256> keyPassedLocal_{};
        std::array<bool, 256> keyConsumedRemote_{};
        std::array<bool, 256> keyConsumedForMerge_{};
        std::array<bool, 6> btnPassedLocal_{};
        std::array<bool, 6> btnConsumedRemote_{};
    };

    inline HookDecision EvaluateMouseHookDecision(
        ControllerHookPolicyEngine& engine,
        RawMouseInput const& input) noexcept
    {
        return engine.OnMouse(input);
    }

    // =========================================================================
    // 8. DesktopSwitchPolicy（安全桌面回退抑制 & 锁屏动作裁决）
    // =========================================================================

    struct SessionLockAction
    {
        bool unlockAndAbortController{ false };
        bool abortDragAndCalibration{ false };
        bool sendKeyUpSweep{ false };
        bool abortControlledSession{ false };

        bool operator==(SessionLockAction const&) const = default;
    };

    struct DesktopSwitchPolicy
    {
        static constexpr bool ShouldAllowLegacySecureDesktopEscape(
            bool serviceConnected,
            bool desktopAttached,
            DesktopKind desktopKind) noexcept
        {
            (void)desktopKind;
            return !(serviceConnected && desktopAttached);
        }

        static constexpr SessionLockAction EvaluateSessionLock(
            bool controllerCrossedToPeer,
            bool controlledByPeer,
            bool serviceConnected) noexcept
        {
            SessionLockAction action{};
            if (controllerCrossedToPeer)
            {
                action.unlockAndAbortController = true;
            }
            if (controlledByPeer)
            {
                action.abortDragAndCalibration = true;
                action.sendKeyUpSweep = true;
                action.abortControlledSession = !serviceConnected;
            }
            return action;
        }
    };

    // =========================================================================
    // 9. ServiceVersionPolicy（服务版本与哈希升级状态判定）
    // =========================================================================

    struct ServiceVersionPolicy
    {
        static constexpr ServiceUpdateState EvaluateServiceVersion(
            bool installed,
            uint32_t runningProtocolVersion,
            uint32_t expectedProtocolVersion,
            std::string_view installedSha256,
            std::string_view bundledSha256) noexcept
        {
            if (!installed)
            {
                return ServiceUpdateState::NotInstalled;
            }
            if (runningProtocolVersion != expectedProtocolVersion)
            {
                return ServiceUpdateState::IncompatibleUpdateRequired;
            }
            if (!bundledSha256.empty() && !AsciiEqualsIgnoreCase(installedSha256, bundledSha256))
            {
                return ServiceUpdateState::CompatibleUpdateAvailable;
            }
            return ServiceUpdateState::UpToDate;
        }
    };
} // namespace MiDisplay::InputService
