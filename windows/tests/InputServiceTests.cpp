#include "FirewallHelper.h"
#include "InputServiceProtocol.h"
#include "InputServicePipeline.h"

#include <array>
#include <cstdint>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

using namespace MiDisplay::InputService;

namespace
{
    int g_passed = 0;
    int g_failed = 0;

    void Fail(char const* expr, int line)
    {
        std::cerr << "  FAIL (line " << line << "): " << expr << "\n";
        ++g_failed;
    }

#define EXPECT_TRUE(cond) do { if (!(cond)) { Fail(#cond, __LINE__); return; } } while (0)
#define EXPECT_FALSE(cond) do { if ((cond)) { Fail("!(" #cond ")", __LINE__); return; } } while (0)
#define EXPECT_EQ(a, b) do { if (!((a) == (b))) { Fail(#a " == " #b, __LINE__); return; } } while (0)

    void RunTest(char const* name, void (*fn)())
    {
        int const before = g_failed;
        fn();
        if (g_failed == before)
        {
            ++g_passed;
            std::cout << "  [PASS] " << name << "\n";
        }
        else
        {
            std::cout << "  [FAIL] " << name << "\n";
        }
    }

    // 1. 常量与 SoftKvmProtocol 对齐核验
    void TestConstantsAndEnums()
    {
        EXPECT_EQ(kFrameMagic, 0x5344494Du);
        EXPECT_EQ(kProtocolVersion, 2u);
        EXPECT_EQ(kFrameHeaderBytes, 20u);
        EXPECT_EQ(kMaxPayloadBytes, 16u * 1024u);
        EXPECT_EQ(kMaxInjectOpsPerBatch, 32u);
        EXPECT_EQ(kMaxHookEventsPerBatch, 32u);
        EXPECT_EQ(kMaxSeamRects, 16u);
        EXPECT_EQ(kSelfInjectedExtraInfo, 0x4D494453ULL);
        EXPECT_EQ(kEmergencyEscTapCount, 3u);
        EXPECT_EQ(kEmergencyEscWindowMs, 800u);

        EXPECT_EQ(kPolicyFlagSwallowLocalKeysForMerge, 0x0001u);
        EXPECT_EQ(kPolicyFlagSwallowLocalMouseForPeerLease, 0x0002u);
        EXPECT_EQ(kPolicyFlagSwallowLocalLeftForDrag, 0x0004u);
        EXPECT_EQ(
            kPolicyFlagsMask,
            static_cast<uint16_t>(
                kPolicyFlagSwallowLocalKeysForMerge
                | kPolicyFlagSwallowLocalMouseForPeerLease
                | kPolicyFlagSwallowLocalLeftForDrag));
        EXPECT_EQ(kHookMouseBtnLeft, 1u);
        EXPECT_TRUE(IsLeftMouseButtonIndex(0u));
        EXPECT_TRUE(IsLeftMouseButtonIndex(1u));
        EXPECT_FALSE(IsLeftMouseButtonIndex(2u));
        EXPECT_FALSE(IsLeftMouseButtonIndex(5u));

        EXPECT_EQ(kModCtrl, 0x01u);
        EXPECT_EQ(kModAlt, 0x02u);
        EXPECT_EQ(kModShift, 0x04u);
        EXPECT_EQ(kModWin, 0x08u);

        EXPECT_EQ(kCapInject, 1u << 0);
        EXPECT_EQ(kCapHookRelay, 1u << 1);
        EXPECT_EQ(kCapWinlogonDesktop, 1u << 2);
        EXPECT_EQ(kCapUiAccess, 1u << 3);
        EXPECT_EQ(kCapToggleHotkey, 1u << 4);

        EXPECT_EQ(static_cast<uint16_t>(MessageType::Hello), 1u);
        EXPECT_EQ(static_cast<uint16_t>(MessageType::DesktopChanged), 11u);
        EXPECT_EQ(static_cast<uint8_t>(ClientRole::Bidirectional), 0u);
        EXPECT_EQ(static_cast<uint8_t>(ClientRole::ControllerOnly), 2u);
        EXPECT_EQ(static_cast<uint8_t>(DesktopKind::Unknown), 0u);
        EXPECT_EQ(static_cast<uint8_t>(DesktopKind::Other), 4u);
        EXPECT_EQ(static_cast<uint8_t>(CaptureMode::Idle), 0u);
        EXPECT_EQ(static_cast<uint8_t>(CaptureMode::CalibrationActive), 3u);
        EXPECT_EQ(static_cast<uint8_t>(InjectOpKind::MoveRelative), 1u);
        EXPECT_EQ(static_cast<uint8_t>(InjectOpKind::KeyUpSweep), 6u);
        EXPECT_EQ(static_cast<uint8_t>(HookEventKind::MouseMoveAbs), 1u);
        EXPECT_EQ(static_cast<uint8_t>(HookEventKind::EmergencyEscTriggered), 8u);
        EXPECT_EQ(static_cast<uint8_t>(ServiceUpdateState::NotInstalled), 0u);
        EXPECT_EQ(static_cast<uint8_t>(ServiceUpdateState::IncompatibleUpdateRequired), 3u);
    }

    // 2. 帧头显式小端线格式与边界/异常校验
    void TestFrameHeaderCodecAndBoundaries()
    {
        std::vector<uint8_t> const payload = { 0x11, 0x22, 0x33, 0x44, 0x55 };
        std::vector<uint8_t> frame;
        EXPECT_TRUE(EncodeFrame(MessageType::Ping, 0x12345678u, payload, frame, 0x00A5u));
        EXPECT_EQ(frame.size(), kFrameHeaderBytes + payload.size());

        // 验证 "MIDS" 小端魔数与显式字节序
        EXPECT_EQ(frame[0], static_cast<uint8_t>('M'));
        EXPECT_EQ(frame[1], static_cast<uint8_t>('I'));
        EXPECT_EQ(frame[2], static_cast<uint8_t>('D'));
        EXPECT_EQ(frame[3], static_cast<uint8_t>('S'));
        EXPECT_EQ(ReadLe16(frame.data() + 4), kProtocolVersion);
        EXPECT_EQ(ReadLe16(frame.data() + 6), static_cast<uint16_t>(MessageType::Ping));
        EXPECT_EQ(ReadLe16(frame.data() + 8), 0x00A5u);
        EXPECT_EQ(ReadLe16(frame.data() + 10), 0u);
        EXPECT_EQ(ReadLe32(frame.data() + 12), 0x12345678u);
        EXPECT_EQ(ReadLe32(frame.data() + 16), 5u);

        FrameHeader hdr{};
        std::span<const uint8_t> decodedPayload;
        EXPECT_TRUE(DecodeFrame(frame, hdr, decodedPayload));
        EXPECT_EQ(hdr.magic, kFrameMagic);
        EXPECT_EQ(hdr.version, kProtocolVersion);
        EXPECT_EQ(hdr.type, MessageType::Ping);
        EXPECT_EQ(hdr.flags, 0x00A5u);
        EXPECT_EQ(hdr.reserved, 0u);
        EXPECT_EQ(hdr.seq, 0x12345678u);
        EXPECT_EQ(hdr.payloadBytes, 5u);
        EXPECT_EQ(decodedPayload.size(), 5u);
        EXPECT_EQ(decodedPayload[0], 0x11u);
        EXPECT_EQ(decodedPayload[4], 0x55u);

        // 最大载荷边界允许，超 1 字节拒绝
        std::vector<uint8_t> maxPayload(kMaxPayloadBytes, 0xABu);
        EXPECT_TRUE(EncodeFrame(MessageType::InjectBatch, 1u, maxPayload, frame));
        EXPECT_TRUE(DecodeFrame(frame, hdr, decodedPayload));
        EXPECT_EQ(decodedPayload.size(), kMaxPayloadBytes);

        std::vector<uint8_t> overPayload(kMaxPayloadBytes + 1u, 0xABu);
        EXPECT_FALSE(EncodeFrame(MessageType::InjectBatch, 1u, overPayload, frame));

        // 非法 MessageType 编码拒绝
        EXPECT_FALSE(EncodeFrame(static_cast<MessageType>(0), 1u, payload, frame));
        EXPECT_FALSE(EncodeFrame(static_cast<MessageType>(12), 1u, payload, frame));

        // 截断帧头拒绝
        EXPECT_TRUE(EncodeFrame(MessageType::Ping, 7u, payload, frame));
        EXPECT_FALSE(DecodeFrameHeader(std::span<const uint8_t>(frame.data(), kFrameHeaderBytes - 1u), hdr));

        // 截断帧体拒绝 & 多余尾部字节拒绝
        EXPECT_FALSE(DecodeFrame(std::span<const uint8_t>(frame.data(), frame.size() - 1u), hdr, decodedPayload));
        auto extraFrame = frame;
        extraFrame.push_back(0x00);
        EXPECT_FALSE(DecodeFrame(extraFrame, hdr, decodedPayload));

        // 破坏 magic 拒绝
        auto badMagic = frame;
        badMagic[0] ^= 0xFFu;
        EXPECT_FALSE(DecodeFrameHeader(badMagic, hdr));

        // 非法版本拒绝（requireCurrentVersion = true）；version = 0 永远拒绝
        auto badVerZero = frame;
        WriteLe16(badVerZero.data() + 4, 0u);
        EXPECT_FALSE(DecodeFrameHeader(badVerZero, hdr, true));
        EXPECT_FALSE(DecodeFrameHeader(badVerZero, hdr, false));

        auto futureVer = frame;
        uint16_t const nextVer = static_cast<uint16_t>(kProtocolVersion + 1u);
        WriteLe16(futureVer.data() + 4, nextVer);
        EXPECT_FALSE(DecodeFrameHeader(futureVer, hdr, true));
        EXPECT_TRUE(DecodeFrameHeader(futureVer, hdr, false));
        EXPECT_EQ(hdr.version, nextVer);

        // 旧协议版本 1u 在 requireCurrentVersion = true 时拒绝，false 时可解析头
        auto oldVer = frame;
        WriteLe16(oldVer.data() + 4, 1u);
        EXPECT_FALSE(DecodeFrameHeader(oldVer, hdr, true));
        EXPECT_TRUE(DecodeFrameHeader(oldVer, hdr, false));
        EXPECT_EQ(hdr.version, 1u);

        // 非法 MessageType 拒绝
        auto badType = frame;
        WriteLe16(badType.data() + 6, 99u);
        EXPECT_FALSE(DecodeFrameHeader(badType, hdr));

        // 帧头声明超大 payloadBytes 拒绝
        auto hugeLen = frame;
        WriteLe32(hugeLen.data() + 16, kMaxPayloadBytes + 1u);
        EXPECT_FALSE(DecodeFrameHeader(hugeLen, hdr));
    }

    // 3. Hello / HelloAck / Ping / Pong / DesktopChanged / EmergencyUnlock / KeyUpSweep 编解码
    void TestControlMessageCodecs()
    {
        // Hello
        HelloPayload hello{};
        hello.clientPid = 4242u;
        CopyFixedString("1.9.0-beta.2", hello.clientVersion);
        hello.role = ClientRole::Bidirectional;

        std::vector<uint8_t> buf;
        EXPECT_TRUE(EncodeHello(hello, buf));
        HelloPayload helloOut{};
        EXPECT_TRUE(DecodeHello(buf, helloOut));
        EXPECT_EQ(helloOut, hello);
        EXPECT_EQ(ReadFixedStringView(helloOut.clientVersion), std::string_view("1.9.0-beta.2"));

        // Hello 非法 role / 截断 / 多余字节
        auto badHello = buf;
        badHello.back() = 9u;
        EXPECT_FALSE(DecodeHello(badHello, helloOut));
        EXPECT_FALSE(DecodeHello(std::span<const uint8_t>(buf.data(), buf.size() - 1u), helloOut));
        auto extraHello = buf;
        extraHello.push_back(0u);
        EXPECT_FALSE(DecodeHello(extraHello, helloOut));
        hello.role = static_cast<ClientRole>(7u);
        EXPECT_FALSE(EncodeHello(hello, buf));

        // HelloAck（包含完整 64 字符 SHA-256 哈希，无截断）
        std::string_view const sha = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
        HelloAckPayload ack{};
        ack.protocolVersion = kProtocolVersion;
        ack.helperPid = 8888u;
        ack.uiAccessActive = true;
        ack.currentDesktopKind = DesktopKind::Winlogon;
        ack.desktopAttached = true;
        CopyFixedString(sha, ack.serviceSha256);
        ack.capabilityFlags = kCapInject | kCapHookRelay | kCapWinlogonDesktop | kCapUiAccess | kCapToggleHotkey;

        EXPECT_TRUE(EncodeHelloAck(ack, buf));
        HelloAckPayload ackOut{};
        EXPECT_TRUE(DecodeHelloAck(buf, ackOut));
        EXPECT_EQ(ackOut, ack);
        EXPECT_EQ(ReadFixedStringView(ackOut.serviceSha256), sha);

        // HelloAck 非法 bool / desktopKind / 截断
        auto badAckBool = buf;
        badAckBool[8] = 2u; // uiAccessActive
        EXPECT_FALSE(DecodeHelloAck(badAckBool, ackOut));
        auto badAckDesk = buf;
        badAckDesk[9] = 99u; // currentDesktopKind
        EXPECT_FALSE(DecodeHelloAck(badAckDesk, ackOut));
        EXPECT_FALSE(DecodeHelloAck(std::span<const uint8_t>(buf.data(), buf.size() - 1u), ackOut));

        // Ping / Pong
        PingPayload ping{ 0x0000123456789ABCu };
        EXPECT_TRUE(EncodePing(ping, buf));
        PingPayload pingOut{};
        EXPECT_TRUE(DecodePing(buf, pingOut));
        EXPECT_EQ(pingOut, ping);
        EXPECT_FALSE(DecodePing(std::span<const uint8_t>(buf.data(), 7u), pingOut));

        PongPayload pong{ 0xFEDCBA9876543210ULL };
        EXPECT_TRUE(EncodePong(pong, buf));
        PongPayload pongOut{};
        EXPECT_TRUE(DecodePong(buf, pongOut));
        EXPECT_EQ(pongOut, pong);
        buf.push_back(0u);
        EXPECT_FALSE(DecodePong(buf, pongOut));

        // RequestEmergencyUnlock / RequestKeyUpSweep（支持 4B sessionId 与空载荷兼容）
        RequestEmergencyUnlockPayload unlock{ 77u };
        EXPECT_TRUE(EncodeRequestEmergencyUnlock(unlock, buf));
        RequestEmergencyUnlockPayload unlockOut{};
        EXPECT_TRUE(DecodeRequestEmergencyUnlock(buf, unlockOut));
        EXPECT_EQ(unlockOut, unlock);
        EXPECT_TRUE(DecodeRequestEmergencyUnlock({}, unlockOut));
        EXPECT_EQ(unlockOut.sessionId, 0u);
        std::array<uint8_t, 2> badShort = { 1, 2 };
        EXPECT_FALSE(DecodeRequestEmergencyUnlock(badShort, unlockOut));

        RequestKeyUpSweepPayload sweep{ 99u };
        EXPECT_TRUE(EncodeRequestKeyUpSweep(sweep, buf));
        RequestKeyUpSweepPayload sweepOut{};
        EXPECT_TRUE(DecodeRequestKeyUpSweep(buf, sweepOut));
        EXPECT_EQ(sweepOut, sweep);
        EXPECT_TRUE(DecodeRequestKeyUpSweep({}, sweepOut));
        EXPECT_EQ(sweepOut.sessionId, 0u);
        EXPECT_FALSE(DecodeRequestKeyUpSweep(badShort, sweepOut));

        // DesktopChanged
        DesktopChangedPayload dc{ DesktopKind::ScreenSaver, true, true };
        EXPECT_TRUE(EncodeDesktopChanged(dc, buf));
        DesktopChangedPayload dcOut{};
        EXPECT_TRUE(DecodeDesktopChanged(buf, dcOut));
        EXPECT_EQ(dcOut, dc);
        auto badDc = buf;
        badDc[0] = 5u;
        EXPECT_FALSE(DecodeDesktopChanged(badDc, dcOut));
        badDc = buf;
        badDc[2] = 3u;
        EXPECT_FALSE(DecodeDesktopChanged(badDc, dcOut));
    }

    // 4. InjectBatch / InjectAck / UpdateCapturePolicy / HookEventBatch 编解码与上限拒绝
    void TestBatchAndPolicyCodecs()
    {
        std::vector<uint8_t> buf;

        // InjectBatch：含负数坐标、最大批量 32
        InjectBatchPayload batch{};
        batch.sessionId = 1001u;
        batch.requestCursorSample = true;
        batch.opCount = kMaxInjectOpsPerBatch;
        for (uint32_t i = 0; i < kMaxInjectOpsPerBatch; ++i)
        {
            batch.ops[i].kind = static_cast<InjectOpKind>((i % 6u) + 1u);
            batch.ops[i].param1 = -static_cast<int32_t>(i * 10u + 1u);
            batch.ops[i].param2 = static_cast<int32_t>(i * 20u);
            batch.ops[i].param3 = -120;
            batch.ops[i].flags = i;
        }
        EXPECT_TRUE(EncodeInjectBatch(batch, buf));
        InjectBatchPayload batchOut{};
        EXPECT_TRUE(DecodeInjectBatch(buf, batchOut));
        EXPECT_EQ(batchOut, batch);

        // 完整帧封装端到端往返
        std::vector<uint8_t> frame;
        EXPECT_TRUE(EncodeFrame(MessageType::InjectBatch, 42u, buf, frame));
        FrameHeader hdr{};
        std::span<const uint8_t> framePayload;
        EXPECT_TRUE(DecodeFrame(frame, hdr, framePayload));
        EXPECT_EQ(hdr.type, MessageType::InjectBatch);
        EXPECT_EQ(hdr.seq, 42u);
        InjectBatchPayload batchFromFrame{};
        EXPECT_TRUE(DecodeInjectBatch(framePayload, batchFromFrame));
        EXPECT_EQ(batchFromFrame, batch);

        // opCount > kMaxInjectOpsPerBatch 拒绝（编码与解码）
        InjectBatchPayload overBatch = batch;
        overBatch.opCount = kMaxInjectOpsPerBatch + 1u;
        EXPECT_FALSE(EncodeInjectBatch(overBatch, buf));

        EXPECT_TRUE(EncodeInjectBatch(batch, buf));
        auto badCountBuf = buf;
        WriteLe32(badCountBuf.data() + 5, kMaxInjectOpsPerBatch + 1u);
        EXPECT_FALSE(DecodeInjectBatch(badCountBuf, batchOut));

        // 非法 InjectOpKind (0 / 7) 拒绝
        auto badOpKindBuf = buf;
        badOpKindBuf[9] = 0u;
        EXPECT_FALSE(DecodeInjectBatch(badOpKindBuf, batchOut));
        badOpKindBuf[9] = 7u;
        EXPECT_FALSE(DecodeInjectBatch(badOpKindBuf, batchOut));

        // 截断拒绝
        EXPECT_FALSE(DecodeInjectBatch(std::span<const uint8_t>(buf.data(), buf.size() - 1u), batchOut));

        // InjectAck（含负坐标）
        InjectAckPayload iack{};
        iack.seq = 42u;
        iack.cursorX = -1920;
        iack.cursorY = -1080;
        iack.cursorOk = true;
        iack.desktopKind = DesktopKind::Default;
        iack.desktopAttached = true;
        iack.sendOkCount = 31u;
        iack.sendFailCount = 1u;
        iack.maxSendUs = 1450u;
        EXPECT_TRUE(EncodeInjectAck(iack, buf));
        EXPECT_EQ(buf.size(), 27u);
        InjectAckPayload iackOut{};
        EXPECT_TRUE(DecodeInjectAck(buf, iackOut));
        EXPECT_EQ(iackOut, iack);
        auto badIack = buf;
        badIack[13] = 8u; // invalid DesktopKind
        EXPECT_FALSE(DecodeInjectAck(badIack, iackOut));

        iack.timing = { 10000000000ULL, 10000000002ULL, 1, 10000000005ULL,
                        10000000009ULL, 10000000018ULL };
        EXPECT_TRUE(EncodeInjectAck(iack, buf));
        EXPECT_EQ(buf.size(), 75u);
        EXPECT_TRUE(DecodeInjectAck(buf, iackOut));
        EXPECT_EQ(iackOut, iack);
        for (size_t n = 28; n < buf.size(); ++n)
            EXPECT_FALSE(DecodeInjectAck(std::span<const uint8_t>(buf).first(n), iackOut));
        buf.push_back(0u);
        EXPECT_FALSE(DecodeInjectAck(buf, iackOut));
        std::vector<uint8_t> legacy(buf.begin(), buf.begin() + 27);
        EXPECT_TRUE(DecodeInjectAck(legacy, iackOut));
        EXPECT_EQ(iackOut.timing, InjectTiming{});

        // UpdateCapturePolicy（含最大 16 个 seamRects 与负坐标）
        UpdateCapturePolicyPayload pol{};
        pol.mode = CaptureMode::CrossedToPeer;
        pol.hookRelayEnabled = true;
        pol.toggleVk = 0x4Bu; // 'K'
        pol.toggleModifiersMask = kModCtrl | kModAlt;
        pol.clipEnabled = true;
        pol.clipRect = RectI32{ -1920, -200, 3840, 2160 };
        pol.seamRectCount = kMaxSeamRects;
        for (uint32_t i = 0; i < kMaxSeamRects; ++i)
        {
            pol.seamRects[i] = RectI32{ -10 * static_cast<int32_t>(i), 0, 100, 1080 };
        }
        EXPECT_TRUE(EncodeUpdateCapturePolicy(pol, buf));
        UpdateCapturePolicyPayload polOut{};
        EXPECT_TRUE(DecodeUpdateCapturePolicy(buf, polOut));
        EXPECT_EQ(polOut, pol);

        // seamRectCount > kMaxSeamRects 拒绝
        auto overPol = pol;
        overPol.seamRectCount = kMaxSeamRects + 1u;
        EXPECT_FALSE(EncodeUpdateCapturePolicy(overPol, buf));
        EXPECT_TRUE(EncodeUpdateCapturePolicy(pol, buf));
        auto badSeamBuf = buf;
        WriteLe32(badSeamBuf.data() + 25, kMaxSeamRects + 1u);
        EXPECT_FALSE(DecodeUpdateCapturePolicy(badSeamBuf, polOut));

        // 非法 CaptureMode 拒绝
        auto badModeBuf = buf;
        badModeBuf[0] = 9u;
        EXPECT_FALSE(DecodeUpdateCapturePolicy(badModeBuf, polOut));

        // HookEventBatch（最大 32 条）
        HookEventBatchPayload hb{};
        hb.eventCount = kMaxHookEventsPerBatch;
        for (uint32_t i = 0; i < kMaxHookEventsPerBatch; ++i)
        {
            hb.events[i].kind = static_cast<HookEventKind>((i % 8u) + 1u);
            hb.events[i].x = -500 + static_cast<int32_t>(i);
            hb.events[i].y = 1000 - static_cast<int32_t>(i);
            hb.events[i].dx = -3;
            hb.events[i].dy = 7;
            hb.events[i].code = 0x41u + (i % 26u);
            hb.events[i].flags = kHookKeyFlagExtended;
            hb.events[i].timestampMs = 1700000000000ULL + i;
        }
        EXPECT_TRUE(EncodeHookEventBatch(hb, buf));
        HookEventBatchPayload hbOut{};
        EXPECT_TRUE(DecodeHookEventBatch(buf, hbOut));
        EXPECT_EQ(hbOut, hb);

        // eventCount > kMaxHookEventsPerBatch & 非法 HookEventKind 拒绝
        auto overHb = hb;
        overHb.eventCount = kMaxHookEventsPerBatch + 1u;
        EXPECT_FALSE(EncodeHookEventBatch(overHb, buf));

        EXPECT_TRUE(EncodeHookEventBatch(hb, buf));
        auto badHbCount = buf;
        WriteLe32(badHbCount.data(), kMaxHookEventsPerBatch + 1u);
        EXPECT_FALSE(DecodeHookEventBatch(badHbCount, hbOut));

        auto badHbKind = buf;
        badHbKind[4] = 9u;
        EXPECT_FALSE(DecodeHookEventBatch(badHbKind, hbOut));
        EXPECT_FALSE(DecodeHookEventBatch(std::span<const uint8_t>(buf.data(), buf.size() - 5u), hbOut));
    }

    // 5. 受信任客户端路径规范化与安全攻击绕过测试
    void TestPipelinedMoveBoundaries()
    {
        EXPECT_TRUE(CanExecutePipelineMove(1, 1, DesktopKind::Default, true));
        EXPECT_FALSE(CanExecutePipelineMove(1, 2, DesktopKind::Default, true));
        EXPECT_FALSE(CanExecutePipelineMove(1, 1, DesktopKind::Default, false));
        EXPECT_FALSE(CanExecutePipelineMove(1, 1, DesktopKind::Winlogon, true));
        EXPECT_FALSE(CanExecutePipelineMove(1, 1, DesktopKind::Unknown, true));
        InjectBatchPayload batch{};
        batch.sessionId = 51;
        EXPECT_FALSE(IsRelativeMotionOnly(batch));
        batch.opCount = 2;
        batch.ops[0].param1 = 3;
        batch.ops[1].param2 = -5;
        EXPECT_TRUE(IsRelativeMotionOnly(batch));
        batch.requestCursorSample = true;
        EXPECT_FALSE(IsRelativeMotionOnly(batch));
        batch.requestCursorSample = false;
        batch.sessionId = 0;
        EXPECT_FALSE(IsRelativeMotionOnly(batch));
        batch.sessionId = 1;
        batch.opCount = 33;
        EXPECT_FALSE(IsRelativeMotionOnly(batch));
        batch.opCount = 2;
        for (auto kind : { InjectOpKind::MouseButton, InjectOpKind::KeyUpSweep, InjectOpKind::MoveAbsoluteWarp })
        {
            batch.ops[1].kind = kind;
            EXPECT_FALSE(IsRelativeMotionOnly(batch));
        }
    }

    void TestPipelinedAckWindow()
    {
        MoveAckWindow window;
        EXPECT_TRUE(window.Empty());
        EXPECT_FALSE(window.TryReserve(0, 1, 100, {}));
        EXPECT_FALSE(window.TryReserve(1, 0, 100, {}));
        EXPECT_TRUE(window.TryReserve(1, 9, 100, {}));
        EXPECT_FALSE(window.TryReserve(2, 8, 101, {}));
        EXPECT_FALSE(window.Empty());
        for (uint32_t i = 2; i <= MoveAckWindow::kCapacity; ++i)
            EXPECT_TRUE(window.TryReserve(i, 9, 100 + i, {}));
        EXPECT_FALSE(window.TryReserve(10, 9, 110, {}));
        EXPECT_EQ(window.Take(301).seq, 0u);
        EXPECT_EQ(window.Take(2).seq, 2u);
        EXPECT_EQ(window.Take(2).seq, 0u);
        EXPECT_TRUE(window.TryReserve(10, 9, 110, {}));
        EXPECT_EQ(window.NextDeadline(), 200u);
        EXPECT_EQ(window.ExpireOne(199).seq, 0u);
        EXPECT_EQ(window.ExpireOne(200).seq, 1u);
        EXPECT_FALSE(window.TryReserve(11, 9, 201, {}));
        EXPECT_TRUE(window.TakeLate(1));
        EXPECT_FALSE(window.TakeLate(1));
        EXPECT_FALSE(window.TakeLate(301));
        EXPECT_EQ(window.Take(10).seq, 10u);
        for (uint32_t i = 3; i <= MoveAckWindow::kCapacity; ++i) EXPECT_EQ(window.Take(i).seq, i);
        EXPECT_TRUE(window.Empty());
        window.OnAck(false, true);
        EXPECT_FALSE(window.TryReserve(11, 9, 201, {}));
        window.OnAck(true, true);
        EXPECT_TRUE(window.TryReserve(11, 9, 201, {}));
        EXPECT_EQ(window.ExpireOne(301).seq, 11u);
        EXPECT_FALSE(window.Empty());
        window.OnAck(true, true);
        EXPECT_TRUE(window.Empty());
        EXPECT_TRUE(window.TakeLate(11));
        window.OnAck(false, false);
        EXPECT_FALSE(window.TryReserve(12, 9, 302, {}));
        window.OnAck(true, true);
        EXPECT_TRUE(window.TryReserve(12, 9, 302, {}));
        auto cancelled = window.Cancel();
        EXPECT_EQ(cancelled[0].seq, 12u);
        EXPECT_TRUE(window.Empty());
        EXPECT_EQ(window.NextDeadline(), 0u);
        EXPECT_FALSE(window.TakeLate(12));
        EXPECT_TRUE(window.TryReserve(12, 10, 303, {}));
        window.Cancel();
        window.MarkUnknown(2);
        window.MarkUnknown(0xffffffffu);
        EXPECT_TRUE(window.TakeLate(0xffffffffu));
        EXPECT_FALSE(window.Empty());
        EXPECT_TRUE(window.TakeLate(2));
        EXPECT_TRUE(window.Empty());
    }

    void TestTrustedClientPathSecurity()
    {
        std::string norm;

        // 正常路径与前缀/斜杠/大小写规范化（Phase 3 P0-1：严格仅接受 midisplayd.exe）
        EXPECT_TRUE(NormalizeTrustedClientPath(
            R"(C:\Program Files\MiDisplay\midisplayd.exe)", norm));
        EXPECT_EQ(norm, R"(C:\Program Files\MiDisplay\midisplayd.exe)");

        EXPECT_TRUE(NormalizeTrustedClientPath(
            R"(\\?\c:\Program Files\MiDisplay\midisplayd.exe)", norm));
        EXPECT_EQ(norm, R"(C:\Program Files\MiDisplay\midisplayd.exe)");

        EXPECT_TRUE(NormalizeTrustedClientPath(
            "d:/Apps//MiDisplay///MIDISPLAYD.EXE", norm));
        EXPECT_EQ(norm, R"(D:\Apps\MiDisplay\MIDISPLAYD.EXE)");

        EXPECT_TRUE(NormalizeTrustedClientPath(R"(C:\midisplayd.exe)", norm));
        EXPECT_EQ(norm, R"(C:\midisplayd.exe)");

        // UTF-8 中文目录名允许
        EXPECT_TRUE(NormalizeTrustedClientPath(
            "C:\\\xE7\x94\xA8\xE6\x88\xB7\\MiDisplay\\midisplayd.exe", norm));

        // 匹配测试（忽略 ASCII 大小写、统一前缀与分隔符）
        EXPECT_TRUE(NormalizeAndMatchTrustedClientPath(
            R"(\\?\C:\Program Files\MiDisplay\MIDISPLAYD.EXE)",
            "c:/program files//midisplay/midisplayd.exe"));
        EXPECT_FALSE(NormalizeAndMatchTrustedClientPath(
            R"(C:\Program Files\MiDisplay\midisplayd.exe)",
            R"(D:\Program Files\MiDisplay\midisplayd.exe)"));
        EXPECT_FALSE(NormalizeAndMatchTrustedClientPath(
            R"(C:\Temp\midisplayd.exe)",
            R"(C:\Program Files\MiDisplay\midisplayd.exe)"));

        // Phase 3 P0-1 安全收口显式断言：严格拒绝控制台 CLI (midisplay.exe) 与旧版 (MiDisplay.exe)
        EXPECT_FALSE(NormalizeTrustedClientPath(
            R"(C:\Users\Demo\AppData\Local\Programs\MiDisplay\midisplay.exe)", norm));
        EXPECT_TRUE(norm.empty());
        EXPECT_FALSE(NormalizeTrustedClientPath(
            R"(C:\Users\Demo\AppData\Local\Programs\MiDisplay\MiDisplay.exe)", norm));
        EXPECT_TRUE(norm.empty());
        EXPECT_FALSE(NormalizeTrustedClientPath(
            R"(C:\Program Files\MiDisplay\MIDISPLAY.EXE)", norm));
        EXPECT_TRUE(norm.empty());
        EXPECT_FALSE(NormalizeAndMatchTrustedClientPath(
            R"(C:\Program Files\MiDisplay\midisplay.exe)",
            R"(C:\Program Files\MiDisplay\midisplayd.exe)"));
        EXPECT_FALSE(NormalizeAndMatchTrustedClientPath(
            R"(C:\Program Files\MiDisplay\MiDisplay.exe)",
            R"(C:\Program Files\MiDisplay\MiDisplay.exe)"));
        EXPECT_FALSE(NormalizeAndMatchTrustedClientPath(
            R"(C:\Program Files\MiDisplay\midisplay.exe)",
            R"(C:\Program Files\MiDisplay\midisplay.exe)"));

        // 攻击与绕过样本全部必须拒绝
        char const* const kRejectedPaths[] = {
            "",
            "midisplayd.exe",
            R"(.\midisplayd.exe)",
            R"(\Program Files\MiDisplay\midisplayd.exe)",
            R"(C:Program Files\MiDisplay\midisplayd.exe)",
            R"(C:\)",
            R"(\\?\C:)",
            R"(\\?\C:\)",
            // CLI 与旧版引擎名称（NTFS 大小写不敏感冒充向量）
            R"(C:\Program Files\MiDisplay\MiDisplay.exe)",
            R"(C:\Program Files\MiDisplay\midisplay.exe)",
            R"(C:\Program Files\MiDisplay\MIDISPLAY.EXE)",
            R"(C:\Program Files\MiDisplay\MiDisplayUI.exe)",
            // 普通 UNC 与扩展 UNC
            R"(\\attacker\share\midisplayd.exe)",
            "//attacker/share/midisplayd.exe",
            R"(\\?\UNC\attacker\share\midisplayd.exe)",
            R"(\\?\unc\attacker\share\midisplayd.exe)",
            // 设备命名空间与 Volume GUID
            R"(\\.\C:\Program Files\MiDisplay\midisplayd.exe)",
            R"(\\?\Volume{01234567-89ab-cdef-0123-456789abcdef}\midisplayd.exe)",
            // 目录穿越 "." / ".."
            R"(C:\Program Files\.\MiDisplay\midisplayd.exe)",
            R"(C:\Program Files\MiDisplay\..\Evil\midisplayd.exe)",
            R"(C:\Program Files\MiDisplay\..\MiDisplay\midisplayd.exe)",
            // Windows 尾随点与尾随空格绕过
            R"(C:\Program Files\MiDisplay\midisplayd.exe.)",
            R"(C:\Program Files\MiDisplay\midisplayd.exe )",
            R"(C:\Program Files.\MiDisplay\midisplayd.exe)",
            R"(C:\Program Files \MiDisplay\midisplayd.exe)",
            R"(C:\Program Files\MiDisplay.\midisplayd.exe)",
            // NTFS ADS（备用数据流）
            R"(C:\Program Files\MiDisplay\midisplayd.exe:stream)",
            R"(C:\Program Files\MiDisplay\midisplayd.exe::$DATA)",
            R"(C:\Program Files\MiDisplay:ads\midisplayd.exe)",
            // 尾随分隔符与非法文件名
            R"(C:\Program Files\MiDisplay\midisplayd.exe\)",
            R"(C:\Program Files\MiDisplay\midisplayd.exe/)",
            R"(C:\Program Files\MiDisplay\Notmidisplayd.exe)",
            R"(C:\Program Files\MiDisplay\midisplayd.exe.bat)",
            // 控制字符
            "C:\\Program Files\\MiDisplay\n\\midisplayd.exe",
            "C:\\Program Files\\MiDisplay\t\\midisplayd.exe",
            "C:\\Program Files\\MiDisplay\r\\midisplayd.exe",
            "C:\\Program Files\\MiDisplay\x7F\\midisplayd.exe",
        };

        for (char const* bad : kRejectedPaths)
        {
            EXPECT_FALSE(NormalizeTrustedClientPath(bad, norm));
            EXPECT_TRUE(norm.empty());
            // 即使两端完全相同，非法路径也必须匹配失败
            EXPECT_FALSE(NormalizeAndMatchTrustedClientPath(bad, bad));
        }

        // 内嵌 NUL 字节拒绝
        std::string embeddedNul = R"(C:\Program Files\MiDisplay\midisplayd.exe)";
        embeddedNul.push_back('\0');
        embeddedNul += "extra";
        EXPECT_FALSE(NormalizeTrustedClientPath(embeddedNul, norm));
    }

    // 6. 桌面名称分类器测试
    void TestClassifyDesktopName()
    {
        EXPECT_EQ(ClassifyDesktopName(""), DesktopKind::Unknown);
        EXPECT_EQ(ClassifyDesktopName("Default"), DesktopKind::Default);
        EXPECT_EQ(ClassifyDesktopName("default"), DesktopKind::Default);
        EXPECT_EQ(ClassifyDesktopName("DEFAULT"), DesktopKind::Default);
        EXPECT_EQ(ClassifyDesktopName("Winlogon"), DesktopKind::Winlogon);
        EXPECT_EQ(ClassifyDesktopName("winlogon"), DesktopKind::Winlogon);
        EXPECT_EQ(ClassifyDesktopName("WINLOGON"), DesktopKind::Winlogon);
        EXPECT_EQ(ClassifyDesktopName("Screen-saver"), DesktopKind::ScreenSaver);
        EXPECT_EQ(ClassifyDesktopName("screen-saver"), DesktopKind::ScreenSaver);
        EXPECT_EQ(ClassifyDesktopName("ScreenSaver"), DesktopKind::ScreenSaver);
        EXPECT_EQ(ClassifyDesktopName("SCREENSAVER"), DesktopKind::ScreenSaver);
        EXPECT_EQ(ClassifyDesktopName("Service-0x0-3e7$"), DesktopKind::Other);
        EXPECT_EQ(ClassifyDesktopName("WinSta0\\Default"), DesktopKind::Other);
    }

    // 7. ControllerHookPolicyEngine：自注入豁免与四模式键鼠路由
    void TestHookEngineSelfInjectedAndModes()
    {
        ControllerHookPolicyEngine engine;
        UpdateCapturePolicyPayload pol{};
        pol.mode = CaptureMode::CrossedToPeer;
        pol.hookRelayEnabled = true;
        pol.toggleVk = 0x4Bu; // 'K'
        pol.toggleModifiersMask = kModCtrl | kModAlt;
        pol.clipEnabled = true;
        engine.ApplyPolicy(pol);

        // 自注入鼠标与键盘事件：无条件放行且不发事件、不污染修饰键与 Esc 计数
        RawMouseInput selfMouse{};
        selfMouse.kind = HookEventKind::MouseMoveAbs;
        selfMouse.x = 500;
        selfMouse.y = 400;
        selfMouse.extraInfo = kSelfInjectedExtraInfo;
        auto dm = engine.OnMouse(selfMouse);
        EXPECT_FALSE(dm.consume);
        EXPECT_FALSE(dm.emitEvent);
        EXPECT_FALSE(dm.requestLocalUnclip);

        RawKeyInput selfMod{};
        selfMod.vk = kVkLControl;
        selfMod.isKeyDown = true;
        selfMod.extraInfo = kSelfInjectedExtraInfo;
        auto dk = engine.OnKey(selfMod);
        EXPECT_FALSE(dk.consume);
        EXPECT_FALSE(dk.emitEvent);
        EXPECT_EQ(engine.ActiveModifiersMask(), 0u);

        // CrossedToPeer：物理鼠标和键盘全部消费并生成事件
        RawMouseInput physMouse{};
        physMouse.kind = HookEventKind::MouseMoveRel;
        physMouse.x = 120;
        physMouse.y = 340;
        physMouse.dx = 15;
        physMouse.dy = -8;
        physMouse.buttonOrWheel = 0u;
        physMouse.flags = 0x10u;
        physMouse.timestampMs = 5000u;
        dm = engine.OnMouse(physMouse);
        EXPECT_TRUE(dm.consume);
        EXPECT_TRUE(dm.emitEvent);
        EXPECT_FALSE(dm.requestLocalUnclip);
        EXPECT_EQ(dm.event.kind, HookEventKind::MouseMoveRel);
        EXPECT_EQ(dm.event.x, 120);
        EXPECT_EQ(dm.event.y, 340);
        EXPECT_EQ(dm.event.dx, 15);
        EXPECT_EQ(dm.event.dy, -8);
        EXPECT_EQ(dm.event.timestampMs, 5000u);

        RawKeyInput physKey{};
        physKey.vk = 0x41u; // 'A'
        physKey.scanCode = 0x1Eu;
        physKey.isKeyDown = true;
        physKey.isExtended = true;
        physKey.timestampMs = 5005u;
        dk = engine.OnKey(physKey);
        EXPECT_TRUE(dk.consume);
        EXPECT_TRUE(dk.emitEvent);
        EXPECT_EQ(dk.event.kind, HookEventKind::KeyDown);
        EXPECT_EQ(dk.event.code, 0x41u);
        EXPECT_EQ(dk.event.dx, 0x1E);
        EXPECT_EQ(dk.event.flags, kHookKeyFlagExtended);
        EXPECT_EQ(dk.event.timestampMs, 5005u);

        physKey.isKeyDown = false;
        physKey.isExtended = false;
        dk = engine.OnKey(physKey);
        EXPECT_TRUE(dk.consume);
        EXPECT_TRUE(dk.emitEvent);
        EXPECT_EQ(dk.event.kind, HookEventKind::KeyUp);
        EXPECT_EQ(dk.event.flags, 0u);

        // CrossingArmed（PooledLocalFocus 单盘直通）：放行本地键鼠；鼠标发事件；键盘放行并上报带 AlreadyPassedThrough 标志事件（§4.3）
        pol.mode = CaptureMode::CrossingArmed;
        pol.clipEnabled = false;
        engine.ApplyPolicy(pol);
        dm = engine.OnMouse(physMouse);
        EXPECT_FALSE(dm.consume);
        EXPECT_TRUE(dm.emitEvent);
        dk = engine.OnKey(physKey);
        EXPECT_FALSE(dk.consume);
        EXPECT_TRUE(dk.emitEvent);
        EXPECT_EQ(dk.event.kind, HookEventKind::KeyUp);
        EXPECT_TRUE((dk.event.flags & kHookEventFlagAlreadyPassedThrough) != 0u);

        // CalibrationActive：放行本地键鼠，鼠标发事件，键盘不发事件
        pol.mode = CaptureMode::CalibrationActive;
        engine.ApplyPolicy(pol);
        dm = engine.OnMouse(physMouse);
        EXPECT_FALSE(dm.consume);
        EXPECT_TRUE(dm.emitEvent);
        dk = engine.OnKey(physKey);
        EXPECT_FALSE(dk.consume);
        EXPECT_FALSE(dk.emitEvent);

        // Idle：全部放行，鼠标零事件，普通键盘零事件
        pol.mode = CaptureMode::Idle;
        engine.ApplyPolicy(pol);
        dm = engine.OnMouse(physMouse);
        EXPECT_FALSE(dm.consume);
        EXPECT_FALSE(dm.emitEvent);
        dk = engine.OnKey(physKey);
        EXPECT_FALSE(dk.consume);
        EXPECT_FALSE(dk.emitEvent);
    }

    // 8. ControllerHookPolicyEngine：3×Esc 800ms 窗口内外、连发过滤与状态复位
    void TestHookEngineEmergencyEsc()
    {
        ControllerHookPolicyEngine engine;
        UpdateCapturePolicyPayload pol{};
        pol.mode = CaptureMode::CrossedToPeer;
        pol.hookRelayEnabled = true;
        pol.clipEnabled = true;
        engine.ApplyPolicy(pol);

        auto sendEsc = [&](bool down, uint64_t ts) {
            RawKeyInput k{};
            k.vk = kVkEscape;
            k.scanCode = 0x01u;
            k.isKeyDown = down;
            k.timestampMs = ts;
            return engine.OnKey(k);
        };

        // 按住 Esc 自动连发不应计为多次敲击
        auto d = sendEsc(true, 1000u);
        EXPECT_TRUE(d.consume);
        EXPECT_EQ(d.event.kind, HookEventKind::KeyDown);
        d = sendEsc(true, 1050u); // repeat
        EXPECT_EQ(d.event.kind, HookEventKind::KeyDown);
        d = sendEsc(true, 1100u); // repeat
        EXPECT_EQ(d.event.kind, HookEventKind::KeyDown);
        EXPECT_EQ(engine.Mode(), CaptureMode::CrossedToPeer);
        sendEsc(false, 1120u);

        // 第 2 次敲击在 1400ms，第 3 次敲击在 1801ms（1801 - 1000 = 801 > 800ms，不触发）
        d = sendEsc(true, 1400u);
        EXPECT_EQ(d.event.kind, HookEventKind::KeyDown);
        sendEsc(false, 1420u);

        d = sendEsc(true, 1801u);
        EXPECT_EQ(d.event.kind, HookEventKind::KeyDown);
        EXPECT_EQ(engine.Mode(), CaptureMode::CrossedToPeer);
        sendEsc(false, 1820u);

        // 第 4 次敲击在 2200ms（滑窗 [1400, 1801, 2200]，2200 - 1400 = 800ms <= 800ms -> 立即触发！）
        d = sendEsc(true, 2200u);
        EXPECT_TRUE(d.consume);
        EXPECT_TRUE(d.emitEvent);
        EXPECT_TRUE(d.requestLocalUnclip);
        EXPECT_EQ(d.event.kind, HookEventKind::EmergencyEscTriggered);
        EXPECT_EQ(d.event.code, kVkEscape);
        EXPECT_EQ(d.event.timestampMs, 2200u);
        EXPECT_EQ(engine.Mode(), CaptureMode::Idle);
        EXPECT_FALSE(engine.ClipEnabled());
        sendEsc(false, 2220u);

        // Idle 下 3×Esc 不触发
        EXPECT_FALSE(sendEsc(true, 3000u).emitEvent);
        sendEsc(false, 3020u);
        EXPECT_FALSE(sendEsc(true, 3100u).emitEvent);
        sendEsc(false, 3120u);
        d = sendEsc(true, 3200u);
        EXPECT_FALSE(d.consume);
        EXPECT_FALSE(d.emitEvent);
        EXPECT_FALSE(d.requestLocalUnclip);
        sendEsc(false, 3220u);

        // 重新进入 CrossedToPeer，测试时间戳回退后仍能正常 3×Esc 触发
        engine.ApplyPolicy(pol);
        sendEsc(true, 5000u);
        sendEsc(false, 5010u);
        sendEsc(true, 5200u);
        sendEsc(false, 5210u);
        // 回退时间戳，计数重置为 1
        d = sendEsc(true, 4000u);
        EXPECT_EQ(d.event.kind, HookEventKind::KeyDown);
        sendEsc(false, 4010u);
        d = sendEsc(true, 4300u);
        EXPECT_EQ(d.event.kind, HookEventKind::KeyDown);
        sendEsc(false, 4310u);
        d = sendEsc(true, 4700u);
        EXPECT_TRUE(d.requestLocalUnclip);
        EXPECT_EQ(d.event.kind, HookEventKind::EmergencyEscTriggered);
    }

    // 9. ControllerHookPolicyEngine：Toggle 热键、左右修饰键独立追踪、松键顺序、连发抑制与 ResetToIdle
    void TestHookEngineToggleHotkeyAndModifiers()
    {
        ControllerHookPolicyEngine engine;
        UpdateCapturePolicyPayload pol{};
        pol.mode = CaptureMode::Idle;
        pol.hookRelayEnabled = true;
        pol.toggleVk = 0x4Bu; // 'K'
        pol.toggleModifiersMask = kModCtrl | kModAlt;
        engine.ApplyPolicy(pol);

        auto sendKey = [&](uint16_t vk, bool down, uint64_t ts) {
            RawKeyInput k{};
            k.vk = vk;
            k.isKeyDown = down;
            k.timestampMs = ts;
            return engine.OnKey(k);
        };

        // 左右修饰键独立追踪：同时按 LCtrl + RCtrl，松开 LCtrl 时 Ctrl 仍保持
        sendKey(kVkLControl, true, 100u);
        sendKey(kVkRControl, true, 105u);
        EXPECT_EQ(engine.ActiveModifiersMask(), kModCtrl);
        sendKey(kVkLControl, false, 110u);
        EXPECT_EQ(engine.ActiveModifiersMask(), kModCtrl);

        // 叠加 RAlt + 多按 LShift -> 不应匹配 Ctrl+Alt+K
        sendKey(kVkRMenu, true, 115u);
        sendKey(kVkLShift, true, 120u);
        EXPECT_EQ(engine.ActiveModifiersMask(), kModCtrl | kModAlt | kModShift);
        auto d = sendKey(0x4Bu, true, 125u);
        EXPECT_FALSE(d.consume);
        EXPECT_FALSE(d.emitEvent);
        sendKey(0x4Bu, false, 130u);

        // 松开 LShift 后，当前掩码 = RCtrl + RAlt == Ctrl|Alt -> 触发 Toggle！
        sendKey(kVkLShift, false, 135u);
        EXPECT_EQ(engine.ActiveModifiersMask(), kModCtrl | kModAlt);

        d = sendKey(0x4Bu, true, 140u);
        EXPECT_TRUE(d.consume);
        EXPECT_TRUE(d.emitEvent);
        EXPECT_EQ(d.event.kind, HookEventKind::ToggleHotkeyTriggered);
        EXPECT_EQ(d.event.code, 0x4Bu);
        EXPECT_EQ(d.event.flags, kModCtrl | kModAlt);
        EXPECT_EQ(d.event.timestampMs, 140u);

        // 按住 K 连发：必须吞掉但不重复触发 ToggleHotkeyTriggered
        d = sendKey(0x4Bu, true, 170u);
        EXPECT_TRUE(d.consume);
        EXPECT_FALSE(d.emitEvent);

        // 松键顺序 1：先松修饰键（RCtrl、RAlt），最后松 K -> K 抬起仍必须被消费并复位
        sendKey(kVkRControl, false, 180u);
        sendKey(kVkRMenu, false, 185u);
        EXPECT_EQ(engine.ActiveModifiersMask(), 0u);
        d = sendKey(0x4Bu, false, 190u);
        EXPECT_TRUE(d.consume);
        EXPECT_FALSE(d.emitEvent);

        // 复位后单独按 K：放行
        d = sendKey(0x4Bu, true, 200u);
        EXPECT_FALSE(d.consume);
        EXPECT_FALSE(d.emitEvent);
        // 按住 K 期间再按 Ctrl+Alt 并触发 K 连发：不应误触 Toggle
        sendKey(kVkLControl, true, 205u);
        sendKey(kVkLMenu, true, 210u);
        d = sendKey(0x4Bu, true, 220u);
        EXPECT_FALSE(d.consume);
        EXPECT_FALSE(d.emitEvent);
        sendKey(0x4Bu, false, 225u);

        // 松键顺序 2：Ctrl+Alt 已按住，再按 K 触发后期间收到 ApplyPolicy 切换模式，再先松 K 后松修饰键
        d = sendKey(0x4Bu, true, 230u);
        EXPECT_TRUE(d.consume);
        EXPECT_TRUE(d.emitEvent);
        EXPECT_EQ(d.event.kind, HookEventKind::ToggleHotkeyTriggered);

        pol.mode = CaptureMode::CrossedToPeer;
        pol.clipEnabled = true;
        engine.ApplyPolicy(pol);
        // 即使已切到 CrossedToPeer，K 的配对抬起仍应被 Toggle 吞掉且不转发 KeyUp 给对端
        d = sendKey(0x4Bu, false, 240u);
        EXPECT_TRUE(d.consume);
        EXPECT_FALSE(d.emitEvent);

        // 左右 Win 键独立追踪
        sendKey(kVkLWin, true, 250u);
        sendKey(kVkRWin, true, 255u);
        sendKey(kVkLWin, false, 260u);
        EXPECT_TRUE((engine.ActiveModifiersMask() & kModWin) != 0u);

        // ResetToIdle 清状态、清 clipEnabled、清修饰键
        engine.ResetToIdle();
        EXPECT_EQ(engine.Mode(), CaptureMode::Idle);
        EXPECT_FALSE(engine.ClipEnabled());
        EXPECT_EQ(engine.ActiveModifiersMask(), 0u);

        // toggleVk == 0 时禁用 Toggle 监听
        pol.mode = CaptureMode::Idle;
        pol.toggleVk = 0u;
        pol.toggleModifiersMask = 0u;
        engine.ApplyPolicy(pol);
        d = sendKey(0x4Bu, true, 300u);
        EXPECT_FALSE(d.consume);
        EXPECT_FALSE(d.emitEvent);
    }

    // 10. DesktopSwitchPolicy 策略测试
    void TestDesktopSwitchPolicy()
    {
        // 仅当 serviceConnected && desktopAttached 时抑制旧版安全桌面逃逸
        EXPECT_FALSE(DesktopSwitchPolicy::ShouldAllowLegacySecureDesktopEscape(true, true, DesktopKind::Winlogon));
        EXPECT_FALSE(DesktopSwitchPolicy::ShouldAllowLegacySecureDesktopEscape(true, true, DesktopKind::Default));
        EXPECT_TRUE(DesktopSwitchPolicy::ShouldAllowLegacySecureDesktopEscape(true, false, DesktopKind::Winlogon));
        EXPECT_TRUE(DesktopSwitchPolicy::ShouldAllowLegacySecureDesktopEscape(false, true, DesktopKind::Winlogon));
        EXPECT_TRUE(DesktopSwitchPolicy::ShouldAllowLegacySecureDesktopEscape(false, false, DesktopKind::Unknown));

        // EvaluateSessionLock
        auto aIdle = DesktopSwitchPolicy::EvaluateSessionLock(false, false, true);
        EXPECT_FALSE(aIdle.unlockAndAbortController);
        EXPECT_FALSE(aIdle.abortDragAndCalibration);
        EXPECT_FALSE(aIdle.sendKeyUpSweep);
        EXPECT_FALSE(aIdle.abortControlledSession);

        auto aController = DesktopSwitchPolicy::EvaluateSessionLock(true, false, true);
        EXPECT_TRUE(aController.unlockAndAbortController);
        EXPECT_FALSE(aController.abortDragAndCalibration);
        EXPECT_FALSE(aController.sendKeyUpSweep);
        EXPECT_FALSE(aController.abortControlledSession);

        // 被控端 + 服务在线：允许 Mac 跨入锁屏解锁，不中止被控会话，但清拖拽/校准并做 KeyUpSweep
        auto aControlledSvc = DesktopSwitchPolicy::EvaluateSessionLock(false, true, true);
        EXPECT_FALSE(aControlledSvc.unlockAndAbortController);
        EXPECT_TRUE(aControlledSvc.abortDragAndCalibration);
        EXPECT_TRUE(aControlledSvc.sendKeyUpSweep);
        EXPECT_FALSE(aControlledSvc.abortControlledSession);

        // 被控端 + 服务离线：中止被控会话
        auto aControlledNoSvc = DesktopSwitchPolicy::EvaluateSessionLock(false, true, false);
        EXPECT_FALSE(aControlledNoSvc.unlockAndAbortController);
        EXPECT_TRUE(aControlledNoSvc.abortDragAndCalibration);
        EXPECT_TRUE(aControlledNoSvc.sendKeyUpSweep);
        EXPECT_TRUE(aControlledNoSvc.abortControlledSession);
    }

    // 11. ServiceVersionPolicy 策略测试
    void TestServiceVersionPolicy()
    {
        std::string_view const shaLower = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
        std::string_view const shaUpper = "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA";
        std::string_view const shaOther = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";

        // 未安装优先返回 NotInstalled
        EXPECT_EQ(
            ServiceVersionPolicy::EvaluateServiceVersion(false, 0u, 1u, "", shaLower),
            ServiceUpdateState::NotInstalled);
        EXPECT_EQ(
            ServiceVersionPolicy::EvaluateServiceVersion(false, 1u, 1u, shaLower, shaLower),
            ServiceUpdateState::NotInstalled);

        // 协议版本不兼容 -> IncompatibleUpdateRequired
        EXPECT_EQ(
            ServiceVersionPolicy::EvaluateServiceVersion(true, 0u, 1u, shaLower, shaLower),
            ServiceUpdateState::IncompatibleUpdateRequired);
        EXPECT_EQ(
            ServiceVersionPolicy::EvaluateServiceVersion(true, 2u, 1u, shaLower, shaLower),
            ServiceUpdateState::IncompatibleUpdateRequired);

        // 协议兼容但哈希不同 -> CompatibleUpdateAvailable
        EXPECT_EQ(
            ServiceVersionPolicy::EvaluateServiceVersion(true, 1u, 1u, shaOther, shaLower),
            ServiceUpdateState::CompatibleUpdateAvailable);
        EXPECT_EQ(
            ServiceVersionPolicy::EvaluateServiceVersion(true, 1u, 1u, "", shaLower),
            ServiceUpdateState::CompatibleUpdateAvailable);

        // 协议兼容且哈希一致（忽略大小写）或未提供内置哈希 -> UpToDate
        EXPECT_EQ(
            ServiceVersionPolicy::EvaluateServiceVersion(true, 1u, 1u, shaLower, shaLower),
            ServiceUpdateState::UpToDate);
        EXPECT_EQ(
            ServiceVersionPolicy::EvaluateServiceVersion(true, 1u, 1u, shaUpper, shaLower),
            ServiceUpdateState::UpToDate);
        EXPECT_EQ(
            ServiceVersionPolicy::EvaluateServiceVersion(true, 1u, 1u, shaLower, ""),
            ServiceUpdateState::UpToDate);
    }

    void TestHookEngineCrossBoundaryPairingAndControlledEsc()
    {
        ControllerHookPolicyEngine eng;
        UpdateCapturePolicyPayload pol{};
        pol.hookRelayEnabled = true;

        // 1. 本地 CrossingArmed 按住 'W' 与鼠标左键，跨入 CrossedToPeer 后松开：
        //    配对 Up 必须放行还给本机 OS (consume == false)，杜绝本机粘键或拖拽卡死
        pol.mode = CaptureMode::CrossingArmed;
        eng.ApplyPolicy(pol);
        {
            RawKeyInput kDown{};
            kDown.vk = 'W';
            kDown.isKeyDown = true;
            kDown.timestampMs = 100u;
            auto d = eng.OnKey(kDown);
            EXPECT_FALSE(d.consume);

            RawMouseInput mDown{};
            mDown.kind = HookEventKind::MouseButton;
            mDown.buttonOrWheel = 0u;
            mDown.flags = 1u;
            mDown.timestampMs = 105u;
            auto dm = eng.OnMouse(mDown);
            EXPECT_FALSE(dm.consume);
        }

        pol.mode = CaptureMode::CrossedToPeer;
        eng.ApplyPolicy(pol);
        {
            RawKeyInput kUp{};
            kUp.vk = 'W';
            kUp.isKeyDown = false;
            kUp.timestampMs = 120u;
            auto d = eng.OnKey(kUp);
            EXPECT_FALSE(d.consume);
            EXPECT_TRUE(d.emitEvent);

            RawMouseInput mUp{};
            mUp.kind = HookEventKind::MouseButton;
            mUp.buttonOrWheel = 0u;
            mUp.flags = 0u;
            mUp.timestampMs = 125u;
            auto dm = eng.OnMouse(mUp);
            EXPECT_FALSE(dm.consume);
            EXPECT_TRUE(dm.emitEvent);
        }

        // 2. CrossedToPeer 期间按下 Alt (消费)，退回 CrossingArmed 后松开 Alt：
        //    孤儿 Alt Up 必须被吞并 (consume == true, emitEvent == false)，防止误激活本地菜单栏
        {
            RawKeyInput altDown{};
            altDown.vk = kVkLMenu;
            altDown.isKeyDown = true;
            altDown.timestampMs = 200u;
            auto d = eng.OnKey(altDown);
            EXPECT_TRUE(d.consume);
            EXPECT_TRUE(d.emitEvent);
        }
        pol.mode = CaptureMode::CrossingArmed;
        eng.ApplyPolicy(pol);
        {
            RawKeyInput altUp{};
            altUp.vk = kVkLMenu;
            altUp.isKeyDown = false;
            altUp.timestampMs = 220u;
            auto d = eng.OnKey(altUp);
            EXPECT_TRUE(d.consume);
            EXPECT_FALSE(d.emitEvent);
        }

        // 3. ControlledWatchEsc 模式下：鼠标零事件放行，3×Esc 在安全桌面仍可触发紧急收回
        pol.mode = CaptureMode::ControlledWatchEsc;
        eng.ApplyPolicy(pol);
        {
            RawMouseInput mv{};
            mv.kind = HookEventKind::MouseMoveAbs;
            mv.x = 500;
            mv.y = 400;
            mv.timestampMs = 300u;
            auto dm = eng.OnMouse(mv);
            EXPECT_FALSE(dm.consume);
            EXPECT_FALSE(dm.emitEvent);
        }
        for (int i = 0; i < 3; ++i)
        {
            RawKeyInput escDown{};
            escDown.vk = kVkEscape;
            escDown.isKeyDown = true;
            escDown.timestampMs = 400u + static_cast<uint64_t>(i) * 150u;
            auto d = eng.OnKey(escDown);
            if (i < 2)
            {
                EXPECT_FALSE(d.consume);
                EXPECT_FALSE(d.emitEvent);
            }
            else
            {
                EXPECT_TRUE(d.consume);
                EXPECT_TRUE(d.emitEvent);
                EXPECT_TRUE(d.requestLocalUnclip);
                EXPECT_EQ(d.event.kind, HookEventKind::EmergencyEscTriggered);
                EXPECT_EQ(eng.Mode(), CaptureMode::Idle);
            }
            RawKeyInput escUp{};
            escUp.vk = kVkEscape;
            escUp.isKeyDown = false;
            escUp.timestampMs = escDown.timestampMs + 20u;
            (void)eng.OnKey(escUp);
        }
    }

    // 13. 防火墙协同与音频端口规则常量与端口匹配验证（UDP 49527 + UDP 49530 + TCP 49528-49529）
    void TestFirewallAudioRuleConstantsAndMatching()
    {
        namespace Fw = MiDisplay::Firewall;
        EXPECT_EQ(Fw::kDiscoveryUdpPort, 49527u);
        EXPECT_EQ(Fw::kAudioMediaUdpPort, 49530u);
        EXPECT_EQ(Fw::kSynergyTcpControlPort, 49528u);
        EXPECT_EQ(Fw::kSynergyTcpBulkPort, 49529u);
        EXPECT_EQ(std::wstring_view(Fw::kDiscoveryRuleName), std::wstring_view(L"MiDisplay Discovery (UDP 49527)"));
        EXPECT_EQ(std::wstring_view(Fw::kAudioRuleName), std::wstring_view(L"MiDisplay Audio (UDP 49530)"));
        EXPECT_EQ(std::wstring_view(Fw::kSynergyRuleName), std::wstring_view(L"MiDisplay Synergy (TCP 49528-49529)"));

        EXPECT_TRUE(Fw::detail::PortSpecContainsPort(L"49530", Fw::kAudioMediaUdpPort));
        EXPECT_TRUE(Fw::detail::PortSpecContainsPort(L"49527,49530", Fw::kAudioMediaUdpPort));
        EXPECT_FALSE(Fw::detail::PortSpecContainsPort(L"*", Fw::kAudioMediaUdpPort));

        Fw::detail::RuleMatchState st{};
        Fw::detail::EvaluatePortSpecAgainstMiDisplayPorts(true, false, L"49527", st);
        Fw::detail::EvaluatePortSpecAgainstMiDisplayPorts(false, true, L"49528-49529", st);
        EXPECT_FALSE(st.AllSatisfied());
        Fw::detail::EvaluatePortSpecAgainstMiDisplayPorts(true, false, L"49530", st);
        EXPECT_TRUE(st.AllSatisfied());
    }

    // 14. Symmetric KVM v2 (§3.3.2 & §8.3.7): PeerLease 吞噬物理鼠/第三方宏鼠 + MIDS 零锁放行 + 残留 SetCursorPos 防自抢占 + 线格式长度不变
    void TestSymmetricV2PeerLeaseMouseSwallowAndResidualSetCursorPos()
    {
        // 验证策略位常量值与线格式长度严格不变（29 + 16*M 与 33B HookEvent）
        EXPECT_EQ(kPolicyFlagSwallowLocalKeysForMerge, 0x0001u);
        EXPECT_EQ(kPolicyFlagSwallowLocalMouseForPeerLease, 0x0002u);
        EXPECT_EQ(kFrameFlagMicrosecondTimestamps, 0x0100u);
        EXPECT_EQ(kHookEventFlagAlreadyPassedThrough, 0x80000000u);

        {
            UpdateCapturePolicyPayload pol{};
            pol.mode = CaptureMode::CrossingArmed;
            pol.hookRelayEnabled = true;
            pol.seamRectCount = 2u;
            std::vector<uint8_t> payloadBytes;
            EXPECT_TRUE(EncodeUpdateCapturePolicy(pol, payloadBytes));
            EXPECT_EQ(payloadBytes.size(), 29u + 2u * 16u);

            std::vector<uint8_t> frameBytes;
            uint16_t const frameFlags = kPolicyFlagSwallowLocalKeysForMerge
                | kPolicyFlagSwallowLocalMouseForPeerLease
                | kFrameFlagMicrosecondTimestamps;
            EXPECT_TRUE(EncodeFrame(MessageType::UpdateCapturePolicy, 7u, payloadBytes, frameBytes, frameFlags));
            FrameHeader hdr{};
            std::span<const uint8_t> decodedPayload;
            EXPECT_TRUE(DecodeFrame(frameBytes, hdr, decodedPayload));
            EXPECT_EQ(hdr.flags, frameFlags);
            EXPECT_EQ(decodedPayload.size(), 29u + 2u * 16u);

            HookEventBatchPayload hb{};
            hb.eventCount = 1u;
            hb.events[0].kind = HookEventKind::KeyDown;
            hb.events[0].code = 'A';
            hb.events[0].flags = kHookKeyFlagExtended | kHookEventFlagAlreadyPassedThrough;
            hb.events[0].timestampMs = 2'400'500'000ULL;
            std::vector<uint8_t> hbBytes;
            EXPECT_TRUE(EncodeHookEventBatch(hb, hbBytes));
            EXPECT_EQ(hbBytes.size(), 4u + 33u);
            HookEventBatchPayload hbOut{};
            EXPECT_TRUE(DecodeHookEventBatch(hbBytes, hbOut));
            EXPECT_EQ(hbOut, hb);
        }

        ControllerHookPolicyEngine eng;
        UpdateCapturePolicyPayload pol{};
        pol.mode = CaptureMode::CrossingArmed; // PooledLocalFocus
        pol.hookRelayEnabled = true;

        // 场景 A：kPolicyFlagSwallowLocalMouseForPeerLease 激活（Mac 鼠持锁操控 Win 屏幕）
        eng.ApplyPolicy(pol, kPolicyFlagSwallowLocalMouseForPeerLease);
        EXPECT_TRUE(eng.SwallowLocalMouseForPeerLease());

        // 行 1：0x4D494453ULL ("MIDS") 零锁放行，绝不吞、绝不发回引擎
        RawMouseInput midsMove{};
        midsMove.kind = HookEventKind::MouseMoveAbs;
        midsMove.x = 640;
        midsMove.y = 360;
        midsMove.extraInfo = kSelfInjectedExtraInfo;
        midsMove.isInjected = true;
        auto dMids = eng.OnMouse(midsMove);
        EXPECT_FALSE(dMids.consume);
        EXPECT_FALSE(dMids.emitEvent);

        // 行 2：物理鼠标移动/点击/滚轮 100% 吞掉（consume = true, emitEvent = false）
        RawMouseInput physMove{};
        physMove.kind = HookEventKind::MouseMoveAbs;
        physMove.x = 650;
        physMove.y = 370;
        physMove.isInjected = false;
        auto dPhysMove = eng.OnMouse(physMove);
        EXPECT_TRUE(dPhysMove.consume);
        EXPECT_FALSE(dPhysMove.emitEvent);

        RawMouseInput physClick{};
        physClick.kind = HookEventKind::MouseButton;
        physClick.buttonOrWheel = 0u;
        physClick.flags = 1u;
        physClick.isInjected = false;
        auto dPhysClick = eng.OnMouse(physClick);
        EXPECT_TRUE(dPhysClick.consume);
        EXPECT_FALSE(dPhysClick.emitEvent);

        // 行 2：第三方注入鼠标（罗技 G HUB / 雷蛇宏侧键 isInjected=true, extraInfo != MIDS）同样 100% 吞掉
        RawMouseInput ghubMacro{};
        ghubMacro.kind = HookEventKind::MouseButton;
        ghubMacro.buttonOrWheel = 3u; // XButton1
        ghubMacro.flags = 1u;
        ghubMacro.extraInfo = 0x12345678ULL;
        ghubMacro.isInjected = true;
        auto dGhubSwallow = eng.OnMouse(ghubMacro);
        EXPECT_TRUE(dGhubSwallow.consume);
        EXPECT_FALSE(dGhubSwallow.emitEvent);

        // 场景 B：对端鼠释放租约（kPolicyFlagSwallowLocalMouseForPeerLease == 0）
        eng.ApplyPolicy(pol, 0u);
        EXPECT_FALSE(eng.SwallowLocalMouseForPeerLease());

        // 行 3：模拟残留 SetCursorPos (isInjected=true, extraInfo=0, MouseMoveAbs) 绝不触发物理事件上报（防自抢占/状态跳变）
        RawMouseInput residualWarp{};
        residualWarp.kind = HookEventKind::MouseMoveAbs;
        residualWarp.x = 100;
        residualWarp.y = 200;
        residualWarp.extraInfo = 0ULL;
        residualWarp.isInjected = true;
        auto dWarp = eng.OnMouse(residualWarp);
        EXPECT_FALSE(dWarp.consume);
        EXPECT_FALSE(dWarp.emitEvent);

        // 行 3：正常物理鼠与罗技 G HUB / 雷蛇宏均放行并上报引擎
        auto dPhysAllow = eng.OnMouse(physMove);
        EXPECT_FALSE(dPhysAllow.consume);
        EXPECT_TRUE(dPhysAllow.emitEvent);

        auto dGhubAllow = eng.OnMouse(ghubMacro);
        EXPECT_FALSE(dGhubAllow.consume);
        EXPECT_TRUE(dGhubAllow.emitEvent);

        // 场景 C：PooledRemoteFocus (CrossedToPeer) 下对端持锁时吞掉本地鼠且静默不发包；未持锁时吞掉并发包
        pol.mode = CaptureMode::CrossedToPeer;
        eng.ApplyPolicy(pol, kPolicyFlagSwallowLocalMouseForPeerLease);
        auto dRemoteSwallow = eng.OnMouse(physMove);
        EXPECT_TRUE(dRemoteSwallow.consume);
        EXPECT_FALSE(dRemoteSwallow.emitEvent);

        eng.ApplyPolicy(pol, 0u);
        auto dRemoteSend = eng.OnMouse(physMove);
        EXPECT_TRUE(dRemoteSend.consume);
        EXPECT_TRUE(dRemoteSend.emitEvent);
        // CrossedToPeer 下残留 SetCursorPos 同样不误发包
        auto dRemoteWarp = eng.OnMouse(residualWarp);
        EXPECT_FALSE(dRemoteWarp.consume);
        EXPECT_FALSE(dRemoteWarp.emitEvent);
    }

    // 14. Symmetric KVM v2 (§4.3 & §8.3.7): kPolicyFlagSwallowLocalKeysForMerge 0 <-> 1 切换零重零漏零粘键
    void TestSymmetricV2DualKeyboardMergeZeroDoubleZeroDrop()
    {
        ControllerHookPolicyEngine eng;
        UpdateCapturePolicyPayload pol{};
        pol.mode = CaptureMode::CrossingArmed; // PooledLocalFocus (含高权/UAC 桌面)
        pol.hookRelayEnabled = true;

        auto makeKey = [](uint16_t vk, bool down, uint64_t tsUs) {
            RawKeyInput k{};
            k.vk = vk;
            k.scanCode = 0x1Eu;
            k.isKeyDown = down;
            k.timestampMs = tsUs;
            return k;
        };

        // 1) 单盘直通态 (flag = 0)：按下 'A' -> 原生放行 (consume=false) 且上报带 kHookEventFlagAlreadyPassedThrough
        eng.ApplyPolicy(pol, kFrameFlagMicrosecondTimestamps);
        EXPECT_FALSE(eng.SwallowLocalKeysForMerge());
        auto aDown = eng.OnKey(makeKey('A', true, 1'000'000ULL));
        EXPECT_FALSE(aDown.consume);
        EXPECT_TRUE(aDown.emitEvent);
        EXPECT_EQ(aDown.event.kind, HookEventKind::KeyDown);
        EXPECT_TRUE((aDown.event.flags & kHookEventFlagAlreadyPassedThrough) != 0u);

        // 2) 'A' 仍按住期间动态切换 0 -> 1（远端 Mac 键盘开始共现打字）：
        eng.ApplyPolicy(pol, kPolicyFlagSwallowLocalKeysForMerge | kFrameFlagMicrosecondTimestamps);
        EXPECT_TRUE(eng.SwallowLocalKeysForMerge());

        //    2a) 'A' 松开：必须放行原生 KeyUp 还给 OS 并带 AlreadyPassedThrough（零粘键、零重复 Up）
        auto aUp = eng.OnKey(makeKey('A', false, 1'005'000ULL));
        EXPECT_FALSE(aUp.consume);
        EXPECT_TRUE(aUp.emitEvent);
        EXPECT_EQ(aUp.event.kind, HookEventKind::KeyUp);
        EXPECT_TRUE((aUp.event.flags & kHookEventFlagAlreadyPassedThrough) != 0u);

        //    2b) 共现态新按下 'B'：必须 return 1 吞掉 (consume=true) 且不带 AlreadyPassedThrough（交由队列定序后 SendInput 注入一次）
        auto bDown = eng.OnKey(makeKey('B', true, 1'010'000ULL));
        EXPECT_TRUE(bDown.consume);
        EXPECT_TRUE(bDown.emitEvent);
        EXPECT_EQ(bDown.event.kind, HookEventKind::KeyDown);
        EXPECT_TRUE((bDown.event.flags & kHookEventFlagAlreadyPassedThrough) == 0u);

        // 3) 'B' 仍按住期间动态切换 1 -> 0（退回单盘直通态）：
        eng.ApplyPolicy(pol, kFrameFlagMicrosecondTimestamps);
        EXPECT_FALSE(eng.SwallowLocalKeysForMerge());

        //    3a) 'B' 松开：因 Down 是被 merge 吞并的，Up 仍必须吞并并上报 (AlreadyPassedThrough == 0) 让引擎按序配对注入 Up（零粘键、零顺序反转）
        auto bUp = eng.OnKey(makeKey('B', false, 1'020'000ULL));
        EXPECT_TRUE(bUp.consume);
        EXPECT_TRUE(bUp.emitEvent);
        EXPECT_EQ(bUp.event.kind, HookEventKind::KeyUp);
        EXPECT_TRUE((bUp.event.flags & kHookEventFlagAlreadyPassedThrough) == 0u);

        //    3b) 切回单盘直通后的新键 'C'：重新恢复 0ms 原生放行 + AlreadyPassedThrough 标记
        auto cDown = eng.OnKey(makeKey('C', true, 1'030'000ULL));
        EXPECT_FALSE(cDown.consume);
        EXPECT_TRUE(cDown.emitEvent);
        EXPECT_TRUE((cDown.event.flags & kHookEventFlagAlreadyPassedThrough) != 0u);
        auto cUp = eng.OnKey(makeKey('C', false, 1'040'000ULL));
        EXPECT_FALSE(cUp.consume);
        EXPECT_TRUE(cUp.emitEvent);
        EXPECT_TRUE((cUp.event.flags & kHookEventFlagAlreadyPassedThrough) != 0u);

        // 4) 微秒时间戳模式下 3×Esc 800,000 μs 窗口验证：间隔 900,000 μs 不触发，800,000 μs 内触发
        auto esc1 = eng.OnKey(makeKey(kVkEscape, true, 2'000'000ULL));
        EXPECT_EQ(esc1.event.kind, HookEventKind::KeyDown);
        eng.OnKey(makeKey(kVkEscape, false, 2'010'000ULL));
        eng.OnKey(makeKey(kVkEscape, true, 2'500'000ULL));
        eng.OnKey(makeKey(kVkEscape, false, 2'510'000ULL));
        auto esc3Late = eng.OnKey(makeKey(kVkEscape, true, 2'800'001ULL)); // 800,001us > 800,000us
        EXPECT_FALSE(esc3Late.requestLocalUnclip);
        eng.OnKey(makeKey(kVkEscape, false, 2'810'000ULL));
        auto esc4Ok = eng.OnKey(makeKey(kVkEscape, true, 3'300'000ULL)); // [2.5s, 2.800001s, 3.3s] -> 800,000us <= 800,000us
        EXPECT_TRUE(esc4Ok.consume);
        EXPECT_TRUE(esc4Ok.requestLocalUnclip);
        EXPECT_EQ(esc4Ok.event.kind, HookEventKind::EmergencyEscTriggered);
        EXPECT_EQ(eng.Mode(), CaptureMode::Idle);
    }

    // 16. 跨屏文件拖拽左键吞并与双向协同（A2 + B1 + B1-late）
    void TestDragLeftButtonSwallowForwardAndReverse()
    {
        auto makeBtn = [](uint32_t btnIdx, bool down, uint64_t ts) {
            RawMouseInput m{};
            m.kind = HookEventKind::MouseButton;
            m.x = 320;
            m.y = 240;
            m.buttonOrWheel = btnIdx;
            m.flags = down ? 1u : 0u;
            m.timestampMs = ts;
            return m;
        };

        // 覆盖 InputHelperRuntime 传入的 1u 与历史单测传入的 0u 两种主键索引
        for (uint32_t leftBtn : { 1u, 0u })
        {
            // A2 正向携文件跨出：CrossingArmed 按下 LMB -> 切 CrossedToPeer + 0x0004 -> LMB_UP 必须 consume=true && emitEvent=true
            {
                ControllerHookPolicyEngine eng;
                UpdateCapturePolicyPayload pol{};
                pol.hookRelayEnabled = true;
                pol.mode = CaptureMode::CrossingArmed;
                eng.ApplyPolicy(pol, 0u);

                auto dDown = EvaluateMouseHookDecision(eng, makeBtn(leftBtn, true, 100u));
                EXPECT_FALSE(dDown.consume);
                EXPECT_TRUE(dDown.emitEvent);

                pol.mode = CaptureMode::CrossedToPeer;
                pol.clipEnabled = true;
                eng.ApplyPolicy(pol, kPolicyFlagSwallowLocalLeftForDrag);
                EXPECT_TRUE(eng.SwallowLocalLeftForDrag());

                auto dUp = EvaluateMouseHookDecision(eng, makeBtn(leftBtn, false, 150u));
                EXPECT_TRUE(dUp.consume);
                EXPECT_TRUE(dUp.emitEvent);
                EXPECT_EQ(dUp.event.kind, HookEventKind::MouseButton);
                EXPECT_EQ(dUp.event.code, leftBtn);
                EXPECT_EQ(dUp.event.flags, 0u);

                // A2 + PeerLease 并发：CrossedToPeer 同时置位 0x0004 | 0x0002 时，拖拽左键释放仍必须上报，防拖拽卡死
                pol.mode = CaptureMode::CrossingArmed;
                pol.clipEnabled = false;
                eng.ApplyPolicy(pol, 0u);
                EXPECT_FALSE(EvaluateMouseHookDecision(eng, makeBtn(leftBtn, true, 170u)).consume);

                pol.mode = CaptureMode::CrossedToPeer;
                pol.clipEnabled = true;
                eng.ApplyPolicy(pol, kPolicyFlagSwallowLocalLeftForDrag | kPolicyFlagSwallowLocalMouseForPeerLease);
                auto dUpLease = EvaluateMouseHookDecision(eng, makeBtn(leftBtn, false, 180u));
                EXPECT_TRUE(dUpLease.consume);
                EXPECT_TRUE(dUpLease.emitEvent);
                EXPECT_EQ(dUpLease.event.kind, HookEventKind::MouseButton);
                EXPECT_EQ(dUpLease.event.code, leftBtn);
                EXPECT_EQ(dUpLease.event.flags, 0u);

                // 清零标志位后，普通跨屏窗口拖拽松手维持 consume=false && emitEvent=true
                pol.mode = CaptureMode::CrossingArmed;
                pol.clipEnabled = false;
                eng.ApplyPolicy(pol, 0u);
                EXPECT_FALSE(eng.SwallowLocalLeftForDrag());
                EXPECT_FALSE(EvaluateMouseHookDecision(eng, makeBtn(leftBtn, true, 200u)).consume);

                pol.mode = CaptureMode::CrossedToPeer;
                pol.clipEnabled = true;
                eng.ApplyPolicy(pol, 0u);
                auto dNormalUp = EvaluateMouseHookDecision(eng, makeBtn(leftBtn, false, 250u));
                EXPECT_FALSE(dNormalUp.consume);
                EXPECT_TRUE(dNormalUp.emitEvent);
            }

            // B1 反向拖入激活（含叠加 0x0002 模拟返屏 50ms returnWarpFence）：
            // CrossedToPeer 按下 LMB -> 切 CrossingArmed + 0x0004 | 0x0002 ->
            // 期间误触 LMB_DOWN 必须 consume=true && emitEvent=false；物理 LMB_UP 必须 consume=true && emitEvent=true
            {
                ControllerHookPolicyEngine eng;
                UpdateCapturePolicyPayload pol{};
                pol.hookRelayEnabled = true;
                pol.mode = CaptureMode::CrossedToPeer;
                pol.clipEnabled = true;
                eng.ApplyPolicy(pol, 0u);

                auto dRemoteDown = EvaluateMouseHookDecision(eng, makeBtn(leftBtn, true, 300u));
                EXPECT_TRUE(dRemoteDown.consume);
                EXPECT_TRUE(dRemoteDown.emitEvent);

                pol.mode = CaptureMode::CrossingArmed;
                pol.clipEnabled = false;
                eng.ApplyPolicy(
                    pol,
                    static_cast<uint16_t>(
                        kPolicyFlagSwallowLocalLeftForDrag | kPolicyFlagSwallowLocalMouseForPeerLease));
                EXPECT_TRUE(eng.SwallowLocalLeftForDrag());
                EXPECT_TRUE(eng.SwallowLocalMouseForPeerLease());

                auto dSpuriousDown = EvaluateMouseHookDecision(eng, makeBtn(leftBtn, true, 310u));
                EXPECT_TRUE(dSpuriousDown.consume);
                EXPECT_FALSE(dSpuriousDown.emitEvent);

                auto dDragUp = EvaluateMouseHookDecision(eng, makeBtn(leftBtn, false, 320u));
                EXPECT_TRUE(dDragUp.consume);
                EXPECT_TRUE(dDragUp.emitEvent);
                EXPECT_EQ(dDragUp.event.kind, HookEventKind::MouseButton);
                EXPECT_EQ(dDragUp.event.code, leftBtn);
                EXPECT_EQ(dDragUp.event.flags, 0u);
            }

            // B1-late 零竞态协同（无 0x0004，同时覆盖不叠加与叠加 0x0002 两种场景）：
            // CrossedToPeer 按下 LMB + RMB -> 切 CrossingArmed（无 0x0004）->
            // LMB_UP 必须 consume=true && emitEvent=true，RMB_UP 保持 consume=true && emitEvent=false
            for (uint16_t extraFlags : { static_cast<uint16_t>(0u), kPolicyFlagSwallowLocalMouseForPeerLease })
            {
                ControllerHookPolicyEngine eng;
                UpdateCapturePolicyPayload pol{};
                pol.hookRelayEnabled = true;
                pol.mode = CaptureMode::CrossedToPeer;
                pol.clipEnabled = true;
                eng.ApplyPolicy(pol, 0u);

                EXPECT_TRUE(EvaluateMouseHookDecision(eng, makeBtn(leftBtn, true, 400u)).consume);
                EXPECT_TRUE(EvaluateMouseHookDecision(eng, makeBtn(2u, true, 405u)).consume);

                pol.mode = CaptureMode::CrossingArmed;
                pol.clipEnabled = false;
                eng.ApplyPolicy(pol, extraFlags);
                EXPECT_FALSE(eng.SwallowLocalLeftForDrag());

                auto dLeftUp = EvaluateMouseHookDecision(eng, makeBtn(leftBtn, false, 410u));
                EXPECT_TRUE(dLeftUp.consume);
                EXPECT_TRUE(dLeftUp.emitEvent);
                EXPECT_EQ(dLeftUp.event.kind, HookEventKind::MouseButton);
                EXPECT_EQ(dLeftUp.event.code, leftBtn);
                EXPECT_EQ(dLeftUp.event.flags, 0u);

                auto dRightUp = EvaluateMouseHookDecision(eng, makeBtn(2u, false, 415u));
                EXPECT_TRUE(dRightUp.consume);
                EXPECT_FALSE(dRightUp.emitEvent);
            }
        }
    }

    // 17. ServiceVersionPolicy v1 -> v2 不兼容升级判定验证
    void TestServiceVersionPolicyV2Incompatibility()
    {
        std::string_view const sha = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
        EXPECT_EQ(kProtocolVersion, 2u);
        EXPECT_EQ(
            ServiceVersionPolicy::EvaluateServiceVersion(true, 1u, kProtocolVersion, sha, sha),
            ServiceUpdateState::IncompatibleUpdateRequired);
        EXPECT_EQ(
            ServiceVersionPolicy::EvaluateServiceVersion(true, kProtocolVersion, kProtocolVersion, sha, sha),
            ServiceUpdateState::UpToDate);
    }
} // namespace

int main()
{
    std::cout << "Running MiDisplay InputServiceProtocol tests...\n";
    RunTest("ConstantsAndEnums", TestConstantsAndEnums);
    RunTest("FrameHeaderCodecAndBoundaries", TestFrameHeaderCodecAndBoundaries);
    RunTest("ControlMessageCodecs", TestControlMessageCodecs);
    RunTest("BatchAndPolicyCodecs", TestBatchAndPolicyCodecs);
    RunTest("PipelinedMoveBoundaries", TestPipelinedMoveBoundaries);
    RunTest("PipelinedAckWindow", TestPipelinedAckWindow);
    RunTest("TrustedClientPathSecurity", TestTrustedClientPathSecurity);
    RunTest("ClassifyDesktopName", TestClassifyDesktopName);
    RunTest("HookEngineSelfInjectedAndModes", TestHookEngineSelfInjectedAndModes);
    RunTest("HookEngineEmergencyEsc", TestHookEngineEmergencyEsc);
    RunTest("HookEngineToggleHotkeyAndModifiers", TestHookEngineToggleHotkeyAndModifiers);
    RunTest("DesktopSwitchPolicy", TestDesktopSwitchPolicy);
    RunTest("ServiceVersionPolicy", TestServiceVersionPolicy);
    RunTest("HookEngineCrossBoundaryPairingAndControlledEsc", TestHookEngineCrossBoundaryPairingAndControlledEsc);
    RunTest("FirewallAudioRuleConstantsAndMatching", TestFirewallAudioRuleConstantsAndMatching);
    RunTest("SymmetricV2PeerLeaseMouseSwallowAndResidualSetCursorPos", TestSymmetricV2PeerLeaseMouseSwallowAndResidualSetCursorPos);
    RunTest("SymmetricV2DualKeyboardMergeZeroDoubleZeroDrop", TestSymmetricV2DualKeyboardMergeZeroDoubleZeroDrop);
    RunTest("DragLeftButtonSwallowForwardAndReverse", TestDragLeftButtonSwallowForwardAndReverse);
    RunTest("ServiceVersionPolicyV2Incompatibility", TestServiceVersionPolicyV2Incompatibility);

    std::cout << "Summary: " << g_passed << " passed, " << g_failed << " failed.\n";
    return g_failed == 0 ? 0 : 1;
}
